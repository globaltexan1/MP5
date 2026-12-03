// See pc_settings_menu.h. The look follows the approved mockup: a blue capsule title banner with
// a pale star plate (the game's "4-Player Mini-Game" banner), blue star panels for the tabs (the
// file select boxes), purple bevelled windows for the list and its description (the minigame
// rules windows), a yellow star cursor, and GameCube button icons for the hints.

#include "ui/pc_settings_menu.h"

#include "audio/audio_output.h"
#include "game_clock.h"
#include "player_folder.h"
#include "graphics/aurora_host.h"
#include "graphics/frame_interpolation.h"
#include "graphics/texture_pack.h"
#include "netplay/firewall.h"
#include "netplay/lobby.h"
#include "netplay/netplay.h"
#include "netplay/session.h"
#include "graphics/widescreen.h"
#include "runtime_log.h"
#include "settings.h"
#include "game_actions.h"
#include "save_state.h"
#include "input/bindings.h"

#include <aurora/aurora.h>
#include <aurora/gfx.h>
#include <imgui.h>
#include <SDL3/SDL_clipboard.h>
#include <SDL3/SDL_keyboard.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include "update/updater.h"
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace gx_copy_filter {
void reapply();  // gx_natives_frame_buffer.cpp: "Sharp picture" changed
}

namespace pc_settings_menu {
namespace {

// ---------------------------------------------------------------- state

enum class Tab { GRAPHICS, GAME_OPTIONS, ONLINE, CONTROLS, SAVES, UPDATES, QUIT, COUNT };
constexpr std::array<const char*, static_cast<int>(Tab::COUNT)> TAB_NAMES{
    "Graphics", "Game Options", "Online", "Controls", "Saves", "Updates", "Quit Game"};

std::vector<Tab> visible_tabs() {
    std::vector<Tab> tabs;
    for (int i = 0; i < static_cast<int>(Tab::COUNT); ++i) {
        tabs.push_back(static_cast<Tab>(i));
    }
    return tabs;
}

struct Row {
    std::string label;
    std::vector<std::string> choices;  // empty: an action (Quit)
    std::function<int()> get;
    std::function<void(int)> set;
    std::string help;
    bool next_start = false;  // applies on the next start
    std::function<void()> action;  // a row without choices: what A does (shown with its value)
    std::string action_value;
    std::string confirm_value;  // an action asking A twice: what it shows in between
    bool header = false;        // a section title (style 2): not selectable
};

// The menu's look: 1 the approved one, 2 the refined one being tried (MP5_MENU_STYLE=2): section
// titles, value chips, a glowing cursor and glossy windows, same colours and shapes.
bool style2() {
    static const bool on = [] {
        // Style 2 is the approved look (2026-12-01); MP5_MENU_STYLE=1 shows the earlier one.
        const char* v = std::getenv("MP5_MENU_STYLE");
        return v == nullptr || v[0] != '1';
    }();
    return on;
}

void section(std::vector<Row>& rows, const char* title) {
    if (!style2()) return;
    Row r;
    r.label = title;
    r.header = true;
    rows.push_back(std::move(r));
}

bool g_open = false;
bool g_open_requested = false;
bool g_quit = false;
bool g_restart = false;  // quit, then start the game again (Reset the game)
bool g_confirm_quit = false;
int g_tab = 0;
int g_row = 0;
bool g_in_list = false;  // false: choosing a tab on the left; true: in its list
bool g_dirty = false;
uint16_t g_previous_buttons = 0;
int g_held_direction = 0;  // -1 up, 1 down, -2 left, 2 right, 0 none
std::chrono::steady_clock::time_point g_repeat_at;

// The menu's own PC keys, whatever the GameCube controls are bound to: arrows move, Enter or
// Space chooses, Esc or Backspace goes back, Tab / Shift+Tab or Page Up / Page Down switch tabs.
enum MenuKey : uint8_t { MENU_KEY_CHOOSE = 1, MENU_KEY_BACK = 2, MENU_KEY_TAB_PREV = 4, MENU_KEY_TAB_NEXT = 8 };
uint8_t g_previous_keys = 0;

// What the mouse can point at, as the menu was last drawn (screen pixels). A later entry lies on
// top of an earlier one (a value's arrows over its row).
enum class HitKind { TAB, ROW, ROW_LEFT, ROW_RIGHT, TAB_PREV, TAB_NEXT, SCROLL_UP, SCROLL_DOWN, BACK, CLOSE, DIALOG_CHOICE };
struct Hit {
    ImVec2 min, max;
    HitKind kind;
    int index;
};
std::vector<Hit> g_hits;
float g_wheel = 0.0f;  // wheel turns not yet used (touchpads send fractions)
int g_first_row = 0;   // the list's first visible row

// Typing in the menu (Online tab: your name, a friend's code). While it is on, the keyboard types
// and the menu takes no controller input (the keyboard also plays the controller).
enum class TextFor { NONE, NAME, FRIEND_CODE, ADDRESS };
struct TextEntry {
    TextFor target = TextFor::NONE;
    std::string text;
};
TextEntry g_text;
std::string g_address_error;  // why the last "Join by address" did not start ("" = it did)
std::string g_last_address;   // the last address typed there (offered again)

// The disconnect dialog (show_disconnect): while it is up, the menu shows only it.
struct Dialog {
    bool active = false;
    std::string title;
    std::string text;
    int choice = 0;  // 0 Reset the game, 1 Quit the game
};
Dialog g_dialog;

void begin_typing(TextFor target, std::string start) {
    g_text = {target, std::move(start)};
    SDL_StartTextInput(aurora_get_window());
}

void end_typing(bool keep) {
    if (keep && g_text.target == TextFor::NAME) netplay::lobby::set_name(g_text.text);
    if (keep && g_text.target == TextFor::FRIEND_CODE) netplay::lobby::add_friend(g_text.text);
    if (keep && g_text.target == TextFor::ADDRESS) {
        g_last_address = g_text.text;
        g_address_error = netplay::lobby::join_address(g_text.text);
    }
    g_text = {};
    SDL_StopTextInput(aurora_get_window());
    g_previous_buttons = 0xFFFF;  // what is held now is not a press
    g_previous_keys = 0xFF;
}

ImFont* g_text_font = nullptr;
ImFont* g_bold_font = nullptr;
ImFont* g_title_font = nullptr;

settings::Settings& S() { return settings::current(); }

Tab current_tab() {
    const std::vector<Tab> tabs = visible_tabs();
    return tabs[std::clamp(g_tab, 0, static_cast<int>(tabs.size()) - 1)];
}
const char* tab_name(Tab tab) { return TAB_NAMES[static_cast<int>(tab)]; }

unsigned monitor_frame_rate() {
    const double hz = aurora_get_display_refresh_rate();
    return hz >= 239.0 ? 240 : hz >= 119.0 ? 120 : 60;
}

// The frame rate the game is shown at: the chosen one, or the monitor's.
unsigned effective_frame_rate() { return S().frame_rate == 0 ? monitor_frame_rate() : S().frame_rate; }

template <typename T>
int index_of(const std::vector<T>& values, const T& value) {
    const auto it = std::find(values.begin(), values.end(), value);
    return it == values.end() ? 0 : static_cast<int>(it - values.begin());
}

void close_menu();

void open_folder(const std::filesystem::path& folder) {
    std::error_code error;
    std::filesystem::create_directories(folder, error);
#ifdef _WIN32
    ShellExecuteW(nullptr, L"open", folder.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
}

std::vector<Row> build_rows(Tab tab) {
    std::vector<Row> rows;
    switch (tab) {
        case Tab::GRAPHICS: {
            section(rows, "Display");
            rows.push_back({"Screen mode", {"Window", "Full screen"},
                            [] { return aurora_host::is_fullscreen() ? 1 : 0; },
                            [](int i) { S().fullscreen = i == 1; aurora_host::set_fullscreen(S().fullscreen); },
                            "Play in a window or on the whole screen. Alt + Enter switches too."});
            static const std::vector<unsigned> RATES{0, 60, 120, 240};
            char match[48];
            std::snprintf(match, sizeof(match), "Match monitor (%u)", monitor_frame_rate());
            rows.push_back({"Frame rate", {match, "60", "120", "240"},
                            [] { return index_of(RATES, S().frame_rate); },
                            [](int i) {
                                S().frame_rate = RATES[i];
                                frame_interpolation::set_frame_rate(effective_frame_rate());
                            },
                            "Frames shown each second. The game runs at 60; above that, smooth frames are made "
                            "in between. Match monitor follows the screen's refresh rate."});
            rows.push_back({"V-Sync", {"Off", "On"}, [] { return S().vsync ? 1 : 0; },
                            [](int i) { S().vsync = i == 1; aurora_enable_vsync(S().vsync); },
                            "Waits for the screen's refresh before showing a frame: no tearing, and the "
                            "graphics card works less."});
            rows.push_back({"Internal resolution",
                            {"Window size", "1x (640 x 528)", "2x (1280 x 1056)", "3x (1920 x 1584)",
                             "4x (2560 x 2112)", "5x (3200 x 2640)", "6x (3840 x 3168)"},
                            [] { return static_cast<int>(S().resolution_scale); },
                            [](int i) {
                                S().resolution_scale = static_cast<float>(i);
                                aurora_host::set_resolution_scale(S().resolution_scale);
                            },
                            "The size the game is drawn at. Higher is sharper and smoother but needs a stronger "
                            "graphics card. Window size follows the window."});
            rows.push_back({"Aspect ratio", {"4:3 (original)", "16:9 widescreen"},
                            [] { return S().widescreen ? 1 : 0; },
                            [](int i) {
                                S().widescreen = i == 1;
                                widescreen::set_enabled(S().widescreen);
                                aurora_host::set_widescreen(S().widescreen);
                            },
                            "16:9 shows more of the 3D world at the sides, with the board's player panels in the "
                            "screen's corners. Menus, text and movies keep their shape."});
            rows.push_back({"Frame rate counter", {"Off", "On"}, [] { return S().show_fps ? 1 : 0; },
                            [](int i) { S().show_fps = i == 1; },
                            "Shows the frames each second in the top-right corner."});
            static const std::vector<unsigned> MSAA{1, 2, 4, 8};
            section(rows, "Picture quality");
            rows.push_back({"Anti-aliasing", {"Off", "2x MSAA", "4x MSAA", "8x MSAA"},
                            [] { return index_of(MSAA, S().msaa); }, [](int i) { S().msaa = MSAA[i]; },
                            "Smooths jagged edges on 3D models. Higher settings need a stronger graphics card.",
                            true});
            rows.push_back({"Sharp picture", {"Off (TV blur)", "On"},
                            [] { return S().sharp_picture ? 1 : 0; },
                            [](int i) {
                                S().sharp_picture = i == 1;
                                gx_copy_filter::reapply();
                            },
                            "Removes the GameCube's TV deflicker filter, which blends every line with the "
                            "ones above and below it. It hid flicker on old TVs; on a PC screen it only makes the "
                            "picture blurry."});
            static const std::vector<unsigned> ANISO{1, 2, 4, 8, 16};
            rows.push_back({"Anisotropic filtering", {"Off", "2x", "4x", "8x", "16x"},
                            [] { return index_of(ANISO, S().anisotropy); },
                            [](int i) { S().anisotropy = ANISO[i]; },
                            "Keeps textures sharp when seen at an angle, such as the board's floor.", true});
            // OpenGL is not offered: Dawn reaches it on Windows only through ANGLE, which runs on
            // Direct3D 11 itself (settings.h keeps "opengl" for the command line).
            rows.push_back({"Renderer",
                            {settings::backend_name(settings::Backend::AUTO),
                             settings::backend_name(settings::Backend::D3D12),
                             settings::backend_name(settings::Backend::VULKAN),
                             settings::backend_name(settings::Backend::D3D11)},
                            [] { return std::min(static_cast<int>(S().backend), 3); },
                            [](int i) { S().backend = static_cast<settings::Backend>(i); },
                            "How the game talks to the graphics card. Automatic picks Direct3D 12. Try Vulkan or "
                            "Direct3D 11 if the game shows problems on your card (AMD, Intel or older cards).",
                            true});
            static const std::vector<unsigned> SPEEDS{0, 200, 300, 400};
            section(rows, "Performance");
            rows.push_back({"Fast-forward speed", {"Off", "2x", "3x", "4x"},
                            [] { return index_of(SPEEDS, S().fast_forward_percent); },
                            [](int i) {
                                S().fast_forward_percent = SPEEDS[i];
                                game_clock::set_turbo_speed(std::max(100u, SPEEDS[i]));
                            },
                            "While you hold the fast-forward hotkey (Tab at first), or after pressing the on/off one (the "
                            "key left of 1 at first; see Controls), the whole game runs faster, sound included."});
            rows.push_back({"Shader compiling", {"Wait (may stutter)", "Skip (no stutter)"},
                            [] { return S().skip_unready_shaders ? 1 : 0; },
                            [](int i) {
                                S().skip_unready_shaders = i == 1;
                                aurora_set_skip_unready_pipelines(S().skip_unready_shaders);
                            },
                            "The first time something new is drawn, the graphics card prepares a shader for it. "
                            "Skip leaves it out for a frame or two instead of pausing the game."});
            rows.push_back({"Pause in the background", {"Off", "On"},
                            [] { return S().pause_on_focus_lost ? 1 : 0; },
                            [](int i) {
                                S().pause_on_focus_lost = i == 1;
                                aurora_set_pause_on_focus_lost(S().pause_on_focus_lost);
                            },
                            "Pauses the game while another window is in front, so it uses no power."});
            break;
        }
        case Tab::GAME_OPTIONS: {
            section(rows, "Board");
            rows.push_back({"Fast board movement", {"Off", "On"}, [] { return S().fast_board_movement ? 1 : 0; },
                            [](int i) { S().fast_board_movement = i == 1; },
                            "Characters walk from space to space 3x faster on the board. Everything else (dialogue, "
                            "events, mini-games, music) stays at normal speed."});
            section(rows, "Sound");
            std::vector<std::string> volumes;
            for (int v = 0; v <= 100; v += 10) volumes.push_back(std::to_string(v) + "%");
            rows.push_back({"Volume", volumes, [] { return static_cast<int>(S().volume_percent / 10); },
                            [](int i) {
                                S().volume_percent = static_cast<unsigned>(i * 10);
                                audio_output::set_volume(static_cast<float>(S().volume_percent) / 100.f);
                            },
                            "How loud the game plays."});
            // HD texture pack (graphics/texture_pack.h): Venomalia's pack, downloaded on request.
            section(rows, "HD textures");
            {
                const texture_pack::Status pack = texture_pack::status();
                const bool installed = pack == texture_pack::Status::INSTALLED;
                const bool downloading = pack == texture_pack::Status::DOWNLOADING;
                std::string help = "Downloads Venomalia's HD texture pack (249 MB; about 550 MB on disk) into the "
                                   "game's TexturePacks folder.";
                if (pack == texture_pack::Status::FAILED) help = texture_pack::failure_text();
                if (downloading) help = "Press A twice to pause the download; it continues where it stopped.";
                if (installed) help = "Venomalia's HD texture pack is installed. Press A to open its folder.";
                rows.push_back({"Texture pack", {}, {}, {}, help, false,
                                [installed, downloading] {
                                    if (installed) {
                                        open_folder(player_folder::path() / "TexturePacks");
                                    } else if (downloading) {
                                        if (g_confirm_quit) {
                                            texture_pack::cancel_download();
                                            g_confirm_quit = false;
                                        } else {
                                            g_confirm_quit = true;
                                        }
                                    } else {
                                        texture_pack::start_download();
                                    }
                                },
                                texture_pack::status_text(), downloading ? "Press A again to pause" : ""});
                if (installed) {
                    rows.push_back({"HD textures", {"Off", "On"}, [] { return texture_pack::enabled() ? 1 : 0; },
                                    [](int i) { texture_pack::set_enabled(i == 1); },
                                    "Switches the HD texture pack on or off; it changes as soon as the game "
                                    "goes on. Pack by Venomalia."});
                } else {
                    rows.push_back({"HD textures", {}, {}, {},
                                    "Download the texture pack above first; then this switches it on or off.", false,
                                    [] {}, "Download the pack first"});
                }
                rows.push_back({"Credits", {}, {}, {},
                                "\"Venomalia's Mario Party 5 Texture Pack\" by Venomalia, from Emulation King. It is "
                                "their work, not ours, and is only downloaded when you ask.",
                                false, [] {}, "Pack by Venomalia"});
            }
            break;
        }
        case Tab::ONLINE: {
            namespace lobby = netplay::lobby;
            auto info = [&rows](std::string label, std::string value, std::string help,
                                std::function<void()> action = [] {}, std::string confirm = "") {
                rows.push_back({std::move(label), {}, {}, {}, std::move(help), false, std::move(action),
                                std::move(value), std::move(confirm)});
            };
            if (netplay::session::active()) {
                section(rows, "Online match");
                const bool hosting = netplay::local_player() == 0;
                info("You play as", "Player " + std::to_string(netplay::local_player() + 1),
                     hosting ? "You are hosting this online match." : "You are in an online match.");
                // Ends the match for this PC and resets its game to normal play (restart_options):
                // the others are told at once (netplay::leave on the way out).
                info(hosting ? "Quit online match" : "Leave match", "Press A",
                     hosting ? "Ends the online match for everyone and resets your game. The other players "
                               "are told the host disconnected."
                             : "Leaves the online match and resets your game. The others are told you left and "
                               "play on without you.",
                     [] {
                         if (g_confirm_quit) {
                             g_quit = true;
                             g_restart = true;
                             close_menu();
                         } else {
                             g_confirm_quit = true;
                         }
                     },
                     hosting ? "Press A again to quit" : "Press A again to leave");
                break;
            }
            lobby::start();
            const lobby::View v = lobby::view();
            if (!v.notice.empty()) info("Latest", v.notice, "What happened last in online play.");
            // Windows Firewall (netplay/firewall.h): on top while it keeps other players out, else
            // under "You".
            namespace firewall = netplay::firewall;
            const firewall::Status fw = firewall::status();
            const bool fw_problem = fw.state == firewall::State::BLOCKED || fw.state == firewall::State::BLOCK_ALL ||
                                    fw.state == firewall::State::ASKING || !fw.note.empty();
            auto firewall_row = [&info, &fw] {
                std::string help;
                switch (fw.state) {
                    case firewall::State::BLOCKED:
                        help = "Other players cannot reach this game on " + fw.networks +
                               " networks. Press A, then Yes in Windows' prompt, to allow this game (only its "
                               "online traffic).";
                        break;
                    case firewall::State::BLOCK_ALL:
                        help = "Windows Firewall blocks all incoming connections on " + fw.networks +
                               " networks. Untick that in Windows Security > Firewall & network protection.";
                        break;
                    case firewall::State::ASKING:
                        help = "Choose Yes in Windows' prompt (it may be blinking on the taskbar).";
                        break;
                    case firewall::State::FIREWALL_OFF:
                        help = "Windows Firewall is off on this network (or another firewall replaces it).";
                        break;
                    case firewall::State::UNKNOWN:
                        help = "The game could not read Windows Firewall's settings. Press A to allow this game "
                               "anyway (Windows asks first).";
                        break;
                    default:
                        help = "Windows Firewall lets other players reach this game on " + fw.networks +
                               " networks.";
                        break;
                }
                if (!fw.note.empty()) help = fw.note + " " + help;
                const bool can_allow = fw.state == firewall::State::BLOCKED || fw.state == firewall::State::UNKNOWN;
                info("Windows Firewall", firewall::status_text(fw), help, [can_allow] {
                    if (can_allow) firewall::allow();
                });
            };
            if (fw_problem) firewall_row();
            auto ping_text = [](int ms) { return ms < 0 ? std::string() : "  -  " + std::to_string(ms) + " ms"; };
            if (v.role == lobby::Role::HOSTING) {
                section(rows, "Your lobby (open)");
                info("Player 1", v.my_name + " (you, host)", "You host: the match uses your game's rules.");
                for (size_t p = 1; p < 4; ++p) {
                    const std::string label = "Player " + std::to_string(p + 1);
                    if (p < v.members.size()) {
                        info(label, v.members[p].name + ping_text(v.members[p].ping_ms),
                             "Joined. The number is the time between your PCs: under 80 ms is smooth.");
                    } else {
                        info(label, "Open",
                             "Waiting for a friend to join (they see your lobby in their Online tab). Up to 4 players; "
                             "the match can start with 2.");
                    }
                }
                section(rows, "Match");
                const bool ready = v.members.size() > 1;
                info("Start the match", ready ? "Press A" : "Waiting for a player",
                     "Every player's game restarts together into the match (a few seconds). Ports nobody joined "
                     "stay empty: choose computer players for them in the game. Press A twice.",
                     [ready] {
                         if (!ready) return;
                         if (g_confirm_quit) {
                             netplay::lobby::start_match();
                             g_confirm_quit = false;
                         } else {
                             g_confirm_quit = true;
                         }
                     },
                     "Press A again to start");
                {
                    const std::string mine = netplay::lobby::my_addresses();
                    info("Your addresses", mine.empty() ? std::string("None found") : mine,
                         "Friends on Tailscale, ZeroTier or your home network can type one of these in \"Join by "
                         "address\" (the 100.x one for Tailscale). Press A to copy the first.",
                         [mine] {
                             const std::string first = mine.substr(0, mine.find_first_of(", "));
                             if (!first.empty()) SDL_SetClipboardText(first.c_str());
                         });
                }
                info("Close the lobby", "Press A", "Closes the lobby; a friend who joined goes back.",
                     [] { netplay::lobby::close_lobby(); });
                section(rows, "Everyone plays with your");
                info("Fast board movement", S().fast_board_movement ? "On" : "Off",
                     "Game rules come from the host. Display settings (aspect ratio, resolution, ...) stay each "
                     "player's own.");
                break;
            }
            if (v.role == lobby::Role::JOINING || v.role == lobby::Role::JOINED) {
                const std::string lobby_title = v.lobby_host_name.empty() ? std::string("Joining a lobby")
                                                                          : v.lobby_host_name + "'s lobby";
                section(rows, lobby_title.c_str());
                for (size_t p = 0; p < v.members.size(); ++p) {
                    const auto& m = v.members[p];
                    const bool me = m.code == v.my_code;
                    std::string value = m.name;
                    if (p == 0) value += " (host)" + ping_text(m.ping_ms);
                    else if (me) value += " (you)";
                    info("Player " + std::to_string(p + 1), value,
                         p == 0 ? "The host starts the match." : "Your controller plays as this player.");
                }
                info("Status", v.role == lobby::Role::JOINING ? "Joining..." : "Waiting for the host to start",
                     "When the host starts, your game restarts into the match by itself.");
                info("Leave the lobby", "Press A", "Goes back to your friends list.", [] { netplay::lobby::leave(); });
                break;
            }
            section(rows, "Play online");
            info("Host a lobby", "Press A",
                 "Opens a lobby your friends can see and join. You pick when the match starts.",
                 [] { netplay::lobby::host_lobby(); });
            // Friends first, then other players found on this network.
            auto seen_of = [&v](const std::string& code) -> const lobby::Seen* {
                for (const auto& s : v.seen) {
                    if (s.code == code) return &s;
                }
                return nullptr;
            };
            int online = 0;
            std::vector<Row> friend_rows;
            for (const auto& f : v.friends) {
                const lobby::Seen* s = seen_of(f.code);
                online += s != nullptr;
                const std::string name = f.name.empty() ? f.code : f.name;
                const std::string code = f.code;
                Row r;
                r.label = name;
                if (s != nullptr && s->lobby_open) {
                    r.help = "Your friend has a lobby open. Press A to join it.";
                    r.action = [code] { netplay::lobby::join(code); };
                    r.action_value = "In a lobby  -  Join";
                } else if (s != nullptr) {
                    r.help = s->internet ? "Online right now (no lobby open)." : "Playing on your network right now (no lobby open).";
                    r.action = [] {};
                    r.action_value = s->internet ? "Online" : "Online (this network)";
                } else {
                    r.help = "Not playing right now (their game is closed or not in the Online tab). Press A twice "
                             "to remove them.";
                    r.action = [code] {
                        if (g_confirm_quit) {
                            netplay::lobby::remove_friend(code);
                            g_confirm_quit = false;
                        } else {
                            g_confirm_quit = true;
                        }
                    };
                    r.action_value = "Offline";
                    r.confirm_value = "Press A again to remove";
                }
                friend_rows.push_back(std::move(r));
            }
            const std::string friends_title = "Friends (" + std::to_string(online) + " online)";
            section(rows, friends_title.c_str());
            for (auto& r : friend_rows) rows.push_back(std::move(r));
            for (const auto& s : v.seen) {
                bool is_friend = false;
                for (const auto& f : v.friends) is_friend |= f.code == s.code;
                if (is_friend) continue;
                const std::string code = s.code;
                if (s.lobby_open) {
                    info(s.name, "On this network  -  Join",
                         "A player on your network has a lobby open. Press A to join it.",
                         [code] { netplay::lobby::join(code); });
                } else {
                    info(s.name, "On this network  -  Add", "A player on your network. Press A to add them as a friend.",
                         [code] { netplay::lobby::add_friend(code); });
                }
            }
            const bool typing_code = g_text.target == TextFor::FRIEND_CODE;
            info("Add a friend", typing_code ? g_text.text + "_" : std::string("Enter a friend code"),
                 typing_code ? "Type the code (MP5-XXXX-XXXX), Enter to add, Esc to cancel."
                             : "Type a friend's code (they find theirs below). Players on your home network show up "
                               "by themselves.",
                 [] { begin_typing(TextFor::FRIEND_CODE, ""); });
            const bool typing_address = g_text.target == TextFor::ADDRESS;
            info("Join by address",
                 typing_address ? g_text.text + "_"
                                : (g_address_error.empty() ? std::string("Type the host's address") : g_address_error),
                 typing_address
                     ? "Type the host's address (like 100.101.102.103), Enter to join, Esc to cancel. Ctrl+V pastes."
                     : "For Tailscale, ZeroTier or a port-forwarded host: join a lobby by the host's address. The host "
                       "opens a lobby and reads theirs under \"Your addresses\" below.",
                 [] {
                     g_address_error.clear();
                     begin_typing(TextFor::ADDRESS, g_last_address);
                 });
            section(rows, "You");
            const bool typing_name = g_text.target == TextFor::NAME;
            info("Your name", typing_name ? g_text.text + "_" : v.my_name,
                 typing_name ? "Type your name, Enter to save, Esc to cancel."
                             : "The name your friends see. Press A to change it.",
                 [name = v.my_name] { begin_typing(TextFor::NAME, name); });
            info("Your friend code", v.my_code, "Give this code to friends so they can add you. Press A to copy it.",
                 [code = v.my_code] { SDL_SetClipboardText(code.c_str()); });
            {
                const std::string mine = netplay::lobby::my_addresses();
                info("Your addresses", mine.empty() ? std::string("None found") : mine,
                     "What a friend types in \"Join by address\" to join your lobby. With Tailscale use the 100.x "
                     "one (shown first). Press A to copy the first.",
                     [mine] {
                         const std::string first = mine.substr(0, mine.find_first_of(", "));
                         if (!first.empty()) SDL_SetClipboardText(first.c_str());
                     });
            }
            if (!fw_problem) firewall_row();
            info("Online server", v.server_state, "Friends anywhere are found through the online server. If it is "
                 "not reachable, players on your home network still show up.");
            break;
        }
        case Tab::CONTROLS: {
            section(rows, "Controller");
            rows.push_back({"Rumble", {"Off", "On"}, [] { return S().rumble ? 1 : 0; },
                            [](int i) { S().rumble = i == 1; },
                            "Controller vibration, where the game uses it."});
            rows.push_back({"Input in the background", {"Off", "On"},
                            [] { return S().background_input ? 1 : 0; },
                            [](int i) {
                                S().background_input = i == 1;
                                aurora_set_background_input(S().background_input);
                            },
                            "Lets controllers keep playing while another window is in front."});
            // Every GameCube control and PC hotkey: A, then the key or controller button
            // (input/bindings.h).
            for (int action = 0; action < bindings::ACTION_COUNT; ++action) {
                if (action == 0) section(rows, "GameCube controller");
                if (action == bindings::FIRST_HOTKEY) section(rows, "Hotkeys");
                const bool waiting = bindings::capture_action() == action;
                const std::string value = waiting ? "Press a key or button..."
                                                  : "Key " + bindings::key_text(action) + "   |   Pad " +
                                                        bindings::pad_text(action);
                rows.push_back({bindings::label(action), {}, {}, {},
                                bindings::is_hotkey(action)
                                    ? "Press A, then the key or controller button for this hotkey. Esc cancels; "
                                      "Backspace clears the key. Hotkeys work from the keyboard and a controller."
                                    : "Press A, then the key or controller button (or stick or trigger) for this "
                                      "GameCube control. Esc cancels; Backspace clears the key. The keyboard plays "
                                      "while no controller is connected.",
                                false, [action] { bindings::begin_capture(action); }, value});
            }
            rows.push_back({"Reset controls", {}, {}, {},
                            "Puts every key and controller button back to how they started (A twice).", false,
                            [] {
                                if (g_confirm_quit) {
                                    bindings::reset_all();
                                    g_confirm_quit = false;
                                } else {
                                    g_confirm_quit = true;
                                }
                            },
                            "Press A", "Press A again to reset"});
            break;
        }
        case Tab::SAVES: {
            const auto card = player_folder::path() / "USA" / "Card A";
            // Counted at most once a second: the rows are built several times a frame.
            static int files = 0;
            static std::chrono::steady_clock::time_point counted_at;
            if (std::chrono::steady_clock::now() - counted_at > std::chrono::seconds(1)) {
                counted_at = std::chrono::steady_clock::now();
                files = 0;
                std::error_code error;
                for (const auto& entry : std::filesystem::directory_iterator(card, error)) {
                    files += entry.path().extension() == ".gci";
                }
            }
            const std::string summary = std::to_string(files) + (files == 1 ? " save file" : " save files");
            section(rows, "Memory card");
            rows.push_back({"Memory card (slot A)", {}, {}, {},
                            "Your saves are kept beside the game, in its user folder (USA/Card A), one .gci file "
                            "each. Press A to open that folder; copy it to back them up.",
                            false, [card] { open_folder(card); }, summary});
            rows.push_back({"Unlock everything", {}, {}, {},
                            "Unlocks all mini-games, modes, Bowser's board, Very Hard and every Super Duel part on "
                            "the save in use, with the game's own developer function. The game keeps it the next "
                            "time it saves. Cannot be undone.",
                            false,
                            [] {
                                if (game_actions::unlock_done()) return;
                                if (g_confirm_quit) {
                                    game_actions::request_unlock_everything();
                                    g_confirm_quit = false;
                                } else {
                                    g_confirm_quit = true;
                                }
                            },
                            game_actions::unlock_done() ? "Done" : "Press A", "Press A again to unlock"});
            // One save state: each save replaces the one before (the folder never grows). The file
            // is read at most once a second: the rows are built several times a frame.
            static std::string described;
            static std::chrono::steady_clock::time_point described_at;
            if (std::chrono::steady_clock::now() - described_at > std::chrono::seconds(1)) {
                described_at = std::chrono::steady_clock::now();
                described = save_state::describe_slot();
            }
            const bool empty = described == "Empty";
            section(rows, "Save state");
            rows.push_back({"Save state", {}, {}, {},
                            "Saves the game exactly as it is now (F5 does the same while playing). There is one "
                            "save state: saving replaces the one before, so it never takes more room.",
                            false,
                            [] {
                                save_state::request_save();
                                close_menu();
                            },
                            empty ? "Press A" : "Replace " + described});
            rows.push_back({"Load state", {}, {}, {},
                            "Goes back to the moment you saved (F8 does the same while playing). A save state only "
                            "loads in the build of the game that made it.",
                            false,
                            [empty] {
                                if (empty) return;
                                save_state::request_load();
                                close_menu();
                            },
                            empty ? "No save state yet" : described});
            break;
        }
        case Tab::UPDATES: {
            // docs/RELEASE_PLAN.md: checked at launch; a newer version downloads and the game
            // closes, updates its folder (saves and settings stay) and starts again.
            const updater::Status u = updater::status();
            section(rows, "This copy");
            rows.push_back({"Version", {}, {}, {}, "The version of Mario Party 5 PC in this folder.", false, [] {},
                            updater::current_version()});
            rows.push_back({"Last checked", {}, {}, {}, "When this copy last asked GitHub for a newer version.",
                            false, [] {}, u.last_checked.empty() ? "Never" : u.last_checked});
            section(rows, "On GitHub");
            std::string newest;
            switch (u.state) {
                case updater::State::NOT_SET_UP: newest = "Not set up yet"; break;
                case updater::State::IDLE: newest = "Not checked yet"; break;
                case updater::State::CHECKING: newest = "Checking..."; break;
                case updater::State::UP_TO_DATE: newest = u.newest + " (up to date)"; break;
                case updater::State::AVAILABLE: newest = u.newest + " available"; break;
                case updater::State::DOWNLOADING: {
                    char t[64];
                    if (u.total > 0) {
                        std::snprintf(t, sizeof(t), "Downloading %s: %u%%", u.newest.c_str(),
                                      static_cast<unsigned>(u.downloaded * 100 / u.total));
                    } else {
                        std::snprintf(t, sizeof(t), "Downloading %s: %llu MB", u.newest.c_str(),
                                      static_cast<unsigned long long>(u.downloaded >> 20));
                    }
                    newest = t;
                    break;
                }
                case updater::State::READY:
                    newest = netplay::session::active() ? u.newest + ": after this online match"
                                                        : u.newest + ": updating now";
                    break;
                case updater::State::FAILED:
                    newest = u.error.find("no release") != std::string::npos ? "No release yet" : "Could not check";
                    break;
            }
            rows.push_back({"Newest version", {}, {}, {},
                            u.state == updater::State::NOT_SET_UP
                                ? "Updates come from this game's GitHub page, which is not public yet."
                            : u.state == updater::State::FAILED ? "It did not work: " + u.error + "."
                                                                 : "The newest version on this game's GitHub page.",
                            false, [] {}, newest});
            if (!u.notes.empty()) {
                std::string notes = u.notes;
                for (char& ch : notes) {
                    if (ch == '\r' || ch == '\n' || ch == '#' || ch == '*') ch = ' ';
                }
                rows.push_back({"What's new", {}, {}, {}, notes, false, [] {}, u.newest});
            }
            if (u.state == updater::State::AVAILABLE) {
                rows.push_back({"Update now", {}, {}, {},
                                "Downloads the new version. The game then closes, updates this folder (your saves "
                                "and settings stay) and starts again.",
                                false,
                                [] {
                                    if (g_confirm_quit) {
                                        updater::download();
                                        g_confirm_quit = false;
                                    } else {
                                        g_confirm_quit = true;
                                    }
                                },
                                "Press A twice", "Press A again to update"});
            }
            rows.push_back({"Check for updates", {}, {}, {},
                            "Asks GitHub now. A newer version shows here with \"Update now\"; nothing downloads "
                            "until you choose it.",
                            false, [] { updater::check(false); }, "Press A"});
            rows.push_back({"Check at launch", {"Off", "On"}, [] { return S().check_updates_at_launch ? 1 : 0; },
                            [](int i) { S().check_updates_at_launch = i == 1; },
                            "Asks GitHub each time the game starts. A newer version is only shown (a badge on "
                            "this tab and a notice); you update with \"Update now\"."});
            break;
        }
        case Tab::QUIT: {
            rows.push_back({"Quit the game", {}, {}, {},
                            "Closes Mario Party 5. Anything not saved in the game is lost.", false,
                            [] {
                                if (g_confirm_quit) {
                                    g_quit = true;
                                    close_menu();
                                } else {
                                    g_confirm_quit = true;
                                }
                            },
                            ""});
            rows.push_back({"Reset the game", {}, {}, {},
                            "Starts Mario Party 5 again from the beginning, like the console's Reset button. "
                            "Anything not saved in the game is lost.",
                            false,
                            [] {
                                if (g_confirm_quit) {
                                    g_quit = true;
                                    g_restart = true;
                                    close_menu();
                                } else {
                                    g_confirm_quit = true;
                                }
                            },
                            "", "Press A again to reset"});
            break;
        }
        default:
            break;
    }
    // An online session (netplay/session.h): what the host decides for everyone, and what would
    // change the game on this PC only, cannot be changed here.
    if (netplay::session::active()) {
        for (Row& row : rows) {
            if (row.label == "Memory card (slot A)") {
                row.action = [] { open_folder(netplay::session::folder() / "USA" / "Card A"); };
                row.action_value = "Online session copy";
                row.help = "Online play uses a copy of the host's memory card, so your own saves are not "
                           "changed. Press A to open the session's card folder.";
                continue;
            }
            const bool from_host = row.label == "Fast board movement";
            const bool off = row.label == "Fast-forward speed" || row.label == "Unlock everything" ||
                             row.label == "Save state" || row.label == "Load state";
            if (!from_host && !off) continue;
            row.choices.clear();
            row.action = [] {};
            row.action_value = from_host ? netplay::session::HOST_TEXT : netplay::session::LOCKED_TEXT;
            row.confirm_value.clear();
            row.help = (from_host ? "Online play: the host's choice applies to every player, so that every "
                                    "PC computes the same game. "
                                  : "Off in online play: it would change the game on this PC only. ") +
                       row.help;
        }
    }
    return rows;
}

void close_menu() {
    g_open = false;
    g_confirm_quit = false;
    if (g_dirty) {
        settings::save(S());
        g_dirty = false;
    }
}

void change_value(int delta) {
    const std::vector<Row> rows = build_rows(current_tab());
    if (rows.empty()) return;
    const Row& row = rows[std::clamp(g_row, 0, static_cast<int>(rows.size()) - 1)];
    if (row.header) return;
    if (row.choices.empty()) {  // an action, on A
        if (delta == 0 && row.action) row.action();
        return;
    }
    const int count = static_cast<int>(row.choices.size());
    const int next = delta == 0 ? (row.get() + 1) % count : std::clamp(row.get() + delta, 0, count - 1);
    if (next != row.get()) {
        row.set(next);
        g_dirty = true;
    }
}

// ---------------------------------------------------------------- drawing

constexpr float DESIGN_W = 1600.0f;
constexpr float DESIGN_H = 1200.0f;

struct Canvas {
    ImDrawList* dl;
    float s;   // design units -> pixels
    ImVec2 o;  // origin
    ImVec2 P(float x, float y) const { return ImVec2(o.x + x * s, o.y + y * s); }
};

ImU32 Rgba(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }

ImU32 Lerp(ImU32 a, ImU32 b, float t) {
    const ImVec4 x = ImGui::ColorConvertU32ToFloat4(a);
    const ImVec4 y = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::ColorConvertFloat4ToU32(
        ImVec4(x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t, x.z + (y.z - x.z) * t, x.w + (y.w - x.w) * t));
}

ImFont* font_or_default(ImFont* font) { return font != nullptr ? font : ImGui::GetFont(); }

void Star(const Canvas& c, float cx, float cy, float r, ImU32 fill, ImU32 outline = 0) {
    ImVec2 pts[10];
    for (int i = 0; i < 10; ++i) {
        const float rr = (i % 2 == 0) ? r : r * 0.45f;
        const float a = (-90.0f + i * 36.0f) * 3.14159265f / 180.0f;
        pts[i] = c.P(cx + rr * std::cos(a), cy + rr * std::sin(a));
    }
    c.dl->AddConcavePolyFilled(pts, 10, fill);
    if (outline) c.dl->AddPolyline(pts, 10, outline, ImDrawFlags_Closed, 2.0f * c.s);
}

void GradientRounded(const Canvas& c, float x0, float y0, float x1, float y1, float r, ImU32 top, ImU32 bottom) {
    constexpr int SLICES = 24;
    const ImVec2 a = c.P(x0, y0), b = c.P(x1, y1);
    for (int i = 0; i < SLICES; ++i) {
        const float t0 = static_cast<float>(i) / SLICES, t1 = static_cast<float>(i + 1) / SLICES;
        c.dl->PushClipRect(ImVec2(a.x, a.y + (b.y - a.y) * t0), ImVec2(b.x, a.y + (b.y - a.y) * t1 + 1), true);
        c.dl->AddRectFilled(a, b, Lerp(top, bottom, (t0 + t1) * 0.5f), r * c.s);
        c.dl->PopClipRect();
    }
}

// align: 0 left, 1 centre, 2 right; y is the vertical centre.
void Text(const Canvas& c, ImFont* font, float size, float x, float y, const char* text, ImU32 color, int align = 0,
          bool shadow = true) {
    font = font_or_default(font);
    const float px = size * c.s;
    const ImVec2 ts = font->CalcTextSizeA(px, FLT_MAX, 0.0f, text);
    ImVec2 p = c.P(x, y);
    p.y -= ts.y * 0.5f;
    if (align == 1) p.x -= ts.x * 0.5f;
    else if (align == 2) p.x -= ts.x;
    if (shadow) c.dl->AddText(font, px, ImVec2(p.x + 3 * c.s, p.y + 3 * c.s), Rgba(20, 8, 40, 220), text);
    c.dl->AddText(font, px, p, color, text);
}

float TextWidth(const Canvas& c, ImFont* font, float size, const char* text) {
    return font_or_default(font)->CalcTextSizeA(size * c.s, FLT_MAX, 0.0f, text).x / c.s;
}

void OutlinedText(const Canvas& c, ImFont* font, float size, float x, float y, const char* text, ImU32 fill,
                  ImU32 outline, float thickness) {
    for (int i = 0; i < 16; ++i) {
        const float a = i * 3.14159265f / 8.0f;
        Text(c, font, size, x + std::cos(a) * thickness, y + std::sin(a) * thickness, text, outline, 1, false);
    }
    Text(c, font, size, x, y, text, fill, 1, false);
}

void PurpleWindow(const Canvas& c, float x0, float y0, float x1, float y1, float r = 14) {
    c.dl->AddRectFilled(c.P(x0 + 6, y0 + 8), c.P(x1 + 6, y1 + 8), Rgba(0, 0, 0, 110), r * c.s);
    GradientRounded(c, x0, y0, x1, y1, r, Rgba(84, 40, 150), Rgba(52, 20, 112));
    if (style2()) {  // a soft gloss over the top, as MP5's own windows have
        GradientRounded(c, x0 + 4, y0 + 4, x1 - 4, y0 + std::min(70.0f, (y1 - y0) * 0.4f), r - 4,
                        Rgba(255, 255, 255, 34), Rgba(255, 255, 255, 0));
    }
    c.dl->AddRect(c.P(x0, y0), c.P(x1, y1), Rgba(235, 235, 245), r * c.s, 0, 5 * c.s);
    c.dl->AddRect(c.P(x0 + 7, y0 + 7), c.P(x1 - 7, y1 - 7), Rgba(150, 140, 190, 150), (r - 6) * c.s, 0, 2 * c.s);
}

// A soft golden glow around a rounded rectangle (style 2's cursor).
void Glow(const Canvas& c, float x0, float y0, float x1, float y1, float r, int alpha) {
    for (int k = 1; k <= 5; ++k) {
        const float g = static_cast<float>(k) * 3.0f;
        c.dl->AddRect(c.P(x0 - g, y0 - g), c.P(x1 + g, y1 + g), Rgba(255, 210, 60, alpha / k), (r + g) * c.s, 0,
                      3.0f * c.s);
    }
}

void BlueStarPanel(const Canvas& c, float x0, float y0, float x1, float y1, bool selected) {
    const float r = 12;
    GradientRounded(c, x0, y0, x1, y1, r, selected ? Rgba(40, 90, 235) : Rgba(26, 46, 160),
                    selected ? Rgba(20, 40, 170) : Rgba(14, 24, 110));
    const float w = x1 - x0, h = y1 - y0;
    Star(c, x0 + 0.12f * w, y0 + 0.30f * h, 9, Rgba(110, 150, 255, 90));
    Star(c, x0 + 0.88f * w, y0 + 0.70f * h, 8, Rgba(110, 150, 255, 90));
    Star(c, x0 + 0.93f * w, y0 + 0.25f * h, 6, Rgba(110, 150, 255, 90));
    Star(c, x0 + 0.06f * w, y0 + 0.78f * h, 6, Rgba(110, 150, 255, 90));
    c.dl->AddRect(c.P(x0, y0), c.P(x1, y1), selected ? Rgba(255, 215, 60) : Rgba(120, 150, 235), r * c.s, 0,
                  (selected ? 5.0f : 3.0f) * c.s);
}

void Capsule(const Canvas& c, float x0, float y0, float x1, float y1, const char* label) {
    const float r = (y1 - y0) * 0.5f;
    c.dl->AddRectFilled(c.P(x0 + 5, y0 + 8), c.P(x1 + 5, y1 + 8), Rgba(0, 0, 0, 120), r * c.s);
    c.dl->AddRectFilled(c.P(x0, y0), c.P(x1, y1), Rgba(0, 70, 240), r * c.s);
    c.dl->AddRectFilled(c.P(x0 + 8, y0 + 6), c.P(x1 - 8, y0 + (y1 - y0) * 0.5f), Rgba(60, 130, 255), (r - 8) * c.s);
    c.dl->AddRectFilled(c.P(x0 + 22, y0 + 16), c.P(x1 - 22, y1 - 16), Rgba(250, 232, 160), 10 * c.s);
    for (float fx : {0.1f, 0.25f, 0.42f, 0.6f, 0.77f, 0.9f}) {
        Star(c, x0 + fx * (x1 - x0), (y0 + y1) * 0.5f, 20, Rgba(232, 214, 142));
    }
    OutlinedText(c, g_title_font, 72, (x0 + x1) * 0.5f, (y0 + y1) * 0.5f + 2, label, Rgba(40, 170, 255),
                 Rgba(10, 30, 120), 4.0f);
}

void PadButton(const Canvas& c, float cx, float cy, float r, ImU32 color, const char* label, ImU32 label_color) {
    c.dl->AddCircleFilled(c.P(cx, cy + 3), r * c.s, Rgba(0, 0, 0, 140));
    c.dl->AddCircleFilled(c.P(cx, cy), r * c.s, color);
    c.dl->AddCircle(c.P(cx, cy), r * c.s, Rgba(255, 255, 255, 230), 0, 2 * c.s);
    Text(c, g_bold_font, r * 1.15f, cx, cy + 1, label, label_color, 1, false);
}

float StartButton(const Canvas& c, float x, float cy) {
    c.dl->AddRectFilled(c.P(x, cy - 17), c.P(x + 84, cy + 20), Rgba(0, 0, 0, 140), 18 * c.s);
    c.dl->AddRectFilled(c.P(x, cy - 20), c.P(x + 84, cy + 17), Rgba(225, 225, 230), 18 * c.s);
    c.dl->AddRect(c.P(x, cy - 20), c.P(x + 84, cy + 17), Rgba(255, 255, 255), 18 * c.s, 0, 2 * c.s);
    Text(c, g_bold_font, 26, x + 42, cy, "START", Rgba(60, 60, 60), 1, false);
    return 84;
}

Canvas make_canvas() {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    Canvas c{ImGui::GetForegroundDrawList(), std::min(display.x / DESIGN_W, display.y / DESIGN_H), {}};
    c.o = ImVec2((display.x - DESIGN_W * c.s) * 0.5f, (display.y - DESIGN_H * c.s) * 0.5f);
    return c;
}

// Remembers a box (design units) the mouse can point at.
void hit(const Canvas& c, float x0, float y0, float x1, float y1, HitKind kind, int index = 0) {
    g_hits.push_back({c.P(x0, y0), c.P(x1, y1), kind, index});
}

// Splits `text` into lines no wider than `width` design units.
std::vector<std::string> wrap(const Canvas& c, const std::string& text, float size, float width) {
    std::vector<std::string> lines(1);
    size_t pos = 0;
    while (pos < text.size()) {
        size_t next = text.find(' ', pos);
        if (next == std::string::npos) next = text.size();
        const std::string word = text.substr(pos, next - pos);
        const std::string trial = lines.back().empty() ? word : lines.back() + " " + word;
        if (!lines.back().empty() && TextWidth(c, g_text_font, size, trial.c_str()) > width) {
            lines.push_back(word);
        } else {
            lines.back() = trial;
        }
        pos = next + 1;
    }
    return lines;
}

void draw_dialog() {
    const Canvas c = make_canvas();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    c.dl->AddRectFilled(ImVec2(0, 0), display, Rgba(10, 5, 30, 170));
    Capsule(c, 470, 150, 1130, 260, "Online");
    PurpleWindow(c, 420, 300, 1180, 900);
    Star(c, 800, 370, 34, Rgba(255, 214, 40), Rgba(150, 90, 0));
    Text(c, g_bold_font, 52, 800, 440, g_dialog.title.c_str(), Rgba(255, 225, 80), 1);
    const auto lines = wrap(c, g_dialog.text, 32, 660.0f);
    for (size_t i = 0; i < lines.size() && i < 3; ++i) {
        Text(c, g_text_font, 32, 800, 510.0f + 40.0f * static_cast<float>(i), lines[i].c_str(), Rgba(255, 255, 255), 1);
    }
    const char* choices[2] = {"Reset the game", "Quit the game"};
    for (int i = 0; i < 2; ++i) {
        const float y = 670.0f + i * 90.0f;
        const bool sel = i == g_dialog.choice;
        hit(c, 520, y - 4, 1080, y + 60, HitKind::DIALOG_CHOICE, i);
        if (sel) {
            Glow(c, 520, y - 4, 1080, y + 60, 14, 120);
            GradientRounded(c, 520, y - 4, 1080, y + 60, 14, Rgba(150, 105, 235, 235), Rgba(105, 62, 195, 235));
            c.dl->AddRect(c.P(520, y - 4), c.P(1080, y + 60), Rgba(255, 215, 60), 14 * c.s, 0, 3 * c.s);
            Star(c, 490, y + 28, 22, Rgba(255, 214, 40), Rgba(150, 90, 0));
        } else {
            c.dl->AddRectFilled(c.P(520, y - 4), c.P(1080, y + 60), Rgba(255, 255, 255, 14), 14 * c.s);
        }
        Text(c, g_bold_font, 40, 800, y + 28, choices[i], sel ? Rgba(255, 225, 80) : Rgba(230, 225, 250), 1);
    }
    const float hy = 960;
    PadButton(c, 720, hy, 22, Rgba(60, 170, 60), "A", Rgba(255, 255, 255));
    Text(c, g_text_font, 32, 750, hy, "Choose", Rgba(255, 255, 255));
}

void draw_menu() {
    g_hits.clear();
    if (g_dialog.active) {
        draw_dialog();
        return;
    }
    const Canvas c = make_canvas();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    c.dl->AddRectFilled(ImVec2(0, 0), display, Rgba(10, 5, 30, 150));  // dim the paused game

    Capsule(c, 470, 40, 1130, 150, "PC Settings");

    const std::vector<Tab> tabs = visible_tabs();
    for (int i = 0; i < static_cast<int>(tabs.size()); ++i) {
        const float y = 200.0f + i * 92.0f;
        const bool sel = i == g_tab;
        const float shift = style2() && sel ? 14.0f : 0.0f;  // the chosen tab steps out
        hit(c, 60, y, 434, y + 76, HitKind::TAB, i);
        if (style2() && sel) Glow(c, 60 + shift, y, 420 + shift, y + 76, 12, 150);
        BlueStarPanel(c, 60 + shift, y, 420 + shift, y + 76, sel);
        const ImU32 tab_text = sel ? Rgba(255, 240, 120) : style2() ? Rgba(210, 220, 255) : Rgba(255, 255, 255);
        Text(c, g_bold_font, 44, 240 + shift, y + 38, tab_name(tabs[i]), tab_text, 1);
        if (tabs[i] == Tab::UPDATES && updater::status().state == updater::State::AVAILABLE) {
            // A newer version is waiting: a "NEW" badge on the tab's right end.
            const float bx = 352 + shift, by = y + 14;
            GradientRounded(c, bx, by, bx + 60, by + 30, 15, Rgba(255, 90, 70), Rgba(210, 40, 40));
            c.dl->AddRect(c.P(bx, by), c.P(bx + 60, by + 30), Rgba(255, 230, 120), 15 * c.s, 0, 2 * c.s);
            Text(c, g_bold_font, 22, bx + 30, by + 15, "NEW", Rgba(255, 255, 255), 1);
        }
    }
    if (!g_in_list) Star(c, 38, 200.0f + g_tab * 92.0f + 38, 26, Rgba(255, 214, 40), Rgba(150, 90, 0));

    PurpleWindow(c, 470, 190, 1120, 262);
    Text(c, g_bold_font, 46, 500, 226, tab_name(current_tab()), Rgba(255, 255, 255));
    PadButton(c, 1010, 226, 18, Rgba(200, 200, 200), "L", Rgba(60, 60, 60));
    PadButton(c, 1055, 226, 18, Rgba(200, 200, 200), "R", Rgba(60, 60, 60));
    hit(c, 988, 204, 1032, 248, HitKind::TAB_PREV);
    hit(c, 1033, 204, 1077, 248, HitKind::TAB_NEXT);

    PurpleWindow(c, 470, 278, 1540, 900);
    const std::vector<Row> rows = build_rows(current_tab());
    const int sel_row = rows.empty() ? -1 : std::clamp(g_row, 0, static_cast<int>(rows.size()) - 1);
    // Nine rows show at a time; the list scrolls only as far as it must to keep the chosen one in
    // view (re-centring would move rows under a still mouse pointer, which then chooses another).
    constexpr int VISIBLE_ROWS = 9;
    const int row_count = static_cast<int>(rows.size());
    if (sel_row >= 0 && sel_row < g_first_row) g_first_row = sel_row;
    if (sel_row >= g_first_row + VISIBLE_ROWS) g_first_row = sel_row - VISIBLE_ROWS + 1;
    if (sel_row == 1 && rows[0].header) g_first_row = 0;  // show the first section's title
    g_first_row = std::clamp(g_first_row, 0, std::max(0, row_count - VISIBLE_ROWS));
    const int first_row = g_first_row;
    if (first_row > 0) {
        c.dl->AddTriangleFilled(c.P(1005, 298), c.P(1035, 298), c.P(1020, 284), Rgba(255, 225, 80));
        hit(c, 985, 276, 1055, 306, HitKind::SCROLL_UP);
    }
    if (first_row + VISIBLE_ROWS < row_count) {
        c.dl->AddTriangleFilled(c.P(1005, 880), c.P(1035, 880), c.P(1020, 894), Rgba(255, 225, 80));
        hit(c, 985, 872, 1055, 902, HitKind::SCROLL_DOWN);
    }
    for (int i = first_row; i < row_count && i < first_row + VISIBLE_ROWS; ++i) {
        const Row& row = rows[i];
        const float y = 312.0f + (i - first_row) * 62.0f;
        const bool sel = g_in_list && i == sel_row;
        if (row.header) {  // style 2: a section title with a rule
            Star(c, 516, y + 26, 13, Rgba(255, 214, 40), Rgba(150, 90, 0));
            Text(c, g_bold_font, 30, 540, y + 26, row.label.c_str(), Rgba(255, 214, 80));
            const float end = 540 + TextWidth(c, g_bold_font, 30, row.label.c_str()) + 18;
            c.dl->AddLine(c.P(end, y + 28), c.P(1505, y + 28), Rgba(255, 214, 80, 90), 2 * c.s);
            continue;
        }
        hit(c, 500, y - 4, 1510, y + 54, HitKind::ROW, i);
        if (style2() && !sel && ((i - first_row) % 2) == 1) {
            c.dl->AddRectFilled(c.P(500, y - 2), c.P(1510, y + 50), Rgba(255, 255, 255, 10), 10 * c.s);
        }
        if (sel && style2()) {
            Glow(c, 500, y - 4, 1510, y + 52, 14, 120);
            GradientRounded(c, 500, y - 4, 1510, y + 52, 14, Rgba(150, 105, 235, 235), Rgba(105, 62, 195, 235));
            c.dl->AddRect(c.P(500, y - 4), c.P(1510, y + 52), Rgba(255, 215, 60), 14 * c.s, 0, 3 * c.s);
            Star(c, 470, y + 24, 22, Rgba(255, 214, 40), Rgba(150, 90, 0));
        } else if (sel) {
            c.dl->AddRectFilled(c.P(500, y - 4), c.P(1510, y + 52), Rgba(120, 80, 200, 200), 12 * c.s);
            c.dl->AddRect(c.P(500, y - 4), c.P(1510, y + 52), Rgba(255, 215, 60), 12 * c.s, 0, 4 * c.s);
            Star(c, 470, y + 24, 22, Rgba(255, 214, 40), Rgba(150, 90, 0));
        }
        Text(c, g_text_font, 36, 530, y + 24, row.label.c_str(), Rgba(255, 255, 255));
        std::string value;
        if (row.choices.empty()) {
            value = (sel && g_confirm_quit) ? (row.confirm_value.empty() ? "Press A again to quit" : row.confirm_value)
                                            : row.action_value;
        } else {
            value = row.choices[std::clamp(row.get(), 0, static_cast<int>(row.choices.size()) - 1)];
        }
        if (row.next_start) value += "  *";
        const ImU32 vc = sel ? Rgba(255, 225, 80) : Rgba(220, 215, 240);
        // A long label and value (the Controls tab) share the row: the value gets smaller to fit.
        float value_size = 36;
        const float room = 950 - TextWidth(c, g_text_font, 36, row.label.c_str()) - 40;
        while (value_size > 24 && TextWidth(c, g_text_font, value_size, value.c_str()) > room) value_size -= 2;
        if (style2() && !value.empty()) {  // the value sits in a chip
            const float w = TextWidth(c, g_text_font, value_size, value.c_str());
            const float right = (sel && !row.choices.empty()) ? 1448 : 1478;
            c.dl->AddRectFilled(c.P(right - w - 16, y + 5), c.P(right + 12, y + 45),
                                sel ? Rgba(55, 25, 120, 210) : Rgba(25, 10, 60, 150), 20 * c.s);
            c.dl->AddRect(c.P(right - w - 16, y + 5), c.P(right + 12, y + 45), Rgba(255, 255, 255, sel ? 70 : 35),
                          20 * c.s, 0, 1.5f * c.s);
        }
        if (sel && !row.choices.empty()) {
            const float w = TextWidth(c, g_text_font, value_size, value.c_str());
            c.dl->AddTriangleFilled(c.P(1470, y + 12), c.P(1470, y + 36), c.P(1488, y + 24), vc);
            const float ax = 1448 - w - 20;
            c.dl->AddTriangleFilled(c.P(ax, y + 12), c.P(ax, y + 36), c.P(ax - 18, y + 24), vc);
            hit(c, ax - 34, y - 4, ax + 10, y + 52, HitKind::ROW_LEFT, i);
            hit(c, 1458, y - 4, 1510, y + 52, HitKind::ROW_RIGHT, i);
            Text(c, g_text_font, value_size, 1448, y + 24, value.c_str(), vc, 2);
        } else {
            Text(c, g_text_font, value_size, 1478, y + 24, value.c_str(), vc, 2);
        }
    }

    PurpleWindow(c, 470, 920, 1540, 1050);
    if (sel_row >= 0) {
        std::string help = g_in_list ? rows[sel_row].help : "Choose a group of settings with A.";
        if (g_in_list && rows[sel_row].next_start) help += " * Applies the next time you start the game.";
        const float help_x = style2() ? 552.0f : 500.0f;
        if (style2()) PadButton(c, 512, 985, 22, Rgba(255, 200, 40), "?", Rgba(90, 40, 0));
        const auto lines = wrap(c, help, 30, style2() ? 950.0f : 1000.0f);
        for (size_t i = 0; i < lines.size() && i < 3; ++i) {
            Text(c, g_text_font, 30, help_x, 948.0f + 37.0f * static_cast<float>(i), lines[i].c_str(),
                 Rgba(255, 255, 255));
        }
    }

    const float hy = 1110;
    float x = 250;
    PadButton(c, x, hy, 22, Rgba(60, 170, 60), "A", Rgba(255, 255, 255));
    Text(c, g_text_font, 32, x + 30, hy, "Change", Rgba(255, 255, 255));
    x += 30 + TextWidth(c, g_text_font, 32, "Change") + 56;
    PadButton(c, x, hy, 22, Rgba(210, 40, 40), "B", Rgba(255, 255, 255));
    Text(c, g_text_font, 32, x + 30, hy, "Back", Rgba(255, 255, 255));
    hit(c, x - 26, hy - 26, x + 30 + TextWidth(c, g_text_font, 32, "Back") + 8, hy + 26, HitKind::BACK);
    x += 30 + TextWidth(c, g_text_font, 32, "Back") + 56;
    PadButton(c, x, hy, 22, Rgba(200, 200, 200), "L", Rgba(60, 60, 60));
    PadButton(c, x + 50, hy, 22, Rgba(200, 200, 200), "R", Rgba(60, 60, 60));
    hit(c, x - 26, hy - 26, x + 24, hy + 26, HitKind::TAB_PREV);
    hit(c, x + 25, hy - 26, x + 76, hy + 26, HitKind::TAB_NEXT);
    Text(c, g_text_font, 32, x + 80, hy, "Switch tab", Rgba(255, 255, 255));
    x += 80 + TextWidth(c, g_text_font, 32, "Switch tab") + 56;
    const float start_x = x - 24;
    x += StartButton(c, start_x, hy) - 8;
    Text(c, g_text_font, 32, x, hy, "Return to game", Rgba(255, 255, 255));
    hit(c, start_x - 4, hy - 26, x + TextWidth(c, g_text_font, 32, "Return to game") + 8, hy + 26, HitKind::CLOSE);
    const std::string opens = bindings::key_text(bindings::HOTKEY_MENU) + " or Z + Start opens this menu";
    Text(c, g_text_font, 24, 1540, 1170, opens.c_str(), Rgba(200, 190, 230), 2);
    Text(c, g_text_font, 24, 60, 1170, "Keyboard: arrows, Enter choose, Esc back, Tab switch tab   Mouse: point and click",
         Rgba(200, 190, 230));
}

// ---------------------------------------------------------------- input

void move_row(int delta) {
    const std::vector<Row> rows = build_rows(current_tab());
    const int count = static_cast<int>(rows.size());
    for (int tries = 0; count > 0 && tries < count; ++tries) {
        g_row = (g_row + delta + count) % count;
        if (!rows[g_row].header) break;
    }
    g_confirm_quit = false;
}

// Never rests on a section title (entering a list, or after the list changed).
void settle_row() {
    const std::vector<Row> rows = build_rows(current_tab());
    if (rows.empty()) return;
    g_row = std::clamp(g_row, 0, static_cast<int>(rows.size()) - 1);
    for (int tries = 0; rows[g_row].header && tries < static_cast<int>(rows.size()); ++tries) {
        g_row = (g_row + 1) % static_cast<int>(rows.size());
    }
}

void move_tab(int delta) {
    const int count = static_cast<int>(visible_tabs().size());
    g_tab = (g_tab + delta + count) % count;
    g_row = 0;
    g_confirm_quit = false;
}

void direction(int dir) {
    if (!g_in_list) {
        if (dir == -1 || dir == 1) move_tab(dir);
        else if (dir == 2) g_in_list = true;
        return;
    }
    if (dir == -1 || dir == 1) move_row(dir);
    else change_value(dir == 2 ? 1 : -1);
}

void back() {
    if (g_confirm_quit) {
        g_confirm_quit = false;
    } else if (g_in_list) {
        g_in_list = false;
    } else {
        close_menu();
    }
}

bool key_down(const bool* keys, SDL_Scancode key) { return keys != nullptr && keys[key]; }

// The menu keys held now (MenuKey bits).
uint8_t menu_keys(const bool* keys) {
    const bool shift = key_down(keys, SDL_SCANCODE_LSHIFT) || key_down(keys, SDL_SCANCODE_RSHIFT);
    uint8_t held = 0;
    if (key_down(keys, SDL_SCANCODE_RETURN) || key_down(keys, SDL_SCANCODE_KP_ENTER) ||
        key_down(keys, SDL_SCANCODE_SPACE)) held |= MENU_KEY_CHOOSE;
    if (key_down(keys, SDL_SCANCODE_ESCAPE) || key_down(keys, SDL_SCANCODE_BACKSPACE)) held |= MENU_KEY_BACK;
    if (key_down(keys, SDL_SCANCODE_PAGEUP) || (shift && key_down(keys, SDL_SCANCODE_TAB))) held |= MENU_KEY_TAB_PREV;
    if (key_down(keys, SDL_SCANCODE_PAGEDOWN) || (!shift && key_down(keys, SDL_SCANCODE_TAB))) held |= MENU_KEY_TAB_NEXT;
    return held;
}

bool is_menu_key(int key) {
    switch (key) {
        case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_SPACE:
        case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_BACKSPACE: case SDL_SCANCODE_TAB:
        case SDL_SCANCODE_PAGEUP: case SDL_SCANCODE_PAGEDOWN:
            return true;
        default:
            return false;
    }
}

// A menu key also bound to a GameCube button (Enter is Start by default) does only its menu job:
// its button is taken out of what the controller shows while the key is held.
uint16_t without_menu_keys(uint16_t buttons, const bool* keys) {
    static constexpr std::pair<int, uint16_t> BUTTONS[] = {
        {bindings::GC_A, PAD_BUTTON_A}, {bindings::GC_B, PAD_BUTTON_B}, {bindings::GC_X, PAD_BUTTON_X},
        {bindings::GC_Y, PAD_BUTTON_Y}, {bindings::GC_Z, PAD_TRIGGER_Z}, {bindings::GC_L, PAD_TRIGGER_L},
        {bindings::GC_R, PAD_TRIGGER_R}, {bindings::GC_START, PAD_BUTTON_START}};
    for (const auto& [action, bit] : BUTTONS) {
        const int key = bindings::key(action);
        if (is_menu_key(key) && key_down(keys, static_cast<SDL_Scancode>(key))) buttons &= ~bit;
    }
    return buttons;
}

const Hit* hit_at(ImVec2 p) {
    for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
        if (p.x >= it->min.x && p.x < it->max.x && p.y >= it->min.y && p.y < it->max.y) return &*it;
    }
    return nullptr;
}

void choose_in_dialog() {
    g_quit = true;
    g_restart = g_dialog.choice == 0;
    g_dialog.active = false;
    close_menu();
}

// The mouse: pointing at a row chooses it, a click does what A does there (the arrows beside a
// value step it back or on), a click on a tab opens it, right click goes back, the wheel moves
// through the list.
void handle_mouse() {
    const ImGuiIO& io = ImGui::GetIO();
    if (!ImGui::IsMousePosValid(&io.MousePos)) return;
    const Hit* h = hit_at(io.MousePos);
    const bool moved = io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f;
    const bool click = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    if (g_dialog.active) {
        if (h != nullptr && h->kind == HitKind::DIALOG_CHOICE) {
            if (moved || click) g_dialog.choice = h->index;
            if (click) choose_in_dialog();
        }
        return;
    }
    if (h != nullptr && moved && h->kind == HitKind::ROW && (!g_in_list || g_row != h->index)) {
        g_in_list = true;
        g_row = h->index;
        g_confirm_quit = false;
    }
    g_wheel += io.MouseWheel;
    for (; g_wheel >= 1.0f; g_wheel -= 1.0f) g_in_list ? move_row(-1) : move_tab(-1);
    for (; g_wheel <= -1.0f; g_wheel += 1.0f) g_in_list ? move_row(1) : move_tab(1);
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        back();
        return;
    }
    if (!click || h == nullptr) return;
    switch (h->kind) {
        case HitKind::TAB:
            if (h->index == g_tab) {
                g_in_list = true;
            } else {
                g_tab = h->index;
                g_row = 0;
                g_in_list = false;
                g_confirm_quit = false;
            }
            break;
        case HitKind::ROW:
            if (!g_in_list || g_row != h->index) {
                g_in_list = true;
                g_row = h->index;
                g_confirm_quit = false;
            }
            change_value(0);
            break;
        case HitKind::ROW_LEFT: change_value(-1); break;
        case HitKind::ROW_RIGHT: change_value(1); break;
        case HitKind::TAB_PREV: move_tab(-1); break;
        case HitKind::TAB_NEXT: move_tab(1); break;
        case HitKind::SCROLL_UP: g_in_list = true; move_row(-1); break;
        case HitKind::SCROLL_DOWN: g_in_list = true; move_row(1); break;
        case HitKind::BACK: back(); break;
        case HitKind::CLOSE: close_menu(); break;
        case HitKind::DIALOG_CHOICE: break;
    }
}

void handle_pad(const PADStatus& pad) {
    const bool* keys = SDL_GetKeyboardState(nullptr);
    const uint16_t buttons = without_menu_keys(pad.button, keys);
    const uint16_t pressed = buttons & ~g_previous_buttons;
    g_previous_buttons = buttons;
    const uint8_t held_keys = menu_keys(keys);
    const uint8_t pressed_keys = held_keys & ~g_previous_keys;
    g_previous_keys = held_keys;

    // Directions: the arrow keys, the D-pad or the stick, with auto-repeat while held.
    int dir = 0;
    if (key_down(keys, SDL_SCANCODE_UP) || (buttons & PAD_BUTTON_UP) || pad.stickY > 50) dir = -1;
    else if (key_down(keys, SDL_SCANCODE_DOWN) || (buttons & PAD_BUTTON_DOWN) || pad.stickY < -50) dir = 1;
    else if (key_down(keys, SDL_SCANCODE_LEFT) || (buttons & PAD_BUTTON_LEFT) || pad.stickX < -50) dir = -2;
    else if (key_down(keys, SDL_SCANCODE_RIGHT) || (buttons & PAD_BUTTON_RIGHT) || pad.stickX > 50) dir = 2;
    // Waiting for a control's new key or button: the menu takes nothing, and what is held when it
    // ends is not a new press.
    if (g_dialog.active) {  // only up/down and A: the dialog cannot be closed otherwise
        if (dir != g_held_direction && (dir == -1 || dir == 1)) g_dialog.choice = dir == -1 ? 0 : 1;
        g_held_direction = dir;
        if (pressed & PAD_BUTTON_A) {  // Enter is taken in handle_event
            choose_in_dialog();
            return;
        }
        handle_mouse();
        return;
    }
    if (bindings::capturing() || g_text.target != TextFor::NONE) {
        g_held_direction = dir;
        g_previous_buttons = 0xFFFF;
        g_previous_keys = 0xFF;
        return;
    }
    handle_mouse();
    if (!g_open) return;
    const auto now = std::chrono::steady_clock::now();
    if (dir != g_held_direction) {
        g_held_direction = dir;
        if (dir != 0) {
            direction(dir);
            g_repeat_at = now + std::chrono::milliseconds(400);
        }
    } else if (dir != 0 && now >= g_repeat_at) {
        direction(dir);
        g_repeat_at = now + std::chrono::milliseconds(110);
    }

    if (pressed & PAD_BUTTON_START) {
        close_menu();
        return;
    }
    if ((pressed & PAD_TRIGGER_L) || (pressed_keys & MENU_KEY_TAB_PREV)) move_tab(-1);
    if ((pressed & PAD_TRIGGER_R) || (pressed_keys & MENU_KEY_TAB_NEXT)) move_tab(1);
    if ((pressed & PAD_BUTTON_A) || (pressed_keys & MENU_KEY_CHOOSE)) {
        if (!g_in_list) g_in_list = true;
        else change_value(0);
    }
    if ((pressed & PAD_BUTTON_B) || (pressed_keys & MENU_KEY_BACK)) back();
    if (g_open) settle_row();
}

}  // namespace

void draw_status_screen(const StatusScreen& screen) {
    const Canvas c = make_canvas();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    c.dl->AddRectFilled(ImVec2(0, 0), display, Rgba(0, 0, 0));
    Capsule(c, 420, 80, 1180, 190, screen.title.c_str());
    const float x0 = 300, x1 = 1300;
    float y = 250;
    const auto intro = screen.intro.empty() ? std::vector<std::string>{} : wrap(c, screen.intro, 32, x1 - x0 - 90);
    const float height = 60 + intro.size() * 42.0f + (intro.empty() ? 0 : 24) + screen.lines.size() * 66.0f +
                         (screen.progress >= 0 ? 70 : 0) + (screen.note.empty() ? 0 : 50);
    PurpleWindow(c, x0, y, x1, y + height);
    y += 40;
    for (const std::string& line : intro) {
        Text(c, g_text_font, 32, x0 + 45, y, line.c_str(), Rgba(255, 255, 255));
        y += 42;
    }
    if (!intro.empty()) y += 24;
    for (size_t i = 0; i < screen.lines.size(); ++i) {
        const StatusLine& line = screen.lines[i];
        const bool sel = static_cast<int>(i) == screen.selected;
        const float ry = y - 8;
        if (sel) {
            Glow(c, x0 + 30, ry - 4, x1 - 30, ry + 52, 14, 120);
            GradientRounded(c, x0 + 30, ry - 4, x1 - 30, ry + 52, 14, Rgba(150, 105, 235, 235), Rgba(105, 62, 195, 235));
            c.dl->AddRect(c.P(x0 + 30, ry - 4), c.P(x1 - 30, ry + 52), Rgba(255, 215, 60), 14 * c.s, 0, 3 * c.s);
            Star(c, x0, ry + 24, 22, Rgba(255, 214, 40), Rgba(150, 90, 0));
        } else if (line.mark == 2) {
            c.dl->AddRectFilled(c.P(x0 + 30, ry - 4), c.P(x1 - 30, ry + 52), Rgba(255, 255, 255, 22), 14 * c.s);
        }
        float lx = x0 + 60;
        if (line.mark == 1) {
            Star(c, lx + 2, ry + 24, 15, Rgba(255, 214, 40), Rgba(150, 90, 0));
            lx += 34;
        } else if (line.mark == 2) {
            c.dl->AddCircle(c.P(lx + 2, ry + 24), 12 * c.s, Rgba(255, 225, 80), 0, 3 * c.s);
            lx += 34;
        }
        Text(c, g_text_font, 36, lx, ry + 24, line.label.c_str(), sel ? Rgba(255, 240, 120) : Rgba(255, 255, 255));
        if (!line.value.empty()) {
            float size = 32;
            const float room = (x1 - 60) - (lx + TextWidth(c, g_text_font, 36, line.label.c_str()) + 60);
            while (size > 22 && TextWidth(c, g_text_font, size, line.value.c_str()) > room) size -= 2;
            const float w = TextWidth(c, g_text_font, size, line.value.c_str());
            const float right = x1 - 60;
            c.dl->AddRectFilled(c.P(right - w - 16, ry + 5), c.P(right + 12, ry + 45),
                                sel ? Rgba(55, 25, 120, 210) : Rgba(25, 10, 60, 150), 20 * c.s);
            Text(c, g_text_font, size, right, ry + 24, line.value.c_str(),
                 sel ? Rgba(255, 225, 80) : Rgba(220, 215, 240), 2);
        }
        y += 66;
    }
    if (screen.progress >= 0) {
        const float p = std::clamp(screen.progress, 0.0f, 1.0f);
        c.dl->AddRectFilled(c.P(x0 + 50, y + 4), c.P(x1 - 50, y + 36), Rgba(30, 12, 70), 16 * c.s);
        if (p > 0) GradientRounded(c, x0 + 52, y + 6, x0 + 52 + (x1 - x0 - 104) * p, y + 34, 14, Rgba(255, 230, 110), Rgba(235, 170, 30));
        c.dl->AddRect(c.P(x0 + 50, y + 4), c.P(x1 - 50, y + 36), Rgba(235, 235, 245), 16 * c.s, 0, 2 * c.s);
        y += 70;
    }
    if (!screen.note.empty()) {
        Text(c, g_text_font, 28, x0 + 50, y + 10, screen.note.c_str(), Rgba(210, 200, 240));
    }
    const float hy = 1110;
    float x = 600;
    if (!screen.a_text.empty()) {
        PadButton(c, x, hy, 22, Rgba(60, 170, 60), "A", Rgba(255, 255, 255));
        Text(c, g_text_font, 32, x + 30, hy, screen.a_text.c_str(), Rgba(255, 255, 255));
        x += 30 + TextWidth(c, g_text_font, 32, screen.a_text.c_str()) + 56;
    }
    if (!screen.b_text.empty()) {
        PadButton(c, x, hy, 22, Rgba(210, 40, 40), "B", Rgba(255, 255, 255));
        Text(c, g_text_font, 32, x + 30, hy, screen.b_text.c_str(), Rgba(255, 255, 255));
    }
}

void load_fonts() {
    ImGuiIO& io = ImGui::GetIO();
    const std::filesystem::path fonts = "C:/Windows/Fonts";
    auto load = [&](const char* file, float size) -> ImFont* {
        const auto path = fonts / file;
        std::error_code error;
        if (!std::filesystem::exists(path, error)) return nullptr;
        // Baked large and drawn smaller: sharp up to 4K.
        return io.Fonts->AddFontFromFileTTF(path.string().c_str(), size);
    };
    io.Fonts->AddFontDefault();  // stays ImGui's default font
    g_text_font = load("bahnschrift.ttf", 64);
    g_bold_font = load("segoeuib.ttf", 64);
    g_title_font = load("seguibl.ttf", 96);
    if (g_text_font == nullptr) runtime_log::warning("menu", "Bahnschrift not found: the menu uses ImGui's font");
}

void handle_event(const SDL_Event& event) {
    if (g_open && g_text.target != TextFor::NONE) {
        if (event.type == SDL_EVENT_TEXT_INPUT) {
            for (const char* c = event.text.text; *c != 0; ++c) {
                const auto ch = static_cast<unsigned char>(*c);
                const size_t most = g_text.target == TextFor::ADDRESS ? 63 : 20;
                if (ch >= 32 && ch < 127 && g_text.text.size() < most) g_text.text += *c;
            }
        } else if (event.type == SDL_EVENT_KEY_DOWN) {
            const auto key = event.key.scancode;
            if (key == SDL_SCANCODE_BACKSPACE && !g_text.text.empty()) g_text.text.pop_back();
            if (key == SDL_SCANCODE_V && (event.key.mod & SDL_KMOD_CTRL) != 0) {  // paste
                if (char* clip = SDL_GetClipboardText()) {
                    const size_t most = g_text.target == TextFor::ADDRESS ? 63 : 20;
                    for (const char* c = clip; *c != 0 && g_text.text.size() < most; ++c) {
                        if (*c >= 32 && *c < 127) g_text.text += *c;
                    }
                    SDL_free(clip);
                }
            }
            if (key == SDL_SCANCODE_RETURN || key == SDL_SCANCODE_KP_ENTER) end_typing(true);
            if (key == SDL_SCANCODE_ESCAPE) end_typing(false);
        }
        return;
    }
    if (event.type != SDL_EVENT_KEY_DOWN || event.key.repeat) return;
    if (g_dialog.active) {  // Enter chooses too; Esc does not close the dialog
        const auto key = event.key.scancode;
        if (key == SDL_SCANCODE_UP || key == SDL_SCANCODE_DOWN) g_dialog.choice = key == SDL_SCANCODE_UP ? 0 : 1;
        if (key == SDL_SCANCODE_RETURN || key == SDL_SCANCODE_KP_ENTER) {
            g_quit = true;
            g_restart = g_dialog.choice == 0;
            g_dialog.active = false;
            close_menu();
        }
        return;
    }
    if (g_open) bindings::capture_key(static_cast<int>(event.key.scancode));
    // The menu hotkey is read with the other hotkeys (bindings::update, aurora_host), and the
    // menu's own keys (Esc goes back, ...) once a frame in handle_pad, not here.
}

void request_open() { g_open_requested = true; }

void show_disconnect(const std::string& title, const std::string& text) {
    g_dialog = {true, title, text, 0};
    g_text = {};
    g_open_requested = true;
}

std::string restart_options() { return netplay::session::active() ? "--host 0 --join -" : ""; }

bool open_requested() { return g_open_requested; }

bool is_open() { return g_open; }

void open() {
    g_open_requested = false;
    g_open = true;
    g_in_list = false;
    g_confirm_quit = false;
    g_previous_buttons = 0xFFFF;  // the buttons that opened it are not presses in the menu
    g_previous_keys = 0xFF;
    g_held_direction = 0;
    g_wheel = 0.0f;
}

void frame(const PADStatus& pad) {
    handle_pad(pad);
    if (g_open) draw_menu();
}

void draw_overlay(double frames_per_second) {
    if (g_open) return;
    // The last save state message ("Saved slot 1"), for 2.5 seconds, bottom left.
    double age = 0;
    std::string message = save_state::last_message(&age);
    double pack_age = 0.0;
    std::string pack_message = texture_pack::last_message(&pack_age);
    if (!pack_message.empty() && (message.empty() || pack_age < age)) {
        message = std::move(pack_message);
        age = pack_age;
    }
    double net_age = 0.0;
    std::string net_message = netplay::last_message(&net_age);
    if (!net_message.empty() && (message.empty() || net_age < age)) {
        message = std::move(net_message);
        age = net_age;
    }
    // A newer version found at launch: shown for 8 seconds (not during an online match).
    double update_age = 0.0;
    std::string update_message = updater::notice(&update_age);
    if (!update_message.empty() && update_age < 8.0 && !netplay::session::active() &&
        (message.empty() || age >= 2.5)) {
        message = std::move(update_message);
        age = update_age < 6.0 ? 0.0 : update_age - 5.5;  // fades out like the others
    }
    if (!message.empty() && age < 2.5) {
        const Canvas c = make_canvas();
        const float size = 30.0f * c.s;
        ImFont* font = font_or_default(g_bold_font);
        const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, message.c_str());
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const ImVec2 p(24 * c.s, display.y - ts.y - 24 * c.s);
        const int alpha = age > 2.0 ? static_cast<int>(255 * (2.5 - age) / 0.5) : 255;
        c.dl->AddRectFilled(ImVec2(p.x - 12 * c.s, p.y - 6 * c.s), ImVec2(p.x + ts.x + 12 * c.s, p.y + ts.y + 6 * c.s),
                            Rgba(40, 20, 90, alpha * 200 / 255), 8 * c.s);
        c.dl->AddText(font, size, p, Rgba(255, 240, 120, alpha), message.c_str());
    }
    if (!S().show_fps) return;
    const Canvas c = make_canvas();
    char text[32];
    std::snprintf(text, sizeof(text), "%.0f FPS", frames_per_second);
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float size = 30.0f * c.s;
    ImFont* font = font_or_default(g_bold_font);
    const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    const ImVec2 p(display.x - ts.x - 16 * c.s, 12 * c.s);
    c.dl->AddRectFilled(ImVec2(p.x - 10 * c.s, p.y - 4 * c.s), ImVec2(p.x + ts.x + 10 * c.s, p.y + ts.y + 4 * c.s),
                        Rgba(40, 20, 90, 180), 8 * c.s);
    c.dl->AddText(font, size, p, Rgba(255, 240, 120), text);
}

void apply_settings() {
    widescreen::set_hud_at_edges(true);  // in 16:9 the HUD always goes to the screen's corners
    widescreen::set_enabled(S().widescreen);
    game_clock::set_turbo_speed(std::max(100u, S().fast_forward_percent));
    aurora_set_skip_unready_pipelines(S().skip_unready_shaders);
    aurora_set_pause_on_focus_lost(S().pause_on_focus_lost);
    aurora_set_background_input(S().background_input);
    aurora_host::set_fullscreen(S().fullscreen);
    frame_interpolation::set_frame_rate(effective_frame_rate());
    aurora_enable_vsync(S().vsync);
    aurora_host::set_resolution_scale(S().resolution_scale);
    audio_output::set_volume(static_cast<float>(S().volume_percent) / 100.f);
}

void close() { close_menu(); }

bool quit_requested() { return g_quit; }

bool restart_requested() { return g_restart; }

}  // namespace pc_settings_menu
