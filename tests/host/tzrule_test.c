#include "shared/tzrule.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_valid_fixed_offsets(void) {
    struct tzrule r;
    bool is_dst = true;
    const char* abbr = NULL;

    assert(tzrule_parse("UTC0", &r) == 0);
    assert(strcmp(r.std_abbr, "UTC") == 0);
    assert(r.std_offset_sec == 0);
    assert(!r.has_dst);
    assert(tzrule_offset_at(&r, 1796601600LL, &is_dst, &abbr) == 0);
    assert(!is_dst);
    assert(strcmp(abbr, "UTC") == 0);

    /* <-03>3 is UTC-3 (-10800 s east of UTC). */
    assert(tzrule_parse("<-03>3", &r) == 0);
    assert(strcmp(r.std_abbr, "-03") == 0);
    assert(r.std_offset_sec == -3 * 3600);
    assert(tzrule_offset_at(&r, 0, &is_dst, &abbr) == -10800);
    assert(!is_dst);
    assert(strcmp(abbr, "-03") == 0);

    /* EST5 and EST+5 are both UTC-5. */
    assert(tzrule_parse("EST5", &r) == 0);
    assert(strcmp(r.std_abbr, "EST") == 0);
    assert(r.std_offset_sec == -5 * 3600);
    assert(tzrule_parse("EST+5", &r) == 0);
    assert(r.std_offset_sec == -5 * 3600);

    /* CET-1 is UTC+1 (+3600 s east of UTC). */
    assert(tzrule_parse("CET-1", &r) == 0);
    assert(strcmp(r.std_abbr, "CET") == 0);
    assert(r.std_offset_sec == 3600);

    /* Fractional minutes & seconds: IST-5:30, <+0545>-5:45:30. */
    assert(tzrule_parse("IST-5:30", &r) == 0);
    assert(strcmp(r.std_abbr, "IST") == 0);
    assert(r.std_offset_sec == 5 * 3600 + 30 * 60);

    assert(tzrule_parse("<+0545>-5:45:30", &r) == 0);
    assert(strcmp(r.std_abbr, "+0545") == 0);
    assert(r.std_offset_sec == 5 * 3600 + 45 * 60 + 30);

    /* Boundary 24:00:00 and -0 normalization. */
    assert(tzrule_parse("XXX-24", &r) == 0);
    assert(r.std_offset_sec == 24 * 3600);
    assert(tzrule_parse("XXX24:00:00", &r) == 0);
    assert(r.std_offset_sec == -24 * 3600);
    assert(tzrule_parse("UTC-0", &r) == 0);
    assert(r.std_offset_sec == 0);
}

static void test_invalid_and_dst_rejected(void) {
    struct tzrule r;

    assert(tzrule_parse(NULL, &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("UTC0", NULL) == -TZRULE_EINVAL);
    assert(tzrule_parse("", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("UTC", &r) == -TZRULE_EINVAL);     /* missing offset */
    assert(tzrule_parse("UT0", &r) == -TZRULE_EINVAL);     /* abbr < 3 chars */
    assert(tzrule_parse("<-3>3", &r) == -TZRULE_EINVAL);   /* quoted < 3 chars */
    assert(tzrule_parse("<-033", &r) == -TZRULE_EINVAL);   /* unclosed < */
    assert(tzrule_parse("<03!>3", &r) == -TZRULE_EINVAL);  /* invalid char in <> */
    assert(tzrule_parse("EST25", &r) == -TZRULE_EINVAL);   /* hour > 24 */
    assert(tzrule_parse("EST24:01", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5:60", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5:5", &r) == -TZRULE_EINVAL);  /* mm needs 2 digits */
    assert(tzrule_parse("EST5:00:60", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("UTC0 ", &r) == -TZRULE_EINVAL);   /* trailing space */

    /* DST rules must return -EINVAL in Phase T1. */
    assert(tzrule_parse("EST5EDT,M3.2.0,M11.1.0", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("CET-1CEST,M3.5.0,M10.5.0/3", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5EDT", &r) == -TZRULE_EINVAL);

    /* Overlong TZ string (>= TZRULE_TZ_MAX). */
    char overlong[TZRULE_TZ_MAX + 8];
    memset(overlong, 'A', sizeof(overlong));
    overlong[TZRULE_TZ_MAX - 2] = '0';
    overlong[TZRULE_TZ_MAX - 1] = '0';
    overlong[TZRULE_TZ_MAX] = '\0';
    assert(tzrule_parse(overlong, &r) == -TZRULE_EINVAL);
}

static void test_conversions_and_civil(void) {
    struct tzrule r;
    assert(tzrule_parse("<-03>3", &r) == 0);

    /* 2026-12-07 03:00:00 UTC == 2026-12-07 00:00:00 in <-03>3 (Monday = 1). */
    int64_t utc = tzrule_civil_to_epoch(2026, 12, 7, 3, 0, 0);
    int32_t offset = tzrule_offset_at(&r, utc, NULL, NULL);
    assert(offset == -10800);

    int32_t y = 0;
    uint32_t m = 0, d = 0, hh = 0, mm = 0, ss = 0, wday = 99;
    tzrule_epoch_to_civil(utc + offset, &y, &m, &d, &hh, &mm, &ss, &wday);
    assert(y == 2026 && m == 12 && d == 7 && hh == 0 && mm == 0 && ss == 0 && wday == 1);

    /* Round-trip local -> UTC. */
    int64_t local_naive = tzrule_civil_to_epoch(2026, 12, 7, 0, 0, 0);
    int64_t utc_back = 0;
    int32_t off_back = 0;
    bool dst_back = true;
    assert(tzrule_local_to_utc(&r, local_naive, -1, &utc_back, &off_back, &dst_back) == 0);
    assert(utc_back == utc);
    assert(off_back == -10800);
    assert(!dst_back);

    /* Negative epoch (1969-12-31 23:59:59). */
    tzrule_epoch_to_civil(-1, &y, &m, &d, &hh, &mm, &ss, &wday);
    assert(y == 1969 && m == 12 && d == 31 && hh == 23 && mm == 59 && ss == 59 && wday == 3);
    assert(tzrule_civil_to_epoch(1969, 12, 31, 23, 59, 59) == -1);
}

int main(void) {
    test_valid_fixed_offsets();
    test_invalid_and_dst_rejected();
    test_conversions_and_civil();
    printf("tzrule-test: ok\n");
    return 0;
}
