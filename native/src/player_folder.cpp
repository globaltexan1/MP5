// See player_folder.h. Mario Party 5 keeps everything portable: the player's folder is `user/`
// next to the program (or the folder named by user-dir.txt there, or --user-folder), never the
// system's data folders.

#include "player_folder.h"

#include "runtime_log.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <fstream>
#include <string>

namespace player_folder {
namespace {

std::filesystem::path g_path;
std::filesystem::path g_settings;

std::filesystem::path program_folder() {
#ifdef _WIN32
    wchar_t buffer[MAX_PATH * 4];
    const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length > 0 && length < std::size(buffer)) {
        return std::filesystem::path(buffer).parent_path();
    }
#endif
    return std::filesystem::current_path();
}

}  // namespace

std::filesystem::path program() { return program_folder(); }

void choose(const std::string& requested) {
    if (!requested.empty()) {
        g_path = std::filesystem::absolute(requested);
    } else {
        const std::filesystem::path program = program_folder();
        g_path = program / "user";
        // A packaged build can point at another folder (as the ModernGekko package does).
        if (std::ifstream redirect(program / "user-dir.txt"); redirect) {
            std::string line;
            if (std::getline(redirect, line) && !line.empty()) {
                g_path = std::filesystem::absolute(program / line);
            }
        }
    }
    std::filesystem::create_directories(g_path);
    g_settings = g_path / "Config" / "native.json";
    runtime_log::info("boot", "player folder %s", g_path.string().c_str());
}

const std::filesystem::path& path() { return g_path; }

const std::filesystem::path& settings_file() { return g_settings; }

}  // namespace player_folder
