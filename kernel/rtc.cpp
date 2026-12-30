#include "kernel/rtc.hpp"

#include <stdint.h>

#include "arch/x86/io.hpp"
#include "kernel/console.hpp"
#include "kernel/credentials.hpp"
#include "kernel/fs.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/panic.hpp"
#include "kernel/smp.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/timer.hpp"
#include "kernel/vfs.hpp"
#include "shared/tzrule.h"

namespace {

using namespace arch::x86::port_io;

constexpr uint16_t kCmosAddressPort = 0x70;
constexpr uint16_t kCmosDataPort = 0x71;

constexpr uint8_t kRegisterSeconds = 0x00;
constexpr uint8_t kRegisterMinutes = 0x02;
constexpr uint8_t kRegisterHours = 0x04;
constexpr uint8_t kRegisterWeekday = 0x06;
constexpr uint8_t kRegisterDay = 0x07;
constexpr uint8_t kRegisterMonth = 0x08;
constexpr uint8_t kRegisterYear = 0x09;
constexpr uint8_t kRegisterStatusA = 0x0a;
constexpr uint8_t kRegisterStatusB = 0x0b;

constexpr const char* kTimeConfigPath = "/system/time.cfg";

struct RtcRaw {
    uint8_t second;
    uint8_t minute;
    uint8_t hour;
    uint8_t day;
    uint8_t month;
    uint8_t year;
    uint8_t status_b;
};

uint8_t read_register(uint8_t reg) {
    out8(kCmosAddressPort, static_cast<uint8_t>(reg | 0x80u));
    return in8(kCmosDataPort);
}

void write_register(uint8_t reg, uint8_t value) {
    out8(kCmosAddressPort, static_cast<uint8_t>(reg | 0x80u));
    out8(kCmosDataPort, value);
}

bool update_in_progress() {
    return (read_register(kRegisterStatusA) & 0x80u) != 0;
}

uint8_t bcd_to_binary(uint8_t value) {
    return static_cast<uint8_t>((value & 0x0fu) + (((value >> 4) & 0x0fu) * 10u));
}

uint8_t binary_to_bcd(uint8_t value) {
    return static_cast<uint8_t>(((value / 10u) << 4) | (value % 10u));
}

bool is_leap_year(uint16_t year) {
    return (year % 4u == 0 && year % 100u != 0) || (year % 400u == 0);
}

uint8_t days_in_month(uint16_t year, uint8_t month) {
    switch (month) {
        case 1:
        case 3:
        case 5:
        case 7:
        case 8:
        case 10:
        case 12:
            return 31;
        case 4:
        case 6:
        case 9:
        case 11:
            return 30;
        case 2:
            return is_leap_year(year) ? 29 : 28;
        default:
            return 0;
    }
}

// CMOS weekday 1..7 (1 = Sunday) from civil date.
uint8_t weekday_for(uint16_t year, uint8_t month, uint8_t day) {
    const int64_t days = tzrule_days_from_civil(year, month, day);
    int dow = static_cast<int>((days + 4) % 7);
    if (dow < 0) {
        dow += 7;
    }
    return static_cast<uint8_t>(dow + 1);
}

void read_raw(RtcRaw& raw) {
    raw.second = read_register(kRegisterSeconds);
    raw.minute = read_register(kRegisterMinutes);
    raw.hour = read_register(kRegisterHours);
    raw.day = read_register(kRegisterDay);
    raw.month = read_register(kRegisterMonth);
    raw.year = read_register(kRegisterYear);
    raw.status_b = read_register(kRegisterStatusB);
    (void)read_register(kRegisterWeekday);
}

bool same_raw(const RtcRaw& left, const RtcRaw& right) {
    return left.second == right.second &&
        left.minute == right.minute &&
        left.hour == right.hour &&
        left.day == right.day &&
        left.month == right.month &&
        left.year == right.year &&
        left.status_b == right.status_b;
}

bool convert_raw(const RtcRaw& raw, savanxp_realtime& value) {
    uint8_t second = raw.second;
    uint8_t minute = raw.minute;
    uint8_t hour = raw.hour;
    uint8_t day = raw.day;
    uint8_t month = raw.month;
    uint8_t year = raw.year;

    const bool binary_mode = (raw.status_b & 0x04u) != 0;
    const bool hour_24 = (raw.status_b & 0x02u) != 0;

    if (!binary_mode) {
        second = bcd_to_binary(second);
        minute = bcd_to_binary(minute);
        day = bcd_to_binary(day);
        month = bcd_to_binary(month);
        year = bcd_to_binary(year);
        hour = static_cast<uint8_t>((hour & 0x80u) | bcd_to_binary(hour & 0x7fu));
    }

    if (!hour_24) {
        const bool pm = (hour & 0x80u) != 0;
        hour = static_cast<uint8_t>(hour & 0x7fu);
        if (hour == 12) {
            hour = pm ? 12 : 0;
        } else if (pm) {
            hour = static_cast<uint8_t>(hour + 12);
        }
    }

    if (second > 59 || minute > 59 || hour > 23 || day == 0 || day > 31 || month == 0 || month > 12) {
        return false;
    }

    memset(&value, 0, sizeof(value));
    value.year = static_cast<uint16_t>(2000u + year);
    value.month = month;
    value.day = day;
    value.hour = hour;
    value.minute = minute;
    value.second = second;
    value.valid = 1;
    return true;
}

// epoch_seconds(): the chip's date at one moment, and the monotonic clock then
// in nanoseconds. epoch_seconds() and epoch_ns() both count from it, so the
// seconds are always the nanoseconds divided by 10^9.
bool g_epoch_known = false;
uint64_t g_epoch_base = 0;
uint64_t g_epoch_base_ns = 0;
// Someone set the date since boot (civil_status).
bool g_set_since_boot = false;

// System time zone, CMOS RTC mode and epoch cache (owned by the kernel).
// g_rtc_lock (Rank::rtc) serializes CMOS port I/O, the epoch cache and
// timezone rule state so filesystems and unlocked calls can read wall time
// without holding the big kernel lock (SMP_ROADMAP.md, slice 5.6a).
// Config file writes (/system/time.cfg) always run outside g_rtc_lock.
sync::SpinLock g_rtc_lock{lock_rank::Rank::rtc};
char g_tz[SAVANXP_TZ_CAPACITY] = "UTC0";
// Zero offset and no DST, which is UTC0, until initialize_timezone() parses
// the file at boot.
tzrule g_rule = {};
uint32_t g_rtc_mode = SAVANXP_RTC_MODE_UTC;
int32_t g_rtc_offset = 0;
bool g_syncing_rtc = false;
// A DST transition crossed in local mode, waiting for rtc::run_deferred():
// epoch_seconds() is called by the filesystems in the middle of a metadata
// change, so it must never write the chip or /system/time.cfg itself.
bool g_rtc_sync_pending = false;
// After a failed rewrite (read-only root, chip stuck), when to try again.
uint64_t g_rtc_sync_retry_ms = 0;
constexpr uint64_t kRtcSyncRetryMs = 60000;

// Config-writing paths (/system/time.cfg) still require storage serialization.
void require_config_serialized() {
    if (smp::scheduling_count() > 1 && !smp::kernel_locked_here()) {
        panic("rtc: time zone config reached without the kernel lock");
    }
}

bool valid_calendar_fields(const savanxp_realtime& value) {
    if (value.month == 0 || value.month > 12) {
        return false;
    }
    if (value.day == 0 || value.day > days_in_month(value.year, value.month)) {
        return false;
    }
    if (value.hour > 23 || value.minute > 59 || value.second > 59) {
        return false;
    }
    return true;
}

bool valid_chip_time(const savanxp_realtime& chip) {
    return chip.year >= 2000u && chip.year <= 2099u && valid_calendar_fields(chip);
}

savanxp_realtime shift_realtime(const savanxp_realtime& base, int32_t offset_sec) {
    if (offset_sec == 0) {
        return base;
    }
    const int64_t base_epoch = tzrule_civil_to_epoch(
        base.year, base.month, base.day, base.hour, base.minute, base.second);
    const int64_t shifted = base_epoch + static_cast<int64_t>(offset_sec);
    int32_t y = 0;
    uint32_t m = 0, d = 0, hh = 0, mm = 0, ss = 0;
    tzrule_epoch_to_civil(shifted, &y, &m, &d, &hh, &mm, &ss, nullptr);
    savanxp_realtime out = {};
    out.year = static_cast<uint16_t>(y);
    out.month = static_cast<uint8_t>(m);
    out.day = static_cast<uint8_t>(d);
    out.hour = static_cast<uint8_t>(hh);
    out.minute = static_cast<uint8_t>(mm);
    out.second = static_cast<uint8_t>(ss);
    out.valid = y >= 1970 ? 1 : 0;
    return out;
}

bool read_raw_time(savanxp_realtime& value) {
    RtcRaw first = {};
    RtcRaw second = {};

    for (uint32_t attempt = 0; attempt < 100000u; ++attempt) {
        if (update_in_progress()) {
            continue;
        }

        read_raw(first);
        if (update_in_progress()) {
            continue;
        }
        read_raw(second);
        if (!same_raw(first, second)) {
            continue;
        }
        return convert_raw(second, value);
    }

    memset(&value, 0, sizeof(value));
    return false;
}

bool write_raw_time(const savanxp_realtime& value) {
    if (!valid_chip_time(value)) {
        return false;
    }
    // The next epoch_seconds() reads the new date.
    g_epoch_known = false;

    // Wait for any in-progress CMOS update cycle to finish before writing.
    for (uint32_t attempt = 0; attempt < 1000000u; ++attempt) {
        if (!update_in_progress()) {
            break;
        }
        if (attempt + 1u >= 1000000u) {
            return false;
        }
    }

    const uint8_t status_b = read_register(kRegisterStatusB);
    const bool binary_mode = (status_b & 0x04u) != 0;
    const bool hour_24 = (status_b & 0x02u) != 0;

    uint8_t hour = value.hour;
    uint8_t pm = 0;
    if (!hour_24) {
        // Inverse of convert_raw: 0 is 12 AM, 12 is 12 PM.
        if (hour == 0) {
            hour = 12;
        } else if (hour == 12) {
            pm = 0x80u;
        } else if (hour > 12) {
            hour = static_cast<uint8_t>(hour - 12u);
            pm = 0x80u;
        }
    }
    if (!binary_mode) {
        // The PM bit is not BCD: encode the hour first, then set PM.
        hour = static_cast<uint8_t>(binary_to_bcd(hour) | pm);
    } else {
        hour = static_cast<uint8_t>(hour | pm);
    }

    // Freeze updates (SET bit) so all seven registers stay consistent.
    write_register(kRegisterStatusB, static_cast<uint8_t>(status_b | 0x80u));
    if (binary_mode) {
        write_register(kRegisterSeconds, value.second);
        write_register(kRegisterMinutes, value.minute);
        write_register(kRegisterHours, hour);
        write_register(kRegisterDay, value.day);
        write_register(kRegisterMonth, value.month);
        write_register(kRegisterYear, static_cast<uint8_t>(value.year - 2000u));
        write_register(kRegisterWeekday, weekday_for(value.year, value.month, value.day));
    } else {
        write_register(kRegisterSeconds, binary_to_bcd(value.second));
        write_register(kRegisterMinutes, binary_to_bcd(value.minute));
        write_register(kRegisterHours, hour);
        write_register(kRegisterDay, binary_to_bcd(value.day));
        write_register(kRegisterMonth, binary_to_bcd(value.month));
        write_register(kRegisterYear, binary_to_bcd(static_cast<uint8_t>(value.year - 2000u)));
        write_register(kRegisterWeekday, binary_to_bcd(weekday_for(value.year, value.month, value.day)));
    }
    write_register(kRegisterStatusB, status_b);
    g_set_since_boot = true;
    return true;
}

bool parse_signed_i32(const char* text, int32_t& out) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    size_t i = 0;
    bool neg = false;
    if (text[i] == '-') {
        neg = true;
        i++;
    } else if (text[i] == '+') {
        i++;
    }
    if (text[i] == '\0') {
        return false;
    }
    int64_t val = 0;
    for (; text[i] != '\0'; ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        val = val * 10 + (text[i] - '0');
        if (val > 86400) {
            return false;
        }
    }
    out = static_cast<int32_t>(neg ? -val : val);
    return true;
}

size_t format_i32(int32_t value, char* out, size_t cap) {
    char rev[16] = {};
    size_t n = 0;
    size_t pos = 0;
    uint32_t mag = 0;
    if (value < 0) {
        if (pos + 1u >= cap) {
            return 0;
        }
        out[pos++] = '-';
        mag = static_cast<uint32_t>(-static_cast<int64_t>(value));
    } else {
        mag = static_cast<uint32_t>(value);
    }
    if (mag == 0) {
        rev[n++] = '0';
    } else {
        while (mag > 0 && n < sizeof(rev)) {
            rev[n++] = static_cast<char>('0' + (mag % 10u));
            mag /= 10u;
        }
    }
    while (n > 0 && pos + 1u < cap) {
        out[pos++] = rev[--n];
    }
    out[pos] = '\0';
    return pos;
}

size_t append_str(char* dst, size_t pos, size_t cap, const char* src) {
    while (*src != '\0' && pos + 1u < cap) {
        dst[pos++] = *src++;
    }
    dst[pos] = '\0';
    return pos;
}

int write_time_config(const char* tz, uint32_t rtc_mode, int32_t rtc_offset) {
    vfs::Vnode* existing = vfs::open(cred::system(), kTimeConfigPath, 0, 0);
    if (existing != nullptr && existing->type != vfs::NodeType::file) {
        return sx::negative_error(SX_EINVAL);
    }
    vfs::Vnode* node = nullptr;
    const int opened = vfs::open(cred::system(), kTimeConfigPath, SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE, 0644, node);
    if (opened != 0) {
        return sx::negative_error(static_cast<sx_status>(opened));
    }

    char buf[160] = {};
    size_t pos = 0;
    pos = append_str(buf, pos, sizeof(buf), "tz=");
    pos = append_str(buf, pos, sizeof(buf), tz);
    pos = append_str(buf, pos, sizeof(buf), "\nrtc=");
    pos = append_str(buf, pos, sizeof(buf), rtc_mode == SAVANXP_RTC_MODE_LOCAL ? "local" : "utc");
    pos = append_str(buf, pos, sizeof(buf), "\nrtc_offset=");
    char off_buf[16] = {};
    format_i32(rtc_offset, off_buf, sizeof(off_buf));
    pos = append_str(buf, pos, sizeof(buf), off_buf);
    pos = append_str(buf, pos, sizeof(buf), "\n");

    const vfs::Transfer written = vfs::write(*node, 0, buf, pos, true);
    if (written.length != pos) {
        return sx::negative_error(static_cast<sx_status>(written.error != 0 ? written.error : SX_EIO));
    }

    const size_t mount = fs::owner_of(kTimeConfigPath);
    if (mount == fs::kInvalidMount || !fs::sync(mount)) {
        return sx::negative_error(SX_EIO);
    }
    return 0;
}


// Moves the chip to the offset in force at `utc_sec` and records it. False
// only when a rewrite was due and failed. Runs where no filesystem change is
// half done: at boot and from run_deferred(), never from epoch_seconds().
bool sync_local_rtc_for_utc(int64_t utc_sec) {
    char tz_copy[SAVANXP_TZ_CAPACITY] = {};
    uint32_t rtc_mode = SAVANXP_RTC_MODE_UTC;
    int32_t old_offset = 0;
    int32_t desired_offset = 0;
    {
        sync::ScopedInterruptsOffLock guard(g_rtc_lock);
        if (g_syncing_rtc || g_rtc_mode != SAVANXP_RTC_MODE_LOCAL || !g_rule.has_dst) {
            return true;
        }
        desired_offset = tzrule_offset_at(&g_rule, utc_sec, nullptr, nullptr);
        if (desired_offset == g_rtc_offset) {
            return true;
        }
        g_syncing_rtc = true;
        strcpy(tz_copy, g_tz);
        rtc_mode = g_rtc_mode;
        old_offset = g_rtc_offset;
    }

    int32_t y = 0;
    uint32_t m = 0, d = 0, hh = 0, mm = 0, ss = 0;
    tzrule_epoch_to_civil(utc_sec + static_cast<int64_t>(desired_offset), &y, &m, &d, &hh, &mm, &ss, nullptr);
    savanxp_realtime new_chip = {};
    new_chip.year = static_cast<uint16_t>(y);
    new_chip.month = static_cast<uint8_t>(m);
    new_chip.day = static_cast<uint8_t>(d);
    new_chip.hour = static_cast<uint8_t>(hh);
    new_chip.minute = static_cast<uint8_t>(mm);
    new_chip.second = static_cast<uint8_t>(ss);
    new_chip.valid = y >= 1970 ? 1 : 0;
    bool synced = false;
    if (valid_chip_time(new_chip)) {
        // Persist first (outside g_rtc_lock, since write_time_config reaches
        // the VFS). A storage failure leaves the chip on its old offset.
        if (write_time_config(tz_copy, rtc_mode, desired_offset) == 0) {
            bool chip_ok = false;
            {
                sync::ScopedInterruptsOffLock guard(g_rtc_lock);
                chip_ok = write_raw_time(new_chip);
                if (chip_ok) {
                    g_rtc_offset = desired_offset;
                }
            }
            if (chip_ok) {
                synced = true;
            } else {
                (void)write_time_config(tz_copy, rtc_mode, old_offset);
            }
        } else {
            (void)write_time_config(tz_copy, rtc_mode, old_offset);
        }
    }
    {
        sync::ScopedInterruptsOffLock guard(g_rtc_lock);
        g_syncing_rtc = false;
    }
    return synced;
}

bool read_time_locked(savanxp_realtime* value) {
    if (value == nullptr) {
        return false;
    }
    savanxp_realtime chip = {};
    if (!read_raw_time(chip)) {
        memset(value, 0, sizeof(*value));
        return false;
    }
    if (g_rtc_offset != 0) {
        *value = shift_realtime(chip, -g_rtc_offset);
    } else {
        *value = chip;
    }
    return true;
}

bool valid_time_locked(const savanxp_realtime& value) {
    // The UTC year is checked first: in local mode a negative rtc_offset
    // would otherwise shift 2100-01-01 UTC into 2099 on the chip and pass.
    if (value.year < 2000u || value.year > 2099u) {
        return false;
    }
    if (!valid_calendar_fields(value)) {
        return false;
    }
    if (g_rtc_offset == 0) {
        return true;
    }
    const savanxp_realtime chip = shift_realtime(value, g_rtc_offset);
    return valid_chip_time(chip);
}

uint64_t epoch_seconds_locked() {
    if (!g_epoch_known) {
        savanxp_realtime now = {};
        if (!read_time_locked(&now) || now.valid == 0) {
            return 0;
        }
        const int64_t days = tzrule_days_from_civil(now.year, now.month, now.day);
        if (days < 0) {
            return 0;
        }
        g_epoch_base = static_cast<uint64_t>(days) * 86400u + now.hour * 3600u + now.minute * 60u + now.second;
        g_epoch_base_ns = timer::monotonic_ns();
        g_epoch_known = true;
    }
    const uint64_t now_sec = g_epoch_base + (timer::monotonic_ns() - g_epoch_base_ns) / 1000000000ULL;
    // A transition only marks the rewrite as due; run_deferred() does it.
    if (g_rtc_mode == SAVANXP_RTC_MODE_LOCAL && g_rule.has_dst && !g_syncing_rtc &&
        !g_rtc_sync_pending) {
        const int32_t desired_offset = tzrule_offset_at(&g_rule, static_cast<int64_t>(now_sec), nullptr, nullptr);
        if (desired_offset != g_rtc_offset) {
            g_rtc_sync_pending = true;
        }
    }
    return now_sec;
}

} // namespace

namespace rtc {

bool read_time(savanxp_realtime* value) {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    return read_time_locked(value);
}

bool valid_time(const savanxp_realtime& value) {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    return valid_time_locked(value);
}

bool write_time(const savanxp_realtime& value) {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    if (!valid_time_locked(value)) {
        return false;
    }
    const savanxp_realtime chip = g_rtc_offset != 0 ? shift_realtime(value, g_rtc_offset) : value;
    return write_raw_time(chip);
}

uint64_t epoch_seconds() {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    return epoch_seconds_locked();
}

void run_deferred() {
    require_config_serialized();
    {
        sync::ScopedInterruptsOffLock guard(g_rtc_lock);
        if (!g_rtc_sync_pending || timer::monotonic_ms() < g_rtc_sync_retry_ms) {
            return;
        }
        g_rtc_sync_pending = false;
    }
    const uint64_t now = epoch_seconds();
    if (now != 0 && !sync_local_rtc_for_utc(static_cast<int64_t>(now))) {
        sync::ScopedInterruptsOffLock guard(g_rtc_lock);
        g_rtc_sync_pending = true;
        g_rtc_sync_retry_ms = timer::monotonic_ms() + kRtcSyncRetryMs;
    }
}

uint64_t epoch_ns() {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    if (epoch_seconds_locked() == 0) {
        return 0;
    }
    return g_epoch_base * 1000000000ULL + (timer::monotonic_ns() - g_epoch_base_ns);
}

void civil_status(CivilStatus& out) {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    out.now = epoch_seconds_locked();
    out.source = out.now == 0 ? kCivilSourceNone : g_set_since_boot ? kCivilSourceSet : kCivilSourceRtc;
    out.reason = out.now == 0             ? kCivilNoDate
                 : out.now < kCivilFloor  ? kCivilBeforeFloor
                 : out.now >= kCivilCeiling ? kCivilAfterCeiling
                                            : kCivilOk;
    out.valid = out.reason == kCivilOk;
}

void initialize_timezone(bool disk_mounted) {
    strcpy(g_tz, "UTC0");
    (void)tzrule_parse("UTC0", &g_rule);
    g_rtc_mode = SAVANXP_RTC_MODE_UTC;
    g_rtc_offset = 0;

    if (disk_mounted) {
        vfs::Vnode* node = vfs::open(cred::system(), kTimeConfigPath, 0, 0);
        if (node != nullptr && node->type == vfs::NodeType::file) {
            char buf[256] = {};
            const size_t n = vfs::read(*node, 0, buf, sizeof(buf) - 1).length;
            buf[n] = '\0';

            char parsed_tz[SAVANXP_TZ_CAPACITY] = "UTC0";
            tzrule parsed_rule = g_rule;
            uint32_t parsed_mode = SAVANXP_RTC_MODE_UTC;
            int32_t parsed_offset = 0;
            bool have_offset = false;

            size_t line_start = 0;
            while (line_start < n) {
                size_t line_end = line_start;
                while (line_end < n && buf[line_end] != '\n' && buf[line_end] != '\r') {
                    line_end++;
                }
                buf[line_end] = '\0';
                const char* line = &buf[line_start];

                if (strncmp(line, "tz=", 3) == 0) {
                    const char* val = line + 3;
                    tzrule candidate = {};
                    if (tzrule_parse(val, &candidate) == 0) {
                        strcpy(parsed_tz, val);
                        parsed_rule = candidate;
                    }
                } else if (strncmp(line, "rtc=", 4) == 0) {
                    const char* val = line + 4;
                    if (strcmp(val, "local") == 0) {
                        parsed_mode = SAVANXP_RTC_MODE_LOCAL;
                    } else if (strcmp(val, "utc") == 0) {
                        parsed_mode = SAVANXP_RTC_MODE_UTC;
                    }
                } else if (strncmp(line, "rtc_offset=", 11) == 0) {
                    int32_t off = 0;
                    if (parse_signed_i32(line + 11, off)) {
                        parsed_offset = off;
                        have_offset = true;
                    }
                }

                line_start = line_end + 1;
                while (line_start < n && (buf[line_start] == '\n' || buf[line_start] == '\r')) {
                    line_start++;
                }
            }

            strcpy(g_tz, parsed_tz);
            g_rule = parsed_rule;
            g_rtc_mode = parsed_mode;
            if (g_rtc_mode == SAVANXP_RTC_MODE_LOCAL) {
                g_rtc_offset = have_offset ? parsed_offset : g_rule.std_offset_sec;
            } else {
                g_rtc_offset = 0;
            }
        }
    }

    if (disk_mounted && g_rtc_mode == SAVANXP_RTC_MODE_LOCAL && g_rule.has_dst) {
        savanxp_realtime utc_now = {};
        if (read_time(&utc_now) && utc_now.valid != 0) {
            const int64_t utc_sec = tzrule_civil_to_epoch(
                utc_now.year, utc_now.month, utc_now.day,
                utc_now.hour, utc_now.minute, utc_now.second);
            (void)sync_local_rtc_for_utc(utc_sec);
        }
        console::printf("time: warning: local RTC mode with DST zone %s may conflict with other OSes\n",
                        g_tz);
    }

    g_epoch_known = false;
    console::printf("time: zone %s, rtc %s\n",
                    g_tz, g_rtc_mode == SAVANXP_RTC_MODE_LOCAL ? "local" : "utc");
}

void get_timezone(savanxp_timezone& out) {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    memset(&out, 0, sizeof(out));
    strcpy(out.tz, g_tz);
    out.rtc_mode = g_rtc_mode;
    out.offset_sec = tzrule_offset_at(&g_rule, static_cast<int64_t>(epoch_seconds_locked()), nullptr, nullptr);
}

int set_timezone(const savanxp_timezone& value) {
    require_config_serialized();
    if (value.rtc_mode != SAVANXP_RTC_MODE_UTC && value.rtc_mode != SAVANXP_RTC_MODE_LOCAL) {
        return sx::negative_error(SX_EINVAL);
    }

    bool nul_found = false;
    for (size_t i = 0; i < SAVANXP_TZ_CAPACITY; ++i) {
        if (value.tz[i] == '\0') {
            nul_found = true;
            break;
        }
    }
    if (!nul_found) {
        return sx::negative_error(SX_EINVAL);
    }

    tzrule new_rule = {};
    if (tzrule_parse(value.tz, &new_rule) != 0) {
        return sx::negative_error(SX_EINVAL);
    }

    int32_t new_rtc_offset = 0;
    savanxp_realtime utc_now = {};
    bool have_utc = false;
    char old_tz[SAVANXP_TZ_CAPACITY] = {};
    uint32_t old_mode = SAVANXP_RTC_MODE_UTC;
    int32_t old_offset = 0;
    {
        sync::ScopedInterruptsOffLock guard(g_rtc_lock);
        strcpy(old_tz, g_tz);
        old_mode = g_rtc_mode;
        old_offset = g_rtc_offset;
        if (value.rtc_mode == SAVANXP_RTC_MODE_LOCAL) {
            if (read_time_locked(&utc_now) && utc_now.valid != 0) {
                have_utc = true;
                const int64_t utc_sec = tzrule_civil_to_epoch(
                    utc_now.year, utc_now.month, utc_now.day,
                    utc_now.hour, utc_now.minute, utc_now.second);
                new_rtc_offset = tzrule_offset_at(&new_rule, utc_sec, nullptr, nullptr);
            } else {
                new_rtc_offset = new_rule.std_offset_sec;
            }
        }
    }

    savanxp_realtime new_chip = {};
    const bool chip_changes = new_rtc_offset != old_offset;
    if (chip_changes) {
        if (!have_utc && !read_time(&utc_now)) {
            return sx::negative_error(SX_EIO);
        }
        new_chip = shift_realtime(utc_now, new_rtc_offset);
        if (!valid_chip_time(new_chip)) {
            return sx::negative_error(SX_EINVAL);
        }
    }

    // File first (outside g_rtc_lock), chip second, as for a DST transition:
    // writing the file stamps its mtime through epoch_seconds(), which must
    // still find the chip on the offset g_rtc_offset describes.
    const int cfg_status = write_time_config(value.tz, value.rtc_mode, new_rtc_offset);
    if (cfg_status != 0) {
        return cfg_status;
    }
    bool chip_ok = true;
    {
        sync::ScopedInterruptsOffLock guard(g_rtc_lock);
        if (chip_changes) {
            chip_ok = write_raw_time(new_chip);
        }
        if (chip_ok) {
            strcpy(g_tz, value.tz);
            g_rule = new_rule;
            g_rtc_mode = value.rtc_mode;
            g_rtc_offset = new_rtc_offset;
            g_epoch_known = false;
            g_rtc_sync_pending = false;
        }
    }
    if (!chip_ok) {
        (void)write_time_config(old_tz, old_mode, old_offset);
        return sx::negative_error(SX_EIO);
    }
    return 0;
}

int set_epoch_seconds(uint64_t utc_seconds) {
    // Past 9999 the civil fields no longer fit; the chip ends at 2099 anyway.
    if (utc_seconds > 253402300799ull) {
        return sx::negative_error(SX_EINVAL);
    }
    int32_t y = 0;
    uint32_t m = 0, d = 0, hh = 0, mm = 0, ss = 0;
    tzrule_epoch_to_civil(static_cast<int64_t>(utc_seconds), &y, &m, &d, &hh, &mm, &ss, nullptr);
    savanxp_realtime value = {};
    value.year = static_cast<uint16_t>(y);
    value.month = static_cast<uint8_t>(m);
    value.day = static_cast<uint8_t>(d);
    value.hour = static_cast<uint8_t>(hh);
    value.minute = static_cast<uint8_t>(mm);
    value.second = static_cast<uint8_t>(ss);
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    if (!valid_time_locked(value)) {
        return sx::negative_error(SX_EINVAL);
    }
    const savanxp_realtime chip = g_rtc_offset != 0 ? shift_realtime(value, g_rtc_offset) : value;
    return write_raw_time(chip) ? 0 : sx::negative_error(SX_EIO);
}

void drop_epoch_cache() {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    g_epoch_known = false;
}

int32_t timezone_offset_at(uint64_t utc_seconds) {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    return tzrule_offset_at(&g_rule, static_cast<int64_t>(utc_seconds), nullptr, nullptr);
}

uint64_t timezone_local_to_utc(int64_t local_naive_seconds) {
    sync::ScopedInterruptsOffLock guard(g_rtc_lock);
    int64_t utc_sec = 0;
    if (tzrule_local_to_utc(&g_rule, local_naive_seconds, -1, &utc_sec, nullptr, nullptr) != 0) {
        return local_naive_seconds > 0 ? static_cast<uint64_t>(local_naive_seconds) : 0;
    }
    return utc_sec > 0 ? static_cast<uint64_t>(utc_sec) : 0;
}

} // namespace rtc
