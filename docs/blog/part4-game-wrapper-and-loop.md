# Part 4: Game 래퍼와 메인 루프 — 고정 틱과 입력 누적

> **시리즈:** 제로부터 멀티플레이어 테트리스 + RL | [시리즈 목차](./README.md) | **Part 4**

---

## 이번 Part의 구현 계약

- **선행 상태:**
  - [Part 1](./part1-deterministic-simulation.md) 의 `SimGame`(`src/sim_game.cpp`, `src/position.cpp`) 과 `core/constants.h`(`TICKS_PER_SECOND`, `SECONDS_PER_TICK`), `core/input.h`(`InputBits`, `hasInput`), 그리고 `SimGame` 의 이벤트 플래그 (`lastLinesCleared`, `lastTSpinLines`, `lastGarbageReceived`, `gameOverEvent`, `hardDropEvent`).
  - [Part 2](./part2-platform-window-input.md) 의 `platform/platform.h` 와 백엔드 한 개 (`platform/win32.cpp` 또는 `platform/sdl.cpp`) — `platform_begin_frame`, `platform_key_pressed`, `platform_key_down`, `platform_present`, `platform_end_frame`.
  - [Part 3](./part3-rendering-and-ui.md) 의 `renderer/renderer.cpp`, `renderer/gl_api.cpp`, `renderer/text_gl.cpp`, `renderer/image_gl.cpp`, `renderer/shake.cpp`, `src/gui.cpp`, `src/colors.cpp`.
- **이번 Part의 파일:** `src/game.h`, `src/game.cpp`, `src/main.cpp`(본체), `core/replay.h`, `core/replay.cpp`, 그리고 `CMakeLists.txt` 의 `tetris` 타깃 확장.
- **연결점:** `Game` 이 `SimGame` 을 멤버로 소유하고 `draw_rect`/`draw_text` 로 위임한다. `main.cpp` 가 `platform_begin_frame()` 의 dt 를 받아 `SECONDS_PER_TICK` 어큐뮬레이터로 나누고, 누적 시간에 따라 `Game::SubmitInput` / `Game::Tick` 을 `SECONDS_PER_TICK` 길이의 고정 논리 틱으로 호출한다(렌더 프레임마다 0회 또는 여러 틱일 수 있다). 렌더는 `renderer_begin` → 드로우 → `renderer_end` → `platform_end_frame` 순.
- **완료 게이트:**
  1. `cmake -S . -B build -DTETRIS_USE_SDL2=ON && cmake --build build` 가 성공하고 저장소 루트에서 `./build/tetris` 가 뜬다.
  2. 메뉴에서 `Single Play` 를 고르면 보드가 뜨고, 톱아웃하면 `GAME OVER` 팝업과 `[R] Restart` / `[Q] Go to Title` 이 나온다. `R` 로 같은 시드의 새 판이 시작된다.
  3. `-DTETRIS_ENABLE_DEBUG_UI=ON` 으로 빌드하면 `H` 키가 `Hash single=0x...` 를 stdout 에 찍는다. 같은 시드 + 같은 입력이면 렌더 FPS 와 무관하게 같은 값이 나온다.

## 들어가며

Part 1에서 게임 로직을, Part 2~3에서 창과 렌더러를 만들었다. 이제 이것들을 `Game`과 `main.cpp`의 **게임 루프**로 묶는다.

게임 루프의 핵심 문제: `update()` 호출 빈도가 렌더 프레임률에 묶이면 게임 속도가 하드웨어에 종속된다. 이 저장소의 플랫폼 계층은 페이싱을 꺼도 `platform_end_frame` 이 240 fps 상한(`kUncappedMaxFps`, `platform/win32.cpp`·`platform/sdl.cpp`)을 걸어 렌더 루프가 수천 fps 로 CPU/GPU 를 태우는 것만은 막아 두었다. 그러나 상한은 자원 정책이지 정답이 아니다 — 상한 240 에서도 틱당 한 프레임이면 초당 240 번의 `MoveBlockDown()` 이 실행되어 블록이 4배 빨리 떨어진다. 페이싱을 켜더라도 60 FPS PC와 144 FPS PC에서 게임 속도가 다르다.

해결: **렌더링 속도와 시뮬레이션 속도를 분리**한다. 렌더링은 가능한 한 빠르게 (또는 프레임 페이싱에 맞춰), 시뮬레이션은 **논리 시간 1/60초의 고정 스텝**으로 진행한다. 실행 가능할 때 경과 시간에 맞춰 틱을 발행하며, OS가 정확한 간격으로 깨워 준다는 뜻은 아니다. 이 패턴이 고정 틱 어큐뮬레이터(fixed-tick accumulator)다.

---

## 1. `src/main.cpp` 지도 — 조립 지점의 책임 나누기

이 장을 읽기 전에 알아야 할 사실이 하나 있다. **`src/main.cpp`는 여러 기능이 합류하는 저장소의 조립 지점이며, 한 장의 범위로 완성되지 않는다.** 이 장은 입력 누적, 고정 틱 루프, 메뉴, Single 모드, 게임오버, 나가기 모달이라는 골격에 집중한다. 네트워크·봇·랭킹·설정은 같은 루프에 연결되지만 각각의 소유 문서에서 읽는 편이 흐름을 놓치지 않는다.

그래서 이 장의 `main.cpp` 인용은 대부분 **최종 형태의 일부**다. 줄 위치가 아니라
대표 심볼과 상태의 소유자를 기준으로 읽으면 기능이 추가되어도 지도가 낡지 않는다.

| 책임 영역 | 대표 심볼·상태 | 설명을 소유하는 문서 |
|---|---|---|
| 입력 수집과 반복 | `s_pendingInput`, `HorizontalRepeatInput`, `AccumulateInput`, `ConsumeInput` | **Part 4** |
| 앱 모드와 객체 수명 | `AppMode`, 모드별 `unique_ptr`, `MenuAction`, `GameOverState` | **Part 4**가 공통 전환 규칙을 설명하고 각 기능 문서가 자기 모드를 설명 |
| 초기화와 종료 | `platform_init`, `renderer_init`, `platform_fatal_error`, `renderer_shutdown`, `platform_shutdown` | **Part 4**, 설정 적용은 [Part 11](./part11-settings-and-options.md) |
| 고정 틱과 리플레이 | `accumulator`, `SECONDS_PER_TICK`, `ReplayData` | **Part 4** |
| 렌더 전용 효과 | `Callout`, 보드별 `ShakeState`, `apply_fx` | **Part 4** |
| 직결·relay 게임 세션 | `Session`, `safeTick`, HASH/DESYNC, 채팅과 링크 상태 | [Part 6](./part6-lockstep-networking.md), 큐·룸 전환은 [Part 7](./part7-relay-server.md) |
| 봇 선택과 실행 | `bot::discover_opponents`, `bot::Controller`, `BotSingle` | [Part 9](./part9-rl-onnx-bot.md) |
| 계정·랭킹·꾸미기 | meta 부트스트랩, 인증 토큰, `Customize`, 매치 결과 표시 | [Part 10](./part10-meta-and-ranking.md) |
| 사용자 설정 | `GameSettings`, 설정 로드·저장, `AppMode::Settings` | [Part 11](./part11-settings-and-options.md) |
| 화면별 렌더 | Menu·Single·Net·Bot·Room·Settings·Customize 분기 | 공통 렌더 수명은 **Part 4**, 화면별 상태 의미는 각 소유 문서 |

```mermaid
graph TB
    subgraph P4["Part 4 — 이 장이 세우는 골격"]
        IN["AccumulateInput / ConsumeInput"]
        MODE["AppMode와 모드별 자원 수명"]
        FX["보드별 shake / callout / apply_fx"]
        LOOP["고정 틱 루프와 리플레이"]
        RND["렌더 수명 + Single + 게임오버"]
        MODAL["나가기 모달 + 공통 종료"]
    end
    LOOP --> P6["Part 6<br/>Net 분기<br/>Net 렌더"]
    LOOP --> P9["Part 9<br/>봇 페이싱<br/>봇 렌더"]
    MODE --> P7["Part 7<br/>룸 로비/대기"]
    MODE --> P10["Part 10<br/>토큰<br/>상점"]
    MODE --> P11["Part 11<br/>설정 로드<br/>설정 화면"]
```

이 장에서는 `main.cpp`의 최종 분량을 예측하는 대신 **루프의 형태**를 확정한다. 시뮬레이션 갱신은 고정 틱 while 안에, 화면 출력은 렌더 단계에 둔다는 경계가 잡혀 있으면 네트워크·봇·추가 UI도 결정론을 흔들지 않고 같은 구조에 들어올 수 있다.

---

## 2. `Game`은 SimGame과 화면 사이의 어댑터다

Part 1의 `SimGame`은 화면과 장치를 모른다. Part 3의 renderer는 테트리스 규칙을 모른다. `Game`이 둘 사이에서 상태를 읽어 픽셀로 바꾸고, `main.cpp`가 객체의 수명과 호출 타이밍을 결정한다.

```mermaid
graph TB
    M[main.cpp<br/>AppMode·입력·수명·60Hz] --> G[Game<br/>위임·렌더·이벤트 소비]
    G --> S[SimGame<br/>결정론적 상태 전이]
    G --> R[renderer<br/>draw_rect / draw_image]
    G -. Part 5 .-> A[audio<br/>audio_init / audio_play_sound]
    M --> P[platform<br/>시간·키·마우스·창]
    M --> R
```

### 2.1 경계는 취향이 아니라 빌드가 강제한다

Game은 규칙 객체를 멤버로 소유하는 합성(composition)을 사용한다. 소유·호출 방향을 정한 설계와 **CMake의 타깃 경계**를 함께 확인한다.

`SimGame` 은 `TETRIS_SIM_SOURCES` 에만 들어간다.

**현재 소스 발췌 — `CMakeLists.txt`**

```cmake
# Pure simulation logic (no renderer/platform deps) — used by game, pybind11 module, and tests.
set(TETRIS_SIM_SOURCES
    src/sim_game.cpp
    src/position.cpp
)

set(TETRIS_SIM_HEADERS
    src/sim_game.h
    src/sim_grid.h
    src/sim_block.h
    src/sim_blocks.h
    src/position.h
    core/constants.h
    core/input.h
    core/rng.h
    core/hash.h
)
```

`sim_hash_dump`(`CMakeLists.txt`) 와 `tetris_py` 는 **이 두 변수만** 쓴다. 즉 `renderer/`, `audio/`, `platform/` 오브젝트 파일이 링크 라인에 아예 없다. 반대로 `Game` 은 `TETRIS_GAME_COMMON` 안에 있고, 그쪽에서만 `renderer/renderer.cpp` 와 오디오 백엔드가 함께 링크된다.

이 타깃 분리는 규칙 코드가 렌더러·오디오의 정의에 의존하는 오류를 발견하는 데 도움이 된다. 예를 들어 선언을 포함한 뒤 `SimGame`에서 실제 `draw_rect(...)` 호출을 추가하면, 해당 경로를 링크하는 실행 파일은 렌더러 정의가 필요해진다. 다만 헤더의 함수 선언을 포함하는 것만으로 `audio_init` 등의 미해결 심볼이 생기지는 않는다. 사용하지 않는 코드의 제거 여부나 공유 라이브러리의 미해결 심볼 정책도 결과에 영향을 준다. 의존 방향은 헤더 검토와 타깃 구성 검토로 확인하고, headless 빌드·실행을 함께 검사한다.

이 성질 덕분에 Part 8의 Python 학습 루프는 렌더러도 사운드 장치도 없는 서버에서 `tetris_py` 하나만 임포트해 초당 수만 틱을 돌릴 수 있다.

### 2.2 `Game` 의 공개 계약

**현재 소스 발췌 — `src/game.h`**

```cpp
class Game
{
public:
    Game(uint64_t seed = 0);
    ~Game();

    // Owns audio handles and reference aliases into sim. Copying would alias
    // another object's state and release its handles; moving requires rebinding.
    // Keep object identity stable; transfer ownership through unique_ptr<Game>.
    Game(const Game&) = delete;
    Game& operator=(const Game&) = delete;
    Game(Game&&) = delete;
    Game& operator=(Game&&) = delete;

    // ── 렌더링 ──────────────────────────────────────────────────────────────
    void Draw();
    void DrawBoardAt(int offsetX, int offsetY, int cellSize = 30);
    void DrawNextAt(int offsetX, int offsetY);
    // 축소 프리뷰 — 멀티/봇 모드용 (cellSize 작게). 보드 사이 좁은 갭에 들어감.
    void DrawNextMini(int offsetX, int offsetY, int cellSize);
    void DrawNextQueueMini(int offsetX, int offsetY, int cellSize,
                           int maxCount = SimGame::kNextPreviewCount,
                           int ySpacing = 48);
    // 가비지 큐 미리보기 바 — 보드 왼쪽(offsetX-8 위치)에 빨간 바 세로 그리기.
    // pending: 주입 대기 중인 행 수. 최대 표시 12행.
    static void DrawGarbageBar(int boardX, int boardY, int pending, int cellSize = 30);

    // ── 시뮬레이션 위임 ─────────────────────────────────────────────────────
    void SubmitInput(uint8_t inputMask);
    void Tick();
    void MoveBlockDown();

    // ── 해시 (결정론 검증) ──────────────────────────────────────────────────
    unsigned long long ComputeStateHash() const;

    // main.cpp 가 직접 읽는 SimGame 핸들
    SimGame sim;

    // SimGame 상태를 직접 참조하는 별칭 (하위 호환)
    bool& gameOver;
    int&  score;

private:
    void ConsumeSoundEvents();
    void DrawGrid(int offsetX, int offsetY, int cellSize = 30) const;
    void DrawBlock(const SimBlock& block, int offsetX, int offsetY, int cellSize = 30) const;
    void DrawBlockMini(const SimBlock& block, int offsetX, int offsetY, int cellSize) const;

    std::vector<Color> cellColors;

    // ── 오디오 핸들 (선택된 백엔드) ───────────────────────────────────────────────
    AudioHandle sndRotate  = 0;
    AudioHandle sndClear   = 0;
    AudioHandle sndDrop    = 0;
    AudioHandle sndGarbage = 0;
    bool audioAcquired = false;
    bool musicUser = false;
};
```

`sndRotate`부터 `musicUser`까지의 오디오 멤버와 `~Game()` 선언은 오디오 계층이 연결될 때 추가된다. Part 4 체크포인트의 `Game`은 `audio/audio.h`를 포함하지 않고 시뮬레이션·렌더링 책임만 가진다.

주목할 점 두 가지.

- **생성자에 `explicit` 이 없다.** `Game(uint64_t seed = 0)` 이므로 `Game g = 0;` 같은 암시적 변환이 문법적으로 가능하다. 실제 코드는 항상 `std::make_unique<Game>(sessionSeed)` 로 만들기 때문에 문제가 되지 않는다.
- **`ComputeStateHash()` 는 헤더 인라인이 아니다.** 선언만 헤더에 있고 정의는 `src/game.cpp` 에 있다. `Game` 헤더가 `SimGame::StateHash()` 의 구현 세부에 묶이지 않게 하는 평범한 분리다.

**현재 소스 발췌 — `src/game.cpp`**

```cpp
unsigned long long Game::ComputeStateHash() const
{
    return static_cast<unsigned long long>(sim.StateHash());
}
```

### 2.3 `gameOver` 와 `score` 는 값이 아니라 참조다

`gameOver`와 `score`는 별도 상태가 아니라 `sim.gameOver`, `sim.score`의 참조 별칭이다. 값을 복사하면 wrapper와 코어가 서로 다른 점수·종료 상태를 갖게 되므로 반드시 생성자 initializer에서 연결한다.

**현재 소스 발췌 — `src/game.cpp`**

```cpp
Game::Game(uint64_t seed)
    : sim(seed),
      gameOver(sim.gameOver),
      score(sim.score)
{
    cellColors = presentation_palette(GetCellColors());

    // 오디오 초기화 (참조 카운팅 -- 멀티플레이에서 두 번 호출해도 안전)
    audioAcquired = audio_init();
    if (audioAcquired)
    {
        sndRotate  = audio_load_sound("Sounds/rotate.mp3");
        sndClear   = audio_load_sound("Sounds/clear.mp3");
        sndDrop    = audio_load_sound("Sounds/drop.mp3");
        sndGarbage = audio_load_sound("Sounds/garbage.mp3");
        if (sharedMusic == 0) {
            sharedMusic = audio_load_sound("Sounds/music.mp3");
        }
        if (sharedMusic != 0) {
            ++sharedMusicUsers;
            musicUser = true;
            if (sharedMusicUsers == 1) audio_play_music(sharedMusic);
        }
    }
}
```

Part 4 체크포인트에서는 `cellColors = GetCellColors();` 까지만 필요하다. 완성형 생성자는 여기서 오디오 백엔드를 초기화하고 SFX를 인스턴스 소유로, BGM을 프로세스 공유 자원으로 등록한다. 규칙 엔진에는 오디오 의존성을 넣지 않고 `Game` 경계에서만 붙인다는 구조는 변하지 않는다.

참조 멤버라서 생기는 제약이 하나 있다: **`Game` 은 대입 불가능하다.** 참조 멤버가 있는 클래스는 암시적 `operator=` 가 삭제되기 때문이다. 그래서 `main.cpp` 는 재시작할 때 `*gameSingle = Game(seed)` 가 아니라 `gameSingle = std::make_unique<Game>(sessionSeed)` 로 **객체를 통째로 교체**한다 (`src/main.cpp`). 이렇게 교체하면 해당 `Game` 객체가 소유한 상태는 새 생성자로 초기화된다. 다만 전역·공유 자원과 `main`이 별도로 소유한 입력·누적 시간까지 초기화되는 것은 아니므로, 재시작 경계에서 그 상태도 따로 다뤄야 한다.

참조 멤버의 기본 복사는 새 객체의 sim에 다시 연결하는 연산이 아니다. 복사본의 score가
원본 sim.score를 계속 가리키는 반면 복사본 sim은 별도로 복사될 수 있다. 동시에 정수
오디오 핸들을 그대로 복사하면 두 소멸자가 같은 장치 자원을 해제하게 된다.

따라서 실제 Game은 복사 생성·대입과 이동 생성·대입을 명시적으로 삭제한다. 사용자 정의
소멸자가 있다는 사실만으로 복사 생성이 금지되지는 않는다. 기본 이동 역시 자기 sim으로
참조를 재연결하고 핸들/공유 카운트를 이전하는 정책을 자동으로 만들어 주지 않는다.

현재 main은 unique_ptr<Game>을 소유한다. 포인터를 이동하면 Game 객체는 같은 주소에
남고 소유자만 바뀐다. 새 게임은 make_unique로 새 객체를 만든다. 이미 빌린 Game/SimGame
참조는 해당 객체가 파괴되면 사용할 수 없으며, unique_ptr의 재대입으로 새 게임을 만들 때도
이 수명 경계를 지켜야 한다. SimGame 자체의 값 복사로 규칙 실험을 하는 것은 별도 계약이다.

### 2.4 `Game` 이 소유하는 것

| 소유물 | 정체 | 수명 | 소관 |
|---|---|---|---|
| `SimGame sim` | 결정론 상태 전부 (grid, blocks, RNG, score, 이벤트 플래그) | `Game` 과 동일 | Part 1 / Part 4 |
| `std::vector<Color> cellColors` | `GetCellColors()` 의 사본 (10칸) | `Game` 과 동일 | Part 3 |
| `bool& gameOver`, `int& score` | `sim` 내부를 가리키는 별칭 — 소유 아님 | — | Part 4 |
| `AudioHandle sndRotate/sndClear/sndDrop/sndGarbage` | 인스턴스별 SFX 핸들 | 생성자~소멸자 | Part 5 |
| `bool musicUser` + 익명 네임스페이스 `sharedMusic` / `sharedMusicUsers` | **인스턴스 간 공유** BGM 참조 카운트 | 마지막 `Game` 소멸까지 | Part 5 |
| `bool audioAcquired` | `audio_shutdown()` 을 부를 자격 표시 | 생성자~소멸자 | Part 5 |

마지막 세 줄이 중요하다. Net/BotSingle 모드에서는 `Game` 이 **두 개** 살아 있다. BGM 을 인스턴스마다 틀면 같은 곡이 두 번 겹쳐 나온다. 그래서 음악만 익명 네임스페이스의 `sharedMusic` + `sharedMusicUsers` 참조 카운트로 승격돼 있고, SFX 는 인스턴스마다 따로 로드한다. `Game::~Game()` 이 카운트를 내려 마지막 사용자가 음악과 백엔드를 정리한다. 일부 파일 로드가 실패하면 해당 효과음만 무음이 되며, 이미 얻은 핸들과 공유 카운트는 같은 소멸 경로로 회수된다. `Game`은 규칙 값과 별도로 장치 자원의 소유권과 해제 시점을 관리한다.

`Draw()` 계열은 **읽기만 한다.** `Grid()`, `GhostBlock()`, `CurrentBlock()`, `NextBlocks()` 를 renderer 호출로 바꿀 뿐 `SimGame` 상태를 변경하지 않는다.

`DrawGrid`는 `(row, col)`을 `x = offsetX + col * cellSize`, `y = offsetY + row * cellSize`로 바꾼다. `cellSize`는 칸 시작점 사이의 간격이며, 실제 사각형의 너비·높이는 `cellSize - 1`이다. 따라서 칸 오른쪽·아래쪽에 1 논리 단위의 간격이 남는다. 이 값은 확대된 drawable의 물리 픽셀 1개를 뜻하지 않는다. 현재 호출자는 양수인 크기를 전달하며, 임의 외부 값을 허용하는 범용 API로 쓰려면 크기와 좌표 연산 범위도 검증해야 한다.

색은 보드 규칙이 아니라 `Game`의 `cellColors`에서 고른다. 이 코드의 `draw_rect` 호출은 정점을 누적한다. 실제 GL 제출은 프레임 종료뿐 아니라 텍스처·뷰 오프셋 변경으로 배치를 비울 때에도 일어날 수 있다. 따라서 사각형 호출 수와 GL 드로우 호출 수는 일대일이 아니다. 보드를 읽는 것, CPU 정점을 만드는 것, GPU로 제출하는 것은 서로 다른 작업이다.

**현재 소스 발췌 — `src/game.cpp`**

```cpp
void Game::Draw()
{
    DrawGrid(11, 11);
    if (g_ghostEnabled && !sim.IsGameOver()) DrawBlock(sim.GhostBlock(), 11, 11);
    DrawBlock(sim.CurrentBlock(), 11, 11);

    const SimBlock& next = sim.NextBlock();
    switch (next.id)
    {
    case 3: DrawBlock(next, 255, 260); break;  // I
    case 4: DrawBlock(next, 255, 280); break;  // O
    default: DrawBlock(next, 270, 270); break;
    }
}
```

`g_ghostEnabled` 는 `src/game.cpp` 의 익명 네임스페이스 전역이고 `game_set_ghost_enabled(bool)` 로만 바뀐다. Part 4 체크포인트에서는 항상 `true` 이고, 설정 화면이 이 함수를 호출하는 것은 [Part 11](./part11-settings-and-options.md) 이다.

main loop의 호출 순서는 항상 다음과 같다.

```mermaid
sequenceDiagram
    participant M as main.cpp
    participant P as platform
    participant G as Game
    participant S as SimGame
    participant R as renderer
    M->>P: platform_begin_frame() → dt
    M->>M: AccumulateInput()
    loop accumulator >= SECONDS_PER_TICK
        M->>G: SubmitInput(mask)
        G->>S: sim.SubmitInput(mask)
        M->>G: Tick()
        G->>S: sim.Tick()
    end
    M->>R: renderer_begin({8,10,20,255})
    M->>G: DrawBoardAt(...)
    G->>R: draw_rect ×N
    M->>R: renderer_end() → platform_present
    M->>P: platform_end_frame() (프레임 페이싱)
```

이제 이 호출 순서를 프레임률과 무관하게 유지하는 메인 루프를 만든다.

---

## 3. 나이브 게임 루프의 문제

가장 단순한 게임 루프:

**예시(실제 저장소에는 없음)**

```cpp
while (!quit) {
    input();
    update();
    render();
}
```

이 루프의 문제는 `update()`의 실행 빈도가 하드웨어에 종속된다는 것이다.

| 환경 | FPS | update() 호출 | 결과 |
|------|-----|-------------|------|
| 프레임 페이싱 OFF (240fps 상한) | ~240 | 초당 ~240 | 블록이 4배 빨리 떨어짐 |
| 상한마저 없다면 | 수천 | 초당 수천 | 즉시 낙하 + CPU/GPU 낭비 |
| 60Hz 페이싱 | 60 | 초당 60 | 의도한 속도 |
| 144Hz 모니터 | 144 | 초당 144 | 2.4배 빠름 |
| 배터리 절약 모드 노트북 | 30 | 초당 30 | 절반 속도 |

표의 첫 두 행이 서로 다른 층의 문제라는 점을 구분해야 한다. `platform_end_frame` 의 240 fps 상한은 **자원 소모**를 막는 플랫폼 정책이고, 시뮬레이션 속도의 하드웨어 종속은 **정확성** 문제다. 상한을 아무리 조여도 두 번째 문제는 사라지지 않는다 — 240 이든 144 든 60 이 아닌 모든 값에서 게임 속도가 달라진다. 그래서 해법은 프레임률을 제어하는 것이 아니라 시뮬레이션을 프레임률에서 떼어내는 것이어야 한다.

셀 상태와 경과 시간은 서로 다른 단위다. 셀 좌표를 정수로 유지하면서도 시간을 누적해 이동 시점을 정할 수 있다. 이 프로젝트는 규칙의 중력·입력·리플레이를 정수 틱 단위로 표현하므로, 호스트 루프가 경과 시간을 틱 수로 바꾸고 시뮬레이션에는 틱별 입력을 전달한다.

Part 6의 lockstep은 "틱 N에서 입력 X를 적용"이라는 **정수 틱 번호**를 동기화 단위로 사용한다. 가변 간격의 갱신에도 순번을 붙일 수 있지만, 이 프로토콜은 피어마다 다른 시간 간격을 틱의 입력으로 합의하지 않는다. 같은 규칙·초기 상태에서 같은 틱별 입력 순서를 처리하도록 고정된 논리 시간 단위를 공유한다.

---

## 4. 고정 틱 어큐뮬레이터

### 4.1 핵심 아이디어

매 프레임 경과 시간(`deltaTime`)을 어큐뮬레이터에 누적하고, 어큐뮬레이터가 틱 간격(1/60초) 이상이면 틱을 실행한다:

$$\text{acc} \mathrel{+}= \Delta t$$ $$\text{while } \text{acc} \geq \frac{1}{60}: \quad \text{tick}(); \quad \text{acc} \mathrel{-}= \frac{1}{60}$$

렌더링은 어큐뮬레이터와 무관하게 매 프레임 실행된다. 시뮬레이션은 논리적으로 초당 60틱을 기준으로 진행하며, 한 렌더 프레임에 0개 또는 여러 틱이 들어갈 수 있다.

다음 표는 60 Hz의 몫과 나머지를 정수로 추적한다. 경과 나노초에 60을 곱한
값을 누적하고, 1,000,000,000당 한 틱을 발행한다. `phase`는 이 계산의 나머지다.

| 프레임 | 경과 시간 | 이전 phase + 추가량 | 발행 틱 | 다음 phase |
| --- | --- | --- | --- | --- |
| 1 | 18 ms | 0 + 1,080,000,000 | 1 | 80,000,000 |
| 2 | 15 ms | 80,000,000 + 900,000,000 | 0 | 980,000,000 |
| 3 | 17 ms | 980,000,000 + 1,020,000,000 | 2 | 0 |

프레임 3의 경과 시간만 보면 약 한 틱이지만, 앞서 남은 시간까지 합치면 두 틱을
진행할 수 있다. 이것이 **캐치업(catch-up)** 이다. 나머지는 다음 프레임으로 보존한다.
`while (acc >= step)`에서 뺄셈은 조건을 만족할 때만 수행하므로, 반올림한 설명 숫자로
조건을 무시하고 한 번 더 빼서 음수 나머지를 만드는 식으로 추적하면 안 된다.

실제 `src/main.cpp`는 아래처럼 float 초를 사용한다. 위 표는 [HTML 45차시의 정수
위상 추적](../learn/index.html#lesson-45)과 대응하며, 실제 float 계산의 비트 단위
출력을 나타내는 표는 아니다. 두 표현의 단위와 반올림 경계를 구분해서 읽는다.

### 4.2 틱 간격 상수

틱 간격은 Part 1이 도입한 `core/constants.h` 의 두 상수에서 온다.

**현재 소스 발췌 — `core/constants.h`**

```cpp
// Simulation tick rate (logic updates per second)
// [NET] Lockstep/rollback 네트코드에서 '틱'은 동기 단위입니다.
// 모든 피어/서버가 동일한 틱 카운터를 기준으로 
// 같은 입력을 같은 순서로 적용해야 결정론이 보장됩니다.
constexpr int TICKS_PER_SECOND = 60;
constexpr float SECONDS_PER_TICK = 1.0f / static_cast<float>(TICKS_PER_SECOND);
```

이 헤더는 `TETRIS_SIM_HEADERS`에 포함되어 시뮬레이션 경로에서 같은 논리 틱 단위를 사용한다. 다만 파일 목록에 넣는 것만으로 실행 속도가 정해지지는 않는다. 학습 환경의 한 행동이 몇 틱을 진행하는지, 클라이언트가 언제 입력을 소비하는지까지 함께 맞춰야 정책의 행동 간격이 같아진다.

### 4.3 루프의 실제 형태

**현재 소스 발췌 — `src/main.cpp`**

```cpp
    // 메뉴 Quit 요청 플래그. return 으로 즉시 끝내지 않고 메인 루프를 빠져나가
    // 파일 하단의 공통 정리 경로를 타기 위한 것 (MenuAction::Quit 참고).
    bool quitRequested = false;

    // ── 메인 루프 ───────────────────────────────────────────────────────────
    while (!quitRequested && !platform_should_close())
    {
        // 1) 입력 처리 + 델타타임
        float deltaTime = platform_begin_frame();
        if(botClaimOp.valid() && botClaimOp.wait_for(std::chrono::seconds(0))==std::future_status::ready) {
            auto r=botClaimOp.get();
            if(r.reward) {
                myBp=r.reward->bp;
                botRewardStatus=r.reward->awarded_bp ? "+"+std::to_string(r.reward->awarded_bp)+" BP earned" : "Daily bot BP limit reached";
            } else {
                const bool policyUnavailable=r.reason=="policy_unavailable" || r.reason=="model_unavailable";
                botClaimRetryable=!policyUnavailable && (r.status==0 || r.status==429 || r.status>=500);
                botRewardStatus=policyUnavailable ? "Opponent policy unavailable - no BP awarded"
                    : botClaimRetryable ? "BP not confirmed - retry below" : "Victory could not be verified";
            }
        }

        AccumulateInput(chatComposing);  // 엣지 트리거 입력을 매 프레임 누적
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
        // 2) 고정 틱 시뮬레이션 (60Hz)
        //   "나가기" 모달이 열려 있으면 Single/BotSingle 은 시간 진행 멈춤.
        //   Net 은 lockstep 동기 유지 필요 — 계속 진행 (모달은 오버레이 UI 일 뿐).
        const bool tickPauseForDialog = quitDialogOpen &&
            (app == AppMode::Single || app == AppMode::BotSingle);
        if (!tickPauseForDialog) accumulator += deltaTime;
        while (accumulator >= SECONDS_PER_TICK)
        {
            uint8_t inputMask = ConsumeInput(chatComposing);
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            else if (app == AppMode::Single && gameSingle)
            {
                gameSingle->SubmitInput(inputMask);
                gameSingle->Tick();
                apply_fx(gameSingle->sim, coLocal, shakeLeft);
            }
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            if (recording)
            {
                FrameInputs fr{}; fr.p1 = inputMask; fr.p2 = 0;
                replay.frames.push_back(fr);
            }
            accumulator -= SECONDS_PER_TICK;
        }
```

루프를 빠져나가는 길은 두 갈래다. `platform_should_close()`(창 닫기 요청 또는
초기화 실패 — §12.1), 그리고 메뉴의 Quit 이 세우는 `quitRequested` 플래그. 어느
쪽이든 루프 아래의 **공통 정리 경로 하나**로 합류한다. Quit 이 그 자리에서
`return 0` 하지 않고 플래그만 세우는 이유가 그것이다 — 종료 경로가 둘이 되면
한쪽에만 정리 코드가 추가되는 비대칭이 생긴다(§12.1).

`chatComposing`은 텍스트 입력 중 이동·회전 키가 게임 명령으로도 소비되는 것을
막는다. Part 4 체크포인트에서는 `AccumulateInput();` / `ConsumeInput();`처럼
인자 없이 부르며, 두 함수의 `bool suppress = false` 기본값이 같은 동작을 보존한다.
`tickPauseForDialog`는 확인 모달이 열린 동안 simulation tick만 멈춰 뒤의 게임이
계속 진행되지 않게 한다. `apply_fx`는 tick이 만든 이벤트를 소비해 callout과 보드별
shake로 바꾸지만 `SimGame`의 결정 상태에는 값을 되돌려 쓰지 않는다.

`core/replay.h`의 `FrameInputs`는 두 플레이어의 틱별 마스크를 갖는다. 같은 규칙 버전·초기 상태·시드와 적용된 모든 틱 입력을 기록해야 재현할 수 있다. 현재 F5/F6 경로는 로컬 inputMask와 p2=0을 기록하는 디버그 도구다. 경기 중간 상태나 온라인 양쪽 입력을 모두 담는 완전한 경기 기록기는 아니다. `F5` 로 기록을 시작하고 `F6` 으로 `out/replay.txt` 에 저장한다 (`src/main.cpp`).

이 구조의 성질:

| 상황 | 프레임당 틱 수 | 설명 |
|------|-------------|------|
| FPS > 60 | 0 또는 1 | 대부분 프레임에서 0~1틱 |
| FPS = 60 | 정확히 1 | 이상적 |
| FPS = 30 | 2 | 매 프레임 2틱씩 캐치업 |
| FPS 급락 (스파이크) | 다수 | 수십 틱 한꺼번에 실행 (§6에서 막는다) |

---

## 5. 입력 손실 문제

### 5.1 엣지 트리거의 특성

`platform_key_pressed()`는 이번 프레임의 눌림 전이를 기록한 값이다. Part 2의 `KeyEdges`가 사건마다 누적하므로 같은 펌프 안에서 down→up이 끝나도 관찰할 수 있다. 다음 프레임이 시작되면 이 기록은 초기화된다. 포커스를 잃으면 그보다 앞선 미전달 눌림을 취소한다.

문제: FPS가 높으면 60Hz 틱 사이에 여러 프레임이 지나간다. 키를 눌렀다 뗀 프레임이 틱 프레임과 어긋나면, 틱이 그 입력을 보지 못한다.

```text
시간축 →

프레임:  F1    F2    F3    F4    F5    F6    F7    F8
틱:                  T1                      T2
입력:         ↑눌림
              ↑뗌

F2에서 pressed=true. 그러나 T1은 F3에서 실행.
T1 시점에 pressed는 이미 false → 입력 소실!
```

### 5.2 증상

입력 누적이 없는 루프에서 렌더가 약240FPS, 규칙이60Hz라면 틱 하나 사이에 렌더 프레임이 약네 개 들어간다. 틱 없는 프레임에서 나온 pressed를 보관하지 않으면 짧은 좌우 이동·회전·하드드롭이 사라질 수 있다.

`platform_set_vsync(true)`는 swap interval과 소프트웨어 페이싱을 요청한다. 정확한60FPS나 프레임당1틱을 보장하지 않으며, 모니터·드라이버·부하·누산기 위상에 따라0틱 또는여러틱 프레임이 생긴다. 입력 보존은 표시 설정과 무관하게 성립해야 한다.

### 5.3 해결: AccumulateInput / ConsumeInput

```mermaid
flowchart LR
    subgraph "매 프레임"
        A["platform_key_pressed()"]
        B["s_pendingInput |= bit"]
    end
    subgraph "매 틱"
        C["mask = s_pendingInput"]
        D["s_pendingInput = 0"]
        E["mask |= HorizontalRepeatInput()<br/>+ held DOWN"]
        F["SubmitInput(mask)"]
    end

    A -->|"엣지 감지"| B
    B -->|"OR 누적"| C
    C --> D --> E --> F
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
// 키보드 입력 → 비트마스크 (core/input.h 의 INPUT_* 상수)
//
// platform_key_pressed()는 "이번 프레임에 처음 눌림"을 감지하는 엣지 트리거.
// frame pacing 없이 FPS가 상한(240)까지 오르면 60Hz 틱 사이에 여러 프레임이
// 지나가므로, 눌린 프레임과 틱 프레임이 어긋나면 입력이 소실된다.
// → 매 프레임 AccumulateInput()으로 엣지 입력을 누적하고,
//   틱에서 ConsumeInput()으로 소비 + held 키(DOWN/LEFT/RIGHT)를 합산한다.
//   좌우 held 반복은 DAS/ARR로 속도를 제한한다.
static uint8_t s_pendingInput = 0;
static int s_leftHoldTicks = 0;
static int s_rightHoldTicks = 0;

// DAS (Delayed Auto Shift) + ARR (Auto Repeat Rate) — 꾹 누르고 있을 때 자동 반복.
//   · DAS : 첫 눌림 이후 자동 반복이 시작되기까지의 대기 시간 (틱).
//   · ARR : DAS 이후 실제 반복 간격 (틱). 작을수록 빠르게 주르륵.
// 60Hz 기준, Tetris Guideline 기본 세팅에 맞춤:
//   DAS=8  → 약 133ms (Guideline 기본 ~170ms, 경쟁 세팅 100~133ms 중 중간).
//   ARR=3  → 약 50ms (20칸/초). Guideline 기본값 (Tetris Friends 등) 과 동일 체감.
// 더 공격적으로 하고 싶으면 ARR 을 2 (30칸/초) 나 1 (60칸/초) 로 줄여도 된다.
static constexpr int kHorizontalDasTicks = 8;
static constexpr int kHorizontalArrTicks = 3;

static uint8_t HorizontalRepeatInput()
{
    const bool leftDown = platform_key_down(PKEY_LEFT);
    const bool rightDown = platform_key_down(PKEY_RIGHT);
    // 양손 다 떼거나 둘 다 누르면 DAS 카운터 리셋 — 방향이 확정되면 0 부터 재시작.
    if (leftDown == rightDown)
    {
        s_leftHoldTicks = 0;
        s_rightHoldTicks = 0;
        return 0;
    }

    int& ticks = leftDown ? s_leftHoldTicks : s_rightHoldTicks;
    int& otherTicks = leftDown ? s_rightHoldTicks : s_leftHoldTicks;
    otherTicks = 0;

    uint8_t bit = leftDown ? INPUT_LEFT : INPUT_RIGHT;
    uint8_t out = 0;
    // ticks == kHorizontalDasTicks 인 순간부터 ARR 주기로 반복 발사.
    // AccumulateInput 가 edge 눌림 틱에 이미 한 번 쏘므로, 그 사이의 DAS 구간은
    // 의도된 "버튼 눌렸지만 피스가 정지" 구간 (double-tap 로 한 칸 톡 움직일 여유).
    if (ticks >= kHorizontalDasTicks &&
        ((ticks - kHorizontalDasTicks) % kHorizontalArrTicks) == 0)
    {
        out = bit;
    }
    ticks++;
    return out;
}

static void AccumulateInput(bool suppress = false)
{
    if (platform_input_cancelled()) {
        s_pendingInput = 0;
        s_leftHoldTicks = s_rightHoldTicks = 0;
    }
    if (suppress)
    {
        s_pendingInput = 0;
        s_leftHoldTicks = 0;
        s_rightHoldTicks = 0;
        return;
    }  // 채팅 입력 중 — 게임 키 흡수 중단
    if (platform_key_pressed(PKEY_LEFT))  s_pendingInput |= INPUT_LEFT;
    if (platform_key_pressed(PKEY_RIGHT)) s_pendingInput |= INPUT_RIGHT;
    if (platform_key_pressed(PKEY_UP))    s_pendingInput |= INPUT_ROTATE;
    if (platform_key_pressed(PKEY_SPACE)) s_pendingInput |= INPUT_DROP;
}

static uint8_t ConsumeInput(bool suppress = false)
{
    uint8_t mask = s_pendingInput;
    s_pendingInput = 0;
    if (suppress)
    {
        s_leftHoldTicks = 0;
        s_rightHoldTicks = 0;
        return 0;
    }

    const bool leftDown = platform_key_down(PKEY_LEFT);
    const bool rightDown = platform_key_down(PKEY_RIGHT);
    if (leftDown && rightDown)
    {
        mask &= static_cast<uint8_t>(~(INPUT_LEFT | INPUT_RIGHT));
    }
    mask |= HorizontalRepeatInput();
    if (platform_key_down(PKEY_DOWN)) mask |= INPUT_DOWN;
    return mask;
}
```

수식으로 표현:

$$\text{tickInput} = \text{pending} \;|\; \text{held}$$ $$\text{pending} \leftarrow 0 \quad (\text{소비 후 클리어})$$

**엣지 입력(pressed)** 과 **레벨 입력(held)** 의 처리가 다른 이유:

| 입력 유형 | 예시 | 처리 |
|----------|------|------|
| 엣지 (pressed) | 회전, 하드 드롭, 좌/우 첫 이동 | 누적 후 1회 소비 |
| 레벨 (held) | 소프트 드롭, 좌/우 홀드 반복 | 매 틱 실시간 상태 |

좌우 홀드 반복은 DAS/ARR 방식이다. 처음 누른 순간은 `AccumulateInput` 의 `platform_key_pressed()` 가 누적해 즉시 1칸 이동하고, 이후 `HorizontalRepeatInput()` 이 8틱(≈133 ms) 대기한 뒤 3틱(≈50 ms) 마다 한 번씩 같은 방향 비트를 추가한다. 양쪽 방향키가 동시에 눌리면 `leftDown == rightDown` 이 성립해 카운터가 리셋되고, `ConsumeInput` 쪽에서도 엣지 비트까지 `&= ~(INPUT_LEFT | INPUT_RIGHT)` 로 지워 완전한 중립을 만든다. 두 지점이 짝을 이뤄야 "좌우 동시 누름 = 정지" 가 성립한다.

`suppress` 인자는 Part 6에서 채팅 입력 중일 때 `true` 로 들어와 게임 키를 흡수하지 않게 한다. 호출부 `AccumulateInput(chatComposing)` / `ConsumeInput(chatComposing)` 과 `chatComposing` 이 켜지는 자리(`src/main.cpp`)는 모두 Part 6 소관이므로, Part 4 체크포인트에서는 인자 없이 호출한다.

> **히스토리 각주** — 초기 커밋(`7937b89` 이전) 에는 `HorizontalRepeatInput()` 이 존재하지 않아 `platform_key_pressed()` 의 edge trigger 만으로 좌우 이동이 일어났다. 이 구조에서는 꾹 눌러도 edge 가 한 번밖에 안 잡혀 한 칸만 이동 후 멈추는 "홀드 반복 없음" 증상이 발생했다. `d9524cf` 에서 위의 DAS/ARR 로직을 추가해 해결.

소프트 드롭은 "키를 누르고 있는 동안 일정 주기로 아래로 이동"하므로 held 상태를 매 틱 직접 확인한다. 회전과 하드 드롭은 "한 번 누르면 한 번 실행"이므로 엣지 트리거를 누적해야 한다.

플랫폼의 프레임 기록과 `s_pendingInput`은 수명이 다르다. 포커스 상실 시 플랫폼만 초기화하면 0틱 프레임에서 보관했던 회전·드롭이 복귀 후 실행될 수 있다. `platform_input_cancelled()`를 확인해 틱 버퍼와 DAS 카운터를 먼저 비우고, 취소 뒤 도착한 새 pressed를 수집한다. 틱이 없는 프레임에도 이 취소 처리는 실행한다.

### 5.4 멀티틱 캐치업 시 주의점

프레임이 길어서 한 프레임에 3틱이 실행되는 경우, `ConsumeInput()`이 첫 번째 틱에서 pending을 클리어하므로 나머지 틱은 **held 키에서 생성된 입력만** 실행된다. 이것은 의도된 동작이다: 사용자가 한 번 누른 회전/하드드롭 키가 여러 틱에 걸쳐 반복 적용되면 "스페이스 한 번 눌렀는데 블록 3개가 하드 드롭" 되는 현상이 발생한다.

다만, 캐치업 도중에도 held 키(소프트 드롭, 좌우 DAS/ARR)는 매 틱 반영된다. 이것도 의도된 동작: 키를 누르고 있으면 캐치업 틱에서도 `s_leftHoldTicks` 카운터가 같은 속도로 진행된다.

---

## 6. deltaTime 스파이크와 100 ms 클램프

### 6.1 문제: 창 드래그

일부 창 시스템에서는 타이틀바 드래그 중 모달 메시지 루프가 처리를 점유해 게임의 메인 루프가 멈출 수 있다. OS·창 관리자에 따라 다르며, 디버거 중단이나 긴 작업도 비슷한 정지를 만든다. 측정 구간이 2초라면 **상한 적용 전 경과 시간**은 약 2.0초다. 현재 platform_begin_frame은 이를 0.1초로 제한해 반환한다.

상한 없이 2초를 누적하고 정확한 60 Hz 시간 배분을 적용하면 120틱 분량이 생긴다. 이를 화면을 다시 그리기 전에 모두 처리하면 블록의 이동·고정 등 여러 변화가 한 화면에 합쳐 보일 수 있다. 실제 이동 칸 수와 고정 여부는 중력 간격·보드·입력 상태에 따라 달라진다.

### 6.2 클램프는 플랫폼 계층이 이미 걸어 놓았다

이 실패 모드와 그 방어는 [Part 2](./part2-platform-window-input.md) 의 `platform_begin_frame` 이 담당한다. 두 백엔드가 **표현은 다르지만 같은 상한**을 건다:

- Win32: `platform/win32.cpp` 의 `return dt < 0.1f ? dt : 0.1f;`
- SDL2: `platform/sdl.cpp` 의 `return std::min(dt, 0.1f);`

`platform/platform.h` 의 주석 `MAX_DELTA = 100ms 클램핑 포함` 이 이 계약을 인터페이스 문서로 못 박아 둔 것이다. 따라서 현재 `main.cpp`는 이 상한을 다시 적용하지 않는다. 여러 계층에서 제한할 수도 있지만,
각 제한의 목적과 최종 허용량을 명시해야 한다. 이 저장소는 플랫폼의 계약을 사용한다.
강의 체크포인트의 플랫폼 API는 별도로 버전 관리되므로 같은 제한이 있다고 추측하지 않는다.

### 6.3 어큐뮬레이터 쪽에서 본 의미

100 ms 상한은 한 프레임에 추가하는 논리 시간의 양을 제한한다. 루프가 남긴 시간이
한 스텝 미만이라는 전제에서, 정확한 산술로 60틱/초를 계산하면 한 프레임에 최대 6틱이다.
실제 float 경계에서는 근삿값을 사용하므로, 이 식을 모든 구현의 엄밀한 실행 횟수 증명으로
대신 쓰면 안 된다. 강의의 정수 위상 어댑터는 나머지 범위와 정수 나눗셈으로 상한을 정한다.

1. **따라잡기 작업량 제한.** 긴 정지 뒤 수초 분량을 한 번에 실행하는 상황을 줄인다.
   그러나 Tick 한 회나 렌더링 자체가 비싸면 여전히 프레임은 늦어진다. 시간 상한이
   과부하를 원천 제거하거나 목표 FPS를 보장하지는 않는다.
2. **잔여 시간 유지.** 처리한 스텝을 빼고 나머지를 다음 프레임으로 넘긴다.
   값의 크기를 작게 유지하지만 부동소수점 반올림 오차를 없애지는 않는다.

클램프를 넘은 경과 시간은 다음 프레임으로 미뤄 두지 않고 버린다. 두 플랫폼 모두
`s_frame_start = now`로 측정 기준을 갱신한 뒤 제한한 dt를 반환하기 때문이다.
시간 제한만 사용하는 로컬 진행에서는 버린 양만큼 규칙에 배정하는 시간이 줄어든다.

**시간 상한과 작업 예산은 서로 다른 제한이다.** 입력 시간을 100ms로 자르는 정책과,
시간은 전부 보관하되 한 프레임에 6틱만 처리하는 정책은 긴 정지 뒤의 상태가 다르다.
후자는 밀린 전체 틱이 남으므로, 다음 호출에서도 그 분량을 처리할 수 있다. 반대로 처리하지
못한 전체 틱 분량을 버리고 한 틱 미만의 나머지만 유지할 수도 있다.
[HTML 46차시](../learn/index.html#lesson-46)는 세 정책을 같은 정수 입력과 보고 형식으로 비교한다.

| 클램핑 값 | 정확한 산술에서의 최대 틱 수 | 장점 | 단점 |
|----------|-------------|------|------|
| 0.05s (50ms) | 3틱 | 정지 후 한 번에 진행할 양이 작음 | 50ms를 넘는 프레임의 초과 시간 손실 |
| 0.1s (100ms) | 6틱 | 50ms보다 더 많은 경과 시간 허용 | 최대 여섯 틱의 변화가 한 화면에 보일 수 있음 |
| 1.0s | 60틱 | 긴 정지 뒤 더 많이 따라잡음 | 한 프레임의 시뮬레이션 작업량 증가 |
| 클램핑 없음 | 경과 시간에 비례 | 경과 시간을 임의로 버리지 않음 | 긴 정지 후 따라잡기 비용 증가 |

30FPS의 프레임은 약 33.3ms이므로 50ms 상한보다 작다. 이 상한 때문에 매 프레임
시간이 잘리지는 않는다. 반면 100ms의 정지는 눈에 보일 수 있으며, 상한은 인지 불가능한
값이 아니라 반응성과 진행량 사이의 정책 선택이다.

Net 모드는 경과 시간으로 도는 바깥 루프 안에서 `safeTick`까지의 입력을 처리하는
별도 while을 사용한다. 입력 준비 조건이 충족되면 바깥 루프 한 번에도 여러 시뮬레이션
틱을 진행하므로, 위의 6틱 계산을 온라인 경기 전체의 실행 횟수 상한으로 적용할 수 없다.
이 경로의 작업 예산을 추가하려면 미처리 입력·틱 번호를 보존하며 별도로 제한해야 한다.

메인 스레드가 멈춘 동안 `Session`의 ioThread가 `INPUT(t, 0)` 하트비트를 보냈다면,
메인 루프는 `heartbeatTickEnd()`까지 `localInputs`를 0으로 채워 상대가 본 입력과 맞춘다.
실제 진행량은 입력 도착·inputDelay·카운트다운·경기 상태에 달려 있다. 로컬 경과 시간의
클램프와 네트워크 틱의 따라잡기는 각자의 진행 기준을 가진다.

---

## 7. 입력 비트마스크

### 7.1 설계

입력 표현은 Part 1이 도입한 `core/input.h` 하나로 끝난다.

**현재 소스 발췌 — `core/input.h`**

```cpp
#pragma once
#include <cstdint>

// Bitmask representing per-tick inputs
// 같은 규칙 버전·초기 상태·시드·틱별 입력 순서가 재현의 전제다.
// 마스크는 요청의 집합이며, 처리 순서는 SubmitInput이 정한다.
enum InputBits : uint8_t {
    INPUT_NONE   = 0,
    INPUT_LEFT   = 1 << 0,
    INPUT_RIGHT  = 1 << 1,
    INPUT_DOWN   = 1 << 2,
    INPUT_ROTATE = 1 << 3,
    INPUT_DROP   = 1 << 4,
};

inline constexpr uint8_t INPUT_KNOWN_MASK =
    INPUT_LEFT | INPUT_RIGHT | INPUT_DOWN | INPUT_ROTATE | INPUT_DROP;

// Validate wide parsed values BEFORE narrowing to uint8_t. Zero is valid.
// Both direction bits are allowed; their meaning belongs to the simulation.
inline constexpr bool isValidInputMask(uint64_t value) noexcept {
    return (value & ~uint64_t(INPUT_KNOWN_MASK)) == 0;
}

// Tests overlap; INPUT_NONE (zero) is never reported as present.
inline constexpr bool hasInput(uint8_t mask, InputBits bit) noexcept {
    return (mask & bit) != 0;
}
```

현재 입력 계약은 한 틱의 조작을 `uint8_t` 비트마스크 하나에 담는다. 열거값에
나열된 조작은 서로 다른 비트를 차지하므로 동시에 눌린 키도 한 값으로 보존된다.
이 설계의 이점은 다음과 같다.

1. **직렬화 효율**: lockstep의 `INPUT` payload가 플레이어마다 틱당 1바이트다.
2. **OR 누적**: `s_pendingInput |= INPUT_LEFT`로 발생 여부 병합. 같은 비트를 다시 OR해도 한 번 설정된 상태를 유지한다.
3. **입력 값의 양**: p1/p2 두 마스크의 원시 값은 60Hz에서 초당120바이트다. 현재 리플레이 파일은 시드·틱 수·인덱스·십진수·공백·개행을 저장하므로 실제 파일 크기는 더 크다.
4. **언어 간 계약**: Python framing과 placement 입력 확장기도 같은 마스크를
   생성한다. RL의 배치 행동 공간은 별도 표현이지만, 선택한 배치를 틱 입력으로
   풀어낼 때 이 계약으로 합류한다.

### 7.2 동시 입력과 처리 순서

비트마스크이므로 동시 입력이 자연스럽게 표현된다. `INPUT_LEFT | INPUT_ROTATE` (= `0b01001`) 하나로 "왼쪽 + 회전" 이 전달된다.

`SimGame::SubmitInput` 이 각 비트를 처리하는 **순서**가 결정론에 직접 영향을 미친다. 같은 비트마스크에 대해 모든 피어가 동일한 순서로 처리해야 한다.

**현재 소스 발췌 — `src/sim_game.cpp`**

```cpp
void SimGame::SubmitInput(uint8_t inputMask)
{
    if (gameOver) return;

    if (hasInput(inputMask, INPUT_LEFT))   MoveBlockLeft();
    if (hasInput(inputMask, INPUT_RIGHT))  MoveBlockRight();

    // DOWN이 처음 관찰된 호출은 즉시 시도하고, 이후 3호출을 건너뛴다.
    // 한 틱당 SubmitInput 1회라면 4틱 주기: 60Hz에서 초당 15회 시도.
    // 자연 중력은 Tick에서 별도로 더해진다. false가 관찰되면 다음 눌림을 재준비한다.
    // 이 카운터는 미래 전이에 영향을 주므로 상태 해시에 포함한다.
    constexpr int kSoftDropCooldownTicks = 3;
    if (hasInput(inputMask, INPUT_DOWN)) {
        if (softDropCounterTicks <= 0) {
            MoveBlockDown();
            softDropCounterTicks = kSoftDropCooldownTicks;
        } else {
            softDropCounterTicks--;
        }
    } else {
        softDropCounterTicks = 0;
    }

    if (hasInput(inputMask, INPUT_ROTATE)) RotateBlockImpl();
    if (hasInput(inputMask, INPUT_DROP))   MoveBlockDrop();

    DropExpectation();
}
```

좌 → 우 → 하 → 회전 → 드롭. 맨 앞의 `if (gameOver) return;` 가드 덕분에 게임오버 팝업이 떠 있는 동안 `main.cpp` 가 계속 `SubmitInput` 을 불러도 상태가 움직이지 않는다. 소프트 드롭은 `softDropCounterTicks`로 게이트한다. 3은 건너뛸 호출 수이고 실제 주기는 4호출이다. 카운터를 해시에 포함해 시간 상태의 차이도 비교한다. 재현성에는 같은 초기 상태와 입력·Tick 호출 순서가 필요하며 해시 포함만으로 보장되지는 않는다. 자연 중력은 이어지는 Tick에서 별도로 진행한다.

`Game::SubmitInput` 은 여기에 오디오 소비 한 겹만 얹는다.

**현재 소스 발췌 — `src/game.cpp`**

```cpp
void Game::SubmitInput(uint8_t inputMask)
{
    sim.SubmitInput(inputMask);
    ConsumeSoundEvents();
}
```

Part 4 체크포인트에서는 본문이 `sim.SubmitInput(inputMask);` 한 줄이다. 현재 구현은 호출 후 `ConsumeSoundEvents()`로 네 종류의 요청을 분리하고 재생한다. `Game::Tick()`과 `Game::MoveBlockDown()`도 같은 소비 함수를 사용한다. 하드 드롭 안에서 줄 삭제·가비지 주입이 일어나면 그 호출에서 바로 소비한다. 소리는 규칙 상태에서 파생된 효과이며, 장치 실패가 규칙 전이를 되돌리지 않는다.

### 7.3 비트의 유효성과 조작 정책

`isValidInputMask`는 `INPUT_KNOWN_MASK` 밖의 비트가 있는지만 검사한다. 0~31은 현재 규약에서 모두 유효하고, LEFT|RIGHT도 이 집합에 포함된다. `hasInput`은 포함 여부를 묻는 함수이므로 마스크 전체의 유효성 검사를 대신하지 않는다.

로컬 `ConsumeInput`은 **현재 held가 양쪽 true일 때** 좌우 비트를 지운다. 두 키를 짧게 눌렀다 떼어 pending에만 양쪽 비트가 남은 경우에는 조건이 다르다. SimGame에 좌우 비트가 모두 전달되면 왼쪽 시도 후 오른쪽 시도를 한다. 벽에서 한쪽이 막히면 결과가 중립과 다를 수 있다. HTML의 기준 Intent는 양쪽 요청을 중립으로 해석하는 별도 정책을 유지한다. 같은 비트 위치를 사용한다는 사실만으로 두 규칙의 동등성을 주장하지 않는다.

### 7.4 리플레이 파일에서 읽은 값을 검증한다

`core/replay.cpp`는 seed와 ticks 두 헤더, 틱별 `index p1 p2`를 십진수 텍스트로 저장한다. 정수 크기를 줄이기 전에 `isValidInputMask`로 검사하고, 인덱스가0부터 순서대로 이어지는지와 선언한 개수를 모두 읽었는지 확인한다. 뒤에 남은 데이터도 거부한다.

Load는 임시 ReplayData에 읽고 끝까지 성공한 뒤 out에 대입한다. 잘린 파일이나 잘못된 값이 기존 기록을 부분적으로 덮어쓰지 않는다. 숫자 토큰은 최대20자리 십진수이며, 로컬 파일 제한은 `ReplayIO::kMaxTicks` 1,000,000틱과 `kMaxFileBytes` 64MiB다. 메모리와 파일 처리량을 제한하기 위한 값으로, 랭킹 경기·봇 보상 제한과는 별개다.

Save는 입력 마스크와 개수를 검증한 뒤 파일을 열고, 쓰기·flush 실패를 false로 반환한다. 파일을 열기 전의 잘못된 입력은 기존 파일을 지우지 않지만, 쓰기 중 실패에 대한 원자적 파일 교체까지 제공하는 API는 아니다.

`tests/replay_io_test.cpp`는 모든 바이트 값, 넓은 정수의 축소 전 검사, 누락·중복 인덱스, 실패 시 출력 보존, 자원 상한과 저장 오류를 확인한다.

[HTML 비트마스크 강의](../learn/index.html#lesson-48)는 비트 연산·정수 승격·축소 전 검증과 조작 의도의 변환을 작은 코드로 구현한다.

---

## 8. `AppMode` — 하나의 루프, 여러 화면

`main.cpp` 는 화면마다 루프를 따로 두지 않는다. **단 하나의 `while (!quitRequested && !platform_should_close())` 안에서 `AppMode` 열거값으로 분기**한다(§4.3). 시뮬 단계와 렌더 단계가 같은 `app`을 읽는다. 전환은 모드 값 변경에 더해 게임 객체의 생성·해제, 입력·시간·연출 상태의 처리를 함께 결정한다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
enum class AppMode {
    Menu, Single, BotSingle, BotSelect, Net, Settings, Customize, Account,
    // Section D — 커스텀 룸 경로. 릴레이 주소는 CLI 기본값 사용이라
    // 별도 IP 입력 화면(이전의 MatchmakingAddr / RoomRelay)은 제거됨.
    RoomLobby,    // Create / Join 선택 (+ Join 시 코드 입력)
    RoomWaiting,  // 방 안에서 상대/Ready 대기
};
```

현재 `AppMode`는 메뉴, 싱글플레이, 봇, 네트워크 큐·룸, 설정과 꾸미기 화면을
한 루프 안에서 구분한다. 아래 전이도는 주요 화면의 진입·복귀 경로를 요약한다.
계정 화면과 네트워크 내부 협상 등 모든 전이를 열거한 도표는 아니다.
`Menu`와 `Single`만 떼어 구현해도 같은 구조를 검증할 수 있지만, 모드를 늘릴
때는 열거값뿐 아니라 생성·입력·렌더·정리 경계를 함께 추가해야 한다.

```mermaid
stateDiagram-v2
    [*] --> Menu
    Menu --> Single: MenuAction = Single<br/>Game 생성 (sessionSeed)
    Single --> Menu: 게임오버 [Q] / 모달 Yes
    Single --> Single: 게임오버 [R] (재생성)

    Menu --> BotSelect: MenuAction = BotSelect
    BotSelect --> BotSingle: 모델/휴리스틱 선택
    BotSelect --> Menu: ESC
    BotSingle --> Menu: [Q] / 모달 Yes
    BotSingle --> BotSingle: [R] (양쪽 재생성)

    Menu --> Net: MenuAction = Matchmaking<br/>session.QueueJoin
    Menu --> RoomLobby: MenuAction = CustomRoom
    RoomLobby --> RoomWaiting: Create / Join 성공
    RoomWaiting --> Net: MATCH_FOUND
    RoomWaiting --> Menu: ESC
    RoomLobby --> Menu: ESC
    Net --> Menu: 링크 Lost grace 만료 / 모달 Yes

    Menu --> Customize: MenuAction = Customize
    Customize --> Menu: ESC
    Menu --> Settings: MenuAction = Settings
    Settings --> Menu: ESC
    Menu --> [*]: MenuAction = Quit

    [*] --> Net: --connect CLI 경로
```

현재 메뉴는 싱글플레이, 봇, relay 큐·룸, 꾸미기, 설정, 종료 동작을 제공한다(`src/main.cpp`). 이 체크포인트는 싱글플레이와 종료로 메인 루프 전환을 검증한다. 완성형은 `MenuItem { label, action }` 배열과 `MenuAction` switch를 사용하므로 표시 순서를 바꿔도 dispatch가 다른 화면을 가리키지 않는다. 메뉴 렌더와 선택 규칙은 부록 D의 한 경계에 모여 있다.

**모드 전환의 규칙 두 가지.**

1. **모드와 자원 상태를 함께 맞춘다.** 싱글플레이 진입·재시작은 `beginSingleRound`로 모았다. 새 Game을 먼저 준비하고, 소유자를 교체한 다음 호출자가 소유한 시간·입력·연출을 초기화하고 `app`을 바꾼다. `app == AppMode::Single && gameSingle` 검사는 빈 포인터 접근을 막는 보조 조건이다. 잘못된 모드·자원 조합을 정상 상태로 복구하는 기능까지 제공하지는 않는다.
2. **`ESC`는 창을 닫지 않는다.** `platform_should_close()`는 창 닫기 요청(`WM_CLOSE`/`WM_DESTROY`, SDL은 `SDL_QUIT`)에 반응하고, 예외 하나로 `platform_init` 이 실패했을 때도 true 가 된다 — `main()` 진입부가 그 신호로 초기화 실패를 감지한다(§12). `ESC`는 채팅 취소와 메뉴형 화면의 뒤로가기처럼 각 앱 모드가 해석한다. **인게임에서 ESC를 눌러도 아무 일도 일어나지 않는다** — 나가기 모달은 우상단 X 버튼(`gui_close_button`) 전용이다(부록 C).

---

## 9. 게임오버와 재시작

게임오버에서는 마지막 보드를 유지하고 재시작·타이틀 복귀 선택을 표시한다. `SimGame::SubmitInput`과 `Tick`은 종료된 규칙 상태의 진행을 멈춘다. 현재 main은 렌더 단계의 팝업에서 재시작 요청을 받아 Game과 호출자 상태를 초기화한다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
        // 1인 게임 오버
        if (app == AppMode::Single && gameSingle && gameSingle->gameOver)
        {
            draw_popup_panel(150, 235, 420, 190);
            gui_text_center(360, 262, "GAME OVER", 60, WHITE);
            gui_text_center(360, 345, "[R] Restart", 28, GREEN);
            gui_text_center(360, 382, "[Q] Go to Title", 28, YELLOW);
            if (platform_key_pressed(PKEY_R))
            {
                beginSingleRound();
            }
            else if (platform_key_pressed(PKEY_Q))
            {
                gameSingle.reset(); app = AppMode::Menu;
            }
        }
```

세 가지가 눈여겨볼 만하다.

- **`gameSingle->gameOver` 는 `sim.gameOver` 의 참조 별칭**(§2.3)이므로 Sim 이 톱아웃을 선언한 그 프레임에 곧바로 true 가 된다. `Game` 쪽에 별도 플래그를 두고 동기화하는 코드가 아예 없다.
- **새 객체와 호출자 상태를 함께 초기화한다.** `std::make_unique<Game>(sessionSeed)`가 새 Game의 규칙·이벤트 상태를 만들고, `beginSingleRound`가 `accumulator`, 보류 입력, 좌우 반복 카운터, 콜아웃·흔들림을 비운다. 장치와 플랫폼이 소유한 상태는 계속 유지한다.
- **같은 시드를 다시 쓴다.** `sessionSeed` 를 새로 뽑지 않으므로 `[R]` 을 누르면 **같은 피스 순서**로 다시 시작한다. 실력 비교와 리플레이 검증에 유리한 선택이고, 기록 중이면 입력 프레임을 비우고 `replay.seed`를 현재 세션 시드로 맞춘다. 운영 중 세션 시드가 바뀌었더라도 새 기록의 초기 조건이 일치한다.

### 9.1 재시작의 경계와 외부 상태

**현재 소스 발췌 — `src/main.cpp`**

```cpp
    auto beginSingleRound = [&]() {
        auto next = std::make_unique<Game>(sessionSeed);
        gameSingle = std::move(next);
        accumulator = 0.0f;
        s_pendingInput = 0;
        s_leftHoldTicks = s_rightHoldTicks = 0;
        coLocal = {};
        shakeLeft = {};
        if (recording) { replay.frames.clear(); replay.seed = sessionSeed; }
        app = AppMode::Single;
    };
```

새 Game 생성이 예외를 던지면 교체 전에 호출자 상태를 유지한다. 현재 실행 루프의
예외 처리 정책과 사용자 오류 표시는 별개다. `unique_ptr`의 교체는 이전 Game을
정리하고 새 객체를 소유한다. 렌더러·창·오디오 백엔드는 이때 살아 있다.

전환은 렌더 단계에서 처리하므로 해당 프레임 앞부분의 경과 시간은 새 게임에
다시 더하지 않는다. 외부 누적기의 남은 분수 시간과 아직 틱이 소비하지 않은
입력도 비운다. **물리적으로 계속 누르고 있는 키**는 플랫폼 상태다. 실제 게임은
다음 프레임에 그 상태를 다시 읽으므로 Down을 누른 채 재시작하면 새 라운드에도
Down이 적용될 수 있다. 키를 전부 뗀 뒤 조작을 받는 정책은 별도의 입력 게이트가
필요하며, HTML 학습 체크포인트의 Application은 그 정책을 구현한다.

모든 화면이 같은 수명 정책을 가지지는 않는다. 네트워크 재시작에는 상대와의 합의,
입력 큐와 틱 번호 처리도 필요하다. 싱글플레이 함수로 그 프로토콜을 대신하지 않는다.

봇 대전은 승패 판정과 보상 상태가 붙고, 재경기는 새 challenge 요청으로 시작한다. Part 9가 채우는 블록이지만, 게임오버 UI 관례가 Single 과 동일하다는 점만 여기서 확인해 둔다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            // 한 쪽이 끝나면 그 순간의 결과를 고정하고 시뮬을 멈춘다.
            if (botMatchResult != BotMatchResult::None)
            {
                if(botMatchResult==BotMatchResult::Win && !botClaimSent && !botTicket.empty())claimBotReward();
                if(botMatchResult!=BotMatchResult::Win && !botTicket.empty())botRewardStatus="No BP - win to earn a reward";
                const char* label;
                Color labelC;
                switch (botMatchResult) {
                case BotMatchResult::Win:  label = "WIN";  labelC = GREEN;  break;
                case BotMatchResult::Lose: label = "LOSE"; labelC = RED;    break;
                case BotMatchResult::Draw: label = "DRAW"; labelC = YELLOW; break;
                default:                   label = "";     labelC = WHITE;  break;
                }
                draw_popup_panel(140, 165, 440, 350);
                presentation_draw_portrait(opponentImage(selectedOpponent.portraitPath), 170, 205, 115, 115);
                gui_text_center(420, 235, label, 54, labelC);
                gui_text_center(360, 405, "[R] Rematch", 25, GREEN);
                gui_text_center(360, 450, "[Q] Go to Title", 25, YELLOW);
                gui_text_center(360, 330, botRewardStatus.c_str(), 15, GRAY);
                if(botClaimRetryable && gui_button(320, 365, 205, 32, "Retry BP",18))claimBotReward();
                if (!botClaimOp.valid() && platform_key_pressed(PKEY_R)) {
                    requestBotRound();
                } else if (!botClaimOp.valid() && platform_key_pressed(PKEY_Q)) {
                    gameSingle.reset();
                    gameBot.reset();
                    botController.reset(selectedOpponent.inputIntervalTicks, selectedOpponent.thinkTicks, selectedOpponent.minPieceTicks);
                    botMatchResult = BotMatchResult::None;
                    app = AppMode::Menu;
                }
            }
```

`Game` 객체를 새로 만드는 것만으로는 부족하고 **루프 바깥에 사는 부수 상태까지 같이 리셋**해야 한다는 것이 이 블록의 교훈이다: `botController`, `lastAttackHuman/lastAttackBot`. 이 값들이 `Game` 안에 있지 않은 이유는 "두 보드 사이의 관계" 이지 한 보드의 상태가 아니기 때문이다.

랭크 재경기는 새 연결·UUID를 얻도록 메뉴로 돌아간다. 연습 Net 모드의 게임오버는 재시작 협상을 포함한다. `GameOverState` 8-상태 FSM(`src/main.cpp`)이 양쪽 결과 확정, 재시작 의사 교환, 호스트의 새 시드 발급, 게스트 수신, 취소·종료를 명시적으로 구분한다. 둘이 같은 시드와 라운드 경계에 합의하기 전에는 새 `SimGame`을 시작하지 않는다.

---

## 10. 두 보드가 도는 모드 — 봇 페이싱과 가비지 교환

고정 틱 while 루프 안에는 Single 분기 말고도 두 보드를 굴리는 분기가 들어온다. Part 9가 채우지만, **어느 자리에 들어가는지**는 이 장에서 확정된다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
                const uint8_t botMask = botController.next(gameBot->sim,
                    [&](const SimGame& sim, int& col, int& rot) {
                        const auto primary=[&](const SimGame& state,int& c,int& r) {
                            return botUsesHeuristic ? bot::heuristic_placement(state,c,r)
                                : (botOnnx.IsLoaded() && botOnnx.Infer(state,c,r));
                        };
                        const auto decision=bot::choose_policy(sim,primary,bot::fallback_placement,true,col,rot);
                        botRun.observe(decision.fault);
                        return decision.selected();
                    });
                if(botRun.degraded()) {
                    botTicket.clear();botReplay.clear();
                    botRewardStatus="Practice - opponent policy failed; no BP";
                }

                if(!botTicket.empty()) {
                    if(botReplay.size()<bot::kMaxRewardTicks)botReplay.push_back(inputMask);
                    else {botTicket.clear();botRewardStatus="Practice - reward time limit reached";}
                }
                gameSingle->SubmitInput(inputMask);
                gameBot->SubmitInput(botMask);
                gameSingle->Tick();
                gameBot->Tick();

                bot::exchange_garbage(gameSingle->sim, gameBot->sim, lastAttackHuman, lastAttackBot);

                apply_fx(gameSingle->sim, coLocal,  shakeLeft);
                apply_fx(gameBot->sim,    coRemote, shakeRight);

```

입력 결정·보상 적격성·규칙 진행·표현의 경계를 나누어 읽는다.

1. **봇 입력 페이싱.** `bot::Controller`가 생각 시간·입력 간격·최소 배치 시간을 틱 단위로 관리한다. 새 피스에서는 큐를 비워 이전 계획이 넘어오지 않는다. 프레임 단위로 기다리면 FPS가 높은 기기에서 봇만 빨라지므로 시뮬레이션 틱으로 센다.
2. **가비지 교환.** 두 `SimGame` 은 서로를 모른다. 연결은 `AttackLinesSent()` 누적치의 **델타**를 읽어 반대편 `AddPendingGarbage()` 로 넣는 `exchange_garbage` 호출이 담당한다. 누적치의 델타를 쓰는 이유는 `LockBlock` 이 한 틱에 여러 줄을 보낼 수도, 캐치업으로 여러 틱이 한 프레임에 돌 수도 있기 때문이다 — 같은 판의 누적값이 단조 증가하고 기준값을 제때 갱신할 때 "지난번에 읽은 값"으로 새 증가분을 구분할 수 있다. 새 경기에는 기준값도 리셋해야 하며, int 상한에서 누적값이 포화되면 이후 증가분은 보존되지 않는다. 양쪽 판을 먼저 진행하고 가비지를 교환하므로 이번 틱의 공격은 다음 고정부터 적용될 수 있다.
3. **연출 소비.** 두 보드가 각자의 `Callout` 과 `ShakeState` 를 갖고 같은 `apply_fx` 람다를 탄다(부록 A).

정책 오류가 기록되면 botTicket과 입력 증명을 비우고 무보상 연습임을 표시한다.
이 표시는 서버 검증을 대체하지 않으며, 복구된 다음 추론으로 과거 실패를 지우지 않는다.

입력·규칙·표현의 책임은 Net 모드에도 유지된다 (`src/main.cpp`). 차이는 상대 입력이 `botController.next()` 대신 `session.GetRemoteInput(simTick, ri)` 에서 온다는 것뿐이다. Part 9의 봇을 "네트워크 대신 추론에서 입력이 나오는 피어" 로 취급할 수 있는 이유가 여기 있다.

Part 4 체크포인트의 시뮬 단계는 Single 분기 하나뿐이므로 `botController`, 상대 프로필, `lastAttackHuman/Bot` 은 아직 선언조차 없다. [Part 9](./part9-rl-onnx-bot.md) 가 `bot::heuristic_placement` / `bot::expand_placement` 와 함께 이 블록 전체를 도입한다.

---

## 11. 멀티플레이에서의 의미

### 11.1 고정 틱과 Lockstep

이 프로젝트의 lockstep은 60 Hz 논리 틱을 공유한다. 호스트 어큐뮬레이터는 실행 가능한 시간 분량을 배정하고, 세션은 해당 틱의 입력이 준비됐는지 판단한다. 상태가 일치하려면 같은 규칙·초기 상태·틱별 입력 순서와 결정적인 상태 전이를 함께 유지해야 한다.

```mermaid
sequenceDiagram
    participant H as Host (200 FPS)
    participant C as Client (60 FPS)
    participant Sim as 시뮬레이션 (60Hz)

    Note over H,Sim: 프레임 속도가 달라도 틱 레이트는 동일
    H->>Sim: Tick #100 (input: LEFT)
    C->>Sim: Tick #100 (input: LEFT)
    Note over Sim: 같은 틱 + 같은 입력 = 같은 결과
    H->>Sim: Tick #101 (input: NONE)
    C->>Sim: Tick #101 (input: NONE)
```

FPS가 다르면 렌더링 빈도가 다르지만, 같은 초기 상태·규칙·입력 이력을 적용한 시뮬레이션은 같은 틱에서 동일한 상태를 만든다. Host가 200 FPS이고 Client가 60 FPS라도 이 계약은 유지된다. 실제 진행 시각은 입력 도착과 작업 지연 때문에 다를 수 있다.

### 11.2 네트워크 입력 흐름

멀티플레이 모드에서 고정 틱 while 루프 안에 한 겹이 더 생긴다. 아래는 **흐름만 보여주는 단순화 프리뷰**다 — 실제 구현(`src/main.cpp`)은 시작 카운트다운 가드, 하트비트 보정, `GetRemoteInput` 의 out-param 과 미도착 시 `break`, 600틱마다의 HASH 송신까지 포함하며 [Part 6](./part6-lockstep-networking.md) 에서 1:1로 인용한다.

**예시(실제 저장소에는 없음)**

```cpp
while (accumulator >= SECONDS_PER_TICK)
{
    uint8_t inputMask = ConsumeInput();

    // 1. 로컬 입력을 저장하고 상대에게 전송
    localInputs[localTickNext] = inputMask;
    session.SendInput(localTickNext, inputMask);
    localTickNext++;

    // 2. 로컬 생성 시계에 지연을 적용한 뒤 상대 수신 상한과 비교
    int64_t lastLocalSent = (int64_t)localTickNext - 1;
    int64_t lastRemote = (int64_t)session.maxRemoteTick();
    int64_t safeTick = std::min(lastLocalSent - (int64_t)inputDelay, lastRemote);

    // 3. safeTick까지만 시뮬레이션 진행
    while ((int64_t)simTick <= safeTick && !gameLocal->gameOver && !gameRemote->gameOver)
    {
        uint8_t li = 0, ri = 0;
        if (!net::read_input_pair(localInputs, simTick,
                [&](uint32_t tick, uint8_t& mask) {
                    return session.GetRemoteInput(tick, mask);
                }, li, ri)) break;
        gameLocal->SubmitInput(li);
        gameRemote->SubmitInput(ri);
        gameLocal->Tick();
        gameRemote->Tick();
        simTick++;
    }

    accumulator -= SECONDS_PER_TICK;
}
```

safeTick의 의미:

$$\text{safeTick} = \min(\text{lastLocalSent} - \text{inputDelay},\ \text{lastRemote})$$

로컬 생성 일정에 지연을 적용한 상한 안에서, 양쪽 피어의 입력이 실제 있는 틱까지만 진행한다. 상대의 미래 입력이 잠시 늦어도 보관 중인 입력을 소비할 수 있지만, 당장 필요한 틱이 없으면 기다린다. 이것이 **Lockstep** 동기화의 핵심이다.

여기서 §4의 float 어큐뮬레이터와 대비되는 사실 하나. **INPUT payload에는 float 시간이 들어가지 않는다.** `localTickNext` 와 `simTick` 은 `uint32_t` 정수 틱 카운터이고, 와이어에 실려 나가는 것도 정수 틱 번호 + 1바이트 마스크뿐이다. 즉 어큐뮬레이터는 "언제 정수 틱을 하나 올릴지" 만 결정하는 국소적 장치이고, 그 위의 모든 것 — 리플레이, lockstep, 해시 검증 — 은 이미 정수 세계에서 산다. 이렇게 시계와 규칙을 분리해도 틱별 입력의 일치와 순서 보장이 필요하다. 정수 번호만 붙인다고 서로 다른 입력이 같아지지는 않는다(§15-(3)).

---

## 12. main() 진입부와 전체 프레임 흐름

### 12.1 main() 진입부 — 실패는 조용히 지나가지 않는다

§1 의 표가 "초기화와 종료" 를 이 장의 소유로 못 박았으니, 루프에 들어가기 전에 그 계약을 확정한다. `main()` 의 부팅 순서는 **실패했을 때 되감을 자원이 적은 것부터** 다.

1. **CLI 인자 파싱** — 순수 문자열 처리라 어떤 서브시스템도 필요 없다. 그래서 모든 초기화보다 앞에 있다. 잘못된 인자의 `return 2` 경로는 아직 자원이 하나도 없는 시점에 끝나므로 정리할 것 자체가 없다. 예전에는 창과 GL 컨텍스트를 만든 뒤에 파싱했는데, 그러면 인자 오류가 만들다 만 자원을 버려둔 채 프로세스를 끝냈다.
2. **네트워크 스택 초기화**(`net::net_init()`, Windows 의 WSAStartup) — 실패하면 stderr 한 줄과 `return 1`. 이 시점에도 되감을 것이 없다.
3. **플랫폼과 렌더러** — 여기부터가 실패를 사용자에게 보여야 하는 구간이다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
    // ── 플랫폼 + 렌더러 초기화 ─────────────────────────────────────────────
    //
    // 두 단계 모두 실패할 수 있고, 실패한 채로 진행하면 게임 루프는 정상적으로
    // 도는데 화면만 검게 남는다. GUI 프로그램이라 stderr 도 보이지 않아
    // 사용자에게는 단서가 하나도 없다 — 여기서 이유를 띄우고 끝낸다.
    platform_init(720, 640, "Entris");
    if (platform_should_close()) {
        platform_fatal_error(
            "창을 만들지 못했거나 OpenGL 3.3 Core 컨텍스트를 얻지 못했습니다.\n"
            "그래픽 드라이버를 최신 버전으로 업데이트한 뒤 다시 실행해 주세요.");
        platform_shutdown();
        net::net_shutdown();
        return 1;
    }
    if (!renderer_init(720, 640)) {
        platform_fatal_error(
            "OpenGL 3.3 렌더러를 초기화하지 못했습니다.\n"
            "그래픽 드라이버가 OpenGL 3.3 Core 를 지원하는지 확인해 주세요.");
        renderer_shutdown();
        platform_shutdown();
        net::net_shutdown();
        return 1;
    }
    presentation_load("assets/theme.cfg");
```

가드가 두 개인 것은 두 초기화가 실패를 알리는 방식이 다르기 때문이다.

- **`platform_init` 은 반환값이 없다.** 대신 실패하면 `platform_should_close()` 를 즉시 true 로 만든다. `platform/platform.h` 의 계약이 그렇게 명시한다 — "실패 시 platform_should_close() 가 true 가 되므로 호출자는 반드시 확인한다." 창 생성 실패든 OpenGL 3.3 Core 컨텍스트 획득 실패든, 계속 진행할 수 없는 상태를 하나의 신호로 합친다. 이 신호를 확인하지 않으면 메인 루프 조건의 `!platform_should_close()` 가 첫 반복에서 곧바로 거짓이 되어 **아무 화면도 없이 조용히 종료**된다 — 사용자 입장에서는 "더블클릭했는데 아무 일도 안 일어남" 이다.
- **`renderer_init` 은 `bool` 을 반환한다.** GL 3.3 진입점 누락이나 셰이더 컴파일·링크 실패면 false 다. `renderer/renderer.h` 의 계약이 후속 동작까지 적어 둔다 — 실패 후의 `draw_*` 는 전부 무시되므로, 반환값을 무시하면 게임 루프는 멀쩡히 도는데 **화면만 검게 남는다.**

두 실패 모두 `platform_fatal_error` 로 이유를 띄운다. 이 함수가 존재하는 이유는 GUI 프로세스의 근본 제약이다: 콘솔 없이 실행된 프로그램의 stderr 는 어디에도 보이지 않는다. 진단을 로그에만 남기면 개발자에게는 충분해도 사용자에게는 "검은 창" 만 남는다. 그래서 플랫폼 계층이 Windows 에서는 `MessageBoxA`, SDL 에서는 `SDL_ShowSimpleMessageBox` 로 **사용자에게 보이는 곳**에 이유를 띄운다(`platform/platform.h`). 일반화하면 — fail-fast 는 "빨리 죽는다" 가 아니라 **"이유를 말할 수 있는 마지막 지점에서 죽는다"** 이다. 레거시 GL 컨텍스트로 계속 진행하면 어차피 셰이더 단계에서 검은 화면으로 실패하는데, 그때는 원인을 설명할 문맥이 이미 사라져 있다.

정리 순서도 규칙이 있다. **획득의 역순** — `renderer_shutdown()` → `platform_shutdown()` → `net::net_shutdown()`. GL 텍스처·버퍼·셰이더는 GL 컨텍스트가 살아 있을 때만 지울 수 있으므로, 컨텍스트를 소유한 플랫폼 계층보다 렌더러가 먼저 내려가야 한다. `platform_init` 실패 분기에 `renderer_shutdown` 이 없는 것도 같은 규칙이다 — 아직 획득하지 않은 것은 되감지 않는다. 파일 맨 아래의 정상 종료 경로도 같은 순서(`image_unload` → `renderer_shutdown` → `platform_shutdown` → `net_shutdown`)를 지키고, 메뉴 Quit 은 `quitRequested` 플래그로 루프만 빠져나와 이 **하나뿐인 정리 경로**에 합류한다(§4.3). 종료 경로가 하나면 "Quit 으로 나갈 때만 소켓 정리가 빠진다" 류의 비대칭이 구조적으로 불가능하다.

Part 4 체크포인트에는 `net::net_init()`/`net_shutdown()` 이 아직 없다 — [Part 6](./part6-lockstep-networking.md) 이 추가한다. 두 가드와 `platform_fatal_error`, 역순 정리 규칙은 체크포인트에서도 그대로다.

### 12.2 한 프레임의 전체 실행 순서

다음은 단일 게임의 핵심 경로다. 실제 루프는 비동기 작업 확인·채팅·모달·앱 모드 분기를 포함한다. 특히 온라인 경기는 시간 여유뿐 아니라 입력 수신 상태로 진행 가능한 틱을 제한하므로 아래 흐름만으로 전체 모드를 설명할 수는 없다.

```mermaid
flowchart TB
    A["platform_begin_frame()<br/>메시지 펌프 + dt (100ms 클램프)"] --> B["AccumulateInput()<br/>엣지 입력 OR 누적"]
    B --> C["accumulator += deltaTime"]
    C --> D{"acc >= SECONDS_PER_TICK?"}
    D -->|Yes| E["ConsumeInput()<br/>pending + held"]
    E --> F["SubmitInput(mask) + Tick()<br/>+ apply_fx"]
    F --> G["acc -= SECONDS_PER_TICK"]
    G --> D
    D -->|No| H["shake_update ×2<br/>renderer_set_view_offset(0,0)"]
    H --> I["renderer_begin({8,10,20,255})<br/>glViewport + glClear ×2"]
    I --> J["draw_rect / draw_text<br/>모드별 렌더 블록 (정점 큐에 누적)"]
    J --> K["renderer_end()<br/>glb_flush + platform_present"]
    K --> L["platform_end_frame()<br/>60Hz 페이싱 / 240fps 상한"]
    L --> A
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
        // 3) 렌더링
        // Section I: shake 업데이트. 각 보드는 독립 ShakeState를 가지며, 해당
        // 보드를 그리기 직전에만 오프셋을 적용한다. UI/오버레이로 넘어갈 때
        // 0으로 되돌려 가비지를 받은 보드만 흔들리게 한다.
        shake_update(shakeLeft,  deltaTime);
        shake_update(shakeRight, deltaTime);
        if (coLocal.timeLeft  > 0.0f) coLocal.timeLeft  -= deltaTime;
        if (coRemote.timeLeft > 0.0f) coRemote.timeLeft -= deltaTime;
        renderer_set_view_offset(0, 0);

        renderer_begin({8, 10, 20, 255});
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
        renderer_end();
        platform_end_frame();
    }
```

각 단계의 책임을 구분한다. `draw_*`는 정점을 배치에 쌓되 텍스처 전환이나 배치 용량 경계에서 먼저 제출할 수 있다. 명령 생성·GPU 제출·스왑 요청·실제 화면 표시는 서로 다른 시점이다.

| 호출 | 실제 동작 | 근거 |
|---|---|---|
| `platform_begin_frame()` | 키 스냅샷 + 메시지 펌프 + dt 반환(100 ms 클램프) | `platform/win32.cpp` |
| `renderer_begin(bg)` | `platform_viewport` 로 표시 영역을 받아 `glViewport`, `glClear` 두 번(창 전체 검정 → 뷰포트 안 배경색), 셰이더·유니폼 바인딩 | `renderer/renderer.cpp` |
| `draw_rect` 등 | `glb_rect`가 정점 6개를 쌓는다. 텍스처 전환 시 앞선 배치를 제출할 수 있다 | `renderer/renderer.cpp` |
| `renderer_end()` | `glb_flush()` 로 남은 정점을 draw call 로 내보낸 뒤 `platform_present()` | `renderer/renderer.cpp` |
| `platform_present` | Win32: `SwapBuffers(s_hdc)` / SDL2: `SDL_GL_SwapWindow` — 스왑 요청이며 실제 모니터 표시 완료의 확인은 아님 | `platform/win32.cpp` |
| `platform_end_frame()` | **소프트웨어 프레임 페이싱** — 페이싱 ON 이면 60 Hz, OFF 면 240 fps 상한(`kUncappedMaxFps`)을 목표로 남은 시간만큼 `Sleep`. 화면 출력 아님 | `platform/win32.cpp` |

이 경로는 해당 프레임에서 허용된 규칙 틱들을 진행한 뒤 그 최종 상태로 그리기 명령을 만든다. 매 프레임 정확히 한 틱을 실행하는 것은 아니다. 그리기를 먼저 하면 이후에 진행한 틱들의 결과를 다음 그리기까지 반영하지 못한다. 그 차이는0틱 또는 여러 틱일 수 있으므로 “항상1틱 지연”으로 설명할 수 없다. GPU와 창 시스템의 표시 지연은 별도로 존재한다.

`renderer_set_view_offset(0, 0)` 이 `renderer_begin` **앞**에 오는 것도 의도적이다. 직전 프레임의 마지막 드로우가 보드 셰이크 오프셋을 남겨 놨을 수 있는데, 그대로 두면 이번 프레임의 UI 가 통째로 밀린다. 프레임 진입점에서 한 번 0으로 되돌려 놓으면 이후 모든 블록이 "오프셋은 내가 켠 만큼만" 이라고 가정할 수 있다.

---


### 12.1 종료 순서도 의존 방향을 따른다

Game은 오디오 백엔드가 살아 있는 동안 효과음 핸들을 해제하고 초기화 참조를 반납한다.
정상 종료에서는 소켓 작업을 닫고 네 Game 소유자를 먼저 reset한 뒤 이미지·렌더러·플랫폼·
네트워크 백엔드를 정리한다. 특히 SDL 플랫폼 종료의 SDL_Quit 뒤에 Game 소멸자를
뒤늦게 호출하지 않도록 명시적으로 순서를 둔다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
    session.Close();
    gameSingle.reset();
    gameLocal.reset();
    gameRemote.reset();
    gameBot.reset();

    for (const auto& item : opponentImages) if (item.second) image_unload(item.second);
    for (ImageHandle h : playerIconCatalogHandles) image_unload(h);
    image_unload(iconDefaultPlayer);
    image_unload(iconDefaultOpponent);
    image_unload(iconBot);
    renderer_shutdown();
    platform_shutdown();
    if (publicIpTask.valid()) publicIpTask.wait();
    if (shopOp.valid()) shopOp.wait();
    if (metaRefreshOp.valid()) metaRefreshOp.wait();
    if (accountOp.valid()) accountOp.wait();
    if (botStartOp.valid()) botStartOp.wait();
    if (botClaimOp.valid()) botClaimOp.wait();
    net::net_shutdown();
```

## 13. CMakeLists 확장

Part 3까지는 렌더러 데모만 빌드했다. 이 장에서 `src/game.cpp`, `src/main.cpp`(본체), `core/replay.cpp` 가 들어오면서 **처음으로 `tetris` 라는 이름의 실행 파일**이 생긴다.

**Part 4 체크포인트 — `CMakeLists.txt`**

```cmake
cmake_minimum_required(VERSION 3.15)
project(tetris CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (MSVC)
    add_compile_options(/utf-8)
endif()

option(TETRIS_BUILD_GAME "Build the handmade game executable"   ON)
option(TETRIS_BUILD_TEST "Build the SimGame determinism test"   ON)
option(TETRIS_ENABLE_DEBUG_UI "Enable in-game debug overlays"   OFF)

if (WIN32)
    option(TETRIS_USE_SDL2 "Use SDL2 backend (cross-platform)" OFF)
else()
    option(TETRIS_USE_SDL2 "Use SDL2 backend (cross-platform)" ON)
endif()

# Part 1: 순수 시뮬 — headless 타깃과 공유한다.
set(TETRIS_SIM_SOURCES
    src/sim_game.cpp
    src/position.cpp
)
set(TETRIS_SIM_HEADERS
    src/sim_game.h
    src/sim_grid.h
    src/sim_block.h
    src/sim_blocks.h
    src/position.h
    core/constants.h
    core/input.h
    core/rng.h
    core/hash.h
)

if (TETRIS_BUILD_GAME)
    set(TETRIS_GAME_COMMON
        ${TETRIS_SIM_SOURCES}
        src/main.cpp        # Part 4 (본체)
        src/game.cpp        # Part 4
        src/gui.cpp         # Part 3
        src/colors.cpp      # Part 3
        core/replay.cpp     # Part 4
        renderer/renderer.cpp        # Part 3
        renderer/gl_api.cpp          # Part 3
        renderer/text_gl.cpp         # Part 3
        renderer/shake.cpp           # Part 3
        renderer/image_gl.cpp        # Part 3
    )
    set(TETRIS_GAME_HEADERS
        ${TETRIS_SIM_HEADERS}
        src/game.h
        src/colors.h
        core/replay.h
        platform/platform.h
        renderer/renderer.h
        renderer/gl_api.h
        renderer/gl_internal.h
        renderer/gl_shaders.h
        renderer/shake.h
        renderer/image.h
    )

    if (TETRIS_USE_SDL2)
        find_package(SDL2 REQUIRED)
        add_executable(tetris
            ${TETRIS_GAME_COMMON} ${TETRIS_GAME_HEADERS}
            platform/sdl.cpp)       # Part 2
        target_include_directories(tetris PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${SDL2_INCLUDE_DIRS})
        if (TARGET SDL2::SDL2)
            target_link_libraries(tetris PRIVATE SDL2::SDL2)
        else()
            target_link_libraries(tetris PRIVATE ${SDL2_LIBRARIES})
        endif()
        find_package(OpenGL REQUIRED)   # Part 3
        target_link_libraries(tetris PRIVATE OpenGL::GL)
        if (WIN32)
            target_link_libraries(tetris PRIVATE gdiplus)
        endif()
    else()
        add_executable(tetris
            ${TETRIS_GAME_COMMON} ${TETRIS_GAME_HEADERS}
            platform/win32.cpp)     # Part 2
        target_include_directories(tetris PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        if (WIN32)
            target_link_libraries(tetris PRIVATE opengl32 gdi32 gdiplus winmm)
        else()
            message(FATAL_ERROR "Handmade Win32 backend is Windows-only. Set -DTETRIS_USE_SDL2=ON.")
        endif()
    endif()

    if (TETRIS_ENABLE_DEBUG_UI)
        target_compile_definitions(tetris PRIVATE TETRIS_ENABLE_DEBUG_UI=1)
    endif()

    add_custom_target(copy_assets ALL
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                ${CMAKE_CURRENT_SOURCE_DIR}/Font ${CMAKE_CURRENT_BINARY_DIR}/Font
        DEPENDS tetris
    )
endif()

if (TETRIS_BUILD_TEST)
    add_executable(sim_hash_dump
        tests/sim_hash_dump.cpp
        ${TETRIS_SIM_SOURCES} ${TETRIS_SIM_HEADERS})
    target_include_directories(sim_hash_dump PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
endif()
```

이 시점의 빌드 파일과 최종 `CMakeLists.txt` 의 차이:

| 항목 | Part 4 체크포인트 | 최종 | 확장 Part |
|---|---|---|---|
| `audio/*.cpp` + `Sounds/` 복사 | 없음 | `audio/audio.cpp` 또는 `audio/sdl_audio.cpp` | [Part 5](./part5-audio.md) |
| `net/socket.cpp`, `net/framing.cpp`, `net/session.cpp` | 없음 | `TETRIS_GAME_COMMON` 에 포함 | [Part 6](./part6-lockstep-networking.md) |
| `tetris_relay`, `worker_group_test` | 없음 | `TETRIS_BUILD_RELAY` 블록 | [Part 7](./part7-relay-server.md) |
| `tetris_py` | 없음 | `TETRIS_BUILD_PY` + pybind11 | [Part 8](./part8-python-rl.md) |
| `bot/placement.cpp`, `bot/bot_onnx.cpp`, `TETRIS_BUILD_BOT` | 없음 | ONNX Runtime 선택 링크 | [Part 9](./part9-rl-onnx-bot.md) |
| `meta/http_client.cpp`, `third_party/httplib.h` 검사, `tetris_meta` | 없음 | `TETRIS_BUILD_META` + sqlite3 | [Part 10](./part10-meta-and-ranking.md) |
| `ws2_32` / `xaudio2` / `ole32` 링크, `assets`·`model` 복사 | 없음 | 위 기능들이 요구 | Part 5·6·9·10 |
| macOS `.app` 번들, rpath, 배포 옵션 | 없음 | `APPLE`/`UNIX` 블록 | [Part 12](./part12-hardening-and-release.md) |

`project(tetris CXX)` 에 `C` 가 없다는 점도 차이다. 최종 파일이 `project(tetris CXX C)` 인 이유는 Part 10이 `third_party/sqlite3.c` 를 컴파일하기 때문이다.

여기서 빌드하면 **메뉴 → Single 모드 → 게임오버 → 재시작이 도는 무음 싱글플레이 클라이언트**가 나온다. 아직 소리가 없고, `Single vs Bot` 과 두 멀티 항목은 눌러도 아무 일도 일어나지 않는다.

---

## 14. 폴리싱: 알파 합성 · 가비지 큐 미리보기 · 통합 패널

지금까지의 루프는 "기능적으로 작동" 까지였다. 보드 한 개 + Score / Next 가 따로 떨어진 두 박스 + 검정 배경. 멀티 모드를 시작하면 한 가지가 결정적으로 부족하다 — **상대가 보낸 가비지가 곧 들어온다는 신호** 가 화면에 없다. 또 화면 전체가 채도 없는 검정이라 블록 컬러가 묻힌다.

이 절은 sim 을 건드리지 않고 **렌더 레이어만 손대는** 후속 폴리싱이다 — `SimGame::PendingGarbage()` 같은 const 접근자를 읽어서 시각화하는 식이라, Part 6 lockstep 결정론에는 영향이 없다.

### 14.1 알파는 도형마다 켜는 것이 아니라 파이프라인 상태다

반투명 고스트 블록을 그리려면 무엇을 "켜야" 하는가? **드로우 시점에는 아무것도 켜지 않는다.** `renderer_init` 이 시작할 때 `gl_Enable(GL_BLEND)` 와 `gl_BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA)` (`renderer/renderer.cpp`) 를 한 번 걸어 두고, 그 뒤로는 조각 셰이더가 내놓는 `fragColor.a` 가 곧 합성 가중치가 된다. 이 설명은 RGB 가중치에 관한 것이다. 같은 설정의 저장 알파는 `As*As + Ad*(1-As)`이므로 투명한 중간 결과의 source-over 알파와 다르다. 표현 방식과 별도 알파 계수는 [Part 3의 초기화 설명](./part3-rendering-and-ui.md#18-초기화--프레임-수명주기--종료-순서)에서 구분한다.

**현재 소스 발췌 — `renderer/gl_shaders.h`**

```glsl
void main() {
    vec4 tex = texture(u_tex, v_uv);

    // R8 글리프는 r 채널이 coverage 다. RGBA 이미지는 그대로 쓴다.
    vec4 sampled = mix(tex, vec4(1.0, 1.0, 1.0, tex.r), v_channel);

    vec4 c = sampled * v_color;

    // 반지름이 0 이면 SDF 를 건너뛴다. 각진 사각형에서 경계 픽셀이
    // 불필요하게 흐려지는 것을 막는다.
    if (v_radius > 0.0) {
        float d = rounded_box_sdf(v_local, v_half, v_radius);
        // 논리 UI 폭 1의 구간에서 알파를 완화한다. 물리 1픽셀이나
        // 정확한 픽셀 coverage를 보장하는 식은 아니다.
        c.a *= 1.0 - smoothstep(-0.5, 0.5, d);
    }

    if (c.a <= 0.0) discard;
    fragColor = c;
}
```

읽는 순서는 이렇다.

1. **텍스처 샘플.** 단색 도형은 1×1 흰 텍스처를 보므로 `tex` 가 항상 `(1,1,1,1)` 이고, 글리프는 R8 텍스처라 `r` 채널을 알파로 승격시킨다. `v_channel` 이 그 둘을 가르는 스위치다.
2. **정점 색과 곱하기.** `c = sampled * v_color` 한 줄이 팔레트의 알파를 `c.a` 로 실어 온다. "도형의 알파" 와 "픽셀의 덮임 정도" 가 곱해져 한 값이 되는 것은 CPU 로 그리든 GPU 로 그리든 같다.
3. **둥근 모서리는 알파를 한 번 더 깎는다.** SDF 거리 `d`에 `smoothstep(-0.5, 0.5, d)`를 적용해 경계의 알파를 근사적으로 완화한다. 폭은 논리 UI 단위로 1이며, 확대된 drawable에서도 물리 1픽셀이라는 뜻이나 정확한 coverage 적분이라는 뜻은 아니다.
4. **`c.a <= 0.0` 이면 `discard`.** 완전 투명한 조각이 블렌드 유닛까지 가지 않는다.

그 뒤 $\text{out} = S \cdot a + D \cdot (1 - a)$ 를 GPU 의 블렌드 유닛이 부동소수로 계산한다. 사각형·텍스트·이미지·둥근 사각형이 전부 이 프로그램 **하나**를 지나므로 알파 합성 코드가 저장소에 딱 한 벌이다.

뷰 오프셋도 같은 자리로 모인다. `draw_*` 는 배처의 `glb_rect` / `glb_quad` 를 부르고, 그 안에서 정점을 만들 때 `s_view_ox` / `s_view_oy` 를 더한다(`renderer/renderer.cpp` 의 `glb_rect`). 텍스트·이미지·둥근 사각형이 각자 오프셋을 챙길 필요가 없다.

그래서 색 팔레트의 알파 값이 **곧바로 합성 가중치**가 된다.

**현재 소스 발췌 — `src/colors.cpp`**

```cpp
const Color garbageColor = { 80,  80,  90, 255};  // id=9 — 가비지 셀 (어두운 회색)
// id=8 — 고스트 블록: 반투명 흰회색 (알파 70/255 ≈ 27%)
const Color ghostColor   = {200, 200, 210,  70};
```

고스트의 알파 70 은 정점 색에서 $70/255 \approx 0.27$ 로 정규화되어 보드 배경과 $27:73$ 으로 섞인다. 27 % 라는 숫자가 핵심이다 — 보드 배경이 충분히 비쳐서 "여기 떨어질 거다" 는 미리보기로만 읽히고, 실제 `currentBlock` 과 헷갈리지 않는다. 이 값은 기본 팔레트다. `presentation_load`의 `cell.8` 설정은 `presentation_palette`를 통해 RGBA를 덮어쓸 수 있다. 고스트 표시 설정은 그리기 자체를 켜고 끄며, 팔레트의 알파를 바꾸는 것과 구별한다.

### 14.2 다크 네이비 배경 + 보드 테두리

배경은 `renderer_begin({8, 10, 20, 255})`(`src/main.cpp`) 한 줄이다.
`renderer_begin`은 창 전체를 검정으로 먼저 지워 레터박스 여백을 만들고,
논리 뷰포트 안쪽만 이 색으로 다시 지운다(`renderer/renderer.cpp`). 채도를
약간만 깔아두면 블록의 빨강·청록·노랑이 더 선명하게 떠 보이고, 완전한 검정
위에서 어두운 J·T 블록이 묻히는 것도 피한다. `src/colors.cpp`의 `darkBlue`는
이름과 달리 배경색이 아니며, 현재 배경 계약은 `renderer_begin`에 전달하는
`{8, 10, 20, 255}`다.

보드 자체에는 페인터스 알고리즘으로 1 px 테두리를 만든다.

**현재 소스 발췌 — `src/game.cpp`**

```cpp
void Game::DrawBoardAt(int offsetX, int offsetY, int cellSize)
{
    const int bw = SimGrid::kCols * cellSize;
    const int bh = SimGrid::kRows * cellSize;
    // 보드 테두리 → 배경 순으로 그려서 1px 테두리 효과
    draw_rect(offsetX - 2, offsetY - 2, bw + 4, bh + 4, {55, 62, 100, 255});
    draw_rect(offsetX,     offsetY,     bw,     bh,     {14, 16, 30, 255});
    DrawGrid(offsetX, offsetY, cellSize);
    if (g_ghostEnabled && !sim.IsGameOver()) DrawBlock(sim.GhostBlock(), offsetX, offsetY, cellSize);
    DrawBlock(sim.CurrentBlock(), offsetX, offsetY, cellSize);
}
```

순서가 곧 z-order 다 — 큰 사각(테두리 색) → 작은 사각(보드 배경) → 셀 → 고스트 → 현재 피스. `g_ghostEnabled` 가드는 [Part 11](./part11-settings-and-options.md) 의 설정 항목이 `game_set_ghost_enabled(false)` 를 부를 수 있게 하는 자리이고, Part 4 체크포인트에서는 항상 참이라 없어도 같은 그림이 나온다.

### 14.3 가비지 큐 미리보기 바

멀티 모드에서 상대가 Tetris 를 쳤다고 하자. 4 라인의 가비지가 `pendingGarbage` 로 누적되어 **다음 LockBlock** 시점에 내 보드 하단으로 올라온다. 그 사이에 플레이어가 알아챌 신호가 필요하다 — 보드 왼쪽의 빨간 수직 바 하나면 충분하다.

**현재 소스 발췌 — `src/game.cpp`**

```cpp
void Game::DrawGarbageBar(int boardX, int boardY, int pending, int cellSize)
{
    if (pending <= 0) return;
    constexpr int barW = 5;
    const int boardH = SimGrid::kRows * cellSize;  // 600px
    constexpr int maxRows = 12;

    int rows = (pending > maxRows) ? maxRows : pending;
    int barH = rows * cellSize;

    // 배경 트랙 (어두운 바)
    draw_rect(boardX - barW - 2, boardY, barW, boardH, {40, 10, 10, 180});
    // 채워진 부분 (아래서 위로 — 가비지는 하단에서 올라옴)
    draw_rect(boardX - barW - 2, boardY + boardH - barH, barW, barH, {220, 40, 40, 220});
}
```

- 보드 왼쪽 7 px(`barW=5` + 2 px gap) 위치에 보드 전체 높이(600 px)만큼의 어두운 트랙. 알파 180 이라 조각 셰이더에서 `c.a = 180/255` 로 나와 배경과 섞인다.
- 그 위에 `pending` 행 수만큼 빨간색을 **하단에서 위로** 채운다 — 가비지가 실제로 올라오는 방향과 일치.
- 12 행에서 cap. 그 이상은 보드 높이를 넘고, 어차피 12 행 이상 쌓이면 다음 LockBlock 에서 사실상 게임오버다.
- **`static` 멤버 함수**다. `Game` 인스턴스 상태를 전혀 안 쓰고 `pending` 정수 하나만 받으므로, 호출부는 `Game::DrawGarbageBar(leftX, 11, gameLocal->sim.PendingGarbage())` 처럼 어느 보드의 값이든 넣을 수 있다.

const 접근자 `PendingGarbage()` 만 읽으므로 sim 결정론에 무영향이다. 양쪽 클라이언트 에서 동시에 같은 길이의 빨간 바가 올라온다 — lockstep 의 부수 효과이자, 눈으로 볼 수 있는 결정론 증거다.

### 14.4 통합 우측 패널 (Single 모드)

기존에는 화면 우측에 Score 박스, 그 아래에 Next 박스가 따로 있었다. 시야가 분산되고, "현재 점수" 와 "현재 레벨" 처럼 같은 카테고리 정보가 분리돼서 어색했다. 한 카드 안에 Score / Level / Lines / Next 를 묶는다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            // 우측 정보 패널 (보드 오른쪽 x=316 ~ 720)
            constexpr int pX = 320, pW = 175;
            constexpr Color panelBg   = {18, 22, 42, 255};
            constexpr Color panelLine = {45, 52, 85, 255};
            constexpr Color labelClr  = {120, 130, 170, 255};

            // SCORE
            draw_rect_rounded(pX, 12, pW, 80, 0.3f, panelBg);
            draw_text("SCORE", pX + 12, 18, 16, labelClr);
            {
                char buf[16]; snprintf(buf, sizeof(buf), "%d", gameSingle->score);
                int tw = measure_text(buf, 34);
                draw_text(buf, pX + (pW - tw) / 2, 40, 34, WHITE);
            }

            // LEVEL + LINES 나란히
            draw_rect_rounded(pX, 104, pW, 70, 0.3f, panelBg);
            draw_rect(pX + 12, 130, pW - 24, 1, panelLine);
            draw_text("LEVEL", pX + 12, 110, 14, labelClr);
            draw_text("LINES", pX + pW/2 + 4, 110, 14, labelClr);
            draw_text(fmt_buf("%d",  gameSingle->sim.level),
                      pX + 22, 126, 28, WHITE);
            draw_text(fmt_buf("%d",  gameSingle->sim.totalLinesCleared),
                      pX + pW/2 + 14, 126, 28, WHITE);

            // NEXT — 표준 테트리스처럼 다음 3개를 미리 보여준다.
            draw_rect_rounded(pX, 186, pW, 226, 0.3f, panelBg);
            draw_text("NEXT", pX + 12, 192, 14, labelClr);
            gameSingle->DrawNextQueueMini(pX + 55, 218, 16, SimGame::kNextPreviewCount, 58);
```

세 카드(`draw_rect_rounded`)가 같은 X 좌표 / 같은 폭으로 세로로 쌓이고, 라벨은 `labelClr`(흐린 회청색), 값은 흰색 — 시선이 자연스럽게 위→아래로 흐른다.

NEXT 카드가 226 px 로 큰 이유는 **다음 3개**를 세로로 보여주기 때문이다. `DrawNextQueueMini(x, y, cellSize, maxCount, ySpacing)` 가 `sim.NextBlocks()` 의 앞쪽 `SimGame::kNextPreviewCount` 개를 `ySpacing` 간격으로 그린다. 한 개만 보여주는 `DrawNextMini` 도 남아 있지만 Single 화면은 큐 버전을 쓴다. 3개 미리보기는 표준 테트리스 관례이고, Part 9의 봇이 `NextBlocks()` 로 같은 정보를 읽어 배치를 계획하므로 사람과 봇이 같은 정보량을 갖게 만드는 공정성 장치이기도 하다.

### 14.5 두 보드 모드의 하단 스코어 패널

화면 위쪽은 두 개의 보드가 차지하므로(각 300 px 너비), Score/Level 은 보드 바로 아래 좁은 띠에 둔다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            // 스코어/레벨 하단 패널
            {
                constexpr Color sb = {18, 22, 40, 200};
                draw_rect_rounded(leftX,  614, 120, 22, 0.4f, sb);
                draw_rect_rounded(rightX, 614, 120, 22, 0.4f, sb);
                draw_text(fmt_buf("Score: %d", gameLocal->score),  leftX  + 6, 616, 16, WHITE);
                draw_text(fmt_buf("Score: %d", gameRemote->score), rightX + 6, 616, 16, WHITE);
                draw_text(fmt_buf("Spd.%d", gameLocal->sim.level),  leftX  + 6, 633, 14, {120,130,170,255});
                draw_text(fmt_buf("Spd.%d", gameRemote->sim.level), rightX + 6, 633, 14, {120,130,170,255});
            }
```

라벨이 `Lv.` 가 아니라 **`Spd.`** 다. `sim.level` 은 10줄마다 오르는 값인데 이 게임에서 레벨의 유일한 효과가 중력 주기 단축이라, 대전 화면에서는 "레벨" 보다 "속도" 라고 읽는 편이 정확하기 때문이다. BotSingle 화면(`src/main.cpp`)도 변수 이름만 다를 뿐 같은 레이아웃·같은 라벨을 쓴다.

알파 200(≈78 %)의 패널 배경이 보드 외곽 1 px 와 슬쩍 겹쳐서 "보드의 일부" 로 보인다. 여기서도 드로우 시점에 켜는 스위치는 없다 — `draw_rect_rounded` → `glb_rect` → 조각 셰이더로 내려가면서 200이 그대로 가중치가 된다.

### 14.6 여기서 빌드해보자

```bash
cmake -S . -B build -DTETRIS_USE_SDL2=ON
cmake --build build
./build/tetris
```

기대 동작:

- Single 모드: 우측에 SCORE / LEVEL + LINES / NEXT(3개) 가 한 카드씩 묶여 보인다. 라인을 지울 때마다 LINES 가 증가하고, 10줄마다 LEVEL 이 +1.
- 보드 외곽에 1 px 테두리가 보이고, 고스트 블록은 반투명이라 보드 배경 격자가 비친다.
- 톱아웃하면 `GAME OVER` 팝업 + `[R] Restart` / `[Q] Go to Title`.
- 봇/멀티가 붙은 뒤(Part 6·9)에는 가비지 1줄 이상이 큐에 쌓이는 순간 보드 왼쪽에 빨간 바가 떠오르고, 다음 피스를 lock 하면 가비지가 올라오면서 바가 사라진다.

---

## 15. 오류와 함정

### (1) `ConsumeInput()` 이 첫 틱에서 pending 을 클리어한다

**증상:** 멀티틱 캐치업(한 프레임에 여러 틱)에서 두 번째 이후의 틱에 빈 입력이 들어간다.

**원인:** `ConsumeInput()`이 `s_pendingInput`을 0으로 클리어하므로, 첫 번째 틱에서만 누적된 입력이 적용되고 나머지 틱은 held 키만 반영된다.

**이것은 의도된 동작이다.** 사용자가 한 번 누른 키가 캐치업 틱에서 여러 번 적용되면 "스페이스 한 번 눌렀는데 블록 3개가 하드 드롭" 되는 현상이 발생한다. 단, 이 설계를 문서화하지 않으면 디버깅 시 혼란을 준다.

### (2) deltaTime 클램프 값 선택

**증상:** 클램프가 너무 크면(1초) 창 드래그 후 60틱이 한꺼번에 실행되어 게임이 급진행. 너무 작으면(0.01초) 30 FPS 환경에서 한 프레임에 필요한 2틱을 못 채워 시뮬레이션이 점점 뒤처진다.

**해결:** 현재 플랫폼 정책은 100ms 상한이며 초과 시간은 버린다. 로컬 루프에서 남은 시간이 한 틱 미만일 때 정확한 산술로 최대 6틱 분량을 배정한다. Net의 별도 따라잡기 루프는 입력 준비 상태로 진행하므로 이 실행 횟수 상한을 그대로 적용하지 않는다(§6).

> **참고:** Glenn Fiedler의 [Fix Your Timestep!](https://gafferongames.com/post/fix_your_timestep/)은
> 고정 스텝·잔여 시간·따라잡기 비용을 설명한다. 글의 250ms 상한 예시를 60틱/초에
> 적용하면 정확한 산술에서 15틱 분량이다. 특정 반복 횟수는 스텝 크기와 함께 계산해야 한다.

### (3) 부동소수점 누적 오차

**가능한 문제:** 근사한 시간의 덧셈·뺄셈 결과가 임계값 근처에 있으면,
한 프레임에서 발행하는 틱 수가 달라질 수 있다. 모든 오차가 계속 커진다거나
항상 몇 마이크로초 안에서 끝난다고 단정할 수는 없다.

**책임 분리:** 현재 float 어큐뮬레이터는 로컬 경과 시간을 틱 발행량으로 바꾸고,
SimGame은 정수 틱 카운터로 규칙을 진행한다. 정상적으로 스텝을 모두 소모한 뒤
잔여 시간은 한 스텝 미만이지만, `1/60`의 표현과 반복 연산은 여전히 근사다.

재현성을 비교할 때는 벽시계의 같은 시점이 아니라 **같은 초기 상태·같은 틱 번호까지의
동일한 입력 순서**를 비교한다. 두 기기가 같은 순간에 같은 틱까지 진행했다는 보장은
정수 번호만으로 생기지 않는다. 네트워크는 필요한 입력을 기다리거나 정해진 정책으로
배정해야 하고, 리플레이는 기록한 입력을 같은 순서로 소비해야 한다.

정수 나노초나 유리수 위상으로 로컬 어댑터를 만들면 일부 근사 연산을 줄일 수 있지만,
시계의 측정 정밀도·시간 양자화·입력 배정 문제까지 자동 해결되지는 않는다.
현재 구현의 float 사용과 규칙의 정수 사용은 서로 다른 계약으로 검토한다.

### (4) `AppMode` 만 바꾸고 포인터를 안 바꾸기

**증상:** 메뉴로 돌아왔는데 다음에 Single 을 다시 시작하면 이전 판의 보드가 한 프레임 번쩍이거나, 반대로 모드는 바뀌었는데 화면이 텅 빈다.

**원인:** `app = AppMode::Menu;` 만 하고 `gameSingle.reset()` 을 빠뜨리는 것.

**방어:** 모든 렌더/시뮬 분기가 `app == AppMode::X && ptr` 형태로 **모드와 포인터를 함께** 검사한다. 그래서 한쪽만 바뀌어도 크래시 대신 조용한 no-op 이 된다. 다만 조용한 no-op 은 발견이 늦으므로, 모드 전환 코드를 쓸 때 두 줄을 항상 붙여 쓰는 습관이 맞다.

### (5) 두 보드 사이 상태를 `Game` 안에 두려는 유혹

**증상:** 재시작 후 봇이 첫 피스부터 엉뚱한 입력을 하거나, 가비지가 한 번에 몰아서 쏟아진다.

**원인:** `botController`, `lastAttackHuman`, `lastAttackBot` 은 `Game` 이 아니라 `main()` 지역 변수다. `Game` 객체만 재생성하고 이것들을 리셋하지 않으면 이전 판의 잔재가 새 판으로 넘어온다(§9의 `[R]` 분기가 이 셋을 함께 비우는 이유).

**원칙:** "한 보드의 상태" 는 `SimGame` 에, "두 보드의 관계" 는 틱 루프에.

### (6) `ESC` 가 창을 닫는다는 착각

`platform/platform.h`의 주석과 두 백엔드는 같은 계약을 갖는다. `platform_should_close()`는 창 닫기 요청(`WM_CLOSE`/`WM_DESTROY`, SDL은 `SDL_QUIT`)과 `platform_init` 실패 신호(§12.1)만 보고, ESC는 앱 모드가 해석할 입력으로 남긴다. 이 구분이 없으면 플랫폼 계층이 설정·상점·룸의 "뒤로가기" 의미를 가로챈다. 인게임 ESC는 창을 닫거나 나가기 모달을 열지 않으며, 모달은 우상단 X 버튼 전용이다.

---

## 정리

고정 틱 어큐뮬레이터와 입력 누적은 게임 루프의 두 가지 핵심 문제를 해결한다:

1. **시뮬레이션 속도 분리**: FPS와 별도로 논리 시간 1/60초 스텝을 발행한다. 정지·클램프·처리 지연은 실제 진행 속도에 영향을 준다
2. **입력 무손실**: 엣지 트리거 입력을 비트 OR로 누적하여 틱 간 프레임에서의 소실 방지

그리고 이 장은 세 번째 것을 함께 만들었다 — **다른 기능이 끼워질 자리**. 시뮬은 고정 틱 while 안, 화면은 `renderer_begin`/`renderer_end` 사이, 모드는 `AppMode` 분기에 놓인다. 오디오는 `Game`이 시뮬레이션 이벤트를 소비하는 경계에, lockstep은 고정 틱의 입력 공급 경계에, 봇은 같은 틱 루프의 상대 입력 생산자에 붙는다. 랭킹 HUD는 렌더 구간에서 서버가 확정한 결과만 읽는다. 어느 기능도 별도의 메인 루프를 만들지 않는다.

---

## 참고 자료

1. **Glenn Fiedler**, "Fix Your Timestep!" (gafferongames.com, 2004). 고정 틱 어큐뮬레이터 패턴의 원전. 보간(interpolation)과 잔여 시간(remainder)까지 다루는 완전한 해설
2. **"Game Programming Patterns"** (Robert Nystrom, 2014). Chapter 9 "Game Loop" — 나이브 루프, 고정 틱, 가변 틱의 장단점 비교
3. **Valve Source Engine**, "Tick Rate" documentation. Source 엔진의 66Hz/128Hz 틱 레이트와 interpolation 구현
4. **Casey Muratori**, "Handmade Hero" Day 010-012. Win32 타이머, QueryPerformanceCounter, 고정 틱 루프의 직접 구현
5. **Khronos OpenGL 4 Reference Pages**, `glClear` / `glDrawArrays` 항목과 Microsoft 의 `SwapBuffers`, SDL2 의 `SDL_GL_SwapWindow`. 프레임을 지우고 · 정점을 내보내고 · 백버퍼를 창에 붙이는 세 지점 — `renderer_begin()` / `renderer_end()` → `platform_present()` 가 실제로 호출하는 API

---

## 부록 A. 비결정론 보조 레이어 분리

### A.1 왜 분리해야 하는가

Lockstep 동기화의 전제는 "모든 피어가 같은 시드 + 같은 입력 시퀀스를 먹으면 같은 상태로 수렴한다" 이다. 이 등식이 깨지면 디싱크(desync) 가 나고 HASH 검증에서 배너가 뜬다.

그런데 게임을 실제로 플레이해 보면 결정론만으로는 부족한 요소가 꽤 있다:

- 가비지를 받았을 때 보드가 흔들려야 "맞았다" 는 감각이 생긴다.
- "TETRIS!" 같은 콜아웃 텍스트가 1초 동안 떠 있어야 피드백이 완성된다.
- 블록이 락될 때 소리가 나야 살아있는 느낌이 난다.

여기서 질문: **이 연출들을 `SimGame::Tick()` 안에서 호출해도 되는가?**

답은 "절대 안 된다" 이다. 이유는 세 층위가 있다.

1. **결정론 오염 위험.** `ShakeState` 는 자체 XorShift64\* RNG(`rngState`) 를 소비한다. Sim 내부에서 `shake_offset` 을 호출하는 구조가 되면, 두 피어의 프레임 수가 다르니 난수 소비량이 갈리고 — Sim 이 같은 RNG 객체를 참조하는 구조라면 — 피스 생성까지 어긋난다. 지금은 RNG 가 분리돼 있지만, "Sim 안에서 무엇을 호출해도 되는가" 의 경계를 흐리는 것만으로도 위험하다.
2. **테스트 가능성.** Sim 은 headless(창·렌더러 없음)로 돌아가야 한다. `sim_hash_dump` 와 `tetris_py` 가 그 경계를 **링크 단계에서** 검증한다(§2.1). Sim 에 renderer 심볼이 섞이면 두 타깃이 즉시 깨진다.
3. **리플레이·관전·되감기.** 저장된 입력 시퀀스만으로 Sim 을 재생해 임의 틱으로 점프하고 싶을 때, 연출 레이어가 Sim 안에 있으면 "과거로 되감으면서 오디오가 거꾸로 재생되는" 식의 괴상한 일이 벌어진다.

그래서 **Sim 은 결정론 데이터만 내놓고, 틱 루프가 그 데이터를 소비해서 비결정론 레이어를 구동한다.**

### A.2 이벤트 플래그 프로토콜

`SimGame` 은 `LockBlock` 안에서 "이번에 이런 일이 있었다" 를 자기 멤버 변수에 적는다. 틱 루프가 한 번 읽고 초기값으로 리셋한다.

**현재 소스 발췌 — `src/sim_game.h`**

```cpp
    // ---- Coalescing audio flags, not an ordered event queue ----
    // SubmitInput consumes rotate/drop flags; Game::Tick consumes clear/garbage.
    // A bool remembers occurrence, not the number or order before consumption.
    mutable bool rotateSoundEvent  = false;
    mutable bool clearSoundEvent   = false;
    mutable bool dropSoundEvent    = false;  // 하드드롭(Space) 시
    mutable bool garbageSoundEvent = false;  // 가비지 행 수신 시
    // 하드드롭 화면 흔들림(약) 트리거용. dropSoundEvent 와 별개 — 그쪽은
    // 오디오(game.cpp)가 소비·리셋하므로 흔들림이 그것에 의존하면 안 된다.
    // 렌더 전용 1회 플래그 (해시/lockstep/replay 와 무관).
    mutable bool hardDropEvent     = false;  // 하드드롭(Space) 시 (흔들림용)

    // ---- Combat event flags (Section I) ----
    // LockBlock 내부에서 세팅되고 렌더러(쉐이크/이펙트)가 소비 후 클리어.
    mutable int  lastLinesCleared = 0;    // 마지막 LockBlock의 라인 클리어 수 (0..4)
    mutable int  lastTSpinLines = -1;     // T-spin 이벤트면 0..3, 아니면 -1
    mutable int  lastGarbageReceived = 0; // 마지막 LockBlock에서 실제 주입된 가비지 행 수
    mutable bool gameOverEvent = false;   // 이 틱에 gameOver 로 전이한 경우 1회
```

이 필드들은 두 그룹으로 나뉘고, **소비자가 다르다.**

| 그룹 | 필드 | 소비자 | 소관 |
|---|---|---|---|
| 사운드 | `rotateSoundEvent`, `dropSoundEvent`, `clearSoundEvent`, `garbageSoundEvent` | 세 상태 변경 래퍼가 호출하는 `Game::ConsumeSoundEvents` | Part 5 |
| 연출 | `hardDropEvent`, `lastLinesCleared`, `lastTSpinLines`, `lastGarbageReceived`, `gameOverEvent` | `main.cpp` 의 `apply_fx` | Part 4 |

`hardDropEvent` 가 `dropSoundEvent` 와 **일부러 분리된** 이유가 이 표에 그대로 있다. 둘 다 "하드드롭이 일어났다" 는 같은 사건을 알리지만 소비자가 다르다. `dropSoundEvent`는 `Game::ConsumeSoundEvents`가 읽으면서 false로 지운다. 만약 흔들림이 같은 플래그를 보고 `Game`이 먼저 지우면, 뒤의 흔들림 소비자는 사건을 보지 못한다. 현재 소비 함수는 실제 소리가 재생되었는지와 관계없이 플래그를 false로 지운다. 따라서 오디오 설정만으로 어느 빌드에서 흔들림이 발생할지 단정하면 안 된다. 소비자별 플래그는 이 소비 순서 결합을 끊는다. `hardDropEvent`는 규칙 상태 해시에서 제외되지만, 입력 재생으로 하드 드롭이 다시 일어나면 새로 설정될 수 있다. 플래그가 해시에서 제외된다는 말과 리플레이 중 표현을 전혀 만들지 않는다는 말은 다르다. bool 플래그는 소비 사이의 발생 횟수나 순서를 보존하지 않는다.

**"이벤트 발생 틱에만 설정된다" 는 표현은 정확하지 않다.** 실제 `LockBlock` 은 매번 무조건 대입한다:

**현재 소스 발췌 — `src/sim_game.cpp`**

```cpp
    nextBlocks.erase(nextBlocks.begin());
    nextBlocks.push_back(GetRandomBlock());
    int rowsCleared = sim_grid.ClearFullRows();
    lastLinesCleared = rowsCleared;
```

`rowsCleared` 가 0이어도 `lastLinesCleared = 0` 이 대입되고, `lastTSpinLines` 는 `tSpin ? rowsCleared : -1` 로, `lastGarbageReceived` 는 `inserted` 로 매 LockBlock 덮어써진다. 즉 **LockBlock 이 없는 틱에는 값이 그대로 남아 있고, LockBlock 이 있는 틱에는 무조건 갱신된다.** 소비 측이 매 틱 리셋해야 하는 이유가 이것이다 — 리셋을 빠뜨리면 LockBlock 없는 틱들 동안 같은 콜아웃이 반복해서 뜬다.

`lastTSpinLines` 의 "없음" 표식이 0 이 아니라 `-1` 인 이유는 0 줄 T-스핀(스핀만 하고 줄은 안 지움)도 유효한 이벤트이기 때문이다.

```mermaid
graph TB
    subgraph Sim["SimGame (결정론)"]
        LB["LockBlock()"] --> F1["lastLinesCleared"]
        LB --> F2["lastTSpinLines"]
        LB --> F3["lastGarbageReceived"]
        LB --> F4["gameOverEvent"]
        MD["MoveBlockDrop()"] --> F5["hardDropEvent"]
    end
    subgraph Loop["틱 루프 (main.cpp)"]
        FX["apply_fx(sim, co, shake)"]
    end
    subgraph NDT["비결정론 보조 레이어"]
        CO["trigger_callout<br/>trigger_tspin_callout"]
        SH["shake_trigger<br/>(가비지 / 게임오버 / 하드드롭)"]
    end

    F1 -->|소비 + 리셋| FX
    F2 -->|소비 + 리셋| FX
    F3 -->|소비 + 리셋| FX
    F4 -->|소비 + 리셋| FX
    F5 -->|소비 + 리셋| FX
    FX --> CO
    FX --> SH
```

소비자는 규칙 계산에 쓰지 않는 표현 보고만 초기화하고 보드·점수·난수·규칙 시계를 바꾸지 않아야 한다. 플래그가 mutable이라는 사실이나 호출 방향만으로 결정론이 보장되지는 않는다. 규칙이 표현 보고에 의존하지 않는 계약과 같은 입력/틱 순서가 필요하다.

또한 현재 apply_fx는 SubmitInput과 Tick 뒤에 호출된다. 소비 전에 여러 고정이 일어나면 마지막 보고는 앞선 값을 덮고 bool은 여러 사건을 합친다. 틱마다 읽는다고 함수 내부에서 발생한 모든 사건을 복원할 수 있는 것은 아니다. 모든 고정 결과가 필요한 표현에는 각 고정에서 값을 기록하는 사건 목록이 필요하다.

44차시 예제의 FrameRunner는 한 틱에 최대 한 고정이라는 Round 계약을 이용한다. 틱 직후 보고를 값으로 복사하고 한 프레임의 최대6틱을 담는 배열로 반환한다. 최종 Round는 최종 보드 표시용, 보고 목록은 틱별 사건 소비용이다. 이 배열은 영구 리플레이나 스레드 간 큐가 아니며 실제 SimGame에 같은 목록을 이식한 것은 아니다.

### A.3 소비 지점을 한 곳에 모은다 — 파라미터화된 람다 하나

플래그 기반 프로토콜의 함정은 **"어디서 리셋할 것인가"** 이다. Net 모드 코드, Single 모드 코드, BotSingle 모드 코드가 각자 다른 자리에서 플래그를 읽고 리셋한다면:

- Net 에서는 `lastLinesCleared` 만 보고 shake 를 거는데 `lastGarbageReceived` 를 깜빡 빠뜨림 → 싱글에는 있는데 넷에는 없는 연출 버그.
- 새 필드(`lastComboLen` 같은 것)를 추가하면 세 자리 모두 수정해야 함 → 리그레션 자석.

해법은 소비/리셋을 **헬퍼 한 곳**에 모으는 것이다. 여기서 자연스럽게 떠오르는 첫 설계는 "자기 보드용 하나, 상대 보드용 하나" 로 람다 두 개를 두는 것인데 — 그러면 본문이 똑같고 `shakeLeft`/`shakeRight` 만 다른 복사본이 생긴다. 복사본은 곧 갈라진다.

실제 코드는 그 중복을 **shake 대상을 인자로 받아** 없앴다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
    // 보드별 이벤트 처리: callout + (가비지를 받을 때만) shake + 소비 플래그 리셋.
    //   shk 는 "이 보드 쪽" 의 shake 대상. 콜아웃은 이 보드 위에 뜬다.
    //   라인 클리어는 shake 를 트리거하지 않는다 — 공격(가비지) 가 반대편 보드로
    //   가면 그쪽 apply_fx 가 그 측 shake 를 걸어준다 (일반 테트리스 전투 관례).
    //   자기 / 상대 구분 없이 같은 로직 — 호출부가 올바른 shake 상태를 주입.
    auto apply_fx = [&](SimGame& sim, Callout& co, ShakeState& shake) {
        if (sim.lastTSpinLines >= 0)
            trigger_tspin_callout(co, sim.lastTSpinLines);
        else if (sim.lastLinesCleared > 0)
            trigger_callout(co, sim.lastLinesCleared);
        if (g_settings.shakeOn && sim.lastGarbageReceived > 0)
            shake_trigger(shake, 6.0f, 0.20f);
        if (g_settings.shakeOn && sim.gameOverEvent)
            shake_trigger(shake, 16.0f, 0.50f);
        // 하드드롭 약한 흔들림. shake_trigger 는 더 강한 진행 중 흔들림을
        // 덮어쓰지 않으므로 가비지/게임오버 흔들림을 끊지 않는다.
        if (g_settings.shakeOn && g_settings.hardDropShakeOn && sim.hardDropEvent)
            shake_trigger(shake, 2.5f, 0.10f);
        sim.hardDropEvent = false;
        sim.lastLinesCleared = 0;
        sim.lastTSpinLines = -1;
        sim.lastGarbageReceived = 0;
        sim.gameOverEvent = false;
    };
```

Part 4 체크포인트에서는 `g_settings` 게이트 없이 항상 `shake_trigger` 를 부른다. `shakeOn`/`hardDropShakeOn` 두 스위치와 `GameSettings`(`g_settings`)는 [Part 11](./part11-settings-and-options.md) 이 도입하므로, 체크포인트를 그대로 따라 짤 때는 세 `if` 의 `g_settings.` 조건을 빼면 된다.

**세 인자가 곧 이 람다의 설계 문서다.** `SimGame&` 는 읽고 리셋할 대상, `Callout&` 는 텍스트가 뜰 자리, `ShakeState&` 는 흔들릴 보드. 세 가지가 "어느 보드인가" 하나로 묶여 있고, 호출부가 그 세 짝을 함께 넘긴다. 자기/상대 구분이 람다 안에 전혀 없으므로 **연출 규칙이 갈라질 수 없다.**

로직을 뜯어보면:

- **콜아웃은 라인 클리어 / T-스핀에 반응한다.** `lastTSpinLines >= 0` 이면 T-스핀 콜아웃이 우선이고, 아니면서 `lastLinesCleared > 0` 이면 일반 콜아웃.
- **shake 는 라인 클리어에 걸지 않는다.** `lastGarbageReceived > 0`(가비지 수신)이면 중간 강도(6 px, 0.20 s), `gameOverEvent` 면 최강(16 px, 0.50 s). 라인 클리어로 자기 보드를 흔들지 않는 이유는, 그 공격이 반대편 보드로 넘어가면 **그쪽 보드가** 흔들리기 때문이다 — 일반적인 테트리스 대전 연출 관례다.
- **하드드롭은 약한 흔들림(2.5 px, 0.10 s).** `shake_trigger` 가 "현재 활성 강도보다 약하면 무시" 정책(`renderer/shake.h`)이라, 하드드롭 흔들림이 진행 중인 가비지 흔들림을 끊지 않는다. 강도 계층 2.5 < 6 < 16 이 그대로 우선순위가 된다.
- **모든 shake 가 `g_settings.shakeOn` 으로 게이트된다.** 하드드롭만 `hardDropShakeOn` 이라는 하위 스위치를 하나 더 탄다. 설정 화면 ([Part 11](./part11-settings-and-options.md))이 이 두 bool 을 켜고 끈다. 게이트가 **트리거 시점**에 있다는 점이 중요하다 — 렌더 시점에 걸면 이미 시작된 흔들림이 설정을 바꾼 순간 뚝 끊긴다.
- **마지막 다섯 줄이 플래그 전부를 리셋한다.** if 블록에 안 걸린 플래그도 초기값으로 밀어버리는 게 중요하다(§A.2). `lastTSpinLines` 의 초기값이 0 이 아니라 `-1` 임에 주의.

### A.4 세 모드에서 어떻게 불리는가

모드마다 Sim 진행 경로는 전혀 다르지만, 소비/리셋은 전부 같은 함수를 탄다.

| 모드 | 호출 | 위치 |
|---|---|---|
| Net (lockstep) | `apply_fx(gameLocal->sim,  coLocal,  shakeLeft);`<br/>`apply_fx(gameRemote->sim, coRemote, shakeRight);` | `src/main.cpp` |
| Single | `apply_fx(gameSingle->sim, coLocal, shakeLeft);` | `src/main.cpp` |
| BotSingle | `apply_fx(gameSingle->sim, coLocal,  shakeLeft);`<br/>`apply_fx(gameBot->sim,    coRemote, shakeRight);` | `src/main.cpp` |

Single 모드는 상대가 없으니 `shakeRight`/`coRemote` 가 영원히 초기 상태로 남는다. 분기도 특수 케이스도 없이 "호출을 하나 덜 한다" 로 끝나는 것이 파라미터화의 이득이다.

Net 모드에서는 이 호출이 `safeTick` 캐치업 루프 **안**에 있다. 즉 한 프레임에 여러 틱이 진행되면 `shake_trigger` 도 여러 번 걸린다. `shake_trigger` 의 "약한 건 무시" 정책이 여기서 제 역할을 한다 — 캐치업 5틱 동안 가비지 흔들림이 연달아 와도 가장 강한 것 하나가 살아남는다.

### A.5 플래그 추가 시 체크리스트

새 이벤트(예: "콤보 N 연속")를 추가할 때 건드릴 곳은 정확히 세 지점이다.

1. `SimGame` 에 `lastComboLen` 필드 추가 + `LockBlock` 안에서 무조건 대입.
2. `apply_fx` 안에 소비 로직 추가 (callout / shake / 필요하면 오디오).
3. `apply_fx` 맨 끝 리셋 블록에 `sim.lastComboLen = 0;` 추가.

세 번째를 빼먹는 것이 가장 흔한 버그인데, 리셋 문이 **한 람다 안에 모여 있으니** diff 리뷰에서 바로 잡힌다. 모드별 코드에 흩어져 있었으면 "Net 에만 있고 Single 에 없다" 같은 비대칭이 한참 후에 드러났을 것이다.

### A.6 오디오 이벤트 연결

Part 5 의 오디오는 `apply_fx` 가 아니라 **`Game::SubmitInput` / `Game::Tick`** 안에서 소비된다(§7.2). 연출(콜아웃·흔들림)은 "두 보드의 관계" 를 알아야 하므로 틱 루프에 있고, 사운드는 한 보드의 사건이라 래퍼 안에 있는 것이다. 두 계층이 각자 다른 플래그 집합을 소비한다는 §A.2의 표가 이 분리를 그대로 보여준다.

Sim 결정론은 어느 쪽과도 무관하다. 헤드리스 테스트 환경에서는 `audio_play_sound` 가 호출되지도 않고(`Game` 자체가 링크되지 않으므로), parity 테스트도 영향을 안 받는다.

---

## 부록 B. 셰이크와 뷰 오프셋

### B.1 렌더 단계에서만 주입

`ShakeState` 는 렌더러의 **정수 뷰 오프셋 두 개**만 건드린다. Sim 의 격자 좌표나 블록 위치는 손대지 않는다. 이 경계가 "셰이크가 결정론에 영향을 주지 않는다" 는 주장을 성립시킨다.

```mermaid
sequenceDiagram
    participant TL as 틱 루프
    participant Sim as SimGame
    participant FX as apply_fx
    participant Sh as ShakeState
    participant R as Renderer

    Note over TL,Sim: 시뮬레이션 단계 (고정 틱 while 안)
    TL->>Sim: Tick()
    Sim-->>FX: lastGarbageReceived=4
    FX->>Sh: shake_trigger(shake, 6.0f, 0.20f)

    Note over TL,R: 렌더 단계 (매 프레임)
    TL->>Sh: shake_update(shakeLeft, dt)
    TL->>Sh: shake_update(shakeRight, dt)
    Sh-->>Sh: timeLeft -= dt
    TL->>R: renderer_set_view_offset(0, 0)
    TL->>R: renderer_begin({8,10,20,255})
    Note over TL,R: 보드 A 차례
    TL->>Sh: shake_offset(shakeLeft, sdx, sdy)
    TL->>R: renderer_set_view_offset((int)sdx, (int)sdy)
    TL->>R: DrawBoardAt(leftX, 11)
    Note over TL,R: 보드 B 차례
    TL->>Sh: shake_offset(shakeRight, sdx, sdy)
    TL->>R: renderer_set_view_offset((int)sdx, (int)sdy)
    TL->>R: DrawBoardAt(rightX, 11)
    TL->>R: renderer_set_view_offset(0, 0)
    Note over TL,R: 이후 UI/오버레이는 고정
```

핵심은 `shake_trigger` 만 틱 루프 안에 있고, 감쇠(`shake_update`)와 오프셋 추첨(`shake_offset`)은 전부 렌더 경로에서 돈다는 것이다. 틱 루프는 "이 시점에 흔들림이 시작됐다" 는 선언만 한다.

### B.2 실제 호출 순서 — 흔들림은 보드마다 걸린다

여기서 흔한 오해를 바로잡아야 한다. **`renderer_set_view_offset` 은 프레임당 한 번이 아니고, 흔들리는 것은 화면 전체가 아니라 보드 하나다.**

**현재 소스 발췌 — `src/main.cpp`**

```cpp
    // Section I — 화면 흔들림. 보드별 독립 상태 (shake 대상: 가비지를 받는 쪽의
    // 보드만). 예: 내가 콤보로 상대에게 가비지를 보내면 → 상대 보드(오른쪽)만
    // 흔들림. 상대가 나에게 공격하면 → 내 보드(왼쪽)만 흔들림. 내 라인 클리어
    // 자체는 보드를 흔들지 않고 콜아웃 텍스트만 띄운다 (일반 테트리스 전투 관례).
    ShakeState shakeLeft{};
    ShakeState shakeRight{};
```

`ShakeState` 가 **두 개**다. 프레임 시작부에서는 둘 다 감쇠시키고 오프셋은 0으로 되돌린다(§12.2의 `src/main.cpp` 인용). 그리고 보드를 그릴 때마다 그 보드의 오프셋을 걸었다가, 보드가 끝나면 다시 0으로 되돌린다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            // 보드 shake
            {
                float sdx = 0.f, sdy = 0.f;
                shake_offset(shakeLeft, sdx, sdy);
                renderer_set_view_offset((int)sdx, (int)sdy);
                gameSingle->DrawBoardAt(11, 11);
            }
            renderer_set_view_offset(0, 0);
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            // 보드별 shake — 각 보드 드로우 직전에 그 측 offset 을 적용.
            //   왼쪽(내 보드): shakeLeft. 오른쪽(상대 미러): shakeRight.
            //   apply_fx 호출부가 각 보드의 shakeLeft/shakeRight 를 주입한다.
            {
                float sdx = 0.f, sdy = 0.f;
                shake_offset(shakeLeft, sdx, sdy);
                renderer_set_view_offset((int)sdx, (int)sdy);
                gameLocal->DrawBoardAt(leftX, 46, 27);
                Game::DrawGarbageBar(leftX, 46, gameLocal->sim.PendingGarbage(), 27);
            }
            {
                float sdx = 0.f, sdy = 0.f;
                shake_offset(shakeRight, sdx, sdy);
                renderer_set_view_offset((int)sdx, (int)sdy);
                gameRemote->DrawBoardAt(rightX, 46, 27);
                Game::DrawGarbageBar(rightX, 46, gameRemote->sim.PendingGarbage(), 27);
            }
            renderer_set_view_offset(0, 0);  // UI/오버레이는 정적
```

BotSingle 렌더(`src/main.cpp`)도 글자만 다른 같은 구조다. 그래서 Net / BotSingle 프레임에서는 `renderer_set_view_offset` 이 **최소 네 번** 불린다: 프레임 진입 시 0, 왼쪽 보드용, 오른쪽 보드용, 그리고 UI 복귀용 0.

이 설계가 §A.3의 연출 규칙과 정확히 짝을 이룬다. "가비지를 받은 쪽만 흔들린다" 는 서사는 `apply_fx` 가 그 보드의 `ShakeState` 에만 트리거를 걸기 때문에 성립하고, 화면에서는 그 보드의 드로우 구간에만 오프셋이 걸리기 때문에 보인다. 점수 패널, 콜아웃, NEXT 큐, 나가기 버튼은 오프셋 0 구간에서 그려지므로 **미동도 하지 않는다** — 흔들리는 보드 옆에 고정된 UI 가 있어야 어느 쪽이 맞았는지 즉시 읽힌다.

### B.3 감쇠 수식

`shake_offset` 의 내부는 간단하다.

- 남은 시간 비율 $t = \text{timeLeft} / \text{totalTime}$ 을 구한다 (1.0 → 0.0 선형 감소).
- 최대 진폭 `intensity` 에 $t$ 를 곱해 이번 프레임의 진폭 `amp` 를 얻는다.
- `ShakeState::rngState` 의 XorShift64\* 에서 난수를 뽑아 $[-1, +1]$ 균등 분포로 변환.
- $(\text{amp} \cdot U_1,\ \text{amp} \cdot U_2)$ 를 출력.

$$t = \frac{\text{timeLeft}}{\text{totalTime}}, \quad \text{amp} = \text{intensity} \cdot t$$

$$dx = \text{amp} \cdot U_1, \quad dy = \text{amp} \cdot U_2, \quad U_i \in [-1, +1]$$

선형 감쇠(지수가 아니라)를 쓴 이유는 단순함 + 예측 가능성. 0.20 초짜리 흔들림은 정확히 0.20 초 후 멈춘다. 지수 감쇠는 꼬리가 길어져 "언제 끝나는지 모르는" 모호함을 남긴다.

`main.cpp` 가 `(int)sdx` 로 **잘라서** 넘긴다는 점도 의미가 있다. `renderer_set_view_offset` 의 시그니처가 `(int, int)` 이므로 오프셋은 정수 픽셀로 양자화된다. GPU 파이프라인 자체는 정점 좌표가 실수라 소수 픽셀 오프셋도 표현할 수 있지만, 흔들림에는 그럴 필요가 없었다. 진폭 6 px 짜리 흔들림이 실제로는 -6..+6 의 정수 열세 단계로 양자화되는데, 60 Hz 에서 0.20 초면 충분히 거칠고 빠르게 진동해서 양자화가 눈에 띄지 않는다.

### B.4 결정론 영향이 없다는 근거

1. **공간적 분리.** `ShakeState::rngState` 는 구조체 멤버다(`renderer/shake.h`). Sim 의 tetromino 추첨 RNG 와 완전히 다른 객체이고, 서로를 모른다.
2. **시간적 분리.** 틱 루프 안에서는 `shake_trigger`(상태 세팅)만 부른다. 난수 추첨은 렌더 경로에서만 돈다. 즉 shake 가 소비한 난수 개수는 틱 수가 아니라 **프레임 수**에 비례한다 — 두 피어의 FPS 가 달라도 Sim 은 영향받지 않는다.
3. **출력 경로 분리.** `shake_offset` 의 결과는 `renderer_set_view_offset` 을 통해 `s_view_ox`/`s_view_oy` 두 정수로만 들어간다. Sim 의 격자나 블록 좌표에 닿는 경로가 존재하지 않는다.

Part 6의 HASH 검증이 shake 를 완전히 무시해도 안전한 것이 이 분리 덕분이다.

### B.5 `s_view_ox` / `s_view_oy` 는 정점을 만들 때 더해지는 전역 정수 오프셋이다

`renderer_set_view_offset` 이 실제로 하는 일은 대입 두 줄이다.

**현재 소스 발췌 — `renderer/renderer.cpp`**

```cpp
void renderer_set_view_offset(int dx, int dy)
{
    // glb_rect/glb_quad bake the offset into each submitted CPU vertex.
    // Different baked offsets can share one ordered batch; no GPU state changes.
    s_view_ox = dx;
    s_view_oy = dy;
}
```

변환 행렬도, 카메라도, 새로 올릴 uniform 도 없다. `s_view_ox`/`s_view_oy` 는 그냥 정수 변수 두 개이고, **배처가 정점 좌표를 만들 때 더해진다**:

- `glb_rect` 는 화면 밖 판정을 하기 전에 `x += (float)s_view_ox; y += (float)s_view_oy;` 로 사각형 자체를 옮긴다 (`renderer/renderer.cpp`). 단색 사각형·둥근 사각형·글리프·이미지가 모두 이 경로다.
- 회전한 이미지는 꼭짓점 네 개를 직접 받는 `glb_quad` 를 타는데, 거기서도 정점마다 같은 값을 더한다 (`renderer/renderer.cpp`).

각 정점에는 이미 오프셋을 더한 최종 좌표가 들어 있다. 예를 들어 같은 x=10을
오프셋0과100에서 넣으면 큐에는10과110이 저장된다. 이 값들을 호출 순서대로 같은
배치에 제출해도 위치가 유지되므로 setter는 배치를 끊지 않는다. 텍스처 등 공유
렌더링 상태가 달라지는 경계는 별도로 처리한다.

그래서 "오프셋이 걸린 구간에 그린 모든 것" 이 한 덩어리로 이동한다 — 보드 테두리, 격자 셀, 고스트, 현재 피스, 가비지 바까지. 개별 엘리먼트에 좌표 보정을 넣을 필요가 없다. 반대로 오프셋을 0으로 되돌린 뒤 그린 것은 절대 움직이지 않는다.

세 가지 결과가 따라온다.

| 성질 | 이유 |
|---|---|
| 클리핑이 자동 | 오프셋을 더한 뒤 화면 밖 판정(`renderer/renderer.cpp`)을 타므로, 밀려 나간 사각형은 정점조차 만들어지지 않는다. 걸쳐 있는 것은 뷰포트와 시저 박스가 잘라 낸다 |
| 상태가 프레임을 넘어 남는다 | 전역 두 개라서 리셋하지 않으면 다음 프레임까지 유효 — 그래서 프레임 진입부에서 0을 찍는다(§12.2) |
| 위치 준비 비용 | 축 정렬 사각형은 원점의 두 성분, 회전 사각형은 각 꼭짓점의 두 성분에 더한다. 픽셀 수에 비례하는 CPU 루프를 추가하지 않는다 |

렌더러 쪽 전체 파이프라인은 `glb_rect` 가 정점을 큐에 쌓고, `glb_flush` 가 쌓인 것을 draw call 로 내보내고, `platform_present` 가 백버퍼를 창에 붙이는 구조다 — 뷰 오프셋은 그중 첫 단계, 정점을 만드는 자리에 끼어드는 정수 두 개일 뿐이다.

### B.6 체크리스트 요약

| 항목 | 어디서 | 호출 빈도 |
|------|--------|----------|
| `shake_trigger` | 틱 루프 (`apply_fx` 안) | Sim 이벤트 발생 시 |
| `shake_update(dt)` | 프레임 렌더 직전 | 매 프레임, `shakeLeft`/`shakeRight` 각 1회 |
| `shake_offset` | 각 보드 드로우 직전 | 그려지는 보드 수만큼 (1~2회) |
| `renderer_set_view_offset` | 프레임 진입 / 보드 직전 / 보드 직후 | 프레임당 2~4회 |

Sim 은 자기가 흔들리고 있는지 모른다. 렌더러는 자기가 왜 흔들리는지 모른다. 틱 루프만 양쪽을 알고, 그 둘 사이의 유일한 통로는 `ShakeState` 객체 두 개다. 이 격리가 Part 6 lockstep 과 Part 9 RL 봇의 헤드리스 실행을 모두 지탱한다.

---

## 부록 C. 인게임 나가기 모달

이 부록의 Single/BotSingle 경로는 이 장의 파일만으로 만들 수 있다. Part 4 체크포인트에는 `Session` 타입과 `AppMode::Net`이 존재하지 않으므로 `session.Close()` 같은 완성형 네트워크 정리 코드를 미리 넣지 않는다. 현재 저장소의 Net 분기는 `net/session.*`가 연결된 완성 상태다.

### C.1 왜 모달이 필요한가

초기 구현에서는 게임 중 X 버튼을 누르면 곧바로 `gameSingle.reset()` 이 호출되고 메인 메뉴로 돌아갔다. 실수로 클릭 한 번이면 10분짜리 플레이가 날아간다. 멀티플레이에서는 더 심했다 — 한쪽에서 실수로 나가면 상대는 갑자기 연결이 끊기면서 "상대가 나간 건가 네트워크 문제인가" 가 구분이 안 됐다.

요구사항:

1. Single / BotSingle / Net 세 모드 모두에서 동일한 X 버튼 UI.
2. 모달 문구는 모드에 따라 달라야 한다 — Single 은 "게임 중지" 로 충분하지만 Net 은 "패배 기록 + 상대는 계속 진행" 이라는 중대한 결과를 명시해야 한다.
3. Single / BotSingle 에서는 모달이 떠 있는 동안 **시뮬을 완전히 멈춰야** 한다.
4. Net 에서는 정반대 — 모달이 떠도 **시뮬은 계속 진행해야** 한다. 한쪽이 일시정지를 걸 수 있으면 lockstep 의 동기 보장이 깨진다.
5. 키보드와 마우스 둘 다로 Yes/No 를 선택 가능해야 한다.

### C.2 상태 플래그 하나

모달은 단일 bool 로 표현한다(`src/main.cpp`의 `bool quitDialogOpen = false;`). 이 플래그가 두 군데에서 읽힌다: 시뮬 단계의 일시정지 가드, 그리고 렌더 단계의 모달 박스.

### C.3 일시정지 가드 (`tickPauseForDialog`)

§4.3에서 이미 인용한 `src/main.cpp` 블록이 그 가드다. 핵심 트릭은 **`accumulator += deltaTime` 만 조건부로 거는 것**이다. while 루프 자체는 손대지 않는다.

- Single/BotSingle 에서 모달이 열린 순간 `accumulator` 는 직전 프레임까지 누적된 상태로 **동결**된다. 이미 1틱분 이상 쌓여 있었다면 그 잔여분만 소진되고 멈춘다. 플레이어 체감으로는 "딱 멈췄다" 와 구분되지 않는다.
- Net 에서는 `tickPauseForDialog` 가 항상 false 라서 `+= dt` 가 평소대로 실행되고, while 루프가 `safeTick` 까지 정상 진행한다. 상대 입력은 계속 도착하고 내 입력도 계속 송신된다.

```mermaid
flowchart TB
    A["deltaTime = platform_begin_frame()"] --> B{"quitDialogOpen &&<br/>(Single 또는 BotSingle)?"}
    B -->|Yes| C["accumulator 그대로 유지<br/>(시간 동결)"]
    B -->|No| D["accumulator += deltaTime"]
    C --> E{"acc >= SECONDS_PER_TICK?"}
    D --> E
    E -->|Yes| F["Tick 진행<br/>acc -= SECONDS_PER_TICK"]
    F --> E
    E -->|No| G["렌더 + 모달 UI"]
```

일시정지를 "틱 루프를 건너뛰기" 가 아니라 "시간 공급을 끊기" 로 구현한 것이 요점이다. 루프 구조를 건드리지 않으므로 Net 의 lockstep 경로가 이 기능의 존재를 알 필요조차 없다.

### C.4 X 버튼과 모달 렌더

렌더 경로 말미에서 두 블록이 차례로 실행된다 — 인게임 X 버튼(모달이 닫혀 있을 때만), 그리고 모달 본체(열려 있을 때만).

**현재 소스 발췌 — `src/main.cpp`**

```cpp
        // ── 인게임 나가기 버튼 + 확인 모달 ─────────────────────────────────
        // 모든 인게임 모드(Single / BotSingle / Net) 에서 우상단 X 버튼을 렌더.
        // Net 모드에서 채팅 중일 땐 마우스 클릭이 X 를 건드리지 않도록 숨김.
        const bool inGame =
            (app == AppMode::Single    && gameSingle) ||
            (app == AppMode::BotSingle && gameSingle && gameBot) ||
            (app == AppMode::Net       && gameLocal && gameRemote);
        if (!inGame) quitDialogOpen = false;
        if (inGame && !quitDialogOpen) {
            // 화면은 720x640. X 버튼은 우상단 2px 마진.
            if (gui_close_button(720 - 32 - 2, 2, 32)) {
                quitDialogOpen = true;
            }
        }
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
        if (quitDialogOpen) {
            // 반투명 배경으로 뒤 게임 렌더를 어둡게.
            gui_modal_dim(720, 640);

            // 모달 박스 (중앙, 420x220)
            const int mw = 420, mh = 220;
            const int mx = (720 - mw) / 2;
            const int my = (640 - mh) / 2;
            draw_rect_rounded(mx, my, mw, mh, 0.15f, {28, 32, 48, 255});

            // 타이틀 + 설명 (모드별 문구)
            gui_text_center(360, my + 24, "정말 나가시겠습니까?", 28, WHITE);
            const char* line1 = nullptr;
            const char* line2 = nullptr;
            if (app == AppMode::Net) {
                line1 = "상대방과의 연결이 종료됩니다.";
                line2 = "미완료 경기는 보상이 없습니다.";
            } else {
                line1 = "현재 게임이 중지됩니다.";
                line2 = "";
            }
            gui_text_center(360, my + 70,  line1, 16, GRAY);
            if (line2 && *line2) gui_text_center(360, my + 92, line2, 16, GRAY);

            // Yes/No 버튼 (각 140x44, 중앙에서 좌우 분리).
            const int bw = 140, bh = 44;
            const int gap = 30;
            const int byPos = my + mh - bh - 24;
            const int bxYes = 360 - bw - gap / 2;
            const int bxNo  = 360 + gap / 2;

            bool clickYes = gui_button(bxYes, byPos, bw, bh, "예 (Y)", 22);
            bool clickNo  = gui_button(bxNo,  byPos, bw, bh, "아니오 (N)", 22);

            // 키보드: Y = Yes, N = No, Enter = Yes (관성).
            // Escape 는 배정하지 않는다 — 다른 화면에서 전부 '뒤로가기'로
            // 쓰고 있어서, 여기서만 '예'로 동작하면 일관성이 깨진다.
            // 채팅 입력 중(chatComposing)에는 키를 모달로 보내지 않는다 —
            // 채팅에 'y' 를 치다 그대로 '예' 가 눌려 즉시 몰수패가 되는 입력
            // 충돌. Enter 도 채팅 송신과 겹치므로 함께 무시한다 (마우스 클릭은
            // 그대로 동작).
            if (!chatComposing &&
                (platform_key_pressed(PKEY_Y) || platform_key_pressed(PKEY_ENTER)))
                clickYes = true;
            if (!chatComposing && platform_key_pressed(PKEY_N))
                clickNo = true;

            if (clickNo) {
                quitDialogOpen = false;
            } else if (clickYes) {
                quitDialogOpen = false;
                // Net: 세션 종료 → 상대에게 단절 전달 → 메뉴로. 단절만으로 패배를 기록하지 않는다.
                if (app == AppMode::Net) {
                    session.Close();
                    session.ClearGameOverChoices();
                    gameOverState = GameOverState::None;
                    gameOverTimer = 0;
                    localInputs.clear(); localTickNext = 0; simTick = 0;
                    lastHashSentTick = (uint32_t)-1;
                    desyncDetected = false;
                    desyncTick = 0;
                    summarySent_ = false;
                    haveMatchResult = false;
                    lastMatchResult = {};
                    linkLostActive = false;
                    localIpDone = false; publicIpLaunched = false;
                    cachedLocalIP.clear(); cachedPublicIP.clear();
                    netMode = false; isHost = false; queueMode = false;
                    gameLocal.reset();
                    gameRemote.reset();
                    iconYou = resolvePlayerIcon(mySelectedIconId);
                    iconOpponent = iconDefaultOpponent;
                }
                // Single/BotSingle: 게임 객체 파기 → 메뉴로.
                if (app == AppMode::Single) {
                    gameSingle.reset();
                }
                if (app == AppMode::BotSingle) {
                    gameSingle.reset();
                    gameBot.reset();
                    botController.reset(selectedOpponent.inputIntervalTicks, selectedOpponent.thinkTicks, selectedOpponent.minPieceTicks);
                    botMatchResult = BotMatchResult::None;
                }
                app = AppMode::Menu;
            }
        }
```

단계별로 보자.

**`inGame` 판정.** 세 모드 각각에서 게임 객체가 실제로 세팅되어 있는지까지 확인한다. `AppMode::Net` 이지만 아직 `MATCH_FOUND` 를 받기 전이라 `gameLocal == nullptr` 인 상태에서는 X 버튼을 띄우지 않는다. §8의 "모드 + 포인터를 함께 검사" 규칙이 여기서도 그대로 쓰인다. 대기 화면의 취소는 Part 6의 별도 경로가 담당한다.

**X 버튼 가드 `inGame && !quitDialogOpen`.** 모달이 뜬 상태에서 X 가 배경 위에 또 그려지면 클릭이 두 번 먹거나 모달 뒤에 숨어 오작동한다. 모달이 열린 순간부터는 X 를 안 그린다.

**모달 본체 순서.** `gui_modal_dim` 이 먼저 깔리고(화면 전체에 반투명 검정), 그 위에 `draw_rect_rounded` 로 모달 박스, 그 위에 텍스트와 버튼. 렌더러가 깊이 테스트를 켜지 않으므로 **그린 순서가 곧 z-order** 다. 그리고 이 블록은 §B.2의 `renderer_set_view_offset(0, 0)` 이후에 실행되므로, 뒤에서 보드가 흔들리고 있어도 모달은 화면 정중앙에 고정된다.

**모드별 문구.** Net 의 두 번째 줄 "게임은 상대방이 계속 진행합니다" 는 심리적 브레이크 역할이다. 사용자가 "상대에게 미안하지만 나가야겠다" 라고 의식적으로 결정하게 만든다.

**Y/N 키 병행.** 마우스 클릭(`gui_button` 반환값)과 키보드 엣지 (`platform_key_pressed(PKEY_Y)`)를 `clickYes`/`clickNo` bool 로 합쳐 처리한다. 한 프레임에 둘 다 트리거돼도 같은 분기로 들어가니 중복 처리 걱정이 없다. Enter 는 Yes 의 별칭이다. 단 `!chatComposing` 가드가 앞에 선다 — Net 모드에서 채팅을 치는 중에 모달이 떠 있으면, 문장에 들어간 'y' 나 송신용 Enter 가 그대로 "예" 로 해석되어 **즉시 몰수패**가 되는 입력 충돌이 있었다. 같은 키 이벤트를 여러 소비자가 보는 구조에서는 "지금 이 키의 소유자가 누구인가" 를 프레임마다 명시해야 하고, 채팅 입력 중에는 소유자가 채팅이다(마우스 클릭은 채팅과 겹치지 않으므로 그대로 동작한다).

**`Escape`는 배정하지 않는다.** 소스 주석이 적듯 ESC는 채팅 취소·설정/상점 나가기·룸 퇴장에서 "한 단계 물러나기"로 쓰인다. Yes에 붙이면 같은 키가 취소와 확정 종료 두 의미를 갖고, No에 붙이면 버튼 반환 경로와 키보드 경로가 비대칭이 되므로 모달은 Y/N으로 통일했다.

### C.5 Net 모드에서 Yes 를 눌렀을 때

`session.Close()` 가 TCP 연결에 shutdown 신호를 보내고 세션 소유 핸들을 정리한다. 상대 피어의 `Session` ioThread 는 `recv()` 에서 EOF 를 받고 링크 상태를 `Lost` 로 떨어뜨리며, 상대 쪽 메인 루프의 grace 카운트다운(`src/main.cpp`)이 이를 "상대가 나갔다" 로 해석한다. 즉 `GAME_OVER_CHOICE` 같은 별도 메시지를 명시적으로 보내지 않는다 — **연결을 내리는 것 자체가 "나갑니다" 의 신호**인 프로토콜이다.

Part 6의 DESYNC 처리와 구분되는 점: DESYNC 는 양쪽이 연결된 채로 `HASH` 가 불일치해 진단 경로로 들어간다. 여기 나가기는 링크 자체를 내려버린다.

`netMode = false; isHost = false; queueMode = false;` 리셋도 중요하다. 이걸 빼먹으면 다음번 메뉴에서 Matchmaking 을 골랐을 때 프로그램이 "이미 Net 모드" 라고 착각해 CLI 경로로 빠진다. 아이콘 두 개를 기본값으로 되돌리는 것도 같은 맥락이다 — 다음 판에 지난 상대의 아이콘이 남아 있으면 안 된다.

### C.6 Single/BotSingle 에서 Yes 를 눌렀을 때

`Game` 객체를 파기하고 `AppMode::Menu` 로 전환. BotSingle 은 §9·§15-(5)에서 본 "두 보드의 관계" 상태(`botController`, `botMatchResult`)까지 함께 비운다. 시뮬은 파기 전까지 `tickPauseForDialog` 로 동결돼 있었으니 깨끗한 상태에서 reset 된다.

### C.7 전체 상태 흐름

```mermaid
stateDiagram-v2
    [*] --> InGame
    InGame --> QuitDialog: 우상단 X (gui_close_button)<br/>→ quitDialogOpen = true
    QuitDialog --> InGame: 아니오 / N 키<br/>→ quitDialogOpen = false
    QuitDialog --> MenuSingle: 예 (Single/BotSingle)<br/>→ gameSingle.reset()
    QuitDialog --> MenuNet: 예 (Net)<br/>→ session.Close()
    MenuSingle --> [*]
    MenuNet --> [*]

    note right of QuitDialog
        Single/BotSingle: 시뮬 동결
        Net: 시뮬 계속 진행
        ESC 는 이 전이에 관여하지 않는다
    end note
```

### C.8 테스트 시나리오

1. **Single Pause 확인.** Single Play 진입 → 블록이 떨어지는 중 우상단 X 클릭 → 모달이 뜬 순간 블록이 멈추는가. `N` 을 누르면 같은 지점에서 낙하가 재개되는가.
2. **ESC 무반응 확인.** 같은 화면에서 ESC 를 눌러도 창이 닫히지도, 모달이 뜨지도 않는가.
3. **Net Pass-through 확인.** 두 창으로 매치를 시작 → 한쪽에서 X 클릭 → 모달이 뜬 쪽의 보드에서도 블록이 계속 떨어지는가.
4. **Net 종료 확인.** 모달에서 예 → 내 쪽은 메인 메뉴, 상대 창은 grace 후 타이틀 복귀.

3·4번의 재현 명령은 Part 6의 수동 테스트 절을 따른다. 게임 루프 쪽 관심사는 `tickPauseForDialog` 한 줄의 효과가 눈에 보이는 변화로 연결된다는 것뿐이다.

---

## 부록 D. 메뉴 마우스 연동 (키보드 병행)

### D.1 설계 원칙

초기 메뉴는 키보드 전용이었다. `menuIndex` 라는 정수 커서가 현재 하이라이트된 항목을 가리키고, Up/Down 으로 이동, Enter 로 선택. 마우스가 당연한 시대에 왜 클릭이 안 되는지 사용자가 매번 헷갈렸다.

요구사항은 "마우스로도 되게 하되 키보드 동작은 그대로 유지" 다. 추가 제약:

- 키보드 커서(`menuIndex`)와 마우스 hover 상태가 **독립적으로 공존**해야 한다. 마우스가 Single 위에 있어도 키보드 커서가 Quit 에 있으면, Quit 에 하이라이트 색이 남고 Single 에는 hover 색이 따로 뜬다.
- 둘 다 가시적으로 구분돼야 한다 — hover/press/highlighted/idle 네 상태의 색을 전부 다르게.
- Disabled 항목은 클릭해도 반응하지 않고 키보드 Enter 도 무시해야 한다.

### D.2 `gui_button_highlighted` 의 우선순위

`gui_button_highlighted` 는 `gui_button` 과 똑같지만 `highlighted` 플래그를 하나 더 받는다. 내부는 단순한 if-else 체인이다.

**현재 소스 발췌 — `src/gui.cpp`**

```cpp
bool gui_button_highlighted(int x, int y, int w, int h, const char* label,
                            bool highlighted, int fontSize)
{
    const bool hover = gui_hover_rect(x, y, w, h);
    const bool press = hover && platform_mouse_down(0);
    Color bg;
    if (press)          bg = kBtnPressBg;
    else if (hover)     bg = kBtnHoverBg;
    else if (highlighted) bg = kBtnHighlight;
    else                bg = kBtnIdleBg;

    draw_rect_rounded(x, y, w, h, 0.25f, bg);
    const int tw = measure_text(label, fontSize);
    const int tx = x + (w - tw) / 2;
    const int ty = y + (h - fontSize) / 2;
    draw_text(label, tx, ty, fontSize, WHITE);
    return hover && platform_mouse_pressed(0);
}
```

색 결정 순서가 곧 우선순위다: **press > hover > highlighted > idle.**

- 누르는 순간에는 "지금 클릭 중" 이라는 시각적 즉각성이 최우선.
- 누르지 않고 hover 만 돼 있으면 hover 색. 이것도 keyboard highlight 를 덮는다 — "마우스가 이 위에 있다" 가 더 실시간적인 신호다.
- 마우스가 다른 곳에 있으면 비로소 keyboard highlight 가 보인다.

반환값이 `platform_mouse_down`(레벨)이 아니라 `platform_mouse_pressed`(엣지)라는 점도 중요하다. 레벨이면 버튼을 누르고 있는 동안 매 프레임 `true` 가 반환되어 메뉴 항목이 초당 수백 번 활성화된다. 이 함수는 렌더 단계에서 불리므로 §5의 입력 누적 보호를 받지 않는다 — UI 클릭은 틱이 아니라 프레임에 묶여 있고, 그래서 엣지 판정이 함수 안에 들어가 있어야 한다.

### D.3 `activated` 통합

루프 안에서 "이번 프레임에 선택된 항목이 있는가" 를 정수 `activated` 하나로 수렴시킨다. 마우스 클릭과 키보드 Enter/Space 가 서로 다른 타이밍에 들어와도 같은 분기로 들어가게 하기 위함이다.

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            constexpr Color DISABLED = {70, 70, 70, 255};
            enum class MenuAction {
                Single, BotSelect, Matchmaking, CustomRoom,
                Customize, Settings, Account, Quit,
            };
            struct MenuItem {
                const char* label;
                MenuAction action;
            };
            constexpr MenuItem items[] = {
                {"Single Play",       MenuAction::Single},
                {"Single vs Bot",     MenuAction::BotSelect},
                {"Matchmaking Multi", MenuAction::Matchmaking},
                {"Custom Room Multi", MenuAction::CustomRoom},
                {"Customize",         MenuAction::Customize},
                {"Settings",          MenuAction::Settings},
                {"Account & Recovery", MenuAction::Account},
                {"Quit",              MenuAction::Quit},
            };
            constexpr int kMenuCount =
                static_cast<int>(sizeof(items) / sizeof(items[0]));

            // 메뉴 순서는 표시용 배열 한 곳에서만 정한다. label 과 action 을 함께
            // 묶어 두면 항목을 삽입해도 아래 dispatch 가 숫자 index 와 어긋나지 않는다.
            // 버튼은 ranking 표시줄 위의 고정 영역에 들어가도록 압축 배치한다.
            const int bw = 300;
            const int bh = 36;
            const int bgap = 7;
            const int bx = (720 - bw) / 2;
            const int byStart = 190;
            // 항목을 추가하면 버튼 열이 아래 랭킹 표시줄(y=540)과 겹칠 수 있다.
            // 겹침을 런타임에 눈으로 발견하는 대신 컴파일 타임에 잡는다 —
            // items[] 에 항목을 넣으면 kMenuCount 가 자동으로 늘어나 이 검증에
            // 걸리므로, 높이/간격을 줄이거나 시작 y 를 올려야 컴파일이 된다.
            static_assert(byStart + kMenuCount * (bh + bgap) <= 540,
                          "menu buttons overlap the ranking line at y=540 - "
                          "shrink bh/bgap or raise byStart");

            // 키보드 네비게이션 (기존 동작 유지).
            if (platform_key_pressed(PKEY_DOWN)) menuIndex = (menuIndex + 1) % kMenuCount;
            if (platform_key_pressed(PKEY_UP))   menuIndex = (menuIndex + kMenuCount - 1) % kMenuCount;
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            int activated = -1;  // 이번 프레임 활성화된 항목(-1 = 없음)
            int botItemIndex = -1;

            for (int i = 0; i < kMenuCount; ++i)
            {
                const int by = byStart + i * (bh + bgap);
                const bool isBotItem = items[i].action == MenuAction::BotSelect;
                if (isBotItem) botItemIndex = i;
                const bool disabled = isBotItem && !botAvailable;
                // Disabled 항목은 버튼 그리되 클릭 반환 무시(+ 라벨 회색).
                if (disabled) {
                    draw_rect_rounded(bx, by, bw, bh, 0.25f, {25, 30, 45, 255});
                    const int tw = measure_text(items[i].label, 24);
                    draw_text(items[i].label, bx + (bw - tw) / 2, by + (bh - 24) / 2,
                              24, DISABLED);
                    continue;
                }
                bool clicked = gui_button_highlighted(bx, by, bw, bh, items[i].label,
                                                      (i == menuIndex), 24);
                if (clicked) activated = i;
            }

            // 키보드 Enter/Space 로도 현재 강조된 항목 활성화.
            if (platform_key_pressed(PKEY_ENTER) || platform_key_pressed(PKEY_SPACE)) {
                const bool disabled =
                    items[menuIndex].action == MenuAction::BotSelect && !botAvailable;
                if (!disabled) activated = menuIndex;
            }
```

**현재 소스 발췌 — `src/main.cpp`**

```cpp
            if (activated >= 0) {
                switch (items[activated].action) {
                case MenuAction::Single:
                    beginSingleRound();
                    break;
                case MenuAction::BotSelect:
                    // 봇 선택 화면으로. 실제 BotSingle 진입은 거기서 모델 로드 성공 후.
                    app = AppMode::BotSelect;
                    botSelectIndex = 0;
                    botSelectError.clear();
                    break;
                case MenuAction::Matchmaking:
                    queueHost = relayHost; queuePort = relayPort;
                    // Section K — meta 연동 시 토큰 전달. relay 가 --meta 로 띄워졌으면
                    // 토큰 없이는 verify 실패로 즉시 close 된다.
                    queueJoinStartFailed = false;
                    if (!session.QueueJoin(queueHost, queuePort, startDelay, inputDelay, authToken)) {
                        // 즉시 false = 큐 기동 거부 (이전 세션 스레드 정리 중 등).
                        // 예전엔 여기서 아무것도 안 해서 클릭이 씹힌 것처럼
                        // 보였다 — 같은 대기 화면으로 넘어가되 플래그를 세워
                        // 기존 Matchmaking Failed 카드를 재사용해 알려준다.
                        // [Q] 복귀 시 session.Close() 가 잔여 스레드를 정리하므로
                        // 재시도가 가능해진다.
                        queueJoinStartFailed = true;
                    }
                    netMode = true; queueMode = true; isHost = false;
                    app = AppMode::Net;
                    break;
                case MenuAction::CustomRoom:
                    roomRelayHost = relayHost; roomRelayPort = relayPort;
                    app = AppMode::RoomLobby;
                    roomStage = RoomLobbyStage::Choose;
                    roomCodeInput.clear();
                    roomErrorMsg.clear();
                    break;
                case MenuAction::Customize:
                    app = AppMode::Customize;
                    shopFetchTried = false;   // 진입마다 카탈로그 재요청
                    shopIndex = 0;
                    shopStatus.clear();
                    shopConfirmId.clear();
                    break;
                case MenuAction::Settings:
                    app = AppMode::Settings;
                    settingsIndex = 0;
                    break;
                case MenuAction::Account:
                    app = AppMode::Account;
                    accountScreen.confirmation.clear();
                    break;
                case MenuAction::Quit:
                    // 메뉴의 Quit. 예전에는 여기서 renderer/platform 만 내리고
                    // 바로 return 0 해서, 하단 정리 경로의 image_unload 와
                    // net_shutdown(WSACleanup) 이 통째로 생략됐다 — "같은 순서를
                    // 지킨다" 는 약속과 실제 동작이 달랐다. 이제 종료 플래그로
                    // 메인 루프만 빠져나가 파일 하단의 공통 정리 경로
                    // (image_unload → renderer_shutdown → platform_shutdown →
                    // net_shutdown)를 그대로 타게 한다.
                    quitRequested = true;
                    break;
                }
            }
```

Part 4 체크포인트의 `items[]`는 `"Single Play"`와 `"Quit"`만 담는다. 완성형은 기능이 늘어난 뒤 발견된 순서 불일치 위험을 없애기 위해 label과 action을 한 테이블로 묶는다. 배열은 표시 순서만 소유하고 switch는 의미를 소유하므로, 항목 이동이 다른 화면 진입으로 변하지 않는다.

코드 구조는 세 단계다.

1. **키보드 커서 이동** — `PKEY_DOWN`/`PKEY_UP` 엣지로 `menuIndex`를 수정한다. held로 처리하면 렌더 프레임마다 여러 칸씩 점프하므로 edge 입력을 쓰며, `% kMenuCount`로 양끝을 순환한다. 값의 범위를 벗어나면 안 되는 해상도 선택기처럼 선형 수치를 다루는 UI는 wrap 대신 clamp가 맞다.
2. **버튼 렌더 루프** — 각 `MenuItem::label`을 `gui_button_highlighted`로 그리며 키보드 커서 여부를 `(i == menuIndex)`로 전달한다. 봇 활성 조건도 위치가 아니라 `MenuAction::BotSelect`인지로 판정한다.
3. **입력 통합과 dispatch** — 마우스 클릭과 Enter/Space 엣지는 모두 `activated`에 모인다. 이후 `items[activated].action` switch가 앱 모드를 바꾼다.

마지막 `if (activated >= 0)` 분기가 한 곳에 모여 있어 "선택됐다" 는 사건을 마우스/키보드가 완전히 같은 경로로 처리한다. 같은 프레임에 둘 다 트리거되어도 `activated` 는 마지막으로 설정된 값으로 덮일 뿐 이중 실행되지 않는다.

레이아웃 상수 아래의 `static_assert` 는 §12.1 과 같은 태도의 컴파일 타임 판이다. 메뉴 항목을 하나 추가하면 버튼 열이 아래 랭킹 표시줄과 겹칠 수 있는데, 이런 겹침은 런타임에 눈으로 발견하면 이미 늦다. `items[]` 에 항목을 넣는 순간 `kMenuCount` 가 늘어 부등식이 깨지고 **컴파일이 거부**되므로, 레이아웃 불변식이 코드를 고치는 사람에게 강제로 전달된다.

dispatch 의 세부도 실패를 조용히 삼키지 않는 방향으로 정리돼 있다. `MenuAction::Matchmaking` 의 `session.QueueJoin` 이 즉시 false 를 돌려주는 경우(이전 세션 스레드가 아직 정리 중인 때 등)에 예전 코드는 아무것도 하지 않아 **클릭이 씹힌 것처럼** 보였다 — 지금은 `queueJoinStartFailed` 플래그를 세운 채 같은 대기 화면으로 넘어가, 거기서 실패 카드를 띄우고 `[Q]` 복귀로 재시도할 수 있게 한다. `MenuAction::Quit` 은 그 자리에서 종료하지 않고 `quitRequested` 플래그만 세워 루프를 빠져나간다 — 파일 하단의 공통 정리 경로 하나에 합류하기 위해서다(§12.1). 소스 주석이 적어 두었듯, 예전에는 여기서 곧바로 `return 0` 해서 `image_unload` 와 `net_shutdown` 이 이 경로에서만 생략되는 비대칭이 있었다.

`MenuAction::BotSelect`가 곧장 게임을 시작하지 않고 `AppMode::BotSelect`로 넘어가는 것은 로스터 구조 때문이다. 단일 `model/policy.onnx`를 바로 로드하던 구조에서 여러 모델을 스캔하는 구조로 바뀌었기 때문에, 모델 또는 휴리스틱을 고르는 화면이 명시적인 상태로 남는다.

### D.4 disabled 항목 처리

`botAvailable` 은 로스터가 비었을 때만 false 가 된다. 현재 로스터는 `assets/opponents.cfg`를 먼저 읽고, 사용 가능한 상대가 없으면 기본 휴리스틱 로스터를 사용한다(Part 9·15). 방어용 비활성 처리는 남아 있다. 이 경우 해당 버튼은 **gui 함수를 호출하지 않는다.** 대신 `draw_rect_rounded` 로 배경을 직접 그리고 라벨 색을 `DISABLED` 로 찍은 뒤 `continue` 한다.

`gui_button_highlighted`를 호출하지 않으므로 hover 색이 뜨지 않고 클릭 반환도 없다 — 마우스를 올려도 반응이 없는 "죽은 버튼"처럼 보인다. `continue`로 루프를 건너뛰므로 `clicked` 변수 자체가 존재하지 않아 실수로 `activated = i`가 될 수 없다. 키보드 쪽에서도 `items[menuIndex].action == MenuAction::BotSelect && !botAvailable`인지 검사한다. 항목 위치가 바뀌어도 Enter가 비활성 동작을 실행하지 않는 이중 가드다.

### D.5 이전 키보드-전용 구조와의 비교

리팩터 이전의 메뉴 루프는 개념적으로 다음 형태였다.

**예시(실제 저장소에는 없음)**

```cpp
if (platform_key_pressed(PKEY_DOWN)) menuIndex = (menuIndex + 1) % kMenuCount;
if (platform_key_pressed(PKEY_UP))   menuIndex = (menuIndex + kMenuCount - 1) % kMenuCount;
for (int i = 0; i < kMenuCount; ++i) {
    Color bg = (i == menuIndex) ? YELLOW : DARKGRAY;
    draw_rect_rounded(bx, by + i * (bh + bgap), bw, bh, 0.25f, bg);
    draw_text(items[i], /* ... */);
}
if (platform_key_pressed(PKEY_ENTER)) {
    // menuIndex 기반 분기
}
```

차이는 세 곳이다. (1) 렌더 호출이 `draw_rect_rounded` 에서 `gui_button_highlighted` 로 바뀌어 hover/press 상태가 추가됐다. (2) 선택 결과를 `menuIndex` 가 아닌 별도 지역 변수 `activated` 로 받아, `menuIndex` 와 무관한 위치의 마우스 클릭도 같은 경로로 처리한다. (3) disabled 항목이 루프 안의 분기로 올라와, "항상 같은 draw_rect + 조건부 Enter 가드" 에서 "disabled 면 gui 함수 호출 자체를 건너뛴다" 로 바뀌었다. 이 세 수정이 한 덩어리로 묶여야 키보드/마우스 공존이 자연스럽게 작동한다.

---

## 이 장에서 완성된 것

- `Game` 래퍼 — `SimGame` 을 소유하고 `gameOver`/`score` 를 참조 별칭으로 노출하며, `Draw`/`DrawBoardAt`/`DrawNextQueueMini`/`DrawGarbageBar` 로 상태를 픽셀로 바꾼다. CMake 의 `TETRIS_SIM_SOURCES` / `TETRIS_GAME_COMMON` 분리가 이 경계를 링크 단계에서 강제한다.
- `AccumulateInput()` / `ConsumeInput()` + `SECONDS_PER_TICK` 어큐뮬레이터로 입력 수집과 60 Hz 시뮬레이션을 분리했다. DAS 8틱 / ARR 3틱의 좌우 반복까지 포함.
- 하나의 `while (!quitRequested && !platform_should_close())` 안에서 `AppMode`로 화면을 분기하는 구조를 확정했다. 이 체크포인트는 `Menu`와 `Single`을 채우며, 새 화면은 같은 상태 전환 계약에 맞춰 추가한다.
- `main()` 진입부의 초기화 실패 처리 — `platform_should_close()` 확인과 `renderer_init` 의 bool 반환값 검사, 실패 시 `platform_fatal_error` 메시지박스와 획득 역순 정리(`renderer_shutdown` → `platform_shutdown`) 후 `return 1`(§12.1).
- Single 모드의 `GAME OVER` 팝업과 `[R]` 재시작(같은 시드로 `Game` 재생성) / `[Q]` 타이틀.
- `apply_fx` 람다로 렌더 이벤트 플래그의 소비·리셋을 단일화하고, shake 대상을 인자로 주입해 자기/상대 보드의 연출 규칙이 갈라질 수 없게 만들었다.
- 보드별 `ShakeState`와 `renderer_set_view_offset` 정수 오프셋으로 "가비지를 받은 쪽 보드만 흔들리고 UI는 고정"을 구현했다.
- `quitDialogOpen` + `tickPauseForDialog` — 루프 구조를 건드리지 않고 시간 공급만 끊는 일시정지, 그리고 우상단 X 버튼 전용 확인 모달.
- `core/replay.cpp` 의 `FrameInputs` 기록(F5/F6)과 `CMakeLists.txt` 의 `tetris` 타깃.

아직 없는 것: 소리(Part 5), 네트워크(Part 6), 봇(Part 9), 랭킹(Part 10), 설정 화면(Part 11).

## 수동 테스트

```bash
# Linux/macOS (SDL2 백엔드가 기본)
cmake -S . -B build -DTETRIS_USE_SDL2=ON
cmake --build build
./build/tetris
```

```powershell
# Windows (Win32 handmade 백엔드가 기본)
cmake -S . -B build -DTETRIS_USE_SDL2=OFF
cmake --build build --config Release
.\build\Release\tetris.exe
```

- 단일 구성 제너레이터(Makefiles/Ninja)에서는 `--config` 가 무시되고 산출물은 `build/tetris` 다. 두 플랫폼 경로를 섞어 쓰지 않는다.
- 이 Part의 중간 체크포인트는 `copy_assets`가 게임에 의존하므로 기본 전체 빌드로 자산을 준비한다. 현재 저장소는 반대로 게임이 자산 복사에 의존하도록 보강해 `--target tetris`에도 복사를 포함한다. 현재 구현은 [Part 13 §3.5](part13-structure-and-build-reference.md#35-copy_assets-커스텀-타깃)에서 비교한다.

기대 결과:

1. 720×640 창이 뜨고 `TETRIS` 타이틀과 메뉴 버튼이 보인다. 방향키로 커서가 움직이고 (노란 하이라이트), 마우스를 올리면 그 항목만 파란 hover 색으로 바뀐다 — 두 색이 동시에 다른 항목에 떠 있어야 정상이다.
2. `Single Play` 를 키보드 Enter 로도, 마우스 클릭으로도 진입할 수 있다.
3. 좌우 방향키를 짧게 톡 치면 한 칸, 꾹 누르면 약 133 ms 뒤부터 약 50 ms 간격으로 주르륵 이동한다. 좌우를 동시에 누르면 멈춘다.
4. 스페이스를 아무리 빠르게 연타해도 씹히지 않는다(엣지 누적). 아래 방향키를 누르고 있으면 초당 약 15칸 속도로 내려간다.
5. 메인 루프가 긴 정지에서 돌아온 뒤 플랫폼 dt가 0.1초 이하인지 확인한다. 로컬 게임의 진행량과 Net의 입력 따라잡기를 나누어 관찰한다. 한 프레임에 보이는 이동량은 중력·입력·모드에 따라 다르다.
6. 우측 패널에 SCORE / LEVEL + LINES / NEXT(3개)가 보이고, 고스트 블록 너머로 보드 격자가 비친다.
7. 톱아웃하면 `GAME OVER` 팝업 + `[R] Restart` / `[Q] Go to Title`. `R` 은 같은 피스 순서로 새 판을 시작하고, `Q` 는 메뉴로 돌아간다.
8. 게임 중 우상단 X 를 클릭하면 확인 모달이 뜨고 **블록이 그 자리에 멈춘다**. `N` 또는 "아니오" 로 닫으면 같은 지점에서 재개된다. **ESC 는 아무 반응이 없다** — 창도 닫히지 않고 모달도 뜨지 않는다.

결정론 검증은 디버그 UI 빌드에서 한다. `H` 키는 `TETRIS_ENABLE_DEBUG_UI` 가 켜진 빌드에서만 살아 있다(`CMakeLists.txt` 기본 OFF).

```bash
cmake -S . -B build-dbg -DTETRIS_USE_SDL2=ON -DTETRIS_ENABLE_DEBUG_UI=ON
cmake --build build-dbg
./build-dbg/tetris
```

기대 결과: 게임 중 `H` 를 누르면 stdout 에 `Hash single=0x... local=0x0 remote=0x0` 형태로 찍힌다. 같은 시드에서 같은 입력 시퀀스를 넣으면 렌더 FPS 와 무관하게 같은 `single` 값이 나온다 — 고정 틱이 실제로 프레임률을 분리했다는 증거다.

시뮬레이션 계층 자체의 회귀는 클라이언트를 띄우지 않고도 확인할 수 있다.

```bash
cmake -S . -B build-sim -DTETRIS_BUILD_GAME=OFF -DTETRIS_BUILD_TEST=ON
cmake --build build-sim --target sim_hash_dump
./build-sim/sim_hash_dump | diff - python/tests/_sim_hash_dump.txt && echo "결정론 OK"
```
