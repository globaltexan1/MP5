// The controller, for the runtime's own menus (pad_natives.cpp implements it).
//
// El control, para los menús propios del runtime.
#pragma once

#include <dolphin/pad.h>

namespace pad_input {

// The first controller now (the keyboard when no gamepad is connected), for the PC Settings menu
// while the game is paused.
// aurora's PADInit with the player's keys (the game's PADInit, or the setup screens).
bool initialize();

PADStatus read_for_menu();

// From now until every button and stick is let go, the game reads the controllers as let go: the
// buttons that closed a menu do not reach it.
void hold_back_until_released();

}  // namespace pad_input
