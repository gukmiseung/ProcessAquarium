#ifndef OUTPUT_H
#define OUTPUT_H
#include "common.h"

/* Thread-safe copy of up to cap most recent retained records, oldest first.
 * Return count (0 if empty), or negative errno. Owned jobs only.
 * Scheduler owns output worker lifecycle; private helpers may be added by B.
 *
 * - 레코드 하나는 출력 한 줄(개행 제외). PA_LOG_TEXT_MAX-1 바이트보다 긴 줄은 나뉘고,
 *   개행 없이 약 100ms 이상 멈춘 출력은 부분 줄로 기록된다.
 * - 작업별 최근 256개(OUTPUT_LOG_CAPACITY)만 보관. sequence 는 버려진 레코드를 포함해
 *   계속 증가하므로, UI 는 "마지막으로 본 sequence" 이후 것만 새로 그리면 된다.
 * - 대기 중 작업은 0 을 반환, 등록되지 않은 job_id 는 -ENOENT, list NULL 은 -EINVAL.
 * - text 는 프로그램 출력 그대로이므로 제어 문자(ESC 등)는 UI 가 걸러서 표시해야 한다.
 * - 작업이 끝난 뒤에도 scheduler_stop 전까지 조회 가능. */
int output_get_log(int job_id, OutputLog *list, size_t cap);
#endif
