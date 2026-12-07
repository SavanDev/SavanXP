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

static void test_invalid_rejected(void) {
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

    /* DST without transition rules or with malformed rules is invalid. */
    assert(tzrule_parse("EST5EDT", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5EDT,M3.2.0", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5EDT,M13.1.0,M11.1.0", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5EDT,M3.6.0,M11.1.0", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5EDT,M3.2.7,M11.1.0", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5EDT,J0,J300", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5EDT,J366,J300", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5EDT,366,300", &r) == -TZRULE_EINVAL);
    assert(tzrule_parse("EST5EDT,M3.2.0,M11.1.0 ", &r) == -TZRULE_EINVAL);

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

static void test_northern_dst(void) {
    struct tzrule r;
    bool is_dst = false;
    const char* abbr = NULL;

    /* US Eastern: 2026 spring = 2026-03-08 02:00 EST (07:00 UTC),
     *             2026 autumn = 2026-11-01 02:00 EDT (06:00 UTC). */
    assert(tzrule_parse("EST5EDT,M3.2.0,M11.1.0", &r) == 0);
    assert(r.has_dst);
    assert(strcmp(r.std_abbr, "EST") == 0);
    assert(strcmp(r.dst_abbr, "EDT") == 0);
    assert(r.std_offset_sec == -5 * 3600);
    assert(r.dst_offset_sec == -4 * 3600);

    const int64_t spring_utc = tzrule_civil_to_epoch(2026, 3, 8, 7, 0, 0);
    assert(tzrule_offset_at(&r, spring_utc - 1, &is_dst, &abbr) == -5 * 3600);
    assert(!is_dst && strcmp(abbr, "EST") == 0);
    assert(tzrule_offset_at(&r, spring_utc, &is_dst, &abbr) == -4 * 3600);
    assert(is_dst && strcmp(abbr, "EDT") == 0);

    const int64_t autumn_utc = tzrule_civil_to_epoch(2026, 11, 1, 6, 0, 0);
    assert(tzrule_offset_at(&r, autumn_utc - 1, &is_dst, &abbr) == -4 * 3600);
    assert(is_dst && strcmp(abbr, "EDT") == 0);
    assert(tzrule_offset_at(&r, autumn_utc, &is_dst, &abbr) == -5 * 3600);
    assert(!is_dst && strcmp(abbr, "EST") == 0);

    /* Autumn repeated hour (2026-11-01 01:30:00):
     * -1 picks earlier instant (05:30 UTC, EDT), 1 picks EDT, 0 picks EST (06:30 UTC). */
    const int64_t fold_local = tzrule_civil_to_epoch(2026, 11, 1, 1, 30, 0);
    int64_t utc_out = 0;
    int32_t off_out = 0;
    assert(tzrule_local_to_utc(&r, fold_local, -1, &utc_out, &off_out, &is_dst) == 0);
    assert(utc_out == tzrule_civil_to_epoch(2026, 11, 1, 5, 30, 0));
    assert(off_out == -4 * 3600 && is_dst);

    assert(tzrule_local_to_utc(&r, fold_local, 1, &utc_out, &off_out, &is_dst) == 0);
    assert(utc_out == tzrule_civil_to_epoch(2026, 11, 1, 5, 30, 0));
    assert(off_out == -4 * 3600 && is_dst);

    assert(tzrule_local_to_utc(&r, fold_local, 0, &utc_out, &off_out, &is_dst) == 0);
    assert(utc_out == tzrule_civil_to_epoch(2026, 11, 1, 6, 30, 0));
    assert(off_out == -5 * 3600 && !is_dst);

    /* Spring missing hour (2026-03-08 02:30:00): -1 shifts forward into 07:30 UTC (03:30 EDT). */
    const int64_t gap_local = tzrule_civil_to_epoch(2026, 3, 8, 2, 30, 0);
    assert(tzrule_local_to_utc(&r, gap_local, -1, &utc_out, &off_out, &is_dst) == 0);
    assert(utc_out == tzrule_civil_to_epoch(2026, 3, 8, 7, 30, 0));
    assert(off_out == -4 * 3600 && is_dst);

    /* Central Europe (M3.5.0 = last Sunday of March, M10.5.0/3 = last Sunday of Oct at 03:00). */
    assert(tzrule_parse("CET-1CEST,M3.5.0,M10.5.0/3", &r) == 0);
    assert(r.std_offset_sec == 3600 && r.dst_offset_sec == 7200);
    const int64_t cet_spring = tzrule_civil_to_epoch(2026, 3, 29, 1, 0, 0);
    assert(tzrule_offset_at(&r, cet_spring - 1, &is_dst, &abbr) == 3600 && !is_dst);
    assert(tzrule_offset_at(&r, cet_spring, &is_dst, &abbr) == 7200 && is_dst);
    const int64_t cet_autumn = tzrule_civil_to_epoch(2026, 10, 25, 1, 0, 0);
    assert(tzrule_offset_at(&r, cet_autumn - 1, &is_dst, &abbr) == 7200 && is_dst);
    assert(tzrule_offset_at(&r, cet_autumn, &is_dst, &abbr) == 3600 && !is_dst);
}

static void test_southern_dst(void) {
    struct tzrule r;
    bool is_dst = false;
    const char* abbr = NULL;

    /* Australia Eastern: DST Oct 1st Sun 02:00 AEST -> Apr 1st Sun 03:00 AEDT. */
    assert(tzrule_parse("AEST-10AEDT,M10.1.0,M4.1.0/3", &r) == 0);
    assert(r.has_dst);
    assert(r.std_offset_sec == 10 * 3600);
    assert(r.dst_offset_sec == 11 * 3600);

    /* January is in DST (+11). */
    assert(tzrule_offset_at(&r, tzrule_civil_to_epoch(2026, 1, 15, 0, 0, 0), &is_dst, &abbr) == 11 * 3600);
    assert(is_dst && strcmp(abbr, "AEDT") == 0);

    /* 2026-04-05 03:00 AEDT == 2026-04-04 16:00 UTC. */
    const int64_t apr_end = tzrule_civil_to_epoch(2026, 4, 4, 16, 0, 0);
    assert(tzrule_offset_at(&r, apr_end - 1, &is_dst, &abbr) == 11 * 3600 && is_dst);
    assert(tzrule_offset_at(&r, apr_end, &is_dst, &abbr) == 10 * 3600 && !is_dst);

    /* July is in STD (+10). */
    assert(tzrule_offset_at(&r, tzrule_civil_to_epoch(2026, 7, 15, 0, 0, 0), &is_dst, &abbr) == 10 * 3600);
    assert(!is_dst && strcmp(abbr, "AEST") == 0);

    /* 2026-10-04 02:00 AEST == 2026-10-03 16:00 UTC. */
    const int64_t oct_start = tzrule_civil_to_epoch(2026, 10, 3, 16, 0, 0);
    assert(tzrule_offset_at(&r, oct_start - 1, &is_dst, &abbr) == 10 * 3600 && !is_dst);
    assert(tzrule_offset_at(&r, oct_start, &is_dst, &abbr) == 11 * 3600 && is_dst);

    /* Southern autumn fold (2026-04-05 02:30:00): -1 picks earlier instant (AEDT, 15:30 UTC). */
    const int64_t au_fold = tzrule_civil_to_epoch(2026, 4, 5, 2, 30, 0);
    int64_t utc_out = 0;
    assert(tzrule_local_to_utc(&r, au_fold, -1, &utc_out, NULL, &is_dst) == 0);
    assert(utc_out == tzrule_civil_to_epoch(2026, 4, 4, 15, 30, 0) && is_dst);
    assert(tzrule_local_to_utc(&r, au_fold, 0, &utc_out, NULL, &is_dst) == 0);
    assert(utc_out == tzrule_civil_to_epoch(2026, 4, 4, 16, 30, 0) && !is_dst);
}

static void test_julian_rules(void) {
    struct tzrule r;
    bool is_dst = false;

    /* J60 is always March 1 (skipping Feb 29 in leap years). */
    assert(tzrule_parse("FOO0BAR-1,J60/0,J300/0", &r) == 0);
    assert(tzrule_offset_at(&r, tzrule_civil_to_epoch(2024, 2, 29, 12, 0, 0), &is_dst, NULL) == 0);
    assert(!is_dst);
    assert(tzrule_offset_at(&r, tzrule_civil_to_epoch(2024, 3, 1, 0, 0, 0), &is_dst, NULL) == 3600);
    assert(is_dst);

    /* Zero-based 59 is Feb 29 in leap year 2024, March 1 in non-leap year 2025. */
    assert(tzrule_parse("FOO0BAR-1,59/0,300/0", &r) == 0);
    assert(tzrule_offset_at(&r, tzrule_civil_to_epoch(2024, 2, 29, 0, 0, 0), &is_dst, NULL) == 3600);
    assert(is_dst);
    assert(tzrule_offset_at(&r, tzrule_civil_to_epoch(2025, 2, 28, 23, 59, 59), &is_dst, NULL) == 0);
    assert(!is_dst);
    assert(tzrule_offset_at(&r, tzrule_civil_to_epoch(2025, 3, 1, 0, 0, 0), &is_dst, NULL) == 3600);
    assert(is_dst);
}

static void test_local_datetime(void) {
    struct tzrule r;
    int64_t local = 0;
    int64_t utc = 0;
    assert(tzrule_parse_local_datetime("2026-03-08 03:30:00", &local) == 0);
    assert(local == tzrule_civil_to_epoch(2026, 3, 8, 3, 30, 0));
    assert(tzrule_parse_local_datetime("2024-02-29T23:59", &local) == 0);
    assert(local == tzrule_civil_to_epoch(2024, 2, 29, 23, 59, 0));
    assert(tzrule_parse_local_datetime("2026-02-29 00:00:00", &local) == -TZRULE_EINVAL);
    assert(tzrule_parse_local_datetime("2026-13-01 00:00:00", &local) == -TZRULE_EINVAL);
    assert(tzrule_parse_local_datetime("2026-04-31 00:00:00", &local) == -TZRULE_EINVAL);
    assert(tzrule_parse_local_datetime("2026-01-01 24:00:00", &local) == -TZRULE_EINVAL);
    assert(tzrule_parse_local_datetime("2026-01-01 10:00:00 ", &local) == -TZRULE_EINVAL);
    assert(tzrule_parse_local_datetime("1969-12-31 23:59:59", &local) == -TZRULE_EINVAL);
    assert(tzrule_parse_local_datetime("2026-1-01 10:00", &local) == -TZRULE_EINVAL);
    assert(tzrule_parse_local_datetime("", &local) == -TZRULE_EINVAL);
    /* What the Date and Time dialog does with it: 03:30 EDT is 07:30 UTC. */
    assert(tzrule_parse("EST5EDT,M3.2.0,M11.1.0", &r) == 0);
    assert(tzrule_parse_local_datetime("2026-03-08 03:30:00", &local) == 0);
    assert(tzrule_local_to_utc(&r, local, -1, &utc, NULL, NULL) == 0);
    assert(utc == 1772955000);
}

int main(void) {
    test_valid_fixed_offsets();
    test_invalid_rejected();
    test_conversions_and_civil();
    test_northern_dst();
    test_southern_dst();
    test_julian_rules();
    test_local_datetime();
    printf("tzrule-test: ok\n");
    return 0;
}
