#include "kernel/input.hpp"

#include <stddef.h>
#include <stdint.h>

#include "abi/savanxp_abi.h"

/* The keyboard core: what a key means, independent of the device that
 * reported it. Drivers hand in set 1 positions (input::submit_scancode); this
 * file keeps the modifier and lock state, applies the layout and emits
 * input::KeyEvent. See docs/kernel/INPUT.md. */

namespace {

bool g_left_shift_pressed = false;
bool g_right_shift_pressed = false;
bool g_left_ctrl_pressed = false;
bool g_right_ctrl_pressed = false;
bool g_left_alt_pressed = false;
bool g_right_alt_pressed = false;
bool g_caps_lock_enabled = false;
bool g_num_lock_enabled = false;
bool g_scroll_lock_enabled = false;
// Which keys are down, by set 1 position (bit 7 for the 0xE0 ones): a make
// code for a key already down is the keyboard repeating it.
bool g_keys_down[256] = {};
// The dead key pressed last, waiting for the key it accents (a table entry
// with kDead), or 0.
uint32_t g_pending_dead = 0;

bool keyboard_shift_active() {
    return g_left_shift_pressed || g_right_shift_pressed;
}

bool keyboard_ctrl_active() {
    return g_left_ctrl_pressed || g_right_ctrl_pressed;
}

bool keyboard_alt_active() {
    return g_left_alt_pressed || g_right_alt_pressed;
}

bool keyboard_alt_gr_active() {
    return g_right_alt_pressed;
}

uint32_t lock_modifiers() {
    uint32_t modifiers = 0;
    if (g_caps_lock_enabled) {
        modifiers |= input::modifier_caps_lock;
    }
    if (g_num_lock_enabled) {
        modifiers |= input::modifier_num_lock;
    }
    if (g_scroll_lock_enabled) {
        modifiers |= input::modifier_scroll_lock;
    }
    return modifiers;
}

uint32_t current_modifiers() {
    uint32_t modifiers = lock_modifiers();
    if (keyboard_shift_active()) {
        modifiers |= input::modifier_shift;
    }
    if (keyboard_ctrl_active()) {
        modifiers |= input::modifier_ctrl;
    }
    if (keyboard_alt_active()) {
        modifiers |= input::modifier_alt;
    }
    if (keyboard_alt_gr_active()) {
        modifiers |= input::modifier_alt_gr;
    }
    // Left and right Win are the extended positions 0x5b and 0x5c.
    if (g_keys_down[0xdb] || g_keys_down[0xdc]) {
        modifiers |= input::modifier_super;
    }
    return modifiers;
}

/* A letter Caps Lock changes: a to z and the lower case letters of Latin-1
 * (the N with tilde, the accented vowels), whose shifted entry is the upper
 * case one. */
bool is_cased_letter(uint32_t value) {
    return (value >= 'a' && value <= 'z') || (value >= 0xe0 && value <= 0xfe && value != 0xf7);
}

/* Scancode -> character tables, one family per layout, indexed by set 1
 * position from 0x00 to 0x58, the last key of a 102-key ISO keyboard (F12).
 * An entry is a Unicode code point; positions that type nothing here
 * (function keys, the keypad, which translate_keypad handles) are 0.
 *
 * ES-LA is Latin American Spanish, as Windows' "Latin American" layout
 * places it, and ES Spanish as Windows' "Spanish" layout does. EN is US
 * QWERTY; it has no AltGr, so that table is all zeros and falls back to
 * normal/shifted below. On an ISO keyboard, EN's 102nd key
 * (0x56) types \ and |, as Windows' US layout does.
 *
 * A dead key types nothing itself: its entry is kDead with the accent's
 * spacing character, and the accent goes on the next key (see
 * submit_scancode and docs/kernel/INPUT.md#dead-keys). */
constexpr size_t kLayoutPositions = 0x59;

constexpr uint32_t kDead = 0x80000000u;
constexpr uint32_t kDeadAcute = kDead | U'´';
constexpr uint32_t kDeadDiaeresis = kDead | U'¨';
constexpr uint32_t kDeadCircumflex = kDead | '^';
constexpr uint32_t kDeadGrave = kDead | '`';

const uint32_t kNormalEsLa[kLayoutPositions] = {
    /* 0x00 */ 0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '\'', U'¿', '\b', '\t',
    /* 0x10 */ 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', kDeadAcute, '+', '\n', 0, 'a', 's',
    /* 0x20 */ 'd', 'f', 'g', 'h', 'j', 'k', 'l', U'ñ', '{', '|', 0, '}', 'z', 'x', 'c', 'v',
    /* 0x30 */ 'b', 'n', 'm', ',', '.', '-', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    /* 0x40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x50 */ 0, 0, 0, 0, 0, 0, '<', 0, 0,
};
const uint32_t kShiftedEsLa[kLayoutPositions] = {
    /* 0x00 */ 0, 27, '!', '"', '#', '$', '%', '&', '/', '(', ')', '=', '?', U'¡', '\b', '\t',
    /* 0x10 */ 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', kDeadDiaeresis, '*', '\n', 0, 'A', 'S',
    /* 0x20 */ 'D', 'F', 'G', 'H', 'J', 'K', 'L', U'Ñ', '[', U'°', 0, ']', 'Z', 'X', 'C', 'V',
    /* 0x30 */ 'B', 'N', 'M', ';', ':', '_', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    /* 0x40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x50 */ 0, 0, 0, 0, 0, 0, '>', 0, 0,
};
const uint32_t kAltGrEsLa[kLayoutPositions] = {
    /* 0x00 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, '\\', 0, 0, 0,
    /* 0x10 */ '@', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, '~', 0, 0, 0, 0,
    /* 0x20 */ 0, 0, 0, 0, 0, 0, 0, 0, kDeadCircumflex, U'¬', 0, kDeadGrave, 0, 0, 0, 0,
    /* 0x30 */ 0, 0, 0, 0, 0, 0, 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    /* 0x40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x50 */ 0, 0, 0, 0, 0, 0, 0, 0, 0,
};
const uint32_t kNormalEn[kLayoutPositions] = {
    /* 0x00 */ 0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b', '\t',
    /* 0x10 */ 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n', 0, 'a', 's',
    /* 0x20 */ 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\', 'z', 'x', 'c', 'v',
    /* 0x30 */ 'b', 'n', 'm', ',', '.', '/', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    /* 0x40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x50 */ 0, 0, 0, 0, 0, 0, '\\', 0, 0,
};
const uint32_t kShiftedEn[kLayoutPositions] = {
    /* 0x00 */ 0, 27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b', '\t',
    /* 0x10 */ 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n', 0, 'A', 'S',
    /* 0x20 */ 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0, '|', 'Z', 'X', 'C', 'V',
    /* 0x30 */ 'B', 'N', 'M', '<', '>', '?', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    /* 0x40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x50 */ 0, 0, 0, 0, 0, 0, '|', 0, 0,
};
const uint32_t kAltGrEn[kLayoutPositions] = {};
const uint32_t kNormalEs[kLayoutPositions] = {
    /* 0x00 */ 0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '\'', U'¡', '\b', '\t',
    /* 0x10 */ 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', kDeadGrave, '+', '\n', 0, 'a', 's',
    /* 0x20 */ 'd', 'f', 'g', 'h', 'j', 'k', 'l', U'ñ', kDeadAcute, U'º', 0, U'ç', 'z', 'x', 'c', 'v',
    /* 0x30 */ 'b', 'n', 'm', ',', '.', '-', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    /* 0x40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x50 */ 0, 0, 0, 0, 0, 0, '<', 0, 0,
};
const uint32_t kShiftedEs[kLayoutPositions] = {
    /* 0x00 */ 0, 27, '!', '"', U'·', '$', '%', '&', '/', '(', ')', '=', '?', U'¿', '\b', '\t',
    /* 0x10 */ 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', kDeadCircumflex, '*', '\n', 0, 'A', 'S',
    /* 0x20 */ 'D', 'F', 'G', 'H', 'J', 'K', 'L', U'Ñ', kDeadDiaeresis, U'ª', 0, U'Ç', 'Z', 'X', 'C', 'V',
    /* 0x30 */ 'B', 'N', 'M', ';', ':', '_', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    /* 0x40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x50 */ 0, 0, 0, 0, 0, 0, '>', 0, 0,
};
const uint32_t kAltGrEs[kLayoutPositions] = {
    /* 0x00 */ 0, 0, '|', '@', '#', '~', U'€', U'¬', 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x10 */ 0, 0, U'€', 0, 0, 0, 0, 0, 0, 0, '[', ']', 0, 0, 0, 0,
    /* 0x20 */ 0, 0, 0, 0, 0, 0, 0, 0, '{', '\\', 0, '}', 0, 0, 0, 0,
    /* 0x30 */ 0, 0, 0, 0, 0, 0, 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    /* 0x40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x50 */ 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

/* What a dead key's accent makes of the letter after it: the precomposed
 * Latin-1 letter. A pair not listed has no such letter, and the accent is
 * typed alone before the key. */
struct Composition {
    uint32_t accent;
    uint32_t base;
    uint32_t composed;
};

const Composition kCompositions[] = {
    {U'´', 'a', U'á'}, {U'´', 'e', U'é'}, {U'´', 'i', U'í'}, {U'´', 'o', U'ó'}, {U'´', 'u', U'ú'},
    {U'´', 'y', U'ý'}, {U'´', 'A', U'Á'}, {U'´', 'E', U'É'}, {U'´', 'I', U'Í'}, {U'´', 'O', U'Ó'},
    {U'´', 'U', U'Ú'}, {U'´', 'Y', U'Ý'},
    {U'¨', 'a', U'ä'}, {U'¨', 'e', U'ë'}, {U'¨', 'i', U'ï'}, {U'¨', 'o', U'ö'}, {U'¨', 'u', U'ü'},
    {U'¨', 'y', U'ÿ'}, {U'¨', 'A', U'Ä'}, {U'¨', 'E', U'Ë'}, {U'¨', 'I', U'Ï'}, {U'¨', 'O', U'Ö'},
    {U'¨', 'U', U'Ü'},
    {'^', 'a', U'â'}, {'^', 'e', U'ê'}, {'^', 'i', U'î'}, {'^', 'o', U'ô'}, {'^', 'u', U'û'},
    {'^', 'A', U'Â'}, {'^', 'E', U'Ê'}, {'^', 'I', U'Î'}, {'^', 'O', U'Ô'}, {'^', 'U', U'Û'},
    {'`', 'a', U'à'}, {'`', 'e', U'è'}, {'`', 'i', U'ì'}, {'`', 'o', U'ò'}, {'`', 'u', U'ù'},
    {'`', 'A', U'À'}, {'`', 'E', U'È'}, {'`', 'I', U'Ì'}, {'`', 'O', U'Ò'}, {'`', 'U', U'Ù'},
};

uint32_t compose(uint32_t accent, uint32_t base) {
    for (const Composition& entry : kCompositions) {
        if (entry.accent == accent && entry.base == base) {
            return entry.composed;
        }
    }
    return 0;
}

struct LayoutTables {
    const uint32_t* normal;
    const uint32_t* shifted;
    const uint32_t* alt_gr;
};

// Indexed by savanxp_keyboard_layout.
const LayoutTables kLayoutTables[SAVANXP_KEYBOARD_LAYOUT_COUNT] = {
    {kNormalEsLa, kShiftedEsLa, kAltGrEsLa},
    {kNormalEn, kShiftedEn, kAltGrEn},
    {kNormalEs, kShiftedEs, kAltGrEs},
};

/* The layout is a user preference, not key state: it lives apart from the
 * modifier flags above and nothing that resets them sends it back to the
 * default, US English. init applies the saved one at boot. */
savanxp_keyboard_layout g_active_layout = SAVANXP_KEYBOARD_LAYOUT_EN;

uint32_t translate_main_block(uint8_t scancode, bool shift_active, bool caps_lock_active, bool alt_gr_active) {
    const LayoutTables& tables = kLayoutTables[g_active_layout];

    if (scancode >= kLayoutPositions) {
        return 0;
    }

    if (alt_gr_active && tables.alt_gr[scancode] != 0) {
        return tables.alt_gr[scancode];
    }

    const uint32_t normal = tables.normal[scancode];
    const uint32_t shifted = tables.shifted[scancode];
    if (normal == 0) {
        return 0;
    }

    if (is_cased_letter(normal)) {
        const bool uppercase = shift_active != caps_lock_active;
        return uppercase ? shifted : normal;
    }

    return shift_active ? shifted : normal;
}

uint32_t translate_keypad(uint8_t scancode, bool shift_active, bool num_lock_active) {
    switch (scancode) {
        case 0x37: return '*';
        case 0x4a: return '-';
        case 0x4e: return '+';
        case 0x47: return (!shift_active && num_lock_active) ? '7' : 0;
        case 0x48: return (!shift_active && num_lock_active) ? '8' : 0;
        case 0x49: return (!shift_active && num_lock_active) ? '9' : 0;
        case 0x4b: return (!shift_active && num_lock_active) ? '4' : 0;
        case 0x4c: return (!shift_active && num_lock_active) ? '5' : 0;
        case 0x4d: return (!shift_active && num_lock_active) ? '6' : 0;
        case 0x4f: return (!shift_active && num_lock_active) ? '1' : 0;
        case 0x50: return (!shift_active && num_lock_active) ? '2' : 0;
        case 0x51: return (!shift_active && num_lock_active) ? '3' : 0;
        case 0x52: return (!shift_active && num_lock_active) ? '0' : 0;
        case 0x53: return (!shift_active && num_lock_active) ? '.' : 0;
        default: return 0;
    }
}

uint32_t translate_character(uint8_t scancode, bool extended) {
    const bool shift_active = keyboard_shift_active();
    if (extended) {
        switch (scancode) {
            case 0x1c: return '\n';
            case 0x35: return '/';
            default: return 0;
        }
    }

    const uint32_t keypad = translate_keypad(scancode, shift_active, g_num_lock_enabled);
    if (keypad != 0) {
        return keypad;
    }

    return translate_main_block(scancode, shift_active, g_caps_lock_enabled, keyboard_alt_gr_active());
}

uint32_t translate_key_code(uint8_t scancode, bool extended) {
    if (extended) {
        switch (scancode) {
            case 0x1c: return SAVANXP_KEY_ENTER;
            case 0x1d: return SAVANXP_KEY_CTRL;
            case 0x35: return SAVANXP_KEY_NONE;
            case 0x38: return SAVANXP_KEY_ALT_GR;
            case 0x47: return SAVANXP_KEY_HOME;
            case 0x48: return SAVANXP_KEY_UP;
            case 0x49: return SAVANXP_KEY_PAGE_UP;
            case 0x4b: return SAVANXP_KEY_LEFT;
            case 0x4d: return SAVANXP_KEY_RIGHT;
            case 0x4f: return SAVANXP_KEY_END;
            case 0x50: return SAVANXP_KEY_DOWN;
            case 0x51: return SAVANXP_KEY_PAGE_DOWN;
            case 0x52: return SAVANXP_KEY_INSERT;
            case 0x53: return SAVANXP_KEY_DELETE;
            case 0x5b:
            case 0x5c:
                return SAVANXP_KEY_SUPER;
            case 0x5d:
                return SAVANXP_KEY_MENU;
            default:
                return SAVANXP_KEY_NONE;
        }
    }

    switch (scancode) {
        case 0x01: return SAVANXP_KEY_ESC;
        case 0x0e: return SAVANXP_KEY_BACKSPACE;
        case 0x0f: return SAVANXP_KEY_TAB;
        case 0x1c: return SAVANXP_KEY_ENTER;
        case 0x1d: return SAVANXP_KEY_CTRL;
        case 0x2a:
        case 0x36:
            return SAVANXP_KEY_SHIFT;
        case 0x38: return SAVANXP_KEY_ALT;
        case 0x3a: return SAVANXP_KEY_CAPSLOCK;
        case 0x3b: return SAVANXP_KEY_F1;
        case 0x3c: return SAVANXP_KEY_F2;
        case 0x3d: return SAVANXP_KEY_F3;
        case 0x3e: return SAVANXP_KEY_F4;
        case 0x3f: return SAVANXP_KEY_F5;
        case 0x40: return SAVANXP_KEY_F6;
        case 0x41: return SAVANXP_KEY_F7;
        case 0x42: return SAVANXP_KEY_F8;
        case 0x43: return SAVANXP_KEY_F9;
        case 0x44: return SAVANXP_KEY_F10;
        case 0x45: return SAVANXP_KEY_NUMLOCK;
        case 0x46: return SAVANXP_KEY_SCROLLLOCK;
        case 0x47: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_HOME;
        case 0x48: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_UP;
        case 0x49: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_PAGE_UP;
        case 0x4b: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_LEFT;
        case 0x4d: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_RIGHT;
        case 0x4f: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_END;
        case 0x50: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_DOWN;
        case 0x51: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_PAGE_DOWN;
        case 0x52: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_INSERT;
        case 0x53: return g_num_lock_enabled ? SAVANXP_KEY_NONE : SAVANXP_KEY_DELETE;
        case 0x57: return SAVANXP_KEY_F11;
        case 0x58: return SAVANXP_KEY_F12;
        default: return SAVANXP_KEY_NONE;
    }
}

/* A key with no SAVANXP_KEY_* name of its own goes out as the character it
 * types, so its key code is that character. */
void emit_key_event(uint32_t key, bool pressed, uint32_t character, bool repeat = false) {
    if (key == SAVANXP_KEY_NONE && character == 0) {
        return;
    }

    input::submit_key_event({
        .key = key != SAVANXP_KEY_NONE ? key : character,
        .pressed = pressed,
        .character = pressed ? character : 0,
        .modifiers = current_modifiers() | (repeat ? input::modifier_repeat : 0u),
    });
}

/* A character that no key of its own typed (an accent typed alone), as a
 * press and a release with the character as key code. */
void type_alone(uint32_t character) {
    emit_key_event(SAVANXP_KEY_NONE, true, character);
    emit_key_event(SAVANXP_KEY_NONE, false, character);
}

/* Ctrl or Alt held, without AltGr: a key makes a shortcut, not text, so a
 * dead key neither waits nor accents it. */
bool shortcut_active() {
    return (keyboard_ctrl_active() || keyboard_alt_active()) && !keyboard_alt_gr_active();
}

/* Keys pressed between a dead key and the key it accents, which leave the
 * accent waiting: Shift to type a capital, AltGr, and the locks. */
bool is_modifier_key(uint32_t key_code) {
    switch (key_code) {
        case SAVANXP_KEY_SHIFT:
        case SAVANXP_KEY_CTRL:
        case SAVANXP_KEY_ALT:
        case SAVANXP_KEY_ALT_GR:
        case SAVANXP_KEY_CAPSLOCK:
        case SAVANXP_KEY_NUMLOCK:
        case SAVANXP_KEY_SCROLLLOCK:
            return true;
        default:
            return false;
    }
}

void update_modifier_state(uint8_t scancode, bool extended, bool pressed) {
    if (extended) {
        switch (scancode) {
            case 0x1d:
                g_right_ctrl_pressed = pressed;
                return;
            case 0x38:
                g_right_alt_pressed = pressed;
                return;
            default:
                return;
        }
    }

    switch (scancode) {
        case 0x1d:
            g_left_ctrl_pressed = pressed;
            return;
        case 0x2a:
            g_left_shift_pressed = pressed;
            return;
        case 0x36:
            g_right_shift_pressed = pressed;
            return;
        case 0x38:
            g_left_alt_pressed = pressed;
            return;
        default:
            return;
    }
}

void update_lock_state(uint8_t scancode, bool pressed) {
    if (!pressed) {
        return;
    }

    switch (scancode) {
        case 0x3a:
            g_caps_lock_enabled = !g_caps_lock_enabled;
            break;
        case 0x45:
            g_num_lock_enabled = !g_num_lock_enabled;
            break;
        case 0x46:
            g_scroll_lock_enabled = !g_scroll_lock_enabled;
            break;
        default:
            return;
    }
    input::notify_keyboard_leds(lock_modifiers());
}

} // namespace

namespace input {

void submit_scancode(uint8_t scancode, bool extended, bool pressed) {
    scancode = static_cast<uint8_t>(scancode & 0x7fu);

    update_modifier_state(scancode, extended, pressed);
    if (!extended) {
        update_lock_state(scancode, pressed);
    }

    const size_t position = scancode | (extended ? 0x80u : 0u);
    const bool repeat = pressed && g_keys_down[position];
    g_keys_down[position] = pressed;

    const uint32_t key_code = translate_key_code(scancode, extended);
    const uint32_t translated = translate_character(scancode, extended);

    if ((translated & kDead) != 0) {
        // A dead key's press and release type nothing; the accent waits.
        if (pressed && !repeat && !shortcut_active()) {
            if (g_pending_dead != 0) {
                // Two dead keys in a row: both accents, alone.
                type_alone(g_pending_dead & ~kDead);
                type_alone(translated & ~kDead);
                g_pending_dead = 0;
            } else {
                g_pending_dead = translated;
            }
        }
        return;
    }

    if (pressed && g_pending_dead != 0 && !is_modifier_key(key_code)) {
        const uint32_t accent = g_pending_dead & ~kDead;
        g_pending_dead = 0;
        // A shortcut, a key that types nothing (an arrow) or a control
        // character (Enter, Tab, Backspace, Esc) drops the accent.
        if (translated >= 0x20 && translated != 0x7f && !shortcut_active()) {
            const uint32_t composed = translated == ' ' ? accent : compose(accent, translated);
            // The key keeps its own key code (the letter, the space bar),
            // and types the accented letter, as WM_KEYDOWN 'A' with WM_CHAR
            // 'á' on Windows.
            const uint32_t key = key_code != SAVANXP_KEY_NONE ? key_code : translated;
            if (composed != 0) {
                emit_key_event(key, true, composed, repeat);
                return;
            }
            type_alone(accent);
        }
    }

    emit_key_event(key_code, pressed, translated, repeat);
}

void submit_key(uint32_t key, bool pressed) {
    emit_key_event(key, pressed, 0);
}

bool set_keyboard_layout(int layout) {
    if (layout < 0 || layout >= SAVANXP_KEYBOARD_LAYOUT_COUNT) {
        return false;
    }
    g_active_layout = static_cast<savanxp_keyboard_layout>(layout);
    // An accent waiting belongs to the layout it was typed on.
    g_pending_dead = 0;
    return true;
}

int keyboard_layout() {
    return static_cast<int>(g_active_layout);
}

} // namespace input
