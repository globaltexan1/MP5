// See updater.h.

#include "update/updater.h"

#include "netplay/mini_json.h"
#include "netplay/netplay.h"
#include "player_folder.h"
#include "runtime_log.h"
#include "settings.h"
#include "update/https.h"
#include "version.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <mutex>
#include <thread>

namespace updater {
namespace {

std::mutex g_mutex;
Status g_status;
std::string g_download_url;
std::atomic<bool> g_busy{false};
std::string g_notice;
std::chrono::steady_clock::time_point g_notice_at;

std::string repository() {
    if (const char* r = std::getenv("MP5_UPDATE_REPO"); r != nullptr && *r != 0) return r;
    return version::REPOSITORY;
}

std::filesystem::path folder() { return player_folder::program() / "update"; }

// The version compared with GitHub's (version.h; a test may pretend to be older).
const char* compared_version() {
    if (const char* v = std::getenv("MP5_UPDATE_PRETEND_VERSION"); v != nullptr && *v != 0) return v;
    return version::TEXT;
}
std::filesystem::path last_check_file() { return folder() / "last_check.txt"; }

void set(State state, const std::string& error = "") {
    std::lock_guard lock(g_mutex);
    g_status.state = state;
    g_status.error = error;
}

std::string now_text() {
    const std::time_t t = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    char text[32];
    std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M", &local);
    return text;
}

void run_download() {
    std::string url;
    {
        std::lock_guard lock(g_mutex);
        url = g_download_url;
        g_status.downloaded = 0;
    }
    set(State::DOWNLOADING);
    std::error_code ec;
    std::filesystem::create_directories(folder(), ec);
    const auto part = download_path().string() + ".part";
    std::ofstream out(part, std::ios::binary | std::ios::trunc);
    std::string error;
    uint64_t total = 0;
    const bool ok = out && https::get(
                               url,
                               [&](const char* data, size_t size) {
                                   out.write(data, static_cast<std::streamsize>(size));
                                   std::lock_guard lock(g_mutex);
                                   g_status.downloaded += size;
                                   return static_cast<bool>(out);
                               },
                               error, &total);
    out.close();
    {
        std::lock_guard lock(g_mutex);
        g_status.total = total;
    }
    if (!ok || (total != 0 && std::filesystem::file_size(part, ec) != total)) {
        std::filesystem::remove(part, ec);
        set(State::FAILED, ok ? "the download was incomplete" : "download: " + error);
        runtime_log::warning("update", "download failed: %s", error.c_str());
        return;
    }
    std::filesystem::rename(part, download_path(), ec);
    if (ec) {
        set(State::FAILED, "could not write in the update folder");
        return;
    }
    runtime_log::info("update", "downloaded %s", download_path().string().c_str());
    set(State::READY);
}

void run_check(bool download_found) {
    const std::string repo = repository();
    if (repo.empty()) {
        set(State::NOT_SET_UP);
        g_busy = false;
        return;
    }
    set(State::CHECKING);
    std::string body, error;
    const bool ok = https::get_text("https://api.github.com/repos/" + repo + "/releases/latest", body, error,
                                    L"Accept: application/vnd.github+json\r\n");
    const std::string checked = now_text();
    {
        std::lock_guard lock(g_mutex);
        g_status.last_checked = checked;
    }
    std::ofstream(last_check_file()) << checked;
    if (!ok) {
        set(State::FAILED, error == "not found (404)" ? "no release on GitHub yet" : error);
        runtime_log::warning("update", "check failed: %s", error.c_str());
        g_busy = false;
        return;
    }
    const mini_json::Value release = mini_json::parse(body);
    std::string newest = release["tag_name"].str();
    if (!newest.empty() && (newest[0] == 'v' || newest[0] == 'V')) newest.erase(0, 1);
    std::string url;
    uint64_t size = 0;
    for (const mini_json::Value& asset : release["assets"].items) {
        const std::string name = asset["name"].str();
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".zip") == 0) {
            url = asset["browser_download_url"].str();
            size = static_cast<uint64_t>(asset["size"].number);
            break;
        }
    }
    {
        std::lock_guard lock(g_mutex);
        g_status.newest = newest;
        g_status.notes = release["body"].str();
        g_status.total = size;
        g_download_url = url;
    }
    if (newest.empty() || compare_versions(newest, compared_version()) <= 0) {
        set(State::UP_TO_DATE);
        runtime_log::info("update", "up to date (%s, newest %s)", compared_version(), newest.c_str());
    } else if (url.empty()) {
        set(State::FAILED, "the newest release has no .zip");
    } else {
        runtime_log::info("update", "version %s is available (this is %s)", newest.c_str(), compared_version());
        set(State::AVAILABLE);
        {
            std::lock_guard lock(g_mutex);
            g_notice = "Version " + newest + " is available: PC Settings > Updates";
            g_notice_at = std::chrono::steady_clock::now();
        }
        if (download_found) run_download();
    }
    g_busy = false;
}

}  // namespace

Status status() {
    std::lock_guard lock(g_mutex);
    if (g_status.last_checked.empty()) {
        std::ifstream in(last_check_file());
        std::getline(in, g_status.last_checked);
    }
    Status s = g_status;
    if (s.state == State::IDLE && repository().empty()) s.state = State::NOT_SET_UP;
    return s;
}

const char* current_version() { return version::TEXT; }

void check(bool download_found) {
    if (g_busy.exchange(true)) return;
    std::thread([download_found] { run_check(download_found); }).detach();
}

void download() {
    if (status().state != State::AVAILABLE || g_busy.exchange(true)) return;
    std::thread([] {
        run_download();
        g_busy = false;
    }).detach();
}

void check_at_launch(bool download_found) {
    if (settings::current().check_updates_at_launch) check(download_found);
}

std::string notice(double* age_seconds) {
    std::lock_guard lock(g_mutex);
    if (age_seconds != nullptr) {
        *age_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_notice_at).count();
    }
    return g_notice;
}

bool ready_to_apply() {
    return status().state == State::READY && !netplay::connected();
}

std::filesystem::path download_path() { return folder() / "download.zip"; }

int compare_versions(const std::string& a, const std::string& b) {
    auto parts = [](std::string v) {
        if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
        long n[3] = {0, 0, 0};
        const char* p = v.c_str();
        for (int i = 0; i < 3 && *p != 0; ++i) {
            char* end = nullptr;
            n[i] = std::strtol(p, &end, 10);
            p = (*end == '.') ? end + 1 : end;
            if (end == p && *end != 0 && *end != '.') break;
        }
        return std::array<long, 3>{n[0], n[1], n[2]};
    };
    const auto x = parts(a), y = parts(b);
    for (int i = 0; i < 3; ++i) {
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    }
    return 0;
}

}  // namespace updater
