#include "sxgfx/sxgui.h"

#include <stdlib.h>
#include <string.h>

static const struct sxgui_host *g_sxgui_host;
static int g_sxgui_host_set;

/* Defined by the program's runtime, not here: POSIX's application frame
 * (sxgui_app.c) or SUN's (system/runtime/sxngui.c). No weak default either --
 * in libsxgui.so the loader would find it before the program's, which it
 * searches last. A weak reference instead: a program built before the toolkit
 * split defines none, and gets a toolkit without a clock or a clipboard rather
 * than one that does not load. */
extern const struct sxgui_host *sxgui_default_host(void) __attribute__((weak));

void sxgui_set_host(const struct sxgui_host *host)
{
    g_sxgui_host = host;
    g_sxgui_host_set = host != 0;
}

static const struct sxgui_host *sxgui_host(void)
{
    if (!g_sxgui_host_set)
    {
        g_sxgui_host = sxgui_default_host != 0 ? sxgui_default_host() : 0;
        g_sxgui_host_set = 1;
    }
    return g_sxgui_host;
}

static unsigned long sxgui_uptime_ms(void)
{
    const struct sxgui_host *host = sxgui_host();
    return host != 0 && host->uptime_ms != 0 ? host->uptime_ms() : 0;
}

static int sxgui_clipboard_get(char *buffer, int capacity)
{
    const struct sxgui_host *host = sxgui_host();
    return host != 0 && host->clipboard_get_text != 0 ? host->clipboard_get_text(buffer, capacity) : 0;
}

static int sxgui_clipboard_set(const char *text)
{
    const struct sxgui_host *host = sxgui_host();
    return host != 0 && host->clipboard_set_text != 0 ? host->clipboard_set_text(text) : -1;
}

/* The formats' table, found the same way as the host and weak for the same
 * reason: a program built before it defines none, and keeps a toolkit with
 * text only. */
extern const struct sxgui_host_clipboard *sxgui_default_host_clipboard(void) __attribute__((weak));

static const struct sxgui_host_clipboard *g_sxgui_host_clipboard;
static int g_sxgui_host_clipboard_set;

void sxgui_set_host_clipboard(const struct sxgui_host_clipboard *host)
{
    g_sxgui_host_clipboard = host;
    g_sxgui_host_clipboard_set = host != 0;
}

static const struct sxgui_host_clipboard *sxgui_host_clipboard(void)
{
    if (!g_sxgui_host_clipboard_set)
    {
        g_sxgui_host_clipboard = sxgui_default_host_clipboard != 0 ? sxgui_default_host_clipboard() : 0;
        g_sxgui_host_clipboard_set = 1;
    }
    return g_sxgui_host_clipboard;
}

int sxgui_clipboard_set_formats(const struct sxgui_clipboard_format *formats, int count)
{
    const struct sxgui_host_clipboard *host = sxgui_host_clipboard();
    return host != 0 && host->set_formats != 0 ? host->set_formats(formats, count) : -1;
}

int sxgui_clipboard_get_format(const char *name, void *buffer, int capacity)
{
    const struct sxgui_host_clipboard *host = sxgui_host_clipboard();
    return host != 0 && host->get_format != 0 ? host->get_format(name, buffer, capacity) : -1;
}

int sxgui_clipboard_enum_format(int index, char *name, int name_capacity)
{
    const struct sxgui_host_clipboard *host = sxgui_host_clipboard();
    return host != 0 && host->enum_format != 0 ? host->enum_format(index, name, name_capacity) : -1;
}

int sxgui_clipboard_has_format(const char *name)
{
    /* A zero-capacity read copies nothing and still says whether it is
     * there. */
    return sxgui_clipboard_get_format(name, 0, 0) >= 0;
}

/* ---- low level chrome helpers ------------------------------------------- */

/* THE BEVEL DRAWING IS NOT HERE: it lives in sxgfx/sxchrome.h, because the
 * toolkit is not the only thing that paints the system's chrome -- windowd's
 * window frame and an app that paints its own content hit the same borders,
 * and each used to have its own copy. What stays here are the internal names
 * the rest of the file uses, as wrappers the compiler inlines. */

static void sxgui_draw_raised(struct sx_painter *painter, struct sx_rect rect)
{
    sxchrome_draw_raised(painter, rect);
}

static void sxgui_draw_sunken(struct sx_painter *painter, struct sx_rect rect)
{
    sxchrome_draw_sunken(painter, rect);
}

static void sxgui_draw_pressed(struct sx_painter *painter, struct sx_rect rect)
{
    sxchrome_draw_sunken(painter, rect);
}

/* Public, for the app that paints its own content (see sxgfx/sxgui.h). */
void sxgui_draw_raised_edge(struct sx_painter *painter, struct sx_rect rect)
{
    sxchrome_draw_raised(painter, rect);
}

void sxgui_draw_sunken_edge(struct sx_painter *painter, struct sx_rect rect)
{
    sxchrome_draw_sunken(painter, rect);
}

static void sxgui_draw_inset(struct sx_painter *painter, struct sx_rect rect)
{
    sxchrome_draw_inset(painter, rect);
}

static void sxgui_draw_etched(struct sx_painter *painter, struct sx_rect rect)
{
    sxchrome_draw_etched(painter, rect);
}

static void sxgui_draw_focus_rect(struct sx_painter *painter, struct sx_rect rect)
{
    sxchrome_draw_focus_rect(painter, rect);
}

/* Two-colour 50% pattern. It is the background of the scroll bars' trough:
 * flat grey looks like an empty box, the pattern looks like a rail. */
static void sxgui_fill_checker(struct sx_painter *painter, struct sx_rect rect, uint32_t base, uint32_t dots)
{
    struct sx_brush brush = sx_brush_pattern(sx_pattern_checker_50, dots, base);
    sx_painter_fill_rect_brush(painter, rect, &brush);
}

static struct sx_rect sxgui_inset(struct sx_rect rect, int amount)
{
    return sx_rect_make(rect.x + amount, rect.y + amount, rect.width - amount * 2, rect.height - amount * 2);
}

static int sxgui_row_height(void)
{
    return gfx_text_height() + 4;
}

/* ---- scrollbar machinery (shared by the widget and the listbox) --------- */

/* SXGUI_SCROLLBAR_THICKNESS lives in the header: an app that divides a
 * listbox's width into columns needs to subtract it. */
#define SXGUI_SCROLLBAR_MIN_THUMB 8

enum sxgui_scroll_part {
    SXGUI_SCROLL_NONE = 0,
    SXGUI_SCROLL_LINE_BACK,
    SXGUI_SCROLL_LINE_FORWARD,
    SXGUI_SCROLL_PAGE_BACK,
    SXGUI_SCROLL_PAGE_FORWARD,
    SXGUI_SCROLL_THUMB
};

struct sxgui_scroll_metrics {
    struct sx_rect button_back;
    struct sx_rect button_forward;
    struct sx_rect track;
    struct sx_rect thumb;
    int horizontal;
    int range_min;
    int range_max;
    int page;
    int value;
};

static int sxgui_clamp_int(int value, int low, int high)
{
    if (value < low)
    {
        return low;
    }
    if (value > high)
    {
        return high;
    }
    return value;
}

static void sxgui_scroll_metrics_init(
    struct sxgui_scroll_metrics *metrics,
    struct sx_rect rect,
    int horizontal,
    int range_min,
    int range_max,
    int page,
    int value)
{
    int length = horizontal ? rect.width : rect.height;
    int button = SXGUI_SCROLLBAR_THICKNESS;
    int track_length;
    int span;
    int thumb_length;
    int offset_range;
    int thumb_offset;

    if (button * 2 > length)
    {
        button = length / 2;
    }
    if (range_max < range_min)
    {
        range_max = range_min;
    }
    if (page < 1)
    {
        page = 1;
    }
    value = sxgui_clamp_int(value, range_min, range_max);

    metrics->horizontal = horizontal;
    metrics->range_min = range_min;
    metrics->range_max = range_max;
    metrics->page = page;
    metrics->value = value;

    if (horizontal)
    {
        metrics->button_back = sx_rect_make(rect.x, rect.y, button, rect.height);
        metrics->button_forward = sx_rect_make(rect.x + rect.width - button, rect.y, button, rect.height);
        metrics->track = sx_rect_make(rect.x + button, rect.y, rect.width - button * 2, rect.height);
    }
    else
    {
        metrics->button_back = sx_rect_make(rect.x, rect.y, rect.width, button);
        metrics->button_forward = sx_rect_make(rect.x, rect.y + rect.height - button, rect.width, button);
        metrics->track = sx_rect_make(rect.x, rect.y + button, rect.width, rect.height - button * 2);
    }

    track_length = horizontal ? metrics->track.width : metrics->track.height;
    span = range_max - range_min;
    thumb_length = span > 0 ? track_length * page / (span + page) : track_length;
    thumb_length = sxgui_clamp_int(thumb_length, SXGUI_SCROLLBAR_MIN_THUMB, track_length);
    offset_range = track_length - thumb_length;
    thumb_offset = (span > 0 && offset_range > 0) ? (int)((long)(value - range_min) * offset_range / span) : 0;

    if (horizontal)
    {
        metrics->thumb = sx_rect_make(metrics->track.x + thumb_offset, metrics->track.y, thumb_length, metrics->track.height);
    }
    else
    {
        metrics->thumb = sx_rect_make(metrics->track.x, metrics->track.y + thumb_offset, metrics->track.width, thumb_length);
    }
}

static void sxgui_paint_scroll_metrics(struct sx_painter *painter, const struct sxgui_scroll_metrics *metrics, int enabled)
{
    uint32_t arrow_colour = enabled ? SXGUI_COLOR_TEXT : SXGUI_COLOR_DISABLED_TEXT;

    sxgui_fill_checker(painter, metrics->track, SXGUI_COLOR_FACE, SXGUI_COLOR_LIGHT);

    sx_painter_fill_rect(painter, metrics->button_back, SXGUI_COLOR_FACE);
    sxgui_draw_raised(painter, metrics->button_back);
    sx_painter_fill_rect(painter, metrics->button_forward, SXGUI_COLOR_FACE);
    sxgui_draw_raised(painter, metrics->button_forward);
    if (metrics->horizontal)
    {
        sxchrome_draw_arrow(painter, metrics->button_back, SXCHROME_ARROW_LEFT, arrow_colour);
        sxchrome_draw_arrow(painter, metrics->button_forward, SXCHROME_ARROW_RIGHT, arrow_colour);
    }
    else
    {
        sxchrome_draw_arrow(painter, metrics->button_back, SXCHROME_ARROW_UP, arrow_colour);
        sxchrome_draw_arrow(painter, metrics->button_forward, SXCHROME_ARROW_DOWN, arrow_colour);
    }

    if (metrics->range_max > metrics->range_min)
    {
        sx_painter_fill_rect(painter, metrics->thumb, SXGUI_COLOR_FACE);
        sxgui_draw_raised(painter, metrics->thumb);
    }
}

static int sxgui_scroll_hit_part(const struct sxgui_scroll_metrics *metrics, int x, int y, int *grab_offset)
{
    if (sx_rect_contains_point(metrics->button_back, x, y))
    {
        return SXGUI_SCROLL_LINE_BACK;
    }
    if (sx_rect_contains_point(metrics->button_forward, x, y))
    {
        return SXGUI_SCROLL_LINE_FORWARD;
    }
    if (metrics->range_max <= metrics->range_min)
    {
        return SXGUI_SCROLL_NONE;
    }
    if (sx_rect_contains_point(metrics->thumb, x, y))
    {
        if (grab_offset != 0)
        {
            *grab_offset = metrics->horizontal ? x - metrics->thumb.x : y - metrics->thumb.y;
        }
        return SXGUI_SCROLL_THUMB;
    }
    if (sx_rect_contains_point(metrics->track, x, y))
    {
        int before = metrics->horizontal ? x < metrics->thumb.x : y < metrics->thumb.y;
        return before ? SXGUI_SCROLL_PAGE_BACK : SXGUI_SCROLL_PAGE_FORWARD;
    }
    return SXGUI_SCROLL_NONE;
}

static int sxgui_scroll_step_value(const struct sxgui_scroll_metrics *metrics, int part)
{
    int value = metrics->value;

    switch (part)
    {
    case SXGUI_SCROLL_LINE_BACK:
        value -= 1;
        break;
    case SXGUI_SCROLL_LINE_FORWARD:
        value += 1;
        break;
    case SXGUI_SCROLL_PAGE_BACK:
        value -= metrics->page;
        break;
    case SXGUI_SCROLL_PAGE_FORWARD:
        value += metrics->page;
        break;
    default:
        break;
    }
    return sxgui_clamp_int(value, metrics->range_min, metrics->range_max);
}

static int sxgui_scroll_value_from_drag(const struct sxgui_scroll_metrics *metrics, int x, int y, int grab_offset)
{
    int track_length = metrics->horizontal ? metrics->track.width : metrics->track.height;
    int thumb_length = metrics->horizontal ? metrics->thumb.width : metrics->thumb.height;
    int offset_range = track_length - thumb_length;
    int span = metrics->range_max - metrics->range_min;
    int pointer = metrics->horizontal ? x - metrics->track.x : y - metrics->track.y;
    int offset = pointer - grab_offset;
    long scaled;

    if (offset_range <= 0 || span <= 0)
    {
        return metrics->value;
    }
    offset = sxgui_clamp_int(offset, 0, offset_range);
    scaled = ((long)offset * span + offset_range / 2) / offset_range;
    return sxgui_clamp_int(metrics->range_min + (int)scaled, metrics->range_min, metrics->range_max);
}

static int sxgui_widget_enabled(const struct sxgui_widget *widget)
{
    return (widget->flags & SXGUI_FLAG_DISABLED) == 0;
}

static int sxgui_widget_visible(const struct sxgui_widget *widget)
{
    return (widget->flags & SXGUI_FLAG_VISIBLE) != 0;
}

static int sxgui_focusable(const struct sxgui_widget *widget)
{
    if (!sxgui_widget_visible(widget) || !sxgui_widget_enabled(widget))
    {
        return 0;
    }
    if (widget->kind == SXGUI_BUTTON && (widget->flags & SXGUI_FLAG_TOOLBAR) != 0)
    {
        return 0;
    }
    return widget->kind == SXGUI_BUTTON || widget->kind == SXGUI_CHECKBOX ||
           widget->kind == SXGUI_LISTBOX || widget->kind == SXGUI_TEXTFIELD ||
           widget->kind == SXGUI_SCROLLBAR || widget->kind == SXGUI_RADIO ||
           widget->kind == SXGUI_COMBOBOX || widget->kind == SXGUI_TEXTVIEW ||
           widget->kind == SXGUI_TEXTEDIT || widget->kind == SXGUI_TABS ||
           widget->kind == SXGUI_TRACKBAR || widget->kind == SXGUI_ICONVIEW ||
           widget->kind == SXGUI_PROPGRID;
}

/* ---- painting ----------------------------------------------------------- */

/* A control's label: sxchrome provides the etched relief of the disabled
 * state, which is also where any disabled glyph outside the toolkit gets it. */
static void sxgui_draw_control_text(struct sx_painter *painter, int x, int y, const char *text, int enabled)
{
    if (text == 0)
    {
        return;
    }
    if (enabled)
    {
        sx_painter_draw_text(painter, x, y, text, SXGUI_COLOR_TEXT);
        return;
    }
    sxchrome_draw_text_disabled(painter, x, y, text);
}

/* An etched line, the separator between toolbar groups and between bands. */
static void sxgui_paint_separator(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect rect = widget->rect;

    if (rect.width < rect.height)
    {
        int x = rect.x + rect.width / 2 - 1;
        sx_painter_vline(painter, x, rect.y, rect.height, SXGUI_COLOR_SHADOW);
        sx_painter_vline(painter, x + 1, rect.y, rect.height, SXGUI_COLOR_LIGHT);
    }
    else
    {
        int y = rect.y + rect.height / 2 - 1;
        sx_painter_hline(painter, rect.x, y, rect.width, SXGUI_COLOR_SHADOW);
        sx_painter_hline(painter, rect.x, y + 1, rect.width, SXGUI_COLOR_LIGHT);
    }
}

static void sxgui_paint_label(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    uint32_t colour = sxgui_widget_enabled(widget) ? SXGUI_COLOR_TEXT : SXGUI_COLOR_DISABLED_TEXT;
    int text_y = widget->rect.y + (widget->rect.height - gfx_text_height()) / 2;
    int text_x = widget->rect.x;

    if ((widget->flags & SXGUI_FLAG_SEPARATOR) != 0)
    {
        sxgui_paint_separator(painter, widget);
        return;
    }
    if ((widget->flags & SXGUI_FLAG_SUNKEN) != 0)
    {
        /* A status bar pane: its text stays inside the border, cut where
         * the pane ends rather than running into the next one. */
        const struct sx_rect inside = sx_rect_make(widget->rect.x + SXGUI_BORDER_INSET,
            widget->rect.y + SXGUI_BORDER_INSET, widget->rect.width - SXGUI_BORDER_INSET * 2,
            widget->rect.height - SXGUI_BORDER_INSET * 2);

        sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FACE);
        sxgui_draw_inset(painter, widget->rect);
        text_x += SXGUI_BORDER_INSET + SXGUI_TEXT_PAD;
        if (widget->text != 0 && inside.width > 0 && inside.height > 0)
        {
            const int clipped = sx_painter_push_clip(painter, inside);

            sx_painter_draw_text(painter, text_x, text_y, widget->text, colour);
            if (clipped)
            {
                sx_painter_pop_clip(painter);
            }
        }
        return;
    }
    if (widget->text != 0)
    {
        sx_painter_draw_text(painter, text_x, text_y, widget->text, colour);
    }
}

/* Etched frame with the caption punched into the top edge. */
static void sxgui_paint_groupbox(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    uint32_t colour = sxgui_widget_enabled(widget) ? SXGUI_COLOR_TEXT : SXGUI_COLOR_DISABLED_TEXT;
    struct sx_rect frame = widget->rect;

    frame.y += gfx_text_height() / 2;
    frame.height -= gfx_text_height() / 2;
    sxgui_draw_etched(painter, frame);

    if (widget->text != 0)
    {
        int text_x = widget->rect.x + SXGUI_MARGIN;
        struct sx_rect caption = sx_rect_make(text_x - 3, widget->rect.y, gfx_text_width(widget->text) + 6, gfx_text_height());
        sx_painter_fill_rect(painter, caption, SXGUI_COLOR_WINDOW);
        sx_painter_draw_text(painter, text_x, widget->rect.y, widget->text, colour);
    }
}

static void sxgui_paint_progress(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
    int span = widget->range_max - widget->range_min;
    int filled = 0;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FIELD);
    sxgui_draw_sunken(painter, widget->rect);
    if (span > 0)
    {
        filled = (int)((long)(widget->value - widget->range_min) * inner.width / span);
    }
    else if (widget->value >= widget->range_max)
    {
        filled = inner.width;
    }
    filled = sxgui_clamp_int(filled, 0, inner.width);
    if (filled > 0)
    {
        sx_painter_fill_rect(painter, sx_rect_make(inner.x, inner.y, filled, inner.height), SXGUI_COLOR_SELECT);
    }
}

/* ---- trackbar ---------------------------------------------------------------
 *
 * A horizontal slider over [range_min, range_max] in steps of one: the track
 * sunk along the top, the thumb on it and a tick under every step. The ends
 * of the track are inset by half a thumb so the thumb never leaves the
 * widget. */
static void sxgui_fire(struct sxgui_widget *widget, int action);

#define SXGUI_TRACKBAR_THUMB_WIDTH 11
#define SXGUI_TRACKBAR_THUMB_HEIGHT 20
#define SXGUI_TRACKBAR_TRACK_Y 8
#define SXGUI_TRACKBAR_TICK_Y 23

static int sxgui_trackbar_left(const struct sxgui_widget *widget)
{
    return widget->rect.x + SXGUI_TRACKBAR_THUMB_WIDTH / 2 + 1;
}

static int sxgui_trackbar_right(const struct sxgui_widget *widget)
{
    return widget->rect.x + widget->rect.width - SXGUI_TRACKBAR_THUMB_WIDTH / 2 - 2;
}

/* Centre of the thumb for `value`. */
static int sxgui_trackbar_position(const struct sxgui_widget *widget, int value)
{
    int span = widget->range_max - widget->range_min;
    int left = sxgui_trackbar_left(widget);
    int right = sxgui_trackbar_right(widget);

    if (span <= 0)
    {
        return left;
    }
    return left + (int)((long)(value - widget->range_min) * (right - left) / span);
}

/* The step nearest to x. */
static int sxgui_trackbar_value_at(const struct sxgui_widget *widget, int x)
{
    int span = widget->range_max - widget->range_min;
    int left = sxgui_trackbar_left(widget);
    int right = sxgui_trackbar_right(widget);
    long offset;

    if (span <= 0 || right <= left)
    {
        return widget->range_min;
    }
    offset = (long)sxgui_clamp_int(x, left, right) - left;
    return widget->range_min + (int)((offset * span + (right - left) / 2) / (right - left));
}

static void sxgui_paint_trackbar(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    int enabled = sxgui_widget_enabled(widget);
    int left = sxgui_trackbar_left(widget);
    int right = sxgui_trackbar_right(widget);
    int top = widget->rect.y;
    int thumb_x = sxgui_trackbar_position(widget, widget->value) - SXGUI_TRACKBAR_THUMB_WIDTH / 2;
    struct sx_rect thumb = sx_rect_make(thumb_x, top, SXGUI_TRACKBAR_THUMB_WIDTH, SXGUI_TRACKBAR_THUMB_HEIGHT);
    uint32_t tick = enabled ? SXGUI_COLOR_TEXT : SXGUI_COLOR_SHADOW;
    int value;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FACE);
    sxgui_draw_sunken(painter, sx_rect_make(left - 2, top + SXGUI_TRACKBAR_TRACK_Y, right - left + 5, 4));
    for (value = widget->range_min; value <= widget->range_max; ++value)
    {
        sx_painter_vline(painter, sxgui_trackbar_position(widget, value), top + SXGUI_TRACKBAR_TICK_Y, 3, tick);
    }
    sx_painter_fill_rect(painter, thumb, SXGUI_COLOR_FACE);
    sxgui_draw_raised(painter, thumb);
    if (!enabled)
    {
        /* A disabled thumb is hollow, as the period's controls drew it. */
        sx_painter_fill_rect(painter, sxgui_inset(thumb, 3), SXGUI_COLOR_FACE);
    }
    if (widget->focused)
    {
        sxgui_draw_focus_rect(painter, widget->rect);
    }
}

/* Moves the thumb to `value`, firing CHANGE when it moved. */
static int sxgui_trackbar_set(struct sxgui_widget *widget, int value)
{
    value = sxgui_clamp_int(value, widget->range_min, widget->range_max);
    if (value == widget->value)
    {
        return 0;
    }
    widget->value = value;
    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
    return 1;
}

/* ---- toolbar button ---------------------------------------------------------
 *
 * A SXGUI_BUTTON with SXGUI_FLAG_TOOLBAR: the Explorer's flat button. It has
 * no relief at rest, a one-pixel raised one under the pointer and a sunken one
 * while pressed, and its glyph sits over its text. Pressing and clicking are
 * the button's own (capture, CLICK on release over it).
 */

#define SXGUI_TOOLBAR_PAD 3   /* from the relief to the glyph and the text */

int sxgui_toolbar_height(void)
{
    return 1 + SXGUI_TOOLBAR_PAD + SXGUI_TOOLBAR_ICON_SIZE + 2 + gfx_text_height() + SXGUI_TOOLBAR_PAD + 1;
}

int sxgui_toolbar_button_width(const char *text)
{
    int text_width = text != 0 ? gfx_text_width(text) : 0;
    int width = text_width > SXGUI_TOOLBAR_ICON_SIZE ? text_width : SXGUI_TOOLBAR_ICON_SIZE;
    return width + 2 * (1 + SXGUI_TOOLBAR_PAD) + 8;
}

static void sxgui_draw_thin_edge(struct sx_painter *painter, struct sx_rect rect, uint32_t top_left, uint32_t bottom_right)
{
    sx_painter_hline(painter, rect.x, rect.y, rect.width, top_left);
    sx_painter_vline(painter, rect.x, rect.y, rect.height, top_left);
    sx_painter_hline(painter, rect.x, rect.y + rect.height - 1, rect.width, bottom_right);
    sx_painter_vline(painter, rect.x + rect.width - 1, rect.y, rect.height, bottom_right);
}

/* A disabled glyph is its silhouette embossed: white one pixel down and
 * right, grey on top, as Windows draws a toolbar's disabled image from its
 * mask. The colours of the glyph are dropped. */
static void sxgui_draw_glyph(struct sx_painter *painter, const struct sx_bitmap *icon, int x, int y, int enabled)
{
    int width;
    int height;
    int pass;

    if (icon == 0 || icon->pixels == 0)
    {
        return;
    }
    if (enabled)
    {
        if (sx_painter_push_clip(painter, sx_rect_make(x, y, SXGUI_TOOLBAR_ICON_SIZE, SXGUI_TOOLBAR_ICON_SIZE)))
        {
            sx_painter_blit_bitmap(painter, icon, x, y);
            sx_painter_pop_clip(painter);
        }
        return;
    }
    width = (int)icon->info.width < SXGUI_TOOLBAR_ICON_SIZE ? (int)icon->info.width : SXGUI_TOOLBAR_ICON_SIZE;
    height = (int)icon->info.height < SXGUI_TOOLBAR_ICON_SIZE ? (int)icon->info.height : SXGUI_TOOLBAR_ICON_SIZE;
    for (pass = 0; pass < 2; ++pass)
    {
        int row;

        for (row = 0; row < height; ++row)
        {
            const uint32_t *source = (const uint32_t *)((const uint8_t *)icon->pixels + (size_t)row * icon->info.pitch);
            int column;

            for (column = 0; column < width; ++column)
            {
                if ((source[column] >> 24) < 0x80u)
                {
                    continue;
                }
                if (pass == 0)
                {
                    sx_painter_set_pixel(painter, x + column + 1, y + row + 1, SXGUI_COLOR_LIGHT);
                }
                else
                {
                    sx_painter_set_pixel(painter, x + column, y + row, SXGUI_COLOR_SHADOW);
                }
            }
        }
    }
}

static void sxgui_paint_toolbar_button(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect rect = widget->rect;
    int enabled = sxgui_widget_enabled(widget);
    int pressed = enabled && widget->pressed && widget->hover;
    int offset = pressed ? 1 : 0;
    int dropdown = (widget->flags & SXGUI_FLAG_DROPDOWN) != 0;
    int icon_x = rect.x + (rect.width - SXGUI_TOOLBAR_ICON_SIZE) / 2 - (dropdown ? 4 : 0) + offset;
    int icon_y = rect.y + 1 + SXGUI_TOOLBAR_PAD + offset;

    sx_painter_fill_rect(painter, rect, SXGUI_COLOR_FACE);
    if (pressed)
    {
        sxgui_draw_thin_edge(painter, rect, SXGUI_COLOR_SHADOW, SXGUI_COLOR_LIGHT);
    }
    else if (enabled && (widget->hover || widget->pressed))
    {
        sxgui_draw_thin_edge(painter, rect, SXGUI_COLOR_LIGHT, SXGUI_COLOR_SHADOW);
    }
    if (sx_painter_push_clip(painter, sxgui_inset(rect, 1)))
    {
        sxgui_draw_glyph(painter, widget->item_icons != 0 ? widget->item_icons[0] : 0, icon_x, icon_y, enabled);
        if (dropdown)
        {
            /* A five-pixel arrow, centred on the glyph, right of it. */
            int arrow_x = icon_x + SXGUI_TOOLBAR_ICON_SIZE + 3;
            int arrow_y = icon_y + SXGUI_TOOLBAR_ICON_SIZE / 2 - 1;
            int step;

            for (step = 0; step < 3; ++step)
            {
                if (!enabled)
                {
                    sx_painter_hline(painter, arrow_x + step + 1, arrow_y + step + 1, 5 - step * 2, SXGUI_COLOR_LIGHT);
                }
                sx_painter_hline(painter, arrow_x + step, arrow_y + step, 5 - step * 2,
                    enabled ? SXGUI_COLOR_TEXT : SXGUI_COLOR_SHADOW);
            }
        }
        if (widget->text != 0)
        {
            sxgui_draw_control_text(
                painter,
                rect.x + (rect.width - gfx_text_width(widget->text)) / 2 + offset,
                icon_y + SXGUI_TOOLBAR_ICON_SIZE + 2,
                widget->text,
                enabled);
        }
        sx_painter_pop_clip(painter);
    }
}

static void sxgui_paint_button(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect rect = widget->rect;
    int pressed = widget->pressed && widget->hover;
    int text_x;
    int text_y;
    int offset = pressed ? 1 : 0;
    int enabled = sxgui_widget_enabled(widget);

    if ((widget->flags & SXGUI_FLAG_TOOLBAR) != 0)
    {
        sxgui_paint_toolbar_button(painter, widget);
        return;
    }

    sx_painter_fill_rect(painter, rect, SXGUI_COLOR_FACE);
    if (pressed)
    {
        sxgui_draw_pressed(painter, rect);
    }
    else
    {
        sxgui_draw_raised(painter, rect);
    }

    if (widget->text != 0)
    {
        text_x = rect.x + (rect.width - gfx_text_width(widget->text)) / 2 + offset;
        text_y = rect.y + (rect.height - gfx_text_height()) / 2 + offset;
        sxgui_draw_control_text(painter, text_x, text_y, widget->text, enabled);
    }
    if (widget->focused)
    {
        sxgui_draw_focus_rect(painter, sxgui_inset(rect, SXGUI_BORDER_RAISED + 2));
    }
}

/* The classic check mark: seven columns of three pixels going down and back
 * up. The previous one stamped 2x2 squares and came out as a 10-pixel-wide
 * smudge that did not fit the 13-pixel box. */
#define SXGUI_CHECK_BOX_SIZE 13

static void sxgui_paint_check_glyph(struct sx_painter *painter, struct sx_rect box, uint32_t colour)
{
    static const int column_top[7] = {5, 6, 7, 6, 5, 4, 3};
    int column;

    for (column = 0; column < 7; ++column)
    {
        sx_painter_fill_rect(
            painter,
            sx_rect_make(box.x + 3 + column, box.y + column_top[column], 1, 3),
            colour);
    }
}

static void sxgui_paint_checkbox(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    int box_size = SXGUI_CHECK_BOX_SIZE;
    struct sx_rect box = sx_rect_make(
        widget->rect.x,
        widget->rect.y + (widget->rect.height - box_size) / 2,
        box_size,
        box_size);
    int enabled = sxgui_widget_enabled(widget);
    uint32_t colour = enabled ? SXGUI_COLOR_TEXT : SXGUI_COLOR_DISABLED_TEXT;
    int text_y = widget->rect.y + (widget->rect.height - gfx_text_height()) / 2;

    /* Disabled, the box is painted in the window colour, not the field
     * colour: a white background reads as editable however grey the text. */
    sx_painter_fill_rect(painter, box, enabled ? SXGUI_COLOR_FIELD : SXGUI_COLOR_FACE);
    sxgui_draw_sunken(painter, box);
    if (widget->value)
    {
        sxgui_paint_check_glyph(painter, box, colour);
    }
    if (widget->text != 0)
    {
        sxgui_draw_control_text(painter, box.x + box_size + SXGUI_GAP, text_y, widget->text, enabled);
    }
    if (widget->focused && widget->text != 0)
    {
        struct sx_rect focus = sx_rect_make(
            box.x + box_size + SXGUI_GAP - 2,
            text_y - 1,
            gfx_text_width(widget->text) + 4,
            gfx_text_height() + 2);
        sxgui_draw_focus_rect(painter, focus);
    }
}

/* ---- combobox popup helpers ---------------------------------------------- */

#define SXGUI_COMBOBOX_MAX_ROWS 8

static int sxgui_popup_visible_rows(const struct sxgui_widget *widget)
{
    int rows = widget->item_count < SXGUI_COMBOBOX_MAX_ROWS ? widget->item_count : SXGUI_COMBOBOX_MAX_ROWS;
    return rows > 0 ? rows : 1;
}

static void sxgui_popup_close(struct sxgui_context *ctx)
{
    ctx->popup_owner = -1;
}

static void sxgui_popup_ensure_hot_visible(struct sxgui_context *ctx, const struct sxgui_widget *widget)
{
    int rows = sxgui_popup_visible_rows(widget);
    int max_scroll = widget->item_count - rows;

    if (ctx->popup_hot < ctx->popup_scroll)
    {
        ctx->popup_scroll = ctx->popup_hot;
    }
    if (ctx->popup_hot >= ctx->popup_scroll + rows)
    {
        ctx->popup_scroll = ctx->popup_hot - rows + 1;
    }
    ctx->popup_scroll = sxgui_clamp_int(ctx->popup_scroll, 0, max_scroll > 0 ? max_scroll : 0);
}

/* Place the dropdown under the widget, clamped to the surface; open upwards
 * when it does not fit below. */
static void sxgui_popup_open(struct sxgui_context *ctx, int index)
{
    struct sxgui_widget *widget = &ctx->widgets[index];
    int rows = sxgui_popup_visible_rows(widget);
    int height = rows * sxgui_row_height() + 2;
    int width = widget->rect.width;
    int x = widget->rect.x;
    int y = widget->rect.y + widget->rect.height;
    int surface_width = (int)ctx->target.info.width;
    int surface_height = (int)ctx->target.info.height;

    if (y + height > surface_height)
    {
        y = widget->rect.y - height;
        if (y < 0)
        {
            y = 0;
        }
    }
    if (x + width > surface_width)
    {
        x = surface_width - width;
    }
    if (x < 0)
    {
        x = 0;
    }

    ctx->popup_owner = index;
    ctx->popup_rect = sx_rect_make(x, y, width, height);
    ctx->popup_hot = sxgui_clamp_int(widget->value, 0, widget->item_count > 0 ? widget->item_count - 1 : 0);
    ctx->popup_scroll = 0;
    sxgui_popup_ensure_hot_visible(ctx, widget);
}

/* ---- menu bar helpers ----------------------------------------------------- */

#define SXGUI_MENU_TITLE_PAD 8
#define SXGUI_MENU_SEPARATOR_HEIGHT 8
#define SXGUI_MENU_GUTTER 22
/* Space between the popup's raised border and the first row. The rect
 * computation, the hit-test and the painting share it: if they drift apart,
 * the highlighted item stops being the one under the pointer. */
#define SXGUI_MENU_POPUP_PAD (SXGUI_BORDER_RAISED + 1)

int sxgui_menubar_height(void)
{
    return gfx_text_height() + 8;
}

void sxgui_set_menubar(struct sxgui_context *ctx, struct sxgui_menubar *bar)
{
    if (ctx == 0)
    {
        return;
    }
    ctx->menubar = bar;
    if (bar != 0)
    {
        bar->open_menu = -1;
        bar->hot_item = -1;
    }
}

static struct sx_rect sxgui_menubar_title_rect(const struct sxgui_menubar *bar, int index)
{
    int x = 2;
    int i;

    for (i = 0; i < index; ++i)
    {
        x += gfx_text_width(bar->menus[i].title) + SXGUI_MENU_TITLE_PAD * 2;
    }
    return sx_rect_make(
        x,
        0,
        gfx_text_width(bar->menus[index].title) + SXGUI_MENU_TITLE_PAD * 2,
        sxgui_menubar_height());
}

static int sxgui_menubar_title_at(const struct sxgui_menubar *bar, int x, int y)
{
    int index;

    for (index = 0; index < bar->menu_count; ++index)
    {
        if (sx_rect_contains_point(sxgui_menubar_title_rect(bar, index), x, y))
        {
            return index;
        }
    }
    return -1;
}

static int sxgui_menu_item_height(const struct sxgui_menu_item *item)
{
    return item->text != 0 ? sxgui_row_height() : SXGUI_MENU_SEPARATOR_HEIGHT;
}

void sxgui_popup_menu_size(const struct sxgui_menu *menu, int *width, int *height)
{
    int text_width_max = 0;
    int total_height = SXGUI_MENU_POPUP_PAD * 2;
    int index;

    for (index = 0; index < menu->item_count; ++index)
    {
        if (menu->items[index].text != 0)
        {
            int text_width = gfx_text_width(menu->items[index].text);
            if (text_width > text_width_max)
            {
                text_width_max = text_width;
            }
        }
        total_height += sxgui_menu_item_height(&menu->items[index]);
    }
    *width = text_width_max + SXGUI_MENU_GUTTER + SXGUI_MENU_POPUP_PAD + 12;
    *height = total_height;
}

static struct sx_rect sxgui_menu_popup_rect(const struct sxgui_context *ctx, const struct sxgui_menubar *bar, int menu_index)
{
    struct sx_rect title = sxgui_menubar_title_rect(bar, menu_index);
    int surface_width = (int)ctx->target.info.width;
    int width = 0;
    int height = 0;
    int x = title.x;

    sxgui_popup_menu_size(&bar->menus[menu_index], &width, &height);
    if (x + width > surface_width)
    {
        x = surface_width - width;
    }
    if (x < 0)
    {
        x = 0;
    }
    return sx_rect_make(x, sxgui_menubar_height(), width, height);
}

int sxgui_popup_menu_item_at(struct sx_rect rect, const struct sxgui_menu *menu, int x, int y)
{
    int row_y = rect.y + SXGUI_MENU_POPUP_PAD;
    int index;

    if (!sx_rect_contains_point(rect, x, y))
    {
        return -1;
    }
    for (index = 0; index < menu->item_count; ++index)
    {
        int height = sxgui_menu_item_height(&menu->items[index]);
        if (y >= row_y && y < row_y + height)
        {
            return menu->items[index].text != 0 ? index : -1;
        }
        row_y += height;
    }
    return -1;
}

int sxgui_popup_menu_item_selectable(const struct sxgui_menu *menu, int index)
{
    return index >= 0 && index < menu->item_count &&
           menu->items[index].text != 0 &&
           (menu->items[index].flags & SXGUI_MENU_DISABLED) == 0;
}

int sxgui_popup_menu_step(const struct sxgui_menu *menu, int hot, int direction)
{
    int step;

    if (menu->item_count <= 0)
    {
        return -1;
    }
    if (hot < 0)
    {
        hot = direction > 0 ? -1 : 0;
    }
    for (step = 1; step <= menu->item_count; ++step)
    {
        int index = hot + direction * step;
        while (index < 0)
        {
            index += menu->item_count;
        }
        index %= menu->item_count;
        if (sxgui_popup_menu_item_selectable(menu, index))
        {
            return index;
        }
    }
    return -1;
}

static void sxgui_menu_fire(struct sxgui_menubar *bar, const struct sxgui_menu *menu, int index)
{
    bar->open_menu = -1;
    bar->hot_item = -1;
    if (bar->on_command != 0)
    {
        bar->on_command(menu->items[index].id, bar->user);
    }
}

/* ---- listbox scrolling helpers ------------------------------------------ */

/* Height of the column header; 0 when the listbox has no columns, which is
 * what keeps everything below valid for a plain list. */
/* ---- icon view geometry ----------------------------------------------------
 *
 * The icon view lays the items on a grid of SXGUI_ICONVIEW_CELL_WIDTH-wide
 * cells, left to right and then down, and scrolls by whole grid rows. Its
 * scroll state is the listbox's (`scroll`, the embedded bar), so the listbox
 * helpers below ask these for the row arithmetic when the kind is ICONVIEW.
 */

#define SXGUI_ICONVIEW_MARGIN      2   /* from the bevel to the first cell */
#define SXGUI_ICONVIEW_ICON_TOP    4   /* from the cell's top to the icon */
#define SXGUI_ICONVIEW_LABEL_GAP   4   /* between the icon and the label */
#define SXGUI_ICONVIEW_LABEL_WIDTH 72  /* widest a label line may be */
#define SXGUI_ICONVIEW_LABEL_CAPACITY 128

static int sxgui_iconview_line_height(void)
{
    return gfx_text_height() + 1;
}

static int sxgui_iconview_cell_height(void)
{
    return SXGUI_ICONVIEW_ICON_TOP + SXGUI_ICONVIEW_ICON_SIZE + SXGUI_ICONVIEW_LABEL_GAP +
        2 * sxgui_iconview_line_height() + 2 + SXGUI_ICONVIEW_ICON_TOP;
}

static struct sx_rect sxgui_iconview_area(const struct sxgui_widget *widget, int with_scrollbar)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);

    if (with_scrollbar)
    {
        inner.width -= SXGUI_SCROLLBAR_THICKNESS;
    }
    if (inner.width < 0)
    {
        inner.width = 0;
    }
    if (inner.height < 0)
    {
        inner.height = 0;
    }
    return inner;
}

static int sxgui_iconview_columns_in(struct sx_rect area)
{
    int columns = (area.width - SXGUI_ICONVIEW_MARGIN * 2) / SXGUI_ICONVIEW_CELL_WIDTH;
    return columns > 0 ? columns : 1;
}

/* Rows that fit whole; a partial one at the bottom is painted but does not
 * count, so the last scroll position shows the last row entirely. */
static int sxgui_iconview_rows_in(struct sx_rect area)
{
    int rows = (area.height - SXGUI_ICONVIEW_MARGIN * 2) / sxgui_iconview_cell_height();
    return rows > 0 ? rows : 1;
}

static int sxgui_iconview_row_count(int item_count, int columns)
{
    return item_count > 0 ? (item_count + columns - 1) / columns : 0;
}

/* ---- icon view groups ------------------------------------------------------
 *
 * With group headers (SXGUI_GROUP_HEADER) the grid is no longer one
 * arithmetic progression: a header takes a lower row of its own and the
 * items after it start a new row. Everything below walks the items in order
 * instead, keeping each row's top. An icon view without headers never comes
 * here: it keeps the arithmetic above, unchanged.
 */

#define SXGUI_ICONVIEW_HEADER_GAP 6 /* above a header's title, and its rule's room */

static int sxgui_iconview_is_header(const struct sxgui_widget *widget, int index)
{
    return widget->items != 0 && index >= 0 && index < widget->item_count && widget->items[index] != 0 &&
           widget->items[index][0] == SXGUI_GROUP_HEADER;
}

static int sxgui_iconview_grouped(const struct sxgui_widget *widget)
{
    int index;

    for (index = 0; index < widget->item_count; ++index)
    {
        if (sxgui_iconview_is_header(widget, index))
        {
            return 1;
        }
    }
    return 0;
}

static int sxgui_iconview_header_height(void)
{
    return SXGUI_ICONVIEW_HEADER_GAP + gfx_text_height() + SXGUI_ICONVIEW_HEADER_GAP;
}

/* One step at a time through the items: which row and column each one
 * takes, and where that row starts, in pixels from the first row's top. */
struct sxgui_iconview_walk
{
    int index;
    int row;
    int column;
    int header;
    int y;
    int row_height;
    int next;     /* the column the next item takes; `columns` starts a row */
    int columns;
};

static void sxgui_iconview_walk_begin(struct sxgui_iconview_walk *walk, int columns)
{
    walk->index = -1;
    walk->row = -1;
    walk->column = 0;
    walk->header = 0;
    walk->y = 0;
    walk->row_height = 0;
    walk->next = columns;
    walk->columns = columns;
}

static int sxgui_iconview_walk_step(const struct sxgui_widget *widget, struct sxgui_iconview_walk *walk)
{
    walk->index += 1;
    if (walk->index >= widget->item_count)
    {
        return 0;
    }
    walk->header = sxgui_iconview_is_header(widget, walk->index);
    if (walk->header || walk->next >= walk->columns)
    {
        walk->y += walk->row_height;
        walk->row += 1;
        walk->row_height = walk->header ? sxgui_iconview_header_height() : sxgui_iconview_cell_height();
        walk->next = walk->header ? walk->columns : 0;
    }
    walk->column = walk->header ? 0 : walk->next;
    if (!walk->header)
    {
        walk->next += 1;
    }
    return 1;
}

/* The top of row `row` (the total height past the last row), the number of
 * rows, and the total height. */
static int sxgui_iconview_group_row_y(const struct sxgui_widget *widget, int columns, int row, int *row_count,
                                      int *total)
{
    struct sxgui_iconview_walk walk;
    int found = -1;

    sxgui_iconview_walk_begin(&walk, columns);
    while (sxgui_iconview_walk_step(widget, &walk))
    {
        if (walk.row == row && found < 0)
        {
            found = walk.y;
        }
    }
    if (row_count != 0)
    {
        *row_count = walk.row + 1;
    }
    if (total != 0)
    {
        *total = walk.y + walk.row_height;
    }
    return found >= 0 ? found : walk.y + walk.row_height;
}

static int sxgui_iconview_group_avail(struct sx_rect area)
{
    return area.height - SXGUI_ICONVIEW_MARGIN * 2;
}

/* The first row from which every row to the end fits. */
static int sxgui_iconview_group_max_scroll(const struct sxgui_widget *widget, struct sx_rect area)
{
    struct sxgui_iconview_walk walk;
    int total;
    int avail = sxgui_iconview_group_avail(area);
    int columns = sxgui_iconview_columns_in(area);
    int last_row = -1;

    (void)sxgui_iconview_group_row_y(widget, columns, 0, 0, &total);
    sxgui_iconview_walk_begin(&walk, columns);
    while (sxgui_iconview_walk_step(widget, &walk))
    {
        if (walk.row != last_row)
        {
            last_row = walk.row;
            if (total - walk.y <= avail)
            {
                return walk.row;
            }
        }
    }
    return last_row > 0 ? last_row : 0;
}

/* Rows that fit whole from row `first`; at least one. */
static int sxgui_iconview_group_rows_from(const struct sxgui_widget *widget, struct sx_rect area, int first)
{
    struct sxgui_iconview_walk walk;
    int columns = sxgui_iconview_columns_in(area);
    int top = sxgui_iconview_group_row_y(widget, columns, first, 0, 0);
    int avail = sxgui_iconview_group_avail(area);
    int rows = 0;
    int last_row = -1;

    sxgui_iconview_walk_begin(&walk, columns);
    while (sxgui_iconview_walk_step(widget, &walk))
    {
        if (walk.row != last_row && walk.row >= first)
        {
            last_row = walk.row;
            if (walk.y + walk.row_height - top > avail)
            {
                break;
            }
            rows += 1;
        }
        last_row = walk.row;
    }
    return rows > 0 ? rows : 1;
}

/* Decided on the area WITHOUT the bar: the bar narrows the grid, which can
 * only add rows, so the answer cannot flip once the bar is there. */
static int sxgui_iconview_has_scrollbar(const struct sxgui_widget *widget)
{
    struct sx_rect area = sxgui_iconview_area(widget, 0);

    if (sxgui_iconview_grouped(widget))
    {
        int total;

        (void)sxgui_iconview_group_row_y(widget, sxgui_iconview_columns_in(area), 0, 0, &total);
        return total > sxgui_iconview_group_avail(area);
    }
    return sxgui_iconview_row_count(widget->item_count, sxgui_iconview_columns_in(area)) >
        sxgui_iconview_rows_in(area);
}

static struct sx_rect sxgui_iconview_items_area(const struct sxgui_widget *widget)
{
    return sxgui_iconview_area(widget, sxgui_iconview_has_scrollbar(widget));
}

static int sxgui_iconview_columns(const struct sxgui_widget *widget)
{
    return sxgui_iconview_columns_in(sxgui_iconview_items_area(widget));
}

static int sxgui_iconview_visible_rows(const struct sxgui_widget *widget)
{
    if (sxgui_iconview_grouped(widget))
    {
        return sxgui_iconview_group_rows_from(widget, sxgui_iconview_items_area(widget), widget->scroll);
    }
    return sxgui_iconview_rows_in(sxgui_iconview_items_area(widget));
}

static int sxgui_iconview_max_scroll(const struct sxgui_widget *widget)
{
    if (sxgui_iconview_grouped(widget))
    {
        return sxgui_iconview_group_max_scroll(widget, sxgui_iconview_items_area(widget));
    }
    int max_scroll = sxgui_iconview_row_count(widget->item_count, sxgui_iconview_columns(widget)) -
        sxgui_iconview_visible_rows(widget);
    return max_scroll > 0 ? max_scroll : 0;
}

/* Item `index`'s cell at the current scroll; it may lie outside the area. */
static struct sx_rect sxgui_iconview_cell(const struct sxgui_widget *widget, int index)
{
    struct sx_rect area = sxgui_iconview_items_area(widget);
    int columns = sxgui_iconview_columns_in(area);
    int column = index % columns;
    int row = index / columns - widget->scroll;

    if (sxgui_iconview_grouped(widget))
    {
        struct sxgui_iconview_walk walk;
        int top = sxgui_iconview_group_row_y(widget, columns, widget->scroll, 0, 0);

        sxgui_iconview_walk_begin(&walk, columns);
        while (sxgui_iconview_walk_step(widget, &walk) && walk.index < index)
        {
        }
        /* A header's cell is its whole row. */
        return sx_rect_make(
            area.x + SXGUI_ICONVIEW_MARGIN + (walk.header ? 0 : walk.column * SXGUI_ICONVIEW_CELL_WIDTH),
            area.y + SXGUI_ICONVIEW_MARGIN + walk.y - top,
            walk.header ? area.width - SXGUI_ICONVIEW_MARGIN * 2 : SXGUI_ICONVIEW_CELL_WIDTH,
            walk.row_height);
    }
    return sx_rect_make(
        area.x + SXGUI_ICONVIEW_MARGIN + column * SXGUI_ICONVIEW_CELL_WIDTH,
        area.y + SXGUI_ICONVIEW_MARGIN + row * sxgui_iconview_cell_height(),
        SXGUI_ICONVIEW_CELL_WIDTH,
        sxgui_iconview_cell_height());
}

static struct sx_rect sxgui_iconview_icon_rect(struct sx_rect cell)
{
    return sx_rect_make(
        cell.x + (cell.width - SXGUI_ICONVIEW_ICON_SIZE) / 2,
        cell.y + SXGUI_ICONVIEW_ICON_TOP,
        SXGUI_ICONVIEW_ICON_SIZE,
        SXGUI_ICONVIEW_ICON_SIZE);
}

static int sxgui_listbox_header_height(const struct sxgui_widget *widget)
{
    if (widget->kind != SXGUI_LISTBOX || widget->columns == 0 || widget->column_count <= 0)
    {
        return 0;
    }
    return gfx_text_height() + SXGUI_BORDER_RAISED * 2 + 2;
}

static int sxgui_listbox_visible_rows(const struct sxgui_widget *widget)
{
    int usable;
    int rows;

    if (widget->kind == SXGUI_ICONVIEW)
    {
        return sxgui_iconview_visible_rows(widget);
    }
    usable = widget->rect.height - SXGUI_BORDER_SUNKEN * 2 - sxgui_listbox_header_height(widget);
    rows = usable / sxgui_row_height();
    return rows > 0 ? rows : 1;
}

static int sxgui_listbox_has_scrollbar(const struct sxgui_widget *widget)
{
    if (widget->kind == SXGUI_ICONVIEW)
    {
        return sxgui_iconview_has_scrollbar(widget);
    }
    return widget->item_count > sxgui_listbox_visible_rows(widget);
}

static int sxgui_listbox_max_scroll(const struct sxgui_widget *widget)
{
    int max_scroll;

    if (widget->kind == SXGUI_ICONVIEW)
    {
        return sxgui_iconview_max_scroll(widget);
    }
    max_scroll = widget->item_count - sxgui_listbox_visible_rows(widget);
    return max_scroll > 0 ? max_scroll : 0;
}

/* text area inside the sunken border, minus the embedded scrollbar column and
 * the column header. Since row painting and row hit-testing both start from
 * here, moving the origin is enough to keep the header from overlapping. */
static struct sx_rect sxgui_listbox_inner(const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
    int header = sxgui_listbox_header_height(widget);
    if (sxgui_listbox_has_scrollbar(widget))
    {
        inner.width -= SXGUI_SCROLLBAR_THICKNESS;
    }
    inner.y += header;
    inner.height -= header;
    if (inner.height < 0)
    {
        inner.height = 0;
    }
    return inner;
}

/* The header spans the usable width minus the scrollbar column, which runs
 * end to end along the side -- as in the classic details list. */
static struct sx_rect sxgui_listbox_header_rect(const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
    if (sxgui_listbox_has_scrollbar(widget))
    {
        inner.width -= SXGUI_SCROLLBAR_THICKNESS;
    }
    inner.height = sxgui_listbox_header_height(widget);
    return inner;
}

/* Indent of a cell's text: the header's bevel plus the normal padding. The
 * header and the rows both use it, which is what keeps them aligned. */
#define SXGUI_CELL_PAD (SXGUI_BORDER_RAISED + SXGUI_TEXT_PAD)

/* Copies cell `index` of an item separated by SXGUI_COLUMN_SEPARATOR. Always
 * returns buffer (an empty string if the item has no such column), so the
 * caller does not need to tell the case apart. */
static const char *sxgui_column_cell(const char *text, int index, char *buffer, int capacity)
{
    int cell = 0;
    int length = 0;

    buffer[0] = 0;
    if (text == 0 || capacity <= 0)
    {
        return buffer;
    }
    while (*text != 0 && cell < index)
    {
        if (*text == SXGUI_COLUMN_SEPARATOR)
        {
            cell += 1;
        }
        text += 1;
    }
    if (cell != index)
    {
        return buffer;
    }
    while (*text != 0 && *text != SXGUI_COLUMN_SEPARATOR && length < capacity - 1)
    {
        buffer[length] = *text;
        length += 1;
        text += 1;
    }
    buffer[length] = 0;
    return buffer;
}

/* A row split into cells, each clipped to its column so a long name does not
 * spill into the next one. */
static void sxgui_paint_columns_row(
    struct sx_painter *painter,
    const struct sxgui_widget *widget,
    struct sx_rect inner,
    int row_y,
    int row_height,
    const char *label,
    uint32_t text_colour,
    int first_column_indent)
{
    int column;
    int cell_x = inner.x;

    for (column = 0; column < widget->column_count; ++column)
    {
        const struct sxgui_column *spec = &widget->columns[column];
        char cell[128];
        struct sx_rect cell_rect = sx_rect_make(cell_x, row_y, spec->width, row_height);
        int text_x;

        if (cell_x >= inner.x + inner.width)
        {
            break;
        }
        (void)sxgui_column_cell(label, column, cell, (int)sizeof(cell));
        if (cell[0] != 0 && sx_painter_push_clip(painter, cell_rect))
        {
            /* Same indent as the header's title: the header cell's bevel
             * takes two pixels, and the row has to line up with the label
             * above it, not with the list's border. */
            if ((spec->flags & SXGUI_COLUMN_RIGHT) != 0)
            {
                text_x = cell_x + spec->width - gfx_text_width(cell) - SXGUI_CELL_PAD;
            }
            else
            {
                /* The icon's indent moves ONLY the first column: the others
                 * stay aligned with their header labels. */
                text_x = cell_x + SXGUI_CELL_PAD + (column == 0 ? first_column_indent : 0);
            }
            sx_painter_draw_text(painter, text_x, row_y + 2, cell, text_colour);
            sx_painter_pop_clip(painter);
        }
        cell_x += spec->width;
    }
}

static void sxgui_paint_listbox_header(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect header = sxgui_listbox_header_rect(widget);
    int column;
    int cell_x = header.x;

    if (header.height <= 0 || !sx_painter_push_clip(painter, header))
    {
        return;
    }
    sx_painter_fill_rect(painter, header, SXGUI_COLOR_FACE);
    for (column = 0; column < widget->column_count; ++column)
    {
        const struct sxgui_column *spec = &widget->columns[column];
        struct sx_rect cell = sx_rect_make(cell_x, header.y, spec->width, header.height);

        sxgui_draw_raised(painter, cell);
        if (spec->title != 0 && sx_painter_push_clip(painter, cell))
        {
            sx_painter_draw_text(
                painter,
                cell.x + SXGUI_CELL_PAD,
                cell.y + (cell.height - gfx_text_height()) / 2,
                spec->title,
                SXGUI_COLOR_TEXT);
            sx_painter_pop_clip(painter);
        }
        cell_x += spec->width;
    }
    /* Fill to the edge: without it, what is left right of the last column
     * keeps the field colour and reads as a broken header. */
    if (cell_x < header.x + header.width)
    {
        struct sx_rect rest = sx_rect_make(cell_x, header.y, header.x + header.width - cell_x, header.height);
        sxgui_draw_raised(painter, rest);
    }
    sx_painter_pop_clip(painter);
}

static struct sx_rect sxgui_listbox_scrollbar_rect(const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
    return sx_rect_make(
        inner.x + inner.width - SXGUI_SCROLLBAR_THICKNESS,
        inner.y,
        SXGUI_SCROLLBAR_THICKNESS,
        inner.height);
}

static void sxgui_listbox_metrics(const struct sxgui_widget *widget, struct sxgui_scroll_metrics *metrics)
{
    sxgui_scroll_metrics_init(
        metrics,
        sxgui_listbox_scrollbar_rect(widget),
        0,
        0,
        sxgui_listbox_max_scroll(widget),
        sxgui_listbox_visible_rows(widget),
        widget->scroll);
}

static void sxgui_listbox_clamp_scroll(struct sxgui_widget *widget)
{
    widget->scroll = sxgui_clamp_int(widget->scroll, 0, sxgui_listbox_max_scroll(widget));
}

/* The grouped icon view's: rows differ in height, so the scroll that shows
 * the selected item's row whole is searched for. Reaching a group's first
 * row from below brings its header into view too. */
static void sxgui_iconview_group_ensure_visible(struct sxgui_widget *widget)
{
    struct sx_rect area = sxgui_iconview_items_area(widget);
    int columns = sxgui_iconview_columns_in(area);
    int avail = sxgui_iconview_group_avail(area);
    struct sxgui_iconview_walk walk;
    int row = -1;
    int bottom = 0;
    int header_above = 0;
    int previous_header = 0;

    sxgui_iconview_walk_begin(&walk, columns);
    while (sxgui_iconview_walk_step(widget, &walk))
    {
        if (walk.index == widget->value)
        {
            row = walk.row;
            bottom = walk.y + walk.row_height;
            header_above = previous_header && walk.column == 0;
            break;
        }
        previous_header = walk.header;
    }
    if (row < 0)
    {
        return;
    }
    if (row - header_above < widget->scroll)
    {
        widget->scroll = row - header_above;
    }
    while (widget->scroll < row && bottom - sxgui_iconview_group_row_y(widget, columns, widget->scroll, 0, 0) > avail)
    {
        widget->scroll += 1;
    }
    widget->scroll = sxgui_clamp_int(widget->scroll, 0, sxgui_iconview_group_max_scroll(widget, area));
}

static void sxgui_listbox_ensure_visible(struct sxgui_widget *widget)
{
    if (widget->kind == SXGUI_ICONVIEW && sxgui_iconview_grouped(widget))
    {
        sxgui_iconview_group_ensure_visible(widget);
        return;
    }
    int visible_rows = sxgui_listbox_visible_rows(widget);
    /* The row the selection is on: the item itself in a list, its grid row
     * in an icon view. */
    int row = widget->kind == SXGUI_ICONVIEW ? widget->value / sxgui_iconview_columns(widget) : widget->value;

    if (row < widget->scroll)
    {
        widget->scroll = row;
    }
    if (row >= widget->scroll + visible_rows)
    {
        widget->scroll = row - visible_rows + 1;
    }
    sxgui_listbox_clamp_scroll(widget);
}

/* A key that moves a list's selection. From no selection (value -1) every
 * one of them selects the first item, End the last: the selection starts
 * where the focus is, as in an Explorer folder. */
static int sxgui_list_nav_key(int key, int horizontal)
{
    return key == SAVANXP_KEY_UP || key == SAVANXP_KEY_DOWN || key == SAVANXP_KEY_PAGE_UP ||
           key == SAVANXP_KEY_PAGE_DOWN || key == SAVANXP_KEY_HOME || key == SAVANXP_KEY_END ||
           (horizontal && (key == SAVANXP_KEY_LEFT || key == SAVANXP_KEY_RIGHT));
}

static int sxgui_list_select_from_none(struct sxgui_widget *widget, int key)
{
    widget->value = key == SAVANXP_KEY_END ? widget->item_count - 1 : 0;
    /* A group header is never selected: the first or last item instead. */
    if (widget->kind == SXGUI_ICONVIEW)
    {
        int step = key == SAVANXP_KEY_END ? -1 : 1;

        while (sxgui_iconview_is_header(widget, widget->value))
        {
            widget->value += step;
        }
        if (widget->value < 0 || widget->value >= widget->item_count)
        {
            widget->value = -1;
            return 0;
        }
    }
    sxgui_listbox_ensure_visible(widget);
    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
    return 1;
}

/* A click on a list's background: clears the selection where the widget
 * allows an empty one. */
static int sxgui_list_clear_selection(struct sxgui_widget *widget)
{
    if ((widget->flags & SXGUI_FLAG_EMPTY_SELECTION) == 0 || widget->value < 0)
    {
        return 0;
    }
    widget->value = -1;
    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
    return 1;
}

/* Shared by listbox and textview: handle a press on the embedded scrollbar
 * column. Returns non-zero when the press landed on the scrollbar. */
static int sxgui_listbox_scrollbar_press(
    struct sxgui_context *ctx,
    int index,
    struct sxgui_widget *widget,
    const struct savanxp_gui_pointer_event *event,
    int *changed)
{
    struct sxgui_scroll_metrics metrics;
    int grab_offset = 0;
    int part;

    if (!sxgui_listbox_has_scrollbar(widget) ||
        !sx_rect_contains_point(sxgui_listbox_scrollbar_rect(widget), event->x, event->y))
    {
        return 0;
    }
    sxgui_listbox_metrics(widget, &metrics);
    part = sxgui_scroll_hit_part(&metrics, event->x, event->y, &grab_offset);
    if (part == SXGUI_SCROLL_THUMB)
    {
        ctx->capture_index = index;
        ctx->capture_part = part;
        ctx->capture_offset = grab_offset;
    }
    else if (part != SXGUI_SCROLL_NONE)
    {
        widget->scroll = sxgui_scroll_step_value(&metrics, part);
        *changed = 1;
    }
    return 1;
}

#define SXGUI_RADIO_BOX_SIZE SXCHROME_RADIO_SIZE

static void sxgui_paint_radio(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    int box_size = SXGUI_RADIO_BOX_SIZE;
    struct sx_rect box = sx_rect_make(
        widget->rect.x,
        widget->rect.y + (widget->rect.height - box_size) / 2,
        box_size,
        box_size);
    int enabled = sxgui_widget_enabled(widget);
    int text_y = widget->rect.y + (widget->rect.height - gfx_text_height()) / 2;

    sxchrome_draw_radio(painter, box, widget->value, enabled);
    if (widget->text != 0)
    {
        sxgui_draw_control_text(painter, box.x + box_size + SXGUI_GAP, text_y, widget->text, enabled);
    }
    if (widget->focused && widget->text != 0)
    {
        struct sx_rect focus = sx_rect_make(
            box.x + box_size + SXGUI_GAP - 2,
            text_y - 1,
            gfx_text_width(widget->text) + 4,
            gfx_text_height() + 2);
        sxgui_draw_focus_rect(painter, focus);
    }
}

static void sxgui_paint_listbox(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_listbox_inner(widget);
    int row_height = sxgui_row_height();
    int icon_indent = widget->item_icons != 0 ? SXGUI_LISTBOX_ICON_SIZE + SXGUI_LISTBOX_ICON_GAP : 0;
    /* The icon starts where the text would, and the text moves after it. The
     * base indent depends on whether there are columns, because the header
     * cell takes two pixels more than a plain list. */
    int icon_x = inner.x + (sxgui_listbox_header_height(widget) > 0 ? SXGUI_CELL_PAD : SXGUI_TEXT_PAD);
    int index;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FIELD);
    sxgui_draw_sunken(painter, widget->rect);

    if (!sx_painter_push_clip(painter, inner))
    {
        return;
    }
    for (index = widget->scroll; index < widget->item_count; ++index)
    {
        int row_y = inner.y + (index - widget->scroll) * row_height;
        const char *label = widget->items != 0 ? widget->items[index] : 0;
        uint32_t text_colour = SXGUI_COLOR_TEXT;

        if (row_y >= inner.y + inner.height)
        {
            break;
        }
        if (index == widget->value)
        {
            sx_painter_fill_rect(painter, sx_rect_make(inner.x, row_y, inner.width, row_height), SXGUI_COLOR_SELECT);
            text_colour = SXGUI_COLOR_SELECT_TEXT;
        }
        if (icon_indent > 0)
        {
            const struct sx_bitmap *icon = widget->item_icons[index];

            /* A row without an icon keeps the indent anyway: it is what
             * keeps the names from zigzagging when a type is missing. */
            if (icon != 0 && icon->pixels != 0)
            {
                sx_painter_blit_bitmap(
                    painter, icon, icon_x, row_y + (row_height - SXGUI_LISTBOX_ICON_SIZE) / 2);
            }
        }
        if (label != 0)
        {
            if (sxgui_listbox_header_height(widget) > 0)
            {
                sxgui_paint_columns_row(
                    painter, widget, inner, row_y, row_height, label, text_colour, icon_indent);
            }
            else
            {
                sx_painter_draw_text(
                    painter, inner.x + SXGUI_TEXT_PAD + icon_indent, row_y + 2, label, text_colour);
            }
        }
    }
    sx_painter_pop_clip(painter);

    sxgui_paint_listbox_header(painter, widget);

    if (sxgui_listbox_has_scrollbar(widget))
    {
        struct sxgui_scroll_metrics metrics;
        sxgui_listbox_metrics(widget, &metrics);
        sxgui_paint_scroll_metrics(painter, &metrics, sxgui_widget_enabled(widget));
    }
}

/* ---- icon view ------------------------------------------------------------ */

/* Copies `length` bytes of `text` into `out` and adds "..." when `ellipsis`,
 * always terminated within SXGUI_ICONVIEW_LABEL_CAPACITY. */
static void sxgui_iconview_piece(char *out, const char *text, int length, int ellipsis)
{
    int room = SXGUI_ICONVIEW_LABEL_CAPACITY - 1 - (ellipsis ? 3 : 0);

    if (length > room)
    {
        length = room;
    }
    if (length < 0)
    {
        length = 0;
    }
    memcpy(out, text, (size_t)length);
    if (ellipsis)
    {
        memcpy(out + length, "...", 3);
        length += 3;
    }
    out[length] = 0;
}

/* The name split to fit under the icon, as the desktop does it: at most two
 * lines, cut at a space when one fits, a word too long cut by characters, and
 * "..." when the rest does not fit in the second line. Returns the lines. */
static int sxgui_iconview_wrap(const char *text, char lines[2][SXGUI_ICONVIEW_LABEL_CAPACITY])
{
    int length = (int)strlen(text);
    int start = 0;
    int line;

    lines[0][0] = 0;
    lines[1][0] = 0;
    if (length > SXGUI_ICONVIEW_LABEL_CAPACITY - 4)
    {
        length = SXGUI_ICONVIEW_LABEL_CAPACITY - 4;
    }
    for (line = 0; line < 2 && start < length; ++line)
    {
        char candidate[SXGUI_ICONVIEW_LABEL_CAPACITY];
        int end = start;
        int best = start;

        /* The longest piece that fits, preferring a cut at a space. */
        while (end < length)
        {
            sxgui_iconview_piece(candidate, text + start, end + 1 - start, 0);
            if (gfx_text_width(candidate) > SXGUI_ICONVIEW_LABEL_WIDTH)
            {
                break;
            }
            end += 1;
            if (end == length || text[end] == ' ')
            {
                best = end;
            }
        }
        if (best == start)
        {
            best = end > start ? end : start + 1;
        }
        if (line == 1 && best < length)
        {
            int cut = best;

            for (;;)
            {
                sxgui_iconview_piece(candidate, text + start, cut - start, 1);
                if (gfx_text_width(candidate) <= SXGUI_ICONVIEW_LABEL_WIDTH || cut <= start)
                {
                    break;
                }
                cut -= 1;
            }
            memcpy(lines[1], candidate, sizeof(candidate));
            return 2;
        }
        sxgui_iconview_piece(lines[line], text + start, best - start, 0);
        start = best;
        while (start < length && text[start] == ' ')
        {
            start += 1;
        }
    }
    return lines[1][0] != 0 ? 2 : 1;
}

/* The label's box under the icon: what gets the selection colour, the focus
 * rectangle, and counts as a hit. */
static struct sx_rect sxgui_iconview_label_rect(
    const struct sxgui_widget *widget, int index, struct sx_rect cell,
    char lines[2][SXGUI_ICONVIEW_LABEL_CAPACITY], int *line_count)
{
    char name[SXGUI_ICONVIEW_LABEL_CAPACITY];
    const char *label = widget->items != 0 ? widget->items[index] : 0;
    int count;
    int widest;

    /* Only the first cell: an item may carry the details view's columns. */
    (void)sxgui_column_cell(label, 0, name, (int)sizeof(name));
    count = sxgui_iconview_wrap(name, lines);
    widest = gfx_text_width(lines[0]);
    if (count > 1 && gfx_text_width(lines[1]) > widest)
    {
        widest = gfx_text_width(lines[1]);
    }
    *line_count = count;
    return sx_rect_make(
        cell.x + (cell.width - widest) / 2 - 2,
        cell.y + SXGUI_ICONVIEW_ICON_TOP + SXGUI_ICONVIEW_ICON_SIZE + SXGUI_ICONVIEW_LABEL_GAP,
        widest + 4,
        count * sxgui_iconview_line_height() + 2);
}

/* ---- grouped icon view keys ------------------------------------------------
 *
 * Left and Right step through the items, over the headers; Up and Down go to
 * the item row above or below, to the same column or the row's last item if
 * it is shorter; Page Up and Page Down do that a screenful of times; Home and
 * End go to the first and last items. A header is never landed on. */

/* The item at `column` of item row `row`, or its last one when the row is
 * shorter; -1 for a header row or past the last row. */
static int sxgui_iconview_group_item_in_row(const struct sxgui_widget *widget, int columns, int row, int column)
{
    struct sxgui_iconview_walk walk;
    int found = -1;

    sxgui_iconview_walk_begin(&walk, columns);
    while (sxgui_iconview_walk_step(widget, &walk))
    {
        if (walk.row < row)
        {
            continue;
        }
        if (walk.row > row || walk.header)
        {
            break;
        }
        found = walk.index;
        if (walk.column >= column)
        {
            break;
        }
    }
    return found;
}

/* One row up (`direction` -1) or down (+1) from item `value`, over header
 * rows; `value` itself when there is no item row that way. */
static int sxgui_iconview_group_vertical(const struct sxgui_widget *widget, int columns, int value, int direction)
{
    struct sxgui_iconview_walk walk;
    int row = -1;
    int column = 0;
    int rows;
    int target;

    sxgui_iconview_walk_begin(&walk, columns);
    while (sxgui_iconview_walk_step(widget, &walk))
    {
        if (walk.index == value)
        {
            row = walk.row;
            column = walk.column;
        }
    }
    rows = walk.row + 1;
    for (target = row + direction; row >= 0 && target >= 0 && target < rows; target += direction)
    {
        int index = sxgui_iconview_group_item_in_row(widget, columns, target, column);

        if (index >= 0)
        {
            return index;
        }
    }
    return value;
}

static int sxgui_iconview_group_step(const struct sxgui_widget *widget, int value, int step)
{
    int index = value + step;

    while (index >= 0 && index < widget->item_count && sxgui_iconview_is_header(widget, index))
    {
        index += step;
    }
    return index >= 0 && index < widget->item_count ? index : value;
}

/* The item a key moves the selection to, or -1 for a key this does not take. */
static int sxgui_iconview_group_key(const struct sxgui_widget *widget, int key)
{
    int columns = sxgui_iconview_columns(widget);
    int value = widget->value;
    int times;

    switch (key)
    {
    case SAVANXP_KEY_LEFT:
        return sxgui_iconview_group_step(widget, value, -1);
    case SAVANXP_KEY_RIGHT:
        return sxgui_iconview_group_step(widget, value, 1);
    case SAVANXP_KEY_UP:
        return sxgui_iconview_group_vertical(widget, columns, value, -1);
    case SAVANXP_KEY_DOWN:
        return sxgui_iconview_group_vertical(widget, columns, value, 1);
    case SAVANXP_KEY_PAGE_UP:
    case SAVANXP_KEY_PAGE_DOWN:
        for (times = sxgui_listbox_visible_rows(widget); times > 0; --times)
        {
            int next = sxgui_iconview_group_vertical(widget, columns, value, key == SAVANXP_KEY_PAGE_UP ? -1 : 1);

            if (next == value)
            {
                break;
            }
            value = next;
        }
        return value;
    case SAVANXP_KEY_HOME:
        return sxgui_iconview_group_step(widget, -1, 1);
    case SAVANXP_KEY_END:
        return sxgui_iconview_group_step(widget, widget->item_count, -1);
    default:
        return -1;
    }
}

/* The item whose icon or label is under (x, y), or -1: the empty part of a
 * cell is background, as in the classic view. */
static int sxgui_iconview_item_at(const struct sxgui_widget *widget, int x, int y)
{
    struct sx_rect area = sxgui_iconview_items_area(widget);
    int columns = sxgui_iconview_columns_in(area);
    int column;
    int row;
    int index;
    struct sx_rect cell;
    char lines[2][SXGUI_ICONVIEW_LABEL_CAPACITY];
    int count;

    if (!sx_rect_contains_point(area, x, y))
    {
        return -1;
    }
    if (sxgui_iconview_grouped(widget))
    {
        for (index = 0; index < widget->item_count; ++index)
        {
            if (sxgui_iconview_is_header(widget, index))
            {
                continue;
            }
            cell = sxgui_iconview_cell(widget, index);
            if (sx_rect_contains_point(sxgui_iconview_icon_rect(cell), x, y) ||
                sx_rect_contains_point(sxgui_iconview_label_rect(widget, index, cell, lines, &count), x, y))
            {
                return index;
            }
        }
        return -1;
    }
    column = (x - area.x - SXGUI_ICONVIEW_MARGIN) / SXGUI_ICONVIEW_CELL_WIDTH;
    row = (y - area.y - SXGUI_ICONVIEW_MARGIN) / sxgui_iconview_cell_height();
    if (x < area.x + SXGUI_ICONVIEW_MARGIN || y < area.y + SXGUI_ICONVIEW_MARGIN || column >= columns)
    {
        return -1;
    }
    index = (row + widget->scroll) * columns + column;
    if (index < 0 || index >= widget->item_count)
    {
        return -1;
    }
    cell = sxgui_iconview_cell(widget, index);
    if (sx_rect_contains_point(sxgui_iconview_icon_rect(cell), x, y) ||
        sx_rect_contains_point(sxgui_iconview_label_rect(widget, index, cell, lines, &count), x, y))
    {
        return index;
    }
    return -1;
}

/* A selected icon is tinted with the selection colour, half and half, as
 * Windows draws it and as the desktop does. Bigger bitmaps are cropped to
 * the icon size, never scaled. */
static void sxgui_iconview_draw_icon(struct sx_painter *painter, const struct sx_bitmap *icon, int x, int y, int selected)
{
    static uint32_t tinted[SXGUI_ICONVIEW_ICON_SIZE * SXGUI_ICONVIEW_ICON_SIZE];
    struct sx_bitmap bitmap;
    int width;
    int height;
    int row;

    if (icon == 0 || icon->pixels == 0)
    {
        return;
    }
    if (!selected)
    {
        if (sx_painter_push_clip(painter, sx_rect_make(x, y, SXGUI_ICONVIEW_ICON_SIZE, SXGUI_ICONVIEW_ICON_SIZE)))
        {
            sx_painter_blit_bitmap(painter, icon, x, y);
            sx_painter_pop_clip(painter);
        }
        return;
    }
    width = (int)icon->info.width < SXGUI_ICONVIEW_ICON_SIZE ? (int)icon->info.width : SXGUI_ICONVIEW_ICON_SIZE;
    height = (int)icon->info.height < SXGUI_ICONVIEW_ICON_SIZE ? (int)icon->info.height : SXGUI_ICONVIEW_ICON_SIZE;
    for (row = 0; row < height; ++row)
    {
        const uint32_t *source = (const uint32_t *)((const uint8_t *)icon->pixels + (size_t)row * icon->info.pitch);
        int column;

        for (column = 0; column < width; ++column)
        {
            uint32_t pixel = source[column];
            uint32_t tint = SXGUI_COLOR_SELECT;
            uint32_t blue = ((pixel & 0xFFu) + (tint & 0xFFu)) / 2u;
            uint32_t green = (((pixel >> 8) & 0xFFu) + ((tint >> 8) & 0xFFu)) / 2u;
            uint32_t red = (((pixel >> 16) & 0xFFu) + ((tint >> 16) & 0xFFu)) / 2u;

            tinted[row * width + column] = (pixel & 0xFF000000u) | (red << 16) | (green << 8) | blue;
        }
    }
    bitmap = *icon;
    bitmap.pixels = tinted;
    bitmap.info.width = (uint32_t)width;
    bitmap.info.height = (uint32_t)height;
    bitmap.info.pitch = (uint32_t)width * (uint32_t)sizeof(uint32_t);
    sx_painter_blit_bitmap(painter, &bitmap, x, y);
}

static void sxgui_paint_iconview(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect area = sxgui_iconview_items_area(widget);
    int columns = sxgui_iconview_columns_in(area);
    int index;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FIELD);
    sxgui_draw_sunken(painter, widget->rect);

    if (sx_painter_push_clip(painter, area))
    {
        int grouped = sxgui_iconview_grouped(widget);

        for (index = grouped ? 0 : widget->scroll * columns; index < widget->item_count; ++index)
        {
            struct sx_rect cell = sxgui_iconview_cell(widget, index);
            struct sx_rect icon = sxgui_iconview_icon_rect(cell);
            char lines[2][SXGUI_ICONVIEW_LABEL_CAPACITY];
            int count = 0;
            struct sx_rect label;
            int selected = index == widget->value;
            int line;

            if (cell.y >= area.y + area.height)
            {
                break;
            }
            if (cell.y + cell.height <= area.y)
            {
                continue;
            }
            /* A header: its title, then a rule in the selection colour
             * across two thirds of the row, as XP underlines a group. */
            if (grouped && sxgui_iconview_is_header(widget, index))
            {
                int text_y = cell.y + SXGUI_ICONVIEW_HEADER_GAP;
                int rule_y = text_y + gfx_text_height() + 2;

                sx_painter_draw_text(painter, cell.x + 4, text_y, widget->items[index] + 1, SXGUI_COLOR_TEXT);
                sx_painter_draw_text(painter, cell.x + 5, text_y, widget->items[index] + 1, SXGUI_COLOR_TEXT);
                sx_painter_fill_rect(
                    painter, sx_rect_make(cell.x + 2, rule_y, cell.width * 2 / 3, 1), SXGUI_COLOR_SELECT);
                continue;
            }
            sxgui_iconview_draw_icon(
                painter, widget->item_icons != 0 ? widget->item_icons[index] : 0, icon.x, icon.y, selected);
            label = sxgui_iconview_label_rect(widget, index, cell, lines, &count);
            if (selected)
            {
                sx_painter_fill_rect(painter, label, SXGUI_COLOR_SELECT);
            }
            for (line = 0; line < count; ++line)
            {
                sx_painter_draw_text(
                    painter,
                    cell.x + (cell.width - gfx_text_width(lines[line])) / 2,
                    label.y + 1 + line * sxgui_iconview_line_height(),
                    lines[line],
                    selected ? SXGUI_COLOR_SELECT_TEXT : SXGUI_COLOR_TEXT);
            }
            if (selected && widget->focused)
            {
                sxgui_draw_focus_rect(painter, label);
            }
        }
        sx_painter_pop_clip(painter);
    }

    if (sxgui_iconview_has_scrollbar(widget))
    {
        struct sxgui_scroll_metrics metrics;
        sxgui_listbox_metrics(widget, &metrics);
        sxgui_paint_scroll_metrics(painter, &metrics, sxgui_widget_enabled(widget));
    }
}

static void sxgui_paint_textview(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_listbox_inner(widget);
    int row_height = sxgui_row_height();
    int index;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FIELD);
    sxgui_draw_sunken(painter, widget->rect);

    if (!sx_painter_push_clip(painter, inner))
    {
        return;
    }
    for (index = widget->scroll; index < widget->item_count; ++index)
    {
        int row_y = inner.y + (index - widget->scroll) * row_height;
        const char *line = widget->items != 0 ? widget->items[index] : 0;

        if (row_y >= inner.y + inner.height)
        {
            break;
        }
        if (line != 0)
        {
            sx_painter_draw_text(painter, inner.x + SXGUI_TEXT_PAD, row_y + 2, line, SXGUI_COLOR_TEXT);
        }
    }
    sx_painter_pop_clip(painter);

    if (sxgui_listbox_has_scrollbar(widget))
    {
        struct sxgui_scroll_metrics metrics;
        sxgui_listbox_metrics(widget, &metrics);
        sxgui_paint_scroll_metrics(painter, &metrics, sxgui_widget_enabled(widget));
    }
}

static void sxgui_paint_combobox(struct sx_painter *painter, const struct sxgui_widget *widget, int open)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
    struct sx_rect button = sx_rect_make(
        widget->rect.x + widget->rect.width - 2 - SXGUI_SCROLLBAR_THICKNESS,
        inner.y,
        SXGUI_SCROLLBAR_THICKNESS,
        inner.height);
    struct sx_rect text_area = sx_rect_make(inner.x, inner.y, inner.width - button.width, inner.height);
    int text_y = inner.y + (inner.height - gfx_text_height()) / 2;
    uint32_t colour = sxgui_widget_enabled(widget) ? SXGUI_COLOR_TEXT : SXGUI_COLOR_DISABLED_TEXT;
    const char *label = 0;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FIELD);
    sxgui_draw_sunken(painter, widget->rect);

    if (widget->items != 0 && widget->value >= 0 && widget->value < widget->item_count)
    {
        label = widget->items[widget->value];
    }
    if (label != 0 && sx_painter_push_clip(painter, text_area))
    {
        sx_painter_draw_text(painter, text_area.x + SXGUI_TEXT_PAD, text_y, label, colour);
        sx_painter_pop_clip(painter);
    }
    if (widget->focused)
    {
        sxgui_draw_focus_rect(painter, sxgui_inset(text_area, 1));
    }

    sx_painter_fill_rect(painter, button, SXGUI_COLOR_FACE);
    if (open)
    {
        sxgui_draw_pressed(painter, button);
    }
    else
    {
        sxgui_draw_raised(painter, button);
    }
    sxchrome_draw_arrow(painter, button, SXCHROME_ARROW_DOWN, colour);
}

/* Dropdown overlay; painted after every widget so it stays on top. */
static void sxgui_paint_combobox_popup(struct sxgui_context *ctx)
{
    struct sxgui_widget *widget = &ctx->widgets[ctx->popup_owner];
    struct sx_painter *painter = &ctx->painter;
    struct sx_rect inner = sxgui_inset(ctx->popup_rect, 1);
    int row_height = sxgui_row_height();
    int rows = sxgui_popup_visible_rows(widget);
    int index;

    sx_painter_fill_rect(painter, ctx->popup_rect, SXGUI_COLOR_FIELD);
    sx_painter_draw_frame(painter, ctx->popup_rect, SXGUI_COLOR_DARK);

    if (!sx_painter_push_clip(painter, inner))
    {
        return;
    }
    for (index = ctx->popup_scroll;
         index < widget->item_count && index < ctx->popup_scroll + rows;
         ++index)
    {
        int row_y = inner.y + (index - ctx->popup_scroll) * row_height;
        const char *label = widget->items != 0 ? widget->items[index] : 0;
        uint32_t text_colour = SXGUI_COLOR_TEXT;

        if (index == ctx->popup_hot)
        {
            sx_painter_fill_rect(painter, sx_rect_make(inner.x, row_y, inner.width, row_height), SXGUI_COLOR_SELECT);
            text_colour = SXGUI_COLOR_SELECT_TEXT;
        }
        if (label != 0)
        {
            sx_painter_draw_text(painter, inner.x + SXGUI_TEXT_PAD, row_y + 2, label, text_colour);
        }
    }
    sx_painter_pop_clip(painter);
}

static void sxgui_paint_menubar(struct sxgui_context *ctx)
{
    struct sxgui_menubar *bar = ctx->menubar;
    struct sx_painter *painter = &ctx->painter;
    int height = sxgui_menubar_height();
    int width = (int)ctx->target.info.width;
    int text_y = (height - gfx_text_height()) / 2;
    int index;

    /* No separator line: in the original the menu bar is the same face as
     * the client, and what sets it apart is the sunken border of the control
     * below, not an underline. */
    sx_painter_fill_rect(painter, sx_rect_make(0, 0, width, height), SXGUI_COLOR_FACE);

    for (index = 0; index < bar->menu_count; ++index)
    {
        struct sx_rect title = sxgui_menubar_title_rect(bar, index);
        uint32_t colour = SXGUI_COLOR_TEXT;

        if (index == bar->open_menu)
        {
            sx_painter_fill_rect(painter, title, SXGUI_COLOR_SELECT);
            colour = SXGUI_COLOR_SELECT_TEXT;
        }
        sx_painter_draw_text(painter, title.x + SXGUI_MENU_TITLE_PAD, text_y, bar->menus[index].title, colour);
    }
}

void sxgui_popup_menu_paint(struct sx_painter *painter, struct sx_rect rect, const struct sxgui_menu *menu, int hot_item)
{
    int row_y = rect.y + SXGUI_MENU_POPUP_PAD;
    int row_x = rect.x + SXGUI_MENU_POPUP_PAD;
    int row_width = rect.width - SXGUI_MENU_POPUP_PAD * 2;
    int index;

    sx_painter_fill_rect(painter, rect, SXGUI_COLOR_FACE);
    sxgui_draw_raised(painter, rect);

    for (index = 0; index < menu->item_count; ++index)
    {
        const struct sxgui_menu_item *item = &menu->items[index];
        int height = sxgui_menu_item_height(item);

        if (item->text == 0)
        {
            int line_y = row_y + height / 2 - 1;
            sx_painter_hline(painter, row_x, line_y, row_width, SXGUI_COLOR_SHADOW);
            sx_painter_hline(painter, row_x, line_y + 1, row_width, SXGUI_COLOR_LIGHT);
        }
        else
        {
            int enabled = (item->flags & SXGUI_MENU_DISABLED) == 0;
            uint32_t colour = enabled ? SXGUI_COLOR_TEXT : SXGUI_COLOR_DISABLED_TEXT;

            if (index == hot_item && enabled)
            {
                sx_painter_fill_rect(painter, sx_rect_make(row_x, row_y, row_width, height), SXGUI_COLOR_SELECT);
                colour = SXGUI_COLOR_SELECT_TEXT;
            }
            if ((item->flags & SXGUI_MENU_CHECKED) != 0)
            {
                sxgui_paint_check_glyph(
                    painter,
                    sx_rect_make(row_x, row_y + (height - SXGUI_CHECK_BOX_SIZE) / 2, SXGUI_CHECK_BOX_SIZE, SXGUI_CHECK_BOX_SIZE),
                    colour);
            }
            sx_painter_draw_text(painter, row_x + SXGUI_MENU_GUTTER, row_y + 2, item->text, colour);
        }
        row_y += height;
    }
}

static void sxgui_paint_menu_popup(struct sxgui_context *ctx)
{
    struct sxgui_menubar *bar = ctx->menubar;

    sxgui_popup_menu_paint(
        &ctx->painter,
        sxgui_menu_popup_rect(ctx, bar, bar->open_menu),
        &bar->menus[bar->open_menu],
        bar->hot_item);
}

/* ---- context menu ------------------------------------------------------- */

void sxgui_context_menu_close(struct sxgui_context *ctx)
{
    if (ctx == 0 || ctx->context_menu == 0)
    {
        return;
    }
    if (ctx->context_menu_windowed && ctx->popup_host != 0 && ctx->popup_host->close != 0)
    {
        ctx->popup_host->close(ctx->popup_host);
    }
    ctx->context_menu = 0;
    ctx->context_menu_hot = -1;
    ctx->context_menu_windowed = 0;
    ctx->context_menu_command = 0;
    ctx->context_menu_user = 0;
}

void sxgui_context_menu_open(
    struct sxgui_context *ctx,
    const struct sxgui_menu *menu,
    int x,
    int y,
    void (*on_command)(int id, void *user),
    void *user)
{
    int width = 0;
    int height = 0;

    if (ctx == 0 || menu == 0 || menu->item_count <= 0)
    {
        return;
    }
    sxgui_context_menu_close(ctx);
    sxgui_popup_close(ctx);
    sxgui_completion_close(ctx);
    if (ctx->menubar != 0)
    {
        ctx->menubar->open_menu = -1;
        ctx->menubar->hot_item = -1;
    }

    sxgui_popup_menu_size(menu, &width, &height);
    ctx->context_menu = menu;
    ctx->context_menu_hot = -1;
    ctx->context_menu_command = on_command;
    ctx->context_menu_user = user;
    /* No button counts as held: the release that opened the menu may never
     * have reached the toolkit (an on_pointer hook took it), and it must not
     * choose an item. A button still held from a press that opened it chooses
     * the item it is released over, as dragging into a menu does on Windows. */
    ctx->context_menu_buttons = 0;

    if (ctx->popup_host != 0 && ctx->popup_host->open != 0 &&
        ctx->popup_host->open(ctx->popup_host, x, y, width, height) == 0)
    {
        ctx->context_menu_windowed = 1;
        ctx->context_menu_rect = sx_rect_make(0, 0, width, height);
        return;
    }

    /* Inside the surface: where it does not fit right of or below the point
     * it opens to the left of or above it, as Windows places it. */
    {
        int surface_width = (int)ctx->target.info.width;
        int surface_height = (int)ctx->target.info.height;

        if (x + width > surface_width)
        {
            x -= width;
        }
        if (y + height > surface_height)
        {
            y -= height;
        }
        x = x < 0 ? 0 : x;
        y = y < 0 ? 0 : y;
    }
    ctx->context_menu_windowed = 0;
    ctx->context_menu_rect = sx_rect_make(x, y, width, height);
}

int sxgui_context_menu_active(const struct sxgui_context *ctx)
{
    return ctx != 0 && ctx->context_menu != 0;
}

int sxgui_context_menu_windowed(const struct sxgui_context *ctx)
{
    return ctx != 0 && ctx->context_menu != 0 && ctx->context_menu_windowed;
}

/* Closes the menu first and only then runs the command: the command may open
 * another menu or a dialog. */
static void sxgui_context_menu_fire(struct sxgui_context *ctx, int index)
{
    void (*command)(int id, void *user) = ctx->context_menu_command;
    void *user = ctx->context_menu_user;
    int id = ctx->context_menu->items[index].id;

    sxgui_context_menu_close(ctx);
    if (command != 0)
    {
        command(id, user);
    }
}

/* A pointer event in the menu's own coordinates (the popup window's, or the
 * surface's when it is drawn inside). As on Windows, an item fires when
 * either button is released over it. */
static int sxgui_context_menu_track(struct sxgui_context *ctx, const struct savanxp_gui_pointer_event *event)
{
    const uint32_t buttons = SAVANXP_MOUSE_BUTTON_LEFT | SAVANXP_MOUSE_BUTTON_RIGHT;
    uint32_t released = ctx->context_menu_buttons & ~event->buttons & buttons;
    int item = sxgui_popup_menu_item_at(ctx->context_menu_rect, ctx->context_menu, event->x, event->y);
    int changed = 0;

    ctx->context_menu_buttons = event->buttons;
    if (item != ctx->context_menu_hot)
    {
        ctx->context_menu_hot = item;
        changed = 1;
    }
    if (released != 0 && sxgui_popup_menu_item_selectable(ctx->context_menu, item))
    {
        sxgui_context_menu_fire(ctx, item);
        changed = 1;
    }
    return changed;
}

int sxgui_context_menu_pointer(struct sxgui_context *ctx, const struct savanxp_gui_pointer_event *event)
{
    if (ctx == 0 || event == 0 || ctx->context_menu == 0 || !ctx->context_menu_windowed)
    {
        return 0;
    }
    return sxgui_context_menu_track(ctx, event);
}

/* The window's own pointer while a menu is open. Drawn inside, the menu is
 * tracked against it; either way a press anywhere off the menu closes it and
 * is consumed, as a click that dismisses a menu does nothing else. */
static int sxgui_context_menu_window_pointer(struct sxgui_context *ctx, const struct savanxp_gui_pointer_event *event)
{
    const uint32_t buttons = SAVANXP_MOUSE_BUTTON_LEFT | SAVANXP_MOUSE_BUTTON_RIGHT;
    uint32_t pressed = event->buttons & ~ctx->last_buttons & buttons;
    int inside = !ctx->context_menu_windowed &&
        sx_rect_contains_point(ctx->context_menu_rect, event->x, event->y);

    if (inside)
    {
        int changed = sxgui_context_menu_track(ctx, event);
        ctx->last_buttons = event->buttons;
        return changed;
    }
    ctx->last_buttons = event->buttons;
    if (!ctx->context_menu_windowed)
    {
        ctx->context_menu_buttons = event->buttons;
        if (ctx->context_menu_hot >= 0)
        {
            ctx->context_menu_hot = -1;
            if (pressed == 0)
            {
                return 1;
            }
        }
    }
    if (pressed != 0)
    {
        sxgui_context_menu_close(ctx);
        return 1;
    }
    return 0;
}

static int sxgui_context_menu_key(struct sxgui_context *ctx, const struct savanxp_input_event *event)
{
    const struct sxgui_menu *menu = ctx->context_menu;

    if (event->key == SAVANXP_KEY_ESC)
    {
        sxgui_context_menu_close(ctx);
    }
    else if (event->key == SAVANXP_KEY_UP || event->key == SAVANXP_KEY_DOWN)
    {
        ctx->context_menu_hot = sxgui_popup_menu_step(menu, ctx->context_menu_hot, event->key == SAVANXP_KEY_DOWN ? 1 : -1);
    }
    else if (event->key == SAVANXP_KEY_ENTER && sxgui_popup_menu_item_selectable(menu, ctx->context_menu_hot))
    {
        sxgui_context_menu_fire(ctx, ctx->context_menu_hot);
    }
    /* Every other key is swallowed while the menu is open. */
    return 1;
}

void sxgui_paint_context_menu_window(struct sxgui_context *ctx, uint32_t *pixels, const struct savanxp_fb_info *info)
{
    struct sx_bitmap bitmap;
    struct sx_painter painter;

    if (ctx == 0 || ctx->context_menu == 0 || !ctx->context_menu_windowed || pixels == 0 || info == 0)
    {
        return;
    }
    sx_bitmap_wrap(&bitmap, pixels, info, SX_PIXEL_FORMAT_BGRX8888);
    sx_painter_init(&painter, &bitmap);
    sxgui_popup_menu_paint(&painter, sx_rect_make(0, 0, (int)info->width, (int)info->height), ctx->context_menu, ctx->context_menu_hot);
}

static void sxgui_paint_scrollbar(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sxgui_scroll_metrics metrics;

    sxgui_scroll_metrics_init(
        &metrics,
        widget->rect,
        (widget->flags & SXGUI_FLAG_HSCROLL) != 0,
        widget->range_min,
        widget->range_max,
        widget->page,
        widget->value);
    sxgui_paint_scroll_metrics(painter, &metrics, sxgui_widget_enabled(widget));
    if (widget->focused)
    {
        sxgui_draw_focus_rect(painter, sxgui_inset(widget->rect, 1));
    }
}

/* Pixel width of the first `caret` characters. The buffer is caller-owned and
 * mutable, so a temporary NUL keeps the measurement allocation-free. */
static int sxgui_text_prefix_width(char *buffer, int caret)
{
    char saved;
    int width;

    if (buffer == 0 || caret <= 0)
    {
        return 0;
    }
    saved = buffer[caret];
    buffer[caret] = '\0';
    width = gfx_text_width(buffer);
    buffer[caret] = saved;
    return width;
}

/* The edit buffers hold UTF-8, and the caret, the selection and every edit
 * stay on character boundaries: a character beyond ASCII (an N with tilde,
 * an accented vowel) is several bytes, and moving or deleting one of them
 * alone would leave a broken sequence in the text. */
static int sxgui_utf8_continuation(char c)
{
    return ((unsigned char)c & 0xc0u) == 0x80u;
}

/* The start of the character before `at`. */
static int sxgui_utf8_prev(const char *text, int at)
{
    if (at <= 0)
    {
        return 0;
    }
    at -= 1;
    while (at > 0 && sxgui_utf8_continuation(text[at]))
    {
        at -= 1;
    }
    return at;
}

/* The end of the character that starts at `at`. */
static int sxgui_utf8_next(const char *text, int at, int length)
{
    if (at >= length)
    {
        return length;
    }
    at += 1;
    while (at < length && sxgui_utf8_continuation(text[at]))
    {
        at += 1;
    }
    return at;
}

/* `at` moved back to the start of the character it falls in. */
static int sxgui_utf8_floor(const char *text, int at)
{
    while (at > 0 && sxgui_utf8_continuation(text[at]))
    {
        at -= 1;
    }
    return at;
}

/* sxgui.h. */
int sxgui_key_text(const struct savanxp_input_event *event, char out[4])
{
    uint32_t value;

    if (event->ascii < 0x20 || event->ascii == 0x7f)
    {
        return 0;
    }
    value = (uint32_t)event->ascii;
    if (value < 0x80u)
    {
        out[0] = (char)value;
        return 1;
    }
    if (value < 0xa0u || (value >= 0xd800u && value <= 0xdfffu) || value > 0x10ffffu)
    {
        return 0;
    }
    if (value < 0x800u)
    {
        out[0] = (char)(0xc0u | (value >> 6));
        out[1] = (char)(0x80u | (value & 0x3fu));
        return 2;
    }
    if (value < 0x10000u)
    {
        out[0] = (char)(0xe0u | (value >> 12));
        out[1] = (char)(0x80u | ((value >> 6) & 0x3fu));
        out[2] = (char)(0x80u | (value & 0x3fu));
        return 3;
    }
    out[0] = (char)(0xf0u | (value >> 18));
    out[1] = (char)(0x80u | ((value >> 12) & 0x3fu));
    out[2] = (char)(0x80u | ((value >> 6) & 0x3fu));
    out[3] = (char)(0x80u | (value & 0x3fu));
    return 4;
}

static int sxgui_types_text(const struct savanxp_input_event *event)
{
    char ignored[4];
    return sxgui_key_text(event, ignored) > 0;
}

static int sxgui_textfield_inner_width(const struct sxgui_widget *widget)
{
    return widget->rect.width - 2 * 2 - 3 * 2;
}

static void sxgui_textfield_clamp_caret(struct sxgui_widget *widget)
{
    int length = widget->edit_buffer != 0 ? (int)strlen(widget->edit_buffer) : 0;
    if (widget->caret < 0)
    {
        widget->caret = 0;
    }
    if (widget->caret > length)
    {
        widget->caret = length;
    }
    if (widget->edit_buffer != 0)
    {
        widget->caret = sxgui_utf8_floor(widget->edit_buffer, widget->caret);
    }
}

static void sxgui_textfield_scroll_to_caret(struct sxgui_widget *widget)
{
    int inner_width = sxgui_textfield_inner_width(widget);
    int caret_x = sxgui_text_prefix_width(widget->edit_buffer, widget->caret);

    if (inner_width < 1)
    {
        inner_width = 1;
    }
    if (caret_x - widget->scroll > inner_width - 1)
    {
        widget->scroll = caret_x - (inner_width - 1);
    }
    if (caret_x - widget->scroll < 0)
    {
        widget->scroll = caret_x;
    }
    if (widget->scroll < 0)
    {
        widget->scroll = 0;
    }
}

/* ---- textedit's own document: a buffer that grows, and undo ---------------
 *
 * Every change to a text widget's buffer goes through sxgui_edit_insert and
 * sxgui_edit_remove. With no edit_state they behave as before: a fixed buffer,
 * what does not fit is cut off. With one, the buffer grows and each change is
 * recorded. The history is a single array: records [0, done) are applied,
 * [done, count) were undone and can be redone, and any new change drops those.
 * The records of one user operation share a step, so typing over a selection
 * (a removal and an insertion) undoes at once. A run of typing or of
 * deletions extends its last record instead of adding one per key.
 */

#define SXGUI_UNDO_LIMIT 4096

struct sxgui_undo_record {
    int step;
    int insert;     /* 1: `text` was inserted at `pos`; 0: it was removed from there */
    int pos;
    int length;
    char *text;
};

struct sxgui_textedit_state {
    char *buffer;
    int capacity;
    struct sxgui_undo_record *records;
    int record_capacity;
    int count;
    int done;
    int step;
    /* where the caret was left by the last change that a next key may
     * extend (typing, Backspace, Delete); -1 when the run is closed */
    int run_caret;
    int run_insert;
};

static void sxgui_undo_free_from(struct sxgui_textedit_state *state, int first)
{
    int index;
    for (index = first; index < state->count; ++index)
    {
        free(state->records[index].text);
    }
    state->count = first;
    if (state->done > first)
    {
        state->done = first;
    }
}

/* A new user operation: its records get a step of their own. */
static void sxgui_edit_begin(struct sxgui_widget *widget)
{
    if (widget->edit_state != 0)
    {
        widget->edit_state->step += 1;
    }
}

/* Makes room for a document of `length` bytes plus its NUL. A fixed buffer
 * cannot grow, so it only answers whether it fits. */
static int sxgui_edit_reserve(struct sxgui_widget *widget, int length)
{
    struct sxgui_textedit_state *state = widget->edit_state;
    int capacity;
    char *grown;

    if (length < widget->edit_capacity)
    {
        return 1;
    }
    if (state == 0 || length >= 0x40000000)
    {
        return 0;
    }
    capacity = state->capacity > 0 ? state->capacity : 256;
    while (capacity <= length)
    {
        capacity *= 2;
    }
    grown = (char *)realloc(state->buffer, (size_t)capacity);
    if (grown == 0)
    {
        return 0;
    }
    state->buffer = grown;
    state->capacity = capacity;
    widget->edit_buffer = grown;
    widget->edit_capacity = capacity;
    return 1;
}

/* Records a change, or extends the open run with it. A record that cannot be
 * allocated empties the history: an undo that skipped a change would undo the
 * wrong bytes, and no undo at all is the honest failure. */
static void sxgui_undo_record(
    struct sxgui_widget *widget, int insert, int pos, const char *text, int length, int merge)
{
    struct sxgui_textedit_state *state = widget->edit_state;
    struct sxgui_undo_record *last;
    struct sxgui_undo_record *record;
    char *copy;

    if (state == 0)
    {
        return;
    }
    sxgui_undo_free_from(state, state->done);
    last = state->count > 0 ? &state->records[state->count - 1] : 0;
    if (merge && last != 0 && state->run_caret == widget->caret &&
        state->run_insert == insert && last->insert == insert &&
        (insert ? last->pos + last->length == pos
                : (pos + length == last->pos || pos == last->pos)))
    {
        copy = (char *)realloc(last->text, (size_t)(last->length + length));
        if (copy == 0)
        {
            sxgui_undo_free_from(state, 0);
            return;
        }
        if (!insert && pos + length == last->pos)
        {
            /* Backspace: the new byte goes before the run. */
            memmove(copy + length, copy, (size_t)last->length);
            memcpy(copy, text, (size_t)length);
            last->pos = pos;
        }
        else
        {
            memcpy(copy + last->length, text, (size_t)length);
        }
        last->text = copy;
        last->length += length;
        return;
    }
    if (state->count == SXGUI_UNDO_LIMIT)
    {
        /* Forget the oldest step, whole. */
        int drop = 1;
        int index;
        while (drop < state->count && state->records[drop].step == state->records[0].step)
        {
            ++drop;
        }
        for (index = 0; index < drop; ++index)
        {
            free(state->records[index].text);
        }
        memmove(state->records, state->records + drop,
            sizeof(*state->records) * (size_t)(state->count - drop));
        state->count -= drop;
        state->done = state->count;
    }
    if (state->count == state->record_capacity)
    {
        int capacity = state->record_capacity > 0 ? state->record_capacity * 2 : 64;
        struct sxgui_undo_record *grown;
        if (capacity > SXGUI_UNDO_LIMIT)
        {
            capacity = SXGUI_UNDO_LIMIT;
        }
        grown = (struct sxgui_undo_record *)realloc(
            state->records, sizeof(*grown) * (size_t)capacity);
        if (grown == 0)
        {
            sxgui_undo_free_from(state, 0);
            return;
        }
        state->records = grown;
        state->record_capacity = capacity;
    }
    copy = (char *)malloc((size_t)length);
    if (copy == 0)
    {
        sxgui_undo_free_from(state, 0);
        return;
    }
    memcpy(copy, text, (size_t)length);
    record = &state->records[state->count];
    record->step = state->step;
    record->insert = insert;
    record->pos = pos;
    record->length = length;
    record->text = copy;
    state->count += 1;
    state->done = state->count;
}

/* The two changes, without recording. */
static int sxgui_edit_put(struct sxgui_widget *widget, int at, const char *text, int count)
{
    int length = (int)strlen(widget->edit_buffer);

    if (count <= 0)
    {
        return 0;
    }
    if (!sxgui_edit_reserve(widget, length + count))
    {
        if (widget->edit_state != 0)
        {
            return 0;
        }
        /* A fixed buffer takes what fits: unlike a write to the clipboard,
         * the user SEES what is left out. */
        count = widget->edit_capacity - 1 - length;
        if (count <= 0)
        {
            return 0;
        }
    }
    memmove(widget->edit_buffer + at + count, widget->edit_buffer + at, (size_t)(length - at + 1));
    memcpy(widget->edit_buffer + at, text, (size_t)count);
    return count;
}

static void sxgui_edit_cut_out(struct sxgui_widget *widget, int start, int end)
{
    int length = (int)strlen(widget->edit_buffer);
    memmove(widget->edit_buffer + start, widget->edit_buffer + end, (size_t)(length - end + 1));
}

/* Inserts at `at` and returns how many bytes went in. `merge` lets a typed
 * key extend the run of typing before it. The caret is the caller's. */
static int sxgui_edit_insert(struct sxgui_widget *widget, int at, const char *text, int count, int merge)
{
    count = sxgui_edit_put(widget, at, text, count);
    if (count > 0)
    {
        sxgui_undo_record(widget, 1, at, widget->edit_buffer + at, count, merge);
        if (widget->edit_state != 0)
        {
            widget->edit_state->run_caret = merge ? at + count : -1;
            widget->edit_state->run_insert = 1;
        }
        widget->modified = 1;
    }
    return count;
}

/* Removes [start, end). `merge` lets Backspace or Delete extend the run of
 * deletions before it; `caret_after` is where the caller leaves the caret. */
static void sxgui_edit_remove(struct sxgui_widget *widget, int start, int end, int merge, int caret_after)
{
    if (end <= start)
    {
        return;
    }
    sxgui_undo_record(widget, 0, start, widget->edit_buffer + start, end - start, merge);
    sxgui_edit_cut_out(widget, start, end);
    if (widget->edit_state != 0)
    {
        widget->edit_state->run_caret = merge ? caret_after : -1;
        widget->edit_state->run_insert = 0;
    }
    widget->modified = 1;
}

/* Undo (direction -1) or redo (+1) one step. */
static int sxgui_edit_replay(struct sxgui_widget *widget, int direction)
{
    struct sxgui_textedit_state *state;
    int step;
    int changed = 0;

    if (widget == 0 || widget->kind != SXGUI_TEXTEDIT || widget->edit_state == 0)
    {
        return 0;
    }
    state = widget->edit_state;
    if (direction < 0 ? state->done == 0 : state->done == state->count)
    {
        return 0;
    }
    step = state->records[direction < 0 ? state->done - 1 : state->done].step;
    while (direction < 0 ? state->done > 0 && state->records[state->done - 1].step == step
                         : state->done < state->count && state->records[state->done].step == step)
    {
        struct sxgui_undo_record *record =
            &state->records[direction < 0 ? state->done - 1 : state->done];
        /* An undone insertion is a removal and the other way round. */
        int put = direction < 0 ? !record->insert : record->insert;

        if (put)
        {
            if (sxgui_edit_put(widget, record->pos, record->text, record->length) != record->length)
            {
                break; /* out of memory: stop where the document still matches */
            }
            widget->caret = record->pos + record->length;
        }
        else
        {
            sxgui_edit_cut_out(widget, record->pos, record->pos + record->length);
            widget->caret = record->pos;
        }
        state->done += direction;
        changed = 1;
    }
    if (changed)
    {
        widget->sel_anchor = -1;
        widget->modified = 1;
        state->run_caret = -1;
    }
    return changed;
}

/* ---- text selection (textfield and textedit) --------------------------------------
 *
 * Shared by both text widgets: they work on edit_buffer, caret and sel_anchor,
 * and do not know which widget they belong to.
 *
 * The range lives in two integers: sel_anchor (where it started) and caret
 * (where it is now). There is no separate buffer, so nothing has to be kept in
 * sync with edits -- the only thing an edit has to do is drop the anchor.
 */

static int sxgui_sel_active(const struct sxgui_widget *widget)
{
    return widget->sel_anchor >= 0 && widget->sel_anchor != widget->caret;
}

static int sxgui_sel_start(const struct sxgui_widget *widget)
{
    return widget->sel_anchor < widget->caret ? widget->sel_anchor : widget->caret;
}

static int sxgui_sel_end(const struct sxgui_widget *widget)
{
    return widget->sel_anchor > widget->caret ? widget->sel_anchor : widget->caret;
}

static void sxgui_sel_clear(struct sxgui_widget *widget)
{
    widget->sel_anchor = -1;
}

/* Before moving the caret: with shift it anchors (if there was no anchor) so
 * the move extends; without shift it lets go, which collapses the
 * selection. */
static void sxgui_sel_begin_move(struct sxgui_widget *widget, int extend)
{
    if (!extend)
    {
        sxgui_sel_clear(widget);
        return;
    }
    if (widget->sel_anchor < 0)
    {
        widget->sel_anchor = widget->caret;
    }
}

static int sxgui_sel_delete(struct sxgui_widget *widget)
{
    int start;
    int end;

    if (!sxgui_sel_active(widget))
    {
        return 0;
    }
    start = sxgui_sel_start(widget);
    end = sxgui_sel_end(widget);
    sxgui_edit_remove(widget, start, end, 0, start);
    widget->caret = start;
    sxgui_sel_clear(widget);
    return 1;
}

/* Copy to the clipboard without an intermediate buffer: the string is cut at
 * the end of the selection, copied, and the byte put back. The toolkit runs on
 * a single thread, so nobody can see the buffer truncated in between. */
static int sxgui_sel_copy(struct sxgui_widget *widget)
{
    int start;
    int end;
    char saved;
    int result;

    if (!sxgui_sel_active(widget))
    {
        return 0;
    }
    start = sxgui_sel_start(widget);
    end = sxgui_sel_end(widget);
    saved = widget->edit_buffer[end];
    widget->edit_buffer[end] = '\0';
    result = sxgui_clipboard_set(widget->edit_buffer + start);
    widget->edit_buffer[end] = saved;
    return result >= 0;
}

/* Pasting does need an intermediate copy: the text has to go into the middle
 * of the buffer being edited. It is static rather than on the stack because it
 * is 8 KiB; the cost is once per process, not per paste. */
static char g_sxgui_paste[SAVANXP_CLIPBOARD_CAPACITY];

static int sxgui_sel_paste(struct sxgui_widget *widget, int single_line)
{
    int pasted;
    int insert;

    if (sxgui_clipboard_get(g_sxgui_paste, (int)sizeof(g_sxgui_paste)) <= 0)
    {
        return 0;
    }
    if (single_line)
    {
        /* A single-line field keeps the first line. Inserting the raw newline
         * would leave a character the widget can neither draw nor navigate. */
        int index;
        for (index = 0; g_sxgui_paste[index] != '\0'; ++index)
        {
            if (g_sxgui_paste[index] == '\n' || g_sxgui_paste[index] == '\r')
            {
                g_sxgui_paste[index] = '\0';
                break;
            }
        }
    }
    (void)sxgui_sel_delete(widget);

    /* A fixed buffer takes what fits; a document grows (sxgui_edit_put). */
    pasted = (int)strlen(g_sxgui_paste);
    insert = sxgui_edit_insert(widget, widget->caret, g_sxgui_paste, pasted, 0);
    if (insert <= 0)
    {
        return 0;
    }
    widget->caret += insert;
    sxgui_sel_clear(widget);
    return 1;
}

/* Mirror of sxgui_textedit_caret_from_point for the single-line field. Same
 * reason: click and drag have to compute identically. */
static int sxgui_textfield_caret_from_point(const struct sxgui_widget *widget, int x)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
    int local_x = x - (inner.x + SXGUI_TEXT_PAD) + widget->scroll;
    int length = (int)strlen(widget->edit_buffer);
    int position = 0;

    for (;;)
    {
        if (sxgui_text_prefix_width(widget->edit_buffer, position) >= local_x || position >= length)
        {
            return position;
        }
        position = sxgui_utf8_next(widget->edit_buffer, position, length);
    }
}

static void sxgui_paint_textfield(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
    int text_y = inner.y + (inner.height - gfx_text_height()) / 2;
    int text_x = inner.x + SXGUI_TEXT_PAD - widget->scroll;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FIELD);
    sxgui_draw_sunken(painter, widget->rect);

    if (!sx_painter_push_clip(painter, inner))
    {
        return;
    }
    if (widget->edit_buffer != 0)
    {
        sx_painter_draw_text(painter, text_x, text_y, widget->edit_buffer, SXGUI_COLOR_TEXT);
    }
    /* As in textedit: first the whole line and THEN the highlighted span, or
     * the normal text would cover it. */
    if (widget->edit_buffer != 0 && sxgui_sel_active(widget))
    {
        int from = sxgui_sel_start(widget);
        int to = sxgui_sel_end(widget);
        int x_from = text_x + sxgui_text_prefix_width(widget->edit_buffer, from);
        int x_to = text_x + sxgui_text_prefix_width(widget->edit_buffer, to);
        char run[256];
        int run_length = to - from;

        sx_painter_fill_rect(
            painter,
            sx_rect_make(x_from, text_y, x_to - x_from, gfx_text_height()),
            SXGUI_COLOR_SELECT);
        if (run_length > 0 && run_length < (int)sizeof(run))
        {
            memcpy(run, widget->edit_buffer + from, (size_t)run_length);
            run[run_length] = '\0';
            sx_painter_draw_text(painter, x_from, text_y, run, SXGUI_COLOR_SELECT_TEXT);
        }
    }
    if (widget->focused)
    {
        int caret_x = text_x + sxgui_text_prefix_width(widget->edit_buffer, widget->caret);
        sx_painter_vline(painter, caret_x, text_y, gfx_text_height(), SXGUI_COLOR_TEXT);
    }
    sx_painter_pop_clip(painter);
}

/* ---- textedit (multi-line editor) ----------------------------------------
 *
 * The document is the caller's buffer, with lines separated by '\n'. There is
 * no line index: the buffer is walked each time. For the sizes a notepad
 * handles that is plenty, and it avoids keeping a duplicate structure that
 * could drift out of sync with the text.
 */

static int sxgui_textedit_line_count(const char *text)
{
    int count = 1;

    if (text == 0)
    {
        return 1;
    }
    while (*text != 0)
    {
        if (*text == '\n')
        {
            count += 1;
        }
        text += 1;
    }
    return count;
}

/* Index of the first character of `line`; the end if the line does not exist. */
static int sxgui_textedit_line_start(const char *text, int line)
{
    int index = 0;
    int current = 0;

    if (text == 0)
    {
        return 0;
    }
    while (text[index] != 0 && current < line)
    {
        if (text[index] == '\n')
        {
            current += 1;
        }
        index += 1;
    }
    return index;
}

static int sxgui_textedit_line_length(const char *text, int start)
{
    int length = 0;

    if (text == 0)
    {
        return 0;
    }
    while (text[start + length] != 0 && text[start + length] != '\n')
    {
        length += 1;
    }
    return length;
}

static int sxgui_textedit_caret_line(const char *text, int caret)
{
    int index = 0;
    int line = 0;

    if (text == 0)
    {
        return 0;
    }
    while (index < caret && text[index] != 0)
    {
        if (text[index] == '\n')
        {
            line += 1;
        }
        index += 1;
    }
    return line;
}

static int sxgui_textedit_visible_rows(const struct sxgui_widget *widget)
{
    int rows = (widget->rect.height - 4) / sxgui_row_height();
    return rows > 0 ? rows : 1;
}

static int sxgui_textedit_has_scrollbar(const struct sxgui_widget *widget)
{
    return sxgui_textedit_line_count(widget->edit_buffer) > sxgui_textedit_visible_rows(widget);
}

static struct sx_rect sxgui_textedit_inner(const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
    if (sxgui_textedit_has_scrollbar(widget))
    {
        inner.width -= SXGUI_SCROLLBAR_THICKNESS;
    }
    return inner;
}

/* The gutter, at the left of the text: a column for marks when the program
 * asks for them, then the line numbers, as wide as the last line's number
 * (three digits at least, so it does not jump while typing the first lines). */
#define SXGUI_GUTTER_MARK_WIDTH 14

static int sxgui_textedit_gutter_width(const struct sxgui_widget *widget)
{
    int width = 0;

    if (widget->edit_marks != 0)
    {
        width += SXGUI_GUTTER_MARK_WIDTH;
    }
    if ((widget->edit_flags & SXGUI_TEXTEDIT_LINE_NUMBERS) != 0)
    {
        int count = sxgui_textedit_line_count(widget->edit_buffer);
        int digits = 1;
        while (count >= 10)
        {
            count /= 10;
            ++digits;
        }
        if (digits < 3)
        {
            digits = 3;
        }
        width += digits * gfx_text_width("0") + 2 * SXGUI_TEXT_PAD;
    }
    return width;
}

/* Where the text goes: the inside minus the scrollbar and the gutter. */
static struct sx_rect sxgui_textedit_text_area(const struct sxgui_widget *widget)
{
    struct sx_rect area = sxgui_textedit_inner(widget);
    int gutter = sxgui_textedit_gutter_width(widget);

    if (gutter > area.width)
    {
        gutter = area.width;
    }
    area.x += gutter;
    area.width -= gutter;
    return area;
}

static struct sx_rect sxgui_textedit_scrollbar_rect(const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
    return sx_rect_make(
        inner.x + inner.width - SXGUI_SCROLLBAR_THICKNESS,
        inner.y,
        SXGUI_SCROLLBAR_THICKNESS,
        inner.height);
}

static void sxgui_textedit_metrics(const struct sxgui_widget *widget, struct sxgui_scroll_metrics *metrics)
{
    int visible = sxgui_textedit_visible_rows(widget);
    int max_scroll = sxgui_textedit_line_count(widget->edit_buffer) - visible;

    sxgui_scroll_metrics_init(
        metrics,
        sxgui_textedit_scrollbar_rect(widget),
        0,
        0,
        max_scroll > 0 ? max_scroll : 0,
        visible,
        widget->value);
}

/* Press on textedit's embedded scrollbar column. Mirrors
 * sxgui_listbox_scrollbar_press, but writes `value` (the first visible line)
 * instead of `scroll`, which here is the horizontal pixel offset shared with
 * textfield. Returns non-zero when the press landed on the scrollbar. */
static int sxgui_textedit_scrollbar_press(
    struct sxgui_context *ctx,
    int index,
    struct sxgui_widget *widget,
    const struct savanxp_gui_pointer_event *event,
    int *changed)
{
    struct sxgui_scroll_metrics metrics;
    int grab_offset = 0;
    int part;

    if (!sxgui_textedit_has_scrollbar(widget) ||
        !sx_rect_contains_point(sxgui_textedit_scrollbar_rect(widget), event->x, event->y))
    {
        return 0;
    }
    sxgui_textedit_metrics(widget, &metrics);
    part = sxgui_scroll_hit_part(&metrics, event->x, event->y, &grab_offset);
    if (part == SXGUI_SCROLL_THUMB)
    {
        ctx->capture_index = index;
        ctx->capture_part = part;
        ctx->capture_offset = grab_offset;
    }
    else if (part != SXGUI_SCROLL_NONE)
    {
        widget->value = sxgui_scroll_step_value(&metrics, part);
        *changed = 1;
    }
    return 1;
}

/* `value` is the first visible line and `scroll` the horizontal offset in
 * pixels -- the same split the textfield uses for its scroll. */
static void sxgui_textedit_reveal_caret(struct sxgui_widget *widget)
{
    int line = sxgui_textedit_caret_line(widget->edit_buffer, widget->caret);
    int visible = sxgui_textedit_visible_rows(widget);
    int start = sxgui_textedit_line_start(widget->edit_buffer, line);
    int inner_width = sxgui_textedit_text_area(widget).width - 6;
    int caret_x;

    if (line < widget->value)
    {
        widget->value = line;
    }
    if (line > widget->value + visible - 1)
    {
        widget->value = line - visible + 1;
    }
    if (widget->value < 0)
    {
        widget->value = 0;
    }

    if (inner_width < 1)
    {
        inner_width = 1;
    }
    caret_x = sxgui_text_prefix_width(widget->edit_buffer + start, widget->caret - start);
    if (caret_x - widget->scroll > inner_width - 1)
    {
        widget->scroll = caret_x - (inner_width - 1);
    }
    if (caret_x - widget->scroll < 0)
    {
        widget->scroll = caret_x;
    }
    if (widget->scroll < 0)
    {
        widget->scroll = 0;
    }
}

/* Caret position for a screen point. The click (which anchors) and the drag
 * (which extends) use it, and they have to agree exactly: if the drag computed
 * differently, releasing the button would move the selection. */
static int sxgui_textedit_caret_from_point(const struct sxgui_widget *widget, int x, int y)
{
    struct sx_rect inner = sxgui_textedit_text_area(widget);
    int row = widget->value + (y - inner.y) / sxgui_row_height();
    int line_count = sxgui_textedit_line_count(widget->edit_buffer);
    int local_x = x - (inner.x + SXGUI_TEXT_PAD) + widget->scroll;
    int start;
    int length;
    int position;

    if (row < 0)
    {
        row = 0;
    }
    if (row > line_count - 1)
    {
        row = line_count - 1;
    }
    start = sxgui_textedit_line_start(widget->edit_buffer, row);
    length = sxgui_textedit_line_length(widget->edit_buffer, start);
    position = 0;
    for (;;)
    {
        if (sxgui_text_prefix_width(widget->edit_buffer + start, position) >= local_x || position >= length)
        {
            return start + position;
        }
        position = sxgui_utf8_next(widget->edit_buffer + start, position, length);
    }
}

/* ---- completion list ------------------------------------------------------
 *
 * The list lives in the context, as the combobox's dropdown does, and is
 * painted in the overlay pass. Its items are the caller's; what is shown is
 * the subset that begins with the word between completion_start and the
 * caret, recomputed after every key, so nothing is copied or allocated.
 */

#define SXGUI_COMPLETION_MAX_ROWS 8
#define SXGUI_COMPLETION_MIN_WIDTH 120

static int sxgui_completion_word_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static char sxgui_lower_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* The editor the list belongs to; 0 when it is closed or that widget is no
 * longer an editor with a document. */
static struct sxgui_widget *sxgui_completion_editor(const struct sxgui_context *ctx)
{
    struct sxgui_widget *widget;

    if (ctx->completion_owner < 0 || ctx->widgets == 0 || ctx->completion_owner >= ctx->widget_count ||
        ctx->modal_route)
    {
        return 0;
    }
    widget = &ctx->widgets[ctx->completion_owner];
    if (widget->kind != SXGUI_TEXTEDIT || widget->edit_buffer == 0)
    {
        return 0;
    }
    return widget;
}

/* Whether item `index` begins with the word typed so far. */
static int sxgui_completion_matches(const struct sxgui_context *ctx, const struct sxgui_widget *widget, int index)
{
    const char *item = ctx->completion_items[index];
    int length = widget->caret - ctx->completion_start;
    int at;

    if (item == 0)
    {
        return 0;
    }
    for (at = 0; at < length; ++at)
    {
        if (item[at] == '\0' ||
            sxgui_lower_ascii(item[at]) != sxgui_lower_ascii(widget->edit_buffer[ctx->completion_start + at]))
        {
            return 0;
        }
    }
    return 1;
}

/* How many items match before `index` (its row among the shown ones), or all
 * of them for index == completion_count. */
static int sxgui_completion_rank(const struct sxgui_context *ctx, const struct sxgui_widget *widget, int index)
{
    int rank = 0;
    int at;

    for (at = 0; at < index && at < ctx->completion_count; ++at)
    {
        rank += sxgui_completion_matches(ctx, widget, at);
    }
    return rank;
}

/* The item shown at row `rank`, or -1. */
static int sxgui_completion_nth(const struct sxgui_context *ctx, const struct sxgui_widget *widget, int rank)
{
    int at;

    for (at = 0; at < ctx->completion_count && rank >= 0; ++at)
    {
        if (sxgui_completion_matches(ctx, widget, at) && rank-- == 0)
        {
            return at;
        }
    }
    return -1;
}

/* The word is still being typed: the editor has the focus and no selection,
 * and the caret is at or after the word's start with only word characters
 * between them. */
static int sxgui_completion_valid(const struct sxgui_context *ctx, const struct sxgui_widget *widget)
{
    int length = (int)strlen(widget->edit_buffer);
    int at;

    if (ctx->focus_index != ctx->completion_owner || ctx->modal != 0 || ctx->context_menu != 0)
    {
        return 0;
    }
    if (widget->sel_anchor >= 0 && widget->sel_anchor != widget->caret)
    {
        return 0;
    }
    if (ctx->completion_start < 0 || ctx->completion_start > widget->caret || widget->caret > length)
    {
        return 0;
    }
    for (at = ctx->completion_start; at < widget->caret; ++at)
    {
        if (!sxgui_completion_word_char(widget->edit_buffer[at]))
        {
            return 0;
        }
    }
    return 1;
}

/* Keeps the selection on a matching item: the one the word spells in full if
 * there is one, else the one already selected if it still matches, else the
 * first. 0 if nothing matches. */
static int sxgui_completion_pick(struct sxgui_context *ctx, const struct sxgui_widget *widget)
{
    int length = widget->caret - ctx->completion_start;
    int first = -1;
    int at;

    for (at = 0; at < ctx->completion_count; ++at)
    {
        if (!sxgui_completion_matches(ctx, widget, at))
        {
            continue;
        }
        if (first < 0)
        {
            first = at;
        }
        if (length > 0 && ctx->completion_items[at][length] == '\0')
        {
            ctx->completion_hot = at;
            return 1;
        }
    }
    if (first < 0)
    {
        return 0;
    }
    if (ctx->completion_hot < 0 || ctx->completion_hot >= ctx->completion_count ||
        !sxgui_completion_matches(ctx, widget, ctx->completion_hot))
    {
        ctx->completion_hot = first;
    }
    return 1;
}

static int sxgui_completion_rows(const struct sxgui_context *ctx)
{
    int rows = (ctx->completion_rect.height - 2) / sxgui_row_height();
    return rows > 0 ? rows : 1;
}

/* Places the list under the word's first character, or above its line when
 * it does not fit below; 0 if the word's line is scrolled out of view. Its
 * width follows every item, not only those shown, so it does not change
 * while the user types. */
static int sxgui_completion_layout(struct sxgui_context *ctx, struct sxgui_widget *widget, int matches)
{
    struct sx_rect area = sxgui_textedit_text_area(widget);
    int row_height = sxgui_row_height();
    int line = sxgui_textedit_caret_line(widget->edit_buffer, ctx->completion_start);
    int line_start = sxgui_textedit_line_start(widget->edit_buffer, line);
    int rows = matches < SXGUI_COMPLETION_MAX_ROWS ? matches : SXGUI_COMPLETION_MAX_ROWS;
    int surface_width = (int)ctx->target.info.width;
    int surface_height = (int)ctx->target.info.height;
    int width = SXGUI_COMPLETION_MIN_WIDTH;
    int height = rows * row_height + 2;
    int row_y;
    int x;
    int y;
    int at;

    if (matches <= 0 || line < widget->value || line >= widget->value + sxgui_textedit_visible_rows(widget))
    {
        return 0;
    }
    for (at = 0; at < ctx->completion_count; ++at)
    {
        if (ctx->completion_items[at] != 0)
        {
            int item_width = gfx_text_width(ctx->completion_items[at]) + 2 * SXGUI_TEXT_PAD + 2;
            if (item_width > width)
            {
                width = item_width;
            }
        }
    }
    if (matches > rows)
    {
        width += SXGUI_SCROLLBAR_THICKNESS;
    }
    if (width > surface_width)
    {
        width = surface_width;
    }

    x = area.x - widget->scroll +
        sxgui_text_prefix_width(widget->edit_buffer + line_start, ctx->completion_start - line_start) - 1;
    row_y = area.y + (line - widget->value) * row_height;
    y = row_y + row_height;
    if (y + height > surface_height)
    {
        y = row_y - height;
    }
    x = sxgui_clamp_int(x, 0, surface_width - width > 0 ? surface_width - width : 0);
    y = sxgui_clamp_int(y, 0, surface_height - height > 0 ? surface_height - height : 0);
    ctx->completion_rect = sx_rect_make(x, y, width, height);
    return 1;
}

/* Scrolls the list so the selected item is shown. */
static void sxgui_completion_reveal(struct sxgui_context *ctx, const struct sxgui_widget *widget, int matches)
{
    int rows = sxgui_completion_rows(ctx);
    int rank = sxgui_completion_rank(ctx, widget, ctx->completion_hot);
    int max_scroll = matches - rows;

    if (rank < ctx->completion_scroll)
    {
        ctx->completion_scroll = rank;
    }
    if (rank >= ctx->completion_scroll + rows)
    {
        ctx->completion_scroll = rank - rows + 1;
    }
    ctx->completion_scroll = sxgui_clamp_int(ctx->completion_scroll, 0, max_scroll > 0 ? max_scroll : 0);
}

/* Brings the list up to date with the editor after anything that may have
 * changed it, closing it when the word is gone. 1 if it is still open. */
static int sxgui_completion_update(struct sxgui_context *ctx)
{
    struct sxgui_widget *widget = sxgui_completion_editor(ctx);
    int matches;

    if (widget == 0 || !sxgui_completion_valid(ctx, widget) || !sxgui_completion_pick(ctx, widget))
    {
        sxgui_completion_close(ctx);
        return 0;
    }
    matches = sxgui_completion_rank(ctx, widget, ctx->completion_count);
    if (!sxgui_completion_layout(ctx, widget, matches))
    {
        sxgui_completion_close(ctx);
        return 0;
    }
    sxgui_completion_reveal(ctx, widget, matches);
    return 1;
}

/* Puts the selected item in place of the whole word at the caret, the part
 * after the caret too, and closes the list. */
static void sxgui_completion_accept(struct sxgui_context *ctx, struct sxgui_widget *widget)
{
    const char *item = ctx->completion_items[ctx->completion_hot];
    int start = ctx->completion_start;
    int end = widget->caret;

    sxgui_completion_close(ctx);
    if (item == 0)
    {
        return;
    }
    while (widget->edit_buffer[end] != '\0' && sxgui_completion_word_char(widget->edit_buffer[end]))
    {
        ++end;
    }
    if ((int)strlen(item) == end - start && strncmp(item, widget->edit_buffer + start, (size_t)(end - start)) == 0)
    {
        sxgui_textedit_set_caret(widget, end);
        return;
    }
    (void)sxgui_textedit_replace(widget, start, end, item);
    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
}

/* The keys the list takes while it is open; 0 lets the key reach the
 * editor, after which sxgui_handle_key brings the list up to date. */
static int sxgui_completion_key(struct sxgui_context *ctx, const struct savanxp_input_event *event)
{
    struct sxgui_widget *widget;
    int matches;
    int rank;

    if (!sxgui_completion_update(ctx))
    {
        return 0;
    }
    if ((event->modifiers & (SAVANXP_KEY_MOD_CTRL | SAVANXP_KEY_MOD_ALT | SAVANXP_KEY_MOD_ALT_GR)) != 0)
    {
        return 0;
    }
    widget = sxgui_completion_editor(ctx);
    matches = sxgui_completion_rank(ctx, widget, ctx->completion_count);
    rank = sxgui_completion_rank(ctx, widget, ctx->completion_hot);
    switch (event->key)
    {
    case SAVANXP_KEY_ESC:
        sxgui_completion_close(ctx);
        return 1;
    case SAVANXP_KEY_ENTER:
    case SAVANXP_KEY_TAB:
        sxgui_completion_accept(ctx, widget);
        return 1;
    case SAVANXP_KEY_UP:
        rank -= 1;
        break;
    case SAVANXP_KEY_DOWN:
        rank += 1;
        break;
    case SAVANXP_KEY_PAGE_UP:
        rank -= sxgui_completion_rows(ctx) - 1;
        break;
    case SAVANXP_KEY_PAGE_DOWN:
        rank += sxgui_completion_rows(ctx) - 1;
        break;
    default:
        return 0;
    }
    ctx->completion_hot = sxgui_completion_nth(ctx, widget, sxgui_clamp_int(rank, 0, matches - 1));
    sxgui_completion_reveal(ctx, widget, matches);
    return 1;
}

static struct sx_rect sxgui_completion_scrollbar_rect(const struct sxgui_context *ctx)
{
    struct sx_rect inner = sxgui_inset(ctx->completion_rect, 1);
    return sx_rect_make(inner.x + inner.width - SXGUI_SCROLLBAR_THICKNESS, inner.y, SXGUI_SCROLLBAR_THICKNESS,
        inner.height);
}

static void sxgui_completion_metrics(
    const struct sxgui_context *ctx, int matches, struct sxgui_scroll_metrics *metrics)
{
    int rows = sxgui_completion_rows(ctx);
    sxgui_scroll_metrics_init(metrics, sxgui_completion_scrollbar_rect(ctx), 0, 0,
        matches - rows > 0 ? matches - rows : 0, rows, ctx->completion_scroll);
}

static void sxgui_paint_completion(struct sxgui_context *ctx)
{
    struct sxgui_widget *widget;
    struct sx_painter *painter = &ctx->painter;
    struct sx_rect inner;
    int row_height = sxgui_row_height();
    int matches;
    int rows;
    int rank;
    int at;

    if (!sxgui_completion_update(ctx))
    {
        return;
    }
    widget = sxgui_completion_editor(ctx);
    matches = sxgui_completion_rank(ctx, widget, ctx->completion_count);
    rows = sxgui_completion_rows(ctx);
    inner = sxgui_inset(ctx->completion_rect, 1);
    sx_painter_fill_rect(painter, ctx->completion_rect, SXGUI_COLOR_FIELD);
    sx_painter_draw_frame(painter, ctx->completion_rect, SXGUI_COLOR_DARK);
    if (matches > rows)
    {
        struct sxgui_scroll_metrics metrics;
        sxgui_completion_metrics(ctx, matches, &metrics);
        sxgui_paint_scroll_metrics(painter, &metrics, 1);
        inner.width -= SXGUI_SCROLLBAR_THICKNESS;
    }
    if (!sx_painter_push_clip(painter, inner))
    {
        return;
    }
    rank = 0;
    for (at = 0; at < ctx->completion_count && rank < ctx->completion_scroll + rows; ++at)
    {
        int row_y;
        uint32_t text_colour = SXGUI_COLOR_TEXT;

        if (!sxgui_completion_matches(ctx, widget, at))
        {
            continue;
        }
        if (rank++ < ctx->completion_scroll)
        {
            continue;
        }
        row_y = inner.y + (rank - 1 - ctx->completion_scroll) * row_height;
        if (at == ctx->completion_hot)
        {
            sx_painter_fill_rect(painter, sx_rect_make(inner.x, row_y, inner.width, row_height), SXGUI_COLOR_SELECT);
            text_colour = SXGUI_COLOR_SELECT_TEXT;
        }
        sx_painter_draw_text(painter, inner.x + SXGUI_TEXT_PAD, row_y + 2, ctx->completion_items[at], text_colour);
    }
    sx_painter_pop_clip(painter);
}

int sxgui_completion_open(struct sxgui_context *ctx, int widget_index, int start, const char *const *items, int count)
{
    if (ctx == 0 || items == 0 || count <= 0 || ctx->widgets == 0 || widget_index < 0 ||
        widget_index >= ctx->widget_count)
    {
        return 0;
    }
    ctx->completion_owner = widget_index;
    ctx->completion_start = start;
    ctx->completion_items = items;
    ctx->completion_count = count;
    ctx->completion_hot = -1;
    ctx->completion_scroll = 0;
    return sxgui_completion_update(ctx);
}

void sxgui_completion_close(struct sxgui_context *ctx)
{
    if (ctx == 0)
    {
        return;
    }
    ctx->completion_owner = -1;
    ctx->completion_items = 0;
    ctx->completion_count = 0;
    ctx->completion_hot = -1;
}

int sxgui_completion_active(const struct sxgui_context *ctx)
{
    return ctx != 0 && ctx->completion_owner >= 0;
}

int sxgui_completion_selected(const struct sxgui_context *ctx)
{
    return sxgui_completion_active(ctx) ? ctx->completion_hot : -1;
}

#define SXGUI_TEXTEDIT_MAX_SPANS 64
#define SXGUI_COLOR_BREAKPOINT   SXCHROME_RGB(192, 0, 0)
#define SXGUI_COLOR_CURRENT      SXCHROME_RGB(255, 255, 0)
#define SXGUI_COLOR_CURRENT_LINE SXCHROME_RGB(255, 255, 160)

/* The gutter of one visible line: its marks, then its number right-aligned. */
static void sxgui_paint_textedit_gutter_row(
    struct sx_painter *painter, const struct sxgui_widget *widget,
    struct sx_rect gutter, int row_y, int line, unsigned marks)
{
    int row_height = sxgui_row_height();

    if (widget->edit_marks != 0)
    {
        int cx = gutter.x + SXGUI_GUTTER_MARK_WIDTH / 2;
        int cy = row_y + row_height / 2;
        if ((marks & SXGUI_TEXTEDIT_MARK_BREAKPOINT) != 0)
        {
            sx_painter_fill_ellipse(painter, sx_rect_make(cx - 5, cy - 5, 10, 10), SXGUI_COLOR_BREAKPOINT);
        }
        if ((marks & SXGUI_TEXTEDIT_MARK_CURRENT) != 0)
        {
            struct sx_point arrow[7] = {
                {cx - 5, cy - 2}, {cx, cy - 2}, {cx, cy - 5}, {cx + 5, cy},
                {cx, cy + 5}, {cx, cy + 2}, {cx - 5, cy + 2}};
            sx_painter_fill_polygon(painter, arrow, 7, SXGUI_COLOR_CURRENT);
            sx_painter_draw_polyline(painter, arrow, 7, 1, SXGUI_COLOR_TEXT);
        }
    }
    if ((widget->edit_flags & SXGUI_TEXTEDIT_LINE_NUMBERS) != 0)
    {
        char number[12];
        int value = line + 1;
        int at = (int)sizeof(number) - 1;
        number[at] = '\0';
        do
        {
            number[--at] = (char)('0' + value % 10);
            value /= 10;
        } while (value > 0 && at > 0);
        sx_painter_draw_text(
            painter,
            gutter.x + gutter.width - SXGUI_TEXT_PAD - gfx_text_width(number + at),
            row_y + 2, number + at, SXGUI_COLOR_SHADOW);
    }
}

static void sxgui_paint_textedit(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_textedit_text_area(widget);
    struct sx_rect gutter = sxgui_textedit_inner(widget);
    int row_height = sxgui_row_height();
    int line_count = sxgui_textedit_line_count(widget->edit_buffer);
    int caret_line = sxgui_textedit_caret_line(widget->edit_buffer, widget->caret);
    int line;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FIELD);
    sxgui_draw_sunken(painter, widget->rect);

    gutter.width = inner.x - gutter.x;
    if (gutter.width > 0 && sx_painter_push_clip(painter, gutter))
    {
        sx_painter_fill_rect(painter, gutter, SXGUI_COLOR_FACE);
        sx_painter_vline(painter, gutter.x + gutter.width - 1, gutter.y, gutter.height, SXGUI_COLOR_SHADOW);
        for (line = widget->value; line < line_count; ++line)
        {
            int row_y = gutter.y + (line - widget->value) * row_height;
            if (row_y >= gutter.y + gutter.height)
            {
                break;
            }
            sxgui_paint_textedit_gutter_row(painter, widget, gutter, row_y, line,
                widget->edit_marks != 0 ? widget->edit_marks(line, widget->edit_user) : 0u);
        }
        sx_painter_pop_clip(painter);
    }

    if (!sx_painter_push_clip(painter, inner))
    {
        return;
    }
    for (line = widget->value; line < line_count; ++line)
    {
        int row_y = inner.y + (line - widget->value) * row_height;
        int start;
        int length;
        char text[256];
        int copy;

        if (row_y >= inner.y + inner.height)
        {
            break;
        }
        start = sxgui_textedit_line_start(widget->edit_buffer, line);
        length = sxgui_textedit_line_length(widget->edit_buffer, start);
        copy = length < (int)sizeof(text) - 1 ? length : (int)sizeof(text) - 1;
        memcpy(text, widget->edit_buffer + start, (size_t)copy);
        text[copy] = 0;

        if (widget->edit_marks != 0 &&
            (widget->edit_marks(line, widget->edit_user) & SXGUI_TEXTEDIT_MARK_CURRENT) != 0)
        {
            sx_painter_fill_rect(painter, sx_rect_make(inner.x, row_y, inner.width, row_height),
                SXGUI_COLOR_CURRENT_LINE);
        }
        if (copy > 0 && widget->edit_colorize == 0)
        {
            sx_painter_draw_text(painter, inner.x + SXGUI_TEXT_PAD - widget->scroll, row_y + 2, text, SXGUI_COLOR_TEXT);
        }
        else if (copy > 0)
        {
            /* Colour by span. Glyphs are blended, so a run drawn again over
             * the line would leave the first colour at its edges: the line is
             * drawn in pieces instead, each where the whole line puts it, so
             * the spacing is the same as without colour. */
            struct sxgui_text_span spans[SXGUI_TEXTEDIT_MAX_SPANS];
            int span_count = widget->edit_colorize(
                widget->edit_buffer + start, length, line, spans, SXGUI_TEXTEDIT_MAX_SPANS, widget->edit_user);
            int at = 0;
            int span;

            if (span_count < 0)
            {
                span_count = 0;
            }
            if (span_count > SXGUI_TEXTEDIT_MAX_SPANS)
            {
                span_count = SXGUI_TEXTEDIT_MAX_SPANS;
            }
            for (span = 0; span <= span_count && at < copy; ++span)
            {
                /* The gap before the span in the default colour, then the
                 * span; past the last span, the rest of the line. */
                int from = span < span_count ? spans[span].start : copy;
                int to = span < span_count ? spans[span].start + spans[span].length : copy;
                int piece;

                if (from < at)
                {
                    from = at;
                }
                if (from > copy)
                {
                    from = copy;
                }
                if (to > copy)
                {
                    to = copy;
                }
                for (piece = 0; piece < 2; ++piece)
                {
                    int piece_from = piece == 0 ? at : from;
                    int piece_to = piece == 0 ? from : to;
                    char run[256];

                    if (piece_to <= piece_from)
                    {
                        continue;
                    }
                    memcpy(run, text + piece_from, (size_t)(piece_to - piece_from));
                    run[piece_to - piece_from] = '\0';
                    sx_painter_draw_text(painter,
                        inner.x + SXGUI_TEXT_PAD - widget->scroll + sxgui_text_prefix_width(text, piece_from),
                        row_y + 2, run, piece == 0 ? SXGUI_COLOR_TEXT : spans[span].color);
                }
                if (to > at)
                {
                    at = to;
                }
            }
        }
        /* Highlight: the intersection of the selection with this line. The box
         * is painted and only that span is REDRAWN in the inverted colour,
         * instead of drawing the line in three pieces -- that way the text
         * outside keeps the kerning it would have without a selection. */
        if (sxgui_sel_active(widget))
        {
            int sel_from = sxgui_sel_start(widget);
            int sel_to = sxgui_sel_end(widget);
            int from = sel_from > start ? sel_from - start : 0;
            int to = sel_to < start + length ? sel_to - start : length;

            if (sel_from <= start + length && sel_to >= start && to > from)
            {
                int x_from;
                int x_to;
                char run[256];
                int run_length;

                if (from > copy)
                {
                    from = copy;
                }
                if (to > copy)
                {
                    to = copy;
                }
                x_from = inner.x + SXGUI_TEXT_PAD - widget->scroll + sxgui_text_prefix_width(text, from);
                x_to = inner.x + SXGUI_TEXT_PAD - widget->scroll + sxgui_text_prefix_width(text, to);
                sx_painter_fill_rect(
                    painter,
                    sx_rect_make(x_from, row_y + 1, x_to - x_from, row_height - 1),
                    SXGUI_COLOR_SELECT);

                run_length = to - from;
                if (run_length > 0)
                {
                    memcpy(run, text + from, (size_t)run_length);
                    run[run_length] = '\0';
                    sx_painter_draw_text(painter, x_from, row_y + 2, run, SXGUI_COLOR_SELECT_TEXT);
                }
            }
        }
        if (widget->focused && line == caret_line)
        {
            int caret_x = inner.x + SXGUI_TEXT_PAD - widget->scroll +
                sxgui_text_prefix_width(text, widget->caret - start <= copy ? widget->caret - start : copy);
            sx_painter_vline(painter, caret_x, row_y + 2, gfx_text_height(), SXGUI_COLOR_TEXT);
        }
    }
    sx_painter_pop_clip(painter);

    if (sxgui_textedit_has_scrollbar(widget))
    {
        struct sxgui_scroll_metrics metrics;
        sxgui_textedit_metrics(widget, &metrics);
        sxgui_paint_scroll_metrics(painter, &metrics, sxgui_widget_enabled(widget));
    }
}

/* ---- tabs -----------------------------------------------------------------
 *
 * The row is as tall as the menu bar -- one line of text with space above and
 * below -- and the active tab sticks out SXGUI_TAB_LIFT on every side but the
 * bottom, where it flows into the page.
 */

#define SXGUI_TAB_PAD 10   /* space on each side of the label */
#define SXGUI_TAB_LIFT 2   /* how far the active tab sticks out */

int sxgui_tabs_height(void)
{
    return gfx_text_height() + 8;
}

/* Width of a tab: the label plus its padding. Each one is as wide as it needs,
 * as in the original -- fixed-width tabs would force cutting the names. */
static int sxgui_tab_width(const struct sxgui_widget *widget, int index)
{
    const char *label = (widget->items != 0 && index < widget->item_count) ? widget->items[index] : "";
    return gfx_text_width(label != 0 ? label : "") + SXGUI_TAB_PAD * 2;
}

/* Rect of a tab, with the active tab's growth already applied. Tabs TOUCH:
 * one's right edge is the next one's left edge, which is how they look in the
 * original -- separating them turns them back into a row of buttons. */
static struct sx_rect sxgui_tab_rect(const struct sxgui_widget *widget, int index)
{
    int strip = sxgui_tabs_height();
    int x = widget->rect.x + SXGUI_TAB_LIFT;
    int i;

    for (i = 0; i < widget->item_count; ++i)
    {
        int width = sxgui_tab_width(widget, i);

        if (i == index)
        {
            if (i == widget->value)
            {
                return sx_rect_make(
                    x - SXGUI_TAB_LIFT,
                    widget->rect.y,
                    width + SXGUI_TAB_LIFT * 2,
                    strip + SXGUI_TAB_LIFT);
            }
            return sx_rect_make(x, widget->rect.y + SXGUI_TAB_LIFT, width, strip - SXGUI_TAB_LIFT);
        }
        x += width;
    }
    return sx_rect_make(0, 0, 0, 0);
}

/* Tab under the point, or -1. */
static int sxgui_tab_at(const struct sxgui_widget *widget, int x, int y)
{
    int index;

    for (index = 0; index < widget->item_count; ++index)
    {
        if (sx_rect_contains_point(sxgui_tab_rect(widget, index), x, y))
        {
            return index;
        }
    }
    return -1;
}

static struct sx_rect sxgui_tabs_page_frame(const struct sxgui_widget *widget)
{
    int strip = sxgui_tabs_height();

    return sx_rect_make(
        widget->rect.x,
        widget->rect.y + strip,
        widget->rect.width,
        widget->rect.height - strip);
}

int sxgui_tabs_preferred_width(const char *const *labels, int label_count)
{
    /* The LIFT at each end: the active tab sticks out on both sides, and
     * without that space the first and last would touch the edge. */
    int width = SXGUI_TAB_LIFT * 2;
    int index;

    for (index = 0; index < label_count; ++index)
    {
        const char *label = (labels != 0 && labels[index] != 0) ? labels[index] : "";
        width += gfx_text_width(label) + SXGUI_TAB_PAD * 2;
    }
    return width;
}

struct sx_rect sxgui_tabs_page(const struct sxgui_widget *widget)
{
    if (widget == 0 || widget->kind != SXGUI_TABS)
    {
        return sx_rect_make(0, 0, 0, 0);
    }
    return sxgui_inset(sxgui_tabs_page_frame(widget), SXGUI_BORDER_RAISED);
}

/* The usual two rings but WITHOUT the bottom side, and with the top corners
 * cut by a pixel: that is what makes it a tab rather than a box. The active
 * tab is drawn after the page precisely so its fill erases the page's border
 * and the two stay open into each other. */
static void sxgui_paint_one_tab(struct sx_painter *painter, const struct sxgui_widget *widget, int index)
{
    struct sx_rect rect = sxgui_tab_rect(widget, index);
    const char *label = (widget->items != 0) ? widget->items[index] : 0;
    int selected = (index == widget->value);
    int right = rect.x + rect.width - 1;
    int enabled = sxgui_widget_enabled(widget);
    int box_height = selected ? sxgui_tabs_height() : rect.height;
    int text_x;
    int text_y;

    if (rect.width <= 0 || rect.height <= 0)
    {
        return;
    }

    sx_painter_fill_rect(painter, rect, SXGUI_COLOR_FACE);

    sx_painter_hline(painter, rect.x + 1, rect.y, rect.width - 3, SXGUI_COLOR_BEVEL);
    sx_painter_hline(painter, rect.x + 2, rect.y + 1, rect.width - 5, SXGUI_COLOR_LIGHT);
    sx_painter_vline(painter, rect.x, rect.y + 1, rect.height - 1, SXGUI_COLOR_BEVEL);
    sx_painter_vline(painter, rect.x + 1, rect.y + 2, rect.height - 2, SXGUI_COLOR_LIGHT);
    sx_painter_vline(painter, right - 1, rect.y + 2, rect.height - 2, SXGUI_COLOR_SHADOW);
    sx_painter_vline(painter, right, rect.y + 1, rect.height - 1, SXGUI_COLOR_DARK);

    if (label != 0)
    {
        text_x = rect.x + (rect.width - gfx_text_width(label)) / 2;
        text_y = rect.y + (box_height - gfx_text_height()) / 2;
        sxgui_draw_control_text(painter, text_x, text_y, label, enabled);
        if (widget->focused && selected)
        {
            sxgui_draw_focus_rect(
                painter,
                sx_rect_make(text_x - 3, text_y - 2, gfx_text_width(label) + 6, gfx_text_height() + 4));
        }
    }
}

static void sxgui_paint_tabs(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect page = sxgui_tabs_page_frame(widget);
    int index;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FACE);
    if (page.height > 0)
    {
        sx_painter_fill_rect(painter, page, SXGUI_COLOR_FACE);
        sxgui_draw_raised(painter, page);
    }

    /* The inactive ones first: the active one goes last because it overlaps
     * the page's border and the sides of its neighbours. */
    for (index = 0; index < widget->item_count; ++index)
    {
        if (index != widget->value)
        {
            sxgui_paint_one_tab(painter, widget, index);
        }
    }
    if (widget->value >= 0 && widget->value < widget->item_count)
    {
        sxgui_paint_one_tab(painter, widget, widget->value);
    }
}

/* ---- property grid ---------------------------------------------------------
 *
 * Rows of name and value. A text value is edited in place by lending the
 * row's buffer to the single-line field's keys (edit_buffer, caret, scroll),
 * so the grid has no editor of its own. The old text is kept in one buffer
 * for Esc: only the focused grid edits, and there is one focus.
 */

#define SXGUI_PROPGRID_SAVED 256

static char g_sxgui_prop_saved[SXGUI_PROPGRID_SAVED];
static const struct sxgui_widget *g_sxgui_prop_saved_owner;

static int sxgui_textfield_key(struct sxgui_widget *widget, const struct savanxp_input_event *event);
static void sxgui_propgrid_reveal_caret(struct sxgui_widget *widget);

static struct sx_rect sxgui_propgrid_inner(const struct sxgui_widget *widget)
{
    return sxgui_inset(widget->rect, SXGUI_BORDER_SUNKEN);
}

static int sxgui_propgrid_name_width(const struct sxgui_widget *widget)
{
    return sxgui_propgrid_inner(widget).width * 2 / 5;
}

static int sxgui_propgrid_visible_rows(const struct sxgui_widget *widget)
{
    int rows = sxgui_propgrid_inner(widget).height / sxgui_row_height();
    return rows > 0 ? rows : 1;
}

static void sxgui_propgrid_reveal(struct sxgui_widget *widget)
{
    int visible = sxgui_propgrid_visible_rows(widget);
    if (widget->value < widget->prop_first)
    {
        widget->prop_first = widget->value;
    }
    if (widget->value >= widget->prop_first + visible)
    {
        widget->prop_first = widget->value - visible + 1;
    }
    if (widget->prop_first < 0)
    {
        widget->prop_first = 0;
    }
}

static struct sxgui_property *sxgui_propgrid_selected(struct sxgui_widget *widget)
{
    if (widget->properties == 0 || widget->value < 0 || widget->value >= widget->property_count)
    {
        return 0;
    }
    return &widget->properties[widget->value];
}

/* "&HRRGGBB" or "&HRRGGBB&" (more digits keep the low six) -> 0xRRGGBB. */
static int sxgui_propgrid_parse_color(const char *text, uint32_t *color)
{
    uint32_t value = 0;
    int digits = 0;

    if (text == 0 || text[0] != '&' || (text[1] != 'H' && text[1] != 'h'))
    {
        return 0;
    }
    for (text += 2; *text != '\0' && *text != '&'; ++text)
    {
        int digit;
        if (*text >= '0' && *text <= '9') digit = *text - '0';
        else if (*text >= 'a' && *text <= 'f') digit = *text - 'a' + 10;
        else if (*text >= 'A' && *text <= 'F') digit = *text - 'A' + 10;
        else return 0;
        value = (value << 4) | (uint32_t)digit;
        ++digits;
    }
    if (digits == 0 || digits > 8 || (*text == '&' && text[1] != '\0'))
    {
        return 0;
    }
    *color = value & 0xFFFFFFu;
    return 1;
}

static void sxgui_propgrid_begin_edit(struct sxgui_widget *widget, int clear)
{
    struct sxgui_property *property = sxgui_propgrid_selected(widget);
    int length;

    if (property == 0 || property->value == 0 || property->capacity <= 0 ||
        (property->kind != SXGUI_PROPERTY_TEXT && property->kind != SXGUI_PROPERTY_COLOR))
    {
        return;
    }
    length = (int)strlen(property->value);
    g_sxgui_prop_saved_owner = length < SXGUI_PROPGRID_SAVED ? widget : 0;
    if (g_sxgui_prop_saved_owner != 0)
    {
        memcpy(g_sxgui_prop_saved, property->value, (size_t)length + 1);
    }
    if (clear)
    {
        property->value[0] = '\0';
    }
    widget->prop_editing = 1;
    widget->edit_buffer = property->value;
    widget->edit_capacity = property->capacity;
    widget->caret = (int)strlen(property->value);
    widget->sel_anchor = -1;
    widget->scroll = 0;
    sxgui_propgrid_reveal_caret(widget);
}

/* Ends an edit: keep fires CHANGE when the text differs; otherwise the old
 * text goes back. */
static int sxgui_propgrid_end_edit(struct sxgui_widget *widget, int keep)
{
    struct sxgui_property *property = sxgui_propgrid_selected(widget);
    int had_saved = g_sxgui_prop_saved_owner == widget;
    int changed;

    if (!widget->prop_editing)
    {
        return 0;
    }
    widget->prop_editing = 0;
    widget->edit_buffer = 0;
    widget->edit_capacity = 0;
    g_sxgui_prop_saved_owner = 0;
    if (property == 0)
    {
        return 1;
    }
    changed = !had_saved || strcmp(g_sxgui_prop_saved, property->value) != 0;
    if (!keep)
    {
        if (had_saved)
        {
            memcpy(property->value, g_sxgui_prop_saved, strlen(g_sxgui_prop_saved) + 1);
        }
        return 1;
    }
    if (changed)
    {
        sxgui_fire(widget, SXGUI_ACTION_CHANGE);
    }
    return 1;
}

/* The field's keys scroll for the field's width; the value's cell is
 * narrower, so the grid puts the caret back in view itself. */
static void sxgui_propgrid_reveal_caret(struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_propgrid_inner(widget);
    struct sxgui_property *property = sxgui_propgrid_selected(widget);
    int width = inner.width - sxgui_propgrid_name_width(widget) - 1 - 2 * SXGUI_TEXT_PAD;
    int caret_x;
    uint32_t color;

    if (property == 0 || widget->edit_buffer == 0)
    {
        return;
    }
    if (property->kind == SXGUI_PROPERTY_COLOR && sxgui_propgrid_parse_color(widget->edit_buffer, &color))
    {
        width -= sxgui_row_height() + 2 + SXGUI_TEXT_PAD;
    }
    if (width < 1)
    {
        width = 1;
    }
    caret_x = sxgui_text_prefix_width(widget->edit_buffer, widget->caret);
    if (caret_x - widget->scroll > width - 1)
    {
        widget->scroll = caret_x - (width - 1);
    }
    if (caret_x < widget->scroll)
    {
        widget->scroll = caret_x;
    }
}

/* BOOL flips, LIST steps (back with direction -1), and both fire CHANGE. */
static int sxgui_propgrid_step(struct sxgui_widget *widget, int direction)
{
    struct sxgui_property *property = sxgui_propgrid_selected(widget);
    const char *next = 0;

    if (property == 0 || property->value == 0)
    {
        return 0;
    }
    if (property->kind == SXGUI_PROPERTY_BOOL)
    {
        next = strcmp(property->value, "True") == 0 ? "False" : "True";
    }
    else if (property->kind == SXGUI_PROPERTY_LIST && property->choice_count > 0 && property->choices != 0)
    {
        int index;
        int current = -1;
        for (index = 0; index < property->choice_count; ++index)
        {
            if (strcmp(property->choices[index], property->value) == 0)
            {
                current = index;
                break;
            }
        }
        if (current < 0)
        {
            current = direction > 0 ? property->choice_count - 1 : 0;
        }
        next = property->choices[(current + direction + property->choice_count) % property->choice_count];
    }
    if (next == 0 || (int)strlen(next) >= property->capacity)
    {
        return 0;
    }
    memcpy(property->value, next, strlen(next) + 1);
    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
    return 1;
}

/* The selected row's value acts: BOOL/LIST step, TEXT/COLOR start editing. */
static int sxgui_propgrid_act(struct sxgui_widget *widget, int direction)
{
    struct sxgui_property *property = sxgui_propgrid_selected(widget);
    if (property == 0)
    {
        return 0;
    }
    if (property->kind == SXGUI_PROPERTY_BOOL || property->kind == SXGUI_PROPERTY_LIST)
    {
        return sxgui_propgrid_step(widget, direction);
    }
    sxgui_propgrid_begin_edit(widget, 0);
    return widget->prop_editing;
}

static int sxgui_propgrid_select(struct sxgui_widget *widget, int row)
{
    if (widget->property_count <= 0)
    {
        return 0;
    }
    row = sxgui_clamp_int(row, 0, widget->property_count - 1);
    if (row == widget->value)
    {
        return 0;
    }
    (void)sxgui_propgrid_end_edit(widget, 1);
    widget->value = row;
    sxgui_propgrid_reveal(widget);
    return 1;
}

static int sxgui_propgrid_press(struct sxgui_widget *widget, const struct savanxp_gui_pointer_event *event)
{
    struct sx_rect inner = sxgui_propgrid_inner(widget);
    int row;

    if (event->y < inner.y || widget->property_count <= 0)
    {
        return 0;
    }
    row = widget->prop_first + (event->y - inner.y) / sxgui_row_height();
    if (row >= widget->property_count)
    {
        return sxgui_propgrid_end_edit(widget, 1);
    }
    if (row != widget->value)
    {
        return sxgui_propgrid_select(widget, row);
    }
    if (event->x < inner.x + sxgui_propgrid_name_width(widget) || widget->prop_editing)
    {
        return 0;
    }
    return sxgui_propgrid_act(widget, 1);
}

static int sxgui_propgrid_key(struct sxgui_widget *widget, const struct savanxp_input_event *event)
{
    int visible = sxgui_propgrid_visible_rows(widget);
    int shift = (event->modifiers & SAVANXP_KEY_MOD_SHIFT) != 0;

    if (widget->property_count <= 0)
    {
        return 0;
    }
    if (widget->value < 0 || widget->value >= widget->property_count)
    {
        widget->value = 0;
    }
    if (widget->prop_editing)
    {
        void (*on_action)(struct sxgui_widget *, void *) = widget->on_action;
        int handled;

        switch (event->key)
        {
        case SAVANXP_KEY_ENTER:
            return sxgui_propgrid_end_edit(widget, 1);
        case SAVANXP_KEY_ESC:
            return sxgui_propgrid_end_edit(widget, 0);
        case SAVANXP_KEY_UP:
        case SAVANXP_KEY_DOWN:
            (void)sxgui_propgrid_end_edit(widget, 1);
            return sxgui_propgrid_select(widget, widget->value + (event->key == SAVANXP_KEY_UP ? -1 : 1)) || 1;
        default:
            break;
        }
        /* The field's keys, without its CHANGE per keystroke: the grid
         * fires once, when the edit is kept. No selection inside the value
         * is drawn, so none is kept. */
        widget->on_action = 0;
        handled = sxgui_textfield_key(widget, event);
        widget->on_action = on_action;
        widget->sel_anchor = -1;
        sxgui_propgrid_reveal_caret(widget);
        return handled || sxgui_types_text(event);
    }
    switch (event->key)
    {
    case SAVANXP_KEY_UP:
        return sxgui_propgrid_select(widget, widget->value - 1);
    case SAVANXP_KEY_DOWN:
        return sxgui_propgrid_select(widget, widget->value + 1);
    case SAVANXP_KEY_PAGE_UP:
        return sxgui_propgrid_select(widget, widget->value - visible);
    case SAVANXP_KEY_PAGE_DOWN:
        return sxgui_propgrid_select(widget, widget->value + visible);
    case SAVANXP_KEY_HOME:
        return sxgui_propgrid_select(widget, 0);
    case SAVANXP_KEY_END:
        return sxgui_propgrid_select(widget, widget->property_count - 1);
    case SAVANXP_KEY_ENTER:
    case SAVANXP_KEY_F2:
        return sxgui_propgrid_act(widget, shift ? -1 : 1);
    default:
        break;
    }
    if (event->ascii == ' ')
    {
        struct sxgui_property *property = sxgui_propgrid_selected(widget);
        if (property != 0 && (property->kind == SXGUI_PROPERTY_BOOL || property->kind == SXGUI_PROPERTY_LIST))
        {
            return sxgui_propgrid_step(widget, shift ? -1 : 1);
        }
    }
    /* Typing on a text value starts an edit that replaces it, as in VB. */
    if (sxgui_types_text(event) &&
        (event->modifiers & SAVANXP_KEY_MOD_CTRL) == 0)
    {
        sxgui_propgrid_begin_edit(widget, 1);
        if (widget->prop_editing)
        {
            return sxgui_propgrid_key(widget, event);
        }
    }
    return 0;
}

static void sxgui_paint_propgrid(struct sx_painter *painter, const struct sxgui_widget *widget)
{
    struct sx_rect inner = sxgui_propgrid_inner(widget);
    int row_height = sxgui_row_height();
    int name_width = sxgui_propgrid_name_width(widget);
    int value_x = inner.x + name_width + 1;
    int row;

    sx_painter_fill_rect(painter, widget->rect, SXGUI_COLOR_FIELD);
    sxgui_draw_sunken(painter, widget->rect);
    if (!sx_painter_push_clip(painter, inner))
    {
        return;
    }
    for (row = widget->prop_first; row < widget->property_count; ++row)
    {
        const struct sxgui_property *property = &widget->properties[row];
        int row_y = inner.y + (row - widget->prop_first) * row_height;
        int selected = row == widget->value;
        int text_x = value_x + SXGUI_TEXT_PAD;
        char empty[1] = {0};
        char *value = property->value != 0 ? property->value : empty;
        uint32_t color;
        struct sx_rect value_rect;

        if (row_y >= inner.y + inner.height)
        {
            break;
        }
        value_rect = sx_rect_make(value_x, row_y, inner.x + inner.width - value_x, row_height - 1);
        if (selected)
        {
            sx_painter_fill_rect(painter, sx_rect_make(inner.x, row_y, name_width, row_height - 1),
                widget->focused ? SXGUI_COLOR_SELECT : SXGUI_COLOR_FACE);
        }
        if (sx_painter_push_clip(painter, sx_rect_make(inner.x, row_y, name_width - 1, row_height)))
        {
            sx_painter_draw_text(painter, inner.x + SXGUI_TEXT_PAD, row_y + 2,
                property->name != 0 ? property->name : "",
                selected && widget->focused ? SXGUI_COLOR_SELECT_TEXT : SXGUI_COLOR_TEXT);
            sx_painter_pop_clip(painter);
        }
        if (property->kind == SXGUI_PROPERTY_COLOR && sxgui_propgrid_parse_color(value, &color))
        {
            struct sx_rect swatch = sx_rect_make(text_x, row_y + 2, row_height + 2, row_height - 5);
            sx_painter_fill_rect(painter, swatch, color);
            sx_painter_draw_frame(painter, swatch, SXGUI_COLOR_TEXT);
            text_x += swatch.width + SXGUI_TEXT_PAD;
        }
        if (sx_painter_push_clip(painter, value_rect))
        {
            int scroll = selected && widget->prop_editing ? widget->scroll : 0;
            sx_painter_draw_text(painter, text_x - scroll, row_y + 2, value, SXGUI_COLOR_TEXT);
            if (selected && widget->prop_editing && widget->focused)
            {
                sx_painter_vline(painter,
                    text_x - scroll + sxgui_text_prefix_width(value, widget->caret),
                    row_y + 2, gfx_text_height(), SXGUI_COLOR_TEXT);
            }
            if (property->kind == SXGUI_PROPERTY_LIST)
            {
                /* the drop-down's arrow, though the list steps in place */
                int ax = value_rect.x + value_rect.width - 9;
                int ay = row_y + row_height / 2 - 1;
                sx_painter_hline(painter, ax, ay, 7, SXGUI_COLOR_TEXT);
                sx_painter_hline(painter, ax + 1, ay + 1, 5, SXGUI_COLOR_TEXT);
                sx_painter_hline(painter, ax + 2, ay + 2, 3, SXGUI_COLOR_TEXT);
                sx_painter_hline(painter, ax + 3, ay + 3, 1, SXGUI_COLOR_TEXT);
            }
            sx_painter_pop_clip(painter);
        }
        sx_painter_hline(painter, inner.x, row_y + row_height - 1, inner.width, SXGUI_COLOR_FACE);
    }
    sx_painter_vline(painter, inner.x + name_width, inner.y, inner.height, SXGUI_COLOR_FACE);
    sx_painter_pop_clip(painter);
}

static void sxgui_paint_one(struct sx_painter *painter, const struct sxgui_widget *widget, int combobox_open)
{
    switch (widget->kind)
    {
    case SXGUI_LABEL:
        sxgui_paint_label(painter, widget);
        break;
    case SXGUI_BUTTON:
        sxgui_paint_button(painter, widget);
        break;
    case SXGUI_CHECKBOX:
        sxgui_paint_checkbox(painter, widget);
        break;
    case SXGUI_LISTBOX:
        sxgui_paint_listbox(painter, widget);
        break;
    case SXGUI_PROPGRID:
        sxgui_paint_propgrid(painter, widget);
        break;
    case SXGUI_ICONVIEW:
        sxgui_paint_iconview(painter, widget);
        break;
    case SXGUI_TEXTFIELD:
        sxgui_paint_textfield(painter, widget);
        break;
    case SXGUI_SCROLLBAR:
        sxgui_paint_scrollbar(painter, widget);
        break;
    case SXGUI_GROUPBOX:
        sxgui_paint_groupbox(painter, widget);
        break;
    case SXGUI_PROGRESS:
        sxgui_paint_progress(painter, widget);
        break;
    case SXGUI_TRACKBAR:
        sxgui_paint_trackbar(painter, widget);
        break;
    case SXGUI_RADIO:
        sxgui_paint_radio(painter, widget);
        break;
    case SXGUI_COMBOBOX:
        sxgui_paint_combobox(painter, widget, combobox_open);
        break;
    case SXGUI_TEXTVIEW:
        sxgui_paint_textview(painter, widget);
        break;
    case SXGUI_TEXTEDIT:
        sxgui_paint_textedit(painter, widget);
        break;
    case SXGUI_TABS:
        sxgui_paint_tabs(painter, widget);
        break;
    default:
        break;
    }
}

#define SXGUI_DIALOG_BORDER 3

static int sxgui_dialog_title_height(void)
{
    return gfx_text_height() + 6;
}

static struct sx_point sxgui_dialog_client_origin(const struct sxgui_dialog *dialog)
{
    struct sx_point origin;
    /* In its own window the WM draws the frame and the title: the whole
     * surface is the usable area. */
    if (dialog->windowed)
    {
        origin.x = 0;
        origin.y = 0;
        return origin;
    }
    origin.x = dialog->rect.x + SXGUI_DIALOG_BORDER;
    origin.y = dialog->rect.y + SXGUI_DIALOG_BORDER + sxgui_dialog_title_height();
    return origin;
}

static void sxgui_paint_dialog(struct sxgui_context *ctx)
{
    struct sxgui_dialog *dialog = ctx->modal;
    struct sx_painter *painter = &ctx->painter;
    struct sx_point origin = sxgui_dialog_client_origin(dialog);
    int index;

    sx_painter_fill_rect(painter, dialog->rect, SXGUI_COLOR_FACE);
    if (!dialog->windowed)
    {
        int title_height = sxgui_dialog_title_height();
        struct sx_rect title = sx_rect_make(
            dialog->rect.x + SXGUI_DIALOG_BORDER,
            dialog->rect.y + SXGUI_DIALOG_BORDER,
            dialog->rect.width - SXGUI_DIALOG_BORDER * 2,
            title_height);

        sxgui_draw_raised(painter, dialog->rect);
        sx_painter_fill_rect(painter, title, SXGUI_COLOR_SELECT);
        if (dialog->title != 0)
        {
            sx_painter_draw_text(
                painter,
                title.x + SXGUI_TEXT_PAD,
                title.y + (title_height - gfx_text_height()) / 2,
                dialog->title,
                SXGUI_COLOR_SELECT_TEXT);
        }
    }

    /* The double border goes UNDER the button: the frame is drawn around its
     * rect and then the button on top, which is how the default one looked. */
    if (dialog->default_button > 0 && dialog->default_button < dialog->widget_count)
    {
        const struct sxgui_widget *target = &dialog->widgets[dialog->default_button];
        struct sx_rect outline = sx_rect_make(
            origin.x + target->rect.x - 1,
            origin.y + target->rect.y - 1,
            target->rect.width + 2,
            target->rect.height + 2);
        sx_painter_draw_frame(painter, outline, SXGUI_COLOR_TEXT);
    }

    for (index = 0; index < dialog->widget_count; ++index)
    {
        struct sxgui_widget shifted = dialog->widgets[index];

        if (!sxgui_widget_visible(&shifted))
        {
            continue;
        }
        shifted.rect = sx_rect_translate(shifted.rect, origin.x, origin.y);
        sxgui_paint_one(painter, &shifted, 0);
    }
}

void sxgui_paint_content(struct sxgui_context *ctx)
{
    int index;

    if (ctx == 0 || ctx->widgets == 0)
    {
        return;
    }

    sx_painter_fill(&ctx->painter, SXGUI_COLOR_WINDOW);

    for (index = 0; index < ctx->widget_count; ++index)
    {
        struct sxgui_widget *widget = &ctx->widgets[index];
        if (!sxgui_widget_visible(widget))
        {
            continue;
        }
        sxgui_paint_one(&ctx->painter, widget, ctx->popup_owner == index);
    }
}

void sxgui_paint_widgets(struct sx_painter *painter, const struct sxgui_widget *widgets, int count)
{
    int index;

    if (painter == 0 || widgets == 0)
    {
        return;
    }
    for (index = 0; index < count; ++index)
    {
        if (sxgui_widget_visible(&widgets[index]))
        {
            sxgui_paint_one(painter, &widgets[index], 0);
        }
    }
}

/* The centre of handle `grab` of `rect`. */
static struct sx_point sxgui_grab_centre(struct sx_rect rect, int grab)
{
    struct sx_point point;
    int left = rect.x;
    int middle_x = rect.x + rect.width / 2;
    int right = rect.x + rect.width - 1;
    int top = rect.y;
    int middle_y = rect.y + rect.height / 2;
    int bottom = rect.y + rect.height - 1;

    point.x = grab == SXGUI_GRAB_N || grab == SXGUI_GRAB_S ? middle_x
        : grab == SXGUI_GRAB_NE || grab == SXGUI_GRAB_E || grab == SXGUI_GRAB_SE ? right : left;
    point.y = grab == SXGUI_GRAB_E || grab == SXGUI_GRAB_W ? middle_y
        : grab == SXGUI_GRAB_SE || grab == SXGUI_GRAB_S || grab == SXGUI_GRAB_SW ? bottom : top;
    return point;
}

void sxgui_paint_grab_handles(struct sx_painter *painter, struct sx_rect rect)
{
    int grab;

    for (grab = SXGUI_GRAB_N; grab <= SXGUI_GRAB_NW; ++grab)
    {
        struct sx_point centre = sxgui_grab_centre(rect, grab);
        struct sx_rect handle = sx_rect_make(centre.x - SXGUI_GRAB_SIZE / 2, centre.y - SXGUI_GRAB_SIZE / 2,
            SXGUI_GRAB_SIZE, SXGUI_GRAB_SIZE);
        sx_painter_fill_rect(painter, handle, SXGUI_COLOR_TEXT);
    }
}

int sxgui_grab_at(struct sx_rect rect, int x, int y)
{
    int grab;

    /* The corners first: on a small rectangle they overlap the middles. */
    static const int order[8] = {SXGUI_GRAB_NW, SXGUI_GRAB_NE, SXGUI_GRAB_SE, SXGUI_GRAB_SW,
                                 SXGUI_GRAB_N, SXGUI_GRAB_E, SXGUI_GRAB_S, SXGUI_GRAB_W};
    for (grab = 0; grab < 8; ++grab)
    {
        struct sx_point centre = sxgui_grab_centre(rect, order[grab]);
        int reach = SXGUI_GRAB_SIZE / 2 + 1;
        if (x >= centre.x - reach && x <= centre.x + reach && y >= centre.y - reach && y <= centre.y + reach)
        {
            return order[grab];
        }
    }
    return SXGUI_GRAB_NONE;
}

struct sx_rect sxgui_grab_resize(struct sx_rect rect, int grab, int dx, int dy, int min_size)
{
    int left = rect.x;
    int top = rect.y;
    int right = rect.x + rect.width;
    int bottom = rect.y + rect.height;

    if (grab == SXGUI_GRAB_NW || grab == SXGUI_GRAB_W || grab == SXGUI_GRAB_SW)
    {
        left = left + dx > right - min_size ? right - min_size : left + dx;
    }
    if (grab == SXGUI_GRAB_NE || grab == SXGUI_GRAB_E || grab == SXGUI_GRAB_SE)
    {
        right = right + dx < left + min_size ? left + min_size : right + dx;
    }
    if (grab == SXGUI_GRAB_NW || grab == SXGUI_GRAB_N || grab == SXGUI_GRAB_NE)
    {
        top = top + dy > bottom - min_size ? bottom - min_size : top + dy;
    }
    if (grab == SXGUI_GRAB_SW || grab == SXGUI_GRAB_S || grab == SXGUI_GRAB_SE)
    {
        bottom = bottom + dy < top + min_size ? top + min_size : bottom + dy;
    }
    return sx_rect_make(left, top, right - left, bottom - top);
}

void sxgui_paint_snap_grid(struct sx_painter *painter, struct sx_rect area, int step)
{
    int x;
    int y;

    if (painter == 0 || step <= 0)
    {
        return;
    }
    for (y = area.y; y < area.y + area.height; y += step)
    {
        for (x = area.x; x < area.x + area.width; x += step)
        {
            sx_painter_set_pixel(painter, x, y, SXGUI_COLOR_TEXT);
        }
    }
}

int sxgui_snap(int value, int step)
{
    if (step <= 0)
    {
        return value;
    }
    return value >= 0 ? (value + step / 2) / step * step : -((-value + step / 2) / step * step);
}

void sxgui_paint_overlay(struct sxgui_context *ctx)
{
    if (ctx == 0 || ctx->widgets == 0)
    {
        return;
    }

    /* overlay pass: chrome and popups paint above every widget */
    if (ctx->menubar != 0)
    {
        sxgui_paint_menubar(ctx);
    }
    if (ctx->popup_owner >= 0 && ctx->popup_owner < ctx->widget_count)
    {
        sxgui_paint_combobox_popup(ctx);
    }
    if (ctx->completion_owner >= 0)
    {
        sxgui_paint_completion(ctx);
    }
    if (ctx->menubar != 0 && ctx->menubar->open_menu >= 0 &&
        ctx->menubar->open_menu < ctx->menubar->menu_count)
    {
        sxgui_paint_menu_popup(ctx);
    }
    if (ctx->modal != 0 && !ctx->modal->windowed)
    {
        sxgui_paint_dialog(ctx);
    }
    if (ctx->context_menu != 0 && !ctx->context_menu_windowed)
    {
        sxgui_popup_menu_paint(&ctx->painter, ctx->context_menu_rect, ctx->context_menu, ctx->context_menu_hot);
    }
}

void sxgui_paint_dialog_window(struct sxgui_context *ctx, uint32_t *pixels, const struct savanxp_fb_info *info)
{
    struct sx_bitmap saved_target;
    struct sx_painter saved_painter;

    if (ctx == 0 || ctx->modal == 0 || !ctx->modal->windowed || pixels == 0 || info == 0)
    {
        return;
    }
    /* Widgets paint with the context's painter: it is pointed at the dialog's
     * surface for a moment instead of duplicating the paint path. */
    saved_target = ctx->target;
    saved_painter = ctx->painter;
    sx_bitmap_wrap(&ctx->target, pixels, info, SX_PIXEL_FORMAT_BGRX8888);
    sx_painter_init(&ctx->painter, &ctx->target);
    ctx->modal->rect = sx_rect_make(0, 0, (int)info->width, (int)info->height);
    sxgui_paint_dialog(ctx);
    /* The saved painter points at &ctx->target, which is again the app's
     * bitmap in its usual place. */
    ctx->target = saved_target;
    ctx->painter = saved_painter;
}

int sxgui_dialog_windowed(const struct sxgui_context *ctx)
{
    return ctx != 0 && ctx->modal != 0 && ctx->modal->windowed;
}

void sxgui_paint(struct sxgui_context *ctx)
{
    sxgui_paint_content(ctx);
    sxgui_paint_overlay(ctx);
}

void sxgui_dialog_begin(struct sxgui_context *ctx, struct sxgui_dialog *dialog, int width, int height)
{
    int total_width;
    int total_height;
    int x;
    int y;

    if (ctx == 0 || dialog == 0)
    {
        return;
    }
    /* A dialog over another replaces the first, as always; what is new is that
     * the first may have a window, and that has to be closed. */
    if (ctx->modal != 0)
    {
        sxgui_dialog_end(ctx, 0);
    }
    dialog->windowed = 0;
    if (ctx->dialog_host != 0 && ctx->dialog_host->open != 0 &&
        ctx->dialog_host->open(ctx->dialog_host, dialog, width, height) == 0)
    {
        dialog->windowed = 1;
        dialog->rect = sx_rect_make(0, 0, width, height);
    }
    else
    {
        total_width = width + SXGUI_DIALOG_BORDER * 2;
        total_height = height + SXGUI_DIALOG_BORDER * 2 + sxgui_dialog_title_height();
        x = ((int)ctx->target.info.width - total_width) / 2;
        y = ((int)ctx->target.info.height - total_height) / 2;
        if (x < 0)
        {
            x = 0;
        }
        if (y < 0)
        {
            y = 0;
        }
        dialog->rect = sx_rect_make(x, y, total_width, total_height);
    }
    dialog->result = 0;
    dialog->saved_focus = ctx->focus_index;
    ctx->modal = dialog;
    /* While a modal is up, focus_index indexes the dialog's array: keyboard
     * dispatch swaps ctx->widgets for dialog->widgets. */
    ctx->focus_index = -1;
    if (dialog->initial_focus > 0 && dialog->initial_focus < dialog->widget_count)
    {
        int focus;
        for (focus = 0; focus < dialog->widget_count; ++focus)
        {
            dialog->widgets[focus].focused = (focus == dialog->initial_focus) ? 1 : 0;
        }
        ctx->focus_index = dialog->initial_focus;
    }
    ctx->capture_index = -1;
    sxgui_popup_close(ctx);
    sxgui_completion_close(ctx);
    if (ctx->menubar != 0)
    {
        ctx->menubar->open_menu = -1;
    }
}

void sxgui_dialog_end(struct sxgui_context *ctx, int result)
{
    struct sxgui_dialog *dialog;
    int index;

    if (ctx == 0 || ctx->modal == 0)
    {
        return;
    }
    dialog = ctx->modal;
    dialog->result = result;
    for (index = 0; index < dialog->widget_count; ++index)
    {
        dialog->widgets[index].focused = 0;
    }
    ctx->modal = 0;
    ctx->capture_index = -1;
    ctx->focus_index = dialog->saved_focus;
    if (dialog->windowed)
    {
        dialog->windowed = 0;
        if (ctx->dialog_host != 0 && ctx->dialog_host->close != 0)
        {
            ctx->dialog_host->close(ctx->dialog_host, dialog);
        }
    }
}

int sxgui_dialog_active(const struct sxgui_context *ctx)
{
    return ctx != 0 && ctx->modal != 0;
}

/* ---- input dispatch ----------------------------------------------------- */

static int sxgui_hit(const struct sxgui_widget *widget, int x, int y)
{
    if (widget->kind == SXGUI_TABS)
    {
        /* The rect includes the page, but inside it the content rules: if the
         * control counted as hit, a click on the page would steal the focus
         * from whatever the app put there. Only the row responds. */
        return sx_rect_contains_point(
            sx_rect_make(widget->rect.x, widget->rect.y, widget->rect.width, sxgui_tabs_height()), x, y);
    }
    return sx_rect_contains_point(widget->rect, x, y);
}

static void sxgui_set_focus(struct sxgui_context *ctx, int new_index)
{
    int index;
    if (ctx->focus_index == new_index)
    {
        return;
    }
    for (index = 0; index < ctx->widget_count; ++index)
    {
        ctx->widgets[index].focused = (index == new_index) ? 1 : 0;
    }
    ctx->focus_index = new_index;
}

static void sxgui_fire(struct sxgui_widget *widget, int action)
{
    widget->action = action;
    if (widget->on_action != 0)
    {
        widget->on_action(widget, widget->user);
    }
}

/* The header click being dispatched (sxgui_header_column). */
static const struct sxgui_widget *g_sxgui_header_widget;
static int g_sxgui_header_column = -1;

int sxgui_header_column(const struct sxgui_widget *widget)
{
    return widget != 0 && widget == g_sxgui_header_widget ? g_sxgui_header_column : -1;
}

int sxgui_listbox_row_at(const struct sxgui_widget *widget, int x, int y)
{
    struct sx_rect inner;
    int row;

    if (widget != 0 && widget->kind == SXGUI_ICONVIEW)
    {
        return sxgui_iconview_item_at(widget, x, y);
    }
    if (widget == 0 || widget->kind != SXGUI_LISTBOX)
    {
        return -1;
    }
    inner = sxgui_listbox_inner(widget);
    if (!sx_rect_contains_point(inner, x, y))
    {
        return -1;
    }
    row = widget->scroll + (y - inner.y) / sxgui_row_height();
    return row >= 0 && row < widget->item_count ? row : -1;
}

/* A press on the header of a listbox with columns. Returns 1 when it landed
 * there, whether or not the column is clickable, so the press never falls
 * through to the rows under it. */
static int sxgui_listbox_header_press(struct sxgui_widget *widget, const struct savanxp_gui_pointer_event *event)
{
    struct sx_rect header = sxgui_listbox_header_rect(widget);
    int cell_x = header.x;
    int column;

    if (header.height <= 0 || !sx_rect_contains_point(header, event->x, event->y))
    {
        return 0;
    }
    for (column = 0; column < widget->column_count; ++column)
    {
        const struct sxgui_column *spec = &widget->columns[column];
        if (event->x >= cell_x && event->x < cell_x + spec->width)
        {
            if ((spec->flags & SXGUI_COLUMN_CLICKABLE) != 0)
            {
                g_sxgui_header_widget = widget;
                g_sxgui_header_column = column;
                sxgui_fire(widget, SXGUI_ACTION_HEADER);
                g_sxgui_header_widget = 0;
                g_sxgui_header_column = -1;
            }
            break;
        }
        cell_x += spec->width;
    }
    return 1;
}

/* Check one radio and clear the rest of its group. Fires only on change. */
static int sxgui_radio_select(struct sxgui_context *ctx, int index)
{
    struct sxgui_widget *widget = &ctx->widgets[index];
    int other;

    if (widget->value)
    {
        return 0;
    }
    for (other = 0; other < ctx->widget_count; ++other)
    {
        if (other != index && ctx->widgets[other].kind == SXGUI_RADIO &&
            ctx->widgets[other].group == widget->group)
        {
            ctx->widgets[other].value = 0;
        }
    }
    widget->value = 1;
    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
    return 1;
}

/* Pointer moves routed to the captured widget while the button is held. */
static int sxgui_capture_motion(struct sxgui_context *ctx, struct sxgui_widget *widget, const struct savanxp_gui_pointer_event *event)
{
    if (widget->kind == SXGUI_TRACKBAR)
    {
        return sxgui_trackbar_set(widget, sxgui_trackbar_value_at(widget, event->x));
    }
    if (widget->kind == SXGUI_TEXTFIELD && widget->edit_buffer != 0)
    {
        int caret = sxgui_textfield_caret_from_point(widget, event->x);
        if (caret == widget->caret)
        {
            return 0;
        }
        widget->caret = caret;
        sxgui_textfield_scroll_to_caret(widget);
        return 1;
    }
    if (widget->kind == SXGUI_TEXTEDIT && widget->edit_buffer != 0 && ctx->capture_part == SXGUI_SCROLL_THUMB)
    {
        struct sxgui_scroll_metrics metrics;
        int value;

        sxgui_textedit_metrics(widget, &metrics);
        value = sxgui_scroll_value_from_drag(&metrics, event->x, event->y, ctx->capture_offset);
        if (value != widget->value)
        {
            widget->value = value;
            return 1;
        }
        return 0;
    }
    if (widget->kind == SXGUI_TEXTEDIT && widget->edit_buffer != 0)
    {
        /* Dragging moves the caret and leaves the anchor still: that IS
         * extending the selection, with no extra state. */
        int caret = sxgui_textedit_caret_from_point(widget, event->x, event->y);
        if (caret == widget->caret)
        {
            return 0;
        }
        widget->caret = caret;
        sxgui_textedit_reveal_caret(widget);
        return 1;
    }
    if (widget->kind == SXGUI_BUTTON)
    {
        int over = sxgui_hit(widget, event->x, event->y);
        if (over != widget->hover)
        {
            widget->hover = over;
            return 1;
        }
        return 0;
    }
    if (widget->kind == SXGUI_SCROLLBAR && ctx->capture_part == SXGUI_SCROLL_THUMB)
    {
        struct sxgui_scroll_metrics metrics;
        int value;

        sxgui_scroll_metrics_init(
            &metrics,
            widget->rect,
            (widget->flags & SXGUI_FLAG_HSCROLL) != 0,
            widget->range_min,
            widget->range_max,
            widget->page,
            widget->value);
        value = sxgui_scroll_value_from_drag(&metrics, event->x, event->y, ctx->capture_offset);
        if (value != widget->value)
        {
            widget->value = value;
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            return 1;
        }
        return 0;
    }
    if ((widget->kind == SXGUI_LISTBOX || widget->kind == SXGUI_TEXTVIEW || widget->kind == SXGUI_ICONVIEW) &&
        ctx->capture_part == SXGUI_SCROLL_THUMB)
    {
        struct sxgui_scroll_metrics metrics;
        int value;

        sxgui_listbox_metrics(widget, &metrics);
        value = sxgui_scroll_value_from_drag(&metrics, event->x, event->y, ctx->capture_offset);
        if (value != widget->scroll)
        {
            widget->scroll = value;
            return 1;
        }
        return 0;
    }
    return 0;
}

int sxgui_cursor_shape(const struct sxgui_context *ctx)
{
    return ctx != 0 ? ctx->cursor_shape : SAVANXP_CURSOR_ARROW;
}

/* ---- wheel ---------------------------------------------------------------
 *
 * One tick moves three rows, the Win9x convention. The target is the widget
 * UNDER THE POINTER, not the one with the focus: it is what the WM already
 * decided when routing the event to the client under the cursor, and what
 * anyone expects when resting the mouse over a list without clicking it
 * first. */
#define SXGUI_WHEEL_ROWS_PER_TICK 3

static int sxgui_wheel_scroll_widget(struct sxgui_widget *widget, int rows)
{
    if (widget->kind == SXGUI_ICONVIEW)
    {
        /* A grid row is several list rows tall: one per tick, not three. */
        int before = widget->scroll;

        widget->scroll = sxgui_clamp_int(
            widget->scroll + (rows > 0 ? 1 : -1), 0, sxgui_listbox_max_scroll(widget));
        return widget->scroll != before;
    }
    if (widget->kind == SXGUI_LISTBOX || widget->kind == SXGUI_TEXTVIEW)
    {
        int before = widget->scroll;

        widget->scroll = sxgui_clamp_int(
            widget->scroll + rows, 0, sxgui_listbox_max_scroll(widget));
        return widget->scroll != before;
    }
    if (widget->kind == SXGUI_TEXTEDIT && widget->edit_buffer != 0)
    {
        int before = widget->value;
        int max_scroll = sxgui_textedit_line_count(widget->edit_buffer) - sxgui_textedit_visible_rows(widget);

        widget->value = sxgui_clamp_int(widget->value + rows, 0, max_scroll > 0 ? max_scroll : 0);
        return widget->value != before;
    }
    if (widget->kind == SXGUI_SCROLLBAR)
    {
        int before = widget->value;

        widget->value = sxgui_clamp_int(
            widget->value + rows, widget->range_min, widget->range_max);
        if (widget->value != before)
        {
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            return 1;
        }
        return 0;
    }
    return 0;
}

static int sxgui_handle_wheel(struct sxgui_context *ctx, const struct savanxp_gui_pointer_event *event)
{
    struct sxgui_widget *target = 0;
    int index;
    int rows;

    if (event->wheel == 0)
    {
        return 0;
    }

    /* An open menu swallows the wheel without scrolling anything: while it is
     * down it owns the pointer, and letting the scroll leak to what is
     * underneath moves content the user cannot even see. */
    if (ctx->menubar != 0 && ctx->menubar->open_menu >= 0)
    {
        return 0;
    }

    /* positive wheel = away from the user = the content moves up = the index
     * of the first visible row goes down. */
    rows = -event->wheel * SXGUI_WHEEL_ROWS_PER_TICK;

    /* An open dropdown takes the wheel, as it takes the click, whether the
     * pointer is over it or not. */
    if (ctx->popup_owner >= 0 && ctx->popup_owner < ctx->widget_count)
    {
        const struct sxgui_widget *owner = &ctx->widgets[ctx->popup_owner];
        int max_scroll = owner->item_count - sxgui_popup_visible_rows(owner);
        int before = ctx->popup_scroll;

        ctx->popup_scroll = sxgui_clamp_int(
            ctx->popup_scroll + rows, 0, max_scroll > 0 ? max_scroll : 0);
        return ctx->popup_scroll != before;
    }

    /* The last widget hit is the topmost: the same order the click's focus
     * sweep uses. */
    for (index = 0; index < ctx->widget_count; ++index)
    {
        struct sxgui_widget *widget = &ctx->widgets[index];

        if (sxgui_widget_visible(widget) && sxgui_widget_enabled(widget) &&
            sxgui_hit(widget, event->x, event->y))
        {
            target = widget;
        }
    }

    return target != 0 ? sxgui_wheel_scroll_widget(target, rows) : 0;
}

/* An open completion list takes the pointer over it: the wheel and its
 * scrollbar scroll it, a press on a row chooses that item. A press anywhere
 * else closes it and is not consumed, so it still moves the caret or presses
 * what is there. 1 if the event was the list's. */
static int sxgui_completion_pointer(
    struct sxgui_context *ctx, const struct savanxp_gui_pointer_event *event, int pressed, int *changed)
{
    struct sxgui_widget *widget;
    struct sx_rect inner;
    int matches;
    int rows;
    int max_scroll;

    if (!sxgui_completion_update(ctx))
    {
        *changed = 1;
        return 0;
    }
    if (!sx_rect_contains_point(ctx->completion_rect, event->x, event->y))
    {
        if (pressed)
        {
            sxgui_completion_close(ctx);
            *changed = 1;
        }
        return 0;
    }
    widget = sxgui_completion_editor(ctx);
    matches = sxgui_completion_rank(ctx, widget, ctx->completion_count);
    rows = sxgui_completion_rows(ctx);
    max_scroll = matches - rows > 0 ? matches - rows : 0;
    inner = sxgui_inset(ctx->completion_rect, 1);
    if (event->wheel != 0)
    {
        ctx->completion_scroll = sxgui_clamp_int(
            ctx->completion_scroll - event->wheel * SXGUI_WHEEL_ROWS_PER_TICK, 0, max_scroll);
        *changed = 1;
        return 1;
    }
    if (!pressed)
    {
        return 1;
    }
    if (matches > rows && sx_rect_contains_point(sxgui_completion_scrollbar_rect(ctx), event->x, event->y))
    {
        struct sxgui_scroll_metrics metrics;
        int part;

        sxgui_completion_metrics(ctx, matches, &metrics);
        part = sxgui_scroll_hit_part(&metrics, event->x, event->y, 0);
        ctx->completion_scroll = sxgui_scroll_step_value(&metrics, part);
        *changed = 1;
        return 1;
    }
    if (event->y >= inner.y)
    {
        int item = sxgui_completion_nth(ctx, widget, ctx->completion_scroll + (event->y - inner.y) / sxgui_row_height());
        if (item >= 0)
        {
            ctx->completion_hot = item;
            sxgui_completion_accept(ctx, widget);
            *changed = 1;
        }
    }
    return 1;
}

int sxgui_handle_pointer(struct sxgui_context *ctx, const struct savanxp_gui_pointer_event *event)
{
    int changed = 0;
    int index;
    uint32_t left = SAVANXP_MOUSE_BUTTON_LEFT;
    int left_now;
    int left_before;

    if (ctx == 0 || ctx->widgets == 0 || event == 0)
    {
        return 0;
    }

    ctx->pointer_x = event->x;
    ctx->pointer_y = event->y;
    left_now = (event->buttons & left) != 0;
    left_before = (ctx->last_buttons & left) != 0;

    /* An open context menu owns the pointer. */
    if (ctx->context_menu != 0 && !ctx->modal_route)
    {
        return sxgui_context_menu_window_pointer(ctx, event);
    }

    /* an active dialog captures the pointer: translate to its client area and
     * re-dispatch against the dialog's widget array */
    if (ctx->modal != 0 && !ctx->modal_route)
    {
        struct sxgui_dialog *dialog = ctx->modal;
        struct sx_point origin = sxgui_dialog_client_origin(dialog);
        struct savanxp_gui_pointer_event local = *event;
        struct sxgui_widget *saved_widgets = ctx->widgets;
        int saved_count = ctx->widget_count;

        local.x -= origin.x;
        local.y -= origin.y;
        ctx->widgets = dialog->widgets;
        ctx->widget_count = dialog->widget_count;
        ctx->modal_route = 1;
        changed = sxgui_handle_pointer(ctx, &local);
        ctx->modal_route = 0;
        ctx->widgets = saved_widgets;
        ctx->widget_count = saved_count;
        if (ctx->modal == 0)
        {
            /* a dialog callback ended it mid-dispatch: undo any focus the
             * dispatch left on dialog widgets */
            for (saved_count = 0; saved_count < dialog->widget_count; ++saved_count)
            {
                dialog->widgets[saved_count].focused = 0;
            }
            ctx->focus_index = dialog->saved_focus;
            ctx->capture_index = -1;
            changed = 1;
        }
        return changed;
    }

    if (ctx->completion_owner >= 0 && !ctx->modal_route &&
        sxgui_completion_pointer(ctx, event, left_now && !left_before, &changed))
    {
        ctx->last_buttons = event->buttons;
        return changed;
    }

    /* The wheel is dispatched before anything else because it depends on
     * neither the buttons nor the focus, only on what is under the pointer.
     * The event goes on its way: it carries position and buttons like any
     * other. */
    if (sxgui_handle_wheel(ctx, event))
    {
        changed = 1;
    }

    /* an open menu owns the pointer: hovering the bar switches menus, click
     * on an item fires it, click anywhere else closes and is consumed */
    if (ctx->modal == 0 && ctx->menubar != 0 && ctx->menubar->open_menu >= 0 &&
        ctx->menubar->open_menu < ctx->menubar->menu_count)
    {
        struct sxgui_menubar *bar = ctx->menubar;
        const struct sxgui_menu *menu = &bar->menus[bar->open_menu];
        struct sx_rect popup = sxgui_menu_popup_rect(ctx, bar, bar->open_menu);

        if (event->y < sxgui_menubar_height())
        {
            int title_index = sxgui_menubar_title_at(bar, event->x, event->y);

            if (title_index >= 0 && title_index != bar->open_menu)
            {
                bar->open_menu = title_index;
                bar->hot_item = -1;
                changed = 1;
            }
            else if (left_now && !left_before && title_index == bar->open_menu)
            {
                bar->open_menu = -1;
                changed = 1;
            }
        }
        else if (sx_rect_contains_point(popup, event->x, event->y))
        {
            int item_index = sxgui_popup_menu_item_at(popup, menu, event->x, event->y);

            if (item_index != bar->hot_item)
            {
                bar->hot_item = item_index;
                changed = 1;
            }
            if (left_now && !left_before && sxgui_popup_menu_item_selectable(menu, item_index))
            {
                sxgui_menu_fire(bar, menu, item_index);
                changed = 1;
            }
        }
        else if (left_now && !left_before)
        {
            bar->open_menu = -1;
            changed = 1;
        }
        ctx->last_buttons = event->buttons;
        return changed;
    }

    /* closed menu bar: presses on the strip open menus and stay in the bar */
    if (ctx->modal == 0 && ctx->menubar != 0 && event->y < sxgui_menubar_height())
    {
        if (left_now && !left_before)
        {
            int title_index = sxgui_menubar_title_at(ctx->menubar, event->x, event->y);

            if (title_index >= 0)
            {
                sxgui_popup_close(ctx);
                ctx->menubar->open_menu = title_index;
                ctx->menubar->hot_item = -1;
                changed = 1;
            }
        }
        ctx->last_buttons = event->buttons;
        return changed;
    }

    /* an open dropdown owns the pointer: click outside closes and is consumed */
    if (ctx->popup_owner >= 0 && ctx->popup_owner < ctx->widget_count)
    {
        struct sxgui_widget *owner = &ctx->widgets[ctx->popup_owner];
        struct sx_rect inner = sxgui_inset(ctx->popup_rect, 1);

        if (sx_rect_contains_point(ctx->popup_rect, event->x, event->y))
        {
            int row = ctx->popup_scroll + (event->y - inner.y) / sxgui_row_height();

            if (event->y >= inner.y && row >= 0 && row < owner->item_count)
            {
                if (row != ctx->popup_hot)
                {
                    ctx->popup_hot = row;
                    changed = 1;
                }
                if (left_now && !left_before)
                {
                    if (owner->value != row)
                    {
                        owner->value = row;
                        sxgui_fire(owner, SXGUI_ACTION_CHANGE);
                    }
                    sxgui_popup_close(ctx);
                    changed = 1;
                }
            }
        }
        else if (left_now && !left_before)
        {
            sxgui_popup_close(ctx);
            changed = 1;
        }
        ctx->last_buttons = event->buttons;
        return changed;
    }

    if (ctx->capture_index >= 0 && ctx->capture_index < ctx->widget_count)
    {
        struct sxgui_widget *captured = &ctx->widgets[ctx->capture_index];

        if (left_now)
        {
            changed = sxgui_capture_motion(ctx, captured, event);
        }
        else
        {
            if (captured->kind == SXGUI_BUTTON && captured->pressed)
            {
                if (captured->hover)
                {
                    sxgui_fire(captured, SXGUI_ACTION_CLICK);
                }
                captured->pressed = 0;
            }
            ctx->capture_index = -1;
            ctx->capture_part = SXGUI_SCROLL_NONE;
            changed = 1;
        }
        ctx->last_buttons = event->buttons;
        return changed;
    }

    ctx->cursor_shape = SAVANXP_CURSOR_ARROW;
    for (index = 0; index < ctx->widget_count; ++index)
    {
        struct sxgui_widget *widget = &ctx->widgets[index];
        int over;
        int hit;

        if (!sxgui_widget_visible(widget))
        {
            continue;
        }
        hit = sxgui_hit(widget, event->x, event->y);
        over = sxgui_widget_enabled(widget) && hit;
        if (over != widget->hover)
        {
            widget->hover = over;
            changed = 1;
        }
        if (hit)
        {
            if (!sxgui_widget_enabled(widget))
            {
                ctx->cursor_shape = SAVANXP_CURSOR_UNAVAILABLE;
            }
            else if (widget->kind == SXGUI_TEXTFIELD || widget->kind == SXGUI_TEXTEDIT)
            {
                ctx->cursor_shape = SAVANXP_CURSOR_TEXT;
            }
        }
    }

    if (left_now && !left_before)
    {
        int focus_target = -1;
        /* A toolbar button acts on what has the focus (the list it
         * deletes from, say), so pressing one must not take it away. */
        int keep_focus = 0;
        for (index = 0; index < ctx->widget_count; ++index)
        {
            struct sxgui_widget *widget = &ctx->widgets[index];
            if (!sxgui_widget_visible(widget) || !sxgui_widget_enabled(widget) ||
                !sxgui_hit(widget, event->x, event->y))
            {
                continue;
            }
            if (sxgui_focusable(widget))
            {
                focus_target = index;
            }
            if (widget->kind == SXGUI_BUTTON && (widget->flags & SXGUI_FLAG_TOOLBAR) != 0)
            {
                keep_focus = 1;
            }
            switch (widget->kind)
            {
            case SXGUI_BUTTON:
                widget->pressed = 1;
                ctx->capture_index = index;
                ctx->capture_part = SXGUI_SCROLL_NONE;
                changed = 1;
                break;
            case SXGUI_CHECKBOX:
                widget->value = widget->value ? 0 : 1;
                sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                changed = 1;
                break;
            case SXGUI_RADIO:
                if (sxgui_radio_select(ctx, index))
                {
                    changed = 1;
                }
                break;
            case SXGUI_COMBOBOX:
                if (widget->item_count > 0)
                {
                    sxgui_popup_open(ctx, index);
                    changed = 1;
                }
                break;
            case SXGUI_LISTBOX:
            {
                if (sxgui_listbox_scrollbar_press(ctx, index, widget, event, &changed))
                {
                    break;
                }
                if (sxgui_listbox_header_press(widget, event))
                {
                    changed = 1;
                    break;
                }
                {
                    struct sx_rect inner = sxgui_listbox_inner(widget);
                    int row = widget->scroll + (event->y - inner.y) / sxgui_row_height();
                    if (event->y >= inner.y && row >= widget->item_count &&
                        sx_rect_contains_point(inner, event->x, event->y))
                    {
                        changed = sxgui_list_clear_selection(widget) || changed;
                    }
                    if (event->y >= inner.y && row >= 0 && row < widget->item_count)
                    {
                        unsigned long now_ms = sxgui_uptime_ms();
                        if (row != widget->value)
                        {
                            widget->value = row;
                            sxgui_listbox_ensure_visible(widget);
                            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                        }
                        else if (ctx->last_click_index == index &&
                                 now_ms - ctx->last_click_ms <= SXGUI_DOUBLE_CLICK_MS)
                        {
                            sxgui_fire(widget, SXGUI_ACTION_ACTIVATE);
                        }
                        ctx->last_click_index = index;
                        ctx->last_click_ms = now_ms;
                        changed = 1;
                    }
                }
                break;
            }
            case SXGUI_PROPGRID:
                changed = sxgui_propgrid_press(widget, event) || changed;
                break;
            case SXGUI_ICONVIEW:
            {
                int item;

                if (sxgui_listbox_scrollbar_press(ctx, index, widget, event, &changed))
                {
                    break;
                }
                /* A click on the background clears the selection only
                 * with SXGUI_FLAG_EMPTY_SELECTION, as in the listbox. */
                item = sxgui_iconview_item_at(widget, event->x, event->y);
                if (item < 0)
                {
                    changed = sxgui_list_clear_selection(widget) || changed;
                }
                if (item >= 0)
                {
                    unsigned long now_ms = sxgui_uptime_ms();
                    if (item != widget->value)
                    {
                        widget->value = item;
                        sxgui_listbox_ensure_visible(widget);
                        sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                    }
                    else if (ctx->last_click_index == index &&
                             now_ms - ctx->last_click_ms <= SXGUI_DOUBLE_CLICK_MS)
                    {
                        sxgui_fire(widget, SXGUI_ACTION_ACTIVATE);
                    }
                    ctx->last_click_index = index;
                    ctx->last_click_ms = now_ms;
                    changed = 1;
                }
                break;
            }
            case SXGUI_TEXTVIEW:
                (void)sxgui_listbox_scrollbar_press(ctx, index, widget, event, &changed);
                break;
            case SXGUI_TABS:
            {
                int tab = sxgui_tab_at(widget, event->x, event->y);
                if (tab >= 0 && tab != widget->value)
                {
                    widget->value = tab;
                    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                    changed = 1;
                }
                break;
            }
            case SXGUI_TRACKBAR:
                /* A press anywhere jumps the thumb there and holds it. */
                (void)sxgui_trackbar_set(widget, sxgui_trackbar_value_at(widget, event->x));
                ctx->capture_index = index;
                ctx->capture_part = SXGUI_SCROLL_NONE;
                changed = 1;
                break;
            case SXGUI_SCROLLBAR:
            {
                struct sxgui_scroll_metrics metrics;
                int grab_offset = 0;
                int part;

                sxgui_scroll_metrics_init(
                    &metrics,
                    widget->rect,
                    (widget->flags & SXGUI_FLAG_HSCROLL) != 0,
                    widget->range_min,
                    widget->range_max,
                    widget->page,
                    widget->value);
                part = sxgui_scroll_hit_part(&metrics, event->x, event->y, &grab_offset);
                if (part == SXGUI_SCROLL_THUMB)
                {
                    ctx->capture_index = index;
                    ctx->capture_part = part;
                    ctx->capture_offset = grab_offset;
                }
                else if (part != SXGUI_SCROLL_NONE)
                {
                    int value = sxgui_scroll_step_value(&metrics, part);
                    if (value != widget->value)
                    {
                        widget->value = value;
                        sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                    }
                    changed = 1;
                }
                break;
            }
            case SXGUI_TEXTFIELD:
            {
                if (widget->edit_buffer != 0)
                {
                    if (!ctx->shift_down || widget->sel_anchor < 0)
                    {
                        widget->sel_anchor = sxgui_textfield_caret_from_point(widget, event->x);
                    }
                    widget->caret = sxgui_textfield_caret_from_point(widget, event->x);
                    ctx->capture_index = index;
                    sxgui_textfield_scroll_to_caret(widget);
                    changed = 1;
                }
                break;
            }
            case SXGUI_TEXTEDIT:
            {
                if (widget->edit_buffer != 0)
                {
                    if (sxgui_textedit_scrollbar_press(ctx, index, widget, event, &changed))
                    {
                        break;
                    }
                    /* Shift+click extends from the existing anchor, as in any
                     * editor; a plain click anchors where it lands and leaves
                     * an empty selection ready for the drag to stretch. */
                    if (!ctx->shift_down || widget->sel_anchor < 0)
                    {
                        widget->sel_anchor = sxgui_textedit_caret_from_point(widget, event->x, event->y);
                    }
                    widget->caret = sxgui_textedit_caret_from_point(widget, event->x, event->y);
                    /* Capture: without it, movement with the button held does
                     * not reach this widget and dragging cannot select. */
                    ctx->capture_index = index;
                    sxgui_textedit_reveal_caret(widget);
                    changed = 1;
                }
                break;
            }
            default:
                break;
            }
        }
        if (!keep_focus)
        {
            sxgui_set_focus(ctx, focus_target);
        }
        changed = 1;
    }
    else if (!left_now && left_before)
    {
        for (index = 0; index < ctx->widget_count; ++index)
        {
            struct sxgui_widget *widget = &ctx->widgets[index];
            if (widget->kind == SXGUI_BUTTON && widget->pressed)
            {
                if (widget->hover)
                {
                    sxgui_fire(widget, SXGUI_ACTION_CLICK);
                }
                widget->pressed = 0;
                changed = 1;
            }
        }
    }

    ctx->last_buttons = event->buttons;
    return changed;
}

/* Move focus to the next/previous focusable widget, wrapping around. */
static int sxgui_focus_step(struct sxgui_context *ctx, int direction)
{
    int start = ctx->focus_index;
    int index;
    int step;

    if (start < 0 || start >= ctx->widget_count)
    {
        start = direction > 0 ? ctx->widget_count - 1 : 0;
    }
    for (step = 1; step <= ctx->widget_count; ++step)
    {
        index = start + direction * step;
        while (index < 0)
        {
            index += ctx->widget_count;
        }
        index %= ctx->widget_count;
        if (sxgui_focusable(&ctx->widgets[index]))
        {
            sxgui_set_focus(ctx, index);
            return 1;
        }
    }
    return 0;
}

/* The single-line field's keys, on any widget whose edit_buffer, caret and
 * scroll it may use: the field itself, and the property grid while a text
 * value is being edited in place. */
static int sxgui_textfield_key(struct sxgui_widget *widget, const struct savanxp_input_event *event)
{
    int length;

    sxgui_textfield_clamp_caret(widget);
    length = (int)strlen(widget->edit_buffer);

    /* The same machinery as textedit: the selection helpers work on
     * edit_buffer/caret/sel_anchor and do not know which widget is which. */
    if ((event->modifiers & SAVANXP_KEY_MOD_CTRL) != 0 &&
        (event->modifiers & SAVANXP_KEY_MOD_ALT_GR) == 0)
    {
        int done = 0;

        switch (event->ascii)
        {
        case 'c':
        case 'C':
            done = sxgui_sel_copy(widget);
            break;
        case 'x':
        case 'X':
            if (sxgui_sel_copy(widget) && sxgui_sel_delete(widget))
            {
                sxgui_textfield_scroll_to_caret(widget);
                sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            }
            done = 1;
            break;
        case 'v':
        case 'V':
            if (sxgui_sel_paste(widget, 1))
            {
                sxgui_textfield_scroll_to_caret(widget);
                sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            }
            done = 1;
            break;
        case 'a':
        case 'A':
            widget->sel_anchor = 0;
            widget->caret = length;
            sxgui_textfield_scroll_to_caret(widget);
            done = 1;
            break;
        default:
            break;
        }
        if (done || sxgui_types_text(event))
        {
            return 1;
        }
    }

    if (sxgui_sel_active(widget))
    {
        int destructive =
            event->key == SAVANXP_KEY_BACKSPACE ||
            event->key == SAVANXP_KEY_DELETE ||
            sxgui_types_text(event);

        if (destructive)
        {
            sxgui_sel_delete(widget);
            length = (int)strlen(widget->edit_buffer);
            sxgui_textfield_scroll_to_caret(widget);
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            if (event->key == SAVANXP_KEY_BACKSPACE || event->key == SAVANXP_KEY_DELETE)
            {
                return 1;
            }
        }
    }

    switch (event->key)
    {
    case SAVANXP_KEY_LEFT:
    case SAVANXP_KEY_RIGHT:
    case SAVANXP_KEY_HOME:
    case SAVANXP_KEY_END:
        sxgui_sel_begin_move(widget, (event->modifiers & SAVANXP_KEY_MOD_SHIFT) != 0);
        break;
    default:
        sxgui_sel_clear(widget);
        break;
    }

    if (event->key == SAVANXP_KEY_LEFT)
    {
        if (widget->caret > 0)
        {
            widget->caret = sxgui_utf8_prev(widget->edit_buffer, widget->caret);
            sxgui_textfield_scroll_to_caret(widget);
            return 1;
        }
        return 0;
    }
    if (event->key == SAVANXP_KEY_RIGHT)
    {
        if (widget->caret < length)
        {
            widget->caret = sxgui_utf8_next(widget->edit_buffer, widget->caret, length);
            sxgui_textfield_scroll_to_caret(widget);
            return 1;
        }
        return 0;
    }
    if (event->key == SAVANXP_KEY_HOME)
    {
        widget->caret = 0;
        sxgui_textfield_scroll_to_caret(widget);
        return 1;
    }
    if (event->key == SAVANXP_KEY_END)
    {
        widget->caret = length;
        sxgui_textfield_scroll_to_caret(widget);
        return 1;
    }
    if (event->key == SAVANXP_KEY_BACKSPACE)
    {
        if (widget->caret > 0)
        {
            int before = sxgui_utf8_prev(widget->edit_buffer, widget->caret);
            memmove(
                widget->edit_buffer + before,
                widget->edit_buffer + widget->caret,
                (size_t)(length - widget->caret + 1));
            widget->caret = before;
            sxgui_textfield_scroll_to_caret(widget);
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            return 1;
        }
        return 0;
    }
    if (event->key == SAVANXP_KEY_DELETE)
    {
        if (widget->caret < length)
        {
            int after = sxgui_utf8_next(widget->edit_buffer, widget->caret, length);
            memmove(
                widget->edit_buffer + widget->caret,
                widget->edit_buffer + after,
                (size_t)(length - after + 1));
            sxgui_textfield_scroll_to_caret(widget);
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            return 1;
        }
        return 0;
    }
    {
        char text[4];
        int count = sxgui_key_text(event, text);

        if (count > 0 && length + count < widget->edit_capacity)
        {
            memmove(
                widget->edit_buffer + widget->caret + count,
                widget->edit_buffer + widget->caret,
                (size_t)(length - widget->caret + 1));
            memcpy(widget->edit_buffer + widget->caret, text, (size_t)count);
            widget->caret += count;
            sxgui_textfield_scroll_to_caret(widget);
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            return 1;
        }
    }
    return 0;
}

static int sxgui_handle_key_widgets(struct sxgui_context *ctx, const struct savanxp_input_event *event);

/* An open completion list sees the key first and takes the ones that move
 * through it; any other goes on as usual, and the list then follows what it
 * did to the editor. */
int sxgui_handle_key(struct sxgui_context *ctx, const struct savanxp_input_event *event)
{
    int changed;

    if (ctx != 0 && event != 0 && ctx->completion_owner >= 0 && !ctx->modal_route &&
        event->type == SAVANXP_INPUT_EVENT_KEY_DOWN && sxgui_completion_key(ctx, event))
    {
        return 1;
    }
    changed = sxgui_handle_key_widgets(ctx, event);
    if (ctx != 0 && ctx->completion_owner >= 0 && !ctx->modal_route && !sxgui_completion_update(ctx))
    {
        changed = 1;
    }
    return changed;
}

static int sxgui_handle_key_widgets(struct sxgui_context *ctx, const struct savanxp_input_event *event)
{
    struct sxgui_widget *widget;
    int length;

    if (ctx == 0 || ctx->widgets == 0 || event == 0)
    {
        return 0;
    }
    if (event->type == SAVANXP_INPUT_EVENT_KEY_UP)
    {
        if (event->key == SAVANXP_KEY_SHIFT)
        {
            ctx->shift_down = 0;
        }
        return 0;
    }
    if (event->type != SAVANXP_INPUT_EVENT_KEY_DOWN)
    {
        return 0;
    }
    if (event->key == SAVANXP_KEY_SHIFT)
    {
        ctx->shift_down = 1;
        return 0;
    }
    /* Modifier keys do not reach the widgets. It seems obvious and is not: a
     * modifier key produces its own event, with ascii 0, and the text editors
     * treat "any other key" as a reason to drop the selection. Without this
     * cut, pressing Ctrl cleared the selection BEFORE the letter arrived, and
     * Ctrl+C never had anything to copy. */
    if (event->key == SAVANXP_KEY_CTRL || event->key == SAVANXP_KEY_ALT ||
        event->key == SAVANXP_KEY_ALT_GR || event->key == SAVANXP_KEY_CAPSLOCK ||
        event->key == SAVANXP_KEY_NUMLOCK || event->key == SAVANXP_KEY_SCROLLLOCK ||
        event->key == SAVANXP_KEY_SUPER || event->key == SAVANXP_KEY_MENU)
    {
        return 0;
    }
    /* an open context menu swallows the keyboard */
    if (ctx->context_menu != 0 && !ctx->modal_route)
    {
        return sxgui_context_menu_key(ctx, event);
    }
    /* an active dialog swallows the keyboard; ESC ends it with result 0 */
    if (ctx->modal != 0 && !ctx->modal_route)
    {
        struct sxgui_dialog *dialog = ctx->modal;
        struct sxgui_widget *saved_widgets;
        int saved_count;
        int changed;

        if (event->key == SAVANXP_KEY_ESC)
        {
            sxgui_dialog_end(ctx, 0);
            return 1;
        }
        /* Enter triggers the default button, unless the focus is already on
         * ANOTHER button -- then the one the user chose with Tab wins, which is
         * what one expects after moving there on purpose. */
        if (event->key == SAVANXP_KEY_ENTER)
        {
            int target = dialog->default_button;
            if (ctx->focus_index > 0 && ctx->focus_index < dialog->widget_count &&
                dialog->widgets[ctx->focus_index].kind == SXGUI_BUTTON)
            {
                target = ctx->focus_index;
            }
            if (target > 0 && target < dialog->widget_count &&
                dialog->widgets[target].kind == SXGUI_BUTTON &&
                sxgui_widget_enabled(&dialog->widgets[target]))
            {
                sxgui_fire(&dialog->widgets[target], SXGUI_ACTION_CLICK);
                return 1;
            }
        }
        saved_widgets = ctx->widgets;
        saved_count = ctx->widget_count;
        ctx->widgets = dialog->widgets;
        ctx->widget_count = dialog->widget_count;
        ctx->modal_route = 1;
        changed = sxgui_handle_key(ctx, event);
        ctx->modal_route = 0;
        ctx->widgets = saved_widgets;
        ctx->widget_count = saved_count;
        if (ctx->modal == 0)
        {
            int index;
            for (index = 0; index < dialog->widget_count; ++index)
            {
                dialog->widgets[index].focused = 0;
            }
            ctx->focus_index = dialog->saved_focus;
            ctx->capture_index = -1;
        }
        (void)changed;
        return 1;
    }

    /* an open menu swallows the keyboard; ESC closes it (consumed so the app
     * frame does not treat it as quit) */
    if (ctx->modal == 0 && ctx->menubar != 0 && ctx->menubar->open_menu >= 0 &&
        ctx->menubar->open_menu < ctx->menubar->menu_count)
    {
        struct sxgui_menubar *bar = ctx->menubar;
        const struct sxgui_menu *menu = &bar->menus[bar->open_menu];

        if (event->key == SAVANXP_KEY_ESC)
        {
            bar->open_menu = -1;
            return 1;
        }
        if (event->key == SAVANXP_KEY_LEFT || event->key == SAVANXP_KEY_RIGHT)
        {
            int direction = event->key == SAVANXP_KEY_RIGHT ? 1 : -1;
            bar->open_menu = (bar->open_menu + direction + bar->menu_count) % bar->menu_count;
            bar->hot_item = -1;
            return 1;
        }
        if (event->key == SAVANXP_KEY_UP || event->key == SAVANXP_KEY_DOWN)
        {
            bar->hot_item = sxgui_popup_menu_step(menu, bar->hot_item, event->key == SAVANXP_KEY_DOWN ? 1 : -1);
            return 1;
        }
        if (event->key == SAVANXP_KEY_ENTER && sxgui_popup_menu_item_selectable(menu, bar->hot_item))
        {
            sxgui_menu_fire(bar, menu, bar->hot_item);
            return 1;
        }
        return 1;
    }
    /* an open dropdown swallows the keyboard; ESC closes it (and is consumed
     * here so the app frame does not treat it as quit) */
    if (ctx->popup_owner >= 0 && ctx->popup_owner < ctx->widget_count)
    {
        struct sxgui_widget *owner = &ctx->widgets[ctx->popup_owner];

        if (event->key == SAVANXP_KEY_ESC)
        {
            sxgui_popup_close(ctx);
            return 1;
        }
        if (event->key == SAVANXP_KEY_UP && ctx->popup_hot > 0)
        {
            ctx->popup_hot -= 1;
            sxgui_popup_ensure_hot_visible(ctx, owner);
            return 1;
        }
        if (event->key == SAVANXP_KEY_DOWN && ctx->popup_hot + 1 < owner->item_count)
        {
            ctx->popup_hot += 1;
            sxgui_popup_ensure_hot_visible(ctx, owner);
            return 1;
        }
        if (event->key == SAVANXP_KEY_ENTER)
        {
            if (owner->value != ctx->popup_hot)
            {
                owner->value = ctx->popup_hot;
                sxgui_fire(owner, SXGUI_ACTION_CHANGE);
            }
            sxgui_popup_close(ctx);
            return 1;
        }
        return 1;
    }
    if (event->key == SAVANXP_KEY_TAB)
    {
        return sxgui_focus_step(ctx, ctx->shift_down ? -1 : 1);
    }
    if (ctx->focus_index < 0 || ctx->focus_index >= ctx->widget_count)
    {
        return 0;
    }

    widget = &ctx->widgets[ctx->focus_index];

    if (widget->kind == SXGUI_BUTTON || widget->kind == SXGUI_CHECKBOX)
    {
        if (event->key == SAVANXP_KEY_ENTER || event->ascii == ' ')
        {
            if (widget->kind == SXGUI_CHECKBOX)
            {
                widget->value = widget->value ? 0 : 1;
                sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            }
            else
            {
                sxgui_fire(widget, SXGUI_ACTION_CLICK);
            }
            return 1;
        }
        return 0;
    }

    if (widget->kind == SXGUI_RADIO)
    {
        if (event->key == SAVANXP_KEY_ENTER || event->ascii == ' ')
        {
            return sxgui_radio_select(ctx, ctx->focus_index);
        }
        return 0;
    }

    if (widget->kind == SXGUI_PROPGRID)
    {
        return sxgui_propgrid_key(widget, event);
    }

    if (widget->kind == SXGUI_TRACKBAR)
    {
        int page = widget->page > 0 ? widget->page : 1;
        int value;

        switch (event->key)
        {
        case SAVANXP_KEY_LEFT:
        case SAVANXP_KEY_UP:
            value = widget->value - 1;
            break;
        case SAVANXP_KEY_RIGHT:
        case SAVANXP_KEY_DOWN:
            value = widget->value + 1;
            break;
        case SAVANXP_KEY_PAGE_UP:
            value = widget->value - page;
            break;
        case SAVANXP_KEY_PAGE_DOWN:
            value = widget->value + page;
            break;
        case SAVANXP_KEY_HOME:
            value = widget->range_min;
            break;
        case SAVANXP_KEY_END:
            value = widget->range_max;
            break;
        default:
            return 0;
        }
        (void)sxgui_trackbar_set(widget, value);
        return 1;
    }

    if (widget->kind == SXGUI_COMBOBOX)
    {
        if (event->key == SAVANXP_KEY_ENTER || event->ascii == ' ')
        {
            if (widget->item_count > 0)
            {
                sxgui_popup_open(ctx, ctx->focus_index);
                return 1;
            }
            return 0;
        }
        if (event->key == SAVANXP_KEY_UP && widget->value > 0)
        {
            widget->value -= 1;
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            return 1;
        }
        if (event->key == SAVANXP_KEY_DOWN && widget->value + 1 < widget->item_count)
        {
            widget->value += 1;
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            return 1;
        }
        return 0;
    }

    if (widget->kind == SXGUI_LISTBOX)
    {
        int visible_rows = sxgui_listbox_visible_rows(widget);
        int new_value = widget->value;

        if (widget->item_count <= 0)
        {
            return 0;
        }
        if (event->key == SAVANXP_KEY_ENTER)
        {
            if (widget->value < 0)
            {
                return 0;
            }
            sxgui_fire(widget, SXGUI_ACTION_ACTIVATE);
            return 1;
        }
        if (widget->value < 0 && sxgui_list_nav_key(event->key, 0))
        {
            return sxgui_list_select_from_none(widget, event->key);
        }
        switch (event->key)
        {
        case SAVANXP_KEY_UP:
            new_value -= 1;
            break;
        case SAVANXP_KEY_DOWN:
            new_value += 1;
            break;
        case SAVANXP_KEY_PAGE_UP:
            new_value -= visible_rows;
            break;
        case SAVANXP_KEY_PAGE_DOWN:
            new_value += visible_rows;
            break;
        case SAVANXP_KEY_HOME:
            new_value = 0;
            break;
        case SAVANXP_KEY_END:
            new_value = widget->item_count - 1;
            break;
        default:
            return 0;
        }
        new_value = sxgui_clamp_int(new_value, 0, widget->item_count - 1);
        if (new_value == widget->value)
        {
            return 0;
        }
        widget->value = new_value;
        sxgui_listbox_ensure_visible(widget);
        sxgui_fire(widget, SXGUI_ACTION_CHANGE);
        return 1;
    }

    if (widget->kind == SXGUI_ICONVIEW)
    {
        int columns = sxgui_iconview_columns(widget);
        int new_value = widget->value;

        if (widget->item_count <= 0)
        {
            return 0;
        }
        if (event->key == SAVANXP_KEY_ENTER)
        {
            if (widget->value < 0)
            {
                return 0;
            }
            sxgui_fire(widget, SXGUI_ACTION_ACTIVATE);
            return 1;
        }
        if (widget->value < 0 && sxgui_list_nav_key(event->key, 1))
        {
            return sxgui_list_select_from_none(widget, event->key);
        }
        if (sxgui_iconview_grouped(widget))
        {
            new_value = sxgui_iconview_group_key(widget, event->key);
            if (new_value < 0 || new_value == widget->value)
            {
                return 0;
            }
            widget->value = new_value;
            sxgui_listbox_ensure_visible(widget);
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
            return 1;
        }
        switch (event->key)
        {
        case SAVANXP_KEY_LEFT:
            new_value -= 1;
            break;
        case SAVANXP_KEY_RIGHT:
            new_value += 1;
            break;
        case SAVANXP_KEY_UP:
            new_value -= columns;
            break;
        case SAVANXP_KEY_DOWN:
            /* Down from a row with nothing under it stays put rather than
             * jumping to the last item of a shorter row. */
            if (new_value + columns >= widget->item_count)
            {
                return 0;
            }
            new_value += columns;
            break;
        case SAVANXP_KEY_PAGE_UP:
            new_value -= columns * sxgui_listbox_visible_rows(widget);
            break;
        case SAVANXP_KEY_PAGE_DOWN:
            new_value += columns * sxgui_listbox_visible_rows(widget);
            break;
        case SAVANXP_KEY_HOME:
            new_value = 0;
            break;
        case SAVANXP_KEY_END:
            new_value = widget->item_count - 1;
            break;
        default:
            return 0;
        }
        /* Up from the first row has nowhere to go: no wrapping to the end. */
        if (new_value < 0 && event->key == SAVANXP_KEY_UP)
        {
            return 0;
        }
        new_value = sxgui_clamp_int(new_value, 0, widget->item_count - 1);
        if (new_value == widget->value)
        {
            return 0;
        }
        widget->value = new_value;
        sxgui_listbox_ensure_visible(widget);
        sxgui_fire(widget, SXGUI_ACTION_CHANGE);
        return 1;
    }

    if (widget->kind == SXGUI_TEXTVIEW)
    {
        int visible_rows = sxgui_listbox_visible_rows(widget);
        int new_scroll = widget->scroll;

        switch (event->key)
        {
        case SAVANXP_KEY_UP:
            new_scroll -= 1;
            break;
        case SAVANXP_KEY_DOWN:
            new_scroll += 1;
            break;
        case SAVANXP_KEY_PAGE_UP:
            new_scroll -= visible_rows;
            break;
        case SAVANXP_KEY_PAGE_DOWN:
            new_scroll += visible_rows;
            break;
        case SAVANXP_KEY_HOME:
            new_scroll = 0;
            break;
        case SAVANXP_KEY_END:
            new_scroll = sxgui_listbox_max_scroll(widget);
            break;
        default:
            return 0;
        }
        new_scroll = sxgui_clamp_int(new_scroll, 0, sxgui_listbox_max_scroll(widget));
        if (new_scroll == widget->scroll)
        {
            return 0;
        }
        widget->scroll = new_scroll;
        return 1;
    }

    if (widget->kind == SXGUI_TABS)
    {
        int step = 0;

        if (event->key == SAVANXP_KEY_LEFT)
        {
            step = -1;
        }
        else if (event->key == SAVANXP_KEY_RIGHT)
        {
            step = 1;
        }
        if (step == 0 || widget->item_count <= 0)
        {
            return 0;
        }
        /* No wrap-around: in a row of tabs the end is the end, and jumping from
         * the last to the first confuses more than it helps. */
        {
            int target = sxgui_clamp_int(widget->value + step, 0, widget->item_count - 1);
            if (target == widget->value)
            {
                return 0;
            }
            widget->value = target;
            sxgui_fire(widget, SXGUI_ACTION_CHANGE);
        }
        return 1;
    }

    if (widget->kind == SXGUI_SCROLLBAR)
    {
        int new_value = widget->value;

        switch (event->key)
        {
        case SAVANXP_KEY_UP:
        case SAVANXP_KEY_LEFT:
            new_value -= 1;
            break;
        case SAVANXP_KEY_DOWN:
        case SAVANXP_KEY_RIGHT:
            new_value += 1;
            break;
        case SAVANXP_KEY_PAGE_UP:
            new_value -= widget->page;
            break;
        case SAVANXP_KEY_PAGE_DOWN:
            new_value += widget->page;
            break;
        case SAVANXP_KEY_HOME:
            new_value = widget->range_min;
            break;
        case SAVANXP_KEY_END:
            new_value = widget->range_max;
            break;
        default:
            return 0;
        }
        new_value = sxgui_clamp_int(new_value, widget->range_min, widget->range_max);
        if (new_value == widget->value)
        {
            return 0;
        }
        widget->value = new_value;
        sxgui_fire(widget, SXGUI_ACTION_CHANGE);
        return 1;
    }

    if (widget->kind == SXGUI_TEXTFIELD && widget->edit_buffer != 0 && widget->edit_capacity > 0)
    {
        return sxgui_textfield_key(widget, event);
    }

    if (widget->kind == SXGUI_TEXTEDIT && widget->edit_buffer != 0 && widget->edit_capacity > 0)
    {
        int line;
        int start;
        int line_length;
        int column;

        length = (int)strlen(widget->edit_buffer);
        if (widget->caret < 0)
        {
            widget->caret = 0;
        }
        if (widget->caret > length)
        {
            widget->caret = length;
        }
        sxgui_edit_begin(widget);
        /* Clipboard and undo shortcuts. AltGr arrives as Ctrl+Alt on several layouts,
         * so Ctrl WITHOUT AltGr is required, to avoid swallowing a key the user
         * meant to type. */
        if ((event->modifiers & SAVANXP_KEY_MOD_CTRL) != 0 &&
            (event->modifiers & SAVANXP_KEY_MOD_ALT_GR) == 0)
        {
            int done = 0;

            switch (event->ascii)
            {
            case 'c':
            case 'C':
                done = sxgui_sel_copy(widget);
                break;
            case 'x':
            case 'X':
                if (sxgui_sel_copy(widget) && sxgui_sel_delete(widget))
                {
                    sxgui_textedit_reveal_caret(widget);
                    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                }
                done = 1;
                break;
            case 'v':
            case 'V':
                if (sxgui_sel_paste(widget, 0))
                {
                    sxgui_textedit_reveal_caret(widget);
                    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                }
                done = 1;
                break;
            case 'a':
            case 'A':
                widget->sel_anchor = 0;
                widget->caret = length;
                sxgui_textedit_reveal_caret(widget);
                done = 1;
                break;
            case 'z':
            case 'Z':
            case 'y':
            case 'Y':
            {
                /* Ctrl+Shift+Z redoes too. */
                int redo = event->ascii == 'y' || event->ascii == 'Y' ||
                    (event->modifiers & SAVANXP_KEY_MOD_SHIFT) != 0;
                if (sxgui_edit_replay(widget, redo ? 1 : -1))
                {
                    sxgui_textedit_reveal_caret(widget);
                    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                }
                done = 1;
                break;
            }
            default:
                break;
            }
            /* Any Ctrl+printable is consumed even when unhandled: without
             * this a Ctrl+B would end up typing a 'b' into the document. */
            if (done || sxgui_types_text(event))
            {
                return 1;
            }
        }

        /* Editing with something selected replaces it, as any editor does.
         * Deleting changes the length, so everything derived from it has to be
         * recomputed. */
        if (sxgui_sel_active(widget))
        {
            int destructive =
                event->key == SAVANXP_KEY_BACKSPACE ||
                event->key == SAVANXP_KEY_DELETE ||
                event->key == SAVANXP_KEY_ENTER ||
                sxgui_types_text(event);

            if (destructive)
            {
                sxgui_sel_delete(widget);
                length = (int)strlen(widget->edit_buffer);
                sxgui_textedit_reveal_caret(widget);
                sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                /* Backspace and Delete are done: deleting the selection IS
                 * the operation. Enter and the printables carry on, to be
                 * inserted where the caret ended up. */
                if (event->key == SAVANXP_KEY_BACKSPACE || event->key == SAVANXP_KEY_DELETE)
                {
                    return 1;
                }
            }
        }

        /* Shift + movement extends; plain movement collapses. It is decided
         * before moving because the anchor has to stay where the caret WAS. */
        switch (event->key)
        {
        case SAVANXP_KEY_LEFT:
        case SAVANXP_KEY_RIGHT:
        case SAVANXP_KEY_UP:
        case SAVANXP_KEY_DOWN:
        case SAVANXP_KEY_HOME:
        case SAVANXP_KEY_END:
        case SAVANXP_KEY_PAGE_UP:
        case SAVANXP_KEY_PAGE_DOWN:
            sxgui_sel_begin_move(widget, (event->modifiers & SAVANXP_KEY_MOD_SHIFT) != 0);
            break;
        default:
            /* A stale anchor over a buffer that was just edited can paint
             * a phantom selection. */
            sxgui_sel_clear(widget);
            break;
        }

        line = sxgui_textedit_caret_line(widget->edit_buffer, widget->caret);
        start = sxgui_textedit_line_start(widget->edit_buffer, line);
        line_length = sxgui_textedit_line_length(widget->edit_buffer, start);
        column = widget->caret - start;

        switch (event->key)
        {
        case SAVANXP_KEY_LEFT:
            if (widget->caret > 0)
            {
                widget->caret = sxgui_utf8_prev(widget->edit_buffer, widget->caret);
                sxgui_textedit_reveal_caret(widget);
                return 1;
            }
            return 0;
        case SAVANXP_KEY_RIGHT:
            if (widget->caret < length)
            {
                widget->caret = sxgui_utf8_next(widget->edit_buffer, widget->caret, length);
                sxgui_textedit_reveal_caret(widget);
                return 1;
            }
            return 0;
        case SAVANXP_KEY_UP:
        case SAVANXP_KEY_DOWN:
        {
            /* Up and down keep the column as far as the target line
             * reaches, as any editor does. */
            int target = event->key == SAVANXP_KEY_UP ? line - 1 : line + 1;
            int target_start;
            int target_length;

            if (target < 0 || target > sxgui_textedit_line_count(widget->edit_buffer) - 1)
            {
                return 0;
            }
            target_start = sxgui_textedit_line_start(widget->edit_buffer, target);
            target_length = sxgui_textedit_line_length(widget->edit_buffer, target_start);
            widget->caret = sxgui_utf8_floor(
                widget->edit_buffer, target_start + (column < target_length ? column : target_length));
            sxgui_textedit_reveal_caret(widget);
            return 1;
        }
        case SAVANXP_KEY_HOME:
            widget->caret = start;
            sxgui_textedit_reveal_caret(widget);
            return 1;
        case SAVANXP_KEY_END:
            widget->caret = start + line_length;
            sxgui_textedit_reveal_caret(widget);
            return 1;
        case SAVANXP_KEY_PAGE_UP:
        case SAVANXP_KEY_PAGE_DOWN:
        {
            int step = sxgui_textedit_visible_rows(widget);
            int target = event->key == SAVANXP_KEY_PAGE_UP ? line - step : line + step;
            int target_start;
            int target_length;

            if (target < 0)
            {
                target = 0;
            }
            if (target > sxgui_textedit_line_count(widget->edit_buffer) - 1)
            {
                target = sxgui_textedit_line_count(widget->edit_buffer) - 1;
            }
            target_start = sxgui_textedit_line_start(widget->edit_buffer, target);
            target_length = sxgui_textedit_line_length(widget->edit_buffer, target_start);
            widget->caret = sxgui_utf8_floor(
                widget->edit_buffer, target_start + (column < target_length ? column : target_length));
            sxgui_textedit_reveal_caret(widget);
            return 1;
        }
        case SAVANXP_KEY_BACKSPACE:
            if (widget->caret > 0)
            {
                int before = sxgui_utf8_prev(widget->edit_buffer, widget->caret);
                sxgui_edit_remove(widget, before, widget->caret, 1, before);
                widget->caret = before;
                sxgui_textedit_reveal_caret(widget);
                sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                return 1;
            }
            return 0;
        case SAVANXP_KEY_DELETE:
            if (widget->caret < length)
            {
                sxgui_edit_remove(
                    widget, widget->caret, sxgui_utf8_next(widget->edit_buffer, widget->caret, length), 1,
                    widget->caret);
                sxgui_textedit_reveal_caret(widget);
                sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                return 1;
            }
            return 0;
        default:
            break;
        }

        /* Enter splits the line; the other printables are inserted. Both are
         * the same operation on the buffer. */
        {
            int inserted = 0;
            char typed[4];
            int typed_length = 0;
            if (event->key == SAVANXP_KEY_ENTER)
            {
                inserted = '\n';
            }
            else
            {
                typed_length = sxgui_key_text(event, typed);
                inserted = typed_length > 0 ? event->ascii : 0;
            }
            if (inserted != 0)
            {
                /* Enter closes the run, so each line undoes on its own. With
                 * AUTO_INDENT it carries the line's leading blanks (as far as
                 * the caret) into the new line, in the same step. A full
                 * buffer still consumes the key, so it does not fall through
                 * to the app's global handler (ESC-to-close...). */
                char text[128];
                int count = 1;

                text[0] = (char)inserted;
                if (typed_length > 0)
                {
                    memcpy(text, typed, (size_t)typed_length);
                    count = typed_length;
                }
                if (inserted == '\n' && (widget->edit_flags & SXGUI_TEXTEDIT_AUTO_INDENT) != 0)
                {
                    int at = start;
                    while (at < widget->caret && count < (int)sizeof(text) &&
                           (widget->edit_buffer[at] == ' ' || widget->edit_buffer[at] == '\t'))
                    {
                        text[count++] = widget->edit_buffer[at++];
                    }
                }
                count = sxgui_edit_insert(widget, widget->caret, text, count, inserted != '\n');
                if (count > 0)
                {
                    widget->caret += count;
                    sxgui_textedit_reveal_caret(widget);
                    sxgui_fire(widget, SXGUI_ACTION_CHANGE);
                }
                return 1;
            }
        }
        return 0;
    }

    return 0;
}

/* ---- setup & constructors ----------------------------------------------- */

void sxgui_context_init(
    struct sxgui_context *ctx,
    uint32_t *pixels,
    const struct savanxp_fb_info *info,
    struct sxgui_widget *widgets,
    int widget_count)
{
    if (ctx == 0)
    {
        return;
    }
    memset(ctx, 0, sizeof(*ctx));
    sx_bitmap_wrap(&ctx->target, pixels, info, SX_PIXEL_FORMAT_BGRX8888);
    sx_painter_init(&ctx->painter, &ctx->target);
    ctx->widgets = widgets;
    ctx->widget_count = widget_count;
    ctx->focus_index = -1;
    ctx->capture_index = -1;
    ctx->last_click_index = -1;
    ctx->popup_owner = -1;
    ctx->context_menu_hot = -1;
    ctx->completion_owner = -1;
    ctx->completion_hot = -1;
}

void sxgui_context_retarget(struct sxgui_context *ctx, uint32_t *pixels, const struct savanxp_fb_info *info)
{
    if (ctx == 0)
    {
        return;
    }
    sx_bitmap_wrap(&ctx->target, pixels, info, SX_PIXEL_FORMAT_BGRX8888);
    sx_painter_init(&ctx->painter, &ctx->target);
}

static struct sxgui_widget sxgui_make(int kind, struct sx_rect rect, const char *text)
{
    struct sxgui_widget widget;
    memset(&widget, 0, sizeof(widget));
    widget.kind = kind;
    widget.rect = rect;
    widget.text = text;
    widget.flags = SXGUI_FLAG_VISIBLE;
    /* The memset would leave sel_anchor at 0, which would mean "selected from
     * the start of the buffer" instead of "no selection". */
    widget.sel_anchor = -1;
    return widget;
}

struct sxgui_widget sxgui_label(struct sx_rect rect, const char *text)
{
    return sxgui_make(SXGUI_LABEL, rect, text);
}

struct sxgui_widget sxgui_button(struct sx_rect rect, const char *text, void (*on_action)(struct sxgui_widget *, void *), void *user)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_BUTTON, rect, text);
    widget.on_action = on_action;
    widget.user = user;
    return widget;
}

struct sxgui_widget sxgui_toolbar_button(
    struct sx_rect rect, const char *text, const struct sx_bitmap *const *icons,
    void (*on_action)(struct sxgui_widget *, void *), void *user)
{
    struct sxgui_widget widget = sxgui_button(rect, text, on_action, user);
    widget.flags |= SXGUI_FLAG_TOOLBAR;
    widget.item_icons = icons;
    return widget;
}

struct sxgui_widget sxgui_separator(struct sx_rect rect)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_LABEL, rect, 0);
    widget.flags |= SXGUI_FLAG_SEPARATOR;
    return widget;
}

struct sxgui_widget sxgui_checkbox(struct sx_rect rect, const char *text, int checked)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_CHECKBOX, rect, text);
    widget.value = checked ? 1 : 0;
    return widget;
}

struct sxgui_widget sxgui_listbox(struct sx_rect rect, const char *const *items, int item_count)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_LISTBOX, rect, 0);
    widget.items = items;
    widget.item_count = item_count;
    return widget;
}

struct sxgui_widget sxgui_iconview(struct sx_rect rect, const char *const *items, int item_count)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_ICONVIEW, rect, 0);
    widget.items = items;
    widget.item_count = item_count;
    return widget;
}

struct sx_rect sxgui_iconview_item_rect(const struct sxgui_widget *widget, int index)
{
    if (widget == 0 || widget->kind != SXGUI_ICONVIEW || index < 0 || index >= widget->item_count)
    {
        return sx_rect_make(0, 0, 0, 0);
    }
    return sxgui_iconview_cell(widget, index);
}

struct sxgui_widget sxgui_textfield(struct sx_rect rect, char *edit_buffer, int edit_capacity)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_TEXTFIELD, rect, 0);
    widget.edit_buffer = edit_buffer;
    widget.edit_capacity = edit_capacity;
    if (edit_buffer != 0)
    {
        widget.caret = (int)strlen(edit_buffer);
    }
    return widget;
}

struct sxgui_widget sxgui_scrollbar(struct sx_rect rect, int range_min, int range_max, int page, int value)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_SCROLLBAR, rect, 0);
    widget.range_min = range_min;
    widget.range_max = range_max >= range_min ? range_max : range_min;
    widget.page = page > 0 ? page : 1;
    widget.value = sxgui_clamp_int(value, widget.range_min, widget.range_max);
    return widget;
}

struct sxgui_widget sxgui_groupbox(struct sx_rect rect, const char *text)
{
    return sxgui_make(SXGUI_GROUPBOX, rect, text);
}

struct sxgui_widget sxgui_radio(struct sx_rect rect, const char *text, int group, int checked)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_RADIO, rect, text);
    widget.group = group;
    widget.value = checked ? 1 : 0;
    return widget;
}

struct sxgui_widget sxgui_combobox(struct sx_rect rect, const char *const *items, int item_count, int selected)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_COMBOBOX, rect, 0);
    widget.items = items;
    widget.item_count = item_count;
    widget.value = sxgui_clamp_int(selected, 0, item_count > 0 ? item_count - 1 : 0);
    return widget;
}

struct sxgui_widget sxgui_tabs(struct sx_rect rect, const char *const *labels, int label_count, int selected)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_TABS, rect, 0);
    widget.items = labels;
    widget.item_count = label_count;
    widget.value = sxgui_clamp_int(selected, 0, label_count > 0 ? label_count - 1 : 0);
    return widget;
}

struct sxgui_widget sxgui_textview(struct sx_rect rect, const char *const *lines, int line_count)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_TEXTVIEW, rect, 0);
    widget.items = lines;
    widget.item_count = line_count;
    return widget;
}

void sxgui_focus(struct sxgui_context *ctx, int index)
{
    if (ctx == 0 || index < -1 || index >= ctx->widget_count)
    {
        return;
    }
    sxgui_set_focus(ctx, index);
}

int sxgui_textedit_has_selection(const struct sxgui_widget *widget)
{
    if (widget == 0 || widget->edit_buffer == 0 ||
        (widget->kind != SXGUI_TEXTEDIT && widget->kind != SXGUI_TEXTFIELD))
    {
        return 0;
    }
    return sxgui_sel_active(widget);
}

int sxgui_textedit_copy(struct sxgui_widget *widget)
{
    if (!sxgui_textedit_has_selection(widget))
    {
        return 0;
    }
    return sxgui_sel_copy(widget);
}

int sxgui_textedit_cut(struct sxgui_widget *widget)
{
    if (!sxgui_textedit_has_selection(widget))
    {
        return 0;
    }
    if (!sxgui_sel_copy(widget))
    {
        return 0;
    }
    sxgui_edit_begin(widget);
    return sxgui_sel_delete(widget);
}

int sxgui_textedit_paste(struct sxgui_widget *widget)
{
    if (widget == 0 || widget->edit_buffer == 0 ||
        (widget->kind != SXGUI_TEXTEDIT && widget->kind != SXGUI_TEXTFIELD))
    {
        return 0;
    }
    sxgui_edit_begin(widget);
    return sxgui_sel_paste(widget, widget->kind == SXGUI_TEXTFIELD);
}

int sxgui_textedit_document(struct sxgui_widget *widget, const char *text)
{
    struct sxgui_textedit_state *state;
    int length;
    int capacity = 256;
    char *buffer;

    if (widget == 0 || widget->kind != SXGUI_TEXTEDIT)
    {
        return -1;
    }
    if (text == 0)
    {
        text = "";
    }
    length = (int)strlen(text);
    if (length >= 0x40000000)
    {
        return -1;
    }
    while (capacity <= length)
    {
        capacity *= 2;
    }
    buffer = (char *)malloc((size_t)capacity);
    if (buffer == 0)
    {
        return -1;
    }
    state = widget->edit_state;
    if (state == 0)
    {
        state = (struct sxgui_textedit_state *)malloc(sizeof(*state));
        if (state == 0)
        {
            free(buffer);
            return -1;
        }
        memset(state, 0, sizeof(*state));
    }
    else
    {
        sxgui_undo_free_from(state, 0);
        free(state->buffer);
    }
    memcpy(buffer, text, (size_t)length + 1);
    state->buffer = buffer;
    state->capacity = capacity;
    state->run_caret = -1;
    widget->edit_state = state;
    widget->edit_buffer = buffer;
    widget->edit_capacity = capacity;
    widget->caret = 0;
    widget->sel_anchor = -1;
    widget->scroll = 0;
    widget->value = 0;
    widget->modified = 0;
    return 0;
}

void sxgui_textedit_release(struct sxgui_widget *widget)
{
    if (widget == 0 || widget->edit_state == 0)
    {
        return;
    }
    sxgui_undo_free_from(widget->edit_state, 0);
    free(widget->edit_state->records);
    free(widget->edit_state->buffer);
    free(widget->edit_state);
    widget->edit_state = 0;
    widget->edit_buffer = 0;
    widget->edit_capacity = 0;
    widget->caret = 0;
    widget->sel_anchor = -1;
}

int sxgui_textedit_undo(struct sxgui_widget *widget)
{
    if (!sxgui_edit_replay(widget, -1))
    {
        return 0;
    }
    sxgui_textedit_reveal_caret(widget);
    return 1;
}

int sxgui_textedit_redo(struct sxgui_widget *widget)
{
    if (!sxgui_edit_replay(widget, 1))
    {
        return 0;
    }
    sxgui_textedit_reveal_caret(widget);
    return 1;
}

int sxgui_textedit_can_undo(const struct sxgui_widget *widget)
{
    return widget != 0 && widget->edit_state != 0 && widget->edit_state->done > 0;
}

int sxgui_textedit_can_redo(const struct sxgui_widget *widget)
{
    return widget != 0 && widget->edit_state != 0 &&
        widget->edit_state->done < widget->edit_state->count;
}

int sxgui_textedit_replace(struct sxgui_widget *widget, int start, int end, const char *text)
{
    int length;
    int count = text != 0 ? (int)strlen(text) : 0;
    int put;

    if (widget == 0 || widget->kind != SXGUI_TEXTEDIT || widget->edit_buffer == 0)
    {
        return 0;
    }
    length = (int)strlen(widget->edit_buffer);
    start = start < 0 ? 0 : start > length ? length : start;
    end = end < start ? start : end > length ? length : end;
    sxgui_edit_begin(widget);
    sxgui_edit_remove(widget, start, end, 0, start);
    put = count > 0 ? sxgui_edit_insert(widget, start, text, count, 0) : 0;
    widget->caret = start + (put > 0 ? put : 0);
    widget->sel_anchor = -1;
    sxgui_textedit_reveal_caret(widget);
    return put == count;
}

int sxgui_textedit_line_at(const struct sxgui_widget *widget, int x, int y, int *in_marks)
{
    struct sx_rect inner;
    int line;

    if (in_marks != 0)
    {
        *in_marks = 0;
    }
    if (widget == 0 || widget->kind != SXGUI_TEXTEDIT || widget->edit_buffer == 0)
    {
        return -1;
    }
    inner = sxgui_textedit_inner(widget);
    if (x < inner.x || y < inner.y || x >= inner.x + inner.width || y >= inner.y + inner.height)
    {
        return -1;
    }
    line = widget->value + (y - inner.y) / sxgui_row_height();
    if (line >= sxgui_textedit_line_count(widget->edit_buffer))
    {
        return -1;
    }
    if (in_marks != 0)
    {
        *in_marks = widget->edit_marks != 0 && x < inner.x + SXGUI_GUTTER_MARK_WIDTH;
    }
    return line;
}

void sxgui_textedit_set_caret(struct sxgui_widget *widget, int position)
{
    int length;

    if (widget == 0 || widget->kind != SXGUI_TEXTEDIT || widget->edit_buffer == 0)
    {
        return;
    }
    length = (int)strlen(widget->edit_buffer);
    widget->caret = position < 0 ? 0 : position > length ? length : position;
    widget->sel_anchor = -1;
    sxgui_textedit_reveal_caret(widget);
}

void sxgui_textedit_select_all(struct sxgui_widget *widget)
{
    if (widget == 0 || widget->edit_buffer == 0 ||
        (widget->kind != SXGUI_TEXTEDIT && widget->kind != SXGUI_TEXTFIELD))
    {
        return;
    }
    widget->sel_anchor = 0;
    widget->caret = (int)strlen(widget->edit_buffer);
}

struct sxgui_widget sxgui_textedit(struct sx_rect rect, char *buffer, int capacity)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_TEXTEDIT, rect, 0);
    widget.edit_buffer = buffer;
    widget.edit_capacity = capacity;
    return widget;
}

struct sxgui_widget sxgui_propgrid(struct sx_rect rect, struct sxgui_property *properties, int count)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_PROPGRID, rect, 0);
    widget.properties = properties;
    widget.property_count = properties != 0 && count > 0 ? count : 0;
    widget.value = widget.property_count > 0 ? 0 : -1;
    return widget;
}

int sxgui_propgrid_commit(struct sxgui_widget *widget)
{
    if (widget == 0 || widget->kind != SXGUI_PROPGRID)
    {
        return 0;
    }
    return sxgui_propgrid_end_edit(widget, 1);
}

struct sxgui_widget sxgui_trackbar(struct sx_rect rect, int range_min, int range_max, int value)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_TRACKBAR, rect, 0);
    widget.range_min = range_min;
    widget.range_max = range_max >= range_min ? range_max : range_min;
    widget.page = 1;
    widget.value = sxgui_clamp_int(value, widget.range_min, widget.range_max);
    return widget;
}

struct sxgui_widget sxgui_progress(struct sx_rect rect, int range_min, int range_max, int value)
{
    struct sxgui_widget widget = sxgui_make(SXGUI_PROGRESS, rect, 0);
    widget.range_min = range_min;
    widget.range_max = range_max >= range_min ? range_max : range_min;
    widget.value = sxgui_clamp_int(value, widget.range_min, widget.range_max);
    return widget;
}
