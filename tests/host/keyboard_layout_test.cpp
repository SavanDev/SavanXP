// The keyboard core's layouts (docs/kernel/INPUT.md): every printable ASCII
// character, and each character a layout types beyond ASCII, is typed by
// pressing the physical key (set 1 position) and modifiers a user of that
// layout presses for it. The expectations below describe the keyboards,
// written apart from the tables in kernel/keyboard.cpp, so a wrong table entry
// fails here. Characters are Unicode code points. Then the dead keys: what an
// accent makes of the key after it.

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "kernel/input.hpp"

namespace {

int g_events = 0;
input::KeyEvent g_last_event{};
// The characters typed since reset_typed, with the key code of each.
uint32_t g_typed[32];
uint32_t g_typed_keys[32];
int g_typed_count = 0;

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
constexpr uint8_t kLeftCtrl = 0x1d;
constexpr uint8_t kAlt = 0x38; // with extended, AltGr (right Alt)
constexpr uint8_t kCapsLock = 0x3a;
constexpr uint8_t kEnter = 0x1c;
constexpr uint8_t kSpace = 0x39;
constexpr uint8_t kLeft = 0x4b; // extended

enum Modifier { none, shift, alt_gr, ctrl };

struct Key {
    uint32_t character;
    uint8_t position;
    Modifier modifier;
    // A dead key: it types its character alone when the space bar follows.
    bool dead = false;
};

void reset_typed() {
    g_events = 0;
    g_typed_count = 0;
}

void hold(Modifier modifier, bool down) {
    if (modifier == shift) {
        input::submit_scancode(kLeftShift, false, down);
    } else if (modifier == alt_gr) {
        input::submit_scancode(kAlt, true, down);
    } else if (modifier == ctrl) {
        input::submit_scancode(kLeftCtrl, false, down);
    }
}

/* Presses and releases `position` with `modifier` held. */
void press(uint8_t position, Modifier modifier = none, bool extended = false) {
    hold(modifier, true);
    input::submit_scancode(position, extended, true);
    input::submit_scancode(position, extended, false);
    hold(modifier, false);
}

/* The character a press of `position` types with `modifier` held, or 0 when
 * it types none or more than one. */
uint32_t type_key(uint8_t position, Modifier modifier) {
    reset_typed();
    press(position, modifier);
    return g_typed_count == 1 ? g_typed[0] : 0;
}

/* What was typed since reset_typed is exactly `expected`. */
bool typed_is(const char32_t* expected) {
    int length = 0;
    while (expected[length] != 0) {
        ++length;
    }
    if (length != g_typed_count) {
        return false;
    }
    for (int i = 0; i < length; ++i) {
        if (g_typed[i] != static_cast<uint32_t>(expected[i])) {
            return false;
        }
    }
    return true;
}

/* The keys shared by every layout: letters, digits and the space bar. */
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
    keys[count++] = {' ', kSpace, none};
}

size_t add_specific(Key* keys, size_t count, const Key* specific, size_t specific_count) {
    for (size_t i = 0; i < specific_count; ++i) {
        keys[count++] = specific[i];
    }
    return count;
}

/* Latin American Spanish, as Windows' "Latin American" layout has it, with
 * '~' a plain character (docs/kernel/INPUT.md#dead-keys). */
size_t es_la_keys(Key* keys) {
    size_t count = 0;
    add_common(keys, count);
    static const Key specific[] = {
        {'|', 0x29, none},
        {'!', 0x02, shift}, {'"', 0x03, shift}, {'#', 0x04, shift}, {'$', 0x05, shift},
        {'%', 0x06, shift}, {'&', 0x07, shift}, {'/', 0x08, shift}, {'(', 0x09, shift},
        {')', 0x0a, shift}, {'=', 0x0b, shift},
        {'\'', 0x0c, none}, {'?', 0x0c, shift}, {'\\', 0x0c, alt_gr},
        {'@', 0x10, alt_gr},
        {'+', 0x1b, none}, {'*', 0x1b, shift}, {'~', 0x1b, alt_gr},
        {'{', 0x28, none}, {'[', 0x28, shift}, {'^', 0x28, alt_gr, true},
        {'}', 0x2b, none}, {']', 0x2b, shift}, {'`', 0x2b, alt_gr, true},
        {'<', 0x56, none}, {'>', 0x56, shift},
        {',', 0x33, none}, {';', 0x33, shift},
        {'.', 0x34, none}, {':', 0x34, shift},
        {'-', 0x35, none}, {'_', 0x35, shift},
        // Beyond ASCII.
        {U'ñ', 0x27, none}, {U'Ñ', 0x27, shift},
        {U'¿', 0x0d, none}, {U'¡', 0x0d, shift},
        {U'°', 0x29, shift}, {U'¬', 0x29, alt_gr},
        {U'´', 0x1a, none, true}, {U'¨', 0x1a, shift, true},
    };
    return add_specific(keys, count, specific, sizeof(specific) / sizeof(specific[0]));
}

/* Spanish as in Spain, as Windows' "Spanish" layout has it, with '~' a
 * plain character on AltGr+4. */
size_t es_keys(Key* keys) {
    size_t count = 0;
    add_common(keys, count);
    static const Key specific[] = {
        {U'º', 0x29, none}, {U'ª', 0x29, shift}, {'\\', 0x29, alt_gr},
        {'!', 0x02, shift}, {'|', 0x02, alt_gr},
        {'"', 0x03, shift}, {'@', 0x03, alt_gr},
        {U'·', 0x04, shift}, {'#', 0x04, alt_gr},
        {'$', 0x05, shift}, {'~', 0x05, alt_gr},
        {'%', 0x06, shift}, {U'€', 0x06, alt_gr},
        {'&', 0x07, shift}, {U'¬', 0x07, alt_gr},
        {'/', 0x08, shift}, {'(', 0x09, shift}, {')', 0x0a, shift}, {'=', 0x0b, shift},
        {'\'', 0x0c, none}, {'?', 0x0c, shift},
        {U'¡', 0x0d, none}, {U'¿', 0x0d, shift},
        {U'€', 0x12, alt_gr},
        {'`', 0x1a, none, true}, {'^', 0x1a, shift, true}, {'[', 0x1a, alt_gr},
        {'+', 0x1b, none}, {'*', 0x1b, shift}, {']', 0x1b, alt_gr},
        {U'ñ', 0x27, none}, {U'Ñ', 0x27, shift},
        {U'´', 0x28, none, true}, {U'¨', 0x28, shift, true}, {'{', 0x28, alt_gr},
        {U'ç', 0x2b, none}, {U'Ç', 0x2b, shift}, {'}', 0x2b, alt_gr},
        {'<', 0x56, none}, {'>', 0x56, shift},
        {',', 0x33, none}, {';', 0x33, shift},
        {'.', 0x34, none}, {':', 0x34, shift},
        {'-', 0x35, none}, {'_', 0x35, shift},
    };
    return add_specific(keys, count, specific, sizeof(specific) / sizeof(specific[0]));
}

/* US QWERTY. */
size_t en_keys(Key* keys) {
    size_t count = 0;
    add_common(keys, count);
    static const Key specific[] = {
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
    return add_specific(keys, count, specific, sizeof(specific) / sizeof(specific[0]));
}

const char* modifier_name(Modifier modifier) {
    return modifier == shift ? "Shift+" : modifier == alt_gr ? "AltGr+" : modifier == ctrl ? "Ctrl+" : "";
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
        char what[128];
        if (key.dead) {
            // A dead key types nothing itself; with the space bar after it,
            // its accent alone.
            reset_typed();
            press(key.position, key.modifier);
            snprintf(what, sizeof(what), "%s: dead %s0x%02x types nothing", name,
                     modifier_name(key.modifier), key.position);
            check(g_typed_count == 0, what);
            press(kSpace);
            const uint32_t typed = g_typed_count == 1 ? g_typed[0] : 0;
            snprintf(what, sizeof(what), "%s: dead %s0x%02x then space types U+%04X (got U+%04X)", name,
                     modifier_name(key.modifier), key.position, static_cast<unsigned>(key.character),
                     static_cast<unsigned>(typed));
            check(typed == key.character, what);
            continue;
        }
        const uint32_t typed = type_key(key.position, key.modifier);
        snprintf(what, sizeof(what), "%s: %s0x%02x types U+%04X (got U+%04X)", name,
                 modifier_name(key.modifier), key.position, static_cast<unsigned>(key.character),
                 static_cast<unsigned>(typed));
        check(typed == key.character, what);
        // A key with no name of its own goes out as its character.
        snprintf(what, sizeof(what), "%s: %s0x%02x has U+%04X as its key code", name,
                 modifier_name(key.modifier), key.position, static_cast<unsigned>(key.character));
        check(g_typed_count == 1 && g_typed_keys[0] == key.character, what);
    }
}

/* ES-LA's dead keys: the acute and the diaeresis right of P, the circumflex
 * and the grave with AltGr right of the N with tilde and left of Enter. */
void check_dead_keys() {
    constexpr uint8_t kAcute = 0x1a;      // Shift: diaeresis
    constexpr uint8_t kCircumflex = 0x28; // with AltGr
    constexpr uint8_t kGrave = 0x2b;      // with AltGr
    input::set_keyboard_layout(SAVANXP_KEYBOARD_LAYOUT_ES_LA);

    reset_typed();
    press(kAcute);
    check(g_events == 0, "a dead key's press and release send no event");
    press(0x1e); // a
    check(typed_is(U"á"), "acute then a types a with acute");
    check(g_typed_count == 1 && g_typed_keys[0] == 'a', "the accented a keeps its key's code");

    reset_typed();
    press(kAcute);
    press(0x1e, shift);
    check(typed_is(U"Á"), "acute then Shift+A types A with acute");

    reset_typed();
    press(kAcute, shift);
    press(0x16); // u
    check(typed_is(U"ü"), "diaeresis then u types u with diaeresis");

    reset_typed();
    press(kCircumflex, alt_gr);
    press(0x12); // e
    check(typed_is(U"ê"), "circumflex then e types e with circumflex");

    reset_typed();
    press(kGrave, alt_gr);
    press(0x1e, shift);
    check(typed_is(U"À"), "grave then Shift+A types A with grave");

    reset_typed();
    press(kAcute);
    press(0x2d); // x
    check(typed_is(U"´x"), "acute then x types the accent and the x");
    check(g_typed_count == 2 && g_typed_keys[0] == U'´' && g_typed_keys[1] == 'x',
          "the lone accent has itself as key code, the x its own");

    reset_typed();
    press(kAcute);
    press(0x27); // ñ
    check(typed_is(U"´ñ"), "acute then the N with tilde puts nothing together");

    reset_typed();
    press(kAcute);
    press(kAcute);
    check(typed_is(U"´´"), "acute twice types two accents");

    reset_typed();
    press(kAcute);
    press(kGrave, alt_gr);
    check(typed_is(U"´`"), "acute then grave types both accents");

    reset_typed();
    press(kAcute);
    press(kEnter);
    check(typed_is(U"\n"), "Enter after a dead key drops the accent");

    reset_typed();
    press(kAcute);
    press(kLeft, none, true);
    press(0x1e);
    check(typed_is(U"a"), "an arrow after a dead key drops the accent");

    reset_typed();
    press(kAcute);
    press(0x2e, ctrl); // c
    check(typed_is(U"c"), "a shortcut after a dead key drops the accent");

    reset_typed();
    press(kAcute, ctrl);
    press(0x1e);
    check(typed_is(U"a"), "a dead key with Ctrl held does not wait");

    reset_typed();
    press(kAcute);
    input::set_keyboard_layout(SAVANXP_KEYBOARD_LAYOUT_EN);
    input::set_keyboard_layout(SAVANXP_KEYBOARD_LAYOUT_ES_LA);
    press(0x1e);
    check(typed_is(U"a"), "changing the layout drops a waiting accent");

    // Held: the keyboard's repeats of a dead key add nothing.
    reset_typed();
    input::submit_scancode(kAcute, false, true);
    input::submit_scancode(kAcute, false, true);
    input::submit_scancode(kAcute, false, true);
    input::submit_scancode(kAcute, false, false);
    press(0x18); // o
    check(typed_is(U"ó"), "a held dead key accents once");

    // Caps Lock makes the letter a capital, accent and all.
    input::submit_scancode(kCapsLock, false, true);
    input::submit_scancode(kCapsLock, false, false);
    reset_typed();
    press(kAcute);
    press(0x17); // i
    check(typed_is(U"Í"), "acute then i with Caps Lock types I with acute");
    input::submit_scancode(kCapsLock, false, true);
    input::submit_scancode(kCapsLock, false, false);

    // ES puts the grave and the circumflex right of P, the acute and the
    // diaeresis right of the N with tilde.
    input::set_keyboard_layout(SAVANXP_KEYBOARD_LAYOUT_ES);
    reset_typed();
    press(0x1a);
    press(0x1e);
    check(typed_is(U"à"), "ES: grave then a types a with grave");
    reset_typed();
    press(0x1a, shift);
    press(0x12);
    check(typed_is(U"ê"), "ES: circumflex then e types e with circumflex");
    reset_typed();
    press(0x28);
    press(0x18);
    check(typed_is(U"ó"), "ES: acute then o types o with acute");
    reset_typed();
    press(0x28, shift);
    press(0x16, shift);
    check(typed_is(U"Ü"), "ES: diaeresis then Shift+U types U with diaeresis");
    reset_typed();
    press(0x28);
    press(0x2b);
    check(typed_is(U"´ç"), "ES: acute then c with cedilla puts nothing together");

    // EN has no dead keys: the same key types an opening bracket at once.
    input::set_keyboard_layout(SAVANXP_KEYBOARD_LAYOUT_EN);
    reset_typed();
    press(kAcute);
    press(0x1e);
    check(typed_is(U"[a"), "EN: the key right of P is not dead");
}

} // namespace

namespace input {

void submit_key_event(const KeyEvent& event) {
    ++g_events;
    g_last_event = event;
    if (event.pressed && event.character != 0 && g_typed_count < 32) {
        g_typed[g_typed_count] = event.character;
        g_typed_keys[g_typed_count] = event.key;
        ++g_typed_count;
    }
}

void notify_keyboard_leds(uint32_t) {}

} // namespace input

int main() {
    // Before anybody sets one, the layout is the default: US English.
    check(input::keyboard_layout() == SAVANXP_KEYBOARD_LAYOUT_EN, "the layout at boot is EN");

    check_layout("ES-LA", SAVANXP_KEYBOARD_LAYOUT_ES_LA, es_la_keys);
    check_layout("EN", SAVANXP_KEYBOARD_LAYOUT_EN, en_keys);
    check_layout("ES", SAVANXP_KEYBOARD_LAYOUT_ES, es_keys);
    check_dead_keys();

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

    // The modifier follows the physical keys independently and is carried
    // on ordinary key events without changing their generated text.
    input::submit_scancode(0x5b, true, true);
    input::submit_scancode(0x5c, true, true);
    input::submit_scancode(0x5b, true, false);
    check(g_last_event.key == SAVANXP_KEY_SUPER && (g_last_event.modifiers & input::modifier_super),
        "releasing left Win while right Win is held keeps Super");
    input::submit_scancode(kLeftShift, false, true);
    input::submit_scancode(0x1f, false, true);
    check(g_last_event.character == 'S' && (g_last_event.modifiers & input::modifier_super) &&
        (g_last_event.modifiers & input::modifier_shift), "Win+Shift+S carries both modifiers");
    input::submit_scancode(0x1f, false, true);
    check((g_last_event.modifiers & input::modifier_repeat) != 0, "holding S reports repeat");
    input::submit_scancode(0x1f, false, false);
    input::submit_scancode(kLeftShift, false, false);
    input::submit_scancode(0x5c, true, false);
    check((g_last_event.modifiers & input::modifier_super) == 0, "releasing both Win keys clears Super");

    // Function keys past the old end of the tables still type nothing.
    check(type_key(0x57, none) == 0, "F11 types nothing");
    check(type_key(0x58, none) == 0, "F12 types nothing");

    check(!input::set_keyboard_layout(-1), "a negative layout is refused");
    check(!input::set_keyboard_layout(99), "an unknown layout is refused");
    check(!input::set_keyboard_layout(SAVANXP_KEYBOARD_LAYOUT_COUNT), "the layout count is not a layout");
    check(input::keyboard_layout() == SAVANXP_KEYBOARD_LAYOUT_ES_LA, "a refused layout changes nothing");

    // Caps Lock on ES changes the c with cedilla as a letter.
    input::set_keyboard_layout(SAVANXP_KEYBOARD_LAYOUT_ES);
    input::submit_scancode(kCapsLock, false, true);
    input::submit_scancode(kCapsLock, false, false);
    check(type_key(0x2b, none) == U'Ç', "ES: Caps Lock types an upper case c with cedilla");
    check(type_key(0x29, none) == U'º', "ES: Caps Lock leaves the ordinal indicator alone");
    input::submit_scancode(kCapsLock, false, true);
    input::submit_scancode(kCapsLock, false, false);

    printf("keyboard-layout-test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
