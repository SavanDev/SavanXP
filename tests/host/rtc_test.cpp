/*
 * rtc_test.cpp -- the RTC date validation (kernel/rtc.cpp) on the host.
 *
 * The real kernel/rtc.cpp is linked in with a fake /system/time.cfg and
 * stubs for the chip, the VFS and the lock helpers. initialize_timezone()
 * loads rtc_offset exactly as at boot, and rtc::valid_time() decides whether
 * a UTC civil date may be written.
 *
 * What each case pins:
 *   - with no RTC offset, the accepted range is 2000-01-01 00:00:00 through
 *     2099-12-31 23:59:59 UTC;
 *   - with rtc_offset < 0 (UTC-3, local RTC), a UTC date in 2100 is refused
 *     before the offset could shift it back into 2099, and a UTC date in 2000
 *     that lands in 1999 on the chip is refused too;
 *   - with rtc_offset > 0 (UTC+3), a UTC date in 2099 that lands in 2100 on
 *     the chip is refused.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "kernel/console.hpp"
#include "kernel/credentials.hpp"
#include "kernel/fs.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/panic.hpp"
#include "kernel/rtc.hpp"
#include "kernel/smp.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/sx.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"
#include "kernel/vfs.hpp"

namespace {

char g_time_config[256] = {};
bool g_time_config_present = false;
vfs::Vnode g_time_config_node = {};

int g_failures = 0;
int g_checks = 0;

bool check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        printf("  FAIL %s\n", what);
    } else {
        printf("  ok   %s\n", what);
    }
    return ok;
}

void set_time_config(const char* text) {
    size_t length = 0;
    while (text[length] != '\0' && length + 1u < sizeof(g_time_config)) {
        g_time_config[length] = text[length];
        ++length;
    }
    g_time_config[length] = '\0';
    g_time_config_present = true;
    rtc::initialize_timezone(true);
}

savanxp_realtime make_time(uint16_t year, uint8_t month, uint8_t day,
                             uint8_t hour, uint8_t minute, uint8_t second) {
    savanxp_realtime value = {};
    value.year = year;
    value.month = month;
    value.day = day;
    value.hour = hour;
    value.minute = minute;
    value.second = second;
    value.valid = 1;
    return value;
}

} // namespace

namespace console {
void printf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    ::vprintf(format, args);
    va_end(args);
}
} // namespace console

void panic(const char* message) {
    ::fprintf(stderr, "panic: %s\n", message);
    ::abort();
}

namespace smp {
uint32_t scheduling_count() {
    return 1;
}
bool kernel_locked_here() {
    return true;
}
} // namespace smp

namespace arch {
bool g_lock_spin_pause = true;
uint32_t cpu_index() { return 0; }
uint64_t save_and_disable_interrupts() { return 0; }
void restore_interrupts(uint64_t) {}
} // namespace arch

namespace lock_rank {
static uint32_t g_held_ranks = 0;
void check_acquire(Rank rank) {
    if (conflict(g_held_ranks, rank) != Rank::count) {
        panic("rtc-test: lock order violation");
    }
}
void note_held(Rank rank) { g_held_ranks |= bit(rank); }
void note_released(Rank rank) { g_held_ranks &= ~bit(rank); }
uint32_t held_here() { return g_held_ranks; }
bool is_held_here(Rank rank) { return is_held(g_held_ranks, rank); }
void report_unheld(Rank, const char*) { panic("rtc-test: lock not held"); }
void assert_held(Rank rank, const char*) {
    if (!is_held(g_held_ranks, rank)) {
        panic("rtc-test: lock not held");
    }
}
} // namespace lock_rank

namespace timer {
uint64_t monotonic_ns() {
    return 0;
}
uint64_t monotonic_ms() {
    return 0;
}
} // namespace timer

namespace fs {
size_t owner_of(const char*) {
    return kInvalidMount;
}
bool sync(size_t) {
    return false;
}
} // namespace fs

namespace sx {
int negative_error(sx_status code) {
    return -static_cast<int>(code);
}
} // namespace sx

namespace vfs {

Vnode* open(const cred::Credentials&, const char* path, uint32_t, uint16_t) {
    if (g_time_config_present && strcmp(path, "/system/time.cfg") == 0) {
        g_time_config_node = {};
        g_time_config_node.type = NodeType::file;
        return &g_time_config_node;
    }
    return nullptr;
}

int open(const cred::Credentials&, const char*, uint32_t, uint16_t, Vnode*& opened) {
    opened = nullptr;
    return -SX_ENOENT;
}

Transfer read(Vnode& node, size_t offset, void* buffer, size_t count) {
    Transfer result = {};
    if (node.type != NodeType::file || offset > strlen(g_time_config)) {
        return result;
    }
    size_t available = strlen(g_time_config) - offset;
    if (available > count) {
        available = count;
    }
    memcpy(buffer, g_time_config + offset, available);
    result.length = available;
    return result;
}

Transfer write(Vnode&, size_t, const void*, size_t, bool) {
    Transfer result = {};
    result.error = SX_EIO;
    return result;
}

} // namespace vfs

namespace {

void test_utc_offset_zero(void) {
    set_time_config("tz=UTC0\nrtc=utc\nrtc_offset=0\n");
    check(rtc::valid_time(make_time(2000, 1, 1, 0, 0, 0)),
          "rtc_offset=0: 2000-01-01 00:00:00 UTC accepted");
    check(rtc::valid_time(make_time(2099, 12, 31, 23, 59, 59)),
          "rtc_offset=0: 2099-12-31 23:59:59 UTC accepted");
    check(!rtc::valid_time(make_time(1999, 12, 31, 23, 59, 59)),
          "rtc_offset=0: 1999-12-31 23:59:59 UTC rejected");
    check(!rtc::valid_time(make_time(2100, 1, 1, 0, 0, 0)),
          "rtc_offset=0: 2100-01-01 00:00:00 UTC rejected");
}

void test_utc_minus_3(void) {
    set_time_config("tz=<-03>3\nrtc=local\nrtc_offset=-10800\n");
    check(!rtc::valid_time(make_time(2100, 1, 1, 0, 0, 0)),
          "rtc_offset=-10800: 2100-01-01 00:00:00 UTC rejected");
    check(!rtc::valid_time(make_time(2000, 1, 1, 1, 0, 0)),
          "rtc_offset=-10800: 2000-01-01 01:00:00 UTC rejected");
    check(rtc::valid_time(make_time(2000, 1, 1, 3, 0, 0)),
          "rtc_offset=-10800: 2000-01-01 03:00:00 UTC accepted");
}

void test_utc_plus_3(void) {
    set_time_config("tz=CET-1\nrtc=local\nrtc_offset=10800\n");
    check(!rtc::valid_time(make_time(2099, 12, 31, 22, 0, 0)),
          "rtc_offset=+10800: 2099-12-31 22:00:00 UTC rejected");
    check(rtc::valid_time(make_time(2099, 12, 31, 20, 0, 0)),
          "rtc_offset=+10800: 2099-12-31 20:00:00 UTC accepted");
}

} // namespace

int main(void) {
    test_utc_offset_zero();
    test_utc_minus_3();
    test_utc_plus_3();
    if (g_failures != 0) {
        printf("rtc-test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("rtc-test: ok (%d checks)\n", g_checks);
    return 0;
}
