// The player's controls: which keyboard key and which controller button (or stick direction)
// plays each GameCube control and each PC hotkey. Changed in the PC Settings menu's Controls tab,
// kept in pc_settings.ini (bind_<name>=<key>,<pad>).
//
// Los controles del jugador: qué tecla y qué botón del mando hace cada control de GameCube y
// cada atajo del PC.
//
// The keyboard plays controller 1 while no gamepad is connected to it (aurora reads one or the
// other); hotkeys work from both at any time. A gamepad control left at "Default" keeps aurora's
// layout for that gamepad (A, B, X, Y as on the pad, the triggers for L and R, ...).
#pragma once

#include <cstdint>
#include <string>

#include <dolphin/pad.h>

namespace bindings {

enum Action : int {
    // GameCube controller 1
    GC_A, GC_B, GC_X, GC_Y, GC_Z, GC_L, GC_R, GC_START,
    DPAD_UP, DPAD_DOWN, DPAD_LEFT, DPAD_RIGHT,
    STICK_UP, STICK_DOWN, STICK_LEFT, STICK_RIGHT,
    CSTICK_UP, CSTICK_DOWN, CSTICK_LEFT, CSTICK_RIGHT,
    // PC hotkeys
    HOTKEY_MENU, HOTKEY_SAVE_STATE, HOTKEY_LOAD_STATE, HOTKEY_FAST_FORWARD, HOTKEY_FAST_FORWARD_TOGGLE,
    ACTION_COUNT,
};
constexpr int FIRST_HOTKEY = HOTKEY_MENU;

const char* label(int action);
bool is_hotkey(int action);
// The SDL scancode of an action's key (0: none).
int key(int action);

// Values as the menu shows them ("X", "Default (A)", "None").
std::string key_text(int action);
std::string pad_text(int action);

// Reads the saved controls (settings::current().bindings) and gives the keyboard's to aurora.
// After aurora's PADInit; the gamepad's are given whenever a gamepad appears (update()).
void load();
// Back to the original layout, saved.
void reset_all();

// Waiting for the player to press what a control should be: the next key or gamepad button (or a
// stick or trigger pulled) becomes it. Esc cancels; Backspace or Delete clears the key. Gives up
// after a few seconds.
void begin_capture(int action);
bool capturing();
int capture_action();
// From the menu's SDL key events while capturing; true if the event was taken.
bool capture_key(int scancode);

// Once a frame (aurora_host::present_frame and the paused menu's loop): gives a newly connected
// gamepad its controls, ends a capture from the gamepad, and updates the hotkeys.
void update(bool window_focused);
bool hotkey_held(int action);
bool hotkey_pressed(int action);  // went down at this frame's update()

// While a gamepad plays controller 1 (aurora then reads only the gamepad), the keyboard's
// GameCube controls are added on top, so both work at once.
void add_keyboard(PADStatus& status);

}  // namespace bindings
