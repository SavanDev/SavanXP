/*
 * time.c -- kernel32's calendar: SYSTEMTIME, FILETIME, local time, and
 * time zone information.
 */
#define SXW_BUILDING_KERNEL32
#include <windows.h>

#include "sxw_abi.h"

typedef unsigned int u32;
typedef unsigned long long u64;

__declspec(dllimport) u32 WINAPI SxwService(u32 service, const u32 *arguments);

static void set_last_error(DWORD error) {
    __asm__ volatile("movl %0, %%fs:%c1" : : "r"(error), "i"(SXW_TEB_LAST_ERROR) : "memory");
}

static int query_timezone(sxw_timezone_info *out) {
    const u32 args[1] = {(u32)out};
    return SxwService(SXW_SVC_TIMEZONE, args) == 0u ? 0 : -1;
}

static void ascii_to_utf16(const char *src, WCHAR *dst, u32 capacity) {
    u32 i = 0;
    while (i + 1u < capacity && src[i] != '\0') {
        dst[i] = (WCHAR)(unsigned char)src[i];
        ++i;
    }
    if (capacity > 0u) {
        dst[i] = 0;
    }
}

/* Unsigned 64 by 32 division without the C runtime's __aulldiv. */
static u64 divide(u64 dividend, u32 divisor, u32 *remainder) {
    u64 quotient = 0;
    u64 rest = 0;
    for (int bit = 63; bit >= 0; --bit) {
        rest = (rest << 1) | ((dividend >> bit) & 1u);
        if (rest >= divisor) {
            rest -= divisor;
            quotient |= 1ull << bit;
        }
    }
    *remainder = (u32)rest;
    return quotient;
}

static int leap(u32 year) {
    return (year % 4u == 0u && year % 100u != 0u) || year % 400u == 0u;
}

static u32 days_in_month(u32 year, u32 month) {
    static const unsigned char days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2u && leap(year) ? 29u : days[month - 1u];
}

BOOL WINAPI FileTimeToSystemTime(const FILETIME *lpFileTime, LPSYSTEMTIME lpSystemTime) {
    if ((lpFileTime->dwHighDateTime & 0x80000000u) != 0u) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const u64 t = ((u64)lpFileTime->dwHighDateTime << 32) | lpFileTime->dwLowDateTime;
    u32 ticks;
    const u64 seconds_total = divide(t, 10000000u, &ticks);
    u32 seconds_of_day;
    u32 days = (u32)divide(seconds_total, 86400u, &seconds_of_day);
    lpSystemTime->wMilliseconds = (WORD)(ticks / 10000u);
    lpSystemTime->wSecond = (WORD)(seconds_of_day % 60u);
    lpSystemTime->wMinute = (WORD)(seconds_of_day / 60u % 60u);
    lpSystemTime->wHour = (WORD)(seconds_of_day / 3600u);
    /* 1601-01-01 was a Monday. */
    lpSystemTime->wDayOfWeek = (WORD)((days + 1u) % 7u);
    u32 year = 1601;
    for (;;) {
        const u32 in_year = leap(year) ? 366u : 365u;
        if (days < in_year) {
            break;
        }
        days -= in_year;
        ++year;
    }
    u32 month = 1;
    while (days >= days_in_month(year, month)) {
        days -= days_in_month(year, month);
        ++month;
    }
    lpSystemTime->wYear = (WORD)year;
    lpSystemTime->wMonth = (WORD)month;
    lpSystemTime->wDay = (WORD)(days + 1u);
    return TRUE;
}

BOOL WINAPI SystemTimeToFileTime(const SYSTEMTIME *lpSystemTime, LPFILETIME lpFileTime) {
    const SYSTEMTIME *s = lpSystemTime;
    if (s->wYear < 1601u || s->wYear > 30827u || s->wMonth < 1u || s->wMonth > 12u || s->wDay < 1u ||
        s->wDay > days_in_month(s->wYear, s->wMonth) || s->wHour > 23u || s->wMinute > 59u || s->wSecond > 59u ||
        s->wMilliseconds > 999u) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    u64 days = 0;
    /* Whole 400-year cycles first: 146097 days each. */
    u32 year = 1601;
    while (year + 400u <= s->wYear) {
        days += 146097u;
        year += 400u;
    }
    for (; year < s->wYear; ++year) {
        days += leap(year) ? 366u : 365u;
    }
    for (u32 month = 1; month < s->wMonth; ++month) {
        days += days_in_month(s->wYear, month);
    }
    days += s->wDay - 1u;
    const u64 seconds = days * 86400ull + s->wHour * 3600u + s->wMinute * 60u + s->wSecond;
    const u64 t = seconds * 10000000ull + s->wMilliseconds * 10000u;
    lpFileTime->dwLowDateTime = (DWORD)t;
    lpFileTime->dwHighDateTime = (DWORD)(t >> 32);
    return TRUE;
}

void WINAPI GetSystemTime(LPSYSTEMTIME lpSystemTime) {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    FileTimeToSystemTime(&now, lpSystemTime);
}

void WINAPI GetLocalTime(LPSYSTEMTIME lpSystemTime) {
    FILETIME now;
    FILETIME local;
    GetSystemTimeAsFileTime(&now);
    FileTimeToLocalFileTime(&now, &local);
    FileTimeToSystemTime(&local, lpSystemTime);
}

BOOL WINAPI FileTimeToLocalFileTime(const FILETIME *lpFileTime, LPFILETIME lpLocalFileTime) {
    if (lpFileTime == NULL || lpLocalFileTime == NULL) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    sxw_timezone_info info;
    long long bias_minutes = 0;
    if (query_timezone(&info) == 0) {
        bias_minutes = (long long)info.bias_minutes + ((info.has_dst & 2u) ? (long long)info.daylight_bias : 0ll);
    }
    const u64 utc = ((u64)lpFileTime->dwHighDateTime << 32) | lpFileTime->dwLowDateTime;
    const u64 local = (u64)((long long)utc - bias_minutes * 600000000ll);
    lpLocalFileTime->dwLowDateTime = (DWORD)local;
    lpLocalFileTime->dwHighDateTime = (DWORD)(local >> 32);
    return TRUE;
}

BOOL WINAPI LocalFileTimeToFileTime(const FILETIME *lpLocalFileTime, LPFILETIME lpFileTime) {
    if (lpLocalFileTime == NULL || lpFileTime == NULL) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    sxw_timezone_info info;
    long long bias_minutes = 0;
    if (query_timezone(&info) == 0) {
        bias_minutes = (long long)info.bias_minutes + ((info.has_dst & 2u) ? (long long)info.daylight_bias : 0ll);
    }
    const u64 local = ((u64)lpLocalFileTime->dwHighDateTime << 32) | lpLocalFileTime->dwLowDateTime;
    const u64 utc = (u64)((long long)local + bias_minutes * 600000000ll);
    lpFileTime->dwLowDateTime = (DWORD)utc;
    lpFileTime->dwHighDateTime = (DWORD)(utc >> 32);
    return TRUE;
}

DWORD WINAPI GetTimeZoneInformation(LPTIME_ZONE_INFORMATION lpTimeZoneInformation) {
    if (lpTimeZoneInformation == NULL) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return TIME_ZONE_ID_INVALID;
    }
    sxw_timezone_info info;
    sxw_timezone_dates dates;
    const u32 args[] = {(u32)&dates};
    if (SxwService(SXW_SVC_TIMEZONE_DATES, args) != 0u) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return TIME_ZONE_ID_INVALID;
    }
    info = dates.info;
    unsigned char *raw = (unsigned char *)lpTimeZoneInformation;
    for (u32 i = 0; i < sizeof(*lpTimeZoneInformation); ++i) {
        raw[i] = 0;
    }
    __builtin_memcpy(&lpTimeZoneInformation->StandardDate, &dates.standard, sizeof(SYSTEMTIME));
    __builtin_memcpy(&lpTimeZoneInformation->DaylightDate, &dates.daylight, sizeof(SYSTEMTIME));
    lpTimeZoneInformation->Bias = (LONG)info.bias_minutes;
    lpTimeZoneInformation->StandardBias = (LONG)info.standard_bias;
    lpTimeZoneInformation->DaylightBias = (LONG)info.daylight_bias;
    ascii_to_utf16(info.std_abbr, lpTimeZoneInformation->StandardName, 32u);
    ascii_to_utf16(info.dst_abbr, lpTimeZoneInformation->DaylightName, 32u);
    if ((info.has_dst & 1u) == 0u) {
        return TIME_ZONE_ID_UNKNOWN;
    }
    return (info.has_dst & 2u) ? TIME_ZONE_ID_DAYLIGHT : TIME_ZONE_ID_STANDARD;
}
