// See aurora_host.h.

#include "graphics/aurora_host.h"

#include "audio/audio_output.h"
#include "game_clock.h"
#include <dolphin/gx/GXAurora.h>
#include "graphics/gx_draw.h"
#include "game_actions.h"
namespace fast_board {
void update();  // game_fast_board.cpp
}
#include "input/bindings.h"
#include "save_state.h"
#include "netplay/rollback_test.h"
#include "graphics/frame_interpolation.h"
#include "graphics/texture_pack.h"
#include "netplay/lobby.h"
#include "netplay/netplay.h"
#include "netplay/session.h"
#include "graphics/widescreen.h"
#include "player_folder.h"
#include "runtime_log.h"
#include "input/pad_input.h"
#include "settings.h"
#include "ui/pc_settings_menu.h"
#include "update/updater.h"

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/gfx.h>
#include <dolphin/pad.h>
#include <dolphin/vi.h>

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif
#include <thread>

namespace aurora_host {
namespace {

constexpr const char* WINDOW_TITLE = "Mario Party 5";
// The window starts at the size of the console's picture and can be resized. (The game
// copies 640x448 to the screen, and the video interface centres it in the 480 lines
// with a border above and below; aurora keeps its proportions the same way.)
constexpr uint32_t WINDOW_WIDTH = 640;
constexpr uint32_t WINDOW_HEIGHT = 480;
// How long to wait for the window to accept frames again (while it is minimized).
constexpr auto WAIT_FOR_WINDOW = std::chrono::milliseconds(16);

bool g_initialized = false;
bool g_window_closed = false;

// Where aurora keeps its settings (controller mappings, texture replacements) and the
// memory card, and where it keeps its caches (compiled pipelines).
DisplayOptions g_display_options;
std::string g_user_folder;
std::string g_cache_folder;

// The frame rate, counted over each second and shown in the window's title with the
// game's speed when it is not 100% (the game presents 30 pictures a second at 100%; fewer
// means the PC is not keeping up).
struct FrameRate {
    std::chrono::steady_clock::time_point second_started = std::chrono::steady_clock::now();
    unsigned frames = 0;
};
FrameRate g_frame_rate;
double g_frames_per_second = 0;  // as last counted

void count_frame() {
    ++g_frame_rate.frames;
    const auto now = std::chrono::steady_clock::now();
    const std::chrono::duration<double> elapsed = now - g_frame_rate.second_started;
    if (elapsed.count() < 1.0) {
        return;
    }
    // With frames made in between, aurora shows them from its render thread: it counts them.
    double frames_per_second = g_frame_rate.frames / elapsed.count();
    if (frame_interpolation::is_on()) {
        AuroraPresentTiming timing{};
        aurora_get_present_timing(&timing);
        frames_per_second = timing.framesPerSecond;
    }
    g_frames_per_second = frames_per_second;
    char title[128];
    const unsigned speed = game_clock::speed_percent();
    if (speed == game_clock::NORMAL_SPEED_PERCENT) {
        std::snprintf(title, sizeof(title), "%s - %.0f fps", WINDOW_TITLE, frames_per_second);
    } else {
        std::snprintf(title, sizeof(title), "%s - %.0f fps - %u%%", WINDOW_TITLE, frames_per_second, speed);
    }
    SDL_SetWindowTitle(aurora_get_window(), title);
    g_frame_rate = FrameRate{now, 0};
}

void log_from_aurora(AuroraLogLevel level, const char* module, const char* message, unsigned int length) {
    const int text_length = static_cast<int>(length);
    switch (level) {
        case LOG_DEBUG:
        case LOG_INFO:
            runtime_log::info("aurora", "%s: %.*s", module, text_length, message);
            return;
        case LOG_WARNING:
            runtime_log::warning("aurora", "%s: %.*s", module, text_length, message);
            return;
        case LOG_ERROR:
        case LOG_FATAL:
            runtime_log::error("aurora", "%s: %.*s", module, text_length, message);
            return;
    }
}

// aurora draws into the frame opened by aurora_begin_frame. It refuses to open one while
// the window cannot show anything (minimized), so wait for it, still handling events.
void begin_next_frame() {
    while (!aurora_begin_frame()) {
        if (!process_events()) {
            return;
        }
        std::this_thread::sleep_for(WAIT_FOR_WINDOW);
    }
}

void exit_if_window_closed() {
    if (g_window_closed) {
        netplay::leave();               // the other players learn at once that this one left
        netplay::lobby::close_lobby();  // a lobby this game hosts closes for its guests
        netplay::lobby::leave();
        netplay::lobby::stop();  // goodbye to the lobby server
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        runtime_log::info("graphics", "the window was closed");
        shutdown();
        std::exit(EXIT_SUCCESS);
    }
}

// The resampler that reduces a picture drawn larger than the window: averaging every pixel it
// covers (rather than the four nearest, bilinear) keeps the edges smooth without the shimmer of
// skipped pixels.
void apply_resolution_scale(float resolution_scale) {
    VISetFrameBufferScale(resolution_scale);
    aurora_set_resampler(resolution_scale > 0.f ? SAMPLER_AREA : SAMPLER_BILINEAR);
}

}  // namespace

void configure(const DisplayOptions& options) { g_display_options = options; }

void initialize(bool for_game) {
    if (g_initialized) {
        return;
    }
    const std::filesystem::path cache_folder = player_folder::path() / "Cache";
    std::filesystem::create_directories(cache_folder);  // aurora's databases do not create it
    // An online session keeps its memory card apart from the player's (netplay/session.h).
    g_user_folder = (netplay::session::active() ? netplay::session::folder() : player_folder::path()).string();
    g_cache_folder = cache_folder.string();

    AuroraConfig config{};
    config.appName = WINDOW_TITLE;
    // The player's choices (settings.h, the PC Settings menu). Direct3D 12 is Dawn's choice on
    // Windows; Vulkan and Direct3D 11 are there for graphics cards and drivers it does not suit.
    const settings::Settings& chosen = settings::current();
    switch (chosen.backend) {
        case settings::Backend::D3D12: config.desiredBackend = BACKEND_D3D12; break;
        case settings::Backend::VULKAN: config.desiredBackend = BACKEND_VULKAN; break;
        case settings::Backend::D3D11: config.desiredBackend = BACKEND_D3D11; break;
        case settings::Backend::OPENGL: config.desiredBackend = BACKEND_OPENGL; break;
        default: config.desiredBackend = BACKEND_AUTO; break;
    }
    config.msaa = chosen.msaa;
    config.maxTextureAnisotropy = static_cast<uint16_t>(chosen.anisotropy);
    config.imGuiInitCallback = [](const AuroraWindowSize*) { pc_settings_menu::load_fonts(); };
    // A software device (such as Mesa's lavapipe) is accepted when there is no GPU, which
    // is how the runtime is tested on machines without one.
    config.allowCpuAdapter = true;
    // The game paces itself on the video interface's retraces (hardware/video_interface.h); with
    // V-Sync a frame also waits for the screen's refresh (no tearing, less work for the card).
    config.vsync = chosen.vsync;
    // A 16:9 window for the widescreen picture: as tall as the 4:3 one, and wider.
    config.windowWidth = chosen.widescreen ? WINDOW_HEIGHT * 16 / 9 : WINDOW_WIDTH;
    config.windowHeight = WINDOW_HEIGHT;
    config.startFullscreen = g_display_options.fullscreen;
    config.logCallback = log_from_aurora;
    config.logLevel = LOG_INFO;
    // The game's memory belongs to the runtime (guest_memory.h); aurora needs none of its own.
    config.mem1Size = 0;
    config.mem2Size = 0;
    // Given explicitly: aurora's default is a folder named after the window title, which
    // has a colon, and Windows does not allow one in a folder name.
    config.userPath = g_user_folder.c_str();
    config.cachePath = g_cache_folder.c_str();

    const AuroraInfo info = aurora_initialize(0, nullptr, &config);
    if (info.initializationStatus != AURORA_INITIALIZATION_SUCCESS) {
        runtime_log::error("graphics", "no graphics device can be used: %s",
                           info.initializationError != nullptr ? info.initializationError : "unknown error");
        std::exit(EXIT_FAILURE);
    }
    frame_interpolation::apply_to_aurora();
    if (g_display_options.resolution_scale > 0.f) {
        apply_resolution_scale(g_display_options.resolution_scale);
    }
    const char* backend_names[] = {"automatic", "Direct3D 11", "Direct3D 12", "Metal", "Vulkan",
                                   "OpenGL", "OpenGL ES", "WebGPU", "none"};
    runtime_log::info("graphics", "graphics API: %s (asked for %s), MSAA %ux, anisotropy %ux, V-Sync %s",
                      static_cast<int>(info.backend) < 9 ? backend_names[static_cast<int>(info.backend)] : "?",
                      settings::backend_name(chosen.backend), chosen.msaa, chosen.anisotropy,
                      chosen.vsync ? "on" : "off");
    runtime_log::info("graphics", "aurora is drawing with backend %d in a %ux%u window, internal resolution %s",
                      static_cast<int>(info.backend), info.windowSize.width, info.windowSize.height,
                      g_display_options.resolution_scale > 0.f ? "fixed" : "following the window");
    g_initialized = true;
    if (for_game) {
        pc_settings_menu::apply_settings();
    } else {  // the setup screens: no game memory; only what the window itself needs
        aurora_enable_vsync(true);
    }
    begin_next_frame();
    exit_if_window_closed();
}

bool is_initialized() { return g_initialized; }

namespace {

// "Reset the game": a new copy of the program, with the same command line, starts as this one
// closes (a clean start, as the console's Reset button gives).
// Starts the game again with the same command line, plus `extra_options` (they come last, so
// they win: an online match adds --host/--join, netplay/lobby.h).
void start_again(const std::string& extra_options = "") {
#ifdef _WIN32
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process{};
    std::wstring command_line = GetCommandLineW();
    if (!extra_options.empty()) command_line += L" " + std::wstring(extra_options.begin(), extra_options.end());
    if (CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        runtime_log::info("menu", "the game starts again");
    } else {
        runtime_log::warning("menu", "could not start the game again");
    }
#endif
}

// The PC Settings menu over the paused game: the game's clock stops and its last picture stays on
// the screen (aurora_set_hold_display_copy) while the menu runs here, a frame at a time at the
// screen's pace, until it closes. The game then goes on where it stopped.
void run_paused_menu() {
    pc_settings_menu::open();
    game_clock::stop();
    aurora_set_hold_display_copy(true);
    aurora_set_present_schedule(0, 0);
    const auto frame_time = std::chrono::nanoseconds(1'000'000'000 / 60);
    auto next = std::chrono::steady_clock::now();
    bindings::update(true);  // the press that opened the menu is not a new press in it
    while (pc_settings_menu::is_open() && !g_window_closed) {
        if (std::string options; netplay::lobby::take_restart(options)) {  // an online match starts
            start_again(options);
            g_window_closed = true;
            break;
        }
        bindings::update((SDL_GetWindowFlags(aurora_get_window()) & SDL_WINDOW_INPUT_FOCUS) != 0);
        if (bindings::hotkey_pressed(bindings::HOTKEY_MENU) && !bindings::capturing()) {
            pc_settings_menu::close();
            break;
        }
        pc_settings_menu::frame(pad_input::read_for_menu());
        if (updater::ready_to_apply()) {  // "Update now" or "Check for updates" in the menu
            restart_for_update();
            break;
        }
        netplay::keep_alive(true);  // online: the others wait for this PC; tell them why
        aurora_end_frame();
        count_frame();
        process_events();
        begin_next_frame();
        next += frame_time;
        const auto now = std::chrono::steady_clock::now();
        if (next > now) {
            std::this_thread::sleep_for(next - now);
        } else {
            next = now;
        }
    }
    aurora_set_hold_display_copy(false);
    pad_input::hold_back_until_released();  // the buttons that closed it do not reach the game
    frame_interpolation::set_frame_rate(frame_interpolation::frame_rate());  // the schedule starts over
    game_clock::go_on();
    if (pc_settings_menu::quit_requested()) {
        if (pc_settings_menu::restart_requested()) start_again(pc_settings_menu::restart_options());
        g_window_closed = true;
    }
}

}  // namespace

void set_resimulating(bool on) {
    if (game_clock::resimulating() == on) return;
    gx_draw::finish_primitive();  // the open primitive belongs to the side it was drawn on
    AuroraSetDiscardDraws(on);
    game_clock::set_resimulating(on);
}

void present_frame() {
    if (game_clock::resimulating()) {
        // Rollback: a frame played again. Its drawing stays in aurora's open frame (the next real
        // frame's picture replaces it), nothing is shown, no waits; only what touches the game's
        // own state runs, exactly as on the first pass.
        widescreen::update_scene();
        fast_board::update();
        rollback_test::frame_boundary();
        netplay::frame_boundary();
        return;
    }
    // The hotkeys (input/bindings.h): fast-forward while held, at the chosen speed; the menu from a
    // gamepad (the keyboard's menu key comes as an event, pc_settings_menu::handle_event).
    {
        const bool focused = (SDL_GetWindowFlags(aurora_get_window()) & SDL_WINDOW_INPUT_FOCUS) != 0;
        bindings::update(focused);
        // Fast-forward: while the hold hotkey is down, or switched on and off with the toggle one.
        static bool toggled_on = false;
        if (bindings::hotkey_pressed(bindings::HOTKEY_FAST_FORWARD_TOGGLE)) toggled_on = !toggled_on;
        game_clock::set_turbo(!netplay::session::active() && settings::current().fast_forward_percent > 100 &&
                              (toggled_on || bindings::hotkey_held(bindings::HOTKEY_FAST_FORWARD)));
        if (bindings::hotkey_pressed(bindings::HOTKEY_MENU)) pc_settings_menu::request_open();
    }
    pc_settings_menu::draw_overlay(g_frames_per_second);
    widescreen::update_scene();
    fast_board::update();
    frame_interpolation::schedule_frame();
    const auto end_started = std::chrono::steady_clock::now();
    aurora_end_frame();
    count_frame();
    process_events();
    begin_next_frame();  // may wait for a free frame slot too
    frame_interpolation::note_wait(std::chrono::steady_clock::now() - end_started);
    if (pc_settings_menu::open_requested()) {
        run_paused_menu();
    }
    game_actions::run_pending();
    texture_pack::update();
    // Save states: the save and load hotkeys (F5 and F8 at first), or the menu's Save States tab.
    if (bindings::hotkey_pressed(bindings::HOTKEY_SAVE_STATE)) save_state::request_save();
    if (bindings::hotkey_pressed(bindings::HOTKEY_LOAD_STATE)) save_state::request_load();
    save_state::run_pending();
    save_state::probe_frame();
    rollback_test::frame_boundary();
    netplay::frame_boundary();
    // Online: the other player left or stopped answering - say so, and offer Reset / Quit.
    if (std::string title, text; netplay::take_disconnect(title, text)) {
        pc_settings_menu::show_disconnect(title, text);
    }
    if (std::string options; netplay::lobby::take_restart(options)) {  // an online match starts
        start_again(options);
        g_window_closed = true;
    }
    if (updater::ready_to_apply()) restart_for_update();  // never online (updater.h)
    exit_if_window_closed();
}

bool screen_frame() {
    aurora_end_frame();
    process_events();
    if (g_window_closed) return false;
    begin_next_frame();
    return !g_window_closed;
}

void restart_for_update() {
    runtime_log::info("update", "closing to update");
    start_again("--apply-update");
    g_window_closed = true;
}


bool process_events() {
    for (const AuroraEvent* event = aurora_update(); event != nullptr && event->type != AURORA_NONE; ++event) {
        if (event->type == AURORA_EXIT) {
            g_window_closed = true;
        } else if (event->type == AURORA_SDL_EVENT) {
            pc_settings_menu::handle_event(event->sdl);
        } else if (event->type == AURORA_WINDOW_RESIZED) {
            const AuroraWindowSize& size = event->windowSize;
            runtime_log::info("graphics", "window %ux%u, the game is drawn at %ux%u", size.width, size.height,
                              size.fb_width, size.fb_height);
        }
    }
    return !g_window_closed;
}

double frames_per_second() { return g_frames_per_second; }

void set_resolution_scale(float resolution_scale) {
    g_display_options.resolution_scale = resolution_scale;
    if (g_initialized) {
        apply_resolution_scale(resolution_scale);
        runtime_log::info("graphics", "internal resolution %s",
                          resolution_scale > 0.f ? "fixed" : "following the window");
    }
}

void set_fullscreen(bool fullscreen) {
    g_display_options.fullscreen = fullscreen;
    if (g_initialized) {
        aurora_set_display_mode(fullscreen ? AURORA_DISPLAY_MODE_BORDERLESS : AURORA_DISPLAY_MODE_WINDOWED);
    }
}

bool is_fullscreen() {
    return g_initialized ? aurora_get_display_mode() != AURORA_DISPLAY_MODE_WINDOWED : g_display_options.fullscreen;
}

void set_widescreen(bool widescreen) {
    if (!g_initialized || is_fullscreen()) {
        return;
    }
    SDL_Window* window = aurora_get_window();
    int width = 0;
    int height = 0;
    if (window != nullptr && SDL_GetWindowSize(window, &width, &height) && height > 0) {
        const int wanted = widescreen ? height * 16 / 9 : height * 4 / 3;
        SDL_SetWindowSize(window, wanted, height);
    }
}

void shutdown() {
    if (g_initialized) {
        g_initialized = false;
        audio_output::shutdown();  // the sound plays through the SDL that aurora started
        aurora_shutdown();
    }
}

}  // namespace aurora_host
