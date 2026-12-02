// The player's PC settings, kept in <player folder>/pc_settings.ini (portable: beside the game,
// never in AppData). The PC Settings menu (ui/pc_settings_menu.h) changes them; main.cpp reads
// them at start, and command-line options override them for that run.
//
// Los ajustes de PC del jugador, en <carpeta del jugador>/pc_settings.ini.
#pragma once

#include <map>
#include <string>

#include <string>

namespace settings {

enum class Backend { AUTO, D3D12, VULKAN, D3D11, OPENGL };

struct Settings {
    // The defaults are the release's (user, 2026-12-02): full screen, everything else as the game
    // itself is (its resolution, 60 frames, the console's picture). Each player sets the rest; an
    // update never touches pc_settings.ini (docs/RELEASE_PLAN.md).
    // Display
    bool fullscreen = true;
    unsigned frame_rate = 60;       // 0: match the monitor (60, 120 or 240); else 60, 120 or 240
    bool vsync = true;              // wait for the monitor's refresh before showing a frame
    float resolution_scale = 1.f;   // 0: follow the window; else 1-6 times 640x528
    bool show_fps = false;          // a small counter in the corner
    bool widescreen = false;        // 16:9: 3D shows more at the sides, 2D keeps its shape
    // Graphics (on the next start)
    unsigned msaa = 1;              // 1 (off), 2, 4 or 8
    unsigned anisotropy = 1;        // 1, 2, 4, 8 or 16
    Backend backend = Backend::AUTO;
    bool sharp_picture = false;     // no TV deflicker filter on the game's picture copies
    // Performance
    unsigned fast_forward_percent = 300;  // while Tab is held; 0: off
    bool skip_unready_shaders = true;     // draw nothing rather than stutter while a shader compiles
    bool pause_on_focus_lost = false;
    bool check_updates_at_launch = true;  // the Updates tab: ask GitHub for a newer version at start
    // Game options
    bool fast_board_movement = false;  // characters walk the board 3x faster (game_fast_board.cpp)
    bool hd_textures = false;          // use the HD texture pack once downloaded (graphics/texture_pack.h)
    // Audio
    unsigned volume_percent = 100;
    // Controls
    bool rumble = true;
    bool background_input = false;        // controllers work while the window is not focused
    // Game options
    bool widescreen_hud = true;           // in 16:9, the board's player panels at the screen's corners
    // Controls the player changed (input/bindings.h): "bind_<name>" -> "<key>,<pad>".
    std::map<std::string, std::string> bindings;
};

// Reads the file (missing keys keep their defaults). After player_folder::choose().
Settings load();
void save(const Settings& settings);

// The settings in effect, as the menu last changed them (load() fills it at start).
Settings& current();

const char* backend_name(Backend backend);

}  // namespace settings
