// The in-game "PC Settings" menu: F1, or Z + Start on the controller, opens it over the paused
// game; Start, B on the first level, F1 or Escape closes it. Drawn with Dear ImGui (through
// aurora) in the game's own style: the approved mockup build/mockups/f1_menu_mockup.png.
//
// El menú "PC Settings" dentro del juego (F1 o Z + Start), sobre el juego en pausa.
//
// aurora_host.cpp runs it: while it is open the game does not run (its clock is stopped, its
// last picture stays on the screen), and the menu reads the controller and the keyboard itself.
// Settings that can change at once do; the others say they apply on the next start. They are
// kept in pc_settings.ini (settings.h) when the menu closes.
#pragma once

#include <dolphin/pad.h>

#include <SDL3/SDL_events.h>

#include <string>
#include <vector>

namespace pc_settings_menu {

// From aurora's ImGui setup: the menu's fonts (Windows' Bahnschrift and Segoe UI).
void load_fonts();

// F1 / Escape (aurora_host.cpp passes every window event).
void handle_event(const SDL_Event& event);

// Z + Start on the controller (input/pad_natives.cpp).
void request_open();

// A message over the paused game with two choices, Reset the game and Quit the game (online: the
// other player disconnected). It cannot be closed any other way.
void show_disconnect(const std::string& title, const std::string& text);

// The options a restart adds to the command line ("Reset the game"): in an online session,
// "--host 0 --join -" so the game starts again on its own, not back into the match.
std::string restart_options();

// The menu is to open at the next frame / is open.
bool open_requested();
bool is_open();
void open();
void close();

// One frame of the open menu: reads `pad` (the first controller, keyboard included), draws.
void frame(const PADStatus& pad);

// Every frame of the game: the frame-rate counter when the player wants it.
void draw_overlay(double frames_per_second);

// Applies settings::current() (at start, once aurora runs).
void apply_settings();

// A full-window screen in the menu's style, with nothing behind it: the setup (select the disc,
// build the game) and the updating screen (setup/setup_screen.h). Drawn into the open ImGui frame.
struct StatusLine {
    std::string label;
    std::string value;
    int mark = 0;  // 0 none, 1 done (a star), 2 under way
};
struct StatusScreen {
    std::string title;          // in the capsule
    std::string intro;          // wrapped text above the lines
    std::vector<StatusLine> lines;
    int selected = -1;          // a chosen line (a menu), or -1
    float progress = -1.0f;     // 0..1 shows a bar
    std::string note;           // small text under the bar
    std::string a_text, b_text; // the button hints (empty: not shown)
};
void draw_status_screen(const StatusScreen& screen);

// The player chose Quit Game.
bool quit_requested();
// Quit was "Reset the game": aurora_host starts the game again as it closes.
bool restart_requested();

}  // namespace pc_settings_menu
