#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TZRULE_TZ_MAX 64u
#define TZRULE_ABBR_MAX 16u
#define TZRULE_EINVAL 22

enum tzrule_trans_kind {
    TZRULE_TRANS_NONE = 0,
    TZRULE_TRANS_MWD = 1, /* Mm.w.d[/time] */
    TZRULE_TRANS_J1 = 2,  /* Jn[/time], 1..365 skipping Feb 29 */
    TZRULE_TRANS_J0 = 3   /* n[/time], 0..365 counting Feb 29 */
};

struct tzrule_transition {
    uint8_t kind;     /* enum tzrule_trans_kind */
    uint8_t month;    /* 1..12 for TZRULE_TRANS_MWD */
    uint8_t week;     /* 1..5 for TZRULE_TRANS_MWD */
    uint8_t weekday;  /* 0..6 (0 = Sunday) for TZRULE_TRANS_MWD */
    uint16_t day;     /* 1..365 for J1, 0..365 for J0 */
    int32_t time_sec; /* seconds from 00:00:00 (default 7200 = 02:00:00) */
};

struct tzrule {
    char std_abbr[TZRULE_ABBR_MAX];
    int32_t std_offset_sec; /* Seconds east of UTC (e.g. <-03>3 -> -10800, CET-1 -> +3600). */
    bool has_dst;
    char dst_abbr[TZRULE_ABBR_MAX];
    int32_t dst_offset_sec; /* Seconds east of UTC during DST. */
    struct tzrule_transition dst_start;
    struct tzrule_transition dst_end;
};

/* Parse a POSIX TZ string, including fixed offsets (e.g. "UTC0", "<-03>3")
 * and full DST rules (`Mm.w.d/time`, `Jn`, `n`). Invalid syntax returns
 * -TZRULE_EINVAL. */
int tzrule_parse(const char* tz, struct tzrule* out);

/* Return the offset in seconds east of UTC at `utc_sec`. */
int32_t tzrule_offset_at(const struct tzrule* rule, int64_t utc_sec,
                         bool* is_dst_out, const char** abbr_out);

/* Convert a local naive timestamp (seconds since 1970-01-01 00:00:00) to UTC
 * seconds, using `is_dst_hint` (<0 unknown, 0 std, >0 dst) when needed.
 * On a repeated autumn hour with `is_dst_hint < 0`, picks the earlier instant.
 * On a missing spring hour, shifts forward into the valid side. */
int tzrule_local_to_utc(const struct tzrule* rule, int64_t local_naive_sec,
                        int is_dst_hint, int64_t* utc_sec_out,
                        int32_t* offset_out, bool* is_dst_out);

int64_t tzrule_transition_utc(int32_t year, const struct tzrule_transition* transition,
                              int32_t active_offset_sec);

/* Parse "YYYY-MM-DD HH:MM[:SS]" (a 'T' may stand for the space) into a
 * local naive timestamp for tzrule_local_to_utc. Years 1970..9999 and real
 * calendar days only; anything else, or trailing text, is -TZRULE_EINVAL. */
int tzrule_parse_local_datetime(const char* text, int64_t* local_naive_out);

/* Civil calendar <-> seconds since 1970-01-01 00:00:00.
 * `month` is 1..12, `day` is 1..31, `weekday` is 0..6 (0 = Sunday). */
int64_t tzrule_days_from_civil(int32_t year, uint32_t month, uint32_t day);
void tzrule_civil_from_days(int64_t days, int32_t* year_out, uint32_t* month_out,
                            uint32_t* day_out, uint32_t* weekday_out);
int64_t tzrule_civil_to_epoch(int32_t year, uint32_t month, uint32_t day,
                              uint32_t hour, uint32_t minute, uint32_t second);
void tzrule_epoch_to_civil(int64_t epoch_sec, int32_t* year_out,
                           uint32_t* month_out, uint32_t* day_out,
                           uint32_t* hour_out, uint32_t* minute_out,
                           uint32_t* second_out, uint32_t* weekday_out);

#ifdef __cplusplus
}
#endif
