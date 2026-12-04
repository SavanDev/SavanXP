#include "desktop.h"
#include "wm/wm_shell_protocol.h"

#include "shell/desktop_icons.h"
#include "start_logo.h"
#include "sxn/sxn.h"
#include "sxn/sxnaudio.h"

#include <string.h>

/*
 * The taskbar: the desktop's panel window, not windowd chrome.
 *
 * The explorer.exe model: windowd manages windows, the shell shows them. It
 * lists the open windows and carries the Start button, which opens the Start
 * menu (desktop_startmenu.c) with progman's catalog as a flat list. The
 * notification area opens popups for network status, keyboard layout,
 * volume and the calendar.
 *
 * What it cannot know on its own -- which windows exist, which is active, which
 * is minimized -- windowd tells it through the window list section
 * (wm/wm_shell_protocol.h), and clicks go back as requests on the shell's
 * request pipe. The taskbar NEVER activates a window by itself: it asks, and
 * windowd decides.
 */

#define TASKBAR_BUTTON_MAX_WIDTH 160
#define TASKBAR_BUTTON_MIN_WIDTH 40
#define TASKBAR_BUTTON_GAP 2
#define TASKBAR_MARGIN_X 2
/* The two highlight lines along the top edge count toward the top margin, so
 * the bottom one is smaller: one free row above the items and one below. */
#define TASKBAR_MARGIN_Y 3
#define TASKBAR_MARGIN_BOTTOM 1
#define TASKBAR_ICON_SIZE 16
/* The tray is one sunken well with flat buttons side by side. */
#define TASKBAR_TRAY_INSET 2
#define TASKBAR_NETWORK_WIDTH 24
#define TASKBAR_LAYOUT_WIDTH 30
#define TASKBAR_VOLUME_WIDTH 24
#define TASKBAR_CLOCK_WIDTH 56
#define TASKBAR_TRAY_WIDTH \
    ((TASKBAR_TRAY_INSET * 2) + TASKBAR_NETWORK_WIDTH + TASKBAR_LAYOUT_WIDTH + TASKBAR_VOLUME_WIDTH + TASKBAR_CLOCK_WIDTH)
#define TASKBAR_START_WIDTH 64
#define TASKBAR_HIT_START (-3)
#define TASKBAR_HIT_LAYOUT (-2)
#define TASKBAR_HIT_VOLUME (-4)
#define TASKBAR_HIT_CLOCK (-5)
#define TASKBAR_HIT_NETWORK (-6)

/* Control requests on open device handles supply the tray indicators. Popups
 * can request an immediate refresh through DESKTOP_ACTION_TASKBAR_CHANGED.
 * Polling catches external changes, including USB network hotplug. */
#define TASKBAR_LAYOUT_POLL_FRAMES 30
/* Indexed by savanxp_keyboard_layout. */
static const char *k_layout_labels[SAVANXP_KEYBOARD_LAYOUT_COUNT] = {"LA", "EN", "ES"};

/* /dev/audio0, for the read control requests only. */
static long g_audio_device = -1;
static int g_audio_muted = 0;
static int g_audio_volume = 100;

/* The speaker button uses the same art as the media player (Icon Naming
 * Specification names): the generator packs it into start_logo.h, so there
 * are not two drawings to drift apart. The thirds are the player's
 * (mediaplayer.c): 0..33 low, 34..66 medium, 67..100 high. */
static const struct savanxp_embedded_bitmap_asset *taskbar_volume_glyph(void)
{
    if (g_audio_muted || g_audio_volume <= 0)
    {
        return &k_volume_muted;
    }
    if (g_audio_volume < 34)
    {
        return &k_volume_low;
    }
    if (g_audio_volume < 67)
    {
        return &k_volume_medium;
    }
    return &k_volume_high;
}

static uint32_t task_menu_window(void);

static const struct savanxp_wm_window_list *g_list;
/* A stable copy to paint from: the WM writes the section at any moment, so a
 * consistent snapshot is taken and drawn from. */
static struct savanxp_wm_window_list g_snapshot;
static int g_pressed_index = -1;
/* The item a right click pressed (a task button's index, or -1 for the bare
 * bar), or -2 for none. */
static int g_context_pressed = -2;
static int g_active_layout = SAVANXP_KEYBOARD_LAYOUT_EN;
static long g_keyboard_device = -1;

/* W2K-style clock: HH:MM from the RTC (UTC, which is what the RTC gives, see
 * time.h), falling back to uptime when there is no valid RTC. g_clock_stamp
 * is the minute of the day the text shows; -1 forces the first paint. It is
 * refreshed in the same polling pass as the layout and the volume: the RTC
 * has a resolution of one second and the text changes once a minute. */
static char g_clock_text[6] = "00:00";
static long g_clock_stamp = -1;

static void taskbar_clock_format(char *buffer, unsigned int hours, unsigned int minutes)
{
    buffer[0] = (char)('0' + (hours / 10u));
    buffer[1] = (char)('0' + (hours % 10u));
    buffer[2] = ':';
    buffer[3] = (char)('0' + (minutes / 10u));
    buffer[4] = (char)('0' + (minutes % 10u));
    buffer[5] = '\0';
}

/* Reads the clock again; non-zero when the text changed. */
static int taskbar_clock_refresh(void)
{
    struct savanxp_realtime now;
    unsigned long stamp;
    char text[6];

    memset(&now, 0, sizeof(now));
    if (desktop_realtime(&now) == 0 && now.valid != 0)
    {
        stamp = ((unsigned long)now.hour * 60UL) + (unsigned long)now.minute;
        taskbar_clock_format(text, (unsigned int)now.hour, (unsigned int)now.minute);
    }
    else
    {
        unsigned long total_minutes = desktop_uptime_ms() / 60000UL;
        unsigned int hours = (unsigned int)((total_minutes / 60UL) % 24UL);
        unsigned int minutes = (unsigned int)(total_minutes % 60UL);

        stamp = total_minutes % (24UL * 60UL);
        taskbar_clock_format(text, hours, minutes);
    }
    if ((long)stamp != g_clock_stamp ||
        text[0] != g_clock_text[0] || text[1] != g_clock_text[1] ||
        text[2] != g_clock_text[2] || text[3] != g_clock_text[3] ||
        text[4] != g_clock_text[4])
    {
        g_clock_stamp = (long)stamp;
        g_clock_text[0] = text[0];
        g_clock_text[1] = text[1];
        g_clock_text[2] = text[2];
        g_clock_text[3] = text[3];
        g_clock_text[4] = text[4];
        g_clock_text[5] = '\0';
        return 1;
    }
    return 0;
}

/*
 * A seqlock read: an odd sequence means the WM is writing, and one that
 * changed between before and after means the copy came out mixed. Either way
 * it is tried again. Without this a repaint could show half an old list and
 * half a new one -- for instance one window's title with another's flag.
 */
static int taskbar_snapshot(void)
{
    int attempt;

    if (g_list == 0)
    {
        return 0;
    }
    for (attempt = 0; attempt < 8; ++attempt)
    {
        uint64_t before = g_list->sequence;
        uint64_t after;

        if ((before & 1u) != 0)
        {
            continue;
        }
        memcpy(&g_snapshot, g_list, sizeof(g_snapshot));
        after = g_list->sequence;
        if (before == after)
        {
            return 1;
        }
    }
    return 0;
}

/*
 * The button's icon: the window's own when the WM sent it, the generic one
 * otherwise. The caller provides `storage` to describe the pixels that live
 * in the snapshot's entry without copying them again -- the same split as
 * windowd_presentation_icon() on the WM's side.
 *
 * The generic icon is no longer all there is to see: until the entry carried
 * the pixels, EVERY window landed here, because icon_id no longer tells apps
 * apart (the baked-in set came down to the generic icon once each binary got
 * its .sxicon, see docs/userland/SXE_FORMAT.md).
 */
static const struct desktop_embedded_bitmap *taskbar_entry_icon(
    const struct savanxp_wm_window_entry *entry,
    struct desktop_embedded_bitmap *storage)
{
    /* The side is checked against the cap and not only against 0: the pixels
     * are a fixed array, and a larger extent would make the blit read past
     * the entry. */
    if (entry != 0 && storage != 0 &&
        entry->icon_extent != 0u && entry->icon_extent <= SAVANXP_WM_WINDOW_ICON_EXTENT)
    {
        storage->width = entry->icon_extent;
        storage->height = entry->icon_extent;
        storage->pixels = entry->icon_pixels;
        return storage;
    }
    return desktop_icon_small((enum desktop_icon_id)(entry != 0 ? entry->icon_id : 0u));
}

static int taskbar_item_height(const struct savanxp_fb_info *info)
{
    return (int)info->height - TASKBAR_MARGIN_Y - TASKBAR_MARGIN_BOTTOM;
}

static int taskbar_button_width(const struct savanxp_fb_info *info, int count)
{
    int usable;
    int width;

    if (count <= 0)
    {
        return 0;
    }
    usable = (int)info->width - (TASKBAR_MARGIN_X * 2) - (TASKBAR_BUTTON_GAP * (count - 1))
        - TASKBAR_TRAY_WIDTH - TASKBAR_BUTTON_GAP
        - TASKBAR_START_WIDTH - TASKBAR_BUTTON_GAP;
    width = usable / count;
    if (width > TASKBAR_BUTTON_MAX_WIDTH)
    {
        width = TASKBAR_BUTTON_MAX_WIDTH;
    }
    return width;
}

static struct sx_rect taskbar_button_rect(const struct savanxp_fb_info *info, int count, int index)
{
    int width = taskbar_button_width(info, count);

    return sx_rect_make(
        TASKBAR_MARGIN_X + TASKBAR_START_WIDTH + TASKBAR_BUTTON_GAP + index * (width + TASKBAR_BUTTON_GAP),
        TASKBAR_MARGIN_Y,
        width,
        taskbar_item_height(info));
}

static struct sx_rect taskbar_start_rect(const struct savanxp_fb_info *info)
{
    return sx_rect_make(
        TASKBAR_MARGIN_X,
        TASKBAR_MARGIN_Y,
        TASKBAR_START_WIDTH,
        taskbar_item_height(info));
}

static struct sx_rect taskbar_tray_rect(const struct savanxp_fb_info *info)
{
    return sx_rect_make(
        (int)info->width - TASKBAR_MARGIN_X - TASKBAR_TRAY_WIDTH,
        TASKBAR_MARGIN_Y,
        TASKBAR_TRAY_WIDTH,
        taskbar_item_height(info));
}

static struct sx_rect taskbar_tray_cell(const struct savanxp_fb_info *info, int offset, int width)
{
    struct sx_rect tray = taskbar_tray_rect(info);

    return sx_rect_make(
        tray.x + TASKBAR_TRAY_INSET + offset,
        tray.y + TASKBAR_TRAY_INSET,
        width,
        tray.height - (TASKBAR_TRAY_INSET * 2));
}

static struct sx_rect taskbar_network_rect(const struct savanxp_fb_info *info)
{
    return taskbar_tray_cell(info, 0, TASKBAR_NETWORK_WIDTH);
}

static struct sx_rect taskbar_layout_rect(const struct savanxp_fb_info *info)
{
    return taskbar_tray_cell(info, TASKBAR_NETWORK_WIDTH, TASKBAR_LAYOUT_WIDTH);
}

static struct sx_rect taskbar_volume_rect(const struct savanxp_fb_info *info)
{
    return taskbar_tray_cell(info, TASKBAR_NETWORK_WIDTH + TASKBAR_LAYOUT_WIDTH, TASKBAR_VOLUME_WIDTH);
}

static struct sx_rect taskbar_clock_rect(const struct savanxp_fb_info *info)
{
    return taskbar_tray_cell(info, TASKBAR_NETWORK_WIDTH + TASKBAR_LAYOUT_WIDTH + TASKBAR_VOLUME_WIDTH, TASKBAR_CLOCK_WIDTH);
}

/* One pixel of border: `top_left` on the top and left edges, `bottom_right`
 * on the bottom and right ones. */
static void taskbar_edges(struct sx_painter *painter, struct sx_rect rect, uint32_t top_left, uint32_t bottom_right)
{
    sx_painter_fill_rect(painter, sx_rect_make(rect.x, rect.y, rect.width, 1), top_left);
    sx_painter_fill_rect(painter, sx_rect_make(rect.x, rect.y, 1, rect.height), top_left);
    sx_painter_fill_rect(painter, sx_rect_make(rect.x, rect.y + rect.height - 1, rect.width, 1), bottom_right);
    sx_painter_fill_rect(painter, sx_rect_make(rect.x + rect.width - 1, rect.y, 1, rect.height), bottom_right);
}

/* The two-pixel Win9x/NT 4 button frame: outer and inner edge. Raised is white
 * and light grey above and to the left, black and dark grey below and to the
 * right; sunken is the mirror image. Returns the area inside the frame. */
static struct sx_rect taskbar_button_frame(struct sx_painter *painter, struct sx_rect rect, int sunken)
{
    uint32_t outer_tl = sunken ? SXGUI_COLOR_SHADOW : SXGUI_COLOR_LIGHT;
    uint32_t outer_br = sunken ? SXGUI_COLOR_LIGHT : SXGUI_COLOR_DARK;
    uint32_t inner_tl = sunken ? SXGUI_COLOR_DARK : SXGUI_COLOR_BEVEL;
    uint32_t inner_br = sunken ? SXGUI_COLOR_BEVEL : SXGUI_COLOR_SHADOW;
    struct sx_rect inner = sx_rect_make(rect.x + 1, rect.y + 1, rect.width - 2, rect.height - 2);

    sx_painter_fill_rect(painter, rect, SXGUI_COLOR_FACE);
    taskbar_edges(painter, rect, outer_tl, outer_br);
    taskbar_edges(painter, inner, inner_tl, inner_br);
    return sx_rect_make(rect.x + 2, rect.y + 2, rect.width - 4, rect.height - 4);
}

/* The pressed task button of Win9x: the face is dithered white and grey. */
static void taskbar_dither(struct sx_painter *painter, struct sx_rect area)
{
    int x;
    int y;

    for (y = 0; y < area.height; ++y)
    {
        for (x = (y & 1); x < area.width; x += 2)
        {
            sx_painter_fill_rect(painter, sx_rect_make(area.x + x, area.y + y, 1, 1), SXGUI_COLOR_LIGHT);
        }
    }
}

static void taskbar_paint_glyph(
    struct sx_painter *painter,
    const struct savanxp_embedded_bitmap_asset *glyph,
    int x,
    int y)
{
    struct savanxp_fb_info info;
    struct sx_bitmap bitmap;

    info.width = glyph->width;
    info.height = glyph->height;
    info.pitch = glyph->width * 4u;
    info.bpp = 32;
    info.buffer_size = info.pitch * glyph->height;
    sx_bitmap_wrap(&bitmap, (uint32_t *)glyph->pixels, &info, SX_PIXEL_FORMAT_BGRA8888);
    sx_painter_blit_bitmap(painter, &bitmap, x, y);
}

static void taskbar_paint(struct desktop_surface *gfx)
{
    struct sx_bitmap bitmap;
    struct sx_painter painter;
    int count = (int)g_snapshot.count;
    int index;

    sx_bitmap_wrap(&bitmap, gfx->pixels, &gfx->info, SX_PIXEL_FORMAT_BGRX8888);
    sx_painter_init(&painter, &bitmap);

    sx_painter_fill_rect(&painter, sx_rect_make(0, 0, (int)gfx->info.width, (int)gfx->info.height), SXGUI_COLOR_FACE);
    /* A light grey line and a white one along the top edge: the bar reads as a
     * surface raised above the desktop, as in NT 4. */
    sx_painter_fill_rect(&painter, sx_rect_make(0, 0, (int)gfx->info.width, 1), SXGUI_COLOR_BEVEL);
    sx_painter_fill_rect(&painter, sx_rect_make(0, 1, (int)gfx->info.width, 1), SXGUI_COLOR_LIGHT);

    {
        /* Start button: logo on the left and bold text, sunken while it is
         * pressed and while the Start menu is open. */
        struct sx_rect start_rect = taskbar_start_rect(&gfx->info);
        const char *start_label = "Start";
        int sunken = (g_pressed_index == TASKBAR_HIT_START) || desktop_popup_is_open(DESKTOP_POPUP_START_MENU);
        int logo_x = start_rect.x + 5 + (sunken ? 1 : 0);
        int logo_y = start_rect.y + (start_rect.height - (int)k_start_logo.height) / 2 + (sunken ? 1 : 0);
        int start_text_x = logo_x + (int)k_start_logo.width + 4;
        int start_text_y;
        int previous_font;

        (void)taskbar_button_frame(&painter, start_rect, sunken);
        taskbar_paint_glyph(&painter, &k_start_logo, logo_x, logo_y);
        /* The label uses the caption face, the closest thing to the bold
         * "Start" of Win9x: there is no bold UI strike. */
        previous_font = sx_painter_set_font(&painter, SX_FONT_UI_TITLE);
        start_text_y = start_rect.y + (start_rect.height - sx_painter_text_height(&painter)) / 2 + (sunken ? 1 : 0);
        sx_painter_draw_text(&painter, start_text_x, start_text_y, start_label, SXGUI_COLOR_TEXT);
        (void)sx_painter_set_font(&painter, previous_font);
    }

    for (index = 0; index < count && index < (int)SAVANXP_WM_MAX_WINDOWS; ++index)
    {
        const struct savanxp_wm_window_entry *entry = &g_snapshot.windows[index];
        struct sx_rect rect = taskbar_button_rect(&gfx->info, count, index);
        int active = (entry->flags & SAVANXP_WM_WINDOW_FLAG_ACTIVE) != 0;
        /* Pressed too while its menu is open, as in Windows XP. */
        int sunken = active || index == g_pressed_index ||
                     (entry->window_id != 0 && entry->window_id == task_menu_window());
        int text_x = rect.x + 6 + (sunken ? 1 : 0);
        struct sx_rect face;
        const struct desktop_embedded_bitmap *icon;
        struct desktop_embedded_bitmap own_icon;
        int previous_font = 0;

        if (rect.width < TASKBAR_BUTTON_MIN_WIDTH)
        {
            break;
        }

        face = taskbar_button_frame(&painter, rect, sunken);
        /* The active window's button is dithered and bold, as in Win9x. A
         * button that is only being pressed keeps the plain face. */
        if (active)
        {
            taskbar_dither(&painter, face);
        }

        icon = taskbar_entry_icon(entry, &own_icon);
        if (icon != 0 && rect.width > TASKBAR_ICON_SIZE + 24)
        {
            struct savanxp_fb_info icon_info;
            struct sx_bitmap icon_bitmap;

            icon_info.width = icon->width;
            icon_info.height = icon->height;
            icon_info.pitch = icon->width * 4u;
            icon_info.bpp = 32;
            icon_info.buffer_size = icon_info.pitch * icon->height;
            sx_bitmap_wrap(&icon_bitmap, (uint32_t *)icon->pixels, &icon_info, SX_PIXEL_FORMAT_BGRA8888);
            sx_painter_blit_bitmap(
                &painter,
                &icon_bitmap,
                text_x,
                rect.y + (rect.height - (int)icon->height) / 2 + (sunken ? 1 : 0));
            text_x += TASKBAR_ICON_SIZE + 4;
        }

        {
            /* The text is clipped to the button: with many windows the buttons
             * narrow and a long title would spill over its neighbour. */
            struct sx_rect clip = sx_rect_make(
                text_x,
                rect.y,
                rect.x + rect.width - 4 - text_x,
                rect.height);
            if (sx_painter_push_clip(&painter, clip))
            {
                int text_y;

                if (active)
                {
                    previous_font = sx_painter_set_font(&painter, SX_FONT_UI_TITLE);
                }
                text_y = rect.y + (rect.height - sx_painter_text_height(&painter)) / 2 + (sunken ? 1 : 0);
                sx_painter_draw_text(&painter, text_x, text_y, entry->title, SXGUI_COLOR_TEXT);
                if (active)
                {
                    (void)sx_painter_set_font(&painter, previous_font);
                }
                sx_painter_pop_clip(&painter);
            }
        }
    }

    {
        /* A pressed tray button moves its content one pixel. */
        struct sx_rect tray = taskbar_tray_rect(&gfx->info);
        struct sx_rect network_rect = taskbar_network_rect(&gfx->info);
        struct sx_rect layout_rect = taskbar_layout_rect(&gfx->info);
        struct sx_rect volume_rect = taskbar_volume_rect(&gfx->info);
        struct sx_rect clock_rect = taskbar_clock_rect(&gfx->info);
        const char *label = k_layout_labels[g_active_layout];
        const struct savanxp_embedded_bitmap_asset *glyph = taskbar_volume_glyph();
        int network_shift = g_pressed_index == TASKBAR_HIT_NETWORK;
        int network_x = network_rect.x + (network_rect.width - (int)k_network_icon.width) / 2 + network_shift;
        int network_y = network_rect.y + (network_rect.height - (int)k_network_icon.height) / 2 + network_shift;
        int layout_shift = (g_pressed_index == TASKBAR_HIT_LAYOUT) ? 1 : 0;
        int volume_shift = (g_pressed_index == TASKBAR_HIT_VOLUME) ? 1 : 0;
        int clock_shift = (g_pressed_index == TASKBAR_HIT_CLOCK) ? 1 : 0;

        sx_painter_fill_rect(&painter, tray, SXGUI_COLOR_FACE);
        taskbar_edges(&painter, tray, SXGUI_COLOR_SHADOW, SXGUI_COLOR_LIGHT);
        taskbar_paint_glyph(&painter, &k_network_icon, network_x, network_y);
        desktop_network_paint_badge(&painter, network_x, network_y);

        sx_painter_draw_text(
            &painter,
            layout_rect.x + (layout_rect.width - gfx_text_width(label)) / 2 + layout_shift,
            layout_rect.y + (layout_rect.height - gfx_text_height()) / 2 + layout_shift,
            label,
            SXGUI_COLOR_TEXT);

        /* The glyph changes with the level and the mute: the popup applies it
         * straight in the kernel and the bar learns of it by polling, like the
         * layout. */
        taskbar_paint_glyph(
            &painter,
            glyph,
            volume_rect.x + (volume_rect.width - (int)glyph->width) / 2 + volume_shift,
            volume_rect.y + (volume_rect.height - (int)glyph->height) / 2 + volume_shift);

        sx_painter_draw_text(
            &painter,
            clock_rect.x + (clock_rect.width - gfx_text_width(g_clock_text)) / 2 + clock_shift,
            clock_rect.y + (clock_rect.height - gfx_text_height()) / 2 + clock_shift,
            g_clock_text,
            SXGUI_COLOR_TEXT);
    }
}

static int taskbar_hit(const struct savanxp_fb_info *info, int x, int y)
{
    int count = (int)g_snapshot.count;
    int index;
    struct sx_rect clock_rect = taskbar_clock_rect(info);
    struct sx_rect layout_rect = taskbar_layout_rect(info);
    struct sx_rect volume_rect = taskbar_volume_rect(info);
    struct sx_rect network_rect = taskbar_network_rect(info);
    struct sx_rect start_rect = taskbar_start_rect(info);

    if (x >= start_rect.x && x < start_rect.x + start_rect.width &&
        y >= start_rect.y && y < start_rect.y + start_rect.height)
    {
        return TASKBAR_HIT_START;
    }

    if (x >= network_rect.x && x < network_rect.x + network_rect.width &&
        y >= network_rect.y && y < network_rect.y + network_rect.height)
    {
        return TASKBAR_HIT_NETWORK;
    }

    if (x >= volume_rect.x && x < volume_rect.x + volume_rect.width &&
        y >= volume_rect.y && y < volume_rect.y + volume_rect.height)
    {
        return TASKBAR_HIT_VOLUME;
    }

    if (x >= clock_rect.x && x < clock_rect.x + clock_rect.width &&
        y >= clock_rect.y && y < clock_rect.y + clock_rect.height)
    {
        return TASKBAR_HIT_CLOCK;
    }

    if (x >= layout_rect.x && x < layout_rect.x + layout_rect.width &&
        y >= layout_rect.y && y < layout_rect.y + layout_rect.height)
    {
        return TASKBAR_HIT_LAYOUT;
    }

    for (index = 0; index < count && index < (int)SAVANXP_WM_MAX_WINDOWS; ++index)
    {
        struct sx_rect rect = taskbar_button_rect(info, count, index);
        if (rect.width < TASKBAR_BUTTON_MIN_WIDTH)
        {
            break;
        }
        if (x >= rect.x && x < rect.x + rect.width &&
            y >= rect.y && y < rect.y + rect.height)
        {
            return index;
        }
    }
    return -1;
}

static void taskbar_request(uint32_t action, uint32_t window_id)
{
    struct savanxp_wm_shell_request request;

    memset(&request, 0, sizeof(request));
    request.action = action;
    request.window_id = window_id;
    desktop_shell_request(&request);
}

/* Polling countdown for the indicators and the clock, in loop passes. */
static unsigned int g_indicator_countdown = 0;
static uint32_t g_last_buttons = 0;
static uint64_t g_last_sequence = 0;

int desktop_taskbar_init(void)
{
    /* windowd mapped it for the shell when it connected (sxnwm_shell). */
    g_list = desktop_window_list();
    if (g_list == 0)
    {
        desktop_log("desktop: could not map the window list\n");
        return -1;
    }

    /* Only for the layout control request: /dev/keyboard has no events to
     * read. */
    g_keyboard_device = sxn_open_device("keyboard", SXN_DEVICE_READ);
    /* Only for the volume read requests -- nothing is ever written through
     * it. Without audio there is no speaker to show: the button stays as is.
     * Read and write, as the POSIX audio_open asks. */
    g_audio_device = sxn_open_device("audio0", SXN_DEVICE_READ | SXN_DEVICE_WRITE);
    (void)desktop_taskbar_refresh_indicators();
    (void)taskbar_clock_refresh();
    return 0;
}

void desktop_taskbar_shutdown(void)
{
    if (g_keyboard_device >= 0)
    {
        (void)sxn_close(g_keyboard_device);
        g_keyboard_device = -1;
    }
    if (g_audio_device >= 0)
    {
        (void)sxn_close(g_audio_device);
        g_audio_device = -1;
    }
    desktop_network_shutdown();
    /* The list is the connection's: it goes with it. */
    g_list = 0;
}

int desktop_taskbar_refresh_indicators(void)
{
    int changed = desktop_network_refresh();

    if (g_keyboard_device >= 0)
    {
        long layout = sxn_device_control(g_keyboard_device, INPUT_IOC_GET_LAYOUT, 0);
        if (layout >= 0 && layout < SAVANXP_KEYBOARD_LAYOUT_COUNT &&
            (int)layout != g_active_layout)
        {
            g_active_layout = (int)layout;
            changed = 1;
        }
    }
    if (g_audio_device >= 0)
    {
        long muted = sxn_device_control(g_audio_device, AUDIO_IOC_GET_MUTED, 0);
        long volume = sxn_device_control(g_audio_device, AUDIO_IOC_GET_VOLUME, 0);
        if ((muted == 0 || muted == 1) && (int)muted != g_audio_muted)
        {
            g_audio_muted = (int)muted;
            changed = 1;
        }
        if (volume >= 0 && volume <= 100 && (int)volume != g_audio_volume)
        {
            g_audio_volume = (int)volume;
            changed = 1;
        }
    }
    return changed;
}

static const struct sxgui_menu_item k_taskbar_menu_items[] = {
    {"Task Manager...", 1, 0},
};

static const struct sxgui_menu k_taskbar_menu = {
    0,
    k_taskbar_menu_items,
    (int)(sizeof(k_taskbar_menu_items) / sizeof(k_taskbar_menu_items[0])),
};

static void taskbar_menu_command(int id)
{
    if (id == 1)
    {
        desktop_open_task_manager();
    }
}

/* A task button's menu: the window's system menu, as Windows XP shows it
 * for a right click on the button. Each item asks windowd; what is enabled
 * follows the window's state in the list. Move and Size are left out: windowd
 * has no keyboard move or size mode for them to start. */
#define TASKBAR_CMD_RESTORE 1
#define TASKBAR_CMD_MINIMIZE 2
#define TASKBAR_CMD_MAXIMIZE 3
#define TASKBAR_CMD_CLOSE 4

static struct sxgui_menu_item g_task_menu_items[] = {
    {"Restore", TASKBAR_CMD_RESTORE, 0},
    {"Minimize", TASKBAR_CMD_MINIMIZE, 0},
    {"Maximize", TASKBAR_CMD_MAXIMIZE, 0},
    {0, 0, 0},
    {"Close", TASKBAR_CMD_CLOSE, 0},
};

static const struct sxgui_menu k_task_menu = {
    0,
    g_task_menu_items,
    (int)(sizeof(g_task_menu_items) / sizeof(g_task_menu_items[0])),
};

/* The window the open task menu is about; its button stays pressed while the
 * menu is open. 0 when none. */
static uint32_t g_task_menu_window = 0;

static void task_menu_command(int id)
{
    uint32_t window_id = g_task_menu_window;

    g_task_menu_window = 0;
    if (window_id == 0)
    {
        return;
    }
    if (id == TASKBAR_CMD_RESTORE)
    {
        taskbar_request(SAVANXP_WM_SHELL_RESTORE, window_id);
    }
    else if (id == TASKBAR_CMD_MINIMIZE)
    {
        taskbar_request(SAVANXP_WM_SHELL_MINIMIZE, window_id);
    }
    else if (id == TASKBAR_CMD_MAXIMIZE)
    {
        taskbar_request(SAVANXP_WM_SHELL_MAXIMIZE, window_id);
    }
    else if (id == TASKBAR_CMD_CLOSE)
    {
        taskbar_request(SAVANXP_WM_SHELL_CLOSE, window_id);
    }
}

static void set_task_item(int id, int enabled)
{
    for (size_t index = 0; index < sizeof(g_task_menu_items) / sizeof(g_task_menu_items[0]); ++index)
    {
        if (g_task_menu_items[index].id == id && g_task_menu_items[index].text != 0)
        {
            g_task_menu_items[index].flags = enabled ? 0u : SXGUI_MENU_DISABLED;
        }
    }
}

static void open_task_menu(const struct savanxp_wm_window_entry *entry, int x, int y)
{
    int minimized = (entry->flags & SAVANXP_WM_WINDOW_FLAG_MINIMIZED) != 0;
    int maximized = (entry->flags & SAVANXP_WM_WINDOW_FLAG_MAXIMIZED) != 0;
    int fixed = (entry->flags & SAVANXP_WM_WINDOW_FLAG_FIXED_SIZE) != 0;

    set_task_item(TASKBAR_CMD_RESTORE, minimized || maximized);
    set_task_item(TASKBAR_CMD_MINIMIZE, !minimized);
    set_task_item(TASKBAR_CMD_MAXIMIZE, !fixed && (minimized || !maximized));
    desktop_context_menu(&k_task_menu, task_menu_command, x, y);
    /* After opening: opening closes the popups, and with them a menu before. */
    g_task_menu_window = desktop_popup_is_open(DESKTOP_POPUP_CONTEXT_MENU) ? entry->window_id : 0;
}

/* The task menu's window, while its menu is still open. */
static uint32_t task_menu_window(void)
{
    if (g_task_menu_window != 0 && !desktop_popup_is_open(DESKTOP_POPUP_CONTEXT_MENU))
    {
        g_task_menu_window = 0;
    }
    return g_task_menu_window;
}

uint32_t desktop_taskbar_pointer(const struct desktop_surface *gfx, const struct savanxp_gui_pointer_event *pointer)
{
    uint32_t down = pointer->buttons & ~g_last_buttons;
    uint32_t up = g_last_buttons & ~pointer->buttons;
    int index = taskbar_hit(&gfx->info, pointer->x, pointer->y);
    uint32_t actions = DESKTOP_ACTION_NONE;

    g_last_buttons = pointer->buttons;
    if ((down & SAVANXP_MOUSE_BUTTON_RIGHT) != 0)
    {
        g_context_pressed = index >= -1 ? index : -2;
    }
    if ((up & SAVANXP_MOUSE_BUTTON_RIGHT) != 0)
    {
        /* The menus open on release, above the reserved strip: the blank
         * taskbar's, or a task button's for its window. The Start button and
         * the tray items keep their own interactions. */
        int top = (int)desktop_main_window()->info.height - (int)gfx->info.height;

        if (g_context_pressed == -1 && index == -1)
        {
            desktop_context_menu(&k_taskbar_menu, taskbar_menu_command, pointer->x, top);
        }
        else if (index >= 0 && index == g_context_pressed && index < (int)g_snapshot.count)
        {
            open_task_menu(&g_snapshot.windows[index], pointer->x, top);
        }
        g_context_pressed = -2;
        actions |= DESKTOP_ACTION_REPAINT;
    }
    if ((down & SAVANXP_MOUSE_BUTTON_LEFT) != 0)
    {
        g_pressed_index = index;
        return DESKTOP_ACTION_REPAINT;
    }
    if ((up & SAVANXP_MOUSE_BUTTON_LEFT) == 0)
    {
        return actions;
    }

    if (index == TASKBAR_HIT_START && index == g_pressed_index)
    {
        desktop_toggle_popup(DESKTOP_POPUP_START_MENU);
    }
    else if (index == TASKBAR_HIT_LAYOUT && index == g_pressed_index)
    {
        desktop_toggle_popup(DESKTOP_POPUP_KEYBOARD);
    }
    else if (index == TASKBAR_HIT_NETWORK && index == g_pressed_index)
    {
        desktop_toggle_popup(DESKTOP_POPUP_NETWORK);
    }
    else if (index == TASKBAR_HIT_VOLUME && index == g_pressed_index)
    {
        desktop_toggle_popup(DESKTOP_POPUP_VOLUME);
    }
    else if (index == TASKBAR_HIT_CLOCK && index == g_pressed_index)
    {
        desktop_toggle_popup(DESKTOP_POPUP_CLOCK);
    }
    else if (index >= 0 && index == g_pressed_index && index < (int)g_snapshot.count)
    {
        const struct savanxp_wm_window_entry *entry = &g_snapshot.windows[index];
        /* A click on the window that is ALREADY active minimizes it, as in
         * Win95: the button is a toggle, not just "bring this to me". */
        int active = (entry->flags & SAVANXP_WM_WINDOW_FLAG_ACTIVE) != 0;
        int minimized = (entry->flags & SAVANXP_WM_WINDOW_FLAG_MINIMIZED) != 0;

        desktop_close_popups();
        taskbar_request(
            (active && !minimized) ? SAVANXP_WM_SHELL_MINIMIZE : SAVANXP_WM_SHELL_ACTIVATE,
            entry->window_id);
    }
    g_pressed_index = -1;
    actions |= DESKTOP_ACTION_REPAINT;
    return actions;
}

uint32_t desktop_taskbar_tick(void)
{
    uint32_t actions = DESKTOP_ACTION_NONE;

    if (g_list != 0 && g_list->sequence != g_last_sequence && taskbar_snapshot())
    {
        g_last_sequence = g_snapshot.sequence;
        actions |= DESKTOP_ACTION_REPAINT;
    }

    /* Changes made outside the desktop are caught here. The clock goes in the
     * same pass: the RTC has a resolution of one second and the text changes
     * once a minute. */
    if (g_indicator_countdown == 0)
    {
        int clock_changed = taskbar_clock_refresh();
        int indicators_changed = desktop_taskbar_refresh_indicators();

        if (clock_changed || indicators_changed)
        {
            actions |= DESKTOP_ACTION_REPAINT;
        }
        g_indicator_countdown = TASKBAR_LAYOUT_POLL_FRAMES;
    }
    else
    {
        g_indicator_countdown -= 1;
    }
    return actions;
}

void desktop_taskbar_paint(struct desktop_surface *gfx)
{
    taskbar_paint(gfx);
}

int desktop_taskbar_not_responding(uint32_t *window_id, char *title, size_t capacity)
{
    uint32_t index;

    for (index = 0; index < g_snapshot.count && index < SAVANXP_WM_MAX_WINDOWS; ++index)
    {
        const struct savanxp_wm_window_entry *entry = &g_snapshot.windows[index];
        size_t length = 0;

        if ((entry->flags & SAVANXP_WM_WINDOW_FLAG_NOT_RESPONDING) == 0u)
        {
            continue;
        }
        *window_id = entry->window_id;
        while (length + 1u < capacity && length < sizeof(entry->title) && entry->title[length] != '\0')
        {
            title[length] = entry->title[length];
            length += 1u;
        }
        if (capacity != 0u)
        {
            title[length] = '\0';
        }
        return 1;
    }
    return 0;
}

uint32_t desktop_taskbar_active_window(void)
{
    uint32_t index;

    for (index = 0; index < g_snapshot.count && index < SAVANXP_WM_MAX_WINDOWS; ++index)
    {
        const struct savanxp_wm_window_entry *entry = &g_snapshot.windows[index];

        if ((entry->flags & SAVANXP_WM_WINDOW_FLAG_ACTIVE) != 0u &&
            (entry->flags & SAVANXP_WM_WINDOW_FLAG_MINIMIZED) == 0u)
        {
            return entry->window_id;
        }
    }
    return 0;
}

const struct desktop_embedded_bitmap *desktop_taskbar_process_icon(
    uint32_t pid, struct desktop_embedded_bitmap *storage)
{
    uint32_t index;

    if (pid == 0u)
    {
        return 0;
    }
    /* Window ids are pids (windowd lists one entry per process window). */
    for (index = 0; index < g_snapshot.count && index < SAVANXP_WM_MAX_WINDOWS; ++index)
    {
        if (g_snapshot.windows[index].window_id == pid)
        {
            return taskbar_entry_icon(&g_snapshot.windows[index], storage);
        }
    }
    return 0;
}
