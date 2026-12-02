// Input recording, replay and per-frame memory hashes: the test tools that prove the game is
// deterministic (docs/NETPLAY_PLAN.md, milestones 1-2). A "frame" is one PADRead of the game's
// (HuPadRead, once per frame in main.c).
//
// Environment (all optional, for tests; tools/determinism_check.py sets them):
//   MP5_INPUT_RECORD=<file>    writes each frame's four controller statuses (as the game got them)
//   MP5_INPUT_REPLAY=<file>    gives the game those statuses instead of the controllers'; after the
//                              end of the file, nothing pressed
//   MP5_HASH_LOG=<file>        one line per frame: frame, time base, hash of main memory
//   MP5_DUMP_FRAME=<n>         at frame n, writes main memory to MP5_DUMP_FILE (default
//                              <hash log>.frame<n>.bin)
//   MP5_EXIT_AFTER_FRAMES=<n>  quits after frame n
#pragma once

#include <cstdint>
#include <dolphin/pad.h>

namespace replay {

// In PADRead, once the four statuses are final: records, replaces (replay), hashes, dumps, quits.
void process_frame(PADStatus statuses[PAD_CHANMAX], uint32_t& rumble_ports);

// Frames seen so far.
uint64_t frame();

}  // namespace replay
