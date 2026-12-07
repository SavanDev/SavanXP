#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TZRULE_TZ_MAX 64u
#define TZRULE_ABBR_MAX 16u
#define TZRULE_EINVAL 22

struct tzrule {
    char std_abbr[TZRULE_ABBR_MAX];
    int32_t std_offset_sec; /* Seconds east of UTC (e.g. <-03>3 -> -10800, CET-1 -> +3600). */
    bool has_dst;
};

/* Parse a POSIX TZ string. In T1 only fixed-offset zones (e.g. "UTC0",
 * "<-03>3", "EST5", "CET-1", "<+0530>-5:30") are accepted; strings with DST
 * rules or invalid syntax return -TZRULE_EINVAL. */
int tzrule_parse(const char* tz, struct tzrule* out);

/* Return the offset in seconds east of UTC at `utc_sec`. */
int32_t tzrule_offset_at(const struct tzrule* rule, int64_t utc_sec,
                         bool* is_dst_out, const char** abbr_out);

/* Convert a local naive timestamp (seconds since 1970-01-01 00:00:00) to UTC
 * seconds, using `is_dst_hint` (<0 unknown, 0 std, >0 dst) when needed. */
int tzrule_local_to_utc(const struct tzrule* rule, int64_t local_naive_sec,
                        int is_dst_hint, int64_t* utc_sec_out,
                        int32_t* offset_out, bool* is_dst_out);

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
