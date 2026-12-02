// See settings.h.

#include "settings.h"

#include "player_folder.h"
#include "runtime_log.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <string>

namespace settings {
namespace {

Settings g_current;

std::filesystem::path file() { return player_folder::path() / "pc_settings.ini"; }

const char* const BACKEND_KEYS[] = {"auto", "d3d12", "vulkan", "d3d11", "opengl"};

}  // namespace

const char* backend_name(Backend backend) {
    switch (backend) {
        case Backend::D3D12: return "Direct3D 12";
        case Backend::VULKAN: return "Vulkan";
        case Backend::D3D11: return "Direct3D 11";
        case Backend::OPENGL: return "OpenGL";
        default: return "Automatic";
    }
}

Settings load() {
    Settings s;
    std::ifstream in(file());
    std::map<std::string, std::string> values;
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#' || line[0] == ';') continue;
        auto trim = [](std::string v) {
            v.erase(0, v.find_first_not_of(" \t\r"));
            v.erase(v.find_last_not_of(" \t\r") + 1);
            return v;
        };
        values[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }
    auto get_uint = [&](const char* key, unsigned& out, unsigned lo, unsigned hi) {
        if (auto it = values.find(key); it != values.end()) {
            try {
                out = std::clamp(static_cast<unsigned>(std::stoul(it->second)), lo, hi);
            } catch (...) {
            }
        }
    };
    auto get_bool = [&](const char* key, bool& out) {
        if (auto it = values.find(key); it != values.end()) out = it->second == "1" || it->second == "true";
    };
    get_bool("fullscreen", s.fullscreen);
    get_uint("frame_rate", s.frame_rate, 0, 240);
    get_bool("vsync", s.vsync);
    unsigned scale = static_cast<unsigned>(s.resolution_scale);
    get_uint("resolution_scale", scale, 0, 6);
    s.resolution_scale = static_cast<float>(scale);
    get_bool("show_fps", s.show_fps);
    get_bool("widescreen", s.widescreen);
    get_uint("msaa", s.msaa, 1, 8);
    get_uint("anisotropy", s.anisotropy, 1, 16);
    get_uint("volume", s.volume_percent, 0, 100);
    get_uint("fast_forward", s.fast_forward_percent, 0, 800);
    get_bool("skip_unready_shaders", s.skip_unready_shaders);
    get_bool("pause_on_focus_lost", s.pause_on_focus_lost);
    get_bool("check_updates_at_launch", s.check_updates_at_launch);
    get_bool("rumble", s.rumble);
    get_bool("background_input", s.background_input);
    get_bool("widescreen_hud", s.widescreen_hud);
    get_bool("sharp_picture", s.sharp_picture);
    get_bool("fast_board_movement", s.fast_board_movement);
    get_bool("hd_textures", s.hd_textures);
    for (const auto& [key, value] : values) {
        if (key.rfind("bind_", 0) == 0) s.bindings[key] = value;
    }
    if (auto it = values.find("backend"); it != values.end()) {
        for (int i = 0; i < 5; ++i) {
            if (it->second == BACKEND_KEYS[i]) s.backend = static_cast<Backend>(i);
        }
    }
    g_current = s;
    return s;
}

void save(const Settings& s) {
    g_current = s;
    std::ofstream out(file(), std::ios::trunc);
    out << "# Mario Party 5 PC settings (the PC Settings menu writes this file: F1 or Z + Start)\n"
        << "fullscreen=" << (s.fullscreen ? 1 : 0) << "\n"
        << "frame_rate=" << s.frame_rate << "\n"
        << "vsync=" << (s.vsync ? 1 : 0) << "\n"
        << "resolution_scale=" << static_cast<unsigned>(s.resolution_scale) << "\n"
        << "show_fps=" << (s.show_fps ? 1 : 0) << "\n"
        << "msaa=" << s.msaa << "\n"
        << "anisotropy=" << s.anisotropy << "\n"
        << "backend=" << BACKEND_KEYS[static_cast<int>(s.backend)] << "\n"
        << "volume=" << s.volume_percent << "\n"
        << "widescreen=" << (s.widescreen ? 1 : 0) << "\n"
        << "widescreen_hud=" << (s.widescreen_hud ? 1 : 0) << "\n"
        << "fast_forward=" << s.fast_forward_percent << "\n"
        << "skip_unready_shaders=" << (s.skip_unready_shaders ? 1 : 0) << "\n"
        << "pause_on_focus_lost=" << (s.pause_on_focus_lost ? 1 : 0) << "\n"
        << "check_updates_at_launch=" << (s.check_updates_at_launch ? 1 : 0) << "\n"
        << "rumble=" << (s.rumble ? 1 : 0) << "\n"
        << "background_input=" << (s.background_input ? 1 : 0) << "\n"
        << "sharp_picture=" << (s.sharp_picture ? 1 : 0) << "\n"
        << "fast_board_movement=" << (s.fast_board_movement ? 1 : 0) << "\n"
        << "hd_textures=" << (s.hd_textures ? 1 : 0) << "\n";
    for (const auto& [key, value] : s.bindings) out << key << "=" << value << "\n";
    if (!out) runtime_log::warning("settings", "could not write %s", file().string().c_str());
}

Settings& current() { return g_current; }

}  // namespace settings
