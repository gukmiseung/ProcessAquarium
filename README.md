# Process Aquarium

Linux 프로세스를 수족관으로 시각화하고, 작업을 직접 등록·실행·제어하는 ELEC462 Team 6 프로젝트입니다. C와 ncurses로 만들었습니다.

- **모니터링**: 시스템의 프로세스와 시스템 정보를 주기적으로 읽어 수족관 화면에 보여 줍니다.
- **작업 실행**: 사용자가 등록한 프로그램을 스케줄러가 최대 3개까지 실제 프로세스로 실행하고, 일시정지·재개·취소를 지원합니다.
- **실시간 출력**: 실행한 작업의 stdout·stderr를 pipe + poll로 수집해 콘솔에 보여 주고, 파일로도 저장합니다.

## 개발 환경

Ubuntu 24.04 (WSL2 가능), C, GCC, pthread, ncurses.

```bash
sudo apt update
sudo apt install build-essential libncurses-dev git cloc
make
./aquarium
```

터미널 크기가 너무 작으면 화면이 깨질 수 있으니 넉넉하게 열어 주세요.

## 사용법

| 키 | 동작 |
| --- | --- |
| ↑ ↓ ← → / Tab | 작업(물고기) 선택 |
| Enter | 선택한 작업의 상세 화면과 출력 콘솔 |
| a | 작업 등록 (명령어와 인자 입력, Enter로 확정, Esc로 취소) |
| p / r / c | 선택한 작업 일시정지 / 재개 / 취소 |
| l | 이벤트 로그 (↑ ↓ PgUp PgDn Home End로 스크롤) |
| w | 상세 화면 확대 |
| 마우스 클릭 | 물고기 선택 |
| Esc | 이전 화면 |
| q | 종료 |

등록한 작업만 p / r / c로 제어할 수 있고, 관찰만 하는 프로세스는 읽기 전용입니다.

## 구조

```
UI (src/ui.c) ──────────────► scheduler  (src/scheduler.c)  작업 등록·선택·실행·제어
      │                            │
      │                            ├─ output (src/output.c)  출력 수집, 로그 파일
      └──────────────────────────► monitor (src/monitor.c)    프로세스·시스템 정보
main (src/main.c): monitor_start → scheduler_start(3) → ui_run → scheduler_stop → monitor_stop
```

모듈 사이에는 `include/*.h`의 공개 함수만 사용합니다. 스케줄러·출력 모듈의 내부 연결은 `src/output_internal.h`에만 있습니다.

## 스케줄러와 출력 수집

### 작업 선택

- 숫자 우선순위가 있는 작업이 먼저 실행됩니다(작은 숫자 우선, 같으면 등록 순서). 숫자를 주지 않은 작업(`SCHEDULER_AUTO_PRIORITY`)은 자동 배정됩니다.
- 자동 배정은 HRRN(Highest Response Ratio Next)으로 고릅니다. 점수는 `1 + 대기 시간 / 예상 시간`입니다.
- 예상 시간은 같은 명령(argv)으로 정상 종료한 최근 5회의 실행 시간 중앙값입니다. 기록이 없으면 전체 완료 작업의 중앙값을 쓰고, 그것도 없으면 먼저 등록한 순서로 시작합니다.
- 30초 이상 기다린 작업은 점수와 무관하게 먼저 실행해 굶는 일을 막습니다.
- 한 번 시작한 작업을 빼앗지 않는 비선점 방식이며, 동시에 실행하는 작업은 기본 3개입니다. 일시정지한 작업도 실행 슬롯을 차지합니다.
- 이 우선순위는 프로그램 안의 대기 순서이며 Linux의 CPU 스케줄링(nice)과는 별개입니다.
- QUEUED 행에는 대기 시간과 선택 기준이 표시되고, 상세 화면에서 대기 중에는 현재 값을, 실행 후에는 배정 당시 값을 볼 수 있습니다.

### 프로세스 실행과 제어

- `fork` + `execve`로 실행합니다. 셸을 거치지 않으므로 `*`나 `|` 같은 문자는 해석되지 않습니다.
- 작업마다 별도의 프로세스 그룹을 만들어, 일시정지(SIGSTOP)·재개(SIGCONT)·종료(SIGTERM)가 자식이 만든 프로세스까지 함께 적용됩니다.
- 취소는 SIGTERM을 보낸 뒤 2초 안에 끝나지 않으면 SIGKILL로 정리합니다. 대기 중인 작업은 바로 CANCELED가 됩니다.
- 실행 파일을 찾지 못하는 등 exec에 실패하면 FAILED(종료 코드 127)로 기록합니다.
- 종료 상태: FINISHED(정상 종료), FAILED(0이 아닌 종료 코드·예상하지 못한 시그널·exec 실패), CANCELED(사용자가 취소).
- 종료한 자식은 SIGCHLD로 감지해 바로 회수하며, 프로그램을 끝낼 때는 남은 자식을 모두 정리합니다.

### 실시간 출력과 로그 파일

- 작업마다 stdout·stderr를 pipe로 연결하고, 스레드 하나가 `poll`로 모든 작업의 출력을 동시에 읽어 줄 단위로 저장합니다(작업당 최근 256줄).
- 실행할 때마다 `logs/run-<시각>-<pid>/` 폴더를 만들고 `job-N.stdout`, `job-N.stderr`, `history.log`(등록·시작·일시정지·재개·중지·종료 이벤트)를 기록합니다. `logs/`는 `.gitignore`에 들어 있습니다.
- 파일 쓰기는 전용 스레드가 맡아서, 디스크가 느려도 화면 출력과 스케줄링은 멈추지 않습니다.
- 등록·시작·종료 시각과 대기·실행·일시정지 시간을 기록해 상세 화면에서 보여 줍니다.

### 스레드

| 스레드 | 역할 |
| --- | --- |
| 스케줄러 | 다음 작업 선택, 실행, 시그널 전달, 자식 회수 |
| 출력 poll | 모든 작업의 파이프와 SIGCHLD 알림 감시, 줄 단위 저장 |
| 파일 쓰기 | 큐에 쌓인 로그를 파일에 기록 |

잠금 순서는 scheduler mutex → output mutex → file queue mutex로 고정되어 있습니다.

## 역할 및 독립 개발

| 담당 | 역할 | 담당 파일 |
| --- | --- | --- |
| 김민서 | UI | src/ui.c, include/ui.h, tests/test_ui.c, tests/mock_backend.c |
| 국미승 | 스케줄러/출력 | src/scheduler.c, src/output.c, src/output_internal.h, 관련 헤더, tests/test_scheduler.c, tests/test_hrrn.c |
| 박세랑 | 모니터링/통합 | src/monitor.c, src/main.c, include/monitor.h, tests/test_monitor.c, Makefile |

## 테스트

```bash
make test             # 모니터 + 스케줄러 테스트
make test-scheduler   # 스케줄러 17개 시나리오 + HRRN 테스트 (HRRN은 실제 시간을 기다려 약 33초)
make test-monitor
make test-ui
```

- 스케줄러 테스트는 실제 프로세스를 실행해 우선순위·동시 실행 수·일시정지/재개·취소·exec 실패·출력 수집·로그 파일·종료 정리를 확인합니다.
- ThreadSanitizer(`-fsanitize=thread`)와 AddressSanitizer(`-fsanitize=address,undefined`)로도 빌드해 확인했습니다.
- Valgrind로 돌릴 때는 `--child-silent-after-fork=yes`를 쓰고 `--error-exitcode`는 쓰지 마세요. exec 실패 테스트의 종료 코드(127)가 바뀌어 실패로 보입니다.

