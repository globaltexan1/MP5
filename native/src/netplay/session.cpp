// See session.h.

#include "netplay/session.h"

#include "game_clock.h"
#include "player_folder.h"
#include "runtime_log.h"
#include "settings.h"

#include <sstream>

namespace netplay::session {
namespace {

bool g_active = false;
Settings g_settings;

}  // namespace

bool parse(const std::string& text, Settings& out) {
    std::istringstream parts(text);
    std::string item;
    while (std::getline(parts, item, ',')) {
        const auto eq = item.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = item.substr(0, eq);
        const std::string value = item.substr(eq + 1);
        if (key == "widescreen") {
            // the aspect ratio is each player's own now
        } else if (key == "fast_board") {
            out.fast_board_movement = value != "0";
        } else if (key == "date") {
            out.boot_date = std::stoull(value);
        } else {
            return false;
        }
    }
    return true;
}

void begin(const Settings& chosen, const std::filesystem::path& card_source) {
    g_settings = chosen;
    g_active = true;
    game_clock::use_virtual();

    // The host's choices replace the player's for this run (settings::save writes the player's
    // file only from the menu, and those rows are locked while a session is on).
    settings::Settings& s = settings::current();
    s.fast_board_movement = g_settings.fast_board_movement;

    // A fresh copy of the card: what the game saves in the session stays in the session.
    std::error_code error;
    const auto card = folder() / "USA" / "Card A";
    std::filesystem::remove_all(folder(), error);
    std::filesystem::create_directories(card, error);
    for (const auto& entry : std::filesystem::directory_iterator(card_source, error)) {
        if (entry.path().extension() == ".gci") {
            std::filesystem::copy_file(entry.path(), card / entry.path().filename(),
                                       std::filesystem::copy_options::overwrite_existing, error);
        }
    }
    runtime_log::info("netplay", "session: fast board %d, date %llu, card from %s",
                      g_settings.fast_board_movement ? 1 : 0,
                      static_cast<unsigned long long>(g_settings.boot_date), card_source.string().c_str());
}

bool active() { return g_active; }
const Settings& settings() { return g_settings; }
std::filesystem::path folder() { return player_folder::path() / "Netplay" / "Session"; }

}  // namespace netplay::session
