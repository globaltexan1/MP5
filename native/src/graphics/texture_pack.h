// HD texture pack: downloads a community texture pack for Mario Party 5 into the player folder
// and lets aurora draw its higher-resolution textures in place of the game's own, switched on and
// off while playing (PC Settings menu -> Game Options -> HD textures).
//
// The pack is NOT our work and is not shipped with the game. It is
// "Venomalia's Mario Party 5 Texture Pack" by Venomalia (UI partly redrawn by hand, the rest
// AI-upscaled), downloaded on request from the Emulation King mirror. All credit goes to its
// author; see CREDIT_TEXT below, which is also written beside the pack as CREDITS.txt.
//
// Files: <player folder>/TexturePacks/<PACK_FOLDER>/ (Dolphin-format "tex1_..." .dds/.png files,
// which aurora loads by the same texture hashes Dolphin uses).
#pragma once

#include <string>

namespace texture_pack {

enum class Status { NOT_INSTALLED, DOWNLOADING, EXTRACTING, INSTALLED, FAILED };

inline constexpr const char* PACK_TITLE = "Venomalia's Mario Party 5 Texture Pack";
inline constexpr const char* PACK_AUTHOR = "Venomalia";
inline constexpr const char* CREDIT_TEXT =
    "HD textures: \"Venomalia's Mario Party 5 Texture Pack\" by Venomalia (menus and HUD partly redrawn "
    "by hand, the rest AI-upscaled). Downloaded from Emulation King (emulationking.com). The pack is "
    "Venomalia's work, not ours, and is not included with this game: it is only downloaded when you ask.";

// At start, after settings::load(): finds an installed pack and loads it if HD textures are on.
void initialize();

Status status();
// The menu's value for the pack row ("Download (249 MB)", "Downloading 42%", "Installed", ...).
std::string status_text();
// Why the last download failed ("" if it did not).
std::string failure_text();

// Starts the download (and unpacking) on a background thread; nothing if busy or installed.
void start_download();
// Stops a download in progress; the part already downloaded is kept and resumed next time.
void cancel_download();

// On or off (the "hd_textures" setting); takes effect at the next frame boundary.
void set_enabled(bool enabled);
bool enabled();

// On the game's thread between frames (aurora_host present_frame): loads or unloads the pack's
// textures when the setting or the installation changed.
void update();

// The last notice for the on-screen message ("Texture pack installed", ...), "" if none.
std::string last_message(double* age_seconds = nullptr);

}  // namespace texture_pack
