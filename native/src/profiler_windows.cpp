// A sampling profiler for performance work: MP5_PROFILE=<seconds> samples every thread of the
// process about 2000 times a second, from 5 seconds after it is turned on (MP5_PROFILE_DELAY
// changes that) for that many seconds, and writes <player folder>/profile.txt: per thread, how
// many samples landed at each address of mp5-native.exe (or another module). tools/profile_report.py
// names them.
//
// Un perfilador por muestreo para el trabajo de rendimiento.

#ifdef _WIN32

#include "profiler.h"

#include "player_folder.h"
#include "runtime_log.h"

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <thread>
#include <unordered_map>
#include <vector>

namespace profiler {
namespace {

struct ThreadSamples {
    std::unordered_map<uint64_t, uint32_t> by_address;
    uint32_t total = 0;
    uint64_t cpu_start = 0;  // kernel + user time, 100 ns units, when first seen
    uint64_t cpu_end = 0;
};

uint64_t thread_cpu(HANDLE h) {
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(h, &created, &exited, &kernel, &user)) return 0;
    auto to64 = [](FILETIME t) { return (uint64_t{t.dwHighDateTime} << 32) | t.dwLowDateTime; };
    return to64(kernel) + to64(user);
}

std::vector<DWORD> list_threads(DWORD self) {
    std::vector<DWORD> threads;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{sizeof(entry)};
    for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID != self) {
            threads.push_back(entry.th32ThreadID);
        }
    }
    CloseHandle(snapshot);
    return threads;
}

void run(double delay_seconds, double seconds) {
    if (delay_seconds < 0) {
        // On request: when <player folder>/profile.request appears (tools/native_live.py profile).
        const auto request = player_folder::path() / "profile.request";
        while (true) {
            std::error_code error;
            if (std::filesystem::remove(request, error)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    } else {
        std::this_thread::sleep_for(std::chrono::duration<double>(delay_seconds));
    }
    runtime_log::info("profile", "sampling for %.0f s", seconds);
    timeBeginPeriod(1);
    std::map<DWORD, ThreadSamples> samples;
    const DWORD self = GetCurrentThreadId();
    std::vector<std::pair<DWORD, HANDLE>> handles;
    auto refresh = [&] {
        for (auto& [id, h] : handles) CloseHandle(h);
        handles.clear();
        for (const DWORD id : list_threads(self)) {
            if (HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id)) {
                handles.emplace_back(id, h);
                ThreadSamples& s = samples[id];
                if (s.cpu_start == 0) s.cpu_start = thread_cpu(h);
            }
        }
    };
    refresh();
    const auto start = std::chrono::steady_clock::now();
    auto next_refresh = start + std::chrono::seconds(1);
    uint64_t rounds = 0;
    while (std::chrono::steady_clock::now() - start < std::chrono::duration<double>(seconds)) {
        for (auto& [id, h] : handles) {
            if (SuspendThread(h) == static_cast<DWORD>(-1)) continue;
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(h, &context)) {
                ThreadSamples& s = samples[id];
                ++s.by_address[context.Rip];
                ++s.total;
            }
            ResumeThread(h);
        }
        ++rounds;
        if (std::chrono::steady_clock::now() > next_refresh) {
            refresh();
            next_refresh += std::chrono::seconds(1);
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    timeEndPeriod(1);
    for (auto& [id, h] : handles) samples[id].cpu_end = thread_cpu(h);

    // Module of each address, so the report can name them.
    HMODULE modules[512];
    DWORD needed = 0;
    EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed);
    struct Module { uint64_t base, size; char name[MAX_PATH]; };
    std::vector<Module> list;
    for (DWORD i = 0; i < needed / sizeof(HMODULE); ++i) {
        MODULEINFO info{};
        Module m{};
        GetModuleInformation(GetCurrentProcess(), modules[i], &info, sizeof(info));
        m.base = reinterpret_cast<uint64_t>(info.lpBaseOfDll);
        m.size = info.SizeOfImage;
        GetModuleBaseNameA(GetCurrentProcess(), modules[i], m.name, MAX_PATH);
        list.push_back(m);
    }
    const auto path = player_folder::path() / "profile.txt";
    std::FILE* out = _wfopen(path.c_str(), L"w");
    if (!out) return;
    std::fprintf(out, "rounds %llu seconds %.1f\n", static_cast<unsigned long long>(rounds), seconds);
    for (const auto& [id, s] : samples) {
        const double cpu_percent = s.cpu_end > s.cpu_start ? (s.cpu_end - s.cpu_start) / (seconds * 1e5) : 0.0;
        std::fprintf(out, "thread %lu %u %.1f\n", id, s.total, cpu_percent);
        for (const auto& [address, count] : s.by_address) {
            const char* name = "?";
            uint64_t offset = address;
            for (const Module& m : list) {
                if (address >= m.base && address < m.base + m.size) {
                    name = m.name;
                    offset = address - m.base;
                    break;
                }
            }
            std::fprintf(out, "%s %llx %u\n", name, static_cast<unsigned long long>(offset), count);
        }
    }
    std::fclose(out);
    runtime_log::info("profile", "written to %s", path.string().c_str());
}

}  // namespace

void run_requests(double seconds) {
    while (true) run(-1, seconds);
}

void start_if_requested() {
    const char* seconds = std::getenv("MP5_PROFILE");
    if (seconds == nullptr) return;
    const char* delay = std::getenv("MP5_PROFILE_DELAY");
    if (delay && std::atof(delay) < 0) {
        std::thread(run_requests, std::atof(seconds)).detach();
        return;
    }
    std::thread(run, delay ? std::atof(delay) : 5.0, std::atof(seconds)).detach();
    // MP5_PROFILE_DELAY=-1: wait for profile.request instead (runs once per request).
}

}  // namespace profiler

#endif
