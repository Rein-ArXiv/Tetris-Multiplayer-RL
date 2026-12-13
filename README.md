# Tetris Multiplayer RL

60Hz 결정론적 Lockstep 동기화 기반의 멀티플레이어 테트리스와 강화학습(RL) 학습·추론 파이프라인을 담은 C++17 / Python 프로젝트입니다. 상용 게임 엔진 없이 Win32/WGL(Windows) 및 SDL2(Linux/macOS) 위에서 OpenGL 3.3 Core 2D 배치 렌더러와 XAudio2/SDL 오디오 백엔드를 직접 구동합니다.

저장소에는 다음 구성요소가 포함되어 있습니다.

- **게임 클라이언트 (`tetris`)**: 싱글플레이, 인게임 AI 대전(`Single vs Bot`), P2P 직결 및 온라인 매치메이킹/커스텀 룸 클라이언트
- **릴레이·게이트웨이 서버 (`tetris_relay_reactor`, `tetris_wss_gateway`)**: epoll/IOCP 이벤트 루프 기반 매치메이킹·프레임 릴레이·랭크 리플레이 검증 서버 및 TLS/WebSocket 프록시 게이트웨이
- **메타 API 서버 (`tetris_meta`)**: 게스트 계정·일회용 입장권(`gt1.*`)·RP 랭킹·XP 레벨·BP 상점·리더보드를 관리하는 HTTP + SQLite 서버
- **강화학습 및 ONNX 추론 (`tetris_py`, `python/`, `bot/`)**: C++ `SimGame` pybind11 바인딩, Gymnasium 단일/2인 대전 환경, PPO·Double DQN·CBMPI·A2C·CEM·MuZero 계열 학습 스크립트 및 C++ ONNX Runtime 추론 엔진
- **동행 학습 사이트 (`docs/learn/`, `docs/blog/`)**: 177개 누적 체크포인트와 Part 0~18 구현 문서

## 문서 안내

- 빌드 및 로컬 실행 순서: [docs/start-here.md](docs/start-here.md)
- 그래픽·사운드·게임 규칙 커스터마이징 위치: [docs/customization.md](docs/customization.md)
- 공개 서버 배포 및 TLS/프록시 구성: [docs/public-server-deployment.md](docs/public-server-deployment.md), [docs/release-readiness.md](docs/release-readiness.md)
- 보안 입장권(`WSS` + 일회용 티켓), 계정 복구, 서버 권위 판정 설계: [Part 16](docs/blog/part16-secure-admission.md), [Part 17](docs/blog/part17-guest-account-recovery.md), [Part 18](docs/blog/part18-authoritative-results.md)
- AI 캐릭터 로스터, Colab 학습 및 ONNX 배포: [docs/bots-and-colab.md](docs/bots-and-colab.md), [python/train/README_colab.md](python/train/README_colab.md), [model/bots/README.md](model/bots/README.md)

## 아키텍처

```mermaid
flowchart TB
    Client["tetris client<br/>src + platform + renderer + audio"]
    Sim["deterministic SimGame<br/>src/sim_game + core"]
    Session["lockstep session<br/>net/socket + framing + session"]
    Gateway["tetris_wss_gateway<br/>TLS + WebSocket"]
    Relay["tetris_relay_reactor<br/>admission + auth + queue/room + ranked validation"]
    Meta["tetris_meta<br/>HTTP API + SQLite"]
    PyBind["tetris_py<br/>pybind11"]
    Train["Python RL<br/>env + model zoo + checkpoint"]
    Export["ONNX export"]
    Bot["in-process bot<br/>ONNX Runtime / heuristic"]

    Client --> Sim
    Client --> Session
    Session <-->|WSS| Gateway
    Gateway <-->|loopback TCP| Relay
    Client -->|HTTPS API| Meta
    Relay --> Meta
    PyBind --> Sim
    Train --> PyBind
    Train --> Export
    Export --> Bot
    Bot --> Client
```

`SimGame`이 렌더링·오디오·네트워크와 분리된 단일 규칙 엔진 역할을 맡습니다. 멀티플레이 클라이언트의 로컬/원격 보드는 동일한 초기 시드와 틱별 입력 마스크만 교환하며, `Session`은 양쪽 입력이 모두 확보된 안전 틱(`safeTick`)까지만 시뮬레이션을 전진시킵니다. 랭크 PvP에서는 `tetris_relay_reactor`가 시드와 입력 스트림을 서버 측 `SimGame`으로 재현해 승패를 검증한 뒤 `tetris_meta`에 반영합니다. Python 학습 환경 또한 pybind11로 동일한 C++ `SimGame`을 호출해 학습과 실제 게임 간 규칙 불일치를 없앴습니다.

| 영역 | 주요 경로 | 역할 |
|---|---|---|
| 결정론 코어 | `src/sim_game.*`, `src/sim_grid.h`, `core/` | 테트리스 규칙, 입력 비트마스크, 7-bag RNG, 상태 해시 |
| 클라이언트 | `src/main.cpp`, `src/game.*`, `src/gui.*` | 화면 상태 전환, 60Hz 고정 스텝 루프, 즉시모드 UI |
| 플랫폼·표현 | `platform/`, `renderer/`, `audio/` | Win32/WGL 및 SDL2 백엔드, OpenGL 배치 렌더러, XAudio2/SDL 오디오 |
| 네트워크 | `net/` | TCP/WSS 소켓, 바이너리 프레이밍, Lockstep 세션, 하트비트 |
| 온라인 서버 | `server/`, `meta/`, `web/ranking/` | 이벤트 루프 릴레이, WSS 게이트웨이, SQLite 메타 API, 웹 리더보드 |
| RL·봇 | `bindings/`, `python/`, `bot/` | pybind11 바인딩, RL 학습 루프, ONNX 변환 및 C++ 추론 |

## 빠른 시작

### Windows

Visual Studio Build Tools(C++ 데스크톱 개발 워크로드 및 Windows SDK)가 설치된 환경에서 기본 Win32/WGL + XAudio2 클라이언트를 빌드합니다.

```powershell
cmake -S . -B build
cmake --build build --config Release
.\build\Release\tetris.exe
```

배포용 ZIP 번들(`dist\tetris-win-x64.zip`)은 패키징 스크립트로 생성합니다.

```powershell
.\scripts\release_win.ps1
```

ONNX Runtime(`third_party/onnxruntime`)과 학습된 모델(`model/bots/*.onnx`)을 포함한 빌드는 `-Bot` 옵션을 추가합니다.

```powershell
.\scripts\release_win.ps1 -Bot
```

### Linux / macOS

Linux와 macOS 클라이언트는 SDL2와 시스템 OpenGL 개발 패키지를 사용합니다. 서버 타깃만 빌드할 때(`-DTETRIS_BUILD_GAME=OFF`)는 그래픽 패키지가 필요하지 않습니다.

```bash
# Ubuntu / Debian
sudo apt install build-essential cmake libsdl2-dev libgl1-mesa-dev
```

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/tetris
```

루트 `Makefile`을 통해 빌드와 Linux 클라이언트 패키징을 바로 실행할 수도 있습니다.

```bash
make
make release-linux
```

## 주요 CMake 옵션

| 옵션 | 기본값 | 대상 타깃 | 설명 |
|---|---:|---|---|
| `TETRIS_BUILD_GAME` | `ON` | `tetris` | 게임 클라이언트 빌드 |
| `TETRIS_BUILD_TEST` | `ON` | `sim_hash_dump` 및 단위 테스트 | 결정론 해시, 리액터(epoll/IOCP), 타이머/오프로드, 랭크 판정, JSON 파서, 봇 리플레이 회귀 테스트 |
| `TETRIS_BUILD_RELAY` | `OFF` | `tetris_relay` | 연결당 스레드 모델의 학습용 참조 릴레이 서버 |
| `TETRIS_BUILD_REACTOR` | Linux·Windows `ON` | `tetris_relay_reactor` | `TETRIS_BUILD_RELAY=ON`과 함께 활성화 시 운영용 이벤트 루프 릴레이 생성 |
| `TETRIS_BUILD_META` | `OFF` | `tetris_meta` | HTTP + SQLite 계정·랭킹·상점·리더보드 서버 |
| `TETRIS_BUILD_WSS` | `OFF` (릴리스 `ON`) | `tetris`, `tetris_wss_gateway` | Boost.Beast + OpenSSL 기반 네이티브 WSS 클라이언트 및 TLS 게이트웨이 |
| `TETRIS_BUILD_PY` | `OFF` | `tetris_py` | pybind11 기반 Python 시뮬레이션 확장 모듈 |
| `TETRIS_BUILD_BOT` | `OFF` | `tetris`, `tetris_meta` | ONNX Runtime 기반 로컬 봇 추론 및 서버 PvE 리플레이 검증 |
| `TETRIS_USE_SDL2` | Windows `OFF`, 그 외 `ON` | `tetris` | SDL2 창·입력·OpenGL 컨텍스트·오디오 백엔드 선택 |
| `TETRIS_ENABLE_HTTPS` | `ON` | 클라이언트 및 릴레이 | OpenSSL 감지 시 `https://` 메타 서버 통신 활성화 |
| `TETRIS_ENABLE_DEBUG_UI` | `OFF` | `tetris` | 개발용 네트워크 HUD 및 상태 해시 덤프 단축키(`H`) 활성화 |
| `TETRIS_ENABLE_NET_TRACE` | `OFF` | `tetris` | 네트워크 세션 상세 트레이스 로그 출력 |
| `TETRIS_DEFAULT_RELAY_ENDPOINT` | `127.0.0.1:7777` | `tetris` | 메뉴 매치메이킹/커스텀 룸의 기본 릴레이 엔드포인트 |
| `TETRIS_DEFAULT_META_URL` | `""` | `tetris` | 기본 메타 API 서버 URL |

운영용 서버 3종(`tetris_relay_reactor`, `tetris_wss_gateway`, `tetris_meta`)은 CMake 프리셋으로 한 번에 빌드할 수 있습니다(Linux/Windows 지원).

```bash
cmake --preset servers-production
cmake --build --preset servers-production
```

## 멀티플레이 실행

P2P 직접 연결:

```bash
./tetris --host 7777
./tetris --connect 192.168.1.100:7777
```

릴레이 매칭 및 메타 서버 연동:

```bash
./tetris --meta https://api.example.com --queue wss://relay.example.com:8443/play
./tetris --meta https://api.example.com --relay wss://relay.example.com:8443/play
```

| CLI 옵션 | 환경변수 | 설명 |
|---|---|---|
| `--host <port>` | - | 직접 접속용 호스트 소켓 대기 |
| `--connect <host[:port]>` | - | 직접 접속 호스트에 연결 |
| `--queue <endpoint>` | - | 실행 즉시 릴레이 랜덤 매칭 큐 참가 (`host:port` 또는 `wss://.../play`) |
| `--relay <endpoint>` | `TETRIS_RELAY_ENDPOINT` | 메뉴의 Matchmaking / Custom Room 기본 릴레이 주소 지정 |
| `--meta <http(s)://host[:port]>` | `TETRIS_META_URL` | 계정·랭킹·아이콘 상점용 `tetris_meta` 주소 지정 |

공개 배포용 클라이언트 번들을 만들 때는 도메인을 빌드 시점에 주입합니다. 클라이언트 배포 번들에는 서버 바이너리가 포함되지 않습니다.

```bash
RELAY_ENDPOINT=wss://relay.example.com:8443/play \
META_URL=https://api.example.com \
./scripts/release_linux.sh
```

```powershell
.\scripts\release_win.ps1 `
  -RelayEndpoint "wss://relay.example.com:8443/play" `
  -MetaUrl "https://api.example.com"
```

## 서버 구성 및 운영

온라인 랭크 서비스는 **`tetris_meta` → `tetris_relay_reactor`(내부 루프백) → `tetris_wss_gateway`(외부 TLS `:8443`)** 순서로 기동합니다. 상세한 리버스 프록시·인증서·systemd 설정은 [docs/public-server-deployment.md](docs/public-server-deployment.md)를 참고하세요.

- **릴레이 바이너리 구분**: 실제 운영 배포 대상은 단일/샤딩 이벤트 루프 기반의 `tetris_relay_reactor`입니다. `tetris_relay`는 연결당 스레드 모델을 설명하기 위한 학습용 참조 구현이므로 서버 릴리스 번들(`scripts/release_server_linux.sh`)과 systemd 유닛에는 `tetris_relay_reactor`만 포함됩니다.
- **메타 서버 보호**: `tetris_meta`는 SQLite DB를 직접 소유하므로 `127.0.0.1:8080`(또는 내부 사설망)에만 바인딩하고 외부에는 HTTPS 리버스 프록시를 통해 공개 엔드포인트만 노출합니다. 경기 결과를 기록하는 `POST /v1/matches`와 입장권을 소비하는 `POST /v1/game-tickets/consume`은 `TETRIS_RELAY_SECRET` 공유 비밀키로 인증된 릴레이만 호출할 수 있습니다(로컬 단독 실험 시에만 `--allow-public-matches` 사용).
- **게이트웨이와 클라이언트 IP 전달**: 외부 클라이언트는 `tetris_wss_gateway`로 TLS/WebSocket 연결을 맺고, 게이트웨이가 `--forward-client-ip`로 전달한 원격 주소를 루프백 뒤의 `tetris_relay_reactor --loopback-only --trust-loopback-proxy`가 읽어 IP별 연결 예산을 적용합니다.

로컬/내부 기동 예시:

```bash
export TETRIS_RELAY_SECRET='change-this-long-random-secret'

# 1. 메타 서버 (루프백 바인딩)
./out/build/servers-production/tetris_meta --db tetris.db --http 127.0.0.1:8080

# 2. 운영용 리액터 릴레이 (루프백 전용 + 게이트웨이 프록시 신뢰)
./out/build/servers-production/tetris_relay_reactor \
  --port 7777 \
  --loopback-only \
  --trust-loopback-proxy \
  --meta http://127.0.0.1:8080 \
  --log-level info

# 3. 외부 WSS 게이트웨이
./out/build/servers-production/tetris_wss_gateway \
  --bind 0.0.0.0 \
  --port 8443 \
  --backend-port 7777 \
  --forward-client-ip \
  --cert /etc/tetris/fullchain.pem \
  --key /etc/tetris/privkey.pem
```

Linux 서버 배포 번들 생성:

```bash
./scripts/release_server_linux.sh
```

주요 릴레이 운영 파라미터:

- `--log-level info`: 포워딩 핫패스에는 로그 호출이 없어 트래픽 증가로 로그가 폭증하지 않으며, 기동 상태·IP별 거절 카운터·주기적 헬스 요약을 기록합니다.
- `--loops <N>`: 전면 루프 1개가 수락·인증·매칭 큐·룸을 전담하고 나머지 `N-1`개 샤드 루프가 매치 포워딩을 분담합니다(`N >= 3`부터 포워딩 다중 샤딩 동작).
- **IP별 이중 예산**: 인증 전 연결 수를 제한하는 핸드셰이크 상한과 인증 후 활성 연결 수를 제한하는 세션 상한(`--max-sessions-per-ip`, 기본 64)이 분리되어 있습니다. CGNAT/LAN 환경에서 동시 접속 한도를 늘릴 때는 `--max-sessions-per-ip`를 조정합니다.
- **명시적 거절 프레임 (`SERVER_REJECT`)**: 연결 상한 도달 시 소켓을 무응답으로 닫지 않고 `ServerFull`, `IpSessionLimit`, `IpHandshakeLimit`, `TxBudget`, `AuthBacklog`, `RoomGuessLimit`, `QueueNoShow` 사유 코드를 클라이언트에 회신하고 서버 상태 카운터에 집계합니다.

## 강화학습(RL) 및 인게임 봇

인게임 `Single vs Bot` 모드는 `assets/opponents.cfg` 캐릭터 프로필과 `model/bots/*.onnx`(또는 `model/*.onnx`)를 스캔해 상대를 구성합니다.

- `TETRIS_BUILD_BOT=OFF` 기본 빌드에서도 내장 BCTS 휴리스틱 봇(Lumen, Rook, Vega 및 `Heuristic (test)`)과 즉시 대전할 수 있습니다.
- `TETRIS_BUILD_BOT=ON`으로 빌드하고 ONNX 모델을 배치하면 신경망 정책 봇이 로스터에 활성화되며, `tetris_meta --bot-rewards` 활성화 시 서버 리플레이 검증을 거쳐 공용 상점 재화(BP)를 지급합니다.

주요 RL 모듈:

- `bindings/tetris_py.cpp`: 가비지 공격·상태 해시를 포함한 C++ `SimGame` pybind11 바인딩
- `python/common/env.py`, `env_versus.py`: 단일 보드 배치 및 2인 가비지 대전 Gymnasium 환경
- `python/common/models.py`, `checkpoint.py`: `TetrisPolicyNet` 아키텍처 및 체크포인트 직렬화
- `python/train/ppo_tetris.py`: Legal-action-masked PPO 학습 및 그리디 평가 루프
- `python/train/dqn_tetris.py`, `cbmpi_tetris.py`, `policy_gradient_tetris.py`, `cem_tetris.py`: Double DQN, CBMPI, REINFORCE/A2C/n-step AC, Cross-Entropy Method 학습기
- `python/train/muzero_tetris.py`: MuZero 스타일 학습 및 배포용 정책 네트워크 증류(`*.policy.pt`)
- `python/train/train_model_zoo_colab.ipynb`: Colab 클론·빌드·학습·ONNX 추출 통합 노트북
- `python/netbot/export_onnx.py`, `bot/bot_onnx.cpp`: PyTorch 체크포인트 → ONNX 변환 CLI 및 C++ ONNX Runtime 추론기

CLI에서 직접 PPO 학습 및 ONNX 추출을 실행하는 예시:

```bash
uv sync --dev --extra train --extra export
cd python
uv run python -m train.ppo_tetris \
  --steps 1000000 \
  --out checkpoints/aria_ppo_baseline.pt \
  --eval-every 10 \
  --eval-episodes 5

uv run python -m netbot.export_onnx \
  checkpoints/aria_ppo_baseline.pt \
  ../model/bots/aria_ppo_baseline.onnx
```

## 테스트 및 결정론 검증

`sim_hash_dump`와 CTest 스위트로 플랫폼 간 시뮬레이션 해시 일치 및 서버·네트워크 불변식을 검증합니다.

```bash
cmake --preset checks
cmake --build --preset checks
ctest --preset checks
```

Python 단위 테스트(`uv` 기반):

```bash
uv sync --dev
uv run python -m pytest python/tests
```

## 주요 기능 및 단축키

- **시뮬레이션·조작**: 60Hz 고정 틱 시뮬레이션, 7-bag RNG, DAS/ARR 이동, SRS 회전·월킥, T-Spin·콤보·Back-to-Back·가비지 큐, 고스트 피스, 리플레이 녹화/저장(`F5`/`F6`)
- **멀티플레이**: 직결 P2P(`--host`/`--connect`), 릴레이 매치메이킹 큐, 5자리 커스텀 룸, 인게임 채팅(`T`), `PING`/`PONG` 링크 상태 감지 및 창 이동 중 자동 스톨 하트비트, 주기적 상태 해시 감사
- **메타·커스터마이징**: 게스트 토큰 발급 및 복구 파일 관리, ELO 수식 기반 RP 랭킹(0 바닥), 누적 XP 레벨(최대 Lv.60), BP 아이콘 상점 및 실시간 회전 프리뷰, 플랫폼별 사용자 데이터 경로의 `settings.cfg` 자동 저장

| 키 | 동작 |
|---|---|
| `Arrow Left` / `Right` | 블록 좌우 이동 (DAS/ARR 적용) |
| `Arrow Up` | 시계 방향 회전 |
| `Arrow Down` | 소프트 드롭 |
| `Space` | 하드 드롭 |
| `F5` / `F6` | 리플레이 기록 시작 / 파일 저장 |
| `H` | 현재 상태 해시 덤프 (`TETRIS_ENABLE_DEBUG_UI=ON`) |
| `T` | 온라인 멀티플레이 채팅 입력 |
| `Esc` | 인게임 나가기 확인 모달 또는 입력 취소 |
| `R` / `Q` | 게임 오버 후 재시작 / 타이틀 화면 복귀 |

## 빌드 요구사항

- **공통**: C++17 컴파일러(MSVC 2019+, GCC 11+, Clang 14+), CMake 3.21+(프리셋 사용 시; 단독 `CMakeLists.txt`는 3.15+)
- **클라이언트 그래픽·오디오**: Windows는 Windows SDK(Win32/WGL/XAudio2), Linux/macOS는 SDL2 및 OpenGL 3.3 개발 헤더(`third_party/stb_truetype.h`, `stb_image.h`, `dr_mp3.h` 내장)
- **보안 연결 (`TETRIS_BUILD_WSS=ON`, `TETRIS_ENABLE_HTTPS=ON`)**: Boost.Beast(헤더) 및 OpenSSL 1.1.1+ / 3.x
- **메타 서버**: 내장 `third_party/sqlite3.{c,h}` 및 `third_party/httplib.h`
- **Python / RL**: `uv`, Python 3.12+, `pybind11`, `pytest` (학습·변환 시 `train`, `export` extra 추가)
