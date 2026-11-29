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
 * PID 재사용 방지 원칙
 *   kill() 과 waitpid() 는 항상 sched_lock 을 잡은 상태에서만 호출한다.
 *   자식은 waitpid 로 회수되기 전까지(좀비 상태 포함) PID 가 재사용되지 않으므로,
 *   "아직 회수하지 않은 우리 자식"에게만 시그널을 보내면 다른 프로세스를
 *   잘못 건드릴 수 없다. 외부에서 받은 PID 로는 어떤 제어도 하지 않는다.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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

extern char **environ;

/* 내부 작업 레코드: 공개 정보(JobInfo) + 실행에 필요한 비공개 정보 */
typedef struct {
    JobInfo info;               /* scheduler_get_jobs 로 복사되는 부분 */
    char **argv;                /* 깊은 복사한 인자 (실행 후 해제) */
    char *path;                 /* PATH 에서 찾아 둔 실행 파일 경로 */
    int stop_requested;         /* 사용자가 종료를 요청했는지 */
    int exec_errno;             /* exec 실패 시 errno, 성공이면 0 */
    struct timespec kill_deadline; /* 이 시각까지 안 죽으면 SIGKILL */
    int killed;                 /* SIGKILL 을 이미 보냈는지 */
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
    j->info.status = JOB_FAILED;
    j->info.exit_code = 127;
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
    j->info.status = JOB_RUNNING;
    if (n == (ssize_t)sizeof(child_errno)) {
        /* 자식은 곧 _exit(127) 한다. 회수는 일반 경로(reap)에서 처리한다. */
        char msg[160], ebuf[96];
        j->exec_errno = child_errno;
        snprintf(msg, sizeof(msg), "[aquarium] exec failed: %s",
                 strerror_r(child_errno, ebuf, sizeof(ebuf)));
        output_add_message(j->info.job_id, msg);
    }
    /* 읽기 끝 소유권을 output 모듈로 넘긴다 (실패 시 output 이 닫음) */
    output_attach_pipes(j->info.job_id, outp[0], errp[0]);
    release_exec_data(j);       /* 실행이 끝났으니 인자 복사본은 더 필요 없다 */
}

/* 대기 작업 중 다음 실행할 작업: 우선순위 숫자가 가장 작은 것, 같으면 먼저 등록된 것.
 * job_id 가 등록 순서대로 증가하므로 앞에서부터 찾고 "더 작을 때만" 교체하면 FIFO 가 된다. */
static Job *pick_next_locked(void)
{
    Job *best = NULL;
    for (size_t i = 0; i < job_count; ++i) {
        Job *j = jobs[i];
        if (j->info.status != JOB_QUEUED) continue;
        if (!best || j->info.priority < best->info.priority)
            best = j;
    }
    return best;
}

/* ---------- 자식 회수와 상태 갱신 ---------- */

static void apply_wait_status_locked(Job *j, int st)
{
    if (WIFSTOPPED(st)) {                   /* SIGSTOP 등으로 실제로 멈춤 */
        if (j->info.status == JOB_RUNNING) j->info.status = JOB_PAUSED;
        return;
    }
    if (WIFCONTINUED(st)) {                 /* SIGCONT 로 실제로 재개 */
        if (j->info.status == JOB_PAUSED) j->info.status = JOB_RUNNING;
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
        j->info.status = JOB_CANCELED;      /* 사용자가 중지한 작업 */
    else if (j->exec_errno || j->info.term_signal || j->info.exit_code != 0)
        j->info.status = JOB_FAILED;        /* 실행 실패, 비정상 종료 코드, 시그널 종료 */
    else
        j->info.status = JOB_FINISHED;      /* exit(0) */
}

/* 실행 중인 우리 자식들만 WNOHANG 으로 확인한다 (waitpid(-1) 은 쓰지 않음:
 * 다른 모듈의 자식을 가로채지 않기 위해). */
static void reap_children_locked(void)
{
    for (size_t i = 0; i < job_count; ++i) {
        Job *j = jobs[i];
        if (!is_active(j)) continue;
        for (;;) {
            int st;
            pid_t r = waitpid(j->info.pid, &st, WNOHANG | WUNTRACED | WCONTINUED);
            if (r == 0) break;              /* 변화 없음 */
            if (r < 0) {
                if (errno == EINTR) continue;
                /* ECHILD: 누군가 이미 회수함 (정상 경로에서는 발생하지 않음) */
                j->info.status = j->stop_requested ? JOB_CANCELED : JOB_FAILED;
                break;
            }
            apply_wait_status_locked(j, st);
            if (!is_active(j)) break;       /* 종료됨 */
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
            signal_job_locked(j, SIGKILL);
            j->killed = 1;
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
    j->info.status = JOB_STOPPING;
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

    int rc = output_start(on_child_event);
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
            j->info.status = JOB_CANCELED;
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
    job_count = job_alloc = 0;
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
    jobs[job_count++] = j;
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
        j->info.status = JOB_PAUSED;     /* 실제 정지는 waitpid(WUNTRACED) 로도 확인됨 */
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
        j->info.status = JOB_RUNNING;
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
        j->info.status = JOB_CANCELED;
        release_exec_data(j);
    } else if (j->info.status == JOB_RUNNING || j->info.status == JOB_PAUSED) {
        rc = request_terminate_locked(j, SCHEDULER_STOP_GRACE_MS);
    } else if (j->info.status == JOB_STOPPING) {
        /* 이미 종료 요청 중인데 한 번 더 요청하면 즉시 강제 종료 */
        if (!j->killed) {
            rc = signal_job_locked(j, SIGKILL);
            if (rc == 0) j->killed = 1;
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
    /* 작업이 cap 보다 많으면 가장 최근 cap 개를 job_id 오름차순으로 복사 */
    size_t n = job_count < cap ? job_count : cap;
    size_t first = job_count - n;
    for (size_t i = 0; i < n; ++i)
        list[i] = jobs[first + i]->info;
    pthread_mutex_unlock(&sched_lock);
    return (int)n;
}
