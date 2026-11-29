/*
 * output.c - 실시간 프로세스 출력 수집 (B 담당)
 *
 * 구조 요약
 *  - 스케줄러가 작업을 실행할 때 stdout/stderr 를 각각 pipe 로 연결하고,
 *    파이프의 "읽기 끝" FD 를 output_attach_pipes() 로 이 모듈에 넘긴다.
 *  - 별도의 output poll 스레드 하나가 poll() 로 모든 작업의 파이프와
 *    wake pipe(깨우기용 파이프)를 동시에 감시한다.
 *  - 읽은 바이트는 줄 단위(최대 PA_LOG_TEXT_MAX-1 바이트)로 잘라
 *    작업별 링 버퍼(최대 OUTPUT_LOG_CAPACITY 개)에 저장한다.
 *  - UI 는 output_get_log() 로 호출자 버퍼에 복사본을 받아 간다.
 *
 * FD 소유권 규칙
 *  - attach 된 이후 파이프 읽기 끝은 poll 스레드만 read/close 한다.
 *  - 스레드 종료 후(output_stop)에는 호출한 스레드가 남은 출력을 읽고 닫는다.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "output.h"
#include "output_internal.h"

#define READ_CHUNK 4096
#define MAX_READS_PER_WAKE 16   /* 한 FD 가 poll 한 번에 독점하는 양 제한 (공정성) */
#define PARTIAL_FLUSH_MS 100    /* 개행 없이 이만큼 조용하면 부분 줄을 기록 */

typedef struct {
    int fd;                         /* 파이프 읽기 끝, 닫혔으면 -1 */
    char pending[PA_LOG_TEXT_MAX];  /* 아직 개행을 만나지 못한 부분 줄 */
    size_t pending_len;
    long long pending_since_ms;     /* pending 이 처음 생긴 시각 */
} StreamState;

typedef struct {
    int job_id;
    int attached;                   /* 파이프가 연결된 적 있는지 */
    StreamState stream[2];          /* [OUTPUT_STDOUT], [OUTPUT_STDERR] */
    OutputLog *records;             /* 링 버퍼 (필요할 때만 늘림) */
    size_t alloc, head, count;      /* head: 가장 오래된 레코드 위치 */
    uint64_t next_seq;              /* 다음 sequence (1부터 시작) */
} JobLog;

/* poll 대상 하나가 어떤 작업의 어떤 스트림인지 기억하기 위한 표 */
typedef struct {
    JobLog *log;
    int stream;
} WatchTarget;

static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static JobLog **logs;               /* job 로그 포인터 배열 (포인터는 stop 까지 유효) */
static size_t log_count, log_alloc;
static int running;                 /* poll 스레드 동작 중 */
static int stop_requested;
static pthread_t poll_thread;
static int wake_r = -1;             /* wake pipe 읽기 끝 (poll 스레드가 감시) */
static int wake_w = -1;             /* wake pipe 쓰기 끝 (다른 스레드/시그널 핸들러가 씀) */
static void (*child_cb)(void);

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* out_lock 을 잡은 상태에서 호출 */
static JobLog *find_log_locked(int job_id)
{
    for (size_t i = 0; i < log_count; ++i)
        if (logs[i]->job_id == job_id)
            return logs[i];
    return NULL;
}

/* 링 버퍼에 레코드 하나 추가. 가득 차면 가장 오래된 것을 덮어쓴다. (out_lock 필요) */
static void push_record_locked(JobLog *log, int stream, const char *text, size_t len)
{
    OutputLog rec;
    rec.sequence = log->next_seq++;
    rec.stream = (OutputStream)stream;
    memcpy(rec.text, text, len);
    rec.text[len] = '\0';

    if (log->count < OUTPUT_LOG_CAPACITY) {
        /* 아직 가득 차지 않았으면 head 는 항상 0 이므로 realloc 으로 늘려도 안전 */
        if (log->count == log->alloc) {
            size_t n = log->alloc ? log->alloc * 2 : 16;
            if (n > OUTPUT_LOG_CAPACITY) n = OUTPUT_LOG_CAPACITY;
            OutputLog *p = realloc(log->records, n * sizeof(*p));
            if (!p) return;          /* 메모리 부족: 이 레코드는 버린다 (sequence 는 증가) */
            log->records = p;
            log->alloc = n;
        }
        log->records[log->count++] = rec;
    } else {
        log->records[log->head] = rec;
        log->head = (log->head + 1) % OUTPUT_LOG_CAPACITY;
    }
}

static void flush_pending_locked(JobLog *log, int stream)
{
    StreamState *st = &log->stream[stream];
    if (st->pending_len == 0) return;
    push_record_locked(log, stream, st->pending, st->pending_len);
    st->pending_len = 0;
}

/* 읽은 바이트를 줄 단위로 잘라 저장한다. (out_lock 필요) */
static void append_bytes_locked(JobLog *log, int stream, const char *buf, size_t n)
{
    StreamState *st = &log->stream[stream];
    for (size_t i = 0; i < n; ++i) {
        char c = buf[i];
        if (c == '\n') {
            /* 빈 줄도 하나의 레코드로 남긴다 */
            push_record_locked(log, stream, st->pending, st->pending_len);
            st->pending_len = 0;
            continue;
        }
        if (st->pending_len == 0)
            st->pending_since_ms = now_ms();
        st->pending[st->pending_len++] = (c == '\0') ? '?' : c;  /* NUL 은 문자열을 끊으므로 치환 */
        if (st->pending_len == PA_LOG_TEXT_MAX - 1)              /* 너무 긴 줄은 나눠서 저장 */
            flush_pending_locked(log, stream);
    }
}

/* 스트림 FD 를 닫는다. 남은 부분 줄도 기록. (poll 스레드 또는 stop 이후에만 호출) */
static void close_stream(JobLog *log, int stream)
{
    int fd;
    pthread_mutex_lock(&out_lock);
    fd = log->stream[stream].fd;
    log->stream[stream].fd = -1;
    flush_pending_locked(log, stream);   /* EOF: 개행 없는 마지막 줄까지 수집 */
    pthread_mutex_unlock(&out_lock);
    if (fd >= 0) close(fd);
}

/*
 * 논블로킹 FD 하나를 읽는다. max_reads 만큼 읽거나 EAGAIN 이면 멈춘다.
 * EOF(read == 0) 또는 복구 불가능한 오류면 FD 를 닫는다.
 * read() 자체는 mutex 밖에서 수행하고, 버퍼에 넣을 때만 잠근다.
 */
static void drain_fd(JobLog *log, int stream, int fd, int max_reads)
{
    char buf[READ_CHUNK];
    for (int i = 0; max_reads < 0 || i < max_reads; ++i) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            pthread_mutex_lock(&out_lock);
            append_bytes_locked(log, stream, buf, (size_t)n);
            pthread_mutex_unlock(&out_lock);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;                     /* 시그널로 중단: 다시 시도 */
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;                       /* 지금 읽을 데이터 없음 */
        close_stream(log, stream);        /* n == 0 (EOF) 또는 EIO 등 오류 */
        return;
    }
}

/* wake pipe 를 비운다. 'C' 바이트가 있으면 SIGCHLD 가 왔다는 뜻. */
static int drain_wake_pipe(void)
{
    char buf[64];
    int child = 0;
    for (;;) {
        ssize_t n = read(wake_r, buf, sizeof(buf));
        if (n > 0) {
            if (memchr(buf, 'C', (size_t)n)) child = 1;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;                            /* EAGAIN: 다 비웠음 */
    }
    return child;
}

static void wake_poll_thread(char reason)
{
    if (wake_w < 0) return;
    /* 실패(EAGAIN)해도 괜찮다: 파이프에 이미 깨울 바이트가 남아 있다는 뜻 */
    ssize_t r = write(wake_w, &reason, 1);
    (void)r;
}

static void *poll_main(void *arg)
{
    (void)arg;
    struct pollfd *pfds = NULL;
    WatchTarget *targets = NULL;
    size_t cap = 0;

    for (;;) {
        size_t nfds = 1;
        int timeout = -1;                 /* 기본: 이벤트가 올 때까지 잠듦 (busy waiting 없음) */
        long long now = now_ms();

        /* 1) 감시할 FD 목록을 mutex 안에서 스냅샷으로 만든다 */
        pthread_mutex_lock(&out_lock);
        if (stop_requested) {
            pthread_mutex_unlock(&out_lock);
            break;
        }
        size_t need = 1 + log_count * 2;
        if (need > cap) {
            struct pollfd *np = realloc(pfds, need * sizeof(*np));
            WatchTarget *nt = np ? realloc(targets, need * sizeof(*nt)) : NULL;
            if (np) pfds = np;
            if (nt) targets = nt;
            if (np && nt) cap = need;
        }
        for (size_t i = 0; i < log_count; ++i) {
            for (int s = 0; s < 2; ++s) {
                StreamState *st = &logs[i]->stream[s];
                if (st->pending_len > 0) {
                    /* 개행 없는 부분 줄이 있으면 잠깐만 기다렸다가 기록한다 */
                    long long left = st->pending_since_ms + PARTIAL_FLUSH_MS - now;
                    if (left <= 0) {
                        flush_pending_locked(logs[i], s);
                    } else if (timeout < 0 || left < timeout) {
                        timeout = (int)left;
                    }
                }
                if (st->fd >= 0 && nfds < cap) {
                    pfds[nfds].fd = st->fd;
                    pfds[nfds].events = POLLIN;
                    pfds[nfds].revents = 0;
                    targets[nfds].log = logs[i];
                    targets[nfds].stream = s;
                    ++nfds;
                }
            }
        }
        pthread_mutex_unlock(&out_lock);

        if (cap == 0) {                   /* 초기 할당조차 실패한 극단적인 경우 */
            struct timespec ts = {0, 50 * 1000000L};
            nanosleep(&ts, NULL);
            continue;
        }
        pfds[0].fd = wake_r;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;

        /* 2) 여러 프로세스의 출력 + wake pipe 를 동시에 기다린다 */
        int rc = poll(pfds, nfds, timeout);
        if (rc < 0) {
            if (errno == EINTR) continue; /* SIGCHLD 등으로 깨어남: 다시 대기 */
            struct timespec ts = {0, 10 * 1000000L};
            nanosleep(&ts, NULL);         /* 예상 밖 오류: 과도한 반복 방지 */
            continue;
        }
        if (rc == 0) continue;            /* timeout: 다음 루프에서 부분 줄 flush */

        /* 3) wake pipe: 새 FD 등록, 종료 요청, SIGCHLD 알림 */
        if (pfds[0].revents & POLLIN) {
            if (drain_wake_pipe() && child_cb)
                child_cb();               /* out_lock 을 잡지 않은 상태에서 콜백 */
        }

        /* 4) 데이터 도착(POLLIN) 또는 쓰는 쪽이 모두 닫힘(POLLHUP)/오류(POLLERR) */
        for (size_t i = 1; i < nfds; ++i) {
            short re = pfds[i].revents;
            if (re & POLLNVAL) {          /* 있을 수 없지만 방어: 목록에서 제거 */
                pthread_mutex_lock(&out_lock);
                targets[i].log->stream[targets[i].stream].fd = -1;
                pthread_mutex_unlock(&out_lock);
            } else if (re & (POLLIN | POLLHUP | POLLERR)) {
                /* POLLHUP 이어도 버퍼에 남은 데이터가 있을 수 있으므로 EOF 까지 읽는다 */
                drain_fd(targets[i].log, targets[i].stream, pfds[i].fd, MAX_READS_PER_WAKE);
            }
        }
    }

    free(pfds);
    free(targets);
    return NULL;
}

int output_start(void (*on_child_event)(void))
{
    int p[2];
    pthread_mutex_lock(&out_lock);
    if (running) {
        pthread_mutex_unlock(&out_lock);
        return -EALREADY;
    }
    /* O_NONBLOCK: 시그널 핸들러가 write 에서 절대 막히지 않도록 */
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) {
        int e = errno;
        pthread_mutex_unlock(&out_lock);
        return -e;
    }
    wake_r = p[0];
    wake_w = p[1];
    child_cb = on_child_event;
    stop_requested = 0;
    int rc = pthread_create(&poll_thread, NULL, poll_main, NULL);
    if (rc != 0) {
        close(wake_r);
        close(wake_w);
        wake_r = wake_w = -1;
        pthread_mutex_unlock(&out_lock);
        return -rc;
    }
    running = 1;
    pthread_mutex_unlock(&out_lock);
    return 0;
}

void output_stop(void)
{
    pthread_mutex_lock(&out_lock);
    if (!running) {
        pthread_mutex_unlock(&out_lock);
        return;
    }
    stop_requested = 1;
    pthread_mutex_unlock(&out_lock);
    wake_poll_thread('Q');
    pthread_join(poll_thread, NULL);

    /* 이제 poll 스레드가 없으므로 이 스레드가 FD 소유자다.
     * 이미 종료된 작업이 파이프에 남긴 출력을 마저 읽고 닫는다. */
    for (size_t i = 0; i < log_count; ++i) {
        for (int s = 0; s < 2; ++s) {
            int fd = logs[i]->stream[s].fd;
            if (fd >= 0) {
                /* 남은 데이터는 유한하지만, 살아 있는 손자 프로세스가 계속 쓰는
                 * 경우를 대비해 읽는 양을 제한한다 (최대 약 1MB). */
                drain_fd(logs[i], s, fd, 256);
                if (logs[i]->stream[s].fd >= 0) close_stream(logs[i], s);
            }
        }
    }

    pthread_mutex_lock(&out_lock);
    for (size_t i = 0; i < log_count; ++i) {
        free(logs[i]->records);
        free(logs[i]);
    }
    free(logs);
    logs = NULL;
    log_count = log_alloc = 0;
    close(wake_r);
    close(wake_w);
    wake_r = wake_w = -1;
    child_cb = NULL;
    running = 0;
    pthread_mutex_unlock(&out_lock);
}

int output_add_job(int job_id)
{
    JobLog *log = calloc(1, sizeof(*log));
    if (!log) return -ENOMEM;
    log->job_id = job_id;
    log->next_seq = 1;
    log->stream[0].fd = log->stream[1].fd = -1;

    pthread_mutex_lock(&out_lock);
    if (!running) {
        pthread_mutex_unlock(&out_lock);
        free(log);
        return -ENODEV;
    }
    if (log_count == log_alloc) {
        size_t n = log_alloc ? log_alloc * 2 : 16;
        JobLog **p = realloc(logs, n * sizeof(*p));
        if (!p) {
            pthread_mutex_unlock(&out_lock);
            free(log);
            return -ENOMEM;
        }
        logs = p;
        log_alloc = n;
    }
    logs[log_count++] = log;
    pthread_mutex_unlock(&out_lock);
    return 0;
}

int output_attach_pipes(int job_id, int out_fd, int err_fd)
{
    int fds[2] = {out_fd, err_fd};
    /* 읽기 끝을 논블로킹으로: poll 이 깨운 뒤 read 가 절대 멈추지 않도록 */
    for (int s = 0; s < 2; ++s) {
        int fl = fcntl(fds[s], F_GETFL);
        if (fl >= 0) fcntl(fds[s], F_SETFL, fl | O_NONBLOCK);
    }

    pthread_mutex_lock(&out_lock);
    JobLog *log = running ? find_log_locked(job_id) : NULL;
    if (!log || log->attached) {
        pthread_mutex_unlock(&out_lock);
        close(out_fd);                    /* 소유권을 받았으므로 실패 시에도 닫는다 */
        close(err_fd);
        return log ? -EBUSY : -ENOENT;
    }
    log->stream[OUTPUT_STDOUT].fd = out_fd;
    log->stream[OUTPUT_STDERR].fd = err_fd;
    log->attached = 1;
    pthread_mutex_unlock(&out_lock);
    wake_poll_thread('W');                /* poll 목록을 다시 만들도록 깨운다 */
    return 0;
}

void output_add_message(int job_id, const char *text)
{
    pthread_mutex_lock(&out_lock);
    JobLog *log = find_log_locked(job_id);
    if (log) {
        size_t len = strlen(text);
        if (len > PA_LOG_TEXT_MAX - 1) len = PA_LOG_TEXT_MAX - 1;
        push_record_locked(log, OUTPUT_STDERR, text, len);
    }
    pthread_mutex_unlock(&out_lock);
}

int output_job_drained(int job_id)
{
    int rc;
    pthread_mutex_lock(&out_lock);
    JobLog *log = find_log_locked(job_id);
    if (!log)
        rc = -ENOENT;
    else
        rc = log->stream[0].fd < 0 && log->stream[1].fd < 0 &&
             log->stream[0].pending_len == 0 && log->stream[1].pending_len == 0;
    pthread_mutex_unlock(&out_lock);
    return rc;
}

void output_notify_child_from_signal(void)
{
    /* 시그널 핸들러 안: write 는 async-signal-safe. errno 는 호출자가 보존한다. */
    int fd = wake_w;
    if (fd >= 0) {
        char c = 'C';
        ssize_t r = write(fd, &c, 1);
        (void)r;
    }
}

int output_get_log(int job_id, OutputLog *list, size_t cap)
{
    if (cap == 0) return 0;
    if (!list) return -EINVAL;

    pthread_mutex_lock(&out_lock);
    JobLog *log = find_log_locked(job_id);
    if (!log) {
        pthread_mutex_unlock(&out_lock);
        return -ENOENT;                   /* 이 프로그램이 등록한 작업이 아님 */
    }
    size_t n = log->count < cap ? log->count : cap;
    size_t skip = log->count - n;         /* 최근 n 개만, 오래된 것부터 */
    for (size_t i = 0; i < n; ++i)
        list[i] = log->records[(log->head + skip + i) % OUTPUT_LOG_CAPACITY];
    pthread_mutex_unlock(&out_lock);
    return (int)n;
}
