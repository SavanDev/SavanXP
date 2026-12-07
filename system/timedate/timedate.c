/*
 * timedate: Windows-style Date and Time control panel for SUN.
 * Displays live local/UTC time, lets the user pick a preset or custom POSIX TZ
 * string and CMOS RTC mode, sets the date as local time, and applies changes
 * via elevationd + /system/tz.sxe when it runs without the system.
 *
 *   timedate             the dialog
 *   timedate --selftest  the date path without a window: parse, convert,
 *                        set; logs TIMEDATE SELFTEST PASS or FAIL
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "abi/savanxp_abi.h"
#include "shared/tzrule.h"
#include "sxgfx/sxgui.h"
#include "sxn/sxn.h"
#include "sxn/sxnelevate.h"
#include "sxn/sxngui.h"

#include "timedate.sunres.h"

enum {
    PAGE_DATETIME = 0,
    PAGE_TIMEZONE = 1,
    TAB_COUNT = 2,
};

enum {
    TABS = 0,
    /* Page 0: Date & Time */
    DT_GROUP,
    DT_LOCAL_TEXT,
    DT_UTC_TEXT,
    DT_ZONE_TEXT,
    DT_RTC_TEXT,
    DT_SET_GROUP,
    DT_SET_LABEL,
    DT_SET_FIELD,
    DT_SET_BTN,
    /* Page 1: Time Zone */
    TZ_GROUP,
    TZ_PRESET_LABEL,
    TZ_PRESET_COMBO,
    TZ_CUSTOM_LABEL,
    TZ_CUSTOM_FIELD,
    TZ_PREVIEW_TEXT,
    TZ_RTC_GROUP,
    TZ_RTC_LOCAL_CHK,
    /* Footer */
    STATUS_LABEL,
    BTN_OK,
    BTN_CANCEL,
    BTN_APPLY,
    WIDGET_COUNT,
};

struct tz_preset {
    const char *label;
    const char *tz;
};

static const struct tz_preset k_presets[] = {
    {"(UTC+00:00) Coordinated Universal Time (UTC0)", "UTC0"},
    {"(UTC-03:00) Buenos Aires / Argentina (<-03>3)", "<-03>3"},
    {"(UTC-05:00) Eastern Time - US & Canada (EST5EDT)", "EST5EDT,M3.2.0,M11.1.0"},
    {"(UTC-06:00) Central Time - US & Canada (CST6CDT)", "CST6CDT,M3.2.0,M11.1.0"},
    {"(UTC-08:00) Pacific Time - US & Canada (PST8PDT)", "PST8PDT,M3.2.0,M11.1.0"},
    {"(UTC+00:00) London / Dublin (GMT0BST)", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"(UTC+01:00) Central Europe (CET-1CEST)", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"(UTC+09:00) Tokyo / Seoul (JST-9)", "JST-9"},
    {"(UTC+10:00) Sydney / Melbourne (AEST-10AEDT)", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Custom POSIX TZ rule...", ""},
};

#define PRESET_COUNT ((int)(sizeof(k_presets) / sizeof(k_presets[0])))
#define PRESET_CUSTOM_INDEX (PRESET_COUNT - 1)

static const char *const k_tab_labels[TAB_COUNT] = {"Date & Time", "Time Zone"};
static const char *k_preset_ptrs[PRESET_COUNT];

static struct sxngui_app g_app;
static struct sxgui_widget g_widgets[WIDGET_COUNT];

static char g_active_tz[64] = "UTC0";
static int g_active_rtc_local = 0;

static char g_tz_buf[64] = "UTC0";
static int g_rtc_local = 0;
static int g_dirty = 0;
static int g_valid = 1;

static char g_dt_local_text[96];
static char g_dt_utc_text[96];
static char g_dt_zone_text[96];
static char g_dt_rtc_text[64];
static char g_preview_text[96];
static char g_status_text[96];
static char g_set_buf[32];

static void format_utc_offset(int32_t offset_sec, char *out, size_t cap)
{
    char sign = offset_sec < 0 ? '-' : '+';
    int32_t mag = offset_sec < 0 ? -offset_sec : offset_sec;
    int hh = mag / 3600;
    int mm = (mag % 3600) / 60;
    int ss = mag % 60;
    if (ss != 0)
    {
        (void)snprintf(out, cap, "UTC%c%02d:%02d:%02d", sign, hh, mm, ss);
    }
    else
    {
        (void)snprintf(out, cap, "UTC%c%02d:%02d", sign, hh, mm);
    }
}

static int find_preset_index(const char *tz)
{
    int i;
    for (i = 0; i < PRESET_CUSTOM_INDEX; ++i)
    {
        if (strcmp(k_presets[i].tz, tz) == 0)
        {
            return i;
        }
    }
    return PRESET_CUSTOM_INDEX;
}

static void sync_dirty_and_preview(void)
{
    struct tzrule rule;
    int64_t utc_sec = (int64_t)sxn_system_time();

    g_valid = (tzrule_parse(g_tz_buf, &rule) == 0) ? 1 : 0;
    if (g_valid)
    {
        bool is_dst = false;
        const char *abbr = "UTC";
        int32_t off = tzrule_offset_at(&rule, utc_sec, &is_dst, &abbr);
        int32_t ly = 0;
        uint32_t lm = 0, ld = 0, lh = 0, lmin = 0, ls = 0;
        char off_buf[24];

        tzrule_epoch_to_civil(utc_sec + (int64_t)off, &ly, &lm, &ld, &lh, &lmin, &ls, NULL);
        format_utc_offset(off, off_buf, sizeof(off_buf));
        (void)snprintf(g_preview_text, sizeof(g_preview_text),
                       "Preview: %04d-%02u-%02u %02u:%02u:%02u %s (%s%s)",
                       ly, lm, ld, lh, lmin, ls, abbr, off_buf, is_dst ? ", DST" : "");
    }
    else
    {
        (void)snprintf(g_preview_text, sizeof(g_preview_text), "Preview: invalid POSIX TZ rule");
    }

    g_dirty = (strcmp(g_tz_buf, g_active_tz) != 0 || g_rtc_local != g_active_rtc_local) ? 1 : 0;
    if (g_dirty && g_valid)
    {
        g_widgets[BTN_APPLY].flags &= ~SXGUI_FLAG_DISABLED;
    }
    else
    {
        g_widgets[BTN_APPLY].flags |= SXGUI_FLAG_DISABLED;
    }
}

static void refresh_active_time(void)
{
    struct sxn_timezone tz;
    struct tzrule rule;
    bool is_dst = false;
    const char *abbr = "UTC";
    int32_t off = 0;
    int64_t utc_sec = (int64_t)sxn_system_time();
    int32_t ly = 0, uy = 0;
    uint32_t lm = 0, ld = 0, lh = 0, lmin = 0, ls = 0;
    uint32_t um = 0, ud = 0, uh = 0, umin = 0, us = 0;
    char off_buf[24];

    memset(&tz, 0, sizeof(tz));
    if (sxn_timezone_get(&tz) == 0 && tz.tz[0] != '\0')
    {
        (void)snprintf(g_active_tz, sizeof(g_active_tz), "%s", tz.tz);
        g_active_rtc_local = (tz.rtc_mode == SXN_RTC_MODE_LOCAL) ? 1 : 0;
    }
    else
    {
        (void)snprintf(g_active_tz, sizeof(g_active_tz), "UTC0");
        g_active_rtc_local = 0;
    }

    if (tzrule_parse(g_active_tz, &rule) != 0)
    {
        (void)tzrule_parse("UTC0", &rule);
    }
    off = tzrule_offset_at(&rule, utc_sec, &is_dst, &abbr);
    tzrule_epoch_to_civil(utc_sec + (int64_t)off, &ly, &lm, &ld, &lh, &lmin, &ls, NULL);
    tzrule_epoch_to_civil(utc_sec, &uy, &um, &ud, &uh, &umin, &us, NULL);
    format_utc_offset(off, off_buf, sizeof(off_buf));

    (void)snprintf(g_dt_local_text, sizeof(g_dt_local_text),
                   "Local: %04d-%02u-%02u  %02u:%02u:%02u %s",
                   ly, lm, ld, lh, lmin, ls, abbr);
    (void)snprintf(g_dt_utc_text, sizeof(g_dt_utc_text),
                   "UTC:   %04d-%02u-%02u  %02u:%02u:%02u UTC",
                   uy, um, ud, uh, umin, us);
    (void)snprintf(g_dt_zone_text, sizeof(g_dt_zone_text),
                   "Time Zone: %s (%s%s)",
                   g_active_tz, off_buf, is_dst ? ", DST" : "");
    (void)snprintf(g_dt_rtc_text, sizeof(g_dt_rtc_text),
                   "CMOS RTC Mode: %s",
                   g_active_rtc_local ? "Local time" : "UTC");
}

static void show_page(void)
{
    int page = g_widgets[TABS].value;
    int i;

    for (i = DT_GROUP; i <= DT_SET_BTN; ++i)
    {
        if (page == PAGE_DATETIME)
        {
            g_widgets[i].flags |= SXGUI_FLAG_VISIBLE;
        }
        else
        {
            g_widgets[i].flags &= ~SXGUI_FLAG_VISIBLE;
        }
    }
    for (i = TZ_GROUP; i <= TZ_RTC_LOCAL_CHK; ++i)
    {
        if (page == PAGE_TIMEZONE)
        {
            g_widgets[i].flags |= SXGUI_FLAG_VISIBLE;
        }
        else
        {
            g_widgets[i].flags &= ~SXGUI_FLAG_VISIBLE;
        }
    }
}

static void layout(struct sxngui_app *app)
{
    int w = (int)app->info.width;
    int h = (int)app->info.height;
    int btn_w = 78;
    int btn_h = 24;
    int btn_y = h - 12 - btn_h;
    struct sx_rect page;

    g_widgets[TABS].rect = sx_rect_make(12, 12, w - 24, btn_y - 22);
    page = sxgui_tabs_page(&g_widgets[TABS]);

    /* Page 0: Date & Time */
    g_widgets[DT_GROUP].rect = sx_rect_make(page.x + 12, page.y + 12, page.width - 24, 142);
    g_widgets[DT_LOCAL_TEXT].rect = sx_rect_make(page.x + 26, page.y + 38, page.width - 52, 20);
    g_widgets[DT_UTC_TEXT].rect = sx_rect_make(page.x + 26, page.y + 64, page.width - 52, 20);
    g_widgets[DT_ZONE_TEXT].rect = sx_rect_make(page.x + 26, page.y + 92, page.width - 52, 20);
    g_widgets[DT_RTC_TEXT].rect = sx_rect_make(page.x + 26, page.y + 120, page.width - 52, 20);
    g_widgets[DT_SET_GROUP].rect = sx_rect_make(page.x + 12, page.y + 164, page.width - 24, 62);
    g_widgets[DT_SET_LABEL].rect = sx_rect_make(page.x + 24, page.y + 192, 48, 22);
    g_widgets[DT_SET_FIELD].rect = sx_rect_make(page.x + 76, page.y + 190, page.width - 76 - 24 - 84, 24);
    g_widgets[DT_SET_BTN].rect = sx_rect_make(page.x + page.width - 24 - 76, page.y + 190, 76, 24);

    /* Page 1: Time Zone */
    g_widgets[TZ_GROUP].rect = sx_rect_make(page.x + 12, page.y + 12, page.width - 24, 146);
    g_widgets[TZ_PRESET_LABEL].rect = sx_rect_make(page.x + 24, page.y + 36, 72, 22);
    g_widgets[TZ_PRESET_COMBO].rect = sx_rect_make(page.x + 100, page.y + 34, page.width - 126, 24);
    g_widgets[TZ_CUSTOM_LABEL].rect = sx_rect_make(page.x + 24, page.y + 72, 72, 22);
    g_widgets[TZ_CUSTOM_FIELD].rect = sx_rect_make(page.x + 100, page.y + 70, page.width - 126, 24);
    g_widgets[TZ_PREVIEW_TEXT].rect = sx_rect_make(page.x + 24, page.y + 112, page.width - 48, 22);

    g_widgets[TZ_RTC_GROUP].rect = sx_rect_make(page.x + 12, page.y + 168, page.width - 24, 62);
    g_widgets[TZ_RTC_LOCAL_CHK].rect = sx_rect_make(page.x + 24, page.y + 194, page.width - 48, 22);

    /* Footer */
    g_widgets[BTN_APPLY].rect = sx_rect_make(w - 12 - btn_w, btn_y, btn_w, btn_h);
    g_widgets[BTN_CANCEL].rect = sx_rect_make(w - 12 - btn_w * 2 - 8, btn_y, btn_w, btn_h);
    g_widgets[BTN_OK].rect = sx_rect_make(w - 12 - btn_w * 3 - 16, btn_y, btn_w, btn_h);
    g_widgets[STATUS_LABEL].rect = sx_rect_make(12, btn_y + 3, w - 12 - btn_w * 3 - 36, 20);
}

static int apply_changes(void)
{
    struct sxn_timezone req;
    long rc;

    if (!g_valid)
    {
        (void)snprintf(g_status_text, sizeof(g_status_text), "Invalid POSIX TZ rule.");
        return -1;
    }
    if (!g_dirty)
    {
        return 0;
    }

    memset(&req, 0, sizeof(req));
    (void)snprintf(req.tz, sizeof(req.tz), "%s", g_tz_buf);
    req.rtc_mode = g_rtc_local ? SXN_RTC_MODE_LOCAL : SXN_RTC_MODE_UTC;

    rc = sxn_timezone_set(&req);
    if (rc == -SAVANXP_EPERM)
    {
        const char *rtc_arg = g_rtc_local ? "local" : "utc";
        const char *argv_elev[] = {"tz", g_tz_buf, "--rtc", rtc_arg};
        int exit_status = -1;

        rc = sxn_elevate("/system/tz.sxe", argv_elev, 4, &exit_status);
        if (rc == -SAVANXP_EACCES)
        {
            (void)snprintf(g_status_text, sizeof(g_status_text), "Elevation cancelled.");
            return -1;
        }
        if (rc < 0 || exit_status != 0)
        {
            (void)snprintf(g_status_text, sizeof(g_status_text), "Failed to apply settings.");
            return -1;
        }
    }
    else if (rc != 0)
    {
        (void)snprintf(g_status_text, sizeof(g_status_text), "Failed to apply settings.");
        return -1;
    }

    refresh_active_time();
    (void)snprintf(g_tz_buf, sizeof(g_tz_buf), "%s", g_active_tz);
    g_rtc_local = g_active_rtc_local;
    g_widgets[TZ_PRESET_COMBO].value = find_preset_index(g_tz_buf);
    g_widgets[TZ_RTC_LOCAL_CHK].value = g_rtc_local;
    sync_dirty_and_preview();
    (void)snprintf(g_status_text, sizeof(g_status_text), "Time zone settings applied.");
    return 0;
}

/* The current local time in the field's format. */
static void format_local_now(char *out, size_t cap)
{
    struct sxn_timezone tz;
    struct tzrule rule;
    int64_t utc_sec = (int64_t)sxn_system_time();
    int32_t y = 0;
    uint32_t m = 0, d = 0, hh = 0, mm = 0, ss = 0;

    memset(&tz, 0, sizeof(tz));
    if (sxn_timezone_get(&tz) != 0 || tzrule_parse(tz.tz, &rule) != 0)
    {
        (void)tzrule_parse("UTC0", &rule);
    }
    tzrule_epoch_to_civil(utc_sec + tzrule_offset_at(&rule, utc_sec, NULL, NULL),
                          &y, &m, &d, &hh, &mm, &ss, NULL);
    (void)snprintf(out, cap, "%04d-%02u-%02u %02u:%02u:%02u", y, m, d, hh, mm, ss);
}

/* "YYYY-MM-DD HH:MM[:SS]" read as local time in `tz`, to a UTC instant.
 * 0, or -1 for text that is no date. */
static int local_text_to_utc(const char *tz, const char *text, int64_t *utc_out)
{
    struct tzrule rule;
    int64_t local = 0;

    if (tzrule_parse(tz, &rule) != 0)
    {
        (void)tzrule_parse("UTC0", &rule);
    }
    if (tzrule_parse_local_datetime(text, &local) != 0 ||
        tzrule_local_to_utc(&rule, local, -1, utc_out, NULL, NULL) != 0 || *utc_out < 0)
    {
        return -1;
    }
    return 0;
}

/* Sets the date from the field: directly when this process is the system,
 * otherwise through elevationd and tz --time, which converts the same way. */
static int set_date(const char *text)
{
    int64_t utc = 0;
    long rc;

    refresh_active_time();
    if (local_text_to_utc(g_active_tz, text, &utc) != 0)
    {
        (void)snprintf(g_status_text, sizeof(g_status_text), "Date is YYYY-MM-DD HH:MM:SS.");
        return -1;
    }
    rc = sxn_set_system_time((uint64_t)utc);
    if (rc == -SAVANXP_EPERM)
    {
        const char *argv_elev[] = {"tz", "--time", text};
        int exit_status = -1;

        rc = sxn_elevate("/system/tz.sxe", argv_elev, 3, &exit_status);
        if (rc == -SAVANXP_EACCES)
        {
            (void)snprintf(g_status_text, sizeof(g_status_text), "Elevation cancelled.");
            return -1;
        }
        rc = (rc < 0 || exit_status != 0) ? -1 : 0;
    }
    if (rc == -SAVANXP_EINVAL)
    {
        (void)snprintf(g_status_text, sizeof(g_status_text), "Date out of range (2000-2099).");
        return -1;
    }
    if (rc != 0)
    {
        (void)snprintf(g_status_text, sizeof(g_status_text), "Failed to set the date.");
        return -1;
    }
    refresh_active_time();
    (void)snprintf(g_status_text, sizeof(g_status_text), "Date and time set.");
    return 0;
}

static void on_set_date(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    (void)set_date(g_set_buf);
    sxngui_app_request_repaint(&g_app);
}

static int g_selftest_failures = 0;

static void selftest_check(int ok, const char *what)
{
    if (!ok)
    {
        ++g_selftest_failures;
        (void)sxn_log(what);
    }
}

/* What the Set button does, without a window. */
static int run_selftest(void)
{
    int64_t utc = 0;
    uint64_t before = 0;
    uint64_t after = 0;
    char now_text[32];

    selftest_check(local_text_to_utc("EST5EDT,M3.2.0,M11.1.0", "2026-03-08 03:30:00", &utc) == 0 &&
                       utc == 1772955000,
                   "timedate: 03:30 EDT on 8 March 2026 is not 07:30 UTC");
    selftest_check(local_text_to_utc("<-03>3", "2026-12-07 09:00", &utc) == 0 &&
                       utc == 1796644800,
                   "timedate: 09:00 at UTC-3 is not 12:00 UTC");
    selftest_check(local_text_to_utc("UTC0", "2026-02-30 00:00:00", &utc) != 0,
                   "timedate: 30 February was accepted");
    selftest_check(set_date("1999-12-31 23:59:59") != 0, "timedate: 1999 was set");
    format_local_now(now_text, sizeof(now_text));
    before = sxn_system_time();
    selftest_check(set_date(now_text) == 0, "timedate: setting the current time failed");
    after = sxn_system_time();
    selftest_check(after + 2u >= before && after <= before + 3u,
                   "timedate: the clock moved setting the current time");
    (void)sxn_log(g_selftest_failures ? "TIMEDATE SELFTEST FAIL" : "TIMEDATE SELFTEST PASS");
    return g_selftest_failures ? 1 : 0;
}

static void on_tab(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    show_page();
    sxngui_app_request_repaint(&g_app);
}

static void on_preset(struct sxgui_widget *widget, void *user)
{
    int idx = widget->value;
    (void)user;

    if (idx >= 0 && idx < PRESET_CUSTOM_INDEX)
    {
        (void)snprintf(g_tz_buf, sizeof(g_tz_buf), "%s", k_presets[idx].tz);
    }
    sync_dirty_and_preview();
    sxngui_app_request_repaint(&g_app);
}

static void on_tz_edit(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    g_widgets[TZ_PRESET_COMBO].value = find_preset_index(g_tz_buf);
    sync_dirty_and_preview();
    sxngui_app_request_repaint(&g_app);
}

static void on_rtc_toggle(struct sxgui_widget *widget, void *user)
{
    (void)user;
    g_rtc_local = widget->value ? 1 : 0;
    sync_dirty_and_preview();
    sxngui_app_request_repaint(&g_app);
}

static void on_ok(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    if (g_dirty)
    {
        if (apply_changes() != 0)
        {
            sxngui_app_request_repaint(&g_app);
            return;
        }
    }
    sxngui_app_quit(&g_app, 0);
}

static void on_cancel(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    sxngui_app_quit(&g_app, 0);
}

static void on_apply(struct sxgui_widget *widget, void *user)
{
    (void)widget;
    (void)user;
    (void)apply_changes();
    sxngui_app_request_repaint(&g_app);
}

static void on_tick(struct sxngui_app *app)
{
    refresh_active_time();
    sync_dirty_and_preview();
    sxngui_app_request_repaint(app);
}

int main(int argc, char **argv)
{
    int i;
    int result;

    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
    {
        sxn_exit(run_selftest());
    }

    for (i = 0; i < PRESET_COUNT; ++i)
    {
        k_preset_ptrs[i] = k_presets[i].label;
    }

    refresh_active_time();
    (void)snprintf(g_tz_buf, sizeof(g_tz_buf), "%s", g_active_tz);
    g_rtc_local = g_active_rtc_local;
    g_status_text[0] = '\0';
    format_local_now(g_set_buf, sizeof(g_set_buf));

    g_widgets[TABS] = sxgui_tabs(sx_rect_make(0, 0, 0, 0), k_tab_labels, TAB_COUNT, PAGE_TIMEZONE);
    g_widgets[TABS].on_action = on_tab;

    g_widgets[DT_GROUP] = sxgui_groupbox(sx_rect_make(0, 0, 0, 0), "Current Date and Time");
    g_widgets[DT_LOCAL_TEXT] = sxgui_label(sx_rect_make(0, 0, 0, 0), g_dt_local_text);
    g_widgets[DT_UTC_TEXT] = sxgui_label(sx_rect_make(0, 0, 0, 0), g_dt_utc_text);
    g_widgets[DT_ZONE_TEXT] = sxgui_label(sx_rect_make(0, 0, 0, 0), g_dt_zone_text);
    g_widgets[DT_RTC_TEXT] = sxgui_label(sx_rect_make(0, 0, 0, 0), g_dt_rtc_text);
    g_widgets[DT_SET_GROUP] = sxgui_groupbox(sx_rect_make(0, 0, 0, 0), "Set Date and Time");
    g_widgets[DT_SET_LABEL] = sxgui_label(sx_rect_make(0, 0, 0, 0), "Local:");
    g_widgets[DT_SET_FIELD] = sxgui_textfield(sx_rect_make(0, 0, 0, 0), g_set_buf, sizeof(g_set_buf));
    g_widgets[DT_SET_BTN] = sxgui_button(sx_rect_make(0, 0, 0, 0), "Set", on_set_date, 0);

    g_widgets[TZ_GROUP] = sxgui_groupbox(sx_rect_make(0, 0, 0, 0), "Time Zone");
    g_widgets[TZ_PRESET_LABEL] = sxgui_label(sx_rect_make(0, 0, 0, 0), "Preset:");
    g_widgets[TZ_PRESET_COMBO] = sxgui_combobox(
        sx_rect_make(0, 0, 0, 0), k_preset_ptrs, PRESET_COUNT, find_preset_index(g_tz_buf));
    g_widgets[TZ_PRESET_COMBO].on_action = on_preset;
    g_widgets[TZ_CUSTOM_LABEL] = sxgui_label(sx_rect_make(0, 0, 0, 0), "POSIX TZ:");
    g_widgets[TZ_CUSTOM_FIELD] = sxgui_textfield(sx_rect_make(0, 0, 0, 0), g_tz_buf, sizeof(g_tz_buf));
    g_widgets[TZ_CUSTOM_FIELD].on_action = on_tz_edit;
    g_widgets[TZ_PREVIEW_TEXT] = sxgui_label(sx_rect_make(0, 0, 0, 0), g_preview_text);

    g_widgets[TZ_RTC_GROUP] = sxgui_groupbox(sx_rect_make(0, 0, 0, 0), "Hardware Clock (CMOS RTC)");
    g_widgets[TZ_RTC_LOCAL_CHK] = sxgui_checkbox(
        sx_rect_make(0, 0, 0, 0), "CMOS RTC stores local time (dual-boot)", g_rtc_local);
    g_widgets[TZ_RTC_LOCAL_CHK].on_action = on_rtc_toggle;

    g_widgets[STATUS_LABEL] = sxgui_label(sx_rect_make(0, 0, 0, 0), g_status_text);
    g_widgets[BTN_OK] = sxgui_button(sx_rect_make(0, 0, 0, 0), "OK", on_ok, 0);
    g_widgets[BTN_CANCEL] = sxgui_button(sx_rect_make(0, 0, 0, 0), "Cancel", on_cancel, 0);
    g_widgets[BTN_APPLY] = sxgui_button(sx_rect_make(0, 0, 0, 0), "Apply", on_apply, 0);

    sync_dirty_and_preview();
    show_page();

    result = sxngui_app_init(&g_app, &sun_resources, g_widgets, WIDGET_COUNT);
    if (result < 0)
    {
        (void)sxn_log("timedate: window unavailable");
        sxn_exit(1);
    }
    g_app.on_resize = layout;
    g_app.on_tick = on_tick;
    g_app.tick_interval_ms = 500;
    (void)sxngui_app_set_content_size(&g_app, 450, 330);
    layout(&g_app);
    result = sxngui_app_run(&g_app);
    sxn_exit(result);
    return 0;
}
