#include "desktop.h"

#include "sxn/sxn.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "shared/tzrule.h"

/* What the desktop's modules ask of the system themselves (desktop.h). */

unsigned long desktop_uptime_ms(void)
{
    return (unsigned long)(sxn_clock_ns() / 1000000ull);
}

void desktop_log(const char *format, ...)
{
    char line[256];
    va_list arguments;
    int length;

    va_start(arguments, format);
    length = vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (length <= 0)
    {
        return;
    }
    if ((size_t)length >= sizeof(line))
    {
        length = (int)sizeof(line) - 1;
    }
    /* Standard error, as the POSIX desktop wrote it: sessiond starts the
     * desktop with the session's console, so the line lands in the serial log
     * as before. */
    (void)sxn_write(2, line, (unsigned long)length);
}

int desktop_realtime(struct savanxp_realtime *out)
{
    uint64_t seconds = sxn_system_time();
    struct sxn_timezone ktz;
    struct tzrule rule;
    bool is_dst = false;
    const char *abbr = "UTC";
    int32_t offset_sec = 0;
    int32_t year = 0;
    uint32_t month = 0, day = 0, hour = 0, minute = 0, second = 0;

    memset(out, 0, sizeof(*out));
    /* 0 is the kernel's "the machine never gave a date". Query the native
     * timezone directly so taskbar and calendar follow live tz changes. */
    if (seconds == 0)
    {
        return -1;
    }
    memset(&ktz, 0, sizeof(ktz));
    if (sxn_timezone_get(&ktz) != 0 || ktz.tz[0] == '\0' || tzrule_parse(ktz.tz, &rule) != 0)
    {
        (void)tzrule_parse("UTC0", &rule);
    }
    offset_sec = tzrule_offset_at(&rule, (int64_t)seconds, &is_dst, &abbr);
    tzrule_epoch_to_civil((int64_t)seconds + (int64_t)offset_sec,
                          &year, &month, &day, &hour, &minute, &second, 0);
    out->year = (uint16_t)year;
    out->month = (uint8_t)month;
    out->day = (uint8_t)day;
    out->hour = (uint8_t)hour;
    out->minute = (uint8_t)minute;
    out->second = (uint8_t)second;
    out->valid = 1;
    return 0;
}
