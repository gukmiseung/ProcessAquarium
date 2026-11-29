# 스케줄러 · 출력 수집 모듈 (B)

담당 파일: `src/scheduler.c`, `src/output.c`, `src/output_internal.h`(모듈 내부 전용), `include/scheduler.h`, `include/output.h`, `tests/test_scheduler.c`

## 구조

```
 main/UI 스레드 ── scheduler_add_job / pause / resume / stop_job / get_jobs / output_get_log
        │                         (mutex 보호, 호출자 버퍼에 복사)
        ▼
 scheduler worker ── cond_wait 로 대기 → 대기 큐에서 꺼내 fork/execve, waitpid 회수, SIGKILL 승격
        ▲  cond_signal
        │
 output poll worker ── poll(wake pipe + 모든 작업의 stdout/stderr 파이프)
        ▲  write(wake pipe, 'C')
        │
 SIGCHLD 핸들러 (async-signal-safe 한 write 만 수행하는 self-pipe 방식)
```

- 우선순위: 숫자가 작을수록 먼저, 같은 우선순위는 등록 순서(FIFO). Linux nice 값과는 무관합니다.
- 동시 실행 수: `scheduler_start(max_running)`, main 은 `SCHEDULER_DEFAULT_MAX_RUNNING`(3) 을 넘깁니다. 일시정지된 작업도 슬롯을 차지합니다(재개할 때 한도를 넘지 않도록).
- 작업은 자체 프로세스 그룹으로 실행됩니다. 일시정지/재개/종료 시그널은 그룹 전체(손자 포함)에 전달되고, stdin 은 `/dev/null` 입니다.
- 잠금 순서: scheduler mutex → output mutex. output 스레드는 output mutex 를 잡은 채로 scheduler 함수를 호출하지 않습니다.

## 작업 상태

| 상태 | 의미 |
| --- | --- |
| QUEUED | 대기 중, `pid == 0` |
| RUNNING / PAUSED | 실행 중 / SIGSTOP 으로 정지 (외부에서 `kill -STOP` 해도 waitpid 로 감지해 반영) |
| STOPPING | SIGTERM 보냄, 2초 안에 끝나지 않으면 SIGKILL |
| FINISHED | `exit(0)` |
| FAILED | 0 이 아닌 종료 코드, 요청하지 않은 시그널 종료, exec 실패(`exit_code` 127 + stderr 로그에 `[aquarium] exec failed: ...`) |
| CANCELED | 사용자가 stop 한 작업. 대기 중 취소는 `pid == 0`, 실행 중 중지는 `term_signal` 에 SIGTERM/SIGKILL |

종료된 작업의 `pid` 는 기록용입니다. 이미 회수되어 다른 프로세스가 재사용했을 수 있으니 제어에 쓰면 안 됩니다.

## UI 연동

```c
JobInfo jobs[64];
int n = scheduler_get_jobs(jobs, 64);          /* 가장 최근 64개, job_id 오름차순 */

OutputLog logs[100];
int m = output_get_log(job_id, logs, 100);    /* 최근 m 줄, 오래된 것부터 */
/* logs[i].sequence 는 계속 증가 → 마지막으로 그린 sequence 이후 것만 추가로 그리면 됨 */
```

- 등록 예: `const char *argv[] = {"ping", "-c", "3", "localhost", NULL}; scheduler_add_job(argv, 1);` 셸을 거치지 않으므로 `|`, `>`, `*` 는 해석되지 않습니다. 오류 코드는 `include/scheduler.h` 주석을 참고하세요(`-ENOENT` 명령 없음, `-EACCES` 실행 권한 없음 등).
- 로그 `text` 에는 프로그램 출력이 그대로 들어 있으므로 ESC 같은 제어 문자는 UI 에서 걸러서 표시해야 합니다.
- 제어 함수의 반환값 0 은 "요청 접수"입니다. 실제 상태는 다음 `scheduler_get_jobs` 결과로 확인하세요.

## 모니터 연동

- `JobInfo.pid`(RUNNING/PAUSED/STOPPING 상태일 때)와 `ProcessInfo.pid` 를 비교하면 모니터 목록에서 "직접 실행한 작업"을 구분할 수 있습니다. 작업의 자식(손자 프로세스)은 `ppid` 로 찾을 수 있습니다.
- 스케줄러는 `SIGCHLD` 핸들러를 `SA_RESTART` 로 설치합니다. 다른 스레드의 `nanosleep`/`poll` 등이 드물게 `EINTR` 로 일찍 깨어날 수 있으니, 주기적으로 잠드는 코드는 `EINTR` 를 오류로 처리하지 말아 주세요.
- 이 모듈은 `waitpid(-1)` 을 쓰지 않고 자기 자식의 PID 로만 회수합니다. 다른 모듈도 `SIGCHLD` 를 `SIG_IGN` 으로 바꾸거나 `waitpid(-1)` 을 호출하지 않아야 합니다.

## 테스트

`make test-scheduler` — UI/모니터 없이 실제 자식 프로세스로 12개 시나리오를 검증합니다. 테스트용 자식 프로그램은 테스트 실행 파일 자신을 `--child <mode>` 로 다시 실행해 사용하므로 Makefile 을 수정할 필요가 없습니다. 실행 시간은 약 5~6초입니다(SIGKILL 유예 시간 검증 포함).
