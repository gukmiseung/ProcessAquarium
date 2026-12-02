/*
 * scheduler.c - 작업 등록, 우선순위 스케줄링, 프로세스 실행/제어 (B 담당)
 *
 * 스레드 구조 (이 모듈이 생성/종료를 모두 관리)
 *   - scheduler worker : 대기 큐에서 작업을 꺼내 fork/exec, 자식 회수(waitpid),
 *                        종료 요청 후 유예 시간이 지나면 SIGKILL.
 *                        condition variable 로 잠들어 있다가 필요할 때만 깨어난다.
 *   - output poll worker (output.c) : 파이프 출력 수집 + SIGCHLD 알림 전달.
 *
 * 깨어나는 경로
 *   scheduler_add_job / scheduler_stop_job / scheduler_stop  -> pthread_cond_signal
 *   자식 종료/정지/재개 -> SIGCHLD 핸들러가 wake pipe 에 1바이트 write
 *     -> output poll 스레드가 poll 로 감지 -> on_child_event() 가 cond_signal
 *   (시그널 핸들러에서는 pthread 함수를 쓸 수 없으므로 self-pipe 방식을 사용)
 *
 * 작업 이력/시간
 *   상태가 바뀌는 곳은 모두 set_status_locked() 한 곳을 거친다. 여기서 시작/종료 시각을
 *   기록하고, 파일 로그가 켜져 있으면 history.log 에 쓸 한 줄을 만들어 큐에 넣는다
 *   (실제 파일 쓰기는 output.c 의 file writer 스레드가 하므로 잠금 안에서 디스크 I/O 없음).
 *
 * PID 재사용 방지 원칙
 *   kill() 과 waitpid() 는 항상 sched_lock 을 잡은 상태에서만 호출한다.
 *   자식은 waitpid 로 회수되기 전까지(좀비 상태 포함) PID 가 재사용되지 않으므로,
 *   "아직 회수하지 않은 우리 자식"에게만 시그널을 보내면 다른 프로세스를
 *   잘못 건드릴 수 없다. 외부에서 받은 PID 로는 어떤 제어도 하지 않는다.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "scheduler.h"
#include "output.h"
#include "output_internal.h"
#include <stdbool.h>

extern char **environ;

/* 내부 작업 레코드: 공개 정보(JobInfo) + 실행에 필요한 비공개 정보 */
typedef struct {
    size_t profile;
    SchedulerDecision decision;
    JobInfo info;               /* scheduler_get_jobs 로 복사되는 부분 */
    char **argv;                /* 깊은 복사한 인자 (실행 후 해제) */
    char *path;                 /* PATH 에서 찾아 둔 실행 파일 경로 */
    int stop_requested;         /* 사용자가 종료를 요청했는지 */
    int exec_errno;             /* exec 실패 시 errno, 성공이면 0 */
    struct timespec kill_deadline; /* 이 시각까지 안 죽으면 SIGKILL */
    int killed;                 /* SIGKILL 을 이미 보냈는지 */
    /* 시간 기록: *_rt 는 표시용 실제 시각, *_mono 는 경과 시간 계산용 */
    struct timespec submit_rt, start_rt, end_rt;
    struct timespec submit_mono, start_mono, end_mono, pause_mono;
    double paused_total;        /* 지금까지 일시정지 상태였던 총 시간(초) */
} Job;

static pthread_mutex_t sched_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sched_cond;
static pthread_t sched_thread;
static int started;             /* scheduler_start 성공 후 1 */
static int shutting_down;       /* scheduler_stop 진행 중 */
static int child_event;         /* SIGCHLD 이후 아직 waitpid 하지 않음 */
static size_t max_slots;        /* 동시 실행 가능 작업 수 */
static Job **jobs;              /* job_id = index + 1, 이력도 계속 보관 */
static size_t job_count, job_alloc;
static struct sigaction old_sigchld;
static char log_base[PATH_MAX] = SCHEDULER_DEFAULT_LOG_DIR; /* "" 이면 파일 로그 끔 */
static char run_dir[PATH_MAX];  /* 이번 실행의 로그 디렉터리, 실패/꺼짐이면 "" */
static int run_dir_errno;       /* 로그 디렉터리를 만들지 못한 이유 */

/* ---------- 작은 보조 함수들 ---------- */

static struct timespec deadline_after_ms(long ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

static int ts_before(const struct timespec *a, const struct timespec *b)
{
    return a->tv_sec < b->tv_sec || (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}

static double mono_diff(const struct timespec *from, const struct timespec *to)
{
    return (double)(to->tv_sec - from->tv_sec) + (double)(to->tv_nsec - from->tv_nsec) / 1e9;
}

/* A profile is shared by identical argv vectors during one scheduler session. */
typedef struct {
    int64_t recent[5], median;
    size_t samples, cursor;
} RuntimeProfile;

static RuntimeProfile profiles[SCHEDULER_MAX_JOBS];
static int64_t sorted_times[SCHEDULER_MAX_JOBS];
static size_t time_count;

static int64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool same_command(char **a, char **b)
{
    while (*a && *b && strcmp(*a, *b) == 0) { ++a; ++b; }
    return !*a && !*b;
}

static int64_t median(const int64_t *sorted, size_t count)
{
    return (sorted[(count - 1) / 2] + sorted[count / 2]) / 2;
}

static void insert_sorted(int64_t *values, size_t count, int64_t value)
{
    while (count && values[count - 1] > value) {
        values[count] = values[count - 1];
        --count;
    }
    values[count] = value;
}

static void record_runtime(Job *job)
{
    int64_t elapsed = (int64_t)(1000 * mono_diff(&job->start_mono, &job->end_mono));
    if (elapsed < 1) elapsed = 1;
    RuntimeProfile *profile = &profiles[job->profile];
    profile->recent[profile->cursor] = elapsed;
    profile->cursor = (profile->cursor + 1) % 5;
    if (profile->samples < 5) ++profile->samples;
    int64_t sorted[5];
    for (size_t i = 0; i < profile->samples; ++i)
        insert_sorted(sorted, i, profile->recent[i]);
    profile->median = median(sorted, profile->samples);
    insert_sorted(sorted_times, time_count++, elapsed);
}

static SchedulerDecision evaluate(const Job *job, int64_t now)
{
    RuntimeProfile *profile = &profiles[job->profile];
    SchedulerDecision d = {.wait_ms = now - ((int64_t)job->submit_mono.tv_sec * 1000 + job->submit_mono.tv_nsec / 1000000)};
    d.samples = profile->samples;
    d.estimate_ms = profile->median;
    if (!d.samples && time_count) {
        d.global_estimate = 1;
        d.estimate_ms = median(sorted_times, time_count);
        d.samples = time_count;
    }
    d.protected_wait = d.wait_ms >= 30000;
    if (d.estimate_ms) d.ratio = 1.0 + (double)d.wait_ms / d.estimate_ms;
    return d;
}

/* Candidates are visited in registration order. Strict comparison keeps FIFO ties. */
static bool outranks(SchedulerDecision a, SchedulerDecision b)
{
    if (a.protected_wait != b.protected_wait) return a.protected_wait;
    return !a.protected_wait && a.ratio > b.ratio;
}

static int is_set(const struct timespec *t)
{
    return t->tv_sec != 0 || t->tv_nsec != 0;
}

static const char *status_name(JobStatus s)
{
    static const char *const names[] = {"QUEUED", "RUNNING", "PAUSED", "STOPPING",
                                        "FINISHED", "FAILED", "CANCELED"};
    return (s >= JOB_QUEUED && s <= JOB_CANCELED) ? names[s] : "UNKNOWN";
}

static Job *find_job_locked(int job_id)
{
    if (job_id <= 0 || (size_t)job_id > job_count) return NULL;
    return jobs[job_id - 1];
}

/* 실행 슬롯을 차지하는 상태인지 (일시정지도 슬롯을 차지: 재개 시 한도 초과 방지) */
static int is_active(const Job *j)
{
    JobStatus s = j->info.status;
    return s == JOB_RUNNING || s == JOB_PAUSED || s == JOB_STOPPING;
}

static size_t active_count_locked(void)
{
    size_t n = 0;
    for (size_t i = 0; i < job_count; ++i)
        if (is_active(jobs[i])) ++n;
    return n;
}

static int is_terminal(JobStatus s)
{
    return s == JOB_FINISHED || s == JOB_FAILED || s == JOB_CANCELED;
}

/* 작업의 시간 정보를 계산한다 (sched_lock 필요). 진행 중이면 "지금"까지로 계산. */
static void compute_times_locked(const Job *j, JobTimes *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    t->submit_time = j->submit_rt;
    t->start_time = j->start_rt;
    t->end_time = j->end_rt;
    const struct timespec *end = is_set(&j->end_mono) ? &j->end_mono : &now;
    if (is_set(&j->start_mono)) {
        t->wait_seconds = mono_diff(&j->submit_mono, &j->start_mono);
        t->run_seconds = mono_diff(&j->start_mono, end);
    } else {
        t->wait_seconds = mono_diff(&j->submit_mono, end);
        t->run_seconds = 0;
    }
    t->paused_seconds = j->paused_total;
    if (j->info.status == JOB_PAUSED)   /* 지금도 정지 중이면 진행 중인 구간 포함 */
        t->paused_seconds += mono_diff(&j->pause_mono, &now);
}

/* history.log 에 한 줄 기록 (큐에 넣기만 함). 예:
 * 2026-11-29 16:20:01.123 job=3 event=END status=FINISHED pid=1234 exit=0 signal=0 wait=0.002s run=1.234s paused=0.000s */
static void log_event_locked(const Job *j, const char *event)
{
    if (!output_file_logging_enabled()) return;
    char line[PA_COMMAND_MAX + 256], when[32];
    struct timespec now;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &now);
    localtime_r(&now.tv_sec, &tm);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);

    int n = snprintf(line, sizeof(line), "%s.%03ld job=%d event=%s status=%s pid=%d",
                     when, now.tv_nsec / 1000000, j->info.job_id, event,
                     status_name(j->info.status), (int)j->info.pid);
    if (n < 0 || (size_t)n >= sizeof(line)) return;
    size_t len = (size_t)n;
    if (!strcmp(event, "SUBMIT")) {
        n = snprintf(line + len, sizeof(line) - len, " priority=%d cmd=%s",
                     j->info.priority, j->info.command);
    } else if (!strcmp(event, "START")) {
        JobTimes t;
        compute_times_locked(j, &t);
        n = snprintf(line + len, sizeof(line) - len, " wait=%.3fs", t.wait_seconds);
    } else if (!strcmp(event, "END")) {
        JobTimes t;
        compute_times_locked(j, &t);
        n = snprintf(line + len, sizeof(line) - len,
                     " exit=%d signal=%d wait=%.3fs run=%.3fs paused=%.3fs",
                     j->info.exit_code, j->info.term_signal,
                     t.wait_seconds, t.run_seconds, t.paused_seconds);
    } else {
        n = 0;
    }
    if (n > 0) len += (size_t)n;
    if (len > sizeof(line) - 2) len = sizeof(line) - 2;   /* 잘렸으면 개행 자리 확보 */
    line[len++] = '\n';
    line[len] = '\0';
    output_log_event(line);
}

/* 모든 상태 변경은 이 함수를 거친다: 시간 기록 + 이력 이벤트. (sched_lock 필요) */
static void set_status_locked(Job *j, JobStatus s)
{
    JobStatus old = j->info.status;
    if (old == s) return;
    struct timespec mono, rt;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    clock_gettime(CLOCK_REALTIME, &rt);

    if (old == JOB_QUEUED && s != JOB_QUEUED && !is_terminal(s)) {
        j->start_mono = mono;           /* 실제 실행 시작 */
        j->start_rt = rt;
    }
    if (old == JOB_PAUSED)              /* 정지 구간 종료 */
        j->paused_total += mono_diff(&j->pause_mono, &mono);
    if (s == JOB_PAUSED)
        j->pause_mono = mono;
    if (is_terminal(s)) {
        j->end_mono = mono;
        j->end_rt = rt;
    }
    j->info.status = s;

    const char *ev;
    if (is_terminal(s)) ev = "END";
    else if (s == JOB_RUNNING) ev = (old == JOB_PAUSED) ? "RESUME" : "START";
    else if (s == JOB_PAUSED) ev = "PAUSE";
    else if (s == JOB_STOPPING) ev = "STOP";
    else ev = "STATE";
    log_event_locked(j, ev);
}

static void free_argv(char **argv)
{
    if (!argv) return;
    for (size_t i = 0; argv[i]; ++i) free(argv[i]);
    free(argv);
}

static void release_exec_data(Job *j)
{
    free_argv(j->argv);
    free(j->path);
    j->argv = NULL;
    j->path = NULL;
}

/* 우리가 만든 자식의 프로세스 그룹 전체에 시그널 (손자 프로세스까지 함께 제어).
 * 반드시 sched_lock 안에서, 아직 회수하지 않은 작업에 대해서만 호출한다. */
static int signal_job_locked(Job *j, int sig)
{
    if (j->info.pid <= 0 || !is_active(j)) return -ESRCH;
    if (kill(-j->info.pid, sig) == 0) return 0;
    /* setpgid 가 실패한 극히 드문 경우를 대비해 자식 하나에만 보낸다 */
    if (kill(j->info.pid, sig) == 0) return 0;
    return -errno;
}

/* argv 를 사람이 읽을 수 있는 명령 문자열로 만든다 (UI 표시용, 셸 실행에 쓰지 않음) */
static void build_command_string(char *dst, size_t cap, char *const argv[])
{
    size_t len = 0;
    dst[0] = '\0';
    for (size_t i = 0; argv[i] && len + 1 < cap; ++i) {
        int quote = argv[i][0] == '\0' || strpbrk(argv[i], " \t") != NULL;
        int n = snprintf(dst + len, cap - len, "%s%s%s%s", i ? " " : "",
                         quote ? "\"" : "", argv[i], quote ? "\"" : "");
        if (n < 0) break;
        len += (size_t)n;
    }
    if (len >= cap && cap > 4)            /* 잘렸으면 끝을 ... 로 표시 */
        memcpy(dst + cap - 4, "...", 4);
}

/*
 * 실행 파일 경로를 부모에서 미리 찾는다.
 * 멀티스레드 프로그램에서 fork 후 자식은 async-signal-safe 함수만 써야 하는데,
 * execvp 의 PATH 탐색은 그 목록에 없으므로 경로를 미리 결정하고 자식은 execve 만 호출한다.
 * 성공 시 malloc 된 경로, 실패 시 NULL 과 *err 설정.
 */
static char *resolve_executable(const char *name, int *err)
{
    struct stat st;
    if (strchr(name, '/')) {
        if (stat(name, &st) < 0) { *err = errno; return NULL; }
        if (!S_ISREG(st.st_mode) || access(name, X_OK) < 0) { *err = EACCES; return NULL; }
        char *p = strdup(name);
        if (!p) *err = ENOMEM;
        return p;
    }

    const char *env = getenv("PATH");
    const char *path = (env && *env) ? env : "/usr/local/bin:/usr/bin:/bin";
    int saw_eacces = 0;
    size_t name_len = strlen(name);
    while (*path) {
        const char *colon = strchr(path, ':');
        size_t dir_len = colon ? (size_t)(colon - path) : strlen(path);
        char *cand = malloc(dir_len + name_len + 3);
        if (!cand) { *err = ENOMEM; return NULL; }
        if (dir_len == 0) {
            strcpy(cand, "./");           /* 빈 항목은 현재 디렉터리 */
        } else {
            memcpy(cand, path, dir_len);
            cand[dir_len] = '/';
            cand[dir_len + 1] = '\0';
        }
        strcat(cand, name);
        if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
            if (access(cand, X_OK) == 0) return cand;
            saw_eacces = 1;
        }
        free(cand);
        path += dir_len;
        if (*path == ':') ++path;
    }
    *err = saw_eacces ? EACCES : ENOENT;
    return NULL;
}

/* ---------- 자식 프로세스 실행 ---------- */

/*
 * fork 된 자식에서만 실행된다. 여기서는 async-signal-safe 함수만 사용한다
 * (setpgid, open, dup2, close_range, sigaction, sigprocmask, execve, write, _exit).
 * malloc/printf/mutex 는 부모의 다른 스레드가 잡고 있던 잠금 때문에
 * 교착될 수 있으므로 절대 호출하지 않는다.
 */
static void child_exec(const Job *j, int out_w, int err_w, int errpipe_w)
{
    /* 자신만의 프로세스 그룹: 일시정지/종료 시그널을 손자까지 한 번에 보내기 위함.
     * 또한 터미널의 Ctrl+C 가 작업에 직접 전달되지 않는다. */
    setpgid(0, 0);

    /* stdin 은 /dev/null: 백그라운드 그룹에서 터미널을 읽다 SIGTTIN 으로 멈추는 것 방지 */
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        if (devnull != STDIN_FILENO) close(devnull);
    }
    /* stdout/stderr 를 파이프 쓰기 끝으로 바꾼다. dup2 된 FD 는 CLOEXEC 가 해제된다. */
    if (dup2(out_w, STDOUT_FILENO) < 0 || dup2(err_w, STDERR_FILENO) < 0)
        goto fail;
    /* 그 외 3번 이상 FD 는 exec 시 모두 닫히도록 표시 (다른 팀원 모듈이 연 FD 누수 방지).
     * errpipe_w 도 CLOEXEC 이므로 exec 성공 시 자동으로 닫혀 부모가 EOF 를 받는다. */
    close_range(3, ~0U, CLOSE_RANGE_CLOEXEC);

    /* 부모(UI 등)가 바꿔 놓았을 수 있는 시그널 설정을 기본값으로 되돌린다.
     * 핸들러는 exec 시 자동 초기화되지만 SIG_IGN 과 시그널 마스크는 상속되기 때문. */
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    const int sigs[] = {SIGPIPE, SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGCHLD,
                        SIGTSTP, SIGTTIN, SIGTTOU, SIGUSR1, SIGUSR2};
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); ++i)
        sigaction(sigs[i], &dfl, NULL);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);

    execve(j->path, j->argv, environ);
fail:;
    /* exec 실패: errno 를 부모에게 알리고 종료 (stdio 버퍼를 비우지 않도록 _exit) */
    int e = errno;
    ssize_t r = write(errpipe_w, &e, sizeof(e));
    (void)r;
    _exit(127);
}

static void close_pair(int p[2])
{
    if (p[0] >= 0) close(p[0]);
    if (p[1] >= 0) close(p[1]);
    p[0] = p[1] = -1;
}

/* 실행 실패(fork 불가 등)를 작업 상태에 반영 */
static void mark_launch_failed_locked(Job *j, int err)
{
    char msg[160], ebuf[96];
    snprintf(msg, sizeof(msg), "[aquarium] failed to start: %s",
             strerror_r(err, ebuf, sizeof(ebuf)));
    output_add_message(j->info.job_id, msg);
    j->info.exit_code = 127;
    set_status_locked(j, JOB_FAILED);
    release_exec_data(j);
}

/*
 * 대기 중 작업 하나를 실제 프로세스로 실행한다. (sched_lock 필요)
 * 잠금을 잡은 채 fork 하지만, 자식은 그 잠금을 전혀 사용하지 않으므로 안전하다.
 */
static void launch_job_locked(Job *j)
{
    int outp[2] = {-1, -1}, errp[2] = {-1, -1}, ep[2] = {-1, -1};

    /* 모든 파이프를 O_CLOEXEC 로: 다른 작업 자식에게 FD 가 새어 나가면
     * 그 자식이 살아 있는 동안 EOF 가 오지 않는 문제가 생긴다. */
    if (pipe2(outp, O_CLOEXEC) < 0 || pipe2(errp, O_CLOEXEC) < 0 ||
        pipe2(ep, O_CLOEXEC) < 0) {
        int e = errno;
        close_pair(outp);
        close_pair(errp);
        close_pair(ep);
        mark_launch_failed_locked(j, e);
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close_pair(outp);
        close_pair(errp);
        close_pair(ep);
        mark_launch_failed_locked(j, e);
        return;
    }
    if (pid == 0)
        child_exec(j, outp[1], errp[1], ep[1]);   /* 돌아오지 않음 */

    /* ---- 부모 ---- */
    setpgid(pid, pid);          /* 자식과 경쟁 조건 없이 그룹을 확정 (실패해도 무방) */
    close(outp[1]);             /* 쓰기 끝은 자식만 갖는다: 그래야 자식 종료 시 EOF */
    close(errp[1]);
    close(ep[1]);

    /* exec 성공 여부 확인: 성공하면 CLOEXEC 로 ep 가 닫혀 read 가 0 을 반환 */
    int child_errno = 0;
    ssize_t n;
    do {
        n = read(ep[0], &child_errno, sizeof(child_errno));
    } while (n < 0 && errno == EINTR);
    close(ep[0]);

    j->info.pid = pid;
    set_status_locked(j, JOB_RUNNING);
    if (n == (ssize_t)sizeof(child_errno)) {
        /* 자식은 곧 _exit(127) 한다. 회수는 일반 경로(reap)에서 처리한다. */
        char msg[160], ebuf[96];
        j->exec_errno = child_errno;
        log_event_locked(j, "EXEC_FAILED");
        snprintf(msg, sizeof(msg), "[aquarium] exec failed: %s",
                 strerror_r(child_errno, ebuf, sizeof(ebuf)));
        output_add_message(j->info.job_id, msg);
    }
    /* 읽기 끝 소유권을 output 모듈로 넘긴다 (실패 시 output 이 닫음) */
    output_attach_pipes(j->info.job_id, outp[0], errp[0]);
    /* Keep argv as the exact history key until scheduler_stop. */
}

/* 대기 작업 중 다음 실행할 작업: 우선순위 숫자가 가장 작은 것, 같으면 먼저 등록된 것.
 * job_id 가 등록 순서대로 증가하므로 앞에서부터 찾고 "더 작을 때만" 교체하면 FIFO 가 된다. */
static Job *pick_next_locked(void)
{
    Job *best = NULL;
    int64_t now = monotonic_ms();
    for (size_t i = 0; i < job_count; ++i) {
        Job *j = jobs[i];
        if (j->info.status != JOB_QUEUED) continue;
        j->decision = evaluate(j, now);
        if (!best || (j->decision.protected_wait && !best->decision.protected_wait) ||
            (!best->decision.protected_wait &&
             (j->info.priority < best->info.priority ||
              (j->info.priority == SCHEDULER_AUTO_PRIORITY &&
               best->info.priority == SCHEDULER_AUTO_PRIORITY &&
               outranks(j->decision, best->decision)))))
            best = j;
    }
    return best;
}

/* ---------- 자식 회수와 상태 갱신 ---------- */

static void apply_wait_status_locked(Job *j, int st)
{
    if (WIFSTOPPED(st)) {                   /* SIGSTOP 등으로 실제로 멈춤 */
        if (j->info.status == JOB_RUNNING) set_status_locked(j, JOB_PAUSED);
        return;
    }
    if (WIFCONTINUED(st)) {                 /* SIGCONT 로 실제로 재개 */
        if (j->info.status == JOB_PAUSED) set_status_locked(j, JOB_RUNNING);
        return;
    }
    /* 여기부터는 종료: PID 는 기록용으로 남기지만 더 이상 시그널을 보내지 않는다 */
    if (WIFEXITED(st)) {
        j->info.exit_code = WEXITSTATUS(st);
        j->info.term_signal = 0;
    } else if (WIFSIGNALED(st)) {
        j->info.exit_code = -1;
        j->info.term_signal = WTERMSIG(st);
    }
    if (j->stop_requested)
        set_status_locked(j, JOB_CANCELED);     /* 사용자가 중지한 작업 */
    else if (j->exec_errno || j->info.term_signal || j->info.exit_code != 0)
        set_status_locked(j, JOB_FAILED);       /* 실행 실패, 비정상 종료 코드, 시그널 종료 */
    else
        set_status_locked(j, JOB_FINISHED);
    if (j->info.status == JOB_FINISHED && !j->paused_total && !shutting_down) record_runtime(j);
}

/*
 * 실행 중인 우리 자식들만 PID 를 지정해 확인한다 (waitpid(-1) 은 쓰지 않음:
 * 다른 모듈의 자식을 가로채지 않기 위해).
 *
 * 프로세스 그룹 정리: 사용자가 중지한 작업의 리더가 죽었어도 같은 그룹의 손자
 * 프로세스가 SIGTERM 을 무시하고 남아 있을 수 있다. 리더를 회수해 버리면 그 PID(=그룹 ID)가
 * 재사용될 수 있어 그룹 시그널이 위험해지므로, waitid(WNOWAIT) 로 "종료는 확인하되
 * 좀비 상태로 남겨 둔" 채 그룹 전체에 SIGKILL 을 보낸 다음 회수한다.
 * 좀비 리더가 PID 를 붙잡고 있는 동안에는 그 그룹 ID 가 다른 프로세스에 쓰이지 않는다.
 */
static void reap_children_locked(void)
{
    for (size_t i = 0; i < job_count; ++i) {
        Job *j = jobs[i];
        if (!is_active(j)) continue;
        for (;;) {
            int st;
            siginfo_t si;
            memset(&si, 0, sizeof(si));
            /* 1) 종료했는지 회수하지 않고 확인 */
            if (waitid(P_PID, (id_t)j->info.pid, &si, WEXITED | WNOHANG | WNOWAIT) < 0 &&
                errno == EINTR)
                continue;
            if (si.si_pid == j->info.pid) {
                if (j->stop_requested)
                    kill(-j->info.pid, SIGKILL);  /* 남은 그룹 구성원 정리 (리더는 좀비) */
                pid_t r;
                do {
                    r = waitpid(j->info.pid, &st, 0);   /* 이미 종료했으므로 바로 반환 */
                } while (r < 0 && errno == EINTR);
                if (r == j->info.pid) {
                    apply_wait_status_locked(j, st);
                    break;
                }
            } else {
                /* 2) 종료가 아니면 정지/재개 상태 변화만 확인 */
                pid_t r = waitpid(j->info.pid, &st, WNOHANG | WUNTRACED | WCONTINUED);
                if (r == 0) break;          /* 변화 없음 */
                if (r == j->info.pid) {
                    apply_wait_status_locked(j, st);
                    if (!is_active(j)) break;
                    continue;
                }
                if (errno == EINTR) continue;
            }
            /* ECHILD: 누군가 이미 회수함 (정상 경로에서는 발생하지 않음) */
            set_status_locked(j, j->stop_requested ? JOB_CANCELED : JOB_FAILED);
            break;
        }
    }
}

/* 종료 요청 후 유예 시간이 지난 작업에 SIGKILL. 가장 가까운 마감 시각을 돌려준다. */
static int escalate_kills_locked(struct timespec *next)
{
    struct timespec now;
    int have = 0;
    clock_gettime(CLOCK_MONOTONIC, &now);
    for (size_t i = 0; i < job_count; ++i) {
        Job *j = jobs[i];
        if (j->info.status != JOB_STOPPING || j->killed) continue;
        if (!ts_before(&now, &j->kill_deadline)) {
            signal_job_locked(j, SIGKILL);  /* 유예 시간 초과: 강제 종료 */
            j->killed = 1;
            log_event_locked(j, "KILL");
        } else if (!have || ts_before(&j->kill_deadline, next)) {
            *next = j->kill_deadline;
            have = 1;
        }
    }
    return have;
}

/* SIGTERM 을 보내고 STOPPING 상태로 전환. 정지된 프로세스는 SIGTERM 을 처리하지 못하므로
 * 곧바로 SIGCONT 도 보낸다. 유예 시간 뒤에도 살아 있으면 worker 가 SIGKILL 한다. */
static int request_terminate_locked(Job *j, long grace_ms)
{
    int rc = signal_job_locked(j, SIGTERM);
    if (rc < 0) return rc;
    signal_job_locked(j, SIGCONT);
    j->stop_requested = 1;
    set_status_locked(j, JOB_STOPPING);
    j->kill_deadline = deadline_after_ms(grace_ms);
    return 0;
}

/* ---------- worker 스레드 ---------- */

static void *scheduler_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&sched_lock);
    for (;;) {
        child_event = 0;
        reap_children_locked();

        /* 빈 슬롯이 있으면 대기 작업을 자동으로 실행 */
        if (!shutting_down) {
            size_t active = active_count_locked();
            Job *next;
            while (active < max_slots && (next = pick_next_locked()) != NULL) {
                launch_job_locked(next);
                if (is_active(next)) ++active;
            }
        }

        struct timespec deadline;
        int has_deadline = escalate_kills_locked(&deadline);

        if (shutting_down && active_count_locked() == 0)
            break;                          /* 모든 자식 회수 완료 */

        /* 할 일이 생길 때까지 잠든다 (busy waiting 없음).
         * child_event 는 잠금 밖에서 SIGCHLD 가 와도 신호를 놓치지 않게 하는 플래그. */
        if (!child_event) {
            if (has_deadline)
                pthread_cond_timedwait(&sched_cond, &sched_lock, &deadline);
            else
                pthread_cond_wait(&sched_cond, &sched_lock);
        }
    }
    pthread_mutex_unlock(&sched_lock);
    return NULL;
}

/* output poll 스레드가 SIGCHLD 를 감지하면 호출 */
static void on_child_event(void)
{
    pthread_mutex_lock(&sched_lock);
    child_event = 1;
    pthread_cond_signal(&sched_cond);
    pthread_mutex_unlock(&sched_lock);
}

static void sigchld_handler(int sig)
{
    (void)sig;
    int saved = errno;                      /* 핸들러가 errno 를 바꾸지 않도록 */
    output_notify_child_from_signal();
    errno = saved;
}

/* mkdir: 이미 있으면 성공으로 본다 */
static int make_dir(const char *path)
{
    if (mkdir(path, 0755) == 0 || errno == EEXIST) return 0;
    return -errno;
}

/* <log_base>/run-YYYYMMDD-HHMMSS-<pid>[-n]/ 를 만든다. 실패하면 run_dir 은 "" */
static void prepare_run_dir(void)
{
    run_dir[0] = '\0';
    run_dir_errno = ENOENT;
    if (!log_base[0]) return;               /* 사용자가 파일 로그를 끔 */

    int rc = make_dir(log_base);
    if (rc < 0) { run_dir_errno = -rc; return; }

    char stamp[32];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    for (int n = 0; n < 100; ++n) {         /* 같은 초에 재시작하면 -1, -2 ... 를 붙임 */
        char path[PATH_MAX];
        int len = n ? snprintf(path, sizeof(path), "%s/run-%s-%d-%d", log_base, stamp, (int)getpid(), n)
                    : snprintf(path, sizeof(path), "%s/run-%s-%d", log_base, stamp, (int)getpid());
        if (len < 0 || (size_t)len >= sizeof(path)) { run_dir_errno = ENAMETOOLONG; return; }
        if (mkdir(path, 0755) == 0) {       /* 새로 만든 경우만 사용 (이전 실행 덮어쓰기 방지) */
            memcpy(run_dir, path, (size_t)len + 1);
            run_dir_errno = 0;
            return;
        }
        if (errno != EEXIST) { run_dir_errno = errno; return; }
    }
    run_dir_errno = EEXIST;
}

/* ---------- 공개 인터페이스 ---------- */

int scheduler_start(size_t max_running)
{
    if (max_running == 0 || max_running > SCHEDULER_MAX_RUNNING_LIMIT)
        return -EINVAL;

    pthread_mutex_lock(&sched_lock);
    if (started) {
        pthread_mutex_unlock(&sched_lock);
        return -EALREADY;
    }

    /* timedwait 가 시스템 시간 변경의 영향을 받지 않도록 MONOTONIC 시계 사용 */
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&sched_cond, &ca);
    pthread_condattr_destroy(&ca);

    /* 파일 로그 디렉터리 준비 (mkdir 은 시작할 때 한 번만, 실패해도 스케줄러는 동작) */
    prepare_run_dir();
    int rc = output_start(on_child_event, run_dir[0] ? run_dir : NULL);
    if (rc < 0 && run_dir[0]) {         /* writer 스레드 문제라면 파일 로그 없이 재시도 */
        run_dir_errno = -rc;
        run_dir[0] = '\0';
        rc = output_start(on_child_event, NULL);
    }
    if (rc < 0) {
        pthread_cond_destroy(&sched_cond);
        pthread_mutex_unlock(&sched_lock);
        return rc;
    }

    /* SIGCHLD: 자식 종료/정지/재개를 알림받는다. SA_RESTART 로 다른 스레드의
     * read 등이 EINTR 로 끊기는 일을 줄인다. SA_NOCLDSTOP 은 쓰지 않는다
     * (정지/재개도 알아야 PAUSED/RUNNING 상태를 실제와 맞출 수 있음). */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    if (sigaction(SIGCHLD, &sa, &old_sigchld) < 0) {
        rc = -errno;
        pthread_cond_destroy(&sched_cond);
        pthread_mutex_unlock(&sched_lock);
        output_stop();          /* sched_lock 을 놓은 뒤 join (콜백과의 교착 방지) */
        return rc;
    }

    max_slots = max_running;
    shutting_down = 0;
    child_event = 0;
    rc = pthread_create(&sched_thread, NULL, scheduler_main, NULL);
    if (rc != 0) {
        sigaction(SIGCHLD, &old_sigchld, NULL);
        pthread_cond_destroy(&sched_cond);
        pthread_mutex_unlock(&sched_lock);
        output_stop();
        return -rc;
    }
    started = 1;
    pthread_mutex_unlock(&sched_lock);
    return 0;
}

void scheduler_stop(void)
{
    pthread_mutex_lock(&sched_lock);
    if (!started || shutting_down) {
        pthread_mutex_unlock(&sched_lock);
        return;
    }
    shutting_down = 1;
    /* 대기 작업은 취소, 실행/일시정지 작업은 SIGTERM(+SIGCONT) 후 유예 시간 뒤 SIGKILL */
    for (size_t i = 0; i < job_count; ++i) {
        Job *j = jobs[i];
        if (j->info.status == JOB_QUEUED) {
            set_status_locked(j, JOB_CANCELED);
            release_exec_data(j);
        } else if (j->info.status == JOB_RUNNING || j->info.status == JOB_PAUSED) {
            request_terminate_locked(j, SCHEDULER_SHUTDOWN_GRACE_MS);
        }
    }
    pthread_cond_signal(&sched_cond);
    pthread_mutex_unlock(&sched_lock);

    /* worker 는 모든 자식을 회수한 뒤에 끝난다. 이 동안 SIGCHLD 전달을 위해
     * output 스레드는 아직 살아 있어야 한다. */
    pthread_join(sched_thread, NULL);

    /* 이제 우리 자식이 없으므로 SIGCHLD 핸들러를 원래대로 되돌리고 출력 스레드 정리 */
    sigaction(SIGCHLD, &old_sigchld, NULL);
    output_stop();

    pthread_mutex_lock(&sched_lock);
    for (size_t i = 0; i < job_count; ++i) {
        release_exec_data(jobs[i]);
        free(jobs[i]);
    }
    free(jobs);
    jobs = NULL;
    job_count = job_alloc = time_count = 0;
    memset(profiles, 0, sizeof(profiles));
    pthread_cond_destroy(&sched_cond);
    started = 0;
    shutting_down = 0;
    pthread_mutex_unlock(&sched_lock);
}

int scheduler_add_job(const char *const argv[], int priority)
{
    if (!argv || !argv[0] || argv[0][0] == '\0')
        return -EINVAL;

    /* 1) 잠금 밖에서 인자 깊은 복사와 실행 파일 확인 (I/O 를 잠금 안에서 하지 않기) */
    size_t argc = 0;
    while (argv[argc]) {
        if (++argc > SCHEDULER_MAX_ARGS) return -E2BIG;
    }
    int err = 0;
    char *path = resolve_executable(argv[0], &err);
    if (!path) return -err;             /* -ENOENT: 명령 없음, -EACCES: 실행 권한 없음 */

    Job *j = calloc(1, sizeof(*j));
    char **copy = calloc(argc + 1, sizeof(char *));
    if (!j || !copy) {
        free(j);
        free(copy);
        free(path);
        return -ENOMEM;
    }
    for (size_t i = 0; i < argc; ++i) {
        copy[i] = strdup(argv[i]);
        if (!copy[i]) {
            free_argv(copy);
            free(path);
            free(j);
            return -ENOMEM;
        }
    }
    j->argv = copy;
    j->path = path;
    j->info.pid = 0;                    /* 실행 전 PID 는 0 */
    j->info.priority = priority;
    j->info.status = JOB_QUEUED;
    j->info.exit_code = -1;
    clock_gettime(CLOCK_REALTIME, &j->submit_rt);      /* 등록 시각 */
    clock_gettime(CLOCK_MONOTONIC, &j->submit_mono);
    j->info.term_signal = 0;
    build_command_string(j->info.command, sizeof(j->info.command), copy);

    /* 2) 잠금 안에서 ID 부여 후 목록에 추가하고 worker 를 깨운다 */
    pthread_mutex_lock(&sched_lock);
    int rc;
    if (!started || shutting_down) {
        rc = -ENODEV;
    } else if (job_count >= SCHEDULER_MAX_JOBS) {
        rc = -ENOSPC;
    } else {
        rc = 0;
        if (job_count == job_alloc) {
            size_t n = job_alloc ? job_alloc * 2 : 16;
            Job **p = realloc(jobs, n * sizeof(*p));
            if (!p) rc = -ENOMEM;
            else { jobs = p; job_alloc = n; }
        }
    }
    if (rc == 0) {
        j->info.job_id = (int)job_count + 1;
        rc = output_add_job(j->info.job_id);   /* 대기 중에도 빈 로그 조회 가능 */
    }
    if (rc < 0) {
        pthread_mutex_unlock(&sched_lock);
        release_exec_data(j);
        free(j);
        return rc;
    }
    j->profile = job_count;
    for (size_t i = 0; i < job_count; ++i) {
        if (jobs[i]->argv && same_command(jobs[i]->argv, j->argv)) {
            j->profile = jobs[i]->profile;
            break;
        }
    }
    jobs[job_count++] = j;
    log_event_locked(j, "SUBMIT");
    pthread_cond_signal(&sched_cond);
    pthread_mutex_unlock(&sched_lock);
    return j->info.job_id;
}

int scheduler_pause_job(int job_id)
{
    pthread_mutex_lock(&sched_lock);
    Job *j = started ? find_job_locked(job_id) : NULL;
    int rc;
    if (!j)
        rc = -ENOENT;
    else if (j->info.status != JOB_RUNNING)
        rc = -EINVAL;                    /* 실행 중인 작업만 일시정지 가능 */
    else if ((rc = signal_job_locked(j, SIGSTOP)) == 0)
        set_status_locked(j, JOB_PAUSED);  /* 실제 정지는 waitpid(WUNTRACED) 로도 확인됨 */
    pthread_mutex_unlock(&sched_lock);
    return rc;
}

int scheduler_resume_job(int job_id)
{
    pthread_mutex_lock(&sched_lock);
    Job *j = started ? find_job_locked(job_id) : NULL;
    int rc;
    if (!j)
        rc = -ENOENT;
    else if (j->info.status != JOB_PAUSED)
        rc = -EINVAL;
    else if ((rc = signal_job_locked(j, SIGCONT)) == 0)
        set_status_locked(j, JOB_RUNNING);
    pthread_mutex_unlock(&sched_lock);
    return rc;
}

int scheduler_stop_job(int job_id)
{
    pthread_mutex_lock(&sched_lock);
    Job *j = started ? find_job_locked(job_id) : NULL;
    int rc = 0;
    if (!j) {
        rc = -ENOENT;
    } else if (j->info.status == JOB_QUEUED) {
        /* 대기 중 작업 취소: 프로세스가 없으므로 상태만 바꾼다 */
        set_status_locked(j, JOB_CANCELED);
        release_exec_data(j);
    } else if (j->info.status == JOB_RUNNING || j->info.status == JOB_PAUSED) {
        rc = request_terminate_locked(j, SCHEDULER_STOP_GRACE_MS);
    } else if (j->info.status == JOB_STOPPING) {
        /* 이미 종료 요청 중인데 한 번 더 요청하면 즉시 강제 종료 */
        if (!j->killed) {
            rc = signal_job_locked(j, SIGKILL);
            if (rc == 0) {
                j->killed = 1;
                log_event_locked(j, "KILL");
            }
        }
    } else {
        rc = -EINVAL;                    /* 이미 끝난 작업 */
    }
    if (rc == 0) pthread_cond_signal(&sched_cond);   /* 마감 시각 재계산 */
    pthread_mutex_unlock(&sched_lock);
    return rc;
}

int scheduler_get_jobs(JobInfo *list, size_t cap)
{
    if (cap == 0) return 0;
    if (!list) return -EINVAL;
    pthread_mutex_lock(&sched_lock);
    /* 목록이 cap 에 들어가면 전부 복사. 넘치면 끝나지 않은 작업을 우선 포함하고
     * 남는 자리를 최근 종료 작업으로 채운다. 결과는 항상 job_id 오름차순. */
    size_t live = 0;
    for (size_t i = 0; i < job_count; ++i)
        if (!is_terminal(jobs[i]->info.status)) ++live;
    size_t done_total = job_count - live;
    size_t done_keep = live >= cap ? 0 : cap - live;
    if (done_keep > done_total) done_keep = done_total;
    size_t done_skip = done_total - done_keep;      /* 가장 오래된 종료 작업부터 생략 */

    size_t n = 0;
    for (size_t i = 0; i < job_count && n < cap; ++i) {
        if (is_terminal(jobs[i]->info.status) && done_skip > 0) {
            --done_skip;
            continue;
        }
        list[n++] = jobs[i]->info;
    }
    pthread_mutex_unlock(&sched_lock);
    return (int)n;
}

int scheduler_get_job_times(int job_id, JobTimes *out)
{
    if (!out) return -EINVAL;
    pthread_mutex_lock(&sched_lock);
    Job *j = started ? find_job_locked(job_id) : NULL;
    if (j) compute_times_locked(j, out);
    pthread_mutex_unlock(&sched_lock);
    return j ? 0 : -ENOENT;
}

int scheduler_set_log_dir(const char *dir)
{
    if (dir && (!dir[0] || strlen(dir) >= sizeof(log_base) - 64))
        return dir[0] ? -ENAMETOOLONG : -EINVAL;
    pthread_mutex_lock(&sched_lock);
    int rc = 0;
    if (started)
        rc = -EBUSY;                         /* 실행 중에는 바꿀 수 없음 */
    else if (dir)
        strcpy(log_base, dir);
    else
        log_base[0] = '\0';                  /* NULL: 파일 로그 끔 */
    pthread_mutex_unlock(&sched_lock);
    return rc;
}

int scheduler_get_log_dir(char *buf, size_t cap)
{
    if (!buf || cap == 0) return -EINVAL;
    pthread_mutex_lock(&sched_lock);
    int rc;
    size_t len = strlen(run_dir);
    if (!started || len == 0)
        rc = -ENOENT;
    else if (len + 1 > cap)
        rc = -ERANGE;
    else {
        memcpy(buf, run_dir, len + 1);
        rc = 0;
    }
    pthread_mutex_unlock(&sched_lock);
    return rc;
}
int scheduler_get_decision(int id, SchedulerDecision *decision)
{
    if (!decision) return -EINVAL;
    pthread_mutex_lock(&sched_lock);
    Job *job = find_job_locked(id);
    if (job) *decision = job->info.status == JOB_QUEUED
        ? evaluate(job, monotonic_ms()) : job->decision;
    pthread_mutex_unlock(&sched_lock);
    return job ? 0 : -ENOENT;
}
