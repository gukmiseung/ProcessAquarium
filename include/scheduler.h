#ifndef SCHEDULER_H
#define SCHEDULER_H
#include <time.h>
#include "common.h"

#include <limits.h>
#define SCHEDULER_AUTO_PRIORITY INT_MAX
/* Live score while queued, frozen at dispatch afterwards. Zero samples means FIFO. */
typedef struct {
    int64_t wait_ms, estimate_ms;
    size_t samples;
    double ratio;
    int global_estimate, protected_wait;
} SchedulerDecision;
int scheduler_get_decision(int id, SchedulerDecision *decision);


/* main 이 scheduler_start 에 넘기는 기본 동시 실행 수 */
#define SCHEDULER_DEFAULT_MAX_RUNNING 3
#define SCHEDULER_MAX_RUNNING_LIMIT 64   /* max_running 허용 상한 */
#define SCHEDULER_MAX_JOBS 4096          /* 한 번 실행 중 등록 가능한 작업 수(이력 포함) */
#define SCHEDULER_MAX_ARGS 1024          /* argv 최대 개수 */
#define SCHEDULER_STOP_GRACE_MS 2000     /* stop_job: SIGTERM 후 SIGKILL 까지 유예 */
#define SCHEDULER_SHUTDOWN_GRACE_MS 1000 /* scheduler_stop: 프로그램 종료 시 유예 */
#define SCHEDULER_DEFAULT_LOG_DIR "logs" /* 파일 로그 기본 위치 (실행 위치 기준) */

/* Start/stop called by main. Stop joins workers and cleans up owned children.
 * start: 0, -EINVAL (max_running 0 또는 상한 초과), -EALREADY, 기타 -errno.
 * stop : 대기 작업 취소, 실행/정지 작업 SIGTERM(+SIGCONT) -> 유예 후 SIGKILL,
 *        모든 자식 회수, 스레드 join, 파이프 close, 작업 이력/로그 해제. 중복 호출 안전. */
int scheduler_start(size_t max_running);
void scheduler_stop(void);
/* argv is NULL-terminated and deep-copied before returning. No shell expansion.
 * Return positive job ID, or negative errno.
 *   -EINVAL  argv/argv[0] 가 NULL 이거나 빈 문자열
 *   -ENOENT  PATH 에서 실행 파일을 찾을 수 없음
 *   -EACCES  실행 권한 없음 / 일반 파일 아님
 *   -E2BIG, -ENOSPC, -ENOMEM  한도 초과 / 메모리 부족
 *   -ENODEV  스케줄러가 시작되지 않았거나 종료 중
 * priority: 작은 숫자가 먼저 실행, 같은 우선순위는 등록 순서(FIFO). */
int scheduler_add_job(const char *const argv[], int priority);
/* Commands target owned jobs by job_id, never arbitrary PIDs.
 * Return 0 if accepted, negative errno otherwise.
 *   pause : RUNNING 만 가능 (SIGSTOP, 프로세스 그룹 전체)
 *   resume: PAUSED 만 가능 (SIGCONT)
 *   stop  : QUEUED -> 즉시 CANCELED (대기 작업 취소)
 *           RUNNING/PAUSED -> SIGTERM+SIGCONT, STOPPING. 유예 후에도 살아 있으면 SIGKILL
 *           STOPPING 상태에서 다시 호출 -> 즉시 SIGKILL
 *   -ENOENT 없는 job_id, -EINVAL 현재 상태에서 불가능한 요청 */
int scheduler_pause_job(int job_id);
int scheduler_resume_job(int job_id);
int scheduler_stop_job(int job_id);
/* Include queued and completed jobs; copy at most cap, return count or -errno.
 * job_id 오름차순. 작업이 cap 보다 많으면 아직 끝나지 않은 작업(QUEUED/RUNNING/PAUSED/
 * STOPPING)을 먼저 모두 포함하고, 남는 자리를 가장 최근에 끝난 작업으로 채운다
 * (오래 실행 중인 작업이 목록에서 사라져 제어할 수 없게 되는 것을 막기 위함).
 * 최종 상태 의미:
 *   FINISHED  exit(0) 으로 정상 종료
 *   FAILED    0 이 아닌 종료 코드, 요청하지 않은 시그널 종료, exec 실패(exit_code 127)
 *   CANCELED  사용자가 stop 한 작업 (대기 중 취소는 pid 0, 실행 중 중지는 term_signal 확인)
 * 종료 후에도 pid 는 기록용으로 남지만 이미 회수된 값이므로 제어에 쓰면 안 된다. */
int scheduler_get_jobs(JobInfo *list, size_t cap);

/* ---- 추가 인터페이스 (기존 함수는 그대로, 아래는 선택적으로 사용) ---- */

/* 작업 시간 정보. JobInfo(common.h)를 바꾸지 않기 위해 별도 구조체로 제공한다.
 * 시각은 CLOCK_REALTIME(표시용), 경과 시간은 CLOCK_MONOTONIC 으로 계산(시계 변경에 안전). */
typedef struct {
    struct timespec submit_time;  /* 등록 시각 */
    struct timespec start_time;   /* 실행 시작 시각, 시작 전이면 {0,0} */
    struct timespec end_time;     /* 종료(또는 대기 중 취소) 시각, 끝나기 전이면 {0,0} */
    double wait_seconds;          /* 등록 -> 시작 (대기 중이면 지금까지, 취소면 취소까지) */
    double run_seconds;           /* 시작 -> 종료 (실행 중이면 지금까지), 일시정지 시간 포함 */
    double paused_seconds;        /* run_seconds 중 일시정지 상태였던 시간 */
} JobTimes;

/* job_id 의 시간 정보를 *out 에 복사. 0, -ENOENT(없는 작업), -EINVAL(out NULL). */
int scheduler_get_job_times(int job_id, JobTimes *out);

/* 파일 로그 위치 설정. scheduler_start 전에 호출해야 적용된다.
 * 기본값은 SCHEDULER_DEFAULT_LOG_DIR. NULL 이면 파일 로그를 끈다 (메모리 로그는 항상 동작).
 * 시작할 때마다 <dir>/run-YYYYMMDD-HHMMSS-<pid>/ 를 만들고 그 안에
 * history.log, job-<id>.stdout, job-<id>.stderr 를 쓴다.
 * 디렉터리를 만들 수 없으면 파일 로그만 꺼지고 스케줄러는 정상 시작된다. 0 또는 -errno. */
int scheduler_set_log_dir(const char *dir);
/* 현재 실행의 로그 디렉터리 경로를 buf 에 복사 (UI 안내용).
 * 0, -ENOENT(파일 로그 꺼짐/실패), -ERANGE(buf 부족), -EINVAL. */
int scheduler_get_log_dir(char *buf, size_t cap);
#endif
