# Process Aquarium

Linux 프로세스를 수족관으로 시각화하고 작업을 실행·제어하는 ELEC462 Team 6 프로젝트.

현재는 **개발용 초기 뼈대**입니다. 실제 모니터링, 작업 실행, 멀티스레드, pipe/poll 및 애니메이션은 아직 구현 전이며, UI 독립 테스트에는 가짜 데이터를 사용합니다.

## 개발 환경

Ubuntu 24.04 (WSL2 가능), C, GCC, pthread, ncurses.

Ubuntu 터미널에서:

```bash
sudo apt update
sudo apt install build-essential libncurses-dev git cloc
make
./aquarium
```

q를 누르면 종료됩니다. 초기 실행 화면에 실제 데이터가 없는 것은 정상입니다.

## 역할 및 독립 개발

| 역할 | 브랜치 | 담당 파일 | 독립 테스트 |
| --- | --- | --- | --- |
| A UI | feature/ui | src/ui.c, include/ui.h, tests/test_ui.c, tests/mock_backend.c | make test-ui |
| B 스케줄러/출력 | feature/scheduler | src/scheduler.c, src/output.c, 관련 헤더, tests/test_scheduler.c | make test-scheduler |
| C 모니터링/통합 | feature/monitor | src/monitor.c, src/main.c, include/monitor.h, tests/test_monitor.c, Makefile | make test-monitor |

자세한 구현 순서, API 규칙 및 통합 방법은 [개발 안내](docs/DEVELOPMENT.md)를 참고하세요.

`make test`는 현재 비대화형 테스트 골격을 실행합니다. 실제 기능 검증은 담당자가 테스트를 보강해야 합니다.

## 평가 목표

주석 제외 C 코드 500줄 이상, 의미 있는 서로 다른 시스템 콜 5개 이상, 독립 핵심 기능 3개 이상(목표 6개 이상), pthread 동기화, IPC 및 poll 기반 실시간 출력 콘솔, README/Makefile. 최종 코드 분량은 `cloc --include-lang=C .`로 확인합니다. 테스트용 가짜 데이터와 초기 코드는 실제 구현 성과로 혼동하지 않습니다.

### 자동 작업 배정

수족관에서 `a`로 작업을 등록하면 빈 슬롯(기본 3개)에 자동 배정됩니다.
목록의 QUEUED 행에는 현재 대기 시간과 선택 기준이 표시됩니다.
동일한 프로그램과 인자로 정상 완료한 최근 5회의 슬롯 점유 시간 중앙값을 예상 시간으로 사용합니다.
표본이 없으면 전체 완료 이력의 중앙값을 쓰고, 전체 이력도 없으면 먼저 등록한 순서로 시작합니다.
슬롯이 비면 HRRN 점수(1 + 대기 시간 / 예상 시간)가 큰 작업을 선택합니다.
30초 이상 기다린 작업끼리는 먼저 등록한 순서로 다음 슬롯을 받습니다.
Enter로 선택한 작업의 상세 화면에서 대기 중에는 현재 값을, 실행 후에는 배정 당시 값을 확인할 수 있습니다.
