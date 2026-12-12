// src/game.cpp — 기성 프레임워크 래퍼 → Handmade 렌더러 래퍼
//
// 학습 포인트:
//   이 파일이 하는 일 = 기성 라이브러리가 해 주던 사각형·텍스트 그리기를
//   자체 렌더러 호출로 옮긴 것.
//   draw_rect(x, y, w, h, color) → renderer.cpp 의 GL 배처 → GPU 가 그린다

#include "game.h"
#include "colors.h"
#include "presentation.h"
#include "../renderer/renderer.h"
#include <utility>   // std::exchange
#include <climits>   // INT_MAX

namespace {
AudioHandle sharedMusic = 0;
int sharedMusicUsers = 0;
bool g_ghostEnabled = true;   // 고스트 피스 표시 (설정 화면이 구동)
}

void game_set_ghost_enabled(bool on) { g_ghostEnabled = on; }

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

Game::~Game()
{
    if (musicUser) {
        if (sharedMusicUsers > 0) --sharedMusicUsers;
        if (sharedMusicUsers == 0 && sharedMusic != 0) {
            audio_stop_music();
            audio_unload_sound(sharedMusic);
            sharedMusic = 0;
        }
        musicUser = false;
    }
    audio_unload_sound(sndRotate);
    audio_unload_sound(sndClear);
    audio_unload_sound(sndDrop);
    audio_unload_sound(sndGarbage);
    if (audioAcquired) {
        audio_shutdown();  // 참조 카운팅: 마지막 Game 소멸 시만 실제 해제
        audioAcquired = false;
    }
}

void Game::SubmitInput(uint8_t inputMask)
{
    sim.SubmitInput(inputMask);
    ConsumeSoundEvents();
}

void Game::Tick()
{
    sim.Tick();
    ConsumeSoundEvents();
}

void Game::MoveBlockDown()
{
    sim.MoveBlockDown();
    ConsumeSoundEvents();
}

void Game::ConsumeSoundEvents()
{
    // Detach every pending request before calling the presentation backend.
    // A bool coalesces same-kind occurrences within one simulation call.
    const bool rotate = std::exchange(sim.rotateSoundEvent, false);
    const bool drop = std::exchange(sim.dropSoundEvent, false);
    const bool clear = std::exchange(sim.clearSoundEvent, false);
    const bool garbage = std::exchange(sim.garbageSoundEvent, false);
    if (rotate) audio_play_sound(sndRotate);
    // Choose a fallback at playback time; each handle keeps unique ownership.
    if (drop) audio_play_sound(sndDrop ? sndDrop : sndRotate);
    if (clear) audio_play_sound(sndClear);
    if (garbage) audio_play_sound(sndGarbage ? sndGarbage : sndClear);
}

unsigned long long Game::ComputeStateHash() const
{
    return static_cast<unsigned long long>(sim.StateHash());
}

// ─── 내부 렌더링 ──────────────────────────────────────────────────────────────

void Game::DrawGrid(int offsetX, int offsetY, int cellSize) const
{
    const auto& g = sim.Grid();
    for (int row = 0; row < SimGrid::kRows; row++)
    {
        for (int col = 0; col < SimGrid::kCols; col++)
        {
            int v = g[row][col];
            draw_rect(
                col * cellSize + offsetX,
                row * cellSize + offsetY,
                cellSize - 1, cellSize - 1,
                cellColors[v]);
        }
    }
}

void Game::DrawBlock(const SimBlock& block, int offsetX, int offsetY, int cellSize) const
{
    std::vector<Position> tiles = block.GetCellPositions();
    for (const Position& p : tiles)
    {
        draw_rect(
            p.column * cellSize + offsetX,
            p.row    * cellSize + offsetY,
            cellSize - 1, cellSize - 1,
            cellColors[block.id]);
    }
}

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

void Game::DrawNextAt(int offsetX, int offsetY)
{
    const SimBlock& next = sim.NextBlock();
    switch (next.id)
    {
    case 3: DrawBlock(next, offsetX - 15, offsetY - 10); break;
    case 4: DrawBlock(next, offsetX - 15, offsetY + 10); break;
    default: DrawBlock(next, offsetX, offsetY); break;
    }
}

void Game::DrawNextMini(int offsetX, int offsetY, int cellSize)
{
    DrawBlockMini(sim.NextBlock(), offsetX, offsetY, cellSize);
}

void Game::DrawNextQueueMini(int offsetX, int offsetY, int cellSize,
                             int maxCount, int ySpacing)
{
    const auto& queue = sim.NextBlocks();
    int count = static_cast<int>(queue.size());
    if (count > maxCount) count = maxCount;
    for (int i = 0; i < count; ++i)
    {
        DrawBlockMini(queue[i], offsetX, offsetY + i * ySpacing, cellSize);
    }
}

void Game::DrawBlockMini(const SimBlock& block, int offsetX, int offsetY, int cellSize) const
{
    // SimBlock::GetCellPositions 는 로컬 셀에 row/column 오프셋을 더한 위치를 반환.
    // cellSize 를 파라미터로 받아 축소 그리기. DrawBlock 과 달리 색상 팔레트를
    // 직접 인덱싱하고 전체 크기를 조절한다.
    std::vector<Position> tiles = block.GetCellPositions();
    // 블록을 bounding box 기준으로 정규화 — next 의 row/column 가 스폰 위치 기준이라
    // 그대로 그리면 오른쪽 하단으로 치우침. min row/col 를 빼서 (0,0) 에서 시작하게.
    int minRow = INT_MAX, minCol = INT_MAX;
    for (const auto& p : tiles) {
        if (p.row    < minRow) minRow = p.row;
        if (p.column < minCol) minCol = p.column;
    }
    for (const auto& p : tiles)
    {
        draw_rect(
            (p.column - minCol) * cellSize + offsetX,
            (p.row    - minRow) * cellSize + offsetY,
            cellSize - 1, cellSize - 1,
            cellColors[block.id]);
    }
}
