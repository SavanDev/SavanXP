#include "shared/tzrule.h"

#include <stddef.h>

static bool is_ascii_alpha(char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

static bool is_ascii_digit(char ch) {
    return ch >= '0' && ch <= '9';
}

static bool is_quoted_abbr_char(char ch) {
    return is_ascii_alpha(ch) || is_ascii_digit(ch) || ch == '+' || ch == '-';
}

static int parse_two_digits_exact(const char** cursor, int max_value, int* out) {
    const char* p = *cursor;
    if (!is_ascii_digit(p[0]) || !is_ascii_digit(p[1])) {
        return -TZRULE_EINVAL;
    }
    int val = (p[0] - '0') * 10 + (p[1] - '0');
    if (val > max_value) {
        return -TZRULE_EINVAL;
    }
    *cursor = p + 2;
    *out = val;
    return 0;
}

static int parse_abbr(const char** cursor, char* abbr_out, size_t abbr_cap) {
    const char* p = *cursor;
    size_t len = 0;

    if (*p == '<') {
        p++;
        while (*p != '\0' && *p != '>') {
            if (!is_quoted_abbr_char(*p) || len + 1u >= abbr_cap) {
                return -TZRULE_EINVAL;
            }
            abbr_out[len++] = *p++;
        }
        if (*p != '>' || len < 3u) {
            return -TZRULE_EINVAL;
        }
        p++;
    } else {
        while (is_ascii_alpha(*p)) {
            if (len + 1u >= abbr_cap) {
                return -TZRULE_EINVAL;
            }
            abbr_out[len++] = *p++;
        }
        if (len < 3u) {
            return -TZRULE_EINVAL;
        }
    }

    abbr_out[len] = '\0';
    *cursor = p;
    return 0;
}

static int parse_offset(const char** cursor, int32_t* east_offset_sec_out) {
    const char* p = *cursor;
    int sign = -1; /* POSIX TZ offsets are west-positive. */

    if (*p == '+') {
        sign = -1;
        p++;
    } else if (*p == '-') {
        sign = 1;
        p++;
    }

    if (!is_ascii_digit(*p)) {
        return -TZRULE_EINVAL;
    }

    int hours = *p - '0';
    p++;
    if (is_ascii_digit(*p)) {
        hours = hours * 10 + (*p - '0');
        p++;
    }
    if (hours > 24) {
        return -TZRULE_EINVAL;
    }

    int minutes = 0;
    int seconds = 0;
    if (*p == ':') {
        p++;
        if (parse_two_digits_exact(&p, 59, &minutes) != 0) {
            return -TZRULE_EINVAL;
        }
        if (*p == ':') {
            p++;
            if (parse_two_digits_exact(&p, 59, &seconds) != 0) {
                return -TZRULE_EINVAL;
            }
        }
    }

    if (hours == 24 && (minutes != 0 || seconds != 0)) {
        return -TZRULE_EINVAL;
    }

    int32_t mag = (int32_t)hours * 3600 + (int32_t)minutes * 60 + (int32_t)seconds;
    *east_offset_sec_out = mag == 0 ? 0 : sign * mag;
    *cursor = p;
    return 0;
}

int tzrule_parse(const char* tz, struct tzrule* out) {
    if (tz == NULL || out == NULL) {
        return -TZRULE_EINVAL;
    }

    size_t len = 0;
    while (tz[len] != '\0') {
        len++;
        if (len >= TZRULE_TZ_MAX) {
            return -TZRULE_EINVAL;
        }
    }
    if (len == 0) {
        return -TZRULE_EINVAL;
    }

    struct tzrule parsed;
    for (size_t i = 0; i < sizeof(parsed); ++i) {
        ((unsigned char*)&parsed)[i] = 0;
    }

    const char* p = tz;
    if (parse_abbr(&p, parsed.std_abbr, sizeof(parsed.std_abbr)) != 0) {
        return -TZRULE_EINVAL;
    }
    if (parse_offset(&p, &parsed.std_offset_sec) != 0) {
        return -TZRULE_EINVAL;
    }

    /* Phase T1 accepts fixed-offset zones only; any DST suffix or trailing
     * characters are rejected with -EINVAL. */
    if (*p != '\0') {
        return -TZRULE_EINVAL;
    }

    *out = parsed;
    return 0;
}

int32_t tzrule_offset_at(const struct tzrule* rule, int64_t utc_sec,
                         bool* is_dst_out, const char** abbr_out) {
    (void)utc_sec;
    if (rule == NULL) {
        if (is_dst_out != NULL) {
            *is_dst_out = false;
        }
        if (abbr_out != NULL) {
            *abbr_out = "UTC";
        }
        return 0;
    }
    if (is_dst_out != NULL) {
        *is_dst_out = false;
    }
    if (abbr_out != NULL) {
        *abbr_out = rule->std_abbr;
    }
    return rule->std_offset_sec;
}

int tzrule_local_to_utc(const struct tzrule* rule, int64_t local_naive_sec,
                        int is_dst_hint, int64_t* utc_sec_out,
                        int32_t* offset_out, bool* is_dst_out) {
    (void)is_dst_hint;
    if (rule == NULL || utc_sec_out == NULL) {
        return -TZRULE_EINVAL;
    }
    *utc_sec_out = local_naive_sec - (int64_t)rule->std_offset_sec;
    if (offset_out != NULL) {
        *offset_out = rule->std_offset_sec;
    }
    if (is_dst_out != NULL) {
        *is_dst_out = false;
    }
    return 0;
}

int64_t tzrule_days_from_civil(int32_t year, uint32_t month, uint32_t day) {
    int64_t y = (int64_t)year - (month <= 2u ? 1 : 0);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    uint32_t yoe = (uint32_t)(y - era * 400);
    uint32_t adj_m = month > 2u ? month - 3u : month + 9u;
    uint32_t doy = (153u * adj_m + 2u) / 5u + day - 1u;
    uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

void tzrule_civil_from_days(int64_t days, int32_t* year_out, uint32_t* month_out,
                            uint32_t* day_out, uint32_t* weekday_out) {
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097);
    uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = (int64_t)yoe + era * 400;
    uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    uint32_t mp = (5u * doy + 2u) / 153u;
    uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
    uint32_t m = mp < 10u ? mp + 3u : mp - 9u;
    y += (m <= 2u ? 1 : 0);

    if (year_out != NULL) {
        *year_out = (int32_t)y;
    }
    if (month_out != NULL) {
        *month_out = m;
    }
    if (day_out != NULL) {
        *day_out = d;
    }
    if (weekday_out != NULL) {
        int64_t dow = (days + 4) % 7;
        if (dow < 0) {
            dow += 7;
        }
        *weekday_out = (uint32_t)dow;
    }
}

int64_t tzrule_civil_to_epoch(int32_t year, uint32_t month, uint32_t day,
                              uint32_t hour, uint32_t minute, uint32_t second) {
    int64_t days = tzrule_days_from_civil(year, month, day);
    return days * 86400 + (int64_t)hour * 3600 + (int64_t)minute * 60 + (int64_t)second;
}

void tzrule_epoch_to_civil(int64_t epoch_sec, int32_t* year_out,
                           uint32_t* month_out, uint32_t* day_out,
                           uint32_t* hour_out, uint32_t* minute_out,
                           uint32_t* second_out, uint32_t* weekday_out) {
    int64_t days = epoch_sec / 86400;
    int64_t rem = epoch_sec % 86400;
    if (rem < 0) {
        rem += 86400;
        days -= 1;
    }

    tzrule_civil_from_days(days, year_out, month_out, day_out, weekday_out);

    if (hour_out != NULL) {
        *hour_out = (uint32_t)(rem / 3600);
    }
    if (minute_out != NULL) {
        *minute_out = (uint32_t)((rem % 3600) / 60);
    }
    if (second_out != NULL) {
        *second_out = (uint32_t)(rem % 60);
    }
}
