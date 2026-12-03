// See setup_screen.h.

#include "setup/setup_screen.h"

#include "game_disc.h"
#include "graphics/aurora_host.h"
#include "input/pad_input.h"
#include "player_folder.h"
#include "runtime_log.h"
#include "ui/pc_settings_menu.h"
#include "update/updater.h"
#include "version.h"

#include <aurora/aurora.h>
#include <SDL3/SDL_dialog.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace setup {
namespace {

// ---------------------------------------------------------------- the work (its own thread)

struct Progress {
    std::mutex mutex;
    std::vector<pc_settings_menu::StatusLine> lines;
    float bar = -1.0f;
    std::string note;
    std::atomic<bool> done{false};
    std::atomic<bool> failed{false};
    std::atomic<bool> stop{false};
    std::string error;

    void line(size_t index, const std::string& label, const std::string& value, int mark) {
        std::lock_guard lock(mutex);
        if (lines.size() <= index) lines.resize(index + 1);
        lines[index] = {label, value, mark};
    }
    void set_bar(float value, const std::string& text) {
        std::lock_guard lock(mutex);
        bar = value;
        note = text;
    }
    void fail(const std::string& why) {
        {
            std::lock_guard lock(mutex);
            error = why;
        }
        runtime_log::warning("setup", "%s", why.c_str());
        failed = true;
    }
};

fs::path folder() { return player_folder::program(); }
fs::path disc_folder() { return folder() / DISC_FOLDER; }

std::string size_text(uint64_t bytes) {
    char text[32];
    if (bytes >= (1ull << 30)) std::snprintf(text, sizeof(text), "%.1f GB", bytes / double(1ull << 30));
    else if (bytes >= (1ull << 20)) std::snprintf(text, sizeof(text), "%.0f MB", bytes / double(1ull << 20));
    else std::snprintf(text, sizeof(text), "%llu KB", static_cast<unsigned long long>((bytes + 1023) >> 10));
    return text;
}

// Runs `command` hidden and waits. Its output goes to `log`.
bool run_hidden(const std::wstring& command, const fs::path& log, unsigned long* exit_code) {
#ifdef _WIN32
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE out = CreateFileW(log.wstring().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = startup.hStdError = out;
    // Everything the command starts (the build's Python, translator and compilers) is in a job
    // that ends with this program: closing the window during a build leaves nothing running.
    static const HANDLE job = [] {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (j != nullptr) SetInformationJobObject(j, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
        return j;
    }();
    PROCESS_INFORMATION process{};
    std::wstring line = command;
    const bool started = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, folder().wstring().c_str(),
                                        &startup, &process);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (!started) return false;
    if (job != nullptr) AssignProcessToJobObject(job, process.hProcess);
    ResumeThread(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (exit_code != nullptr) *exit_code = code;
    return true;
#else
    return false;
#endif
}

// Checks the disc image and copies every file of it into game-data/disc.
bool copy_disc(const std::string& image, Progress& p) {
    p.line(0, "Checking the disc", "", 2);
    std::unique_ptr<GameDisc> disc;
    try {
        disc = std::make_unique<GameDisc>(image);
    } catch (const std::exception& e) {
        p.fail(std::string("That file is not a GameCube disc image (") + e.what() + ").");
        return false;
    }
    const auto& header = disc->disc_header();
    if (header.size() < 8 || std::memcmp(header.data(), "GP5E01", 6) != 0) {
        const std::string id = header.size() >= 6 ? std::string(reinterpret_cast<const char*>(header.data()), 6) : "?";
        p.fail("This disc is " + id + ". This build needs Mario Party 5 for the USA (GP5E01).");
        return false;
    }
    p.line(0, "Disc checked", "GP5E01 (USA)", 1);

    const std::vector<GameDisc::File> files = disc->files();
    uint64_t total = 0, copied = 0;
    for (const auto& f : files) total += f.size;
    p.line(1, "Copying the game's files", "0 of " + size_text(total), 2);
    const fs::path staging = folder() / "game-data" / "disc.part";
    std::error_code ec;
    fs::remove_all(staging, ec);
    std::vector<uint8_t> buffer(8u << 20);
    for (const auto& f : files) {
        if (p.stop) return false;
        const fs::path target = staging / fs::path(f.disc_path);
        fs::create_directories(target.parent_path(), ec);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) {
            p.fail("Could not write in this folder (" + target.string() + "). Is the disk full?");
            return false;
        }
        for (uint64_t at = 0; at < f.size;) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(buffer.size(), f.size - at));
            if (!disc->read(f.disc_offset + at, n, buffer.data())) {
                p.fail("The disc image ends early (" + f.disc_path + "). Is it complete?");
                return false;
            }
            out.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(n));
            at += n;
            copied += n;
            p.set_bar(total ? float(double(copied) / double(total)) : 1.0f, f.disc_path);
            p.line(1, "Copying the game's files", size_text(copied) + " of " + size_text(total), 2);
        }
        if (!out) {
            p.fail("Could not write in this folder. Is the disk full?");
            return false;
        }
    }
    // Only a complete copy takes the folder's name.
    fs::remove_all(disc_folder(), ec);
    fs::rename(staging, disc_folder(), ec);
    if (ec) {
        p.fail("Could not finish the copy in this folder (" + ec.message() + ").");
        return false;
    }
    try {  // read back as the game will
        GameDisc check(disc_folder().string());
    } catch (const std::exception& e) {
        p.fail(std::string("The copied files do not read back (") + e.what() + ").");
        return false;
    }
    p.line(1, "Game files copied", size_text(total), 1);
    p.set_bar(-1.0f, "");
    return true;
}

// Builds the game in the folder from game-data with the build kit that comes with the release
// (docs/RELEASE_PLAN.md, steps 3-4). The kit's driver writes "progress <0..1> <text>" lines to
// build/progress.txt, which are shown here.
bool build_game(Progress& p, size_t first_line) {
    const fs::path kit = folder() / "build-kit";
    std::wstring command;
    if (fs::exists(kit / "build.cmd")) {
        // build.cmd <this exe>: the exe the built game replaces (tools/build_kit/build_game.py).
        wchar_t self[MAX_PATH * 2] = {};
        GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
        command = L"cmd.exe /c \"\"" + (kit / "build.cmd").wstring() + L"\" \"" + self + L"\"\"";
    } else if (const char* dev = std::getenv("MP5_SETUP_BUILD_COMMAND"); dev != nullptr && *dev != 0) {
        command = std::wstring(dev, dev + std::strlen(dev));  // testing: our own build
    } else {
        p.line(first_line, "Building the game", "", 2);
        p.fail("This folder has no build kit yet, so the game cannot be built here. (It comes with the "
               "release download; the setup is still being made.) Your disc's files are kept in game-data.");
        return false;
    }
    p.line(first_line, "Building the game", "a few minutes", 2);
    const fs::path progress_file = folder() / "build" / "progress.txt";
    std::error_code ec;
    fs::create_directories(progress_file.parent_path(), ec);
    fs::remove(progress_file, ec);
    std::atomic<bool> finished{false};
    std::thread watcher([&] {
        while (!finished) {
            std::ifstream in(progress_file);
            std::string line, last;
            while (std::getline(in, line)) last = line;
            float value = 0;
            char text[256] = {};
            if (std::sscanf(last.c_str(), "progress %f %255[^\n]", &value, text) >= 1) p.set_bar(value, text);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    });
    unsigned long code = 1;
    const bool ran = run_hidden(command, folder() / "build" / "build.log", &code);
    finished = true;
    watcher.join();
    if (!ran || code != 0) {
        p.fail("Building the game did not work (see build\\build.log in this folder).");
        return false;
    }
    p.line(first_line, "Game built", "", 1);
    p.set_bar(-1.0f, "");
    return true;
}

// Puts the downloaded update's files in the folder. A file that is replaced (the running exe
// too: Windows lets a running program be renamed) goes to update/old first.
bool apply_files(Progress& p) {
    const fs::path zip = updater::download_path();
    const fs::path unpacked = folder() / "update" / "new";
    const fs::path old = folder() / "update" / "old";
    std::error_code ec;
    p.line(0, "Update downloaded", size_text(fs::file_size(zip, ec)), 1);
    p.line(1, "Unpacking", "", 2);
    fs::remove_all(unpacked, ec);
    if (fs::exists(unpacked, ec) && !fs::is_empty(unpacked, ec)) {
        p.fail("An older unpacked update could not be removed (update\new). Close every copy of the game "
               "and try again.");
        return false;
    }
    fs::create_directories(unpacked, ec);
#ifdef _WIN32
    wchar_t system[MAX_PATH] = {};
    GetSystemDirectoryW(system, MAX_PATH);
    unsigned long code = 1;
    const std::wstring tar = L"\"" + std::wstring(system) + L"\\tar.exe\" -xf \"" + zip.wstring() + L"\" -C \"" +
                             unpacked.wstring() + L"\"";
    if (!run_hidden(tar, folder() / "update" / "update.log", &code) || code != 0) {
        p.fail("The update could not be unpacked. It is downloaded again next time.");
        fs::remove(zip, ec);
        return false;
    }
#endif
    // A zip with one folder at its top ("Mario Party 5/..."): its content is the folder's.
    fs::path root = unpacked;
    {
        std::vector<fs::path> top;
        for (const auto& e : fs::directory_iterator(unpacked, ec)) top.push_back(e.path());
        if (top.size() == 1 && fs::is_directory(top[0])) root = top[0];
    }
    p.line(1, "Replacing files", "your saves stay", 2);
    std::vector<fs::path> files;
    for (const auto& e : fs::recursive_directory_iterator(root, ec)) {
        if (e.is_regular_file()) files.push_back(fs::relative(e.path(), root, ec));
    }
    size_t done = 0;
    for (const fs::path& rel : files) {
        const std::string first = rel.begin()->string();
        if (first == "user" || first == "game-data" || first == "update") continue;  // never touched
        const fs::path target = folder() / rel;
        fs::create_directories(target.parent_path(), ec);
        if (fs::exists(target, ec)) {
            fs::create_directories((old / rel).parent_path(), ec);
            fs::remove(old / rel, ec);
            fs::rename(target, old / rel, ec);
            if (ec) {
                p.fail("Could not replace " + rel.string() + " (" + ec.message() + "). Is another copy of the game running?");
                return false;
            }
        }
        fs::rename(root / rel, target, ec);
        if (ec) {
            p.fail("Could not put " + rel.string() + " in place (" + ec.message() + ").");
            return false;
        }
        p.set_bar(float(++done) / float(files.size()), rel.string());
    }
    fs::remove_all(unpacked, ec);
    fs::remove(zip, ec);
    p.line(1, "Files replaced", "your saves stay", 1);
    p.set_bar(-1.0f, "");
    return true;
}

// Starts the folder's exe (the one just built or updated) and lets this one close.
void start_game() {
#ifdef _WIN32
    std::wstring line = GetCommandLineW();
    for (const std::wstring flag : {L" --apply-update"}) {
        for (size_t at; (at = line.find(flag)) != std::wstring::npos;) line.erase(at, flag.size());
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
#endif
}

// ---------------------------------------------------------------- the screens

struct Picker {
    std::mutex mutex;
    bool open = false;
    bool chosen = false;
    std::string path;
};
Picker g_picker;

void SDLCALL picked(void*, const char* const* files, int) {
    std::lock_guard lock(g_picker.mutex);
    g_picker.open = false;
    if (files != nullptr && files[0] != nullptr) {
        g_picker.chosen = true;
        g_picker.path = files[0];
    }
}

void open_picker() {
    {
        std::lock_guard lock(g_picker.mutex);
        if (g_picker.open) return;
        g_picker.open = true;
    }
    static const SDL_DialogFileFilter filters[] = {{"GameCube disc image", "iso;gcm"}, {"All files", "*"}};
    SDL_ShowOpenFileDialog(picked, nullptr, aurora_get_window(), filters, 2, nullptr, false);
}

// Presses: A and B once each, up and down with the stick or the D-pad.
struct Presses {
    uint16_t previous = 0xFFFF;
    int held = 0;
    bool a = false, b = false;
    int move = 0;
    void read() {
        const PADStatus pad = pad_input::read_for_menu();
        const uint16_t pressed = pad.button & ~previous;
        previous = pad.button;
        a = pressed & PAD_BUTTON_A;
        b = pressed & PAD_BUTTON_B;
        int dir = (pad.button & PAD_BUTTON_UP) || pad.stickY > 50 ? -1 : (pad.button & PAD_BUTTON_DOWN) || pad.stickY < -50 ? 1 : 0;
        move = dir != held ? dir : 0;
        held = dir;
    }
};

// Runs `work` on its own thread while showing its progress; afterwards `failed` tells.
bool show_work(const std::string& title, const std::string& intro, Progress& p, const std::function<void()>& work) {
    std::thread worker(work);
    Presses keys;
    while (!p.done && !p.failed) {
        keys.read();
        pc_settings_menu::StatusScreen s;
        s.title = title;
        s.intro = intro;
        {
            std::lock_guard lock(p.mutex);
            s.lines = p.lines;
            s.progress = p.bar;
            s.note = p.note;
        }
        pc_settings_menu::draw_status_screen(s);
        if (!aurora_host::screen_frame()) {
            p.stop = true;
            break;
        }
    }
    worker.join();
    return p.done && !p.failed;
}

// A failure: its reason, Try again or Quit. True: try again.
bool show_failure(const std::string& title, Progress& p) {
    Presses keys;
    int choice = 0;
    while (true) {
        keys.read();
        if (keys.move != 0) choice = choice == 0 ? 1 : 0;
        if (keys.a) return choice == 0;
        pc_settings_menu::StatusScreen s;
        s.title = title;
        {
            std::lock_guard lock(p.mutex);
            s.intro = p.error;
            s.lines = p.lines;
        }
        s.lines.push_back({"Try again", "Press A", 0});
        s.lines.push_back({"Quit", "Press A", 0});
        s.selected = static_cast<int>(s.lines.size()) - 2 + choice;
        s.a_text = "Choose";
        pc_settings_menu::draw_status_screen(s);
        if (!aurora_host::screen_frame()) return false;
    }
}

}  // namespace

void clean_up_after_update() {
    const fs::path old = folder() / "update" / "old";
    std::error_code ec;
    // What a failed or stopped update left: unpacked files and a half download (each is done again
    // from the start next time).
    fs::remove_all(folder() / "update" / "new", ec);
    fs::remove(folder() / "update" / "download.zip.part", ec);
    if (!fs::exists(old, ec)) return;
    // The exe that started this one may still be closing: try again for a few seconds.
    std::thread([old] {
        for (int i = 0; i < 40; ++i) {
            std::error_code e;
            fs::remove_all(old, e);
            if (!fs::exists(old, e)) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }).detach();
}

int run_first_launch() {
    aurora_host::initialize(false);
    pad_input::initialize();
    updater::check_at_launch(true);  // a newer release is applied before anything is built
    std::error_code ec;
    while (true) {
        // The disc's files are already here (an update, or a build that stopped): build only.
        const bool have_files = fs::exists(disc_folder() / "sys" / "main.dol", ec);
        std::string image;
        // Testing: MP5_SETUP_DISC=<image or extracted disc> stands for the file picker.
        if (const char* test = std::getenv("MP5_SETUP_DISC"); test != nullptr && *test != 0 && !have_files) image = test;
        if (!have_files && image.empty()) {
            Presses keys;
            int choice = 0;  // 0 select disc, 1 quit
            bool quit = false;
            {
                std::lock_guard lock(g_picker.mutex);
                g_picker.chosen = false;
            }
            while (true) {
                keys.read();
                if (updater::ready_to_apply()) {
                    aurora_host::restart_for_update();
                    return 0;
                }
                if (keys.move != 0) choice = choice == 0 ? 1 : 0;
                bool picker_open = false;
                {
                    std::lock_guard lock(g_picker.mutex);
                    picker_open = g_picker.open;
                    if (g_picker.chosen) image = g_picker.path;
                }
                if (!image.empty()) break;
                if (keys.a && !picker_open) {
                    if (choice == 0) open_picker();
                    else quit = true;
                }
                if (quit) return 0;
                pc_settings_menu::StatusScreen s;
                s.title = "Welcome";
                s.intro = "Choose your Mario Party 5 disc image (USA). The game is built here, in this folder, "
                          "once; that takes a few minutes. After that the disc image is no longer needed.";
                s.lines = {{"Select disc image", picker_open ? "Choosing..." : "Press A", 0},
                           {"Folder", folder().string(), 0},
                           {"Quit", "Press A", 0}};
                s.selected = choice == 0 ? 0 : 2;
                s.note = std::string("Version ") + version::TEXT;
                s.a_text = "Choose";
                pc_settings_menu::draw_status_screen(s);
                if (!aurora_host::screen_frame()) return 0;
            }
        }
        Progress p;
        const bool ok = show_work("Building the game", "", p, [&] {
            if (!have_files && !copy_disc(image, p)) return;
            if (have_files) p.line(0, "Game files in this folder", "game-data", 1);
            if (!build_game(p, have_files ? 1 : 2)) return;
            p.done = true;
        });
        if (ok) {
            start_game();
            return 0;
        }
        if (p.stop) return 0;  // the window was closed
        if (!show_failure("Building the game", p)) return 0;
    }
}

int run_apply_update() {
#ifdef _WIN32
    // One updater per folder: a second one (an older game asking twice) leaves at once.
    std::wstring name = L"Local\MP5PC-update-" + std::to_wstring(std::hash<std::wstring>{}(folder().wstring()));
    HANDLE only = CreateMutexW(nullptr, TRUE, name.c_str());
    if (only == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) {
        runtime_log::warning("update", "another updater is already running in this folder");
        return 0;
    }
#endif
    aurora_host::initialize(false);
    pad_input::initialize();
    while (true) {
        const std::string newest = updater::status().newest;
        Progress p;
        const bool ok = show_work("Updating", "The game starts again when this is done.", p, [&] {
            if (fs::exists(updater::download_path()) && !apply_files(p)) return;
            if (!build_game(p, 2)) return;
            p.done = true;
        });
        if (ok) {
            start_game();
            return 0;
        }
        if (p.stop) return 0;
        if (!show_failure("Updating", p)) return 0;
    }
}

}  // namespace setup
