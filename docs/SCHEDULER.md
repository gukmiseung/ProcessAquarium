# 스케줄러 · 출력 수집 모듈 (B)

담당 파일: `src/scheduler.c`, `src/output.c`, `src/output_internal.h`(모듈 내부 전용), `include/scheduler.h`, `include/output.h`, `tests/test_scheduler.c`

## 구조

```
 main/UI 스레드 ── add_job / pause / resume / stop_job / get_jobs / get_job_times / output_get_log
        │                         (mutex 보호, 호출자 버퍼에 복사)
        ▼
 scheduler worker ── cond_wait 로 대기 → 대기 큐에서 꺼내 fork/execve, waitid/waitpid 회수, SIGKILL 승격
        ▲  cond_signal                        │ 이력 이벤트(문자열)
        │                                     ▼
 output poll worker ── poll(wake pipe + 모든 작업의 stdout/stderr 파이프) ──► file writer 큐
        ▲  write(wake pipe, 'C')                                               │ (8MB 상한)
        │                                                                     ▼
 SIGCHLD 핸들러 (async-signal-safe write 만 수행)          file writer worker ── open / write / close
```

- 우선순위: 숫자가 작을수록 먼저, 같은 우선순위는 등록 순서(FIFO). Linux nice 값과는 무관합니다.
- 동시 실행 수: `scheduler_start(max_running)`. main 은 `SCHEDULER_DEFAULT_MAX_RUNNING`(3) 을 넘깁니다. 일시정지된 작업도 슬롯을 차지합니다(재개할 때 한도를 넘지 않도록).
- 작업은 각자 프로세스 그룹으로 실행됩니다. 일시정지/재개/종료 시그널은 그룹 전체(손자 포함)에 전달되고, stdin 은 `/dev/null` 입니다.
- 잠금 순서: scheduler mutex → output mutex → file queue mutex. 안쪽 잠금을 잡은 채로 바깥 모듈 함수를 호출하지 않습니다.
- 스레드: 스케줄러 시작 시 3개(scheduler, output poll, file writer), 파일 로그를 끄면 2개. 모두 `scheduler_stop` 에서 join 됩니다.

## 작업 상태

| 상태 | 의미 |
| --- | --- |
| QUEUED | 대기 중, `pid == 0` |
| RUNNING / PAUSED | 실행 중 / SIGSTOP 으로 정지 (외부에서 `kill -STOP` 해도 waitpid 로 감지해 반영) |
| STOPPING | SIGTERM(+SIGCONT) 보냄, 2초 안에 끝나지 않으면 SIGKILL |
| FINISHED | `exit(0)` |
| FAILED | 0 이 아닌 종료 코드, 요청하지 않은 시그널 종료, exec 실패(`exit_code` 127 + stderr 로그에 `[aquarium] exec failed: ...`) |
| CANCELED | 사용자가 stop 한 작업. 대기 중 취소는 `pid == 0`, 실행 중 중지는 `term_signal` 에 SIGTERM/SIGKILL |

종료된 작업의 `pid` 는 기록용입니다. 이미 회수되어 다른 프로세스가 재사용했을 수 있으니 제어에 쓰면 안 됩니다.

## 작업 시간 기록

`JobInfo`(common.h)를 바꾸지 않고 `scheduler.h` 에 별도 함수를 추가했습니다.

```c
JobTimes t;
if (scheduler_get_job_times(job_id, &t) == 0) {
    /* t.submit_time / t.start_time / t.end_time : 실제 시각(CLOCK_REALTIME), 없으면 {0,0}
     * t.wait_seconds   : 등록 -> 시작 (대기 중이면 지금까지)
     * t.run_seconds    : 시작 -> 종료 (실행 중이면 지금까지, 일시정지 시간 포함)
     * t.paused_seconds : 그중 일시정지 상태였던 시간 */
}
```

경과 시간은 `CLOCK_MONOTONIC` 으로 계산하므로 시스템 시간이 바뀌어도 틀어지지 않습니다.

## 파일 로그

화면용 메모리 로그(`output_get_log`, 작업당 최근 256줄)는 그대로 두고, 같은 데이터를 파일에도 남깁니다.

```
logs/run-20261129-162001-12345/      ← 프로그램 실행마다 새 폴더 (이전 실행을 덮어쓰지 않음)
├── history.log                      ← 작업 이력
├── job-1.stdout                     ← 원본 바이트 그대로, 줄 수 제한 없음
├── job-1.stderr
└── ...
```

`history.log` 예:

```
2026-11-29 16:20:01.123 job=3 event=SUBMIT status=QUEUED pid=0 priority=1 cmd=ping -c 3 localhost
2026-11-29 16:20:01.124 job=3 event=START status=RUNNING pid=4242 wait=0.001s
2026-11-29 16:20:03.130 job=3 event=END status=FINISHED pid=4242 exit=0 signal=0 wait=0.001s run=2.006s paused=0.000s
```

이벤트 종류는 `SUBMIT`, `START`, `PAUSE`, `RESUME`, `STOP`, `KILL`, `EXEC_FAILED`, `END`, `LOG_DROPPED` 입니다.

- **응답성:** 디스크 I/O 는 전용 file writer 스레드만 합니다. poll 스레드와 스케줄러는 데이터를 큐에 복사만 하고 바로 돌아오고, 잠금을 잡은 채로 파일에 쓰지 않습니다.
- **디스크가 느릴 때:** 큐에 쌓인 데이터가 8MB 를 넘으면 파일 쪽 데이터만 버리고 `LOG_DROPPED` 이벤트로 버린 양을 남깁니다. 화면 로그와 스케줄링은 영향을 받지 않습니다.
- **FD 정리:** 작업의 출력 파이프가 모두 EOF 가 되면 그 작업의 로그 파일도 닫습니다. 모든 로그 파일은 `O_CLOEXEC` 로 열어서 작업 자식에게 새지 않습니다.
- **설정:** `scheduler_set_log_dir(dir)` 을 `scheduler_start` 전에 호출합니다. 기본값은 `logs`(실행 위치 기준)이고, `NULL` 이면 파일 로그를 끕니다. 폴더를 만들 수 없으면 파일 로그만 꺼지고 스케줄러는 정상 동작합니다. 현재 경로는 `scheduler_get_log_dir(buf, cap)` 으로 알 수 있습니다(UI 안내용).
- `fsync` 는 하지 않습니다(응답성 우선). 정상 종료하면 `scheduler_stop` 이 큐를 모두 파일에 쓴 뒤 끝납니다.

## 프로세스 그룹 · PID 재사용 안전성

- `kill` 과 `waitpid` 는 항상 scheduler mutex 안에서만 호출합니다. 회수하지 않은 자식(좀비 포함)의 PID 는 재사용되지 않으므로, "아직 회수하지 않은 우리 자식"에게만 시그널을 보냅니다.
- 그룹 ID 는 리더 PID 와 같습니다. 리더를 회수하기 전에는 그 그룹 ID 도 다른 프로세스가 가져갈 수 없습니다.
- 사용자가 중지한 작업의 리더가 먼저 죽고 손자가 SIGTERM 을 무시하며 남아 있으면, `waitid(..., WNOWAIT)` 로 종료만 확인하고 리더를 좀비로 둔 채 그룹 전체에 SIGKILL 을 보낸 뒤 회수합니다. 회수한 다음에는 그 그룹에 시그널을 보내지 않습니다.
- `waitpid(-1)` 은 쓰지 않고 자기 자식 PID 로만 회수합니다.

## UI 연동 (main 의 src/ui.c 와 연결 완료)

main 브랜치의 UI 를 이 브랜치에 병합해 실제 스케줄러와 연결했습니다. UI 디자인(수족관, 물고기, 색, 패널 배치)은 그대로이고, 연동에 필요한 동작만 바꿨습니다.

- **끝난 작업 유지:** 이전에는 FINISHED/FAILED/CANCELED 작업이 다음 샘플에서 바로 사라져서, 금방 실패한 작업의 stderr 를 볼 수 없었고, 출력 콘솔을 보는 중에 작업이 끝나면 목록 화면으로 돌아갔습니다. 이제 최근 끝난 작업 4개(`KEEP_DONE`)와 지금 상세 화면에 열려 있는 작업은 계속 표시됩니다(멈춘 물고기로 그려짐).
- **상세 화면:** `Job #N 상태 priority P` 뒤에 `exit N` 또는 `signal N`, 그 아래 `Run/Wait/Paused` 시간, `Time 시작 -> 종료`, 로그 파일 위치(`Log run-.../job-N.*`)를 표시합니다. 출력 콘솔은 한 줄 아래(10행)부터 시작합니다. 프로세스 상태 설명은 PID 줄로 합쳤습니다.
- **이벤트 로그:** 시작할 때 `Job logs: <경로>` 를 보여 주고, 종료 이벤트에 `(exit N)` / `(signal N)` 을 붙입니다.
- `tests/mock_backend.c` 에 `scheduler_get_job_times`, `scheduler_set_log_dir`, `scheduler_get_log_dir` 픽스처를 추가해 `make test-ui` 가 계속 빌드됩니다.
- `.gitignore` 에 `/logs/` 를 추가했습니다.

### 함수 사용법

```c
JobInfo jobs[64];
int n = scheduler_get_jobs(jobs, 64);          /* 가장 최근 64개, job_id 오름차순 */

OutputLog logs[100];
int m = output_get_log(job_id, logs, 100);      /* 최근 m 줄, 오래된 것부터 */
/* logs[i].sequence 는 계속 증가 → 마지막으로 그린 sequence 이후 것만 추가로 그리면 됨 */
```

- 등록 예: `const char *argv[] = {"ping", "-c", "3", "localhost", NULL}; scheduler_add_job(argv, 1);` 셸을 거치지 않으므로 `|`, `>`, `*` 는 해석되지 않습니다. 오류 코드는 `include/scheduler.h` 주석을 참고하세요(`-ENOENT` 명령 없음, `-EACCES` 실행 권한 없음 등).
- 로그 `text` 에는 프로그램 출력이 그대로 들어 있으므로 ESC 같은 제어 문자는 UI 에서 걸러서 표시해야 합니다.
- 제어 함수의 반환값 0 은 "요청 접수"입니다. 실제 상태는 다음 `scheduler_get_jobs` 결과로 확인하세요.
- 작업 상세 화면에 `scheduler_get_job_times` 의 등록/시작/종료 시각과 실행 시간을 표시할 수 있습니다.

## 모니터 연동

- `JobInfo.pid`(RUNNING/PAUSED/STOPPING 상태일 때)와 `ProcessInfo.pid` 를 비교하면 모니터 목록에서 "직접 실행한 작업"을 구분할 수 있습니다. 작업의 자식(손자 프로세스)은 `ppid` 로 찾을 수 있습니다.
- 스케줄러는 `SIGCHLD` 핸들러를 `SA_RESTART` 로 설치합니다. 다른 스레드의 `nanosleep`/`poll` 등이 드물게 `EINTR` 로 일찍 깨어날 수 있으니, 주기적으로 잠드는 코드는 `EINTR` 를 오류로 처리하지 말아 주세요.
- 다른 모듈은 `SIGCHLD` 를 `SIG_IGN` 으로 바꾸거나 `waitpid(-1)` 을 호출하면 안 됩니다.

## 테스트

`make test-scheduler` — UI/모니터 없이 실제 자식 프로세스로 16개 시나리오(검사 195개)를 확인합니다. 실행 시간은 약 6~7초입니다. 테스트용 자식 프로그램은 테스트 실행 파일 자신을 `--child <mode>` 로 다시 실행해 사용하므로 Makefile 을 수정할 필요가 없습니다. 파일 로그는 `/tmp` 의 임시 폴더에 쓰고 끝나면 지웁니다.

Valgrind 로 확인할 때는 아래처럼 실행하세요.

```bash
valgrind --leak-check=full --track-fds=yes --child-silent-after-fork=yes ./build/test_scheduler
```

`--error-exitcode` 를 붙이면 테스트 하나(exec 실패 시나리오)가 실패합니다. exec 에 실패한 fork 자식 안에서도 Valgrind 가 계속 동작하다가, `_exit(127)` 할 때 그 자식의 메모리/FD 를 검사합니다. fork 후 자식에는 다른 스레드가 없어서 그 스레드들이 가리키던 버퍼가 "lost" 로 보이고, Valgrind 가 종료 코드를 127 대신 `--error-exitcode` 값으로 바꿔 버립니다. 실제 프로그램(메인 프로세스)에는 메모리/FD 누수가 없습니다.
