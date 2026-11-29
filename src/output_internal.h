/*
 * output_internal.h - private interface between scheduler.c and output.c
 *
 * 이 헤더는 B(스케줄러/출력) 모듈 내부 전용이다. UI/모니터 담당자는
 * include/output.h 의 output_get_log() 만 사용하면 된다.
 *
 * 잠금 순서(교착 상태 방지 규칙):
 *   scheduler mutex  ->  output mutex  ->  file queue mutex (가장 안쪽, 잡은 채 다른 잠금 금지)
 * scheduler.c 는 자신의 mutex 를 잡은 채로 아래 함수를 호출할 수 있지만,
 * output.c 는 자신의 mutex 를 잡은 채로 scheduler 함수를 절대 호출하지 않는다.
 */
#ifndef OUTPUT_INTERNAL_H
#define OUTPUT_INTERNAL_H
#include "common.h"

/* 작업 하나가 보관하는 최대 로그 레코드 수 (오래된 것부터 버려짐) */
#define OUTPUT_LOG_CAPACITY 256

/* poll 스레드(와 run_dir 가 있으면 file writer 스레드)를 시작한다.
 * on_child_event 는 SIGCHLD 가 도착했을 때 poll 스레드가 (output mutex 없이) 호출하는 콜백.
 * run_dir: 작업별 로그 파일과 history.log 를 쓸 디렉터리 (이미 존재해야 함), NULL 이면 파일 로그 끔.
 * 0 또는 -errno. */
int output_start(void (*on_child_event)(void), const char *run_dir);
/* poll 스레드를 종료/join 하고, 남은 출력을 마저 읽고, 파일 쓰기 큐를 모두 비운 뒤
 * writer 스레드를 join 하고 모든 FD 와 로그를 해제한다. */
void output_stop(void);
/* 작업 이력 한 줄(개행 포함)을 history.log 에 쓰도록 큐에 넣는다. 파일 I/O 는 하지 않음. */
void output_log_event(const char *line);
int output_file_logging_enabled(void);

/* scheduler_add_job 시점에 빈 로그를 만든다 (대기 중 작업도 조회 가능하도록). */
int output_add_job(int job_id);
/* 작업 실행 직후 stdout/stderr 파이프의 읽기 끝을 넘긴다.
 * 성공/실패와 관계없이 FD 소유권은 output 모듈로 넘어간다(실패 시 즉시 close). */
int output_attach_pipes(int job_id, int out_fd, int err_fd);
/* 스케줄러가 남기는 안내 메시지(예: exec 실패)를 stderr 레코드로 추가한다. */
void output_add_message(int job_id, const char *text);
/* 두 파이프 모두 EOF 까지 읽고 닫혔으면 1 (테스트/UI 보조용). 없는 작업은 -ENOENT. */
int output_job_drained(int job_id);

/* SIGCHLD 핸들러에서 호출: async-signal-safe (write 만 사용). */
void output_notify_child_from_signal(void);
#endif
