// See rollback_test.h. Its state lives in host memory, which a restore does not touch.

#include "netplay/rollback_test.h"

#include "netplay/game_hash.h"

#include "guest_memory.h"
#include "runtime_log.h"
#include "game_clock.h"
#include "graphics/aurora_host.h"
#include "save_state.h"

#include <xxhash.h>

#include <chrono>
#include <cstdlib>
#include <map>
#include <vector>

namespace rollback_test {
namespace {

enum class Phase { OFF, WAITING, RECORDING, REPLAYING };

struct Read {
    PADStatus statuses[PAD_CHANMAX];
    uint32_t rumble_ports;
    uint64_t rules;
    uint64_t main;
};

struct State {
    bool started = false;
    Phase phase = Phase::OFF;
    uint64_t frame = 0;       // frame boundaries seen (not rolled back)
    uint64_t start = 0, length = 0, every = 0;
    uint64_t phase_frames = 0;
    std::vector<Read> reads;
    size_t replayed = 0;
    size_t rules_bad = 0, main_bad = 0, first_bad = SIZE_MAX;
    unsigned runs = 0, passed = 0;
    double snapshot_ms = 0, restore_ms = 0;
    std::chrono::steady_clock::time_point restore_started;
};
State g;

void start() {
    g.started = true;
    const char* v = std::getenv("MP5_ROLLBACK_TEST");
    if (v == nullptr || *v == 0) return;
    char* end = nullptr;
    g.start = std::strtoull(v, &end, 10);
    if (*end == ',') g.length = std::strtoull(end + 1, &end, 10);
    if (*end == ',') g.every = std::strtoull(end + 1, &end, 10);
    if (g.length == 0) g.length = 60;
    g.phase = Phase::WAITING;
    runtime_log::info("rollback-test", "on: from frame %llu, %llu frames, every %llu",
                      (unsigned long long)g.start, (unsigned long long)g.length, (unsigned long long)g.every);
}

uint64_t main_hash() {
    return XXH3_64bits(guest_memory::host_pointer(guest_memory::CACHED_MAIN_MEMORY_BASE, guest_memory::MAIN_MEMORY_SIZE),
                       guest_memory::MAIN_MEMORY_SIZE);
}

void finish_run() {
    ++g.runs;
    const bool count_ok = g.replayed == g.reads.size();
    const bool ok = count_ok && g.rules_bad == 0 && g.main_bad == 0;
    g.passed += ok;
    runtime_log::info("rollback-test",
                      "run %u at frame %llu: %s - %zu input reads, replayed %zu; rules hash differs %zu, main memory "
                      "differs %zu (first at read %lld); snapshot %.1f ms, restore %.1f ms; %u of %u passed",
                      g.runs, (unsigned long long)g.frame, ok ? "PASS" : "FAIL", g.reads.size(), g.replayed,
                      g.rules_bad, g.main_bad, g.first_bad == SIZE_MAX ? -1LL : (long long)g.first_bad, g.snapshot_ms,
                      g.restore_ms, g.passed, g.runs);
    if (g.every != 0) {
        g.start = g.frame + g.every;
        g.phase = Phase::WAITING;
    } else {
        g.phase = Phase::OFF;
    }
}

}  // namespace

// Ring mode, below.
bool ring_mode();
void ring_boundary();
void ring_pad(PADStatus statuses[PAD_CHANMAX], uint32_t& rumble_ports);

void frame_boundary() {
    if (ring_mode()) {
        ring_boundary();
        return;
    }
    if (!g.started) start();
    if (g.phase == Phase::OFF) return;
    ++g.frame;
    if (g.phase == Phase::WAITING && g.frame >= g.start) {
        g.reads.clear();
        g.phase_frames = 0;
        g.phase = Phase::RECORDING;
        const auto t0 = std::chrono::steady_clock::now();
        save_state::snapshot_in_memory();
        // Back here twice: right after the snapshot (RECORDING), and after the restore (REPLAYING).
        if (g.phase == Phase::RECORDING) {
            g.snapshot_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        } else {
            g.restore_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g.restore_started).count();
        }
        return;
    }
    if (g.phase == Phase::RECORDING && ++g.phase_frames >= g.length) {
        g.phase = Phase::REPLAYING;
        g.phase_frames = 0;
        g.replayed = 0;
        g.rules_bad = g.main_bad = 0;
        g.first_bad = SIZE_MAX;
        g.restore_started = std::chrono::steady_clock::now();
        if (!save_state::restore_in_memory()) {
            runtime_log::warning("rollback-test", "no snapshot to restore");
            g.phase = Phase::OFF;
        }
        return;
    }
    if (g.phase == Phase::REPLAYING && ++g.phase_frames >= g.length) finish_run();
}

void on_pad(PADStatus statuses[PAD_CHANMAX], uint32_t& rumble_ports) {
    if (ring_mode()) {
        ring_pad(statuses, rumble_ports);
        return;
    }
    if (g.phase == Phase::RECORDING) {
        Read r{};
        for (int i = 0; i < PAD_CHANMAX; ++i) r.statuses[i] = statuses[i];
        r.rumble_ports = rumble_ports;
        r.rules = netplay::rules_hash();
        r.main = main_hash();
        g.reads.push_back(r);
    } else if (g.phase == Phase::REPLAYING) {
        if (g.replayed < g.reads.size()) {
            const Read& r = g.reads[g.replayed];
            for (int i = 0; i < PAD_CHANMAX; ++i) statuses[i] = r.statuses[i];
            rumble_ports = r.rumble_ports;
            const bool rules_ok = netplay::rules_hash() == r.rules;
            const bool main_ok = main_hash() == r.main;
            if (!rules_ok) ++g.rules_bad;
            if (!main_ok) ++g.main_bad;
            if ((!rules_ok || !main_ok) && g.first_bad == SIZE_MAX) g.first_bad = g.replayed;
        }
        ++g.replayed;
    }
}


// ---- Ring mode (MP5_ROLLBACK_RING=<depth>,<every>[,<start>]) ----
// Like online rollback: save every frame into the ring; every <every> frames go back <depth>
// frames and play them again with the inputs they had, checking each input read's hashes.
// All of this state is host memory, so a load does not roll it back.
struct RingTest {
    bool started = false, on = false;
    uint64_t depth = 8, every = 120, start = 300;
    uint64_t frame = 0;         // the game frame now (set back on a load)
    uint64_t replay_until = 0;  // replaying while frame < this
    uint64_t last_trigger = 0;
    bool silent = true;  // MP5_ROLLBACK_RING_LOUD=1: replays drawn and heard (step (a)/(b) behaviour)
    std::chrono::steady_clock::time_point replay_started;
    double replay_sum = 0, replay_max = 0;
    double hashing_ms = 0;  // the test's own hashing during a replay (not counted)
    bool just_loaded = false;
    // Branch test (MP5_ROLLBACK_RING_BRANCH=1): replay with DIFFERENT inputs (pass 1), go back
    // again and replay the same different inputs (pass 2): pass 2 must equal pass 1. A difference
    // means something the first, original pass changed outside the rollback ring leaked in.
    bool branch = false;
    int pass = 0;
    std::map<uint64_t, std::vector<Read>> branch_reads;
    std::map<uint64_t, std::vector<Read>> reads;  // inputs and hashes per frame
    size_t read_in_frame = 0;
    size_t bad = 0, extra = 0, checked = 0;
    unsigned runs = 0, passed = 0;
    double save_sum = 0, save_max = 0, load_sum = 0, load_max = 0;
    uint64_t saves = 0, loads = 0, pages_sum = 0, pages_max = 0, small_max = 0;
};
RingTest r;

bool ring_mode() {
    if (!r.started) {
        r.started = true;
        if (const char* v = std::getenv("MP5_ROLLBACK_RING"); v != nullptr && *v != 0) {
            char* end = nullptr;
            r.depth = std::strtoull(v, &end, 10);
            if (*end == ',') r.every = std::strtoull(end + 1, &end, 10);
            if (*end == ',') r.start = std::strtoull(end + 1, &end, 10);
            r.on = r.depth > 0 && r.every > r.depth;
            r.silent = std::getenv("MP5_ROLLBACK_RING_LOUD") == nullptr;
            r.branch = std::getenv("MP5_ROLLBACK_RING_BRANCH") != nullptr;
            save_state::rollback_set_capacity(r.depth + 4);
            runtime_log::info("rollback-ring", "on: back %llu frames every %llu, from frame %llu",
                              (unsigned long long)r.depth, (unsigned long long)r.every, (unsigned long long)r.start);
        }
    }
    return r.on;
}

void ring_report(bool ok) {
    runtime_log::info("rollback-ring",
                      "run %u at frame %llu: %s (%zu reads checked, %zu differ, %zu unexpected); %u of %u passed; "
                      "save avg %.0f us max %.0f us, pages avg %llu max %llu, stacks+modules max %llu KB; "
                      "load avg %.0f us max %.0f us; load+replay of %llu frames avg %.1f ms max %.1f ms%s",
                      r.runs, (unsigned long long)r.frame, ok ? "PASS" : "FAIL", r.checked, r.bad, r.extra, r.passed,
                      r.runs, r.save_sum / static_cast<double>(std::max<uint64_t>(r.saves, 1)), r.save_max,
                      (unsigned long long)(r.pages_sum / std::max<uint64_t>(r.saves, 1)),
                      (unsigned long long)r.pages_max, (unsigned long long)(r.small_max / 1024),
                      r.load_sum / static_cast<double>(std::max<uint64_t>(r.loads, 1)), r.load_max,
                      (unsigned long long)r.depth, r.replay_sum / static_cast<double>(std::max<uint64_t>(r.loads, 1)),
                      r.replay_max, r.silent ? " (silent)" : " (drawn)");
    r.replay_sum = r.replay_max = 0;
    r.save_sum = r.save_max = r.load_sum = r.load_max = 0;
    r.saves = r.loads = r.pages_sum = r.pages_max = r.small_max = 0;
}

void ring_boundary() {
    ++r.frame;
    r.read_in_frame = 0;
    if (r.replay_until != 0 && r.frame == r.replay_until && r.branch && r.pass == 1) {
        // Pass 1 done: back again for pass 2 with the same different inputs.
        r.pass = 2;
        r.frame = r.replay_until - r.depth;
        r.just_loaded = true;
        if (!save_state::rollback_load(r.frame)) {
            runtime_log::warning("rollback-ring", "branch: frame %llu not kept", (unsigned long long)r.frame);
            r.frame = r.replay_until;
            r.just_loaded = false;
            r.pass = 0;
        }
        return;  // not reached when the load worked
    }
    if (r.replay_until != 0 && r.frame == r.replay_until) {
        r.pass = 0;
        ++r.runs;
        aurora_host::set_resimulating(false);
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r.replay_started).count() -
            r.hashing_ms;
        r.replay_sum += ms;
        r.replay_max = std::max(r.replay_max, ms);
        const bool ok = r.bad == 0 && r.extra == 0;
        r.passed += ok;
        if (!ok || r.runs % 10 == 0) ring_report(ok);
        r.replay_until = 0;
    }
    const bool replaying = r.frame < r.replay_until;
    if (!replaying) r.reads[r.frame].clear();
    while (!r.reads.empty() && r.reads.begin()->first + 64 < r.frame) r.reads.erase(r.reads.begin());

    save_state::rollback_save(r.frame);
    const save_state::RollbackStats stats = save_state::rollback_stats();
    if (r.just_loaded) {  // a load landed here: play on from r.frame
        r.just_loaded = false;
        ++r.loads;
        r.load_sum += stats.last_load_us;
        r.load_max = std::max(r.load_max, stats.last_load_us);
        return;
    }
    ++r.saves;
    r.save_sum += stats.last_save_us;
    r.save_max = std::max(r.save_max, stats.last_save_us);
    r.pages_sum += stats.last_pages;
    r.pages_max = std::max<uint64_t>(r.pages_max, stats.last_pages);
    r.small_max = std::max<uint64_t>(r.small_max, stats.last_small_bytes);

    if (!replaying && r.frame > r.last_trigger && r.frame >= r.start && (r.frame - r.start) % r.every == 0) {
        r.last_trigger = r.frame;
        if (r.branch) {
            r.pass = 1;
            r.branch_reads.clear();
        }
        const uint64_t now = r.frame;
        r.replay_until = now;
        r.bad = r.extra = r.checked = 0;
        r.frame = now - r.depth;
        r.just_loaded = true;
        r.replay_started = std::chrono::steady_clock::now();
        r.hashing_ms = 0;
        if (r.silent) aurora_host::set_resimulating(true);
        if (!save_state::rollback_load(r.frame)) {
            aurora_host::set_resimulating(false);
            runtime_log::warning("rollback-ring", "frame %llu not kept", (unsigned long long)r.frame);
            r.frame = now;
            r.just_loaded = false;
            r.replay_until = 0;
        }
    }
}

void ring_pad(PADStatus statuses[PAD_CHANMAX], uint32_t& rumble_ports) {
    const auto hashing = std::chrono::steady_clock::now();
    Read now{};
    now.rules = netplay::rules_hash();
    now.main = main_hash();
    r.hashing_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - hashing).count();
    std::vector<Read>& frame_reads = r.reads[r.frame];
    if (r.frame < r.replay_until && r.branch) {
        // Different inputs, the same in both passes: player 1 presses A every 5th frame and
        // pushes the stick around, on top of what was really pressed.
        PADStatus y[PAD_CHANMAX]{};
        if (r.read_in_frame < frame_reads.size()) {
            for (int i = 0; i < PAD_CHANMAX; ++i) y[i] = frame_reads[r.read_in_frame].statuses[i];
        } else {
            for (int i = 0; i < PAD_CHANMAX; ++i) y[i] = statuses[i];
        }
        if (r.frame % 5 == 0) y[0].button ^= PAD_BUTTON_A;
        y[0].stickX = static_cast<s8>((r.frame % 7) * 15 - 45);
        y[0].stickY = static_cast<s8>((r.frame % 3) * 30 - 30);
        for (int i = 0; i < PAD_CHANMAX; ++i) statuses[i] = y[i];
        std::vector<Read>& mine = r.branch_reads[r.frame];
        if (r.pass == 1) {
            mine.push_back(now);
        } else if (r.read_in_frame < mine.size()) {
            ++r.checked;
            const Read& was = mine[r.read_in_frame];
            if (was.rules != now.rules || was.main != now.main) {
                if (r.bad < 3) {
                    runtime_log::info("rollback-ring", "branch: frame %llu read %zu differs between passes (rules %s, main %s)",
                                      (unsigned long long)r.frame, r.read_in_frame,
                                      was.rules == now.rules ? "same" : "DIFF", was.main == now.main ? "same" : "DIFF");
                }
                ++r.bad;
            }
        } else {
            ++r.extra;
        }
        ++r.read_in_frame;
        return;
    }
    if (r.frame < r.replay_until) {
        if (r.read_in_frame < frame_reads.size()) {
            const Read& was = frame_reads[r.read_in_frame];
            for (int i = 0; i < PAD_CHANMAX; ++i) statuses[i] = was.statuses[i];
            rumble_ports = was.rumble_ports;
            ++r.checked;
            if (was.rules != now.rules || was.main != now.main) {
                if (r.bad < 3) {
                    runtime_log::info("rollback-ring", "frame %llu read %zu differs (rules %s, main %s)",
                                      (unsigned long long)r.frame, r.read_in_frame,
                                      was.rules == now.rules ? "same" : "DIFF", was.main == now.main ? "same" : "DIFF");
                }
                ++r.bad;
            }
        } else {
            ++r.extra;
        }
    } else {
        for (int i = 0; i < PAD_CHANMAX; ++i) now.statuses[i] = statuses[i];
        now.rumble_ports = rumble_ports;
        frame_reads.push_back(now);
    }
    ++r.read_in_frame;
}


}  // namespace rollback_test
