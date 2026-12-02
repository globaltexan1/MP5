// Rollback self-test (MP5_ROLLBACK_TEST=<start frame>,<frames>[,<every>]): at a frame boundary keep
// the whole state in memory, play <frames> frames recording the inputs and a hash per input read,
// then put the state back and play the same frames again with the recorded inputs. Every hash
// must match; the result is logged ("rollback-test"). Repeats every <every> frames if given.
// Proves that a restore brings back everything the game logic depends on (step (a) of rollback).
#pragma once

#include <dolphin/pad.h>

#include <cstdint>

namespace rollback_test {
// Once per frame, between frames (aurora_host present_frame, after save_state::run_pending).
void frame_boundary();
// At each PADRead, after the frame's inputs are known (pad_natives).
void on_pad(PADStatus statuses[PAD_CHANMAX], uint32_t& rumble_ports);
}  // namespace rollback_test
