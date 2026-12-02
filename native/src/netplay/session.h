// An online session (docs/NETPLAY_PLAN.md, milestone 3: netplay-safe mode). While one is active,
// every PC must compute exactly the same game, so:
//   - the game runs on the virtual clock (game_clock.h);
//   - the game's rules come from the host, the same on every PC: fast board movement, the boot
//     date, the memory card (a copy, so the session never touches the player's own saves);
//   - features that change the game for one player only are off: fast-forward, save states,
//     Unlock everything.
// Display settings stay each player's own (user's rule, 2026-12-01): aspect ratio, resolution,
// MSAA, sharp picture, HD textures, V-Sync, frame rate, volume, controls. 16:9 changes only
// display data in game memory, which the desync hash leaves out (netplay/game_hash.h).
//
// Until the network part exists (milestone 4), a session is started alone for tests with
// `--session <settings>` (see parse()).
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace netplay::session {

// What the host decides for everyone.
struct Settings {
    bool fast_board_movement = false;
    uint64_t boot_date = 0;  // seconds since 2000-01-01, the console clock at power-on
};

// "fast_board=0,date=880000000" (widescreen=... is accepted and ignored) (missing keys: the player's own settings and the
// current date). Returns false on an unknown key.
bool parse(const std::string& text, Settings& out);

// Starts the session before the game boots: after settings::load() and player_folder::choose(),
// before the graphics and the boot. Copies the card from `card_source` (the host's card folder;
// for a test, the player's own) into the session folder.
void begin(const Settings& settings, const std::filesystem::path& card_source);

bool active();
const Settings& settings();

// The folder aurora keeps the session's memory card in (<player folder>/Netplay/Session), as
// aurora's user path: its USA/Card A.
std::filesystem::path folder();

// For the menu and the on-screen message: why a feature is off right now.
inline constexpr const char* LOCKED_TEXT = "Not in online play";
inline constexpr const char* HOST_TEXT = "Set by the host (online)";

}  // namespace netplay::session
