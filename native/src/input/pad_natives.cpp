// The game's controller functions (PAD), replaced by aurora's, which read the PC's
// gamepads (through SDL) and its keyboard. Addresses from config/G4AEE9/symbols.txt.
//
// Las funciones de control del juego (PAD), reemplazadas por las de aurora, que leen los
// gamepads de la PC (por medio de SDL) y su teclado.
//
// On the console PADRead returns what the serial interface (SI) last polled from the four
// controller ports. aurora gives the same PADStatus from SDL: a gamepad connected to the
// PC plays as controller 1, and while there is none the keyboard does, with Dolphin's
// default keys, so that a player who knows Dolphin finds them where they expect them:
//
//   Control Stick: arrow keys   C Stick: I J K L   D-Pad: T F G H
//   A: X   B: Z   X: C   Y: S   Z: D   L: Q   R: W   START: Enter

#include "input/pad_input.h"

#include "guest_memory.h"
#include "native_functions.h"
#include "runtime_log.h"
#include "settings.h"
#include "input/bindings.h"
#include "netplay/netplay.h"
#include "netplay/replay.h"
#include "netplay/rollback_test.h"
#include "ui/pc_settings_menu.h"

#include <SDL3/SDL_scancode.h>
#include <dolphin/pad.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

// The port that the keyboard plays on while no gamepad is connected to it.
constexpr uint32_t KEYBOARD_PORT = PAD_CHAN0;

// A PADStatus as the game lays it out: 12 bytes, big-endian (aurora's has one more field,
// so each one is copied by itself).
constexpr uint32_t GUEST_STATUS_SIZE = 12;
constexpr uint32_t BUTTONS_OFFSET = 0x0;        // u16
constexpr uint32_t STICK_X_OFFSET = 0x2;        // s8
constexpr uint32_t STICK_Y_OFFSET = 0x3;        // s8
constexpr uint32_t C_STICK_X_OFFSET = 0x4;      // s8
constexpr uint32_t C_STICK_Y_OFFSET = 0x5;      // s8
constexpr uint32_t TRIGGER_LEFT_OFFSET = 0x6;   // u8
constexpr uint32_t TRIGGER_RIGHT_OFFSET = 0x7;  // u8
constexpr uint32_t ANALOG_A_OFFSET = 0x8;       // u8
constexpr uint32_t ANALOG_B_OFFSET = 0x9;       // u8
constexpr uint32_t ERROR_OFFSET = 0xA;          // s8: 0, or PAD_ERR_NO_CONTROLLER and the like

// Dolphin's default keyboard layout for a GameCube controller (Core/HW/GCPadEmu.cpp,
// GCPad::LoadDefaults). aurora wants a key for every button and axis; L and R are both
// the digital click and the analog trigger. (aurora moves an axis all the way while its
// key is held.)
constexpr PADDefaultKeyBindings DOLPHIN_KEYS = {
    .buttons =
        {
            {SDL_SCANCODE_X, PAD_BUTTON_A},
            {SDL_SCANCODE_Z, PAD_BUTTON_B},
            {SDL_SCANCODE_C, PAD_BUTTON_X},
            {SDL_SCANCODE_S, PAD_BUTTON_Y},
            {SDL_SCANCODE_RETURN, PAD_BUTTON_START},
            {SDL_SCANCODE_D, PAD_TRIGGER_Z},
            {SDL_SCANCODE_Q, PAD_TRIGGER_L},
            {SDL_SCANCODE_W, PAD_TRIGGER_R},
            {SDL_SCANCODE_T, PAD_BUTTON_UP},
            {SDL_SCANCODE_G, PAD_BUTTON_DOWN},
            {SDL_SCANCODE_F, PAD_BUTTON_LEFT},
            {SDL_SCANCODE_H, PAD_BUTTON_RIGHT},
        },
    .axes =
        {
            {SDL_SCANCODE_RIGHT, PAD_AXIS_LEFT_X_POS, 0},
            {SDL_SCANCODE_LEFT, PAD_AXIS_LEFT_X_NEG, 0},
            {SDL_SCANCODE_UP, PAD_AXIS_LEFT_Y_POS, 0},
            {SDL_SCANCODE_DOWN, PAD_AXIS_LEFT_Y_NEG, 0},
            {SDL_SCANCODE_L, PAD_AXIS_RIGHT_X_POS, 0},
            {SDL_SCANCODE_J, PAD_AXIS_RIGHT_X_NEG, 0},
            {SDL_SCANCODE_I, PAD_AXIS_RIGHT_Y_POS, 0},
            {SDL_SCANCODE_K, PAD_AXIS_RIGHT_Y_NEG, 0},
            {SDL_SCANCODE_Q, PAD_AXIS_TRIGGER_L, 0},
            {SDL_SCANCODE_W, PAD_AXIS_TRIGGER_R, 0},
        },
};

// aurora reads a port either from the keyboard or from its gamepad, never both: the
// keyboard plays only while no gamepad is connected to its port. Checked at every read,
// so a gamepad can be plugged in or out at any moment.
void choose_keyboard_or_gamepad() {
    const bool gamepad_connected = PADGetIndexForPort(KEYBOARD_PORT) >= 0;
    PADSetKeyboardActive(KEYBOARD_PORT, gamepad_connected ? FALSE : TRUE);
}

// With a gamepad on controller 1, aurora reads only it: the keyboard's controls are added
// (input/bindings.h) so the keyboard still plays. Without one, aurora reads the keyboard itself.
void add_keyboard_over_gamepad(PADStatus& status) {
    if (PADGetIndexForPort(KEYBOARD_PORT) >= 0 && status.err == PAD_ERR_NONE) bindings::add_keyboard(status);
}

// ---- Scripted input, for automated tests ----
// MP5_INPUT_SCRIPT=<file>: each line "<start seconds> <hold seconds> <BUTTON[+BUTTON...]>",
// counted from the game's first PADRead; the buttons are added to port 1's status.
// Buttons: A B X Y Z L R START UP DOWN LEFT RIGHT (D-pad), SUP SDOWN SLEFT SRIGHT (stick).
struct ScriptedPress {
    double start = 0, hold = 0;
    uint16_t buttons = 0;
    int8_t stick_x = 0, stick_y = 0;
};
struct InputScript {
    bool loaded = false;
    std::vector<ScriptedPress> presses;
    std::chrono::steady_clock::time_point origin;
};
InputScript g_script;

ScriptedPress parse_buttons(ScriptedPress press, const std::string& names) {
    std::istringstream parts(names);
    std::string name;
    while (std::getline(parts, name, '+')) {
        if (name == "A") press.buttons |= PAD_BUTTON_A;
        else if (name == "B") press.buttons |= PAD_BUTTON_B;
        else if (name == "X") press.buttons |= PAD_BUTTON_X;
        else if (name == "Y") press.buttons |= PAD_BUTTON_Y;
        else if (name == "Z") press.buttons |= PAD_TRIGGER_Z;
        else if (name == "L") press.buttons |= PAD_TRIGGER_L;
        else if (name == "R") press.buttons |= PAD_TRIGGER_R;
        else if (name == "START") press.buttons |= PAD_BUTTON_START;
        else if (name == "UP") press.buttons |= PAD_BUTTON_UP;
        else if (name == "DOWN") press.buttons |= PAD_BUTTON_DOWN;
        else if (name == "LEFT") press.buttons |= PAD_BUTTON_LEFT;
        else if (name == "RIGHT") press.buttons |= PAD_BUTTON_RIGHT;
        else if (name == "SUP") press.stick_y = 100;
        else if (name == "SDOWN") press.stick_y = -100;
        else if (name == "SLEFT") press.stick_x = -100;
        else if (name == "SRIGHT") press.stick_x = 100;
    }
    return press;
}

void load_input_script() {
    g_script.loaded = true;
    g_script.origin = std::chrono::steady_clock::now();
    const char* path = std::getenv("MP5_INPUT_SCRIPT");
    if (path == nullptr || *path == 0) {
        return;
    }
    std::ifstream file(path);
    std::string line;
    while (std::getline(file, line)) {
        std::istringstream words(line);
        ScriptedPress press;
        std::string names;
        if (!(words >> press.start >> press.hold >> names) || line[0] == '#') {
            continue;
        }
        press = parse_buttons(press, names);
        g_script.presses.push_back(press);
    }
    runtime_log::info("pad", "input script %s: %zu presses", path, g_script.presses.size());
}

// MP5_INPUT_LIVE=<file>: a file the game watches while it runs (tools/native_live.py appends
// to it). Each new line "<hold seconds> <BUTTON[+BUTTON...]>" is pressed from the moment it is
// read; same button names as the script.
struct LiveInput {
    std::string path;
    std::streamoff read = 0;
    std::chrono::steady_clock::time_point next_check;
};
LiveInput g_live;

ScriptedPress parse_buttons(ScriptedPress press, const std::string& names);

void poll_live_input(double now) {
    if (g_live.path.empty() || std::chrono::steady_clock::now() < g_live.next_check) {
        return;
    }
    g_live.next_check = std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
    std::ifstream file(g_live.path, std::ios::binary);
    if (!file) {
        return;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size <= g_live.read) {
        if (size < g_live.read) g_live.read = 0;
        return;
    }
    file.seekg(g_live.read);
    std::string line;
    while (std::getline(file, line)) {
        if (file.eof()) {
            break;  // a line still being written
        }
        g_live.read = file.tellg();
        std::istringstream words(line);
        ScriptedPress press;
        std::string names;
        if (words >> press.hold >> names) {
            press.start = now;
            g_script.presses.push_back(parse_buttons(press, names));
        }
    }
}

void apply_input_script(PADStatus& status) {
    if (!g_script.loaded) {
        load_input_script();
        if (const char* live = std::getenv("MP5_INPUT_LIVE")) {
            g_live.path = live;
            std::ifstream file(g_live.path, std::ios::binary | std::ios::ate);
            g_live.read = file ? static_cast<std::streamoff>(file.tellg()) : 0;
            runtime_log::info("pad", "live input from %s", live);
        }
    }
    poll_live_input(std::chrono::duration<double>(std::chrono::steady_clock::now() - g_script.origin).count());
    if (g_script.presses.empty()) {
        return;
    }
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_script.origin).count();
    for (const ScriptedPress& press : g_script.presses) {
        if (now >= press.start && now < press.start + press.hold) {
            status.button |= press.buttons;
            if (press.stick_x != 0) status.stickX = press.stick_x;
            if (press.stick_y != 0) status.stickY = press.stick_y;
            status.err = PAD_ERR_NONE;
        }
    }
}

void write_status(uint32_t guest_address, const PADStatus& status) {
    guest_memory::write16(guest_address + BUTTONS_OFFSET, status.button);
    guest_memory::write8(guest_address + STICK_X_OFFSET, static_cast<uint8_t>(status.stickX));
    guest_memory::write8(guest_address + STICK_Y_OFFSET, static_cast<uint8_t>(status.stickY));
    guest_memory::write8(guest_address + C_STICK_X_OFFSET, static_cast<uint8_t>(status.substickX));
    guest_memory::write8(guest_address + C_STICK_Y_OFFSET, static_cast<uint8_t>(status.substickY));
    guest_memory::write8(guest_address + TRIGGER_LEFT_OFFSET, status.triggerLeft);
    guest_memory::write8(guest_address + TRIGGER_RIGHT_OFFSET, status.triggerRight);
    guest_memory::write8(guest_address + ANALOG_A_OFFSET, status.analogA);
    guest_memory::write8(guest_address + ANALOG_B_OFFSET, status.analogB);
    guest_memory::write8(guest_address + ERROR_OFFSET, static_cast<uint8_t>(status.err));
}

// BOOL PADInit(void). The keyboard layout has to be given before aurora's PADInit, which
// takes it as the starting layout.
uint32_t PADInitNative() { return pad_input::initialize() ? 1u : 0u; }
PPC_NATIVE_OVERRIDE(8014C8EC, PADInitNative, uint32_t, (), ());

// Holding the controllers back from the game (pad_input.h), and Z + Start for the menu.
bool g_holding_back = false;

bool anything_held(const PADStatus& s) {
    return s.button != 0 || std::abs(s.stickX) > 30 || std::abs(s.stickY) > 30 || std::abs(s.substickX) > 30 ||
           std::abs(s.substickY) > 30 || s.triggerLeft > 60 || s.triggerRight > 60;
}

// Z + Start on the first controller opens the PC Settings menu. While Z is held, Start does not reach
// the game (it would pause it), and after the combination nothing does until it is let go.
void watch_for_menu(PADStatus& first) {
    if ((first.button & PAD_TRIGGER_Z) && (first.button & PAD_BUTTON_START)) {
        pc_settings_menu::request_open();
        g_holding_back = true;
    }
    if (first.button & PAD_TRIGGER_Z) {
        first.button &= ~PAD_BUTTON_START;
    }
}

// u32 PADRead(PADStatus status[4]): the four ports, in the game's array; returns the ports
// whose controller can rumble, as the console's PADRead does.
uint32_t PADReadNative(uint32_t status_address) {
    choose_keyboard_or_gamepad();
    PADStatus statuses[PAD_CHANMAX]{};
    uint32_t rumble_ports = PADRead(statuses);
    add_keyboard_over_gamepad(statuses[KEYBOARD_PORT]);
    apply_input_script(statuses[KEYBOARD_PORT]);
    watch_for_menu(statuses[KEYBOARD_PORT]);
    if (g_holding_back) {
        bool held = false;
        for (const PADStatus& status : statuses) held |= status.err == PAD_ERR_NONE && anything_held(status);
        if (held) {
            for (PADStatus& status : statuses) {
                const s8 err = status.err;
                status = PADStatus{};
                status.err = err;
            }
        } else {
            g_holding_back = false;
        }
    }
    // Online play: every player's controller for this frame, the same on every PC (netplay.h).
    netplay::exchange(statuses, rumble_ports);
    // Tests and online play: record, replay or hash this frame (netplay/replay.h).
    replay::process_frame(statuses, rumble_ports);
    rollback_test::on_pad(statuses, rumble_ports);
    for (uint32_t port = 0; port < PAD_CHANMAX; ++port) {
        write_status(status_address + port * GUEST_STATUS_SIZE, statuses[port]);
    }
    return rumble_ports;
}
PPC_NATIVE_OVERRIDE(8014CA3C, PADReadNative, uint32_t, (uint32_t status_address), (status_address));

// BOOL PADReset(u32 mask) and BOOL PADRecalibrate(u32 mask): on the console they ask the
// controllers in `mask` to identify themselves again (and to take their current stick
// positions as the centre). SDL keeps the gamepads ready, so there is nothing to do.
uint32_t PADResetNative(uint32_t port_mask) { return static_cast<uint32_t>(PADReset(port_mask)); }
PPC_NATIVE_OVERRIDE(8014C6C8, PADResetNative, uint32_t, (uint32_t port_mask), (port_mask));

uint32_t PADRecalibrateNative(uint32_t port_mask) { return static_cast<uint32_t>(PADRecalibrate(port_mask)); }
PPC_NATIVE_OVERRIDE(8014C7D8, PADRecalibrateNative, uint32_t, (uint32_t port_mask), (port_mask));

// void PADControlMotor(s32 port, u32 command): starts or stops the rumble of a controller
// (PAD_MOTOR_RUMBLE, PAD_MOTOR_STOP or PAD_MOTOR_STOP_HARD).
void PADControlMotorNative(uint32_t port, uint32_t command) {
    // Rumble off in the PC Settings menu: every request becomes a stop.
    // Online, each port is a player: only this PC's player rumbles, on this PC's controller.
    const int controller = netplay::local_controller_for_port(port);
    if (controller < 0) return;
    PADControlMotor(static_cast<uint32_t>(controller), settings::current().rumble ? command : PAD_MOTOR_STOP);
}
PPC_NATIVE_OVERRIDE_VOID(8014CD3C, PADControlMotorNative, (uint32_t port, uint32_t command), (port, command));

}  // namespace

namespace pad_input {

bool initialize() {
    static bool done = false;
    static BOOL initialized = FALSE;
    if (!done) {
        PADSetDefaultKeyBindings(KEYBOARD_PORT, &DOLPHIN_KEYS);
        initialized = PADInit();
        bindings::load();  // the player's keys over the default layout
        done = true;
    }
    choose_keyboard_or_gamepad();
    return initialized != FALSE;
}

PADStatus read_for_menu() {
    choose_keyboard_or_gamepad();
    PADStatus statuses[PAD_CHANMAX]{};
    PADRead(statuses);
    add_keyboard_over_gamepad(statuses[KEYBOARD_PORT]);
    apply_input_script(statuses[KEYBOARD_PORT]);
    return statuses[KEYBOARD_PORT];
}

void hold_back_until_released() { g_holding_back = true; }

}  // namespace pad_input
