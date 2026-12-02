// See frame_interpolation.h.

#include "graphics/frame_interpolation.h"

#include "game_clock.h"
#include "runtime_log.h"

#include <aurora/aurora.h>
#include <aurora/gfx.h>

#include <algorithm>
#include <cstdlib>
#include <chrono>

namespace frame_interpolation {
namespace {

using Clock = std::chrono::steady_clock;

// A video field of an NTSC GameCube. MP5 draws a frame every field (60 a second); some scenes
// every second field. (The 33 ms of Harvest Moon, which draws every second field, held MP5's
// frames apart by 33 ms and slowed the whole game to about 35 frames a second.)
constexpr auto FIELD_TIME = std::chrono::nanoseconds(1'000'000'000LL * 1001 / 60000);
constexpr auto NORMAL_GAME_FRAME_TIME = FIELD_TIME;
// Frames further apart than this (loading, a pause) start the schedule over.
constexpr auto LONGEST_GAME_FRAME_TIME = std::chrono::milliseconds(100);
// A frame that took longer than this many frame times did not keep up: aurora shows it
// without frames in between, and makes fewer of them if that keeps happening.
constexpr double LATE_FRAME = 1.5;
// The most a draw moves in one frame of the game and still is drawn part of the way in the frames
// in between, in the game's units (a tile of the farm is 1): ten times a run, enough for the
// player_speed mod's fastest. Two shadows or two fences farther apart than this are never taken
// for one thing that moved: the shadows are drawn from the light's camera, so far away that
// aurora's own limit (a part of the distance from the camera) let a character's shadow pair up
// with another's, and a shadow flashed for one frame halfway between them.
constexpr float MAXIMUM_MOVE_PER_GAME_FRAME = 2.f;
// How often the log tells how the frames went.
constexpr auto REPORT_INTERVAL = std::chrono::seconds(30);

unsigned g_frame_rate = GAME_FRAME_RATE;
Clock::time_point g_last_frame;
Clock::duration g_game_frame_time = NORMAL_GAME_FRAME_TIME;  // smoothed over a few frames
Clock::time_point g_next_due;                                // when the next frame is due
Clock::time_point g_last_report = Clock::now();
unsigned g_late_frames = 0;
unsigned g_game_frames = 0;  // frames of the game since the last report
Clock::duration g_last_wait{};  // how long the last frame waited for aurora to show its group

uint64_t nanoseconds_of(Clock::time_point time) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());
}

void report_now_and_then(Clock::time_point now) {
    // MP5_REPORT_SECONDS: how often (tools/native_bench.py uses 5).
    static const auto interval = [] {
        const char* seconds = std::getenv("MP5_REPORT_SECONDS");
        return seconds ? std::chrono::duration_cast<Clock::duration>(std::chrono::seconds(std::atoi(seconds)))
                       : std::chrono::duration_cast<Clock::duration>(REPORT_INTERVAL);
    }();
    if (now - g_last_report < interval) {
        return;
    }
    const double game_fps = g_game_frames / std::chrono::duration<double>(now - g_last_report).count();
    g_game_frames = 0;
    g_last_report = now;
    AuroraPresentTiming timing{};
    aurora_get_present_timing(&timing);
    if (!is_on()) {
        runtime_log::info("graphics", "%.1f frames a second shown (%.1f ms apart, the slowest 5%% %.1f ms), game %.1f",
                          timing.framesPerSecond, timing.averageFrameTimeMs, timing.p95FrameTimeMs, game_fps);
        return;
    }
    AuroraFrameInterpolationDiagnostics diagnostics{};
    aurora_get_frame_interpolation_diagnostics(&diagnostics);
    runtime_log::info("graphics",
                      "%.1f frames a second shown (%.1f ms apart, the slowest 5%% %.1f ms), game %.1f; last frame: %u of %u "
                      "draws matched, %u frames in between; %llu frames without them for too few matches, %u late",
                      timing.framesPerSecond, timing.averageFrameTimeMs, timing.p95FrameTimeMs, game_fps, diagnostics.matches,
                      diagnostics.candidates, diagnostics.activeSamples,
                      static_cast<unsigned long long>(diagnostics.framesLowMatch), g_late_frames);
    g_late_frames = 0;
}

}  // namespace

void configure(unsigned frame_rate) {
    g_frame_rate = frame_rate >= MAXIMUM_FRAME_RATE    ? MAXIMUM_FRAME_RATE
                   : frame_rate >= 2 * GAME_FRAME_RATE ? 2 * GAME_FRAME_RATE
                                                       : GAME_FRAME_RATE;
}

void apply_to_aurora() {
    if (!is_on()) {
        return;
    }
    // aurora's rates are for a game at 60, which MP5 is.
    aurora_set_frame_interpolation_fps(g_frame_rate);
    runtime_log::info("graphics", "%u frames a second: %u made between each two of the game", g_frame_rate,
                      g_frame_rate / GAME_FRAME_RATE - 1);
    if (!aurora_display_shows_interpolation()) {
        runtime_log::warning("graphics", "the screen refreshes too slowly to show the frames in between");
    }
}

void set_frame_rate(unsigned frame_rate) {
    const bool was_on = is_on();
    configure(frame_rate);
    if (is_on()) {
        apply_to_aurora();
    } else if (was_on) {
        // No frames in between, and each frame shown as soon as it comes.
        aurora_set_frame_interpolation_fps(0);
        aurora_set_present_schedule(0, 0);
        runtime_log::info("graphics", "the game's own frame rate: none made in between");
    }
    g_last_frame = Clock::time_point{};  // the schedule starts over with the next frame
}

// Not with the virtual clock (online play) for now: its pacing and the in-between frames' schedule
// run at the same rate but out of step, and every third game frame waited two fields (measured
// 2026-12-01: 20 of 60 frames 31 ms at 240; at 60 shown, every frame 17 ms). Online shows the
// game's 60 frames evenly until the two share one timeline.
bool is_on() { return g_frame_rate > GAME_FRAME_RATE && !game_clock::is_virtual(); }

unsigned frame_rate() { return g_frame_rate; }

void schedule_frame() {
    const Clock::time_point now = Clock::now();
    ++g_game_frames;
    if (!is_on()) {
        report_now_and_then(now);
        return;
    }
    if (game_clock::speed_percent() != game_clock::NORMAL_SPEED_PERCENT) {
        // The turbo: the game makes its frames faster than the schedule would show them, and the
        // schedule would hold it back to its own pace (aurora shows the frames of a group at their
        // times before it takes the next frame). Show each frame as it comes, with none in
        // between, and start the schedule over when the turbo ends.
        g_last_frame = Clock::time_point{};
        aurora_report_producer_paced(false);
        aurora_set_present_schedule(0, 0);
        report_now_and_then(now);
        return;
    }
    const Clock::duration since_last = now - g_last_frame;
    g_last_frame = now;
    if (since_last > LONGEST_GAME_FRAME_TIME) {
        // A long wait: no movement to fill in. Show this frame now and start the schedule over.
        g_next_due = now + g_game_frame_time;
        aurora_report_producer_paced(false);
        aurora_set_present_schedule(0, 0);
        return;
    }
    // The game's frame time in whole fields (1 or 2, at most 4), from the time the game itself took:
    // the wait for aurora to show the last group is left out. Otherwise a group that took longer
    // than a field to show made the game's frame look two fields long, the next group was spread
    // over two fields, and the game was held to 30 frames a second for good. Now a slow group
    // counts as late, and aurora makes fewer frames in between instead.
    const Clock::duration own_time = since_last > g_last_wait ? since_last - g_last_wait : Clock::duration{};
    const auto fields = std::clamp<long long>((own_time + FIELD_TIME / 2) / FIELD_TIME, 1, 4);
    g_game_frame_time = FIELD_TIME * fields;
    const bool kept_up = since_last <= g_game_frame_time * LATE_FRAME;
    if (!kept_up) {
        ++g_late_frames;
    }
    aurora_report_producer_paced(kept_up);
    // The frames go out on one grid, a game frame apart: this frame's group starts where the
    // last one ended, or now if the game fell behind it. The frames in between come first,
    // and the game's own frame last, one frame in between before the next group.
    const Clock::time_point due = std::max(g_next_due, now);
    g_next_due = due + g_game_frame_time;
    aurora_set_present_schedule(
        nanoseconds_of(due),
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(g_game_frame_time).count()));
    report_now_and_then(now);
}

void note_wait(std::chrono::nanoseconds waited) { g_last_wait = waited; }

std::chrono::nanoseconds last_wait() { return std::chrono::duration_cast<std::chrono::nanoseconds>(g_last_wait); }

}  // namespace frame_interpolation
