/*
 * locale.c -- kernel32's locale: one, English (United States), LCID 0x0409,
 * the language the rest of SavanXP speaks.
 *
 * SavanXP has no regional setting yet, so every locale query answers with
 * the locale of the English Windows XP the fixtures are checked on, and its
 * values are that Windows' own (the table below is what GetLocaleInfoW
 * answered there, locale.exe's output). Dates and times are formatted from the same
 * pictures with the same rules; CompareStringW sorts as that locale does,
 * by letters, then accents, then case, with the hyphen and the apostrophe
 * weighed last in a word sort. See docs/userland/WIN32.md, "The locale".
 *
 * win.ini is not there: GetProfile* answer every name with its default.
 */
#define SXW_BUILDING_KERNEL32
#include <windows.h>

#include "sxw_abi.h"
#include "codepage.h"

typedef unsigned int u32;
typedef unsigned char u8;

__declspec(dllimport) u32 WINAPI SxwService(u32 service, const u32 *arguments);

#define LOCALE_ENGLISH_US 0x0409u
#define LOCALE_SYSTEM_DEFAULT 0x0800u
#define LOCALE_USER_DEFAULT 0x0400u
#define LOCALE_NOUSEROVERRIDE 0x80000000u
#define LOCALE_USE_CP_ACP 0x40000000u
#define LOCALE_RETURN_NUMBER 0x20000000u
#define ERROR_INVALID_FLAGS 1004u

#define DATE_SHORTDATE 0x1u
#define DATE_LONGDATE 0x2u
#define DATE_YEARMONTH 0x8u
#define TIME_NOMINUTESORSECONDS 0x1u
#define TIME_NOSECONDS 0x2u
#define TIME_NOTIMEMARKER 0x4u
#define TIME_FORCE24HOURFORMAT 0x8u

#define NORM_IGNORECASE 0x1u
#define NORM_IGNORENONSPACE 0x2u
#define NORM_IGNORESYMBOLS 0x4u
#define NORM_IGNOREKANATYPE 0x10000u
#define NORM_IGNOREWIDTH 0x20000u
#define SORT_STRINGSORT 0x1000u

#define CSTR_LESS_THAN 1
#define CSTR_EQUAL 2
#define CSTR_GREATER_THAN 3

LCID WINAPI GetUserDefaultLCID(void) {
    return LOCALE_ENGLISH_US;
}

LCID WINAPI GetSystemDefaultLCID(void) {
    return LOCALE_ENGLISH_US;
}

LCID WINAPI GetThreadLocale(void) {
    return LOCALE_ENGLISH_US;
}

static int known_locale(LCID locale) {
    return locale == LOCALE_ENGLISH_US || locale == LOCALE_USER_DEFAULT || locale == LOCALE_SYSTEM_DEFAULT ||
           locale == 0;
}

static u32 wide_length(const WCHAR *s) {
    u32 n = 0;
    while (s[n] != 0) {
        ++n;
    }
    return n;
}

/* ---- GetLocaleInfoW ------------------------------------------------------------ */

#define LOCALE_SSHORTDATE 0x001fu
#define LOCALE_SLONGDATE 0x0020u
#define LOCALE_S1159 0x0028u
#define LOCALE_S2359 0x0029u
#define LOCALE_SDAYNAME1 0x002au
#define LOCALE_SABBREVDAYNAME1 0x0031u
#define LOCALE_SMONTHNAME1 0x0038u
#define LOCALE_SABBREVMONTHNAME1 0x0044u
#define LOCALE_STIMEFORMAT 0x1003u
#define LOCALE_SYEARMONTH 0x1006u

static const struct {
    u32 type;
    const WCHAR *value;
} k_values[] = {
    {0x0001u, L"0409"},
    {0x0002u, L"English (United States)"},
    {0x0003u, L"ENU"},
    {0x0004u, L"English"},
    {0x0005u, L"1"},
    {0x0006u, L"United States"},
    {0x0007u, L"USA"},
    {0x0008u, L"United States"},
    {0x0009u, L"0409"},
    {0x000au, L"1"},
    {0x000bu, L"437"},
    {0x000cu, L","},
    {0x000du, L"1"},
    {0x000eu, L"."},
    {0x000fu, L","},
    {0x0010u, L"3;0"},
    {0x0011u, L"2"},
    {0x0012u, L"1"},
    {0x0013u, L"0123456789"},
    {0x0014u, L"$"},
    {0x0015u, L"USD"},
    {0x0016u, L"."},
    {0x0017u, L","},
    {0x0018u, L"3;0"},
    {0x0019u, L"2"},
    {0x001au, L"2"},
    {0x001bu, L"0"},
    {0x001cu, L"0"},
    {0x001du, L"/"},
    {0x001eu, L":"},
    {0x001fu, L"M/d/yyyy"},
    {0x0020u, L"dddd, MMMM dd, yyyy"},
    {0x0021u, L"0"},
    {0x0022u, L"0"},
    {0x0023u, L"0"},
    {0x0024u, L"1"},
    {0x0025u, L"0"},
    {0x0026u, L"0"},
    {0x0027u, L"0"},
    {0x0028u, L"AM"},
    {0x0029u, L"PM"},
    {0x002au, L"Monday"},
    {0x002bu, L"Tuesday"},
    {0x002cu, L"Wednesday"},
    {0x002du, L"Thursday"},
    {0x002eu, L"Friday"},
    {0x002fu, L"Saturday"},
    {0x0030u, L"Sunday"},
    {0x0031u, L"Mon"},
    {0x0032u, L"Tue"},
    {0x0033u, L"Wed"},
    {0x0034u, L"Thu"},
    {0x0035u, L"Fri"},
    {0x0036u, L"Sat"},
    {0x0037u, L"Sun"},
    {0x0038u, L"January"},
    {0x0039u, L"February"},
    {0x003au, L"March"},
    {0x003bu, L"April"},
    {0x003cu, L"May"},
    {0x003du, L"June"},
    {0x003eu, L"July"},
    {0x003fu, L"August"},
    {0x0040u, L"September"},
    {0x0041u, L"October"},
    {0x0042u, L"November"},
    {0x0043u, L"December"},
    {0x0044u, L"Jan"},
    {0x0045u, L"Feb"},
    {0x0046u, L"Mar"},
    {0x0047u, L"Apr"},
    {0x0048u, L"May"},
    {0x0049u, L"Jun"},
    {0x004au, L"Jul"},
    {0x004bu, L"Aug"},
    {0x004cu, L"Sep"},
    {0x004du, L"Oct"},
    {0x004eu, L"Nov"},
    {0x004fu, L"Dec"},
    {0x0050u, L""},
    {0x0051u, L"-"},
    {0x0052u, L"3"},
    {0x0053u, L"0"},
    {0x0054u, L"1"},
    {0x0055u, L"0"},
    {0x0056u, L"1"},
    {0x0057u, L"0"},
    {0x0059u, L"en"},
    {0x005au, L"US"},
    {0x005bu, L"244"},
    {0x1001u, L"English"},
    {0x1002u, L"United States"},
    {0x1003u, L"h:mm:ss tt"},
    {0x1004u, L"1252"},
    {0x1005u, L"0"},
    {0x1006u, L"MMMM, yyyy"},
    {0x1007u, L"US Dollar"},
    {0x1008u, L"US Dollar"},
    {0x1009u, L"1"},
    {0x100au, L"1"},
    {0x100bu, L"0"},
    {0x100cu, L"6"},
    {0x100du, L"0"},
    {0x100eu, L""},
    {0x100fu, L""},
    {0x1010u, L"1"},
    {0x1011u, L"10000"},
    {0x1012u, L"037"},
    {0x1013u, L"Default"},
    {0x1014u, L"1"},
};

static const WCHAR *locale_value(u32 type) {
    for (u32 i = 0; i < sizeof k_values / sizeof k_values[0]; ++i) {
        if (k_values[i].type == type) {
            return k_values[i].value;
        }
    }
    return 0;
}

int WINAPI GetLocaleInfoW(LCID Locale, DWORD LCType, LPWSTR lpLCData, int cchData) {
    if (!known_locale(Locale)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    const u32 type = LCType & ~(LOCALE_NOUSEROVERRIDE | LOCALE_USE_CP_ACP | LOCALE_RETURN_NUMBER);
    const WCHAR *value = locale_value(type);
    if (value == 0 || cchData < 0) {
        SetLastError(ERROR_INVALID_FLAGS);
        return 0;
    }
    if ((LCType & LOCALE_RETURN_NUMBER) != 0u) {
        /* A number as a DWORD in two WCHARs: hex for the languages. */
        const u32 base = type == 0x0001u || type == 0x0009u ? 16u : 10u;
        u32 number = 0;
        if (value[0] == 0) {
            SetLastError(ERROR_INVALID_FLAGS);
            return 0;
        }
        for (const WCHAR *c = value; *c != 0; ++c) {
            const u32 digit = *c >= '0' && *c <= '9' ? (u32)(*c - '0') : *c >= 'a' && *c <= 'f' ? (u32)(*c - 'a' + 10) : 99u;
            if (digit >= base) {
                SetLastError(ERROR_INVALID_FLAGS);
                return 0;
            }
            number = number * base + digit;
        }
        if (cchData == 0) {
            return 2;
        }
        if (cchData < 2 || lpLCData == NULL) {
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return 0;
        }
        lpLCData[0] = (WCHAR)number;
        lpLCData[1] = (WCHAR)(number >> 16);
        return 2;
    }
    const int length = (int)wide_length(value);
    if (cchData == 0) {
        return length + 1;
    }
    if (cchData <= length || lpLCData == NULL) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    for (int i = 0; i <= length; ++i) {
        lpLCData[i] = value[i];
    }
    return length + 1;
}

/* ---- Dates and times ------------------------------------------------------------- */

typedef struct text_out {
    WCHAR *buffer; /* NULL to only count */
    int capacity;
    int length;    /* without the terminator */
} text_out;

static void put_char(text_out *out, WCHAR c) {
    if (out->buffer != NULL && out->length < out->capacity) {
        out->buffer[out->length] = c;
    }
    ++out->length;
}

static void put_text(text_out *out, const WCHAR *text) {
    while (*text != 0) {
        put_char(out, *text++);
    }
}

static void put_number(text_out *out, u32 value, u32 digits) {
    WCHAR buffer[12];
    u32 n = 0;
    do {
        buffer[n++] = (WCHAR)('0' + value % 10u);
        value /= 10u;
    } while (value != 0u);
    while (n < digits) {
        buffer[n++] = '0';
    }
    while (n > 0u) {
        put_char(out, buffer[--n]);
    }
}

/* The run of one letter at *at, its length, *at past it. */
static u32 run_of(const WCHAR **at) {
    const WCHAR c = **at;
    u32 n = 0;
    while (**at == c) {
        ++*at;
        ++n;
    }
    return n;
}

/* A quoted literal at *at (the opening quote), to out or dropped; '' in it
 * is one quote, and an unclosed one runs to the end. */
static void quoted(const WCHAR **at, text_out *out) {
    ++*at;
    for (;;) {
        if (**at == 0) {
            return;
        }
        if (**at == '\'') {
            if ((*at)[1] == '\'') {
                if (out != 0) {
                    put_char(out, '\'');
                }
                *at += 2;
                continue;
            }
            ++*at;
            return;
        }
        if (out != 0) {
            put_char(out, **at);
        }
        ++*at;
    }
}

static int leap(u32 year) {
    return (year % 4u == 0u && year % 100u != 0u) || year % 400u == 0u;
}

static u32 days_in_month(u32 year, u32 month) {
    static const u8 days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2u && leap(year) ? 29u : days[month - 1u];
}

/* 0 Sunday to 6 Saturday, from the date itself (Zeller's congruence). */
static u32 day_of_week(u32 year, u32 month, u32 day) {
    if (month < 3u) {
        month += 12u;
        --year;
    }
    const u32 k = year % 100u;
    const u32 j = year / 100u;
    const u32 h = (day + 13u * (month + 1u) / 5u + k + k / 4u + j / 4u + 5u * j) % 7u; /* 0 Saturday */
    return (h + 6u) % 7u;
}

static void format_date(const SYSTEMTIME *t, const WCHAR *picture, text_out *out) {
    const u32 dow = day_of_week(t->wYear, t->wMonth, t->wDay);
    const WCHAR *at = picture;
    while (*at != 0) {
        const WCHAR c = *at;
        if (c == '\'') {
            quoted(&at, out);
            continue;
        }
        if (c == 'd') {
            const u32 n = run_of(&at);
            if (n <= 2u) {
                put_number(out, t->wDay, n);
            } else {
                /* LOCALE_SDAYNAME1 is Monday. */
                const u32 index = (dow + 6u) % 7u;
                put_text(out, locale_value((n == 3u ? LOCALE_SABBREVDAYNAME1 : LOCALE_SDAYNAME1) + index));
            }
        } else if (c == 'M') {
            const u32 n = run_of(&at);
            if (n <= 2u) {
                put_number(out, t->wMonth, n);
            } else {
                put_text(out, locale_value((n == 3u ? LOCALE_SABBREVMONTHNAME1 : LOCALE_SMONTHNAME1) + t->wMonth - 1u));
            }
        } else if (c == 'y') {
            const u32 n = run_of(&at);
            if (n <= 2u) {
                put_number(out, t->wYear % 100u, n);
            } else {
                put_number(out, t->wYear, 1);
            }
        } else if (c == 'g') {
            (void)run_of(&at); /* the Gregorian calendar's era has no name here */
        } else {
            put_char(out, c);
            ++at;
        }
    }
}

/* Writes what out counted: the length with its terminator, or 0 with the
 * error when it does not fit. */
static int finish(text_out *out, WCHAR *buffer, int capacity) {
    if (capacity == 0) {
        return out->length + 1;
    }
    if (out->length + 1 > capacity) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    buffer[out->length] = 0;
    return out->length + 1;
}

int WINAPI GetDateFormatW(LCID Locale, DWORD dwFlags, const SYSTEMTIME *lpDate, LPCWSTR lpFormat, LPWSTR lpDateStr,
                          int cchDate) {
    if (!known_locale(Locale) || cchDate < 0 || (cchDate != 0 && lpDateStr == NULL)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    const u32 kind = dwFlags & ~LOCALE_NOUSEROVERRIDE;
    if ((lpFormat != NULL && kind != 0u) || (kind & ~(DATE_SHORTDATE | DATE_LONGDATE | DATE_YEARMONTH)) != 0u ||
        (kind & (kind - 1u)) != 0u) {
        SetLastError(ERROR_INVALID_FLAGS);
        return 0;
    }
    SYSTEMTIME now;
    if (lpDate == NULL) {
        GetLocalTime(&now);
        lpDate = &now;
    }
    if (lpDate->wYear < 1601u || lpDate->wYear > 30827u || lpDate->wMonth < 1u || lpDate->wMonth > 12u ||
        lpDate->wDay < 1u || lpDate->wDay > days_in_month(lpDate->wYear, lpDate->wMonth)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    const WCHAR *picture = lpFormat != NULL                ? lpFormat
                           : (kind & DATE_LONGDATE) != 0u  ? locale_value(LOCALE_SLONGDATE)
                           : (kind & DATE_YEARMONTH) != 0u ? locale_value(LOCALE_SYEARMONTH)
                                                           : locale_value(LOCALE_SSHORTDATE);
    text_out out = {lpDateStr, cchDate, 0};
    format_date(lpDate, picture, &out);
    return finish(&out, lpDateStr, cchDate);
}

/* A time picture's fields: h, H, m, s and t runs. A field the flags drop
 * takes with it the text between it and the field before. */
static void format_time(const SYSTEMTIME *t, const WCHAR *picture, u32 flags, text_out *out) {
    WCHAR pending[64];
    u32 pending_length = 0;
    int written_field = 0;
    const WCHAR *at = picture;
    while (*at != 0) {
        const WCHAR c = *at;
        if (c == '\'') {
            text_out literal = {pending + pending_length, (int)(sizeof pending / sizeof pending[0]) - (int)pending_length, 0};
            quoted(&at, &literal);
            pending_length += (u32)literal.length < sizeof pending / sizeof pending[0] - pending_length
                                  ? (u32)literal.length
                                  : sizeof pending / sizeof pending[0] - pending_length;
            continue;
        }
        if (c != 'h' && c != 'H' && c != 'm' && c != 's' && c != 't') {
            if (pending_length < sizeof pending / sizeof pending[0]) {
                pending[pending_length++] = c;
            }
            ++at;
            continue;
        }
        const u32 n = run_of(&at);
        const int dropped = ((c == 'm' || c == 's') && (flags & TIME_NOMINUTESORSECONDS) != 0u) ||
                            (c == 's' && (flags & TIME_NOSECONDS) != 0u) ||
                            (c == 't' && (flags & TIME_NOTIMEMARKER) != 0u);
        if (dropped) {
            pending_length = 0;
            continue;
        }
        for (u32 i = 0; i < pending_length; ++i) {
            put_char(out, pending[i]);
        }
        pending_length = 0;
        written_field = 1;
        WCHAR kind = c;
        if (kind == 'h' && (flags & TIME_FORCE24HOURFORMAT) != 0u) {
            kind = 'H';
        }
        switch (kind) {
        case 'h': {
            const u32 hour = t->wHour % 12u;
            put_number(out, hour == 0u ? 12u : hour, n >= 2u ? 2u : 1u);
            break;
        }
        case 'H':
            put_number(out, t->wHour, n >= 2u ? 2u : 1u);
            break;
        case 'm':
            put_number(out, t->wMinute, n >= 2u ? 2u : 1u);
            break;
        case 's':
            put_number(out, t->wSecond, n >= 2u ? 2u : 1u);
            break;
        default: {
            const WCHAR *marker = locale_value(t->wHour < 12u ? LOCALE_S1159 : LOCALE_S2359);
            if (n == 1u) {
                if (marker[0] != 0) {
                    put_char(out, marker[0]);
                }
            } else {
                put_text(out, marker);
            }
            break;
        }
        }
    }
    (void)written_field;
    for (u32 i = 0; i < pending_length; ++i) {
        put_char(out, pending[i]);
    }
}

int WINAPI GetTimeFormatW(LCID Locale, DWORD dwFlags, const SYSTEMTIME *lpTime, LPCWSTR lpFormat, LPWSTR lpTimeStr,
                          int cchTime) {
    if (!known_locale(Locale) || cchTime < 0 || (cchTime != 0 && lpTimeStr == NULL)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    const u32 flags = dwFlags & ~LOCALE_NOUSEROVERRIDE;
    if ((flags & ~(TIME_NOMINUTESORSECONDS | TIME_NOSECONDS | TIME_NOTIMEMARKER | TIME_FORCE24HOURFORMAT)) != 0u) {
        SetLastError(ERROR_INVALID_FLAGS);
        return 0;
    }
    SYSTEMTIME now;
    if (lpTime == NULL) {
        GetLocalTime(&now);
        lpTime = &now;
    }
    if (lpTime->wHour > 23u || lpTime->wMinute > 59u || lpTime->wSecond > 59u || lpTime->wMilliseconds > 999u) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    text_out out = {lpTimeStr, cchTime, 0};
    format_time(lpTime, lpFormat != NULL ? lpFormat : locale_value(LOCALE_STIMEFORMAT), flags, &out);
    return finish(&out, lpTimeStr, cchTime);
}

/* The pictures Windows XP lists for this locale, the default first. */
static const WCHAR *const k_short_dates[] = {L"M/d/yyyy", L"M/d/yy",     L"MM/dd/yy",  L"MM/dd/yyyy",
                                              L"yy/MM/dd", L"yyyy-MM-dd", L"dd-MMM-yy", 0};
static const WCHAR *const k_long_dates[] = {L"dddd, MMMM dd, yyyy", L"MMMM dd, yyyy", L"dddd, dd MMMM, yyyy",
                                             L"dd MMMM, yyyy", 0};
static const WCHAR *const k_year_months[] = {L"MMMM, yyyy", 0};
static const WCHAR *const k_times[] = {L"h:mm:ss tt", L"hh:mm:ss tt", L"H:mm:ss", L"HH:mm:ss", 0};

typedef BOOL(CALLBACK *enum_picture)(LPWSTR picture);

static BOOL enumerate(enum_picture callback, const WCHAR *const *list) {
    static WCHAR copy[64];
    for (u32 i = 0; list[i] != 0; ++i) {
        u32 n = 0;
        for (; list[i][n] != 0 && n + 1u < sizeof copy / sizeof copy[0]; ++n) {
            copy[n] = list[i][n];
        }
        copy[n] = 0;
        if (!callback(copy)) {
            break;
        }
    }
    return TRUE;
}

BOOL WINAPI EnumDateFormatsW(enum_picture lpDateFmtEnumProc, LCID Locale, DWORD dwFlags) {
    if (lpDateFmtEnumProc == NULL || !known_locale(Locale)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    switch (dwFlags & ~LOCALE_USE_CP_ACP) {
    case DATE_SHORTDATE: return enumerate(lpDateFmtEnumProc, k_short_dates);
    case DATE_LONGDATE: return enumerate(lpDateFmtEnumProc, k_long_dates);
    case DATE_YEARMONTH: return enumerate(lpDateFmtEnumProc, k_year_months);
    default:
        SetLastError(ERROR_INVALID_FLAGS);
        return FALSE;
    }
}

BOOL WINAPI EnumTimeFormatsW(enum_picture lpTimeFmtEnumProc, LCID Locale, DWORD dwFlags) {
    if (lpTimeFmtEnumProc == NULL || !known_locale(Locale)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if ((dwFlags & ~LOCALE_USE_CP_ACP) != 0u) {
        SetLastError(ERROR_INVALID_FLAGS);
        return FALSE;
    }
    return enumerate(lpTimeFmtEnumProc, k_times);
}

/* ---- CompareStringW ------------------------------------------------------------ */

/* One character's weights at each level. primary 0 means the character is
 * left out (a symbol under NORM_IGNORESYMBOLS); special marks the hyphen
 * and the apostrophe, which a word sort weighs only at the last level. */
typedef struct weight {
    u32 primary;
    u8 accent;
    u8 upper;
    u8 special;
} weight;

/* Latin-1's letters: the base letter and the accent, 0 for none. */
static const char k_base[] = "AAAAAAACEEEEIIIIDNOOOOO*OUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
static const u8 k_accent[64] = {2, 1, 3, 4, 5, 6, 9, 7, 2, 1, 3, 5, 2, 1, 3, 5, 8, 4, 2, 1, 3, 4, 5, 0,
                                8, 2, 1, 3, 5, 1, 0, 0, 2, 1, 3, 4, 5, 6, 9, 7, 2, 1, 3, 5, 2, 1, 3, 5,
                                8, 4, 2, 1, 3, 4, 5, 0, 8, 2, 1, 3, 5, 1, 0, 5};

/* The alphabet's order, a to z: ñ is n with a tilde, as English sorts it. */
static u32 letter_rank(u32 lower) {
    return lower - 'a';
}

static weight weigh(WCHAR c, u32 flags) {
    weight w = {0, 0, 0, 0};
    if (c == '-' || c == '\'' || c == 0xadu) {
        if ((flags & NORM_IGNORESYMBOLS) != 0u) {
            return w;
        }
        if ((flags & SORT_STRINGSORT) == 0u) {
            w.special = (u8)c;
            return w;
        }
        w.primary = 0x100u + c;
        return w;
    }
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        const u32 lower = c >= 'a' ? c : c + 0x20u;
        w.primary = 0x1000u + 4u * letter_rank(lower);
        w.upper = c < 'a';
        return w;
    }
    if (c >= 0xc0u && c <= 0xffu && c != 0xd7u && c != 0xf7u) {
        const char base = k_base[c - 0xc0u];
        if (c == 0xdfu) {
            w.primary = 0x1000u + 4u * letter_rank('s') + 1u;
        } else if (c == 0xdeu || c == 0xfeu) {
            w.primary = 0x1000u + 4u * 27u; /* thorn, after z */
        } else {
            const u32 lower = (u32)(base >= 'a' ? base : base + 0x20);
            w.primary = 0x1000u + 4u * letter_rank(lower);
        }
        w.accent = k_accent[c - 0xc0u];
        w.upper = c < 0xe0u;
        return w;
    }
    if (c >= '0' && c <= '9') {
        w.primary = 0x0800u + c;
        return w;
    }
    if (c < 0x80u || (c >= 0xa0u && c < 0xc0u) || c == 0xd7u || c == 0xf7u) {
        if ((flags & NORM_IGNORESYMBOLS) != 0u) {
            return w;
        }
        w.primary = 0x100u + c;
        return w;
    }
    w.primary = 0x2000u + c;
    return w;
}

#define COMPARE_MAX 4096u

typedef struct weights {
    weight items[COMPARE_MAX];
    u32 count;
    u32 special_at[COMPARE_MAX];
    WCHAR special[COMPARE_MAX];
    u32 special_count;
} weights;

static void weigh_all(const WCHAR *s, int length, u32 flags, weights *out) {
    out->count = 0;
    out->special_count = 0;
    for (int i = 0; (length < 0 ? s[i] != 0 : i < length) && out->count < COMPARE_MAX; ++i) {
        const weight w = weigh(s[i], flags);
        if (w.special != 0u) {
            out->special_at[out->special_count] = out->count;
            out->special[out->special_count++] = s[i];
        } else if (w.primary != 0u) {
            out->items[out->count++] = w;
        }
    }
}

static int order(u32 a, u32 b) {
    return a < b ? CSTR_LESS_THAN : a > b ? CSTR_GREATER_THAN : CSTR_EQUAL;
}

int WINAPI CompareStringW(LCID Locale, DWORD dwCmpFlags, LPCWSTR lpString1, int cchCount1, LPCWSTR lpString2,
                          int cchCount2) {
    static weights a;
    static weights b;
    if (lpString1 == NULL || lpString2 == NULL || !known_locale(Locale)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    if ((dwCmpFlags & ~(NORM_IGNORECASE | NORM_IGNORENONSPACE | NORM_IGNORESYMBOLS | NORM_IGNOREKANATYPE |
                        NORM_IGNOREWIDTH | SORT_STRINGSORT)) != 0u) {
        SetLastError(ERROR_INVALID_FLAGS);
        return 0;
    }
    weigh_all(lpString1, cchCount1, dwCmpFlags, &a);
    weigh_all(lpString2, cchCount2, dwCmpFlags, &b);
    const u32 n = a.count < b.count ? a.count : b.count;
    for (u32 i = 0; i < n; ++i) {
        if (a.items[i].primary != b.items[i].primary) {
            return order(a.items[i].primary, b.items[i].primary);
        }
    }
    if (a.count != b.count) {
        return order(a.count, b.count);
    }
    if ((dwCmpFlags & NORM_IGNORENONSPACE) == 0u) {
        for (u32 i = 0; i < n; ++i) {
            if (a.items[i].accent != b.items[i].accent) {
                return order(a.items[i].accent, b.items[i].accent);
            }
        }
    }
    if ((dwCmpFlags & NORM_IGNORECASE) == 0u) {
        for (u32 i = 0; i < n; ++i) {
            if (a.items[i].upper != b.items[i].upper) {
                return order(a.items[i].upper, b.items[i].upper);
            }
        }
    }
    const u32 m = a.special_count < b.special_count ? a.special_count : b.special_count;
    for (u32 i = 0; i < m; ++i) {
        if (a.special_at[i] != b.special_at[i]) {
            return order(b.special_at[i], a.special_at[i]);
        }
        if (a.special[i] != b.special[i]) {
            return order(a.special[i], b.special[i]);
        }
    }
    return order(a.special_count, b.special_count);
}

/* ---- win.ini ---------------------------------------------------------------------- */
/*
 * There is no win.ini: every section is empty, so each name answers with the
 * default it is given, the way Windows XP answers a name its win.ini lacks.
 */

UINT WINAPI GetProfileIntW(LPCWSTR lpAppName, LPCWSTR lpKeyName, int nDefault) {
    (void)lpAppName;
    (void)lpKeyName;
    return (UINT)nDefault;
}

UINT WINAPI GetProfileIntA(LPCSTR lpAppName, LPCSTR lpKeyName, int nDefault) {
    (void)lpAppName;
    (void)lpKeyName;
    return (UINT)nDefault;
}

/* The default, cut to the buffer; the count is the shorter of its length
 * and the buffer's, as Windows XP answered for a missing name. */
DWORD WINAPI GetProfileStringW(LPCWSTR lpAppName, LPCWSTR lpKeyName, LPCWSTR lpDefault, LPWSTR lpReturnedString,
                               DWORD nSize) {
    (void)lpAppName;
    if (lpReturnedString == NULL || nSize == 0u) {
        return 0;
    }
    if (lpKeyName == NULL || lpAppName == NULL) {
        /* The list of names: empty, with its two terminators. */
        lpReturnedString[0] = 0;
        if (nSize > 1u) {
            lpReturnedString[1] = 0;
        }
        return 0;
    }
    const WCHAR *value = lpDefault != NULL ? lpDefault : (const WCHAR *)L"";
    const DWORD length = wide_length(value);
    DWORD n = 0;
    while (n < length && n + 1u < nSize) {
        lpReturnedString[n] = value[n];
        ++n;
    }
    lpReturnedString[n] = 0;
    return length < nSize ? length : nSize;
}

/* An empty section: one terminator and 0, as Windows XP answers for a
 * section its win.ini lacks. */
DWORD WINAPI GetProfileSectionW(LPCWSTR lpAppName, LPWSTR lpReturnedString, DWORD nSize) {
    (void)lpAppName;
    if (lpReturnedString != NULL && nSize != 0u) {
        lpReturnedString[0] = 0;
    }
    return 0;
}

/* ---- Private profile (.ini) files ------------------------------------------------- */

__declspec(dllimport) void *WINAPI SxwHeapAllocate(u32 size, u32 zero);
__declspec(dllimport) int WINAPI SxwHeapFree(void *pointer);

static int ini_has_slash(LPCWSTR s) {
    for (; s != NULL && *s != 0; ++s) {
        if (*s == '\\' || *s == '/') {
            return 1;
        }
    }
    return 0;
}

static WCHAR ini_lower(WCHAR c) {
    return c >= 'A' && c <= 'Z' ? (WCHAR)(c + ('a' - 'A')) : c;
}

static int ini_equal(const WCHAR *a, u32 alen, const WCHAR *b) {
    u32 i = 0;
    while (i < alen && b[i] != 0) {
        if (ini_lower(a[i]) != ini_lower(b[i])) {
            return 0;
        }
        ++i;
    }
    return i == alen && b[i] == 0;
}

static int ini_is_space(WCHAR c) {
    return c == ' ' || c == '\t';
}

/* Copies a default value with trailing spaces trimmed, truncating at nSize - 1. */
static DWORD ini_copy_default(LPCWSTR lpDefault, LPWSTR out, DWORD nSize) {
    const WCHAR *value = lpDefault != NULL ? lpDefault : (const WCHAR *)L"";
    DWORD length = wide_length(value);
    while (length > 0u && value[length - 1u] == ' ') {
        --length;
    }
    DWORD limit = nSize - 1u;
    DWORD copied = length < limit ? length : limit;
    for (DWORD i = 0; i < copied; ++i) {
        out[i] = value[i];
    }
    out[copied] = 0;
    return copied;
}

static DWORD ini_copy_value(const WCHAR *value, u32 length, LPWSTR out, DWORD nSize) {
    DWORD limit = nSize - 1u;
    DWORD copied = length < limit ? length : limit;
    for (DWORD i = 0; i < copied; ++i) {
        out[i] = value[i];
    }
    out[copied] = 0;
    return copied;
}

/* Appends a NUL-terminated name into a double-NUL list bounded by nSize.
 * Returns 1 if it fit, 0 if truncated. */
static int ini_append_name(const WCHAR *name, u32 length, LPWSTR out, DWORD nSize, DWORD *pos) {
    if (nSize < 2u) {
        if (nSize == 1u) {
            out[0] = 0;
        }
        return 0;
    }
    DWORD max_chars = nSize - 2u;
    if (*pos + length > max_chars) {
        while (*pos < max_chars && length > 0u) {
            out[(*pos)++] = *name++;
            --length;
        }
        out[*pos] = 0;
        out[*pos + 1u] = 0;
        return 0;
    }
    for (u32 i = 0; i < length; ++i) {
        out[(*pos)++] = name[i];
    }
    out[*pos] = 0;
    ++*pos;
    return 1;
}

static int ini_resolve_path(LPCWSTR lpFileName, WCHAR *path_buf, u32 room, LPCWSTR *out_path) {
    if (lpFileName == NULL || lpFileName[0] == 0) {
        return 0;
    }
    if (ini_has_slash(lpFileName)) {
        *out_path = lpFileName;
        return 1;
    }
    static const WCHAR prefix[] = L"C:\\WINDOWS\\";
    u32 plen = 11u;
    u32 flen = wide_length(lpFileName);
    if (plen + flen >= room) {
        return 0;
    }
    for (u32 i = 0; i < plen; ++i) {
        path_buf[i] = prefix[i];
    }
    for (u32 i = 0; i <= flen; ++i) {
        path_buf[plen + i] = lpFileName[i];
    }
    *out_path = path_buf;
    return 1;
}

/* Loads an .ini file into a newly allocated UTF-16 buffer (length in units). */
static WCHAR *ini_load_file_ex(LPCWSTR lpFileName, u32 *out_len, int *out_utf16) {
    *out_len = 0;
    if (out_utf16 != 0) {
        *out_utf16 = 0;
    }
    WCHAR path_buf[520];
    LPCWSTR path = NULL;
    if (!ini_resolve_path(lpFileName, path_buf, sizeof(path_buf) / sizeof(path_buf[0]), &path)) {
        return 0;
    }
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD size_high = 0;
    DWORD size = GetFileSize(h, &size_high);
    if (size == INVALID_FILE_SIZE || size_high != 0u || size > 0x01000000u) {
        CloseHandle(h);
        return 0;
    }
    if (size == 0u) {
        CloseHandle(h);
        return 0;
    }
    u8 *raw = SxwHeapAllocate(size, 0);
    if (raw == 0) {
        CloseHandle(h);
        return 0;
    }
    DWORD got = 0;
    DWORD total = 0;
    while (total < size) {
        if (!ReadFile(h, raw + total, size - total, &got, NULL) || got == 0u) {
            break;
        }
        total += got;
    }
    CloseHandle(h);
    if (total == 0u) {
        SxwHeapFree(raw);
        return 0;
    }
    if (total >= 2u && raw[0] == 0xffu && raw[1] == 0xfeu) {
        u32 units = (total - 2u) / 2u;
        WCHAR *wbuf = SxwHeapAllocate((units + 1u) * 2u, 0);
        if (wbuf == 0) {
            SxwHeapFree(raw);
            return 0;
        }
        for (u32 i = 0; i < units; ++i) {
            wbuf[i] = (WCHAR)((u32)raw[2u + 2u * i] | ((u32)raw[3u + 2u * i] << 8));
        }
        wbuf[units] = 0;
        SxwHeapFree(raw);
        *out_len = units;
        if (out_utf16 != 0) {
            *out_utf16 = 1;
        }
        return wbuf;
    }
    WCHAR *wbuf = SxwHeapAllocate((total + 1u) * 2u, 0);
    if (wbuf == 0) {
        SxwHeapFree(raw);
        return 0;
    }
    for (u32 i = 0; i < total; ++i) {
        wbuf[i] = sxw_ansi_to_wide(raw[i]);
    }
    wbuf[total] = 0;
    SxwHeapFree(raw);
    *out_len = total;
    return wbuf;
}

static WCHAR *ini_load_file(LPCWSTR lpFileName, u32 *out_len) {
    return ini_load_file_ex(lpFileName, out_len, 0);
}

DWORD WINAPI GetPrivateProfileStringW(LPCWSTR lpAppName, LPCWSTR lpKeyName, LPCWSTR lpDefault,
                                      LPWSTR lpReturnedString, DWORD nSize, LPCWSTR lpFileName) {
    if (lpReturnedString == NULL || nSize == 0u) {
        return 0;
    }
    u32 text_len = 0;
    WCHAR *text = ini_load_file(lpFileName, &text_len);
    if (text == 0) {
        if (lpAppName == NULL || lpKeyName == NULL) {
            lpReturnedString[0] = 0;
            if (nSize > 1u) {
                lpReturnedString[1] = 0;
            }
            return 0;
        }
        return ini_copy_default(lpDefault, lpReturnedString, nSize);
    }

    int in_section = 0;
    DWORD list_pos = 0;
    int found = 0;
    DWORD result = 0;
    u32 i = 0;
    while (i < text_len) {
        u32 line_start = i;
        while (i < text_len && text[i] != '\r' && text[i] != '\n') {
            ++i;
        }
        u32 line_end = i;
        if (i < text_len && text[i] == '\r') {
            ++i;
        }
        if (i < text_len && text[i] == '\n') {
            ++i;
        }
        while (line_start < line_end && ini_is_space(text[line_start])) {
            ++line_start;
        }
        while (line_end > line_start && ini_is_space(text[line_end - 1u])) {
            --line_end;
        }
        if (line_start == line_end || text[line_start] == ';') {
            continue;
        }
        if (text[line_start] == '[') {
            u32 name_start = line_start + 1u;
            u32 name_end = name_start;
            while (name_end < line_end && text[name_end] != ']') {
                ++name_end;
            }
            if (name_end < line_end) {
                while (name_start < name_end && ini_is_space(text[name_start])) {
                    ++name_start;
                }
                while (name_end > name_start && ini_is_space(text[name_end - 1u])) {
                    --name_end;
                }
                if (lpAppName == NULL) {
                    if (!ini_append_name(text + name_start, name_end - name_start, lpReturnedString, nSize,
                                         &list_pos)) {
                        SxwHeapFree(text);
                        return nSize >= 2u ? nSize - 2u : 0u;
                    }
                    continue;
                }
                if (in_section && lpKeyName == NULL) {
                    break;
                }
                in_section = ini_equal(text + name_start, name_end - name_start, lpAppName);
                continue;
            }
        }
        if (!in_section || lpAppName == NULL) {
            continue;
        }
        u32 eq = line_start;
        while (eq < line_end && text[eq] != '=') {
            ++eq;
        }
        if (eq == line_end) {
            continue;
        }
        u32 key_end = eq;
        while (key_end > line_start && ini_is_space(text[key_end - 1u])) {
            --key_end;
        }
        if (lpKeyName == NULL) {
            if (!ini_append_name(text + line_start, key_end - line_start, lpReturnedString, nSize, &list_pos)) {
                SxwHeapFree(text);
                return nSize >= 2u ? nSize - 2u : 0u;
            }
            continue;
        }
        if (ini_equal(text + line_start, key_end - line_start, lpKeyName)) {
            u32 val_start = eq + 1u;
            u32 val_end = line_end;
            while (val_start < val_end && ini_is_space(text[val_start])) {
                ++val_start;
            }
            while (val_end > val_start && ini_is_space(text[val_end - 1u])) {
                --val_end;
            }
            if (val_end - val_start >= 2u && text[val_start] == '"' && text[val_end - 1u] == '"') {
                ++val_start;
                --val_end;
            }
            result = ini_copy_value(text + val_start, val_end - val_start, lpReturnedString, nSize);
            found = 1;
            break;
        }
    }
    SxwHeapFree(text);
    if (lpAppName == NULL || lpKeyName == NULL) {
        if (list_pos == 0u) {
            lpReturnedString[0] = 0;
            if (nSize > 1u) {
                lpReturnedString[1] = 0;
            }
            return 0;
        }
        lpReturnedString[list_pos] = 0;
        return list_pos - 1u;
    }
    if (found) {
        return result;
    }
    return ini_copy_default(lpDefault, lpReturnedString, nSize);
}

UINT WINAPI GetPrivateProfileIntW(LPCWSTR lpAppName, LPCWSTR lpKeyName, INT nDefault, LPCWSTR lpFileName) {
    WCHAR buf[64];
    DWORD len = GetPrivateProfileStringW(lpAppName, lpKeyName, L"", buf, sizeof(buf) / sizeof(buf[0]), lpFileName);
    if (len == 0u) {
        return (UINT)nDefault;
    }
    u32 i = 0;
    while (i < len && ini_is_space(buf[i])) {
        ++i;
    }
    int negative = 0;
    if (i < len && buf[i] == '-') {
        negative = 1;
        ++i;
    } else if (i < len && buf[i] == '+') {
        ++i;
    }
    u32 base = 10u;
    if (i + 1u < len && buf[i] == '0' && (buf[i + 1u] == 'x' || buf[i + 1u] == 'X')) {
        base = 16u;
        i += 2u;
    }
    u32 digits = 0;
    u32 value = 0;
    while (i < len) {
        WCHAR c = buf[i];
        u32 d = 99u;
        if (c >= '0' && c <= '9') {
            d = (u32)(c - '0');
        } else if (base == 16u && c >= 'a' && c <= 'f') {
            d = (u32)(c - 'a' + 10);
        } else if (base == 16u && c >= 'A' && c <= 'F') {
            d = (u32)(c - 'A' + 10);
        }
        if (d >= base) {
            break;
        }
        value = value * base + d;
        ++digits;
        ++i;
    }
    if (digits == 0u) {
        return (UINT)nDefault;
    }
    return negative ? (UINT)(-(int)value) : value;
}

static int ini_write_all(LPCWSTR lpFileName, const WCHAR *text, u32 len, int utf16) {
    WCHAR path_buf[520];
    LPCWSTR path = NULL;
    if (!ini_resolve_path(lpFileName, path_buf, sizeof(path_buf) / sizeof(path_buf[0]), &path)) {
        return 0;
    }
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    int ok = 1;
    DWORD written = 0;
    if (utf16) {
        const u8 bom[2] = {0xffu, 0xfeu};
        if (!WriteFile(h, bom, 2u, &written, NULL) || written != 2u) {
            ok = 0;
        }
        if (ok && len > 0u) {
            const DWORD bytes = len * 2u;
            if (!WriteFile(h, text, bytes, &written, NULL) || written != bytes) {
                ok = 0;
            }
        }
    } else if (len > 0u) {
        u8 *raw = SxwHeapAllocate(len, 0);
        if (raw == 0) {
            ok = 0;
        } else {
            for (u32 i = 0; i < len; ++i) {
                raw[i] = sxw_wide_to_ansi(text[i]);
            }
            if (!WriteFile(h, raw, len, &written, NULL) || written != len) {
                ok = 0;
            }
            SxwHeapFree(raw);
        }
    }
    CloseHandle(h);
    return ok;
}

static void wbuf_append(WCHAR *dst, u32 *pos, const WCHAR *src, u32 len) {
    for (u32 i = 0; i < len; ++i) {
        dst[(*pos)++] = src[i];
    }
}

BOOL WINAPI WritePrivateProfileStringW(LPCWSTR lpAppName, LPCWSTR lpKeyName, LPCWSTR lpString,
                                      LPCWSTR lpFileName) {
    if (lpAppName == NULL && lpKeyName == NULL && lpString == NULL) {
        return TRUE;
    }
    if (lpFileName == NULL || lpFileName[0] == 0) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return FALSE;
    }
    u32 text_len = 0;
    int utf16 = 0;
    WCHAR *text = ini_load_file_ex(lpFileName, &text_len, &utf16);
    if (lpAppName == NULL) {
        if (text != 0) {
            SxwHeapFree(text);
        }
        return TRUE;
    }
    const u32 app_len = wide_length(lpAppName);
    const u32 key_len = lpKeyName != NULL ? wide_length(lpKeyName) : 0u;
    const u32 val_len = lpString != NULL ? wide_length(lpString) : 0u;
    const u32 extra = app_len + key_len + val_len + 16u;
    WCHAR *out = SxwHeapAllocate((text_len + extra) * 2u, 0);
    if (out == 0) {
        if (text != 0) {
            SxwHeapFree(text);
        }
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    u32 pos = 0;
    int in_section = 0;
    int section_found = 0;
    int key_handled = 0;
    u32 i = 0;
    while (i < text_len) {
        const u32 raw_start = i;
        while (i < text_len && text[i] != '\r' && text[i] != '\n') {
            ++i;
        }
        const u32 content_end = i;
        if (i < text_len && text[i] == '\r') {
            ++i;
        }
        if (i < text_len && text[i] == '\n') {
            ++i;
        }
        const u32 raw_end = i;
        u32 ls = raw_start;
        u32 le = content_end;
        while (ls < le && ini_is_space(text[ls])) {
            ++ls;
        }
        while (le > ls && ini_is_space(text[le - 1u])) {
            --le;
        }
        int is_header = 0;
        if (ls < le && text[ls] == '[') {
            u32 ns = ls + 1u;
            u32 ne = ns;
            while (ne < le && text[ne] != ']') {
                ++ne;
            }
            if (ne < le) {
                is_header = 1;
                while (ns < ne && ini_is_space(text[ns])) {
                    ++ns;
                }
                while (ne > ns && ini_is_space(text[ne - 1u])) {
                    --ne;
                }
                if (in_section && lpKeyName != NULL && lpString != NULL && !key_handled) {
                    wbuf_append(out, &pos, lpKeyName, key_len);
                    out[pos++] = '=';
                    wbuf_append(out, &pos, lpString, val_len);
                    out[pos++] = '\r';
                    out[pos++] = '\n';
                    key_handled = 1;
                }
                in_section = ini_equal(text + ns, ne - ns, lpAppName);
                if (in_section) {
                    section_found = 1;
                    if (lpKeyName == NULL) {
                        continue; /* delete entire section */
                    }
                }
            }
        }
        if (in_section) {
            if (lpKeyName == NULL) {
                continue;
            }
            if (!is_header && ls < le && text[ls] != ';') {
                u32 eq = ls;
                while (eq < le && text[eq] != '=') {
                    ++eq;
                }
                if (eq < le) {
                    u32 ke = eq;
                    while (ke > ls && ini_is_space(text[ke - 1u])) {
                        --ke;
                    }
                    if (ini_equal(text + ls, ke - ls, lpKeyName)) {
                        key_handled = 1;
                        if (lpString == NULL) {
                            continue; /* delete key */
                        }
                        wbuf_append(out, &pos, lpKeyName, key_len);
                        out[pos++] = '=';
                        wbuf_append(out, &pos, lpString, val_len);
                        out[pos++] = '\r';
                        out[pos++] = '\n';
                        continue;
                    }
                }
            }
        }
        wbuf_append(out, &pos, text + raw_start, raw_end - raw_start);
    }
    if (text != 0) {
        SxwHeapFree(text);
    }
    if (lpKeyName != NULL && lpString != NULL) {
        if (!section_found) {
            if (pos > 0u && out[pos - 1u] != '\n') {
                out[pos++] = '\r';
                out[pos++] = '\n';
            }
            out[pos++] = '[';
            wbuf_append(out, &pos, lpAppName, app_len);
            out[pos++] = ']';
            out[pos++] = '\r';
            out[pos++] = '\n';
            wbuf_append(out, &pos, lpKeyName, key_len);
            out[pos++] = '=';
            wbuf_append(out, &pos, lpString, val_len);
            out[pos++] = '\r';
            out[pos++] = '\n';
        } else if (!key_handled) {
            if (pos > 0u && out[pos - 1u] != '\n') {
                out[pos++] = '\r';
                out[pos++] = '\n';
            }
            wbuf_append(out, &pos, lpKeyName, key_len);
            out[pos++] = '=';
            wbuf_append(out, &pos, lpString, val_len);
            out[pos++] = '\r';
            out[pos++] = '\n';
        }
    }
    const int ok = ini_write_all(lpFileName, out, pos, utf16);
    SxwHeapFree(out);
    return ok ? TRUE : FALSE;
}

/* ---- GetNumberFormatW ----------------------------------------------------------- */

int WINAPI GetNumberFormatW(LCID Locale, DWORD dwFlags, LPCWSTR lpValue, const NUMBERFMTW *lpFormat,
                            LPWSTR lpNumberStr, int cchNumber) {
    if (!known_locale(Locale) || lpValue == NULL || cchNumber < 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (lpFormat != NULL && dwFlags != 0u) {
        SetLastError(ERROR_INVALID_FLAGS);
        return 0;
    }
    UINT num_digits = 2u;
    UINT leading_zero = 1u;
    UINT grouping = 3u;
    const WCHAR *dec_sep = L".";
    const WCHAR *thou_sep = L",";
    UINT neg_order = 1u;
    if (lpFormat != NULL) {
        if (lpFormat->NumDigits > 9u || lpFormat->LeadingZero > 1u || lpFormat->NegativeOrder > 4u ||
            lpFormat->lpDecimalSep == NULL || lpFormat->lpThousandSep == NULL) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
        num_digits = lpFormat->NumDigits;
        leading_zero = lpFormat->LeadingZero;
        grouping = lpFormat->Grouping;
        dec_sep = lpFormat->lpDecimalSep;
        thou_sep = lpFormat->lpThousandSep;
        neg_order = lpFormat->NegativeOrder;
    }
    const WCHAR *p = lpValue;
    int neg = 0;
    if (*p == '-') {
        neg = 1;
        ++p;
    }
    const WCHAR *int_start = p;
    while (*p >= '0' && *p <= '9') {
        ++p;
    }
    const u32 raw_int_len = (u32)(p - int_start);
    const WCHAR *frac_start = p;
    u32 raw_frac_len = 0u;
    if (*p == '.') {
        ++p;
        frac_start = p;
        while (*p >= '0' && *p <= '9') {
            ++p;
        }
        raw_frac_len = (u32)(p - frac_start);
    }
    if (*p != 0 || (raw_int_len == 0u && raw_frac_len == 0u)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    /* Strip leading zeros from integer part. */
    while (raw_int_len > 0u && *int_start == '0' && (u32)(p - int_start) > 0u &&
           int_start + 1 < frac_start - (raw_frac_len > 0u || *(frac_start - 1) == '.' ? 1 : 0)) {
        ++int_start;
    }
    /* Recompute int digits into mutable buffer (room for rounding carry). */
    WCHAR digits[160];
    u32 int_len = 0u;
    const WCHAR *int_end = (*frac_start != 0 || *(frac_start - 1) == '.') ? (frac_start - 1) : p;
    if (*(frac_start - 1) != '.') {
        int_end = p;
    }
    int_start = lpValue + (neg ? 1 : 0);
    while (int_start < int_end && *int_start == '0') {
        ++int_start;
    }
    if (int_start == int_end) {
        digits[int_len++] = '0';
    } else {
        while (int_start < int_end && int_len + 1u < 128u) {
            digits[int_len++] = *int_start++;
        }
    }
    WCHAR frac[16];
    for (u32 i = 0; i < num_digits; ++i) {
        frac[i] = i < raw_frac_len ? frac_start[i] : '0';
    }
    int carry = (raw_frac_len > num_digits && frac_start[num_digits] >= '5') ? 1 : 0;
    for (int i = (int)num_digits - 1; i >= 0 && carry; --i) {
        if (frac[i] < '9') {
            frac[i] = (WCHAR)(frac[i] + 1);
            carry = 0;
        } else {
            frac[i] = '0';
        }
    }
    if (carry) {
        for (int i = (int)int_len - 1; i >= 0 && carry; --i) {
            if (digits[i] < '9') {
                digits[i] = (WCHAR)(digits[i] + 1);
                carry = 0;
            } else {
                digits[i] = '0';
            }
        }
        if (carry) {
            for (int i = (int)int_len; i > 0; --i) {
                digits[i] = digits[i - 1];
            }
            digits[0] = '1';
            ++int_len;
        }
    }
    /* Windows keeps the negative sign only if neg; check formatted digits. */
    WCHAR grouped[256];
    u32 gpos = 0u;
    const int skip_zero_int = (int_len == 1u && digits[0] == '0' && leading_zero == 0u && num_digits > 0u);
    if (!skip_zero_int) {
        u32 g1 = 0u;
        u32 g2 = 0u;
        if (grouping >= 10u) {
            g1 = grouping / 10u;
            g2 = grouping % 10u;
        } else {
            g1 = grouping;
            g2 = grouping;
        }
        u32 thou_len = wide_length(thou_sep);
        u32 grp_left = g1;
        int first_grp = 1;
        WCHAR rev[256];
        u32 rpos = 0u;
        for (int i = (int)int_len - 1; i >= 0; --i) {
            rev[rpos++] = digits[i];
            if (i > 0 && g1 > 0u && thou_len > 0u) {
                --grp_left;
                if (grp_left == 0u) {
                    for (int t = (int)thou_len - 1; t >= 0; --t) {
                        rev[rpos++] = thou_sep[t];
                    }
                    if (first_grp) {
                        first_grp = 0;
                        grp_left = g2;
                        if (grp_left == 0u) {
                            g1 = 0u; /* repeat only once */
                        }
                    } else {
                        grp_left = g2;
                    }
                }
            }
        }
        while (rpos > 0u && gpos + 1u < 256u) {
            grouped[gpos++] = rev[--rpos];
        }
    }
    if (num_digits > 0u) {
        u32 dlen = wide_length(dec_sep);
        wbuf_append(grouped, &gpos, dec_sep, dlen);
        wbuf_append(grouped, &gpos, frac, num_digits);
    }
    grouped[gpos] = 0;
    WCHAR final_buf[300];
    u32 fpos = 0u;
    if (neg) {
        switch (neg_order) {
        case 0u:
            final_buf[fpos++] = '(';
            wbuf_append(final_buf, &fpos, grouped, gpos);
            final_buf[fpos++] = ')';
            break;
        case 1u:
            final_buf[fpos++] = '-';
            wbuf_append(final_buf, &fpos, grouped, gpos);
            break;
        case 2u:
            final_buf[fpos++] = '-';
            final_buf[fpos++] = ' ';
            wbuf_append(final_buf, &fpos, grouped, gpos);
            break;
        case 3u:
            wbuf_append(final_buf, &fpos, grouped, gpos);
            final_buf[fpos++] = '-';
            break;
        case 4u:
            wbuf_append(final_buf, &fpos, grouped, gpos);
            final_buf[fpos++] = ' ';
            final_buf[fpos++] = '-';
            break;
        default:
            break;
        }
    } else {
        wbuf_append(final_buf, &fpos, grouped, gpos);
    }
    final_buf[fpos] = 0;
    const int needed = (int)fpos + 1;
    if (cchNumber == 0) {
        return needed;
    }
    if (cchNumber < needed || lpNumberStr == NULL) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    for (int i = 0; i < needed; ++i) {
        lpNumberStr[i] = final_buf[i];
    }
    return needed;
}
