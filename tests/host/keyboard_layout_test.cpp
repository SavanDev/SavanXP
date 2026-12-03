// The keyboard core's layouts (docs/kernel/INPUT.md): every printable ASCII
// character, and each character a layout types beyond ASCII, is typed by
// pressing the physical key (set 1 position) and modifiers a user of that
// layout presses for it. The expectations below describe the keyboards,
// written apart from the tables in kernel/keyboard.cpp, so a wrong table entry
// fails here. Characters are Unicode code points.

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "kernel/input.hpp"

namespace {

input::KeyEvent g_last = {};
int g_events = 0;

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        printf("  FAIL %s\n", what);
    }
}

constexpr uint8_t kLeftShift = 0x2a;
constexpr uint8_t kAlt = 0x38; // with extended, AltGr (right Alt)
constexpr uint8_t kCapsLock = 0x3a;

enum Modifier { none, shift, alt_gr };

struct Key {
    uint32_t character;
    uint8_t position;
    Modifier modifier;
};

/* The key code of the last press type_key made. */
uint32_t g_typed_key = 0;

/* The character a press of `position` types with `modifier` held, or 0. */
uint32_t type_key(uint8_t position, Modifier modifier) {
    if (modifier == shift) {
        input::submit_scancode(kLeftShift, false, true);
    } else if (modifier == alt_gr) {
        input::submit_scancode(kAlt, true, true);
    }
    g_events = 0;
    g_last = {};
    input::submit_scancode(position, false, true);
    const uint32_t typed = g_events == 1 ? g_last.character : 0;
    g_typed_key = g_events == 1 ? g_last.key : 0;
    input::submit_scancode(position, false, false);
    if (modifier == shift) {
        input::submit_scancode(kLeftShift, false, false);
    } else if (modifier == alt_gr) {
        input::submit_scancode(kAlt, true, false);
    }
    return typed;
}

/* The keys shared by both layouts: letters, digits and the space bar. */
void add_common(Key* keys, size_t& count) {
    static const uint8_t kLetterPositions[26] = {
        0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c,
    };
    for (int i = 0; i < 26; ++i) {
        keys[count++] = {static_cast<uint32_t>('a' + i), kLetterPositions[i], none};
        keys[count++] = {static_cast<uint32_t>('A' + i), kLetterPositions[i], shift};
    }
    keys[count++] = {'0', 0x0b, none};
    for (int i = 1; i <= 9; ++i) {
        keys[count++] = {static_cast<uint32_t>('0' + i), static_cast<uint8_t>(0x01 + i), none};
    }
    keys[count++] = {' ', 0x39, none};
}

/* Latin American Spanish, as Windows' "Latin American" layout has it. */
size_t es_la_keys(Key* keys) {
    size_t count = 0;
    add_common(keys, count);
    const Key specific[] = {
        {'|', 0x29, none},
        {'!', 0x02, shift}, {'"', 0x03, shift}, {'#', 0x04, shift}, {'$', 0x05, shift},
        {'%', 0x06, shift}, {'&', 0x07, shift}, {'/', 0x08, shift}, {'(', 0x09, shift},
        {')', 0x0a, shift}, {'=', 0x0b, shift},
        {'\'', 0x0c, none}, {'?', 0x0c, shift}, {'\\', 0x0c, alt_gr},
        {'@', 0x10, alt_gr},
        {'+', 0x1b, none}, {'*', 0x1b, shift}, {'~', 0x1b, alt_gr},
        {'{', 0x28, none}, {'[', 0x28, shift}, {'^', 0x28, alt_gr},
        {'}', 0x2b, none}, {']', 0x2b, shift}, {'`', 0x2b, alt_gr},
        {'<', 0x56, none}, {'>', 0x56, shift},
        {',', 0x33, none}, {';', 0x33, shift},
        {'.', 0x34, none}, {':', 0x34, shift},
        {'-', 0x35, none}, {'_', 0x35, shift},
        // Beyond ASCII.
        {U'ñ', 0x27, none}, {U'Ñ', 0x27, shift},
        {U'¿', 0x0d, none}, {U'¡', 0x0d, shift},
        {U'°', 0x29, shift}, {U'¬', 0x29, alt_gr},
    };
    for (const Key& key : specific) {
        keys[count++] = key;
    }
    return count;
}

/* US QWERTY. */
size_t en_keys(Key* keys) {
    size_t count = 0;
    add_common(keys, count);
    const Key specific[] = {
        {'`', 0x29, none}, {'~', 0x29, shift},
        {'!', 0x02, shift}, {'@', 0x03, shift}, {'#', 0x04, shift}, {'$', 0x05, shift},
        {'%', 0x06, shift}, {'^', 0x07, shift}, {'&', 0x08, shift}, {'*', 0x09, shift},
        {'(', 0x0a, shift}, {')', 0x0b, shift},
        {'-', 0x0c, none}, {'_', 0x0c, shift},
        {'=', 0x0d, none}, {'+', 0x0d, shift},
        {'[', 0x1a, none}, {'{', 0x1a, shift},
        {']', 0x1b, none}, {'}', 0x1b, shift},
        {'\\', 0x2b, none}, {'|', 0x2b, shift},
        {';', 0x27, none}, {':', 0x27, shift},
        {'\'', 0x28, none}, {'"', 0x28, shift},
        {',', 0x33, none}, {'<', 0x33, shift},
        {'.', 0x34, none}, {'>', 0x34, shift},
        {'/', 0x35, none}, {'?', 0x35, shift},
    };
    for (const Key& key : specific) {
        keys[count++] = key;
    }
    return count;
}

const char* modifier_name(Modifier modifier) {
    return modifier == shift ? "Shift+" : modifier == alt_gr ? "AltGr+" : "";
}

void check_layout(const char* name, int layout, size_t (*describe)(Key*)) {
    check(input::set_keyboard_layout(layout), "the layout is accepted");
    check(input::keyboard_layout() == layout, "the layout is the active one");

    Key keys[128];
    const size_t count = describe(keys);

    // Every printable ASCII character is described exactly once.
    bool described[128] = {};
    for (size_t i = 0; i < count; ++i) {
        const uint32_t c = keys[i].character;
        if (c >= 128) {
            continue;
        }
        char what[96];
        snprintf(what, sizeof(what), "%s: '%c' is described once", name, static_cast<char>(c));
        check(!described[c], what);
        described[c] = true;
    }
    for (int c = 0x20; c < 0x7f; ++c) {
        char what[96];
        snprintf(what, sizeof(what), "%s: '%c' has a key", name, c);
        check(described[c], what);
    }

    for (size_t i = 0; i < count; ++i) {
        const Key& key = keys[i];
        const uint32_t typed = type_key(key.position, key.modifier);
        char what[128];
        snprintf(what, sizeof(what), "%s: %s0x%02x types U+%04X (got U+%04X)", name,
                 modifier_name(key.modifier), key.position, static_cast<unsigned>(key.character),
                 static_cast<unsigned>(typed));
        check(typed == key.character, what);
        // A key with no name of its own goes out as its character.
        snprintf(what, sizeof(what), "%s: %s0x%02x has U+%04X as its key code", name,
                 modifier_name(key.modifier), key.position, static_cast<unsigned>(key.character));
        check(g_typed_key == key.character, what);
    }
}

} // namespace

namespace input {

void submit_key_event(const KeyEvent& event) {
    g_last = event;
    ++g_events;
}

void notify_keyboard_leds(uint32_t) {}

} // namespace input

int main() {
    // Before anybody sets one, the layout is the default: US English.
    check(input::keyboard_layout() == SAVANXP_KEYBOARD_LAYOUT_EN, "the layout at boot is EN");

    check_layout("ES-LA", SAVANXP_KEYBOARD_LAYOUT_ES_LA, es_la_keys);
    check_layout("EN", SAVANXP_KEYBOARD_LAYOUT_EN, en_keys);

    // On an ISO keyboard with the US layout, the 102nd key types \ and |.
    input::set_keyboard_layout(SAVANXP_KEYBOARD_LAYOUT_EN);
    check(type_key(0x56, none) == '\\', "EN: 0x56 types '\\'");
    check(type_key(0x56, shift) == '|', "EN: Shift+0x56 types '|'");

    // Caps Lock changes letters only: the 102nd key still types '<'.
    input::set_keyboard_layout(SAVANXP_KEYBOARD_LAYOUT_ES_LA);
    input::submit_scancode(kCapsLock, false, true);
    input::submit_scancode(kCapsLock, false, false);
    check(type_key(0x1e, none) == 'A', "ES-LA: Caps Lock types 'A'");
    check(type_key(0x56, none) == '<', "ES-LA: Caps Lock leaves 0x56 as '<'");
    check(type_key(0x1e, shift) == 'a', "ES-LA: Caps Lock and Shift type 'a'");
    check(type_key(0x27, none) == U'Ñ', "ES-LA: Caps Lock types an upper case N with tilde");
    check(type_key(0x27, shift) == U'ñ', "ES-LA: Caps Lock and Shift type a lower case N with tilde");
    check(type_key(0x0d, none) == U'¿', "ES-LA: Caps Lock leaves the question mark key alone");
    input::submit_scancode(kCapsLock, false, true);
    input::submit_scancode(kCapsLock, false, false);

    // Function keys past the old end of the tables still type nothing.
    check(type_key(0x57, none) == 0, "F11 types nothing");
    check(type_key(0x58, none) == 0, "F12 types nothing");

    check(!input::set_keyboard_layout(2), "an unknown layout is refused");
    check(input::keyboard_layout() == SAVANXP_KEYBOARD_LAYOUT_ES_LA, "a refused layout changes nothing");

    printf("keyboard-layout-test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
