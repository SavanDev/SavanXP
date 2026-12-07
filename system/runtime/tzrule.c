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

static bool is_leap_year(int32_t year) {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

static uint32_t days_in_month(int32_t year, uint32_t month) {
    static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2u && is_leap_year(year)) {
        return 29u;
    }
    return days[month - 1u];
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

static int parse_uint(const char** cursor, int max_digits, int min_val, int max_val, int* out) {
    const char* p = *cursor;
    if (!is_ascii_digit(*p)) {
        return -TZRULE_EINVAL;
    }
    int val = 0;
    int digits = 0;
    while (is_ascii_digit(*p) && digits < max_digits) {
        val = val * 10 + (*p - '0');
        p++;
        digits++;
    }
    if (is_ascii_digit(*p) || val < min_val || val > max_val) {
        return -TZRULE_EINVAL;
    }
    *cursor = p;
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

static int parse_trans_time(const char** cursor, int32_t* time_sec_out) {
    const char* p = *cursor;
    if (*p != '/') {
        *time_sec_out = 7200; /* 02:00:00 default */
        return 0;
    }
    p++;

    int sign = 1;
    if (*p == '+') {
        p++;
    } else if (*p == '-') {
        sign = -1;
        p++;
    }

    int hours = 0;
    if (parse_uint(&p, 3, 0, 167, &hours) != 0) {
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

    *time_sec_out = sign * ((int32_t)hours * 3600 + (int32_t)minutes * 60 + (int32_t)seconds);
    *cursor = p;
    return 0;
}

static int parse_transition(const char** cursor, struct tzrule_transition* out) {
    const char* p = *cursor;
    if (*p == 'M') {
        p++;
        int month = 0;
        int week = 0;
        int weekday = 0;
        if (parse_uint(&p, 2, 1, 12, &month) != 0 || *p != '.') {
            return -TZRULE_EINVAL;
        }
        p++;
        if (parse_uint(&p, 1, 1, 5, &week) != 0 || *p != '.') {
            return -TZRULE_EINVAL;
        }
        p++;
        if (parse_uint(&p, 1, 0, 6, &weekday) != 0) {
            return -TZRULE_EINVAL;
        }
        out->kind = TZRULE_TRANS_MWD;
        out->month = (uint8_t)month;
        out->week = (uint8_t)week;
        out->weekday = (uint8_t)weekday;
        out->day = 0;
    } else if (*p == 'J') {
        p++;
        int day = 0;
        if (parse_uint(&p, 3, 1, 365, &day) != 0) {
            return -TZRULE_EINVAL;
        }
        out->kind = TZRULE_TRANS_J1;
        out->day = (uint16_t)day;
    } else if (is_ascii_digit(*p)) {
        int day = 0;
        if (parse_uint(&p, 3, 0, 365, &day) != 0) {
            return -TZRULE_EINVAL;
        }
        out->kind = TZRULE_TRANS_J0;
        out->day = (uint16_t)day;
    } else {
        return -TZRULE_EINVAL;
    }

    if (parse_trans_time(&p, &out->time_sec) != 0) {
        return -TZRULE_EINVAL;
    }
    *cursor = p;
    return 0;
}

int64_t tzrule_transition_utc(int32_t year, const struct tzrule_transition* tr,
                              int32_t active_offset_sec) {
    int64_t day_epoch = 0;
    if (tr->kind == TZRULE_TRANS_MWD) {
        const int64_t first_days = tzrule_days_from_civil(year, tr->month, 1u);
        uint32_t first_wday = 0;
        tzrule_civil_from_days(first_days, NULL, NULL, NULL, &first_wday);
        const uint32_t delta = ((uint32_t)tr->weekday + 7u - first_wday) % 7u;
        uint32_t day = 1u + delta + (uint32_t)(tr->week - 1u) * 7u;
        const uint32_t dim = days_in_month(year, tr->month);
        if (day > dim) {
            day -= 7u;
        }
        day_epoch = tzrule_civil_to_epoch(year, tr->month, day, 0u, 0u, 0u);
    } else if (tr->kind == TZRULE_TRANS_J1) {
        uint32_t zero_based = (uint32_t)(tr->day - 1u);
        if (is_leap_year(year) && tr->day >= 60u) {
            zero_based += 1u;
        }
        day_epoch = tzrule_civil_to_epoch(year, 1u, 1u, 0u, 0u, 0u) +
                    (int64_t)zero_based * 86400;
    } else {
        day_epoch = tzrule_civil_to_epoch(year, 1u, 1u, 0u, 0u, 0u) +
                    (int64_t)tr->day * 86400;
    }
    return day_epoch + (int64_t)tr->time_sec - (int64_t)active_offset_sec;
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

    if (*p != '\0') {
        if (parse_abbr(&p, parsed.dst_abbr, sizeof(parsed.dst_abbr)) != 0) {
            return -TZRULE_EINVAL;
        }
        if (*p == ',') {
            parsed.dst_offset_sec = parsed.std_offset_sec + 3600;
        } else if (parse_offset(&p, &parsed.dst_offset_sec) != 0) {
            return -TZRULE_EINVAL;
        }
        if (*p != ',') {
            return -TZRULE_EINVAL;
        }
        p++;
        if (parse_transition(&p, &parsed.dst_start) != 0 || *p != ',') {
            return -TZRULE_EINVAL;
        }
        p++;
        if (parse_transition(&p, &parsed.dst_end) != 0 || *p != '\0') {
            return -TZRULE_EINVAL;
        }
        parsed.has_dst = true;
    }

    *out = parsed;
    return 0;
}

int32_t tzrule_offset_at(const struct tzrule* rule, int64_t utc_sec,
                         bool* is_dst_out, const char** abbr_out) {
    if (rule == NULL) {
        if (is_dst_out != NULL) {
            *is_dst_out = false;
        }
        if (abbr_out != NULL) {
            *abbr_out = "UTC";
        }
        return 0;
    }

    if (!rule->has_dst) {
        if (is_dst_out != NULL) {
            *is_dst_out = false;
        }
        if (abbr_out != NULL) {
            *abbr_out = rule->std_abbr;
        }
        return rule->std_offset_sec;
    }

    int32_t y = 1970;
    tzrule_epoch_to_civil(utc_sec, &y, NULL, NULL, NULL, NULL, NULL, NULL);

    const bool southern =
        tzrule_transition_utc(y, &rule->dst_start, rule->std_offset_sec) >
        tzrule_transition_utc(y, &rule->dst_end, rule->dst_offset_sec);

    bool in_dst = false;
    for (int32_t k = y - 1; k <= y + 1; ++k) {
        const int64_t s = tzrule_transition_utc(k, &rule->dst_start, rule->std_offset_sec);
        const int64_t e = tzrule_transition_utc(southern ? k + 1 : k, &rule->dst_end, rule->dst_offset_sec);
        if (utc_sec >= s && utc_sec < e) {
            in_dst = true;
            break;
        }
    }

    if (is_dst_out != NULL) {
        *is_dst_out = in_dst;
    }
    if (abbr_out != NULL) {
        *abbr_out = in_dst ? rule->dst_abbr : rule->std_abbr;
    }
    return in_dst ? rule->dst_offset_sec : rule->std_offset_sec;
}

int tzrule_local_to_utc(const struct tzrule* rule, int64_t local_naive_sec,
                        int is_dst_hint, int64_t* utc_sec_out,
                        int32_t* offset_out, bool* is_dst_out) {
    if (rule == NULL || utc_sec_out == NULL) {
        return -TZRULE_EINVAL;
    }
    if (!rule->has_dst) {
        *utc_sec_out = local_naive_sec - (int64_t)rule->std_offset_sec;
        if (offset_out != NULL) {
            *offset_out = rule->std_offset_sec;
        }
        if (is_dst_out != NULL) {
            *is_dst_out = false;
        }
        return 0;
    }

    const int64_t cand_std = local_naive_sec - (int64_t)rule->std_offset_sec;
    const int64_t cand_dst = local_naive_sec - (int64_t)rule->dst_offset_sec;

    bool std_is_dst = false;
    bool dst_is_dst = false;
    (void)tzrule_offset_at(rule, cand_std, &std_is_dst, NULL);
    (void)tzrule_offset_at(rule, cand_dst, &dst_is_dst, NULL);

    const bool std_valid = !std_is_dst;
    const bool dst_valid = dst_is_dst;

    int64_t chosen = cand_std;
    if (std_valid && !dst_valid) {
        chosen = cand_std;
    } else if (dst_valid && !std_valid) {
        chosen = cand_dst;
    } else if (std_valid && dst_valid) {
        /* Repeated autumn hour (fold): -1 picks the earlier instant, like glibc. */
        if (is_dst_hint > 0) {
            chosen = cand_dst;
        } else if (is_dst_hint == 0) {
            chosen = cand_std;
        } else {
            chosen = cand_dst < cand_std ? cand_dst : cand_std;
        }
    } else {
        /* Missing spring hour (gap): shift forward into the valid side. */
        chosen = (is_dst_hint > 0) ? cand_dst : cand_std;
    }

    bool final_is_dst = false;
    const int32_t final_offset = tzrule_offset_at(rule, chosen, &final_is_dst, NULL);
    *utc_sec_out = chosen;
    if (offset_out != NULL) {
        *offset_out = final_offset;
    }
    if (is_dst_out != NULL) {
        *is_dst_out = final_is_dst;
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

int tzrule_parse_local_datetime(const char* text, int64_t* local_naive_out) {
    const char* p = text;
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    if (text == NULL || local_naive_out == NULL) {
        return -TZRULE_EINVAL;
    }
    if (parse_uint(&p, 4, 1970, 9999, &year) != 0 || *p++ != '-' ||
        parse_two_digits_exact(&p, 12, &month) != 0 || month < 1 || *p++ != '-' ||
        parse_two_digits_exact(&p, 31, &day) != 0 || day < 1 ||
        (*p != ' ' && *p != 'T')) {
        return -TZRULE_EINVAL;
    }
    p++;
    if (parse_two_digits_exact(&p, 23, &hour) != 0 || *p++ != ':' ||
        parse_two_digits_exact(&p, 59, &minute) != 0) {
        return -TZRULE_EINVAL;
    }
    if (*p == ':') {
        p++;
        if (parse_two_digits_exact(&p, 59, &second) != 0) {
            return -TZRULE_EINVAL;
        }
    }
    if (*p != '\0' || (uint32_t)day > days_in_month(year, (uint32_t)month)) {
        return -TZRULE_EINVAL;
    }
    *local_naive_out = tzrule_civil_to_epoch(year, (uint32_t)month, (uint32_t)day,
                                             (uint32_t)hour, (uint32_t)minute, (uint32_t)second);
    return 0;
}
