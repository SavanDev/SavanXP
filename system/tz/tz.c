/*
 * tz: inspect or update the system POSIX TZ string and hardware RTC mode
 * (docs/roadmaps/open/TIMEZONE_ROADMAP.md, phase T3).
 *
 *   tz                  print the active zone, RTC mode, local time, and UTC
 *   tz <TZ>             set the system POSIX TZ string (requires elevation)
 *   tz --rtc utc|local  set the CMOS RTC mode (requires elevation)
 *   tz --time "YYYY-MM-DD HH:MM[:SS]"
 *                       set the date, read as local time in the active zone
 *                       (requires elevation; the Date and Time dialog's path)
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "abi/savanxp_abi.h"
#include "shared/tzrule.h"
#include "sxn/sxn.h"

static void write_fd(long fd, const char *text)
{
    size_t len = strlen(text);
    if (len > 0)
    {
        (void)sxn_write(fd, text, len);
    }
}

static void format_utc_offset(int32_t offset_sec, char *out, size_t cap)
{
    char sign = offset_sec < 0 ? '-' : '+';
    int32_t mag = offset_sec < 0 ? -offset_sec : offset_sec;
    int hh = mag / 3600;
    int mm = (mag % 3600) / 60;
    int ss = mag % 60;
    if (ss != 0)
    {
        snprintf(out, cap, "UTC%c%02d:%02d:%02d", sign, hh, mm, ss);
    }
    else
    {
        snprintf(out, cap, "UTC%c%02d:%02d", sign, hh, mm);
    }
}

static const char *error_text(long status)
{
    long code = status < 0 ? -status : status;
    switch (code)
    {
        case SAVANXP_EPERM:
            return "permission denied (requires elevation)";
        case SAVANXP_EINVAL:
            return "invalid time zone or RTC mode";
        case SAVANXP_EROFS:
            return "read-only root filesystem";
        case SAVANXP_EIO:
            return "I/O error";
        default:
            return "failed";
    }
}

static int print_status(void)
{
    struct sxn_timezone tz;
    struct tzrule rule;
    bool is_dst = false;
    const char *abbr = "UTC";
    int32_t offset_sec = 0;
    int64_t utc_sec = 0;
    int32_t ly = 0, uy = 0;
    uint32_t lm = 0, ld = 0, lh = 0, lmin = 0, ls = 0;
    uint32_t um = 0, ud = 0, uh = 0, umin = 0, us = 0;
    char off_buf[24];
    char line[160];

    memset(&tz, 0, sizeof(tz));
    long rc = sxn_timezone_get(&tz);
    if (rc != 0)
    {
        snprintf(line, sizeof(line), "tz: %s\n", error_text(rc));
        write_fd(2, line);
        return 1;
    }

    if (tzrule_parse(tz.tz, &rule) != 0)
    {
        (void)tzrule_parse("UTC0", &rule);
    }
    utc_sec = (int64_t)sxn_system_time();
    offset_sec = tzrule_offset_at(&rule, utc_sec, &is_dst, &abbr);
    tzrule_epoch_to_civil(utc_sec + (int64_t)offset_sec, &ly, &lm, &ld, &lh, &lmin, &ls, NULL);
    tzrule_epoch_to_civil(utc_sec, &uy, &um, &ud, &uh, &umin, &us, NULL);
    format_utc_offset(offset_sec, off_buf, sizeof(off_buf));

    snprintf(line, sizeof(line), "zone: %s (%s)\n", tz.tz, off_buf);
    write_fd(1, line);
    snprintf(line, sizeof(line), "rtc: %s\n", tz.rtc_mode == SXN_RTC_MODE_LOCAL ? "local" : "utc");
    write_fd(1, line);
    snprintf(line, sizeof(line), "local: %04d-%02u-%02u %02u:%02u:%02u %s\n",
             ly, lm, ld, lh, lmin, ls, abbr);
    write_fd(1, line);
    snprintf(line, sizeof(line), "utc:   %04d-%02u-%02u %02u:%02u:%02u UTC\n",
             uy, um, ud, uh, umin, us);
    write_fd(1, line);
    return 0;
}

/* The date typed as local time, in the zone the system has now. */
static int set_local_time(const char *text)
{
    struct sxn_timezone tz;
    struct tzrule rule;
    int64_t local = 0;
    int64_t utc = 0;
    char line[128];
    long rc = 0;

    if (tzrule_parse_local_datetime(text, &local) != 0)
    {
        write_fd(2, "tz: the date is YYYY-MM-DD HH:MM[:SS]\n");
        return 1;
    }
    memset(&tz, 0, sizeof(tz));
    if (sxn_timezone_get(&tz) != 0 || tzrule_parse(tz.tz, &rule) != 0)
    {
        (void)tzrule_parse("UTC0", &rule);
    }
    if (tzrule_local_to_utc(&rule, local, -1, &utc, NULL, NULL) != 0 || utc < 0)
    {
        write_fd(2, "tz: invalid date\n");
        return 1;
    }
    rc = sxn_set_system_time((uint64_t)utc);
    if (rc != 0)
    {
        snprintf(line, sizeof(line), "tz: %s\n", rc == -SAVANXP_EINVAL ? "date out of range (2000..2099)" : error_text(rc));
        write_fd(2, line);
        return 1;
    }
    return 0;
}

static void print_usage(void)
{
    write_fd(2, "usage: tz [<TZ>] [--rtc utc|local] | tz --time \"YYYY-MM-DD HH:MM[:SS]\"\n");
}

int main(int argc, char **argv)
{
    struct sxn_timezone tz;
    const char *new_tz = NULL;
    int new_rtc_mode = -1;
    long rc = 0;

    if (argc == 1)
    {
        return print_status();
    }

    if (strcmp(argv[1], "--time") == 0)
    {
        if (argc != 3)
        {
            print_usage();
            return 1;
        }
        return set_local_time(argv[2]);
    }

    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--rtc") == 0)
        {
            if (i + 1 >= argc)
            {
                print_usage();
                return 1;
            }
            ++i;
            if (strcmp(argv[i], "utc") == 0)
            {
                new_rtc_mode = (int)SXN_RTC_MODE_UTC;
            }
            else if (strcmp(argv[i], "local") == 0)
            {
                new_rtc_mode = (int)SXN_RTC_MODE_LOCAL;
            }
            else
            {
                print_usage();
                return 1;
            }
        }
        else if (argv[i][0] == '-' && argv[i][1] != '\0')
        {
            print_usage();
            return 1;
        }
        else if (new_tz == NULL)
        {
            new_tz = argv[i];
        }
        else
        {
            print_usage();
            return 1;
        }
    }

    memset(&tz, 0, sizeof(tz));
    rc = sxn_timezone_get(&tz);
    if (rc != 0)
    {
        char line[128];
        snprintf(line, sizeof(line), "tz: %s\n", error_text(rc));
        write_fd(2, line);
        return 1;
    }

    if (new_tz != NULL)
    {
        size_t len = strlen(new_tz);
        if (len == 0 || len >= sizeof(tz.tz))
        {
            write_fd(2, "tz: invalid time zone string\n");
            return 1;
        }
        memset(tz.tz, 0, sizeof(tz.tz));
        memcpy(tz.tz, new_tz, len);
    }
    if (new_rtc_mode >= 0)
    {
        tz.rtc_mode = (uint32_t)new_rtc_mode;
    }

    rc = sxn_timezone_set(&tz);
    if (rc != 0)
    {
        char line[128];
        snprintf(line, sizeof(line), "tz: %s\n", error_text(rc));
        write_fd(2, line);
        return 1;
    }
    return 0;
}
