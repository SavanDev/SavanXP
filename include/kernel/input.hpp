#pragma once

#include <stdint.h>

#include "abi/savanxp_abi.h"

/* The input layer (docs/kernel/INPUT.md). Drivers register here and report
 * what they see; the layer turns it into events for the console or the
 * graphics session. No driver knows another one exists, and nothing outside
 * the drivers names a driver. */
namespace input {

/* Derived from savanxp/syscall.h, not redefined: these flags travel to
 * userland unchanged in savanxp_input_event.modifiers, so two separate lists
 * could drift apart without anything complaining. */
enum ModifierFlags : uint32_t {
    modifier_shift = SAVANXP_KEY_MOD_SHIFT,
    modifier_ctrl = SAVANXP_KEY_MOD_CTRL,
    modifier_alt = SAVANXP_KEY_MOD_ALT,
    modifier_alt_gr = SAVANXP_KEY_MOD_ALT_GR,
    modifier_caps_lock = SAVANXP_KEY_MOD_CAPS_LOCK,
    modifier_num_lock = SAVANXP_KEY_MOD_NUM_LOCK,
    modifier_scroll_lock = SAVANXP_KEY_MOD_SCROLL_LOCK,
    modifier_repeat = SAVANXP_KEY_MOD_REPEAT,
    modifier_super = SAVANXP_KEY_MOD_SUPER,
};

constexpr uint32_t kLockModifiers = modifier_caps_lock | modifier_num_lock | modifier_scroll_lock;

struct KeyEvent {
    uint32_t key;
    bool pressed;
    // The character the key typed, as a Unicode code point, or 0. It travels
    // to userland in savanxp_input_event.ascii.
    uint32_t character;
    uint32_t modifiers;
};

struct MouseEvent {
    int32_t delta_x;
    int32_t delta_y;
    // Wheel ticks since the previous event; positive = away from the user,
    // same as savanxp_mouse_event.wheel. Zero on devices without a wheel.
    int32_t wheel;
    uint32_t buttons;
    // True pointer position in screen pixels, valid only with has_absolute.
    // Absolute devices send it; a relative one leaves it zero.
    int32_t absolute_x;
    int32_t absolute_y;
    bool has_absolute;
};

/* One registered input driver. A driver may provide a keyboard, a pointer or
 * both. Registration order is priority: a driver that finds a keyboard (or a
 * pointer) already registered leaves its own silent, because QEMU feeds the
 * host's input to every backend at once and each key would arrive twice. */
struct Driver {
    const char* name;
    bool keyboard;
    bool pointer;
    // Drains whatever the device has queued. Called from the timer tick and
    // from blocking reads.
    void (*poll)();
    // Optional. The lock state changed (a mask of kLockModifiers). Called
    // with the kernel lock held, maybe from an interrupt: record it, do the
    // device I/O from poll.
    void (*set_keyboard_leds)(uint32_t lock_modifiers);
    // Optional, absolute pointers only: the screen size their range maps to.
    void (*set_screen_extent)(uint32_t width, uint32_t height);
    // Optional, absolute pointers only: forget the last position, so the
    // next sample is reported as a jump instead of a delta.
    void (*reset_pointer)();
    // True when `poll` touches a subsystem that still requires the big kernel
    // lock (for example usb-hid polling xHCI/EHCI/OHCI/UHCI). Drivers with
    // requires_kernel_lock == false run their `poll` under Rank::input.
    bool requires_kernel_lock = false;
};

// Serializes input drivers (PS/2, virtio-input), keyboard state, pointer
// scaling and /dev/input0|/dev/mouse0 queues under Rank::input (slice 5.7b).
class ScopedInputLock {
public:
    ScopedInputLock();
    ~ScopedInputLock();
    ScopedInputLock(const ScopedInputLock&) = delete;
    ScopedInputLock& operator=(const ScopedInputLock&) = delete;

private:
    uint64_t start_;
};

// Non-blocking acquisition for the BSP tick's input::poll_from_tick().
class ScopedTryInputLock {
public:
    ScopedTryInputLock();
    ~ScopedTryInputLock();
    ScopedTryInputLock(const ScopedTryInputLock&) = delete;
    ScopedTryInputLock& operator=(const ScopedTryInputLock&) = delete;
    bool acquired() const { return acquired_; }

private:
    uint64_t start_;
    bool acquired_;
};

void report_input_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);

void initialize();
bool register_driver(const Driver& driver);
bool keyboard_available();
bool pointer_available();
// True when any registered pointer driver still requires the big kernel lock
// to poll (currently usb-hid).
bool pointer_poll_requires_bkl();

void poll();
// Non-blocking variant for the BSP timer tick: skips non-BKL input drivers
// when Rank::input is contended while still servicing any BKL-bound driver.
void poll_from_tick();
void poll_pointers();
// Polls non-BKL pointer drivers with Rank::input already held by the caller.
void poll_pointers_locked();
// Polls BKL-bound pointer drivers (usb-hid) outside Rank::input under the BKL.
void poll_bkl_pointers();
void set_screen_extent(uint32_t width, uint32_t height);
void reset_pointers();
void reset_pointers_locked();

// What drivers report (callers hold Rank::input).
void submit_mouse_event(const MouseEvent& event);
// The relative pointer speed, SAVANXP_POINTER_SPEED_MIN..MAX; false and no
// change out of range. Applied in submit_mouse_event to every relative event.
bool set_pointer_speed(int speed);
bool set_pointer_speed_locked(int speed);
int pointer_speed();
int pointer_speed_locked();

/* The keyboard core (kernel/keyboard.cpp): modifiers, lock keys, layouts and
 * the translation to SAVANXP_KEY_* and text. Keyboard drivers report physical
 * keys as PC/AT scancode set 1 positions (7 bits, plus the 0xE0 prefix as
 * `extended`); a driver whose hardware speaks another code maps it first. */
void submit_scancode(uint8_t scancode, bool extended, bool pressed);
// For keys that have no set 1 position of their own (Pause, Print Screen).
void submit_key(uint32_t key, bool pressed);
bool set_keyboard_layout(int layout);
int keyboard_layout();

// Used by the keyboard core.
void submit_key_event(const KeyEvent& event);
void notify_keyboard_leds(uint32_t lock_modifiers);

} // namespace input
