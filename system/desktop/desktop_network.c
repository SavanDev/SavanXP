#include "desktop.h"

#include "sxn/sxn.h"

#include <stdio.h>

enum network_state
{
    NETWORK_UNAVAILABLE,
    NETWORK_NO_ADAPTER,
    NETWORK_INACTIVE,
    NETWORK_CONNECTED,
};

struct network_status
{
    enum network_state state;
    uint32_t ipv4;
    uint32_t gateway;
};

static long g_device = -1;
static struct network_status g_status;
static unsigned int g_revision;
static unsigned int g_popup_revision;

int desktop_network_refresh(void)
{
    struct savanxp_net_info info = {0};
    struct network_status status = {0};

    if (g_device < 0)
    {
        g_device = sxn_open_device("net0", SXN_DEVICE_READ);
    }
    if (g_device >= 0 && sxn_device_control(g_device, NET_IOC_GET_INFO, (unsigned long)&info) == 0)
    {
        if (!info.present)
        {
            status.state = NETWORK_NO_ADAPTER;
        }
        else if (!info.up || !info.link || !info.ipv4)
        {
            status.state = NETWORK_INACTIVE;
        }
        else
        {
            status.state = NETWORK_CONNECTED;
            status.ipv4 = info.ipv4;
            status.gateway = info.gateway;
        }
    }
    if (status.state == g_status.state &&
        status.ipv4 == g_status.ipv4 && status.gateway == g_status.gateway)
    {
        return 0;
    }
    g_status = status;
    ++g_revision;
    return 1;
}

void desktop_network_shutdown(void)
{
    if (g_device >= 0)
    {
        (void)sxn_close(g_device);
        g_device = -1;
    }
}

void desktop_network_paint_badge(struct sx_painter *painter, int x, int y)
{
    if (g_status.state == NETWORK_CONNECTED)
    {
        sx_painter_fill_rect(painter, sx_rect_make(x + 10, y + 10, 6, 6), 0xff174325u);
        sx_painter_fill_rect(painter, sx_rect_make(x + 11, y + 11, 4, 4), 0xff51cc69u);
    }
    else if (g_status.state == NETWORK_INACTIVE)
    {
        sx_painter_fill_rect(painter, sx_rect_make(x + 9, y + 12, 7, 4), 0xff5c390bu);
        sx_painter_fill_rect(painter, sx_rect_make(x + 10, y + 13, 5, 2), 0xffffc451u);
    }
    else
    {
        sx_painter_fill_rect(painter, sx_rect_make(x + 9, y + 9, 7, 7), 0xff852326u);
        sx_painter_draw_line(painter, x + 10, y + 10, x + 14, y + 14, 0xffffffffu);
        sx_painter_draw_line(painter, x + 14, y + 10, x + 10, y + 14, 0xffffffffu);
    }
}

static void draw_address(struct sx_painter *painter, const char *label, int y, uint32_t address)
{
    char line[48];

    if (address)
    {
        snprintf(line, sizeof(line), "%s %u.%u.%u.%u", label,
            address >> 24, (address >> 16) & 255u, (address >> 8) & 255u, address & 255u);
    }
    else
    {
        snprintf(line, sizeof(line), "%s Unavailable", label);
    }
    sx_painter_draw_text(painter, 10, y, line, SXGUI_COLOR_TEXT);
}

static void network_paint(struct desktop_surface *surface)
{
    static const char *const labels[] = {
        "Network status unavailable", "No network adapter", "Not connected", "Connected",
    };
    struct sx_bitmap bitmap;
    struct sx_painter painter;
    struct sx_rect frame = sx_rect_make(0, 0, (int)surface->info.width, (int)surface->info.height);
    int row;

    sx_bitmap_wrap(&bitmap, surface->pixels, &surface->info, SX_PIXEL_FORMAT_BGRX8888);
    sx_painter_init(&painter, &bitmap);
    sx_painter_fill_rect(&painter, frame, SXGUI_COLOR_FACE);
    desktop_bevel(&painter, frame, 0);
    (void)sx_painter_set_font(&painter, SX_FONT_UI_TITLE);
    row = sx_painter_text_height(&painter) + 17;
    sx_painter_draw_text(&painter, 10, 9, "Network status", SXGUI_COLOR_TEXT);
    (void)sx_painter_set_font(&painter, SX_FONT_UI);
    sx_painter_draw_text(&painter, 10, row, labels[g_status.state], SXGUI_COLOR_TEXT);
    if (g_status.state == NETWORK_CONNECTED)
    {
        int step = sx_painter_text_height(&painter) + 5;

        draw_address(&painter, "IPv4:", row + step, g_status.ipv4);
        draw_address(&painter, "Gateway:", row + 2 * step, g_status.gateway);
    }
    g_popup_revision = g_revision;
}

static int network_open(void)
{
    return 0;
}

static void network_close(void)
{
}

static uint32_t network_pointer(struct desktop_surface *surface, const struct savanxp_gui_pointer_event *pointer)
{
    (void)surface;
    (void)pointer;
    return DESKTOP_ACTION_NONE;
}

static uint32_t network_tick(void)
{
    return g_popup_revision == g_revision ? DESKTOP_ACTION_NONE : DESKTOP_ACTION_REPAINT;
}

const struct desktop_popup_ops desktop_network_ops = {
    .width = 216,
    .height = 102,
    .anchor_right = 1,
    .open = network_open,
    .close = network_close,
    .pointer = network_pointer,
    .tick = network_tick,
    .paint = network_paint,
};
