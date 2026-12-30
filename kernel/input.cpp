#include "kernel/input.hpp"

#include <stddef.h>

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/pointer_motion.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/tty.hpp"
#include "kernel/ui.hpp"

namespace {

constexpr size_t kMaxDrivers = 4;

// Serializes non-BKL input drivers, keyboard state, pointer scaling and
// /dev/input0|/dev/mouse0 queues across cores (SMP_ROADMAP.md, slice 5.7b).
constinit sync::SpinLock g_input_lock{lock_rank::Rank::input};

struct InputLockStats {
    uint64_t acquisitions = 0;
    uint64_t contended = 0;
    uint64_t wait_cycles = 0;
    uint64_t wait_max = 0;
    uint64_t hold_cycles = 0;
    uint64_t hold_max = 0;
};

InputLockStats g_input_lock_stats = {};

void record_input_acquire(bool waited, uint64_t wait_cycles) {
    __atomic_fetch_add(&g_input_lock_stats.acquisitions, 1u, __ATOMIC_RELAXED);
    if (!waited) {
        return;
    }
    __atomic_fetch_add(&g_input_lock_stats.contended, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_input_lock_stats.wait_cycles, wait_cycles, __ATOMIC_RELAXED);
    uint64_t current = __atomic_load_n(&g_input_lock_stats.wait_max, __ATOMIC_RELAXED);
    while (wait_cycles > current &&
           !__atomic_compare_exchange_n(
               &g_input_lock_stats.wait_max, &current, wait_cycles, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

void record_input_release(uint64_t hold_cycles) {
    __atomic_fetch_add(&g_input_lock_stats.hold_cycles, hold_cycles, __ATOMIC_RELAXED);
    uint64_t current = __atomic_load_n(&g_input_lock_stats.hold_max, __ATOMIC_RELAXED);
    while (hold_cycles > current &&
           !__atomic_compare_exchange_n(
               &g_input_lock_stats.hold_max, &current, hold_cycles, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

input::Driver g_drivers[kMaxDrivers] = {};
size_t g_driver_count = 0;
bool g_keyboard_available = false;
bool g_pointer_available = false;
bool g_pointer_poll_requires_bkl = false;
int g_pointer_speed = SAVANXP_POINTER_SPEED_DEFAULT;
int32_t g_pointer_remainder_x = 0;
int32_t g_pointer_remainder_y = 0;

} // namespace

namespace input {

ScopedInputLock::ScopedInputLock() : start_(0) {
    const uint64_t before = arch::read_timestamp_counter();
    const bool waited = sync::acquire(g_input_lock);
    const uint64_t now = arch::read_timestamp_counter();
    start_ = now;
    record_input_acquire(waited, waited ? (now - before) : 0);
}

ScopedInputLock::~ScopedInputLock() {
    const uint64_t hold = arch::read_timestamp_counter() - start_;
    record_input_release(hold);
    sync::release(g_input_lock);
}

ScopedTryInputLock::ScopedTryInputLock() : start_(0), acquired_(false) {
    if (!sync::try_acquire(g_input_lock)) {
        return;
    }
    acquired_ = true;
    start_ = arch::read_timestamp_counter();
    record_input_acquire(false, 0);
}

ScopedTryInputLock::~ScopedTryInputLock() {
    if (!acquired_) {
        return;
    }
    const uint64_t hold = arch::read_timestamp_counter() - start_;
    record_input_release(hold);
    sync::release(g_input_lock);
}

void report_input_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    const uint64_t acq = __atomic_exchange_n(&g_input_lock_stats.acquisitions, 0u, __ATOMIC_RELAXED);
    const uint64_t cont = __atomic_exchange_n(&g_input_lock_stats.contended, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_c = __atomic_exchange_n(&g_input_lock_stats.wait_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_m = __atomic_exchange_n(&g_input_lock_stats.wait_max, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_c = __atomic_exchange_n(&g_input_lock_stats.hold_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_m = __atomic_exchange_n(&g_input_lock_stats.hold_max, 0u, __ATOMIC_RELAXED);
    if (window_cycles == 0 || tsc_khz == 0 || core_count <= 1 || acq == 0) {
        return;
    }
    auto to_us = [tsc_khz](uint64_t cycles) { return (cycles * 1000ull) / tsc_khz; };
    const uint64_t core_cycles = window_cycles * core_count;
    console::printf(
        "smp-stats: input-lock acq=%llu contended=%llu%% wait=%llu%% (max %llu us) "
        "held=%llu%% (max %llu us)\n",
        (unsigned long long)acq,
        (unsigned long long)((cont * 100ull) / acq),
        (unsigned long long)(core_cycles != 0 ? (wait_c * 100ull) / core_cycles : 0),
        (unsigned long long)to_us(wait_m),
        (unsigned long long)((hold_c * 100ull) / window_cycles),
        (unsigned long long)to_us(hold_m));
}

void initialize() {
    ScopedInputLock guard;
    g_driver_count = 0;
    __atomic_store_n(&g_keyboard_available, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pointer_available, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pointer_poll_requires_bkl, false, __ATOMIC_RELEASE);
}

bool register_driver(const Driver& driver) {
    if (!driver.keyboard && !driver.pointer) {
        console::write_line("input: driver table full or driver provides nothing");
        return false;
    }
    ScopedInputLock guard;
    if (g_driver_count >= kMaxDrivers) {
        console::write_line("input: driver table full or driver provides nothing");
        return false;
    }
    g_drivers[g_driver_count++] = driver;
    if (driver.keyboard) {
        __atomic_store_n(&g_keyboard_available, true, __ATOMIC_RELEASE);
    }
    if (driver.pointer) {
        __atomic_store_n(&g_pointer_available, true, __ATOMIC_RELEASE);
        if (driver.requires_kernel_lock) {
            __atomic_store_n(&g_pointer_poll_requires_bkl, true, __ATOMIC_RELEASE);
        }
    }
    return true;
}

bool keyboard_available() {
    return __atomic_load_n(&g_keyboard_available, __ATOMIC_ACQUIRE);
}

bool pointer_available() {
    return __atomic_load_n(&g_pointer_available, __ATOMIC_ACQUIRE);
}

bool pointer_poll_requires_bkl() {
    return __atomic_load_n(&g_pointer_poll_requires_bkl, __ATOMIC_ACQUIRE);
}

void poll() {
    void (*bkl_polls[kMaxDrivers])() = {};
    size_t bkl_count = 0;
    {
        ScopedInputLock guard;
        for (size_t i = 0; i < g_driver_count; ++i) {
            if (g_drivers[i].poll == nullptr) {
                continue;
            }
            if (g_drivers[i].requires_kernel_lock) {
                bkl_polls[bkl_count++] = g_drivers[i].poll;
            } else {
                g_drivers[i].poll();
            }
        }
    }
    for (size_t i = 0; i < bkl_count; ++i) {
        bkl_polls[i]();
    }
}

void poll_from_tick() {
    void (*bkl_polls[kMaxDrivers])() = {};
    size_t bkl_count = 0;
    {
        ScopedTryInputLock guard;
        if (guard.acquired()) {
            for (size_t i = 0; i < g_driver_count; ++i) {
                if (g_drivers[i].poll == nullptr) {
                    continue;
                }
                if (g_drivers[i].requires_kernel_lock) {
                    bkl_polls[bkl_count++] = g_drivers[i].poll;
                } else {
                    g_drivers[i].poll();
                }
            }
        } else {
            // Even when Rank::input is contended on another core, BKL-bound
            // drivers (usb-hid) still need the BSP tick's BKL poll.
            const size_t count = __atomic_load_n(&g_driver_count, __ATOMIC_ACQUIRE);
            for (size_t i = 0; i < count && i < kMaxDrivers; ++i) {
                if (g_drivers[i].requires_kernel_lock && g_drivers[i].poll != nullptr) {
                    bkl_polls[bkl_count++] = g_drivers[i].poll;
                }
            }
        }
    }
    for (size_t i = 0; i < bkl_count; ++i) {
        bkl_polls[i]();
    }
}

void poll_pointers_locked() {
    lock_rank::assert_held(lock_rank::Rank::input, "input::poll_pointers_locked");
    for (size_t i = 0; i < g_driver_count; ++i) {
        if (g_drivers[i].pointer && !g_drivers[i].requires_kernel_lock && g_drivers[i].poll != nullptr) {
            g_drivers[i].poll();
        }
    }
}

void poll_bkl_pointers() {
    void (*bkl_polls[kMaxDrivers])() = {};
    size_t bkl_count = 0;
    {
        ScopedInputLock guard;
        for (size_t i = 0; i < g_driver_count; ++i) {
            if (g_drivers[i].pointer && g_drivers[i].requires_kernel_lock && g_drivers[i].poll != nullptr) {
                bkl_polls[bkl_count++] = g_drivers[i].poll;
            }
        }
    }
    for (size_t i = 0; i < bkl_count; ++i) {
        bkl_polls[i]();
    }
}

void poll_pointers() {
    poll_bkl_pointers();
    ScopedInputLock guard;
    poll_pointers_locked();
}

void set_screen_extent(uint32_t width, uint32_t height) {
    ScopedInputLock guard;
    for (size_t i = 0; i < g_driver_count; ++i) {
        if (g_drivers[i].set_screen_extent != nullptr) {
            g_drivers[i].set_screen_extent(width, height);
        }
    }
}

void reset_pointers_locked() {
    lock_rank::assert_held(lock_rank::Rank::input, "input::reset_pointers_locked");
    for (size_t i = 0; i < g_driver_count; ++i) {
        if (g_drivers[i].reset_pointer != nullptr) {
            g_drivers[i].reset_pointer();
        }
    }
}

void reset_pointers() {
    ScopedInputLock guard;
    reset_pointers_locked();
}

void notify_keyboard_leds(uint32_t lock_modifiers) {
    lock_rank::assert_held(lock_rank::Rank::input, "input::notify_keyboard_leds");
    for (size_t i = 0; i < g_driver_count; ++i) {
        if (g_drivers[i].keyboard && g_drivers[i].set_keyboard_leds != nullptr) {
            g_drivers[i].set_keyboard_leds(lock_modifiers);
        }
    }
}

void submit_key_event(const KeyEvent& event) {
    lock_rank::assert_held(lock_rank::Rank::input, "input::submit_key_event");
    if (ui::graphics_active()) {
        ui::handle_key_event(event.key, event.pressed, event.pressed ? event.character : 0, event.modifiers);
        return;
    }

    tty::handle_key_event(event);
}

void submit_mouse_event(const MouseEvent& event) {
    lock_rank::assert_held(lock_rank::Rank::input, "input::submit_mouse_event");
    if (!ui::graphics_active()) {
        return;
    }

    int32_t delta_x = event.delta_x;
    int32_t delta_y = event.delta_y;
    // An absolute pointer's position is the truth and its delta follows from
    // it; only a relative pointer's counts are the user's to speed up.
    if (!event.has_absolute) {
        delta_x = pointer_motion::scale(delta_x, g_pointer_speed, g_pointer_remainder_x);
        delta_y = pointer_motion::scale(delta_y, g_pointer_speed, g_pointer_remainder_y);
    }
    ui::handle_mouse_event(delta_x, delta_y, event.wheel, event.buttons, event.absolute_x, event.absolute_y, event.has_absolute);
}

bool set_pointer_speed_locked(int speed) {
    lock_rank::assert_held(lock_rank::Rank::input, "input::set_pointer_speed_locked");
    if (!pointer_motion::valid_speed(speed)) {
        return false;
    }
    g_pointer_speed = speed;
    g_pointer_remainder_x = 0;
    g_pointer_remainder_y = 0;
    return true;
}

bool set_pointer_speed(int speed) {
    ScopedInputLock guard;
    return set_pointer_speed_locked(speed);
}

int pointer_speed_locked() {
    lock_rank::assert_held(lock_rank::Rank::input, "input::pointer_speed_locked");
    return g_pointer_speed;
}

int pointer_speed() {
    ScopedInputLock guard;
    return pointer_speed_locked();
}

} // namespace input
