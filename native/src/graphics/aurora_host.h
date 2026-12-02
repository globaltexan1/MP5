// The window and the graphics device, through aurora.
//
// La ventana y el dispositivo gráfico, por medio de aurora.
//
// aurora (https://github.com/encounter/aurora) implements the GameCube's graphics
// library (GX) on top of WebGPU (Dawn): Direct3D 12 on Windows, Vulkan on Linux, Metal on
// macOS. The game's own GX functions are replaced by natives that call aurora's (see
// gx_natives_*.cpp); this module owns aurora itself: it opens the window, frames what the
// game draws between two copies to the screen, and lets the window's events through.
#pragma once

namespace aurora_host {

// How the picture is shown, chosen by the player (main.cpp's options).
struct DisplayOptions {
    // The internal resolution, as a multiple of the console's (640x528 for this game): 0 follows
    // the window's size (aurora's default), 3 renders 1920x1584, 6 about 4K. Above the window's
    // size the picture is scaled down to it, which smooths the edges.
    float resolution_scale = 0.f;
    bool fullscreen = false;  // Alt+Enter switches while playing
};

// Stores the options for initialize(). Called before the game starts.
void configure(const DisplayOptions& options);

// Opens the window and the graphics device, and starts the first frame. Called before the
// first function of the game that aurora implements (GXInit, or CARDInit if it comes
// first); later calls do nothing. Exits the program with an error when no graphics device
// can be used.
// for_game false: the setup screens (setup/setup_screen.h), with no game memory behind them.
void initialize(bool for_game = true);

bool is_initialized();

// Ends the frame that the game has drawn so far, with the options menu over it
// (in_game_menu.h), shows it, handles the window's events and starts the next frame; once a
// second the window's title shows the frame rate. Called when the game copies a finished
// picture to the screen (GXCopyDisp).
void present_frame();
// Rollback: frames played again run silently - no waits, no picture, no sound, and aurora drops
// their draws and EFB copies (state changes still apply). Call on the game's thread.
void set_resimulating(bool on);

// The frames shown each second, as last counted (the window's title shows them too).
double frames_per_second();

// Change the picture while the game runs (the options menu). The resolution as in
// DisplayOptions; full screen also changes with Alt+Enter, which is_fullscreen() follows;
// widescreen is camera_view's, and a window that is not full screen takes its shape (16:9 or
// 4:3, as tall as it is).
void set_resolution_scale(float resolution_scale);
void set_fullscreen(bool fullscreen);
bool is_fullscreen();
void set_widescreen(bool widescreen);

// Gives aurora the pending window events without drawing anything; returns false once
// the player has closed the window.
bool process_events();

// One frame of a full-window screen with no game (setup/setup_screen.h): shows what was drawn,
// handles events, opens the next frame. False once the window was closed.
bool screen_frame();

// A downloaded update (update/updater.h): the game starts again with --apply-update and this
// one closes.
void restart_for_update();

void shutdown();

}  // namespace aurora_host
