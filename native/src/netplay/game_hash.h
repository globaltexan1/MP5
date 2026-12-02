// The hash online play compares to find a desync (docs/NETPLAY_PLAN.md).
//
// It covers the game's fixed data (main.dol's .data/.bss/.sbss, low memory included: the players,
// coins, stars, turns, the board, the random seed...) but not what only says how the game is
// drawn, which differs between a 16:9 and a 4:3 player without changing the game: the draw lists,
// model and sprite display data, the board HUD's positions, board-space lights and counts, polygon
// counters (measured 2026-12-01: those are all that differ in 20,000 frames of 16:9 vs 4:3 in the
// fixed data). The heap (dynamic, a few display bytes differ there too) is not covered.
#pragma once

#include <cstdint>

namespace netplay {

uint64_t rules_hash();

}  // namespace netplay
