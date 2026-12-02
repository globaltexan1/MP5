// See bindings.h.

#include "input/bindings.h"

#include "runtime_log.h"
#include "settings.h"

#include <dolphin/pad.h>

#include <SDL3/SDL.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace bindings {
namespace {

constexpr uint32_t PAD_DEFAULT = 0xFFFFFFFFu;               // aurora's layout (GameCube), none (hotkeys)
constexpr uint32_t PAD_NONE = PAD_NATIVE_BUTTON_DISABLED;  // explicitly nothing
constexpr uint32_t KEYBOARD_PORT = PAD_CHAN0;
constexpr int AXIS_HOTKEY_THRESHOLD = 16384;  // half way

enum class Kind { BUTTON, AXIS, HOTKEY };
struct Info {
    const char* name;   // in pc_settings.ini
    const char* label;  // in the menu
    Kind kind;
    uint16_t pad_button;  // BUTTON: PAD_BUTTON_* / PAD_TRIGGER_*
    uint16_t pad_axis;    // AXIS: PAD_AXIS_*; BUTTON L/R: their analog trigger
    int default_key;      // SDL scancode (Dolphin's keyboard layout; hotkeys F1 F5 F8 Tab)
};
constexpr uint16_t NO_AXIS = 0xFFFF;
constexpr std::array<Info, ACTION_COUNT> INFO{{
    {"a", "A", Kind::BUTTON, PAD_BUTTON_A, NO_AXIS, SDL_SCANCODE_X},
    {"b", "B", Kind::BUTTON, PAD_BUTTON_B, NO_AXIS, SDL_SCANCODE_Z},
    {"x", "X", Kind::BUTTON, PAD_BUTTON_X, NO_AXIS, SDL_SCANCODE_C},
    {"y", "Y", Kind::BUTTON, PAD_BUTTON_Y, NO_AXIS, SDL_SCANCODE_S},
    {"z", "Z", Kind::BUTTON, PAD_TRIGGER_Z, NO_AXIS, SDL_SCANCODE_D},
    {"l", "L", Kind::BUTTON, PAD_TRIGGER_L, PAD_AXIS_TRIGGER_L, SDL_SCANCODE_Q},
    {"r", "R", Kind::BUTTON, PAD_TRIGGER_R, PAD_AXIS_TRIGGER_R, SDL_SCANCODE_W},
    {"start", "Start", Kind::BUTTON, PAD_BUTTON_START, NO_AXIS, SDL_SCANCODE_RETURN},
    {"dpad_up", "D-pad up", Kind::BUTTON, PAD_BUTTON_UP, NO_AXIS, SDL_SCANCODE_T},
    {"dpad_down", "D-pad down", Kind::BUTTON, PAD_BUTTON_DOWN, NO_AXIS, SDL_SCANCODE_G},
    {"dpad_left", "D-pad left", Kind::BUTTON, PAD_BUTTON_LEFT, NO_AXIS, SDL_SCANCODE_F},
    {"dpad_right", "D-pad right", Kind::BUTTON, PAD_BUTTON_RIGHT, NO_AXIS, SDL_SCANCODE_H},
    {"stick_up", "Stick up", Kind::AXIS, 0, PAD_AXIS_LEFT_Y_POS, SDL_SCANCODE_UP},
    {"stick_down", "Stick down", Kind::AXIS, 0, PAD_AXIS_LEFT_Y_NEG, SDL_SCANCODE_DOWN},
    {"stick_left", "Stick left", Kind::AXIS, 0, PAD_AXIS_LEFT_X_NEG, SDL_SCANCODE_LEFT},
    {"stick_right", "Stick right", Kind::AXIS, 0, PAD_AXIS_LEFT_X_POS, SDL_SCANCODE_RIGHT},
    {"cstick_up", "C-stick up", Kind::AXIS, 0, PAD_AXIS_RIGHT_Y_POS, SDL_SCANCODE_I},
    {"cstick_down", "C-stick down", Kind::AXIS, 0, PAD_AXIS_RIGHT_Y_NEG, SDL_SCANCODE_K},
    {"cstick_left", "C-stick left", Kind::AXIS, 0, PAD_AXIS_RIGHT_X_NEG, SDL_SCANCODE_J},
    {"cstick_right", "C-stick right", Kind::AXIS, 0, PAD_AXIS_RIGHT_X_POS, SDL_SCANCODE_L},
    {"menu", "Hotkey: PC Settings menu", Kind::HOTKEY, 0, NO_AXIS, SDL_SCANCODE_F1},
    {"save_state", "Hotkey: save state", Kind::HOTKEY, 0, NO_AXIS, SDL_SCANCODE_F5},
    {"load_state", "Hotkey: load state", Kind::HOTKEY, 0, NO_AXIS, SDL_SCANCODE_F8},
    {"fast_forward", "Hotkey: fast-forward (hold)", Kind::HOTKEY, 0, NO_AXIS, SDL_SCANCODE_TAB},
    {"fast_forward_toggle", "Hotkey: fast-forward (on/off)", Kind::HOTKEY, 0, NO_AXIS, SDL_SCANCODE_GRAVE},
}};

struct Binding {
    int key = SDL_SCANCODE_UNKNOWN;  // 0: none
    uint32_t pad = PAD_DEFAULT;
};
std::array<Binding, ACTION_COUNT> g_bindings;

int32_t g_applied_gamepad = -2;  // the gamepad index the gamepad controls were given to
bool g_gamepad_dirty = true;

int g_capture = -1;
bool g_capture_armed = false;  // nothing was held since the capture began
std::chrono::steady_clock::time_point g_capture_until;

std::array<bool, ACTION_COUNT> g_held{};
std::array<bool, ACTION_COUNT> g_pressed{};

bool is_axis_code(uint32_t pad) { return pad != PAD_DEFAULT && pad != PAD_NONE && PADIsAxisButton(pad); }

std::string pad_code_text(uint32_t pad) {
    if (pad == PAD_NONE) return "None";
    if (is_axis_code(pad)) {
        const char* name = PADGetNativeAxisName({static_cast<int32_t>(PADAxisButtonAxis(pad)), AXIS_SIGN_POSITIVE});
        const uint32_t axis = PADAxisButtonAxis(pad);
        const bool trigger = axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
        return std::string(name != nullptr ? name : "axis") + (trigger ? "" : PADAxisButtonNegative(pad) ? " -" : " +");
    }
    const char* name = PADGetNativeButtonName(pad);
    return name != nullptr ? name : "button " + std::to_string(pad);
}

// What aurora does for a control left at Default, on the connected gamepad.
std::string default_pad_text(int action) {
    const Info& info = INFO[action];
    if (PADGetIndexForPort(KEYBOARD_PORT) < 0) return "Default";
    if (info.kind == Kind::BUTTON) {
        u32 count = 0;
        const PADButtonMapping* mappings = PADGetButtonMappings(KEYBOARD_PORT, &count);
        for (u32 i = 0; mappings != nullptr && i < count; ++i) {
            if (mappings[i].padButton != info.pad_button) continue;
            if (mappings[i].nativeButton == static_cast<u32>(SDL_GAMEPAD_BUTTON_INVALID)) {
                return info.pad_axis == PAD_AXIS_TRIGGER_L ? "Default (left trigger)" : "Default (right trigger)";
            }
            return "Default (" + pad_code_text(mappings[i].nativeButton) + ")";
        }
    } else if (info.kind == Kind::AXIS) {
        u32 count = 0;
        const PADAxisMapping* mappings = PADGetAxisMappings(KEYBOARD_PORT, &count);
        for (u32 i = 0; mappings != nullptr && i < count; ++i) {
            if (mappings[i].padAxis != info.pad_axis) continue;
            if (mappings[i].nativeAxis.nativeAxis >= 0) {
                const char* name = PADGetNativeAxisName(mappings[i].nativeAxis);
                return std::string("Default (") + (name != nullptr ? name : "axis") +
                       (mappings[i].nativeAxis.sign == AXIS_SIGN_NEGATIVE ? " -)" : " +)");
            }
        }
    }
    return "Default";
}

void save() {
    auto& saved = settings::current().bindings;
    saved.clear();
    for (int i = 0; i < ACTION_COUNT; ++i) {
        const Binding& b = g_bindings[i];
        if (b.key == INFO[i].default_key && b.pad == PAD_DEFAULT) continue;
        char value[32];
        std::snprintf(value, sizeof value, "%d,%u", b.key, b.pad);
        saved[std::string("bind_") + INFO[i].name] = value;
    }
    settings::save(settings::current());
}

// The keyboard's controls, to aurora (port 1's key bindings).
void apply_keyboard() {
    for (int i = 0; i < FIRST_HOTKEY; ++i) {
        const Info& info = INFO[i];
        const int key = g_bindings[i].key != SDL_SCANCODE_UNKNOWN ? g_bindings[i].key : PAD_KEY_INVALID;
        if (info.kind == Kind::BUTTON) {
            PADSetKeyButtonBinding(KEYBOARD_PORT, {key, info.pad_button});
            if (info.pad_axis != NO_AXIS) PADSetKeyAxisBinding(KEYBOARD_PORT, {key, info.pad_axis, 0});
        } else {
            PADSetKeyAxisBinding(KEYBOARD_PORT, {key, info.pad_axis, 0});
        }
    }
}

// The gamepad's controls, to aurora: its own layout, then each control the player changed.
void apply_gamepad() {
    if (PADGetIndexForPort(KEYBOARD_PORT) < 0) return;
    PADRestoreDefaultMapping(KEYBOARD_PORT);
    for (int i = 0; i < FIRST_HOTKEY; ++i) {
        const Info& info = INFO[i];
        const uint32_t pad = g_bindings[i].pad;
        if (pad == PAD_DEFAULT) continue;
        if (info.kind == Kind::BUTTON) {
            PADSetButtonMapping(KEYBOARD_PORT, {pad, info.pad_button});
        }
        if (info.pad_axis != NO_AXIS) {
            PADAxisMapping mapping{{-1, AXIS_SIGN_POSITIVE}, -1, info.pad_axis};
            if (is_axis_code(pad)) {
                mapping.nativeAxis = {static_cast<int32_t>(PADAxisButtonAxis(pad)),
                                      PADAxisButtonNegative(pad) ? AXIS_SIGN_NEGATIVE : AXIS_SIGN_POSITIVE};
            } else if (pad != PAD_NONE) {
                mapping.nativeButton = static_cast<int32_t>(pad);
            }
            PADSetAxisMapping(KEYBOARD_PORT, mapping);
        }
    }
}

bool hotkey_pad_held(uint32_t pad) {
    if (pad == PAD_DEFAULT || pad == PAD_NONE) return false;
    const int32_t index = PADGetIndexForPort(KEYBOARD_PORT);
    if (index < 0) return false;
    SDL_Gamepad* gamepad = PADGetSDLGamepadForIndex(static_cast<u32>(index));
    if (gamepad == nullptr) return false;
    if (is_axis_code(pad)) {
        const int value = SDL_GetGamepadAxis(gamepad, static_cast<SDL_GamepadAxis>(PADAxisButtonAxis(pad)));
        return PADAxisButtonNegative(pad) ? value <= -AXIS_HOTKEY_THRESHOLD : value >= AXIS_HOTKEY_THRESHOLD;
    }
    return SDL_GetGamepadButton(gamepad, static_cast<SDL_GamepadButton>(pad));
}

void finish_capture() {
    // The key or button that was just chosen is still down: it is not a press of that hotkey.
    g_held[g_capture] = true;
    g_capture = -1;
    save();
    apply_keyboard();
    g_gamepad_dirty = true;
}

}  // namespace

const char* label(int action) { return action >= 0 && action < ACTION_COUNT ? INFO[action].label : ""; }

bool is_hotkey(int action) { return action >= FIRST_HOTKEY && action < ACTION_COUNT; }

int key(int action) { return action >= 0 && action < ACTION_COUNT ? g_bindings[action].key : 0; }

std::string key_text(int action) {
    const int key = g_bindings[action].key;
    if (key == SDL_SCANCODE_UNKNOWN) return "None";
    const char* name = SDL_GetScancodeName(static_cast<SDL_Scancode>(key));
    return name != nullptr && name[0] != '\0' ? name : "key " + std::to_string(key);
}

std::string pad_text(int action) {
    const uint32_t pad = g_bindings[action].pad;
    if (pad == PAD_DEFAULT) return is_hotkey(action) ? "None" : default_pad_text(action);
    return pad_code_text(pad);
}

void load() {
    for (int i = 0; i < ACTION_COUNT; ++i) g_bindings[i] = {INFO[i].default_key, PAD_DEFAULT};
    for (const auto& [name, value] : settings::current().bindings) {
        for (int i = 0; i < ACTION_COUNT; ++i) {
            if (name != std::string("bind_") + INFO[i].name) continue;
            int key = 0;
            unsigned pad = PAD_DEFAULT;
            if (std::sscanf(value.c_str(), "%d,%u", &key, &pad) == 2) g_bindings[i] = {key, pad};
        }
    }
    apply_keyboard();
    g_gamepad_dirty = true;
}

void reset_all() {
    for (int i = 0; i < ACTION_COUNT; ++i) g_bindings[i] = {INFO[i].default_key, PAD_DEFAULT};
    save();
    apply_keyboard();
    g_gamepad_dirty = true;
}

void begin_capture(int action) {
    if (action < 0 || action >= ACTION_COUNT) return;
    g_capture = action;
    g_capture_armed = false;
    g_capture_until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
}

bool capturing() { return g_capture >= 0; }
int capture_action() { return g_capture; }

bool capture_key(int scancode) {
    if (g_capture < 0) return false;
    if (scancode == SDL_SCANCODE_ESCAPE) {
        g_capture = -1;
    } else if (scancode == SDL_SCANCODE_BACKSPACE || scancode == SDL_SCANCODE_DELETE) {
        g_bindings[g_capture].key = SDL_SCANCODE_UNKNOWN;
        finish_capture();
    } else {
        g_bindings[g_capture].key = scancode;
        finish_capture();
    }
    return true;
}

void update(bool window_focused) {
    const int32_t index = PADGetIndexForPort(KEYBOARD_PORT);
    if (index != g_applied_gamepad || g_gamepad_dirty) {
        g_applied_gamepad = index;
        g_gamepad_dirty = false;
        apply_gamepad();
    }

    if (g_capture >= 0) {
        const s32 button = PADGetNativeButtonPressed(KEYBOARD_PORT);
        const PADSignedNativeAxis axis = PADGetNativeAxisPulled(KEYBOARD_PORT);
        const bool something = button >= 0 || axis.nativeAxis >= 0;
        if (!g_capture_armed) {
            g_capture_armed = !something;  // the press that began the capture must be let go first
        } else if (button >= 0) {
            g_bindings[g_capture].pad = static_cast<uint32_t>(button);
            finish_capture();
        } else if (axis.nativeAxis >= 0) {
            g_bindings[g_capture].pad = PADEncodeAxisButton(static_cast<u32>(axis.nativeAxis),
                                                            axis.sign == AXIS_SIGN_NEGATIVE);
            finish_capture();
        }
        if (g_capture >= 0 && std::chrono::steady_clock::now() > g_capture_until) g_capture = -1;
    }

    const bool* keys = SDL_GetKeyboardState(nullptr);
    for (int i = FIRST_HOTKEY; i < ACTION_COUNT; ++i) {
        const Binding& b = g_bindings[i];
        const bool key = window_focused && keys != nullptr && b.key != SDL_SCANCODE_UNKNOWN && keys[b.key];
        const bool held = g_capture < 0 && (key || hotkey_pad_held(b.pad));
        g_pressed[i] = held && !g_held[i];
        g_held[i] = held;
    }
}

void add_keyboard(PADStatus& status) {
    if (g_capture >= 0) return;
    const bool* keys = SDL_GetKeyboardState(nullptr);
    if (keys == nullptr) return;
    constexpr int STICK_FULL = 100;    // a GameCube stick's reach, as aurora's keyboard gives it
    constexpr int TRIGGER_FULL = 200;
    int stick_x = 0, stick_y = 0, c_x = 0, c_y = 0;
    for (int i = 0; i < FIRST_HOTKEY; ++i) {
        const int key = g_bindings[i].key;
        if (key == SDL_SCANCODE_UNKNOWN || !keys[key]) continue;
        const Info& info = INFO[i];
        if (info.kind == Kind::BUTTON) {
            status.button |= info.pad_button;
            if (info.pad_axis == PAD_AXIS_TRIGGER_L) status.triggerLeft = TRIGGER_FULL;
            if (info.pad_axis == PAD_AXIS_TRIGGER_R) status.triggerRight = TRIGGER_FULL;
            continue;
        }
        switch (info.pad_axis) {
            case PAD_AXIS_LEFT_Y_POS: stick_y += STICK_FULL; break;
            case PAD_AXIS_LEFT_Y_NEG: stick_y -= STICK_FULL; break;
            case PAD_AXIS_LEFT_X_POS: stick_x += STICK_FULL; break;
            case PAD_AXIS_LEFT_X_NEG: stick_x -= STICK_FULL; break;
            case PAD_AXIS_RIGHT_Y_POS: c_y += STICK_FULL; break;
            case PAD_AXIS_RIGHT_Y_NEG: c_y -= STICK_FULL; break;
            case PAD_AXIS_RIGHT_X_POS: c_x += STICK_FULL; break;
            case PAD_AXIS_RIGHT_X_NEG: c_x -= STICK_FULL; break;
            default: break;
        }
    }
    // A held key wins over the gamepad's stick, which is left alone otherwise.
    if (stick_x != 0) status.stickX = static_cast<s8>(stick_x);
    if (stick_y != 0) status.stickY = static_cast<s8>(stick_y);
    if (c_x != 0) status.substickX = static_cast<s8>(c_x);
    if (c_y != 0) status.substickY = static_cast<s8>(c_y);
}

bool hotkey_held(int action) { return action >= 0 && action < ACTION_COUNT && g_held[action]; }
bool hotkey_pressed(int action) { return action >= 0 && action < ACTION_COUNT && g_pressed[action]; }

}  // namespace bindings
