#ifndef SCHEDULER_H
#define SCHEDULER_H
#include "common.h"

/* main 이 scheduler_start 에 넘기는 기본 동시 실행 수 */
#define SCHEDULER_DEFAULT_MAX_RUNNING 3
#define SCHEDULER_MAX_RUNNING_LIMIT 64   /* max_running 허용 상한 */
#define SCHEDULER_MAX_JOBS 1024          /* 한 번 실행 중 등록 가능한 작업 수(이력 포함) */
#define SCHEDULER_MAX_ARGS 1024          /* argv 최대 개수 */
#define SCHEDULER_STOP_GRACE_MS 2000     /* stop_job: SIGTERM 후 SIGKILL 까지 유예 */
#define SCHEDULER_SHUTDOWN_GRACE_MS 1000 /* scheduler_stop: 프로그램 종료 시 유예 */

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
 * job_id 오름차순. 작업이 cap 보다 많으면 가장 최근 cap 개를 복사한다.
 * 최종 상태 의미:
 *   FINISHED  exit(0) 으로 정상 종료
 *   FAILED    0 이 아닌 종료 코드, 요청하지 않은 시그널 종료, exec 실패(exit_code 127)
 *   CANCELED  사용자가 stop 한 작업 (대기 중 취소는 pid 0, 실행 중 중지는 term_signal 확인)
 * 종료 후에도 pid 는 기록용으로 남지만 이미 회수된 값이므로 제어에 쓰면 안 된다. */
int scheduler_get_jobs(JobInfo *list, size_t cap);
#endif
