# Process Aquarium

Linux 프로세스를 수족관으로 시각화하고, 작업을 직접 등록·실행·제어하는 ELEC462 System Programming Team 6 프로젝트입니다. C와 ncurses를 사용해 실시간 프로세스 모니터링과 사용자 공간 작업 스케줄링을 구현했습니다.

---

## 주요 기능

| 기능 | 설명 |
| --- | --- |
| 실시간 프로세스 모니터링 | `/proc`에서 프로세스 상태, CPU 사용량, 메모리 및 시스템 정보를 주기적으로 수집 |
| 프로세스 관계 시각화 | 물고기 형태의 프로세스 표현, 부모·자식 트리 및 계보 강조 |
| 작업 등록 및 자동 스케줄링 | HRRN 기반 작업 선택 및 최대 3개 작업 동시 실행 |
| 프로세스 제어 | 등록한 작업의 일시정지, 재개, 취소 및 프로세스 그룹 관리 |
| 실시간 출력 확인 | 작업별 stdout·stderr를 수집하여 출력 콘솔에 표시 |
| 실행 기록 및 로그 관리 | 작업 상태 변경, 대기·실행 시간 및 출력 로그 기록 |

---

## 실행화면

120열 × 35행 터미널에서 실행한 화면입니다.

### 수족관 화면

![수족관 메인 화면](docs/screenshots/screenshot_main.png)

초록은 실행 중(`vmstat 1 120`, `sleep 60`), 노랑은 대기 중(`sleep 30`, `sleep 45`), 빨강은 일시정지(`sleep 90`), 파랑은 그 외 프로세스입니다. 동시 실행 제한(3개)에 따라 나머지 작업은 대기 큐에 남습니다.

### 작업 출력 콘솔

![작업 출력 콘솔](docs/screenshots/screenshot_console.png)

작업을 선택하고 Enter를 누르면 실행 시간과 stdout·stderr 출력을 실시간으로 확인할 수 있습니다.

### 작업 등록

![작업 등록 화면](docs/screenshots/screenshot_register.png)

`a` 키를 눌러 명령어와 인자를 입력하면 HRRN 방식으로 자동 스케줄링됩니다.

### 이벤트 로그

![이벤트 로그](docs/screenshots/screenshot_log.png)

`l` 키로 작업 등록, 시작, 일시정지 등 상태 변경 이력을 확인합니다.

---

## 개발 환경 및 실행

- Ubuntu 24.04 (WSL2 가능)
- C, GCC, Make, pthread, ncurses

```bash
sudo apt update
sudo apt install build-essential libncurses-dev git cloc

git clone https://github.com/gukmiseung/ProcessAquarium.git
cd ProcessAquarium
make
./aquarium
```

터미널은 최소 76열 × 21행이 필요합니다. 수족관과 작업 목록을 함께 보기 위해 120열 × 35행 이상을 권장합니다.

---

## 사용법

| 키 | 동작 |
| --- | --- |
| ↑ ↓ ← → / Tab | 작업(물고기) 선택 |
| Enter | 선택한 작업의 상세 정보 및 출력 콘솔 |
| a | 작업 등록 (명령어와 인자 입력 후 Enter, Esc로 취소) |
| p / r / c | 선택한 작업 일시정지 / 재개 / 취소 |
| l | 이벤트 로그 (↑ ↓ PgUp PgDn Home End로 스크롤) |
| w | 상세 화면 확대 |
| 마우스 클릭 | 물고기 선택 |
| Esc | 이전 화면 |
| q | 종료 |

등록한 작업만 p / r / c로 제어할 수 있으며, 기존 시스템 프로세스는 읽기 전용입니다.

### 작업 등록 예시

프로그램 실행 후 `a`를 눌러 다음 명령어 중 하나를 입력하고 Enter를 누릅니다.

| 명령어 | 확인할 기능 |
| --- | --- |
| `sleep 30` | 작업 실행, 일시정지, 재개, 취소 |
| `seq 1 100` | stdout 수집 및 출력 콘솔 |
| `ls /nonexistent` | stderr 수집 및 실패 상태 처리 |
| `sleep 5` | 정상 종료 및 실행 시간 기록 |

`sleep 30`을 여러 번 등록하면 동시 실행 제한(3개)과 대기 큐를 확인할 수 있습니다. 작업을 반복 등록하면 실행 시간 기록을 활용하는 HRRN의 동작도 확인할 수 있습니다.

명령어는 공백과 탭으로 구분됩니다. 셸을 거치지 않으므로 파이프(`|`), 리다이렉션(`>`), 와일드카드 및 따옴표 해석은 지원하지 않습니다.

---

## 시스템 구조

```text
UI (src/ui.c) ────────────► scheduler (src/scheduler.c)
      │                         │       작업 등록·선택·실행·제어
      │                         └─────► output (src/output.c)
      │                                 출력 수집·로그 파일
      └───────────────────► monitor (src/monitor.c)
                                        프로세스·시스템 정보

main: monitor_start → scheduler_start(3) → ui_run
      → scheduler_stop → monitor_stop
```

모듈 간에는 `include/*.h`의 공개 인터페이스를 사용합니다. 스케줄러와 출력 모듈의 내부 연결은 `src/output_internal.h`에서 관리합니다.

### 스레드 구성

| 스레드 | 역할 |
| --- | --- |
| 메인(UI) | ncurses 화면 갱신 및 사용자 입력 처리 |
| 모니터링 | 약 0.5초 간격으로 `/proc`에서 프로세스 및 시스템 정보 수집 |
| 스케줄러 | 대기 작업 선택, 실행, 시그널 전달 및 자식 프로세스 회수 |
| 출력 수집 | `poll()`로 작업별 파이프와 SIGCHLD 알림 감시 |
| 파일 기록 | 큐에 쌓인 출력 및 이벤트 로그를 파일에 기록 |

공유 데이터는 mutex로 보호하고, 작업 및 이벤트 알림에는 condition variable을 사용합니다. 스케줄러와 출력 모듈의 잠금 순서는 scheduler mutex → output mutex → file queue mutex로 유지합니다.

---

## 구현 방식

### 작업 스케줄링

사용자 인터페이스에서 등록한 작업은 HRRN(Highest Response Ratio Next) 방식으로 자동 배정됩니다. 응답률은 다음과 같이 계산합니다.

```text
Response Ratio = 1 + 대기 시간 / 예상 실행 시간
```

- 동일한 명령어와 인자(argv)를 가진 작업의 최근 최대 5회 실행 시간 중앙값을 예상 시간으로 사용합니다.
- 해당 명령어의 기록이 없으면 현재 세션의 전체 유효 실행 기록 중앙값을 사용하고, 기록 자체가 없으면 FIFO 방식으로 배정합니다.
- 정상 종료하고 일시정지 이력이 없는 작업만 실행 시간 기록에 반영합니다(종료 정리 중인 작업 제외).
- 30초 이상 대기한 작업은 우선 보호 대상으로 지정하여 실행 슬롯이 비면 등록 순서대로 먼저 배정합니다.
- 비선점 방식이며 최대 3개의 작업을 동시에 실행합니다. 일시정지한 작업도 실행 슬롯을 유지합니다.

스케줄러 API는 숫자 우선순위도 지원합니다. 보호 대상이 아닌 작업에서는 작은 숫자 우선순위가 먼저이며, 동일한 수동 우선순위는 FIFO로 처리합니다. 현재 UI에서는 자동 배정을 사용합니다.

이 스케줄러는 Linux 커널의 CPU 스케줄링을 변경하지 않고, 사용자 공간에서 등록한 작업의 실행 순서를 결정합니다.

### 프로세스 실행 및 제어

- `fork()`와 `execve()`로 실제 Linux 프로세스를 생성하고 실행합니다.
- `setpgid()`로 작업별 프로세스 그룹을 구성하고, `kill()`을 사용해 SIGSTOP, SIGCONT, SIGTERM을 전달합니다.
- 취소 요청 후 2초 이내에 종료되지 않으면 SIGKILL로 정리합니다. 대기 작업은 즉시 CANCELED 상태로 전환됩니다.
- SIGCHLD를 self-pipe 방식으로 전달하고 `waitpid()` 등으로 자식 프로세스를 회수합니다.
- 정상 종료, 실행 실패, 사용자 취소를 각각 FINISHED, FAILED, CANCELED로 구분합니다. exec 실패는 종료 코드 127로 기록합니다.

### 실시간 출력 및 로그

- stdout과 stderr를 각각 파이프로 연결하고 `poll()`과 non-blocking I/O를 사용해 여러 작업의 출력을 동시에 수집합니다.
- 작업별 최근 256줄을 출력 콘솔에서 확인할 수 있습니다.
- 파일 기록은 별도 스레드에서 처리하여 디스크 I/O가 출력 수집이나 스케줄링을 직접 지연시키지 않도록 구성했습니다.
- 등록·시작·종료 시각과 대기·실행·일시정지 시간을 상세 화면에서 확인할 수 있습니다.

로그는 실행할 때마다 `logs/run-<시각>-<pid>/`에 저장됩니다.

```text
logs/run-<시각>-<pid>/
├── job-N.stdout
├── job-N.stderr
└── history.log
```

`logs/`는 `.gitignore`에 포함되어 있습니다.

---

## 주요 시스템 프로그래밍 기술

| 기술 | 주요 함수 및 활용 |
| --- | --- |
| 프로세스 생성 및 실행 | `fork()`, `execve()` |
| 프로세스 상태 및 그룹 관리 | `waitpid()`, `waitid()`, `setpgid()`, `kill()` |
| 파일 및 디렉터리 접근 | `open()`, `read()`, `write()`, `close()`, `opendir()`, `readdir()` |
| IPC 및 출력 리다이렉션 | `pipe2()`, `dup2()` |
| I/O Multiplexing | `poll()`, `fcntl()` |
| 시그널 처리 | `sigaction()`, SIGCHLD, self-pipe |
| 멀티스레드 및 동기화 | pthread, mutex, condition variable |
| 터미널 UI | ncurses 기반 실시간 화면 갱신 및 입력 처리 |

## 팀원 및 역할

| 담당 | 역할 | 담당 파일 |
| --- | --- | --- |
| 김민서 | UI 및 프로세스 시각화 | `src/ui.c`, `include/ui.h`, `tests/test_ui.c`, `tests/mock_backend.c`, `Makefile` |
| 국미승 | 스케줄러 및 출력 수집 | `src/scheduler.c`, `src/output.c`, `src/output_internal.h`, 관련 헤더, `tests/test_scheduler.c`, `tests/test_hrrn.c` |
| 박세랑 | 모니터링 | `src/monitor.c`, `src/main.c`, `include/monitor.h`, `tests/test_monitor.c` |

공통 헤더와 모듈 인터페이스를 먼저 정의한 뒤 담당 기능을 독립적으로 개발했습니다. 스케줄러와 모니터링 기능은 feature 브랜치에서 개발하여 Pull Request로 통합하고, 통합 이후 UI와 스케줄러를 개선했습니다.

### 코드 규모 확인

```bash
cloc --include-lang=C .
```
