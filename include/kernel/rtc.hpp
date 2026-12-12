#pragma once

#include "abi/savanxp_abi.h"

namespace rtc {

bool read_time(savanxp_realtime* value);
// Rango aceptable para escribir: el CMOS guarda el anio con dos digitos y la
// lectura suma 2000, asi que solo 2000..2099 da una vuelta completa.
bool valid_time(const savanxp_realtime& value);
// Escribe el RTC. Asume fecha valida (valid_time); devuelve falso si el chip
// no sale de su ciclo de actualizacion. No cambia el modo del chip (BCD o
// binario, 12 o 24 horas): codifica segun lo que haya.
bool write_time(const savanxp_realtime& value);

// Seconds since 1970-01-01 UTC, for file times. The chip is read once, the
// first time it is asked, and from then on the monotonic clock carries it: a
// read waits out the chip's update cycle, which a write path cannot afford on
// every call. write_time() re-reads it. 0 if the chip never gave a date.
uint64_t epoch_seconds();

// The same clock in nanoseconds since 1970-01-01 UTC: the chip's second,
// carried by the monotonic clock's nanoseconds. epoch_seconds() is exactly
// this divided by 10^9. 0 if the chip never gave a date.
uint64_t epoch_ns();

// Whether the date can be believed (docs/kernel/TIME.md, "Is the date
// right?"): what certificate dates are checked against. A date is valid when
// the machine gave one and it falls between kCivilFloor and kCivilCeiling.
enum CivilSource : uint32_t {
    kCivilSourceNone = 0, // the chip never gave a date
    kCivilSourceRtc = 1,  // read from the chip at boot, unconfirmed
    kCivilSourceSet = 2,  // set since boot (SET_REALTIME: date, ntpsync)
};
enum CivilReason : uint32_t {
    kCivilOk = 0,
    kCivilNoDate = 1,       // no date at all
    kCivilBeforeFloor = 2,  // earlier than this kernel's release: a dead battery or a reset chip
    kCivilAfterCeiling = 3, // past what the chip can hold
};
// 2026-11-01 00:00:00 UTC: no correct clock reads earlier than the tree was
// written. Moved forward at each release (docs/kernel/TIME.md).
constexpr uint64_t kCivilFloor = 1793491200ull;
// 2100-01-01 00:00:00 UTC: the chip's two-digit year ends at 2099.
constexpr uint64_t kCivilCeiling = 4102444800ull;

struct CivilStatus {
    bool valid;
    uint32_t source; // CivilSource
    uint32_t reason; // CivilReason
    uint64_t now;    // seconds since 1970 UTC; 0 when there is no date
};
void civil_status(CivilStatus& out);

// Load /system/time.cfg (if present) after fs::attach, drop the epoch cache,
// and log the active zone and RTC mode.
void initialize_timezone(bool disk_mounted);

// Return the active POSIX TZ string, RTC mode, and current offset east of UTC.
void get_timezone(savanxp_timezone& out);

// Validate and apply a new zone and/or RTC mode. Rewrites the CMOS chip if
// the RTC offset changes, persists /system/time.cfg, and drops the epoch cache.
// Returns 0 on success or a negative SX_* error code.
int set_timezone(const savanxp_timezone& value);

// Set the date to a UTC instant, as SET_REALTIME does with civil fields:
// 0, -EINVAL for a date the chip cannot hold, or -EIO for a stuck chip.
int set_epoch_seconds(uint64_t utc_seconds);

// Drop the cached epoch_seconds() anchor so the next read queries the chip.
void drop_epoch_cache();

// In local mode with a DST zone, the chip rewrite and /system/time.cfg update
// for a transition that epoch_seconds() noticed. epoch_seconds() only marks
// it due, because the filesystems read the clock halfway through a metadata
// change; process.cpp calls this from storage_safe_point(), where nothing is.
void run_deferred();

// Offset east of UTC (in seconds) at `utc_seconds`, and local->UTC conversion
// for callers that store local civil stamps (FAT).
int32_t timezone_offset_at(uint64_t utc_seconds);
uint64_t timezone_local_to_utc(int64_t local_naive_seconds);

} // namespace rtc
