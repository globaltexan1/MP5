// See texture_pack.h. Credit: "Venomalia's Mario Party 5 Texture Pack" by Venomalia, downloaded
// from Emulation King (emulationking.com) on the player's request. Not our work; not shipped.

#include "graphics/texture_pack.h"

#include "player_folder.h"
#include "runtime_log.h"
#include "settings.h"

#include <dolphin/gx.h>  // GXTexObj, used by aurora/texture.hpp
#include <aurora/texture.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#endif

namespace texture_pack {
namespace {

namespace fs = std::filesystem;

constexpr const wchar_t* DOWNLOAD_HOST = L"files.emulationking.com";
constexpr const wchar_t* DOWNLOAD_PATH =
    L"/gamecube/texturepacks/marioparty5/venomalia/Mario-Party-5-HD-Pack-Venomalia.7z";
constexpr const char* DOWNLOAD_URL =
    "https://files.emulationking.com/gamecube/texturepacks/marioparty5/venomalia/Mario-Party-5-HD-Pack-Venomalia.7z";
constexpr const char* PAGE_URL = "https://emulationking.com/nintendo/gamecube/games/marioparty5/texturepacks/venomalia/";
// The file as published on 2026-10-04 (checked 2026-12-01). A different file is refused, so a
// changed or tampered download never gets unpacked.
constexpr uint64_t PACK_SIZE = 260695937;
constexpr const char* PACK_SHA256 = "dbc040b57b944fcb45b998841fa71a6824aec8bb15699b588c74a49b1d237f96";

constexpr const char* PACK_FOLDER = "Venomalia MP5 HD";
constexpr const char* INSTALLED_MARKER = "CREDITS.txt";  // written last: its presence = installed

fs::path packs_root() { return player_folder::path() / "TexturePacks"; }
fs::path pack_dir() { return packs_root() / PACK_FOLDER; }
fs::path archive_path() { return packs_root() / "Mario-Party-5-HD-Pack-Venomalia.7z"; }
fs::path part_path() { return packs_root() / "Mario-Party-5-HD-Pack-Venomalia.7z.part"; }

std::atomic<Status> g_status{Status::NOT_INSTALLED};
std::atomic<uint64_t> g_downloaded{0};
std::atomic<bool> g_cancel{false};
std::atomic<bool> g_install_changed{false};  // the worker finished: update() loads the pack
std::thread g_worker;

std::mutex g_text_mutex;  // g_failure, g_message
std::string g_failure;
std::string g_message;
std::chrono::steady_clock::time_point g_message_at;

// Game thread only.
bool g_loaded = false;
aurora::texture::ReplacementGroup g_group;

void set_message(std::string text) {
    runtime_log::info("textures", "%s", text.c_str());
    std::lock_guard lock(g_text_mutex);
    g_message = std::move(text);
    g_message_at = std::chrono::steady_clock::now();
}

void fail(std::string why) {
    {
        std::lock_guard lock(g_text_mutex);
        g_failure = why;
    }
    set_message("Texture pack: " + why);
    g_status = Status::FAILED;
}

bool is_installed() {
    std::error_code error;
    return fs::is_regular_file(pack_dir() / INSTALLED_MARKER, error);
}

#ifdef _WIN32

// Downloads into the .part file, resuming after what is already there.
bool download() {
    std::error_code error;
    uint64_t have = fs::exists(part_path(), error) ? fs::file_size(part_path(), error) : 0;
    if (error || have > PACK_SIZE) {
        fs::remove(part_path(), error);
        have = 0;
    }
    g_downloaded = have;
    if (have == PACK_SIZE) return true;

    HINTERNET session = WinHttpOpen(L"MarioParty5-PC/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET connection = session ? WinHttpConnect(session, DOWNLOAD_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET request = connection ? WinHttpOpenRequest(connection, L"GET", DOWNLOAD_PATH, nullptr, WINHTTP_NO_REFERER,
                                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                   : nullptr;
    auto close_all = [&] {
        if (request) WinHttpCloseHandle(request);
        if (connection) WinHttpCloseHandle(connection);
        if (session) WinHttpCloseHandle(session);
    };
    if (!request) {
        close_all();
        fail("could not reach the download site.");
        return false;
    }
    std::wstring range;
    if (have > 0) range = L"Range: bytes=" + std::to_wstring(have) + L"-\r\n";
    const bool sent = WinHttpSendRequest(request, range.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : range.c_str(),
                                         range.empty() ? 0 : static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0,
                                         0) &&
                      WinHttpReceiveResponse(request, nullptr);
    DWORD code = 0;
    DWORD code_size = sizeof(code);
    if (sent) {
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &code, &code_size, WINHTTP_NO_HEADER_INDEX);
    }
    if (!sent || (code != 200 && code != 206)) {
        close_all();
        fail(sent ? "the download site answered " + std::to_string(code) + "." : "no internet connection?");
        return false;
    }
    if (code == 200 && have > 0) {  // the server ignored the range: start over
        have = 0;
        g_downloaded = 0;
    }
    std::ofstream out(part_path(), std::ios::binary | (have > 0 ? std::ios::app : std::ios::trunc));
    if (!out) {
        close_all();
        fail("could not write in the TexturePacks folder.");
        return false;
    }
    std::vector<char> buffer(1 << 20);
    bool ok = true;
    for (;;) {
        if (g_cancel) {
            ok = false;
            break;
        }
        DWORD read = 0;
        if (!WinHttpReadData(request, buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            ok = false;
            fail("the download stopped (connection lost). Press A to continue it.");
            break;
        }
        if (read == 0) break;
        out.write(buffer.data(), read);
        g_downloaded += read;
        if (g_downloaded > PACK_SIZE) break;
    }
    out.close();
    close_all();
    if (!ok) return false;
    if (g_downloaded != PACK_SIZE) {
        fs::remove(part_path(), error);
        fail("the file on the site is not the expected one (" + std::to_string(g_downloaded.load()) + " bytes).");
        return false;
    }
    return true;
}

std::string sha256_of(const fs::path& path) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};
    std::string hex;
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        std::ifstream in(path, std::ios::binary);
        std::vector<char> buffer(1 << 20);
        while (in) {
            in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            if (in.gcount() > 0) {
                BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), static_cast<ULONG>(in.gcount()), 0);
            }
        }
        unsigned char digest[32];
        if (BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
            char text[65];
            for (int i = 0; i < 32; ++i) std::snprintf(text + i * 2, 3, "%02x", digest[i]);
            hex = text;
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return hex;
}

// Unpacks with Windows' own tar (libarchive; reads .7z), hidden, into `into`.
bool unpack(const fs::path& archive, const fs::path& into) {
    wchar_t system[MAX_PATH];
    if (GetSystemDirectoryW(system, MAX_PATH) == 0) return false;
    std::wstring command = L"\"" + std::wstring(system) + L"\\tar.exe\" -xf \"" + archive.wstring() + L"\" -C \"" +
                           into.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                        &process)) {
        return false;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return exit_code == 0;
}

#endif  // _WIN32

void write_credits(const fs::path& folder) {
    std::ofstream out(folder / INSTALLED_MARKER);
    out << PACK_TITLE << "\n"
        << "Author: " << PACK_AUTHOR << "\n\n"
        << CREDIT_TEXT << "\n\n"
        << "Pack page: " << PAGE_URL << "\n"
        << "Downloaded from: " << DOWNLOAD_URL << "\n"
        << "Author's Dolphin forum thread (Mario Party 4-7 HD): "
           "https://forums.dolphin-emu.org/Thread-mario-party-5-7-hd-03-10-2022\n\n"
        << "Delete this folder to remove the pack (or switch HD textures off in the PC Settings menu).\n";
}

void work() {
#ifdef _WIN32
    std::error_code error;
    fs::create_directories(packs_root(), error);
    g_status = Status::DOWNLOADING;
    if (!download()) {
        if (g_cancel) {
            g_status = Status::NOT_INSTALLED;
            set_message("Texture pack download paused");
        }
        return;
    }
    g_status = Status::EXTRACTING;
    const std::string sha = sha256_of(part_path());
    if (sha != PACK_SHA256) {
        fs::remove(part_path(), error);
        runtime_log::warning("textures", "pack sha256 %s, expected %s", sha.c_str(), PACK_SHA256);
        fail("the downloaded file did not pass its check; it was deleted.");
        return;
    }
    fs::rename(part_path(), archive_path(), error);
    const fs::path temp = packs_root() / (std::string(PACK_FOLDER) + ".unpacking");
    fs::remove_all(temp, error);
    fs::create_directories(temp, error);
    if (!unpack(archive_path(), temp)) {
        fs::remove_all(temp, error);
        fail("could not unpack the pack (needs Windows 10 1803 or newer).");
        return;
    }
    write_credits(temp);
    fs::remove_all(pack_dir(), error);
    fs::rename(temp, pack_dir(), error);
    if (error) {
        fail("could not move the unpacked pack into place.");
        return;
    }
    fs::remove(archive_path(), error);  // 249 MB the unpacked pack no longer needs
    g_status = Status::INSTALLED;
    g_install_changed = true;
    set_message("HD texture pack installed (by Venomalia)");
#else
    fail("downloading is only built for Windows.");
#endif
}

}  // namespace

void initialize() {
    g_status = is_installed() ? Status::INSTALLED : Status::NOT_INSTALLED;
    g_install_changed = true;  // update() loads it at the first frame if it is on
}

Status status() { return g_status; }

std::string failure_text() {
    std::lock_guard lock(g_text_mutex);
    return g_failure;
}

std::string status_text() {
    char text[64];
    switch (g_status.load()) {
        case Status::DOWNLOADING: {
            const double mb = static_cast<double>(g_downloaded.load()) / (1024.0 * 1024.0);
            std::snprintf(text, sizeof(text), "Downloading %d%% (%.0f / %.0f MB)",
                          static_cast<int>(100.0 * static_cast<double>(g_downloaded.load()) / PACK_SIZE), mb,
                          PACK_SIZE / (1024.0 * 1024.0));
            return text;
        }
        case Status::EXTRACTING: return "Unpacking...";
        case Status::INSTALLED: return "Installed";
        case Status::FAILED: return "Failed - press A to retry";
        default: {
            std::error_code error;
            const bool partial = fs::exists(part_path(), error);
            std::snprintf(text, sizeof(text), partial ? "Continue download (%.0f MB)" : "Download (%.0f MB)",
                          PACK_SIZE / (1024.0 * 1024.0));
            return text;
        }
    }
}

void start_download() {
    const Status s = g_status;
    if (s == Status::DOWNLOADING || s == Status::EXTRACTING || s == Status::INSTALLED) return;
    if (g_worker.joinable()) g_worker.join();
    g_cancel = false;
    {
        std::lock_guard lock(g_text_mutex);
        g_failure.clear();
    }
    g_status = Status::DOWNLOADING;
    g_worker = std::thread(work);
    g_worker.detach();
}

void cancel_download() {
    if (g_status == Status::DOWNLOADING) g_cancel = true;
}

void set_enabled(bool on) { settings::current().hd_textures = on; }
bool enabled() { return settings::current().hd_textures; }

void update() {
    const bool want = enabled() && g_status == Status::INSTALLED;
    if (g_install_changed.exchange(false) && g_loaded) {
        aurora::texture::unregister_replacements(g_group);
        g_group = {};
        g_loaded = false;
    }
    if (want == g_loaded) return;
    const auto started = std::chrono::steady_clock::now();
    if (want) {
        g_group = aurora::texture::load_replacement_directory(pack_dir());
        g_loaded = true;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        runtime_log::info("textures", "HD textures on: %zu textures registered in %lld ms",
                          g_group.registrations.size(), static_cast<long long>(ms.count()));
    } else {
        aurora::texture::unregister_replacements(g_group);
        g_group = {};
        g_loaded = false;
        runtime_log::info("textures", "HD textures off");
    }
}

std::string last_message(double* age_seconds) {
    std::lock_guard lock(g_text_mutex);
    if (age_seconds != nullptr) {
        *age_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_message_at).count();
    }
    return g_message;
}

}  // namespace texture_pack
