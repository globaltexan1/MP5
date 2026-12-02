// See replay.h.

#include "netplay/replay.h"

#include "netplay/game_hash.h"
#include "netplay/netplay.h"
#include "game_clock.h"

#include "cpu_registers.h"
#include "game_clock.h"
#include "graphics/frame_interpolation.h"
#include "guest_memory.h"
#include "runtime_log.h"

#include <xxhash.h>

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

namespace replay {
namespace {

struct Record {
    PADStatus statuses[PAD_CHANMAX];
    uint32_t rumble_ports;
};

struct State {
    bool started = false;
    uint64_t frame = 0;
    std::FILE* record = nullptr;
    std::FILE* replay = nullptr;
    bool replay_ended = false;
    std::FILE* hashes = nullptr;
    std::FILE* page_hashes = nullptr;  // MP5_PAGE_HASH_LOG: per frame, a hash of each 4 KiB of fixed data
    std::string hash_path;
    std::vector<uint64_t> dump_frames;  // MP5_DUMP_FRAME=n[,n...]
    std::string dump_path;
    uint64_t exit_after = UINT64_MAX;
};
State g;

uint64_t env_number(const char* name, uint64_t fallback) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != 0 ? std::strtoull(v, nullptr, 10) : fallback;
}

std::FILE* open_env_file(const char* name, const char* mode, std::string* path_out = nullptr) {
    const char* path = std::getenv(name);
    if (path == nullptr || *path == 0) return nullptr;
    std::FILE* f = std::fopen(path, mode);
    if (f == nullptr) {
        runtime_log::warning("replay", "%s: cannot open %s", name, path);
    } else {
        runtime_log::info("replay", "%s: %s", name, path);
        if (path_out != nullptr) *path_out = path;
    }
    return f;
}

void start() {
    g.started = true;
    g.record = open_env_file("MP5_INPUT_RECORD", "wb");
    g.replay = open_env_file("MP5_INPUT_REPLAY", "rb");
    g.hashes = open_env_file("MP5_HASH_LOG", "w", &g.hash_path);
    g.page_hashes = open_env_file("MP5_PAGE_HASH_LOG", "wb");
    if (const char* list = std::getenv("MP5_DUMP_FRAME"); list != nullptr) {
        for (const char* p = list; *p != 0;) {
            char* end = nullptr;
            const uint64_t f = std::strtoull(p, &end, 10);
            if (end == p) break;
            g.dump_frames.push_back(f);
            p = *end == ',' ? end + 1 : end;
        }
    }
    if (const char* p = std::getenv("MP5_DUMP_FILE"); p != nullptr && *p != 0) {
        g.dump_path = p;
    } else if (!g.hash_path.empty()) {
        g.dump_path = g.hash_path;
    }
    g.exit_after = env_number("MP5_EXIT_AFTER_FRAMES", UINT64_MAX);
}

const uint8_t* main_memory() {
    return guest_memory::host_pointer(guest_memory::CACHED_MAIN_MEMORY_BASE, guest_memory::MAIN_MEMORY_SIZE);
}

}  // namespace

uint64_t frame() { return g.frame; }

namespace {
// MP5_FRAME_LOG=1: once a second, how many game frames ran and the longest gap between two (a
// hitch shows as a gap of two video fields or more).
void log_frame_times() {
    static const bool on = std::getenv("MP5_FRAME_LOG") != nullptr;
    if (!on) return;
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last{}, since = Clock::now();
    static unsigned frames = 0, over_20ms = 0;
    static double longest = 0;
    const auto now = Clock::now();
    const double idle_ms = std::chrono::duration<double, std::milli>(game_clock::take_idle_wait()).count();
    const double present_ms = std::chrono::duration<double, std::milli>(frame_interpolation::last_wait()).count();
    if (last != Clock::time_point{}) {
        const double ms = std::chrono::duration<double, std::milli>(now - last).count();
        longest = std::max(longest, ms);
        over_20ms += ms > 20.0;
        static int detailed = 0;
        if (ms > 20.0 && detailed < 40) {
            ++detailed;
            runtime_log::info("frames", "frame %llu: %.1f ms (clock waits %.1f ms, waiting to show %.1f ms)",
                              (unsigned long long)g.frame, ms, idle_ms, present_ms);
        } else if (detailed < 40 && g.frame % 97 == 0) {
            runtime_log::info("frames", "frame %llu: %.1f ms (clock waits %.1f ms, waiting to show %.1f ms) [normal]",
                              (unsigned long long)g.frame, ms, idle_ms, present_ms);
        }
    }
    last = now;
    ++frames;
    if (now - since >= std::chrono::seconds(1)) {
        runtime_log::info("frames", "%u game frames, %u longer than 20 ms, longest %.1f ms", frames, over_20ms, longest);
        since = now;
        frames = over_20ms = 0;
        longest = 0;
    }
}
}  // namespace

void process_frame(PADStatus statuses[PAD_CHANMAX], uint32_t& rumble_ports) {
    if (!g.started) start();
    ++g.frame;
    log_frame_times();

    if (g.replay != nullptr) {
        Record r{};
        if (!g.replay_ended && std::fread(&r, sizeof(r), 1, g.replay) == 1) {
            for (int i = 0; i < PAD_CHANMAX; ++i) statuses[i] = r.statuses[i];
            rumble_ports = r.rumble_ports;
        } else {
            if (!g.replay_ended) runtime_log::info("replay", "replay ended at frame %llu", (unsigned long long)g.frame);
            g.replay_ended = true;
            for (int i = 0; i < PAD_CHANMAX; ++i) {
                const s8 err = statuses[i].err;
                statuses[i] = PADStatus{};
                statuses[i].err = err;
            }
        }
    }
    if (g.record != nullptr) {
        Record r{};
        for (int i = 0; i < PAD_CHANMAX; ++i) r.statuses[i] = statuses[i];
        r.rumble_ports = rumble_ports;
        std::fwrite(&r, sizeof(r), 1, g.record);
    }
    // MP5_INPUT_LOG=<file>: per frame, the match's frame and a hash of the four controllers the
    // game gets (online with rollback a frame is written again when it is played again).
    static std::FILE* input_log = open_env_file("MP5_INPUT_LOG", "w");
    if (input_log != nullptr) {
        const uint64_t numbered = netplay::connected() ? netplay::current_frame() : g.frame;
        std::fprintf(input_log, "%llu %016llx\n", (unsigned long long)numbered,
                     (unsigned long long)XXH3_64bits(statuses, sizeof(PADStatus) * PAD_CHANMAX));
    }
    // The memory as the frame's input is read: everything before this frame's game logic.
    if (g.hashes != nullptr) {
        // MP5_HASH_RULES=1: the online desync hash (game only, not display data: netplay/game_hash.h).
        static const bool rules_only = std::getenv("MP5_HASH_RULES") != nullptr;
        const uint64_t hash =
            rules_only ? netplay::rules_hash() : XXH3_64bits(main_memory(), guest_memory::MAIN_MEMORY_SIZE);
        // Online, the match's frame (a rollback writes its frames again; the last line counts).
        const uint64_t numbered = netplay::connected() ? netplay::current_frame() : g.frame;
        std::fprintf(g.hashes, "%llu %llu %016llx\n", (unsigned long long)numbered,
                     (unsigned long long)cpu_registers::time_base(), (unsigned long long)hash);
    }
    if (g.page_hashes != nullptr) {
        // MP5_FINE_PAGES=801C9,801EB,...: 64-byte pieces of those 4 KiB pages instead (finer search).
        static const std::vector<uint32_t> fine = [] {
            std::vector<uint32_t> pages;
            if (const char* list = std::getenv("MP5_FINE_PAGES")) {
                for (const char* p = list; *p != 0;) {
                    char* end = nullptr;
                    pages.push_back(static_cast<uint32_t>(std::strtoul(p, &end, 16)) << 12);
                    if (end == p) break;
                    p = *end == ',' ? end + 1 : end;
                }
            }
            return pages;
        }();
        if (!fine.empty()) {
            for (const uint32_t page : fine) {
                uint64_t piece[64];
                for (uint32_t i = 0; i < 64; ++i) {
                    piece[i] = XXH3_64bits(main_memory() + (page - 0x80000000u) + i * 64, 64);
                }
                std::fwrite(piece, sizeof(piece), 1, g.page_hashes);
            }
        } else {
            // main.dol's fixed data (0x80000000..0x8028C000): which parts differ between two runs.
            constexpr uint32_t PAGES = 0x28C;
            uint64_t page[PAGES];
            for (uint32_t i = 0; i < PAGES; ++i) page[i] = XXH3_64bits(main_memory() + i * 4096, 4096);
            std::fwrite(page, sizeof(page), 1, g.page_hashes);
        }
    }
    const uint64_t dump_frame = netplay::connected() ? netplay::current_frame() : g.frame;
    if (std::find(g.dump_frames.begin(), g.dump_frames.end(), dump_frame) != g.dump_frames.end() &&
        !g.dump_path.empty()) {
        const std::string path = g.dump_path + ".frame" + std::to_string(dump_frame) + ".bin";
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(main_memory(), 1, guest_memory::MAIN_MEMORY_SIZE, f);
            std::fclose(f);
            runtime_log::info("replay", "frame %llu: memory written to %s", (unsigned long long)dump_frame,
                              path.c_str());
        }
    }
    // Online with rollback: only once every frame up to there has its real inputs.
    const uint64_t done = !netplay::connected()        ? g.frame
                          : game_clock::resimulating() ? 0
                                                       : netplay::confirmed_frame();
    if (done >= g.exit_after) {
        for (std::FILE* f : {g.record, g.replay, g.hashes, g.page_hashes}) {
            if (f != nullptr) std::fclose(f);
        }
        runtime_log::info("replay", "exiting after frame %llu", (unsigned long long)g.frame);
        std::fflush(nullptr);
        std::_Exit(0);
    }
}

}  // namespace replay
