// See game_clock.h.

#include "game_clock.h"
#include "save_state.h"

#include <algorithm>
#include <cstdlib>

namespace game_clock {
namespace {

using Clock = std::chrono::steady_clock;

// The clock is read and changed on the game's thread only.
struct State {
    Clock::time_point speed_changed_at = Clock::now();
    uint64_t ticks_when_speed_changed = 0;
    bool turbo = false;
    bool stopped = false;
    // Virtual clock (game_clock.h): the ticks are counted from the game's own progress, and
    // the PC's clock only paces them: virtual tick `anchor_ticks` is due at `anchor_real`.
    bool is_virtual = false;
    uint64_t virtual_ticks = 0;
    uint64_t anchor_ticks = 0;
    Clock::time_point anchor_real = Clock::now();
};
State g_clock = [] {
    State s;
    const char* v = std::getenv("MP5_VIRTUAL_CLOCK");
    s.is_virtual = v != nullptr && v[0] == '1';
    return s;
}();

// The virtual clock is so far behind the PC's that catching up would mean running flat out:
// after a long load or a stall, pacing starts again from now instead.
constexpr auto MAXIMUM_LAG = std::chrono::milliseconds(100);

void reanchor() {
    g_clock.anchor_ticks = g_clock.virtual_ticks;
    g_clock.anchor_real = Clock::now();
}

// 40.5 time-base ticks per microsecond: nanoseconds * 81 / 2000, at 100%.
constexpr uint64_t TICKS_PER_2000_NANOSECONDS = 81;

void change_speed(bool turbo) {
    if (g_clock.is_virtual) {
        g_clock.turbo = turbo;
        reanchor();
        return;
    }
    const unsigned before = speed_percent();
    const uint64_t now_ticks = elapsed_ticks();
    g_clock.turbo = turbo;
    if (speed_percent() != before) {
        // The ticks so far stay as counted; from now on they count at the new speed.
        g_clock.ticks_when_speed_changed = now_ticks;
        g_clock.speed_changed_at = Clock::now();
    }
}

}  // namespace

unsigned g_turbo_percent = TURBO_SPEED_PERCENT;

unsigned speed_percent() {
    return g_clock.turbo ? g_turbo_percent : NORMAL_SPEED_PERCENT;
}

void set_turbo_speed(unsigned percent) {
    const bool was = g_clock.turbo;
    change_speed(false);
    g_turbo_percent = percent < NORMAL_SPEED_PERCENT ? NORMAL_SPEED_PERCENT : percent;
    change_speed(was);
}

uint64_t elapsed_ticks() {
    if (g_clock.is_virtual) {
        return g_clock.virtual_ticks;
    }
    if (g_clock.stopped) {
        return g_clock.ticks_when_speed_changed;
    }
    const auto since_change =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - g_clock.speed_changed_at);
    const auto nanoseconds = static_cast<uint64_t>(since_change.count());
    return g_clock.ticks_when_speed_changed +
           nanoseconds * TICKS_PER_2000_NANOSECONDS * speed_percent() / (2000u * NORMAL_SPEED_PERCENT);
}

std::chrono::nanoseconds real_duration(uint64_t ticks) {
    return std::chrono::nanoseconds(ticks * 2000u * NORMAL_SPEED_PERCENT /
                                    (TICKS_PER_2000_NANOSECONDS * speed_percent()));
}

void set_turbo(bool held) {
    if (held != g_clock.turbo) change_speed(held);
}

bool is_virtual() { return g_clock.is_virtual; }

namespace {
bool g_resimulating = false;
}  // namespace
void set_resimulating(bool on) { g_resimulating = on; }
bool resimulating() { return g_resimulating; }

void use_virtual() {
    g_clock.virtual_ticks = elapsed_ticks();
    g_clock.is_virtual = true;
    reanchor();
}

void spend(uint64_t ticks) {
    if (g_clock.is_virtual) g_clock.virtual_ticks += ticks;
}

std::chrono::nanoseconds g_idle_wait{};  // virtual clock: the PC waits asked for since the last take


std::chrono::nanoseconds idle(uint64_t ticks) {
    if (!g_clock.is_virtual) {
        return real_duration(ticks);
    }
    g_clock.virtual_ticks += ticks;
    if (g_resimulating) return std::chrono::nanoseconds::zero();
    const auto due = g_clock.anchor_real + real_duration(g_clock.virtual_ticks - g_clock.anchor_ticks);
    const auto now = Clock::now();
    if (now - due > MAXIMUM_LAG) {
        reanchor();
        return std::chrono::nanoseconds::zero();
    }
    const auto wait = std::chrono::duration_cast<std::chrono::nanoseconds>(due - now);
    g_idle_wait += wait;
    return wait;
}

void hold_back(std::chrono::nanoseconds wait) {
    if (g_clock.is_virtual && wait.count() > 0) {
        g_clock.anchor_real += std::chrono::duration_cast<Clock::duration>(wait);
    }
}

void catch_up(std::chrono::nanoseconds time) {
    if (g_clock.is_virtual && time.count() > 0) {
        g_clock.anchor_real -= std::chrono::duration_cast<Clock::duration>(time);
    }
}

std::chrono::nanoseconds take_idle_wait() {
    const auto w = g_idle_wait;
    g_idle_wait = {};
    return w;
}

void stop() {
    if (g_clock.is_virtual) {
        g_clock.stopped = true;
        return;
    }
    if (!g_clock.stopped) {
        g_clock.ticks_when_speed_changed = elapsed_ticks();
        g_clock.stopped = true;
    }
}

void go_on() {
    if (g_clock.is_virtual) {
        g_clock.stopped = false;
        reanchor();  // the time in the menu is not owed to the game
        return;
    }
    if (g_clock.stopped) {
        g_clock.stopped = false;
        g_clock.speed_changed_at = Clock::now();  // the ticks count on from where they stopped
    }
}

// The game's time is its ticks: after a load the clock goes on from the saved count (every timer
// of the devices is in ticks of this clock).
SAVE_STATE_MODULE(game_clock,
                  [](save_state::Writer& w) {
                      const uint64_t ticks = elapsed_ticks();
                      w.value(ticks);
                  },
                  [](save_state::Reader& r) {
                      uint64_t ticks = 0;
                      r.value(ticks);
                      g_clock.ticks_when_speed_changed = ticks;
                      g_clock.speed_changed_at = Clock::now();
                      g_clock.virtual_ticks = ticks;
                      // A rollback keeps the PC's pacing: the anchor still says when each tick
                      // is due, and the replayed ticks are simply late (they run without waits).
                      if (!g_resimulating) reanchor();
                  });

}  // namespace game_clock
