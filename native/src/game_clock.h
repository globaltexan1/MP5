// The game's clock: how fast the console's time runs for the game. The time base (and so
// the video retraces, the alarms, the audio DMA and the game's own clock of the day) follows
// the PC's clock at the chosen speed: 100% is the console's, 300% three times as fast.
//
// El reloj del juego: qué tan rápido corre el tiempo de la consola para el juego. La base
// de tiempo (y con ella los retrazos de video, las alarmas, el DMA de audio y el reloj del
// día del juego) sigue al reloj de la PC a la velocidad elegida.
//
// The speed is always the console's, except while the turbo key is held (aurora_host.h
// polls it once a frame). Everything the game does is counted
// in time-base ticks, so the whole game goes faster together.
#pragma once

#include <chrono>
#include <cstdint>

namespace game_clock {

inline constexpr unsigned NORMAL_SPEED_PERCENT = 100;
inline constexpr unsigned TURBO_SPEED_PERCENT = 300;

// Time-base ticks (40.5 MHz) since the runtime started, at the speeds it has run at.
uint64_t elapsed_ticks();

// How long, on the PC's clock, `ticks` time-base ticks take at the current speed.
std::chrono::nanoseconds real_duration(uint64_t ticks);

// How fast the turbo runs the game (the PC Settings menu's fast-forward speed), in percent.
void set_turbo_speed(unsigned percent);

// The turbo key is held, or no longer.
void set_turbo(bool held);

// Stops the game's time, and lets it go on from where it stopped: while the launcher is over the
// game on Android (launcher_overlay.h), the game is where it was when it comes back.
void stop();
void go_on();
// The speed now: the turbo's while it is held, otherwise the console's.
unsigned speed_percent();

// ---- Virtual clock (MP5_VIRTUAL_CLOCK=1; the base for online play, docs/NETPLAY_PLAN.md) ----
// The ticks move only with the game's own progress, so two PCs given the same inputs see the
// same times: a little for each thing the game does that could notice time (spend), and the
// rest of the way to the next device event when the game is idle (idle). The PC's clock only
// paces the idle waits (60 fields a second at 100%), never decides what the game sees.
bool is_virtual();
// Rollback: frames the game already lived are being played again (with corrected inputs). While
// on: idle waits are zero (the frames run as fast as the PC can), the PC's pacing anchor is kept
// across the state load (the replayed ticks are owed already), and nothing is shown or heard
// (aurora_host present_frame, audio_output play).
void set_resimulating(bool on);
bool resimulating();
// Switches the virtual clock on (an online session), before the game boots.
void use_virtual();
// The game did some work (read the time base, let interrupts in): its time moves by `ticks`.
void spend(uint64_t ticks);
// The game is idle until `ticks` from now: with the virtual clock, the time moves there at once
// and the result is how long the PC should wait first (zero when running late); otherwise only
// how long those ticks take on the PC's clock.
std::chrono::nanoseconds idle(uint64_t ticks);
// Online time sync: the game's pace is held back by `wait` for good (not caught up later), so a
// PC that runs ahead of the other player falls back to them gently. Virtual clock only.
void hold_back(std::chrono::nanoseconds wait);
// The other way: a PC behind the other player owes `time` and runs that much sooner (a little
// each frame, so it catches up without a visible burst). Virtual clock only.
void catch_up(std::chrono::nanoseconds time);
// Tests: the waits idle() asked for since the last call (MP5_FRAME_LOG).
std::chrono::nanoseconds take_idle_wait();

}  // namespace game_clock
