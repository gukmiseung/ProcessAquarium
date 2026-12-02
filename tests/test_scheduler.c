/*
 * test_scheduler.c - 스케줄러/출력 수집 모듈 독립 테스트 (make test-scheduler)
 *
 * UI/모니터 없이 실제 자식 프로세스를 실행해 동작을 검증한다.
 * 테스트용 자식 프로그램은 별도 파일 없이 이 실행 파일 자신을
 * "--child <mode> ..." 인자로 다시 실행해서 사용한다 (Makefile 수정 불필요).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <ftw.h>
#include <errno.h>
#include <fcntl.h>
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
#include "../src/output_internal.h"

/* ====================== 테스트용 자식 프로그램 ====================== */

static void sleep_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static int child_main(int argc, char **argv)
{
    const char *mode = argv[2];
    if (!strcmp(mode, "out")) {                 /* out TEXT */
        printf("%s\n", argv[3]);
        return 0;
    }
    if (!strcmp(mode, "both")) {                /* stdout/stderr 교대로 */
        for (int i = 1; i <= 3; ++i) {
            printf("out-%d\n", i);
            fflush(stdout);
            fprintf(stderr, "err-%d\n", i);
        }
        return 0;
    }
    if (!strcmp(mode, "exit")) return atoi(argv[3]);
    if (!strcmp(mode, "signal")) {
        signal(atoi(argv[3]), SIG_DFL);
        raise(atoi(argv[3]));
        return 99;
    }
    if (!strcmp(mode, "sleep")) {
        sleep_ms(atol(argv[3]));
        return 0;
    }
    if (!strcmp(mode, "append")) {              /* append FILE LABEL [MS] */
        if (argc > 5) sleep_ms(atol(argv[5]));
        int fd = open(argv[3], O_WRONLY | O_APPEND | O_CREAT, 0644);
        if (fd < 0) return 2;
        dprintf(fd, "%s\n", argv[4]);
        close(fd);
        return 0;
    }
    if (!strcmp(mode, "tick")) {                /* tick COUNT MS */
        int n = atoi(argv[3]);
        for (int i = 0; i < n; ++i) {
            printf("tick %d\n", i);
            fflush(stdout);
            sleep_ms(atol(argv[4]));
        }
        return 0;
    }
    if (!strcmp(mode, "ignore-term")) {
        signal(SIGTERM, SIG_IGN);
        printf("ready\n");
        fflush(stdout);
        for (;;) pause();
    }
    if (!strcmp(mode, "flood")) {               /* flood N : N 줄을 최대한 빨리 */
        int n = atoi(argv[3]);
        for (int i = 0; i < n; ++i) printf("line %d\n", i);
        return 0;
    }
    if (!strcmp(mode, "labeled")) {             /* labeled LABEL N */
        int n = atoi(argv[4]);
        for (int i = 0; i < n; ++i) {
            printf("%s-o-%d\n", argv[3], i);
            fprintf(stderr, "%s-e-%d\n", argv[3], i);
            if (i % 50 == 0) { fflush(stdout); sleep_ms(2); }
        }
        return 0;
    }
    if (!strcmp(mode, "nonl")) {                /* 긴 줄 + 개행 없는 마지막 줄 */
        for (int i = 0; i < 1200; ++i) putchar('x');
        putchar('\n');
        printf("no-newline");
        return 0;
    }
    if (!strcmp(mode, "spawn-term")) {          /* 리더는 SIGTERM 에 죽고, 손자는 무시 */
        pid_t gc = fork();
        if (gc == 0) {
            signal(SIGTERM, SIG_IGN);
            printf("%d\n", (int)getpid());     /* 무시 설정 후 알림 (같은 stdout 파이프) */
            fflush(stdout);
            for (;;) pause();
        }
        for (;;) pause();
    }
    if (!strcmp(mode, "spawn")) {               /* 손자 프로세스를 만들고 기다림 */
        pid_t gc = fork();
        if (gc == 0) {
            for (;;) pause();
        }
        printf("%d\n", (int)gc);
        fflush(stdout);
        for (;;) pause();
    }
    fprintf(stderr, "unknown child mode %s\n", mode);
    return 3;
}

/* ====================== 테스트 도구 ====================== */

static int failures, checks;
static char self_path[4096];

#define CHECK(cond, ...) do {                                        \
    ++checks;                                                        \
    if (!(cond)) {                                                   \
        ++failures;                                                  \
        printf("    FAIL %s:%d: ", __FILE__, __LINE__);              \
        printf(__VA_ARGS__);                                         \
        printf("\n");                                                \
    }                                                                \
} while (0)

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int get_job(int id, JobInfo *out)
{
    static JobInfo list[SCHEDULER_MAX_JOBS];
    int n = scheduler_get_jobs(list, SCHEDULER_MAX_JOBS);
    for (int i = 0; i < n; ++i)
        if (list[i].job_id == id) { *out = list[i]; return 0; }
    return -1;
}

static int is_terminal(JobStatus s)
{
    return s == JOB_FINISHED || s == JOB_FAILED || s == JOB_CANCELED;
}

/* 작업이 끝나고(회수 완료) 출력까지 모두 수집될 때까지 대기 */
static int wait_done(int id, long timeout_ms, JobInfo *out)
{
    long long end = now_ms() + timeout_ms;
    JobInfo j;
    while (now_ms() < end) {
        if (get_job(id, &j) == 0 && is_terminal(j.status) && output_job_drained(id) == 1) {
            if (out) *out = j;
            return 0;
        }
        sleep_ms(5);
    }
    if (out && get_job(id, out) != 0) memset(out, 0, sizeof(*out));
    return -1;
}

static int wait_status(int id, JobStatus want, long timeout_ms)
{
    long long end = now_ms() + timeout_ms;
    JobInfo j;
    while (now_ms() < end) {
        if (get_job(id, &j) == 0 && j.status == want) return 0;
        sleep_ms(5);
    }
    return -1;
}

/* /proc/<pid>/stat 의 상태 문자 (R,S,T,Z...). 없으면 0 */
static char proc_state(pid_t pid)
{
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *p = strrchr(buf, ')');
    return (p && p[1] == ' ') ? p[2] : 0;
}

static int count_dir(const char *path)
{
    DIR *d = opendir(path);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.') ++n;
    closedir(d);
    return n;
}

static int log_has(int id, OutputStream stream, const char *text)
{
    static OutputLog logs[OUTPUT_LOG_CAPACITY];
    int n = output_get_log(id, logs, OUTPUT_LOG_CAPACITY);
    for (int i = 0; i < n; ++i)
        if (logs[i].stream == stream && !strcmp(logs[i].text, text)) return 1;
    return 0;
}

static int add_child(int priority, const char *a, const char *b, const char *c, const char *d)
{
    const char *argv[] = {self_path, "--child", a, b, c, d, NULL};
    return scheduler_add_job(argv, priority);
}

#define START(n) CHECK(scheduler_start(n) == 0, "scheduler_start(%d) failed", n)

/* ====================== 테스트 케이스 ====================== */

static void test_basic_run(void)
{
    START(3);
    int id = add_child(1, "out", "hello aquarium", NULL, NULL);
    CHECK(id > 0, "add_job returned %d", id);
    JobInfo j;
    CHECK(get_job(id, &j) == 0, "job not listed");
    JobInfo done;
    CHECK(wait_done(id, 3000, &done) == 0, "job did not finish (status %d)", done.status);
    CHECK(done.status == JOB_FINISHED, "status %d, want FINISHED", done.status);
    CHECK(done.exit_code == 0 && done.term_signal == 0, "exit %d sig %d", done.exit_code, done.term_signal);
    CHECK(done.pid > 0, "pid not recorded");
    CHECK(strstr(done.command, "hello aquarium") != NULL, "command string '%s'", done.command);
    CHECK(log_has(id, OUTPUT_STDOUT, "hello aquarium"), "stdout log missing");

    /* PATH 탐색: 슬래시 없는 명령 이름 */
    const char *echo[] = {"echo", "via", "PATH", NULL};
    int id2 = scheduler_add_job(echo, 0);
    CHECK(id2 > 0, "echo via PATH: %d", id2);
    CHECK(wait_done(id2, 3000, &done) == 0 && done.status == JOB_FINISHED, "echo status %d", done.status);
    CHECK(log_has(id2, OUTPUT_STDOUT, "via PATH"), "echo output missing");
    scheduler_stop();
}

static void test_stdout_stderr(void)
{
    START(3);
    int id = add_child(0, "both", NULL, NULL, NULL);
    JobInfo done;
    CHECK(wait_done(id, 3000, &done) == 0, "job did not finish");
    OutputLog logs[32];
    int n = output_get_log(id, logs, 32);
    CHECK(n == 6, "log count %d, want 6", n);
    int ok_stream = 1, ok_seq = 1;
    for (int i = 0; i < n; ++i) {
        if (!strncmp(logs[i].text, "out-", 4) && logs[i].stream != OUTPUT_STDOUT) ok_stream = 0;
        if (!strncmp(logs[i].text, "err-", 4) && logs[i].stream != OUTPUT_STDERR) ok_stream = 0;
        if (i && logs[i].sequence <= logs[i - 1].sequence) ok_seq = 0;
    }
    CHECK(ok_stream, "stdout/stderr records mixed up");
    CHECK(ok_seq, "sequence not increasing");
    CHECK(n > 0 && logs[0].sequence == 1, "sequence must start at 1");
    CHECK(log_has(id, OUTPUT_STDERR, "err-3") && log_has(id, OUTPUT_STDOUT, "out-3"), "missing lines");

    /* cap 이 작으면 가장 최근 것만, 오래된 순서로 */
    n = output_get_log(id, logs, 2);
    CHECK(n == 2 && logs[0].sequence == 5 && logs[1].sequence == 6, "cap=2 gave n=%d", n);
    CHECK(output_get_log(id, logs, 0) == 0, "cap 0 should return 0");
    scheduler_stop();
}

static void test_exit_and_signal(void)
{
    START(3);
    int a = add_child(0, "exit", "7", NULL, NULL);
    int b = add_child(0, "signal", "10", NULL, NULL);   /* SIGUSR1 */
    int c = add_child(0, "exit", "0", NULL, NULL);
    JobInfo ja, jb, jc;
    CHECK(wait_done(a, 3000, &ja) == 0 && wait_done(b, 3000, &jb) == 0 &&
          wait_done(c, 3000, &jc) == 0, "jobs did not finish");
    CHECK(ja.status == JOB_FAILED && ja.exit_code == 7 && ja.term_signal == 0,
          "exit 7: status %d exit %d sig %d", ja.status, ja.exit_code, ja.term_signal);
    CHECK(jb.status == JOB_FAILED && jb.term_signal == SIGUSR1 && jb.exit_code == -1,
          "signal: status %d exit %d sig %d", jb.status, jb.exit_code, jb.term_signal);
    CHECK(jc.status == JOB_FINISHED && jc.exit_code == 0, "exit 0: status %d", jc.status);
    scheduler_stop();
}

static char order_file[256];

static char *read_file(const char *path)
{
    static char buf[4096];
    int fd = open(path, O_RDONLY);
    if (fd < 0) { buf[0] = '\0'; return buf; }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = '\0';
    return buf;
}

static void test_priority_fifo(void)
{
    unlink(order_file);
    START(1);   /* 한 번에 하나만 실행해야 실행 순서를 정확히 볼 수 있다 */
    /* blocker 가 슬롯을 잡고 있는 동안 나머지를 모두 등록 */
    int blk = add_child(0, "append", order_file, "blocker", "300");
    int ids[5];
    ids[0] = add_child(5, "append", order_file, "p5-first", NULL);
    ids[1] = add_child(1, "append", order_file, "p1-first", NULL);
    ids[2] = add_child(5, "append", order_file, "p5-second", NULL);
    ids[3] = add_child(1, "append", order_file, "p1-second", NULL);
    ids[4] = add_child(3, "append", order_file, "p3", NULL);
    JobInfo j;
    CHECK(get_job(ids[0], &j) == 0 && j.status == JOB_QUEUED && j.pid == 0,
          "queued job should have status QUEUED and pid 0");
    for (int i = 0; i < 5; ++i) wait_done(ids[i], 5000, NULL);
    wait_done(blk, 5000, NULL);
    const char *want = "blocker\np1-first\np1-second\np3\np5-first\np5-second\n";
    const char *got = read_file(order_file);
    CHECK(!strcmp(got, want), "execution order:\n%s", got);
    scheduler_stop();
    unlink(order_file);
}

static void test_concurrency_limit(void)
{
    START(2);
    int ids[6];
    for (int i = 0; i < 6; ++i) ids[i] = add_child(0, "sleep", "200", NULL, NULL);
    int max_active = 0;
    long long end = now_ms() + 5000;
    int all_done = 0;
    while (now_ms() < end && !all_done) {
        JobInfo list[16];
        int n = scheduler_get_jobs(list, 16);
        int active = 0, done = 0;
        for (int i = 0; i < n; ++i) {
            if (list[i].status == JOB_RUNNING) ++active;
            if (is_terminal(list[i].status)) ++done;
        }
        if (active > max_active) max_active = active;
        all_done = (done == 6);
        sleep_ms(3);
    }
    CHECK(all_done, "not all queued jobs were started automatically");
    CHECK(max_active == 2, "max concurrently running %d, want 2", max_active);
    for (int i = 0; i < 6; ++i) {
        JobInfo j;
        get_job(ids[i], &j);
        CHECK(j.status == JOB_FINISHED, "job %d status %d", ids[i], j.status);
    }
    scheduler_stop();
}

static void test_cancel_queued(void)
{
    unlink(order_file);
    START(1);
    int blk = add_child(0, "sleep", "300", NULL, NULL);
    int q = add_child(0, "append", order_file, "should-not-run", NULL);
    int after = add_child(0, "append", order_file, "after", NULL);
    CHECK(scheduler_stop_job(q) == 0, "cancel queued job failed");
    JobInfo j;
    get_job(q, &j);
    CHECK(j.status == JOB_CANCELED && j.pid == 0, "canceled job status %d pid %d", j.status, j.pid);
    CHECK(scheduler_stop_job(q) == -EINVAL, "second cancel should be -EINVAL");
    CHECK(wait_done(after, 5000, NULL) == 0, "next job did not run after blocker");
    wait_done(blk, 5000, NULL);
    CHECK(!strcmp(read_file(order_file), "after\n"), "canceled job ran: %s", read_file(order_file));
    OutputLog l[4];
    CHECK(output_get_log(q, l, 4) == 0, "canceled job log should be empty");
    scheduler_stop();
    unlink(order_file);
}

static void test_pause_resume_stop(void)
{
    START(3);
    int id = add_child(0, "tick", "1000", "20", NULL);
    CHECK(wait_status(id, JOB_RUNNING, 2000) == 0, "job never running");
    sleep_ms(150);
    JobInfo j;
    get_job(id, &j);

    CHECK(scheduler_resume_job(id) == -EINVAL, "resume of running job should fail");
    CHECK(scheduler_pause_job(id) == 0, "pause failed");
    CHECK(wait_status(id, JOB_PAUSED, 1000) == 0, "status not PAUSED");
    sleep_ms(100);
    CHECK(proc_state(j.pid) == 'T', "process state '%c', want T", proc_state(j.pid));
    CHECK(scheduler_pause_job(id) == -EINVAL, "double pause should fail");
    OutputLog logs[OUTPUT_LOG_CAPACITY];
    int n1 = output_get_log(id, logs, OUTPUT_LOG_CAPACITY);
    uint64_t s1 = n1 > 0 ? logs[n1 - 1].sequence : 0;
    sleep_ms(300);
    int n2 = output_get_log(id, logs, OUTPUT_LOG_CAPACITY);
    uint64_t s2 = n2 > 0 ? logs[n2 - 1].sequence : 0;
    CHECK(s1 > 0 && s1 == s2, "output continued while paused (%llu -> %llu)",
          (unsigned long long)s1, (unsigned long long)s2);

    CHECK(scheduler_resume_job(id) == 0, "resume failed");
    CHECK(wait_status(id, JOB_RUNNING, 1000) == 0, "status not RUNNING after resume");
    sleep_ms(200);
    int n3 = output_get_log(id, logs, OUTPUT_LOG_CAPACITY);
    uint64_t s3 = n3 > 0 ? logs[n3 - 1].sequence : 0;
    CHECK(s3 > s2, "no output after resume");
    CHECK(proc_state(j.pid) != 'T', "process still stopped");

    CHECK(scheduler_stop_job(id) == 0, "stop failed");
    JobInfo done;
    CHECK(wait_done(id, 3000, &done) == 0, "job not terminated");
    CHECK(done.status == JOB_CANCELED && done.term_signal == SIGTERM,
          "stopped job status %d sig %d", done.status, done.term_signal);
    CHECK(scheduler_pause_job(id) == -EINVAL && scheduler_resume_job(id) == -EINVAL &&
          scheduler_stop_job(id) == -EINVAL, "control of finished job should fail");
    scheduler_stop();
}

static void test_stop_paused_and_kill_escalation(void)
{
    START(3);
    /* 정지된 작업 종료: SIGTERM 만 보내면 처리되지 않으므로 SIGCONT 가 함께 필요 */
    int p = add_child(0, "tick", "1000", "20", NULL);
    CHECK(wait_status(p, JOB_RUNNING, 2000) == 0, "job never running");
    CHECK(scheduler_pause_job(p) == 0, "pause failed");
    wait_status(p, JOB_PAUSED, 1000);
    long long t0 = now_ms();
    CHECK(scheduler_stop_job(p) == 0, "stop paused failed");
    JobInfo done;
    CHECK(wait_done(p, 3000, &done) == 0, "paused job did not terminate");
    CHECK(done.term_signal == SIGTERM && now_ms() - t0 < 1500,
          "paused job: sig %d after %lld ms", done.term_signal, now_ms() - t0);

    /* SIGTERM 을 무시하는 작업 -> 유예 시간 뒤 SIGKILL */
    int ig = add_child(0, "ignore-term", NULL, NULL, NULL);
    long long end = now_ms() + 2000;
    while (now_ms() < end && !log_has(ig, OUTPUT_STDOUT, "ready")) sleep_ms(5);
    t0 = now_ms();
    CHECK(scheduler_stop_job(ig) == 0, "stop failed");
    sleep_ms(300);
    JobInfo j;
    get_job(ig, &j);
    CHECK(j.status == JOB_STOPPING, "status %d, want STOPPING during grace", j.status);
    CHECK(wait_done(ig, SCHEDULER_STOP_GRACE_MS + 2000, &done) == 0, "SIGKILL escalation failed");
    long long el = now_ms() - t0;
    CHECK(done.status == JOB_CANCELED && done.term_signal == SIGKILL,
          "status %d sig %d", done.status, done.term_signal);
    CHECK(el >= SCHEDULER_STOP_GRACE_MS - 50 && el < SCHEDULER_STOP_GRACE_MS + 1000,
          "killed after %lld ms", el);

    /* 두 번째 stop 요청은 즉시 SIGKILL */
    int ig2 = add_child(0, "ignore-term", NULL, NULL, NULL);
    end = now_ms() + 2000;
    while (now_ms() < end && !log_has(ig2, OUTPUT_STDOUT, "ready")) sleep_ms(5);
    t0 = now_ms();
    CHECK(scheduler_stop_job(ig2) == 0 && scheduler_stop_job(ig2) == 0, "double stop failed");
    CHECK(wait_done(ig2, 2000, &done) == 0 && done.term_signal == SIGKILL &&
          now_ms() - t0 < 1000, "force kill: sig %d", done.term_signal);
    scheduler_stop();
}

static void test_multi_output(void)
{
    START(3);
    const char *labels[3] = {"A", "B", "C"};
    int ids[3];
    for (int i = 0; i < 3; ++i) ids[i] = add_child(0, "labeled", labels[i], "100", NULL);
    for (int i = 0; i < 3; ++i) {
        JobInfo done;
        CHECK(wait_done(ids[i], 5000, &done) == 0 && done.status == JOB_FINISHED,
              "job %s did not finish", labels[i]);
        OutputLog logs[OUTPUT_LOG_CAPACITY];
        int n = output_get_log(ids[i], logs, OUTPUT_LOG_CAPACITY);
        CHECK(n == 200, "job %s has %d records, want 200", labels[i], n);
        /* 각 스트림 안에서 순서가 유지되고 다른 작업 출력이 섞이지 않았는지 */
        int next_o = 0, next_e = 0, ok = 1;
        for (int k = 0; k < n; ++k) {
            char want[64];
            if (logs[k].stream == OUTPUT_STDOUT)
                snprintf(want, sizeof(want), "%s-o-%d", labels[i], next_o++);
            else
                snprintf(want, sizeof(want), "%s-e-%d", labels[i], next_e++);
            if (strcmp(want, logs[k].text)) { ok = 0; break; }
        }
        CHECK(ok && next_o == 100 && next_e == 100, "job %s output corrupted", labels[i]);
    }
    scheduler_stop();
}

static void test_heavy_output(void)
{
    START(3);
    /* 약 2.3MB 출력: 파이프(64KB)가 가득 차도 교착 없이 끝나야 한다 */
    int id = add_child(0, "flood", "200000", NULL, NULL);
    int small = add_child(0, "out", "small job", NULL, NULL);
    JobInfo done;
    long long t0 = now_ms();
    CHECK(wait_done(id, 15000, &done) == 0 && done.status == JOB_FINISHED,
          "flood job did not finish (status %d)", done.status);
    printf("    (200000 lines collected in %lld ms)\n", now_ms() - t0);
    OutputLog logs[OUTPUT_LOG_CAPACITY + 10];
    int n = output_get_log(id, logs, OUTPUT_LOG_CAPACITY + 10);
    CHECK(n == OUTPUT_LOG_CAPACITY, "retained %d, want %d", n, OUTPUT_LOG_CAPACITY);
    CHECK(n > 0 && logs[n - 1].sequence == 200000, "last sequence %llu, want 200000 (lost lines)",
          n > 0 ? (unsigned long long)logs[n - 1].sequence : 0ULL);
    CHECK(n > 0 && !strcmp(logs[n - 1].text, "line 199999"), "last line '%s'", n > 0 ? logs[n - 1].text : "");
    CHECK(n > 0 && !strcmp(logs[0].text, "line 199744"), "oldest retained '%s'", n > 0 ? logs[0].text : "");
    CHECK(wait_done(small, 3000, NULL) == 0 && log_has(small, OUTPUT_STDOUT, "small job"),
          "small job starved");

    /* 긴 줄 분할 + 개행 없는 마지막 출력(EOF 시 수집) */
    int nl = add_child(0, "nonl", NULL, NULL, NULL);
    CHECK(wait_done(nl, 3000, NULL) == 0, "nonl job did not finish");
    n = output_get_log(nl, logs, 16);
    CHECK(n == 4, "nonl records %d, want 4 (511+511+178+partial)", n);
    if (n == 4) {
        CHECK(strlen(logs[0].text) == PA_LOG_TEXT_MAX - 1 && strlen(logs[2].text) == 1200 - 2 * (PA_LOG_TEXT_MAX - 1),
              "long line split sizes %zu/%zu", strlen(logs[0].text), strlen(logs[2].text));
        CHECK(!strcmp(logs[3].text, "no-newline"), "partial last line '%s'", logs[3].text);
    }
    scheduler_stop();
}

static void test_invalid_inputs(void)
{
    const char *argv_echo[] = {"/bin/echo", "x", NULL};
    JobInfo list[4];
    OutputLog logs[4];
    CHECK(scheduler_add_job(argv_echo, 0) == -ENODEV, "add before start should be -ENODEV");
    CHECK(scheduler_start(0) == -EINVAL, "start(0) should be -EINVAL");
    START(SCHEDULER_DEFAULT_MAX_RUNNING);
    CHECK(scheduler_start(3) == -EALREADY, "double start should be -EALREADY");

    const char *empty[] = {NULL};
    const char *blank[] = {"", NULL};
    const char *missing[] = {"definitely-not-a-command-xyz", NULL};
    const char *missing_abs[] = {"/nonexistent/prog", NULL};
    const char *dir[] = {"/tmp", NULL};
    CHECK(scheduler_add_job(NULL, 0) == -EINVAL, "NULL argv");
    CHECK(scheduler_add_job(empty, 0) == -EINVAL, "empty argv");
    CHECK(scheduler_add_job(blank, 0) == -EINVAL, "blank argv[0]");
    CHECK(scheduler_add_job(missing, 0) == -ENOENT, "missing command via PATH");
    CHECK(scheduler_add_job(missing_abs, 0) == -ENOENT, "missing absolute path");
    CHECK(scheduler_add_job(dir, 0) == -EACCES, "directory is not executable");

    CHECK(scheduler_pause_job(9999) == -ENOENT, "pause unknown id");
    CHECK(scheduler_resume_job(-1) == -ENOENT, "resume negative id");
    CHECK(scheduler_stop_job(0) == -ENOENT, "stop id 0");
    CHECK(output_get_log(9999, logs, 4) == -ENOENT, "log of unknown id");
    CHECK(scheduler_get_jobs(NULL, 4) == -EINVAL, "get_jobs NULL");
    CHECK(scheduler_get_jobs(list, 0) == 0, "get_jobs cap 0");

    /* 실행 권한은 있지만 실행 형식이 아닌 파일 -> 실행 시점의 exec 실패(ENOEXEC) */
    char bad[] = "/tmp/pa_badexecXXXXXX";
    int fd = mkstemp(bad);
    CHECK(fd >= 0, "mkstemp");
    if (fd >= 0) {
        CHECK(write(fd, "garbage-not-an-elf\n", 19) == 19, "write");
        close(fd);
        chmod(bad, 0755);
        const char *badv[] = {bad, NULL};
        int id = scheduler_add_job(badv, 0);
        CHECK(id > 0, "add of bad exec file %d", id);
        JobInfo done;
        CHECK(wait_done(id, 3000, &done) == 0, "bad exec did not finish");
        CHECK(done.status == JOB_FAILED && done.exit_code == 127, "bad exec status %d exit %d",
              done.status, done.exit_code);
        int n = output_get_log(id, logs, 4);
        CHECK(n >= 1 && logs[n - 1].stream == OUTPUT_STDERR && strstr(logs[n - 1].text, "exec failed"),
              "exec failure message missing");
        unlink(bad);
    }

    /* argv 깊은 복사 확인: 등록 후 원본 버퍼를 바꿔도 영향 없음 */
    char text[] = "original";
    const char *v[] = {"/bin/echo", text, NULL};
    int id = scheduler_add_job(v, 0);
    strcpy(text, "changed!");
    CHECK(wait_done(id, 3000, NULL) == 0 && log_has(id, OUTPUT_STDOUT, "original"), "argv not deep-copied");

    /* get_jobs cap 이 작으면 최근 작업 */
    int n = scheduler_get_jobs(list, 1);
    CHECK(n == 1 && list[0].job_id == id, "get_jobs cap=1 returned id %d", n ? list[0].job_id : -1);
    scheduler_stop();
    CHECK(scheduler_get_jobs(list, 4) == 0, "jobs remain after stop");
    CHECK(scheduler_pause_job(id) == -ENOENT, "control after stop");
}

static void test_shutdown_cleanup(void)
{
    int fd_before = count_dir("/proc/self/fd");
    int thr_before = count_dir("/proc/self/task");
    START(3);
    int thr_running = count_dir("/proc/self/task");
    int want_threads = 2 + (scheduler_get_log_dir((char[8]){0}, 8) != -ENOENT); /* +file writer */
    CHECK(thr_running == thr_before + want_threads,
          "threads %d -> %d, want +%d (scheduler, output[, file writer])",
          thr_before, thr_running, want_threads);

    int a = add_child(0, "tick", "100000", "50", NULL);
    int b = add_child(0, "ignore-term", NULL, NULL, NULL);
    int c = add_child(0, "spawn", NULL, NULL, NULL);
    int q = add_child(0, "sleep", "10000", NULL, NULL);    /* 슬롯이 없어 대기 */
    wait_status(a, JOB_RUNNING, 2000);
    scheduler_pause_job(a);
    long long end = now_ms() + 2000;
    while (now_ms() < end && !(log_has(b, OUTPUT_STDOUT, "ready"))) sleep_ms(5);
    OutputLog logs[4];
    pid_t grandchild = 0;
    while (now_ms() < end) {
        if (output_get_log(c, logs, 4) > 0) { grandchild = (pid_t)atoi(logs[0].text); break; }
        sleep_ms(5);
    }
    CHECK(grandchild > 0, "grandchild pid not reported");
    JobInfo ja, jb, jc, jq;
    get_job(a, &ja);
    get_job(b, &jb);
    get_job(c, &jc);
    get_job(q, &jq);
    CHECK(jq.status == JOB_QUEUED, "4th job should be queued, status %d", jq.status);
    CHECK(fd_before >= 0 && count_dir("/proc/self/fd") > fd_before, "pipes not open while running");

    long long t0 = now_ms();
    scheduler_stop();
    long long el = now_ms() - t0;
    printf("    (scheduler_stop took %lld ms)\n", el);
    CHECK(el < SCHEDULER_SHUTDOWN_GRACE_MS + 1500, "stop took too long");

    pid_t pids[3] = {ja.pid, jb.pid, jc.pid};
    for (int i = 0; i < 3; ++i) {
        int st;
        CHECK(waitpid(pids[i], &st, WNOHANG) == -1 && errno == ECHILD,
              "child %d not reaped (zombie)", (int)pids[i]);
        CHECK(kill(pids[i], 0) == -1 && errno == ESRCH, "child %d still exists", (int)pids[i]);
    }
    /* 손자는 init 이 회수하므로 잠시 기다린 뒤 확인 (프로세스 그룹 종료 검증) */
    end = now_ms() + 2000;
    while (now_ms() < end && grandchild > 0 && kill(grandchild, 0) == 0 && proc_state(grandchild) != 'Z')
        sleep_ms(10);
    CHECK(grandchild > 0 && (kill(grandchild, 0) == -1 || proc_state(grandchild) == 'Z'),
          "grandchild %d survived (process group not signaled)", (int)grandchild);

    CHECK(count_dir("/proc/self/fd") == fd_before, "fd leak: %d -> %d", fd_before,
          count_dir("/proc/self/fd"));
    CHECK(count_dir("/proc/self/task") == thr_before, "threads not joined: %d -> %d",
          thr_before, count_dir("/proc/self/task"));

    /* 재시작 가능 + 새 작업 ID 는 1부터 */
    START(2);
    const char *v[] = {"/bin/true", NULL};
    int id = scheduler_add_job(v, 0);
    CHECK(id == 1, "job id after restart %d", id);
    CHECK(wait_done(id, 3000, NULL) == 0, "job after restart");
    scheduler_stop();
    scheduler_stop();   /* 중복 호출 안전 */
    CHECK(count_dir("/proc/self/fd") == fd_before, "fd leak after restart");
}


/* ====================== 추가 기능: 시간 기록 / 파일 로그 / 그룹 정리 ====================== */

static char log_root[256];          /* 테스트 전체에서 쓰는 임시 로그 디렉터리 */

static double abs_d(double x) { return x < 0 ? -x : x; }   /* math.h(-lm) 없이 */

static double ts_seconds(struct timespec t) { return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

static double realtime_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return ts_seconds(t);
}

static void test_job_times(void)
{
    START(1);
    double t0 = realtime_now();
    int blk = add_child(0, "sleep", "300", NULL, NULL);
    int job = add_child(0, "sleep", "200", NULL, NULL);     /* blocker 뒤에서 약 0.3초 대기 */
    int q = add_child(0, "sleep", "100", NULL, NULL);

    JobTimes t;
    CHECK(scheduler_get_job_times(job, &t) == 0, "get_job_times failed");
    CHECK(abs_d(ts_seconds(t.submit_time) - t0) < 0.5, "submit_time not near now");
    CHECK(t.start_time.tv_sec == 0 && t.end_time.tv_sec == 0 && t.run_seconds == 0,
          "queued job must not have start/end time");

    CHECK(scheduler_stop_job(q) == 0, "cancel");
    CHECK(scheduler_get_job_times(q, &t) == 0 && t.start_time.tv_sec == 0 &&
          t.end_time.tv_sec != 0 && t.run_seconds == 0, "canceled queued job times");

    JobInfo done;
    CHECK(wait_done(job, 3000, &done) == 0 && done.status == JOB_FINISHED, "job finish");
    CHECK(scheduler_get_job_times(job, &t) == 0, "get_job_times");
    CHECK(t.wait_seconds > 0.25 && t.wait_seconds < 0.6, "wait %.3f, want ~0.3", t.wait_seconds);
    CHECK(t.run_seconds > 0.18 && t.run_seconds < 0.5, "run %.3f, want ~0.2", t.run_seconds);
    CHECK(abs_d((ts_seconds(t.end_time) - ts_seconds(t.start_time)) - t.run_seconds) < 0.05,
          "end-start (%.3f) != run_seconds (%.3f)",
          ts_seconds(t.end_time) - ts_seconds(t.start_time), t.run_seconds);
    double frozen = t.run_seconds;
    sleep_ms(100);
    scheduler_get_job_times(job, &t);
    CHECK(t.run_seconds == frozen, "finished job's run time keeps growing");
    wait_done(blk, 3000, NULL);

    /* 일시정지 시간 */
    int p = add_child(0, "tick", "1000", "20", NULL);
    wait_status(p, JOB_RUNNING, 2000);
    scheduler_pause_job(p);
    sleep_ms(300);
    CHECK(scheduler_get_job_times(p, &t) == 0 && t.paused_seconds > 0.25,
          "paused (in progress) %.3f", t.paused_seconds);
    scheduler_resume_job(p);
    sleep_ms(100);
    scheduler_stop_job(p);
    wait_done(p, 3000, NULL);
    scheduler_get_job_times(p, &t);
    CHECK(t.paused_seconds > 0.25 && t.paused_seconds < 0.5 && t.run_seconds > t.paused_seconds,
          "paused %.3f run %.3f", t.paused_seconds, t.run_seconds);

    CHECK(scheduler_get_job_times(9999, &t) == -ENOENT, "unknown id");
    CHECK(scheduler_get_job_times(job, NULL) == -EINVAL, "NULL out");
    scheduler_stop();
}

static char *slurp(const char *path, size_t *len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    fstat(fd, &st);
    char *buf = malloc((size_t)st.st_size + 1);
    size_t got = 0;
    while (buf && got < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (buf) buf[got] = '\0';
    if (len) *len = got;
    return buf;
}

/* history.log 에서 job=<id> event=<ev> 인 줄을 찾아 needle 을 포함하는지 */
static int history_has(const char *hist, int id, const char *ev, const char *needle)
{
    char key[64];
    snprintf(key, sizeof(key), " job=%d event=%s ", id, ev);
    for (const char *line = hist; line && *line;) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        char buf[1024];
        if (len >= sizeof(buf)) len = sizeof(buf) - 1;
        memcpy(buf, line, len);
        buf[len] = '\0';
        if (strstr(buf, key) && (!needle || strstr(buf, needle))) return 1;
        line = nl ? nl + 1 : NULL;
    }
    return 0;
}

static void test_file_logging(void)
{
    START(3);
    char dir[512];
    CHECK(scheduler_get_log_dir(dir, sizeof(dir)) == 0, "log dir not created");
    CHECK(strncmp(dir, log_root, strlen(log_root)) == 0 && strstr(dir, "/run-"), "log dir '%s'", dir);
    CHECK(scheduler_get_log_dir(dir, 4) == -ERANGE, "small buffer should be -ERANGE");
    CHECK(scheduler_set_log_dir("/tmp") == -EBUSY, "set_log_dir while running should be -EBUSY");

    /* 슬롯 3개를 오래 걸리는 작업이 먼저 차지하게 해서, 마지막 작업이 확실히 대기 상태일 때 취소한다 */
    int paused = add_child(0, "tick", "1000", "20", NULL);
    int flood = add_child(0, "flood", "200000", NULL, NULL);
    int both = add_child(0, "both", NULL, NULL, NULL);
    int fail = add_child(0, "exit", "7", NULL, NULL);
    int queued = add_child(9, "sleep", "100", NULL, NULL);   /* 우선순위가 가장 낮아 마지막 */
    JobInfo qj;
    CHECK(get_job(queued, &qj) == 0 && qj.status == JOB_QUEUED, "job should still be queued");
    CHECK(scheduler_stop_job(queued) == 0, "cancel queued");

    /* 파일 쓰기가 진행되는 동안에도 조회 함수가 빨리 돌아오는지 (응답성) */
    long long worst = 0;
    JobInfo list[16];
    OutputLog logs[OUTPUT_LOG_CAPACITY];
    for (int i = 0; i < 200; ++i) {
        long long a = now_ms();
        scheduler_get_jobs(list, 16);
        output_get_log(flood, logs, OUTPUT_LOG_CAPACITY);
        long long el = now_ms() - a;
        if (el > worst) worst = el;
        sleep_ms(1);
    }
    CHECK(worst < 50, "query latency up to %lld ms during heavy file logging", worst);

    wait_status(paused, JOB_RUNNING, 2000);
    scheduler_pause_job(paused);
    wait_status(paused, JOB_PAUSED, 1000);
    scheduler_resume_job(paused);
    scheduler_stop_job(paused);
    JobInfo done;
    CHECK(wait_done(flood, 15000, &done) == 0 && done.status == JOB_FINISHED, "flood finish");
    wait_done(both, 3000, NULL);
    wait_done(fail, 3000, NULL);
    wait_done(paused, 3000, NULL);

    scheduler_stop();   /* writer 스레드가 큐를 모두 비운 뒤 끝나므로 이후 파일 검사가 안전 */

    char path[700];
    size_t len;
    snprintf(path, sizeof(path), "%s/job-%d.stdout", dir, flood);
    char *data = slurp(path, &len);
    size_t want = 0;
    for (int i = 0; i < 200000; ++i) {
        char tmp[32];
        want += (size_t)snprintf(tmp, sizeof(tmp), "line %d\n", i);
    }
    CHECK(data && len == want, "flood stdout file %zu bytes, want %zu (no line limit, no loss)", len, want);
    CHECK(data && !strncmp(data, "line 0\nline 1\n", 14) && strstr(data, "line 199999\n"), "flood file content");
    free(data);

    snprintf(path, sizeof(path), "%s/job-%d.stdout", dir, both);
    data = slurp(path, NULL);
    CHECK(data && !strcmp(data, "out-1\nout-2\nout-3\n"), "both stdout file '%s'", data ? data : "(none)");
    free(data);
    snprintf(path, sizeof(path), "%s/job-%d.stderr", dir, both);
    data = slurp(path, NULL);
    CHECK(data && !strcmp(data, "err-1\nerr-2\nerr-3\n"), "both stderr file '%s'", data ? data : "(none)");
    free(data);
    snprintf(path, sizeof(path), "%s/job-%d.stdout", dir, queued);
    CHECK(access(path, F_OK) != 0, "canceled queued job should have no output file");

    snprintf(path, sizeof(path), "%s/history.log", dir);
    char *hist = slurp(path, NULL);
    CHECK(hist != NULL, "history.log missing");
    if (hist) {
        CHECK(history_has(hist, both, "SUBMIT", "cmd=") && history_has(hist, both, "START", "wait=") &&
              history_has(hist, both, "END", "status=FINISHED pid="), "both history");
        CHECK(history_has(hist, both, "END", "exit=0 signal=0 wait="), "both END fields");
        CHECK(history_has(hist, fail, "END", "status=FAILED") && history_has(hist, fail, "END", "exit=7"),
              "failed job history");
        CHECK(history_has(hist, queued, "SUBMIT", "priority=9") &&
              history_has(hist, queued, "END", "status=CANCELED pid=0") &&
              !history_has(hist, queued, "START", NULL), "canceled queued history");
        CHECK(history_has(hist, paused, "PAUSE", NULL) && history_has(hist, paused, "RESUME", NULL) &&
              history_has(hist, paused, "STOP", NULL) &&
              history_has(hist, paused, "END", "signal=15"), "pause/resume/stop history");
        CHECK(!strstr(hist, "LOG_DROPPED"), "file data dropped unexpectedly");
        free(hist);
    }
}

static void test_file_logging_options(void)
{
    char buf[256];
    /* 파일 로그 끔: 디렉터리도 스레드도 만들지 않는다 */
    CHECK(scheduler_set_log_dir(NULL) == 0, "disable log");
    int before = count_dir(log_root);
    int thr = count_dir("/proc/self/task");
    START(2);
    CHECK(count_dir("/proc/self/task") == thr + 2, "disabled logging should not start writer thread");
    CHECK(scheduler_get_log_dir(buf, sizeof(buf)) == -ENOENT, "get_log_dir when disabled");
    const char *v[] = {"/bin/echo", "no file", NULL};
    int id = scheduler_add_job(v, 0);
    CHECK(wait_done(id, 3000, NULL) == 0 && log_has(id, OUTPUT_STDOUT, "no file"), "memory log still works");
    scheduler_stop();
    CHECK(count_dir(log_root) == before, "run dir created while disabled");

    /* 만들 수 없는 위치: 파일 로그만 꺼지고 스케줄러는 정상 동작 */
    CHECK(scheduler_set_log_dir("/proc/aquarium-cannot-create") == 0, "set bad dir");
    START(2);
    CHECK(scheduler_get_log_dir(buf, sizeof(buf)) == -ENOENT, "bad dir should disable file log");
    id = scheduler_add_job(v, 0);
    CHECK(wait_done(id, 3000, NULL) == 0, "jobs must run without file log");
    scheduler_stop();
    CHECK(scheduler_set_log_dir("") == -EINVAL, "empty dir string");
    scheduler_set_log_dir(log_root);
}

static void test_group_cleanup_after_leader_exit(void)
{
    START(3);
    /* 리더는 SIGTERM 으로 바로 죽지만 손자는 SIGTERM 을 무시한다.
     * 리더를 회수하기 전에 그룹 전체에 SIGKILL 을 보내야 손자가 남지 않는다. */
    int id = add_child(0, "spawn-term", NULL, NULL, NULL);
    OutputLog logs[4];
    pid_t gc = 0;
    long long end = now_ms() + 2000;
    while (now_ms() < end && gc == 0) {
        if (output_get_log(id, logs, 4) > 0) gc = (pid_t)atoi(logs[0].text);
        else sleep_ms(5);
    }
    CHECK(gc > 0, "grandchild pid not reported");
    long long t0 = now_ms();
    CHECK(scheduler_stop_job(id) == 0, "stop");
    JobInfo done;
    /* 손자가 파이프를 잡고 있으므로 drained 까지 기다리면 손자 종료도 확인된다 */
    CHECK(wait_done(id, 1500, &done) == 0, "job/grandchild not cleaned up");
    CHECK(now_ms() - t0 < SCHEDULER_STOP_GRACE_MS, "cleanup waited for SIGKILL grace (%lld ms)", now_ms() - t0);
    CHECK(done.status == JOB_CANCELED && done.term_signal == SIGTERM, "status %d sig %d",
          done.status, done.term_signal);
    end = now_ms() + 1000;
    while (now_ms() < end && gc > 0 && kill(gc, 0) == 0 && proc_state(gc) != 'Z') sleep_ms(10);
    CHECK(gc > 0 && (kill(gc, 0) == -1 || proc_state(gc) == 'Z'), "grandchild %d survived", (int)gc);
    scheduler_stop();
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw)
{
    (void)sb; (void)flag; (void)ftw;
    return remove(path);
}


/* ====================== 개선: 긴 목록에서도 진행 중 작업 유지 ====================== */

static void test_get_jobs_keeps_live_jobs(void)
{
    START(3);
    int longjob = add_child(0, "sleep", "4000", NULL, NULL);     /* 가장 오래된 작업, 계속 실행 중 */
    int last = 0;
    for (int i = 0; i < 300; ++i) last = add_child(1, "exit", "0", NULL, NULL);
    CHECK(wait_done(last, 15000, NULL) == 0, "short jobs did not finish");
    JobInfo list[256];
    int n = scheduler_get_jobs(list, 256);
    CHECK(n == 256, "get_jobs returned %d, want 256", n);
    int found = 0, ascending = 1;
    for (int i = 0; i < n; ++i) {
        if (list[i].job_id == longjob) found = 1;
        if (i && list[i].job_id <= list[i - 1].job_id) ascending = 0;
    }
    CHECK(found, "long-running job #%d dropped from a truncated list", longjob);
    CHECK(ascending, "list not in job_id order");
    CHECK(n > 0 && list[n - 1].job_id == last, "newest finished job missing");
    CHECK(scheduler_stop_job(longjob) == 0, "long job must stay controllable");
    CHECK(wait_done(longjob, 4000, NULL) == 0, "long job did not stop");
    scheduler_stop();
}

/* ====================== main ====================== */

typedef struct { const char *name; void (*fn)(void); } TestCase;

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "--child"))
        return child_main(argc, argv);

    ssize_t n = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    if (n <= 0) { perror("readlink"); return 1; }
    self_path[n] = '\0';
    snprintf(order_file, sizeof(order_file), "/tmp/pa_order_%d.txt", (int)getpid());
    setvbuf(stdout, NULL, _IONBF, 0);

    /* 파일 로그는 저장소가 아닌 임시 디렉터리에 쓰고, 끝나면 지운다 */
    snprintf(log_root, sizeof(log_root), "/tmp/pa_logs_XXXXXX");
    if (!mkdtemp(log_root)) { perror("mkdtemp"); return 1; }
    scheduler_set_log_dir(log_root);

    const TestCase tests[] = {
        {"register and run, PATH lookup", test_basic_run},
        {"stdout/stderr separation", test_stdout_stderr},
        {"exit code and signal termination", test_exit_and_signal},
        {"priority order and FIFO", test_priority_fifo},
        {"concurrency limit and auto start", test_concurrency_limit},
        {"cancel queued job", test_cancel_queued},
        {"pause, resume, stop", test_pause_resume_stop},
        {"stop paused job, SIGKILL escalation", test_stop_paused_and_kill_escalation},
        {"concurrent output of several jobs", test_multi_output},
        {"heavy output and partial lines", test_heavy_output},
        {"invalid input and exec failure", test_invalid_inputs},
        {"shutdown cleanup (children, threads, fds)", test_shutdown_cleanup},
        {"job times (submit/start/end/run/paused)", test_job_times},
        {"file logging (stdout/stderr files, history.log)", test_file_logging},
        {"file logging disabled / bad directory", test_file_logging_options},
        {"process group cleanup after leader exit", test_group_cleanup_after_leader_exit},
        {"get_jobs keeps live jobs when truncated", test_get_jobs_keeps_live_jobs},
    };
    int failed_tests = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        int before = failures;
        printf("[%2zu] %s\n", i + 1, tests[i].name);
        tests[i].fn();
        if (failures != before) ++failed_tests;
        printf("     -> %s\n", failures == before ? "PASS" : "FAIL");
    }
    printf("\n%zu tests, %d failed (%d/%d checks passed)\n",
           sizeof(tests) / sizeof(tests[0]), failed_tests, checks - failures, checks);
    nftw(log_root, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
    return failures ? 1 : 0;
}
