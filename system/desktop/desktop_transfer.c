#include "desktop.h"

#include "shell/file_copy.h"
#include "shell/file_paste.h"
#include "sxn/sxnclip.h"

#include <stdio.h>
#include <string.h>

/*
 * Copying and moving files into a folder of the desktop's
 * (docs/desktop/DESKTOP_ICONS.md, "Cut, Copy and Paste"): what Paste and a
 * drop run, and what an icon dragged off the desktop carries. The copy is the shared engine's (shell/file_copy.h), the
 * formats and the rules of a paste are Files' (shell/file_paste.h), so a
 * paste on the desktop does what a paste in Files does.
 *
 * A transfer runs in the click for up to TRANSFER_DIALOG_DELAY_MS, so a small
 * one never flashes a dialog; then the loop carries it a slice at a time and
 * the progress dialog shows it, in the Start menu's window like the other
 * questions. Closing that window another way (the Start menu opens) leaves
 * the transfer running unseen; only Cancel stops it.
 */

#define TRANSFER_DIALOG_DELAY_MS 500ul
#define TRANSFER_SLICE_MS 40ul
#define TRANSFER_REPAINT_MS 100ul

#define PROGRESS_WIDTH 380
#define PROGRESS_HEIGHT 150
#define PROGRESS_CAPTION_HEIGHT 20
#define PROGRESS_MARGIN 12
#define PROGRESS_ROW 22
#define PROGRESS_BUTTON_WIDTH 84
#define PROGRESS_BUTTON_HEIGHT 24
#define PROGRESS_SCALE 1000

static struct file_copy g_op;
static int g_move;
static int g_ended;
static unsigned long g_started_ms;
static unsigned long g_repaint_ms;
static char g_name[256];        /* what the item is called where it went */
static char g_source_name[256];
static char g_route[FILE_COPY_PATH_CAPACITY + 64];

/* ---- the clipboard ----------------------------------------------------------- */

int desktop_clipboard_put(const char *path, int move)
{
    char list[FILE_PASTE_LIST_CAPACITY];
    struct savanxp_clipboard_entry entries[3];
    const char *effect = move ? "move" : "copy";
    int length = file_paste_list_from_path(path, list, sizeof(list));
    long handle;
    long result;

    if (length < 0)
    {
        return -1;
    }
    memset(entries, 0, sizeof(entries));
    snprintf(entries[0].name, sizeof(entries[0].name), "%s", SAVANXP_CLIPBOARD_URI_LIST);
    entries[0].data = (uint64_t)(uintptr_t)list;
    entries[0].length = (uint32_t)length;
    snprintf(entries[1].name, sizeof(entries[1].name), "%s", SAVANXP_CLIPBOARD_TEXT);
    entries[1].data = (uint64_t)(uintptr_t)path;
    entries[1].length = (uint32_t)strlen(path);
    snprintf(entries[2].name, sizeof(entries[2].name), "%s", FILE_PASTE_DROP_EFFECT);
    entries[2].data = (uint64_t)(uintptr_t)effect;
    entries[2].length = 4u;
    handle = sxn_clipboard_open(1);
    if (handle < 0)
    {
        return -1;
    }
    result = sxn_clipboard_set(handle, entries, 3u);
    (void)sxn_close(handle);
    return result < 0 ? -1 : 0;
}

int desktop_clipboard_source(char *path, size_t capacity, int *move)
{
    char list[FILE_PASTE_LIST_CAPACITY * 2];
    char effect[16];
    uint32_t length = 0;
    uint32_t effect_length = 0;
    long handle = sxn_clipboard_open(0);
    long copied;
    int found;

    if (handle < 0)
    {
        return 0;
    }
    copied = sxn_clipboard_get(handle, SAVANXP_CLIPBOARD_URI_LIST, list, (uint32_t)sizeof(list), &length);
    if (copied <= 0)
    {
        (void)sxn_close(handle);
        return 0;
    }
    if (length > sizeof(list))
    {
        (void)sxn_close(handle);
        return -1;
    }
    found = file_paste_path_from_list(list, length, path, capacity);
    *move = 0;
    if (found > 0 && sxn_clipboard_get(handle, FILE_PASTE_DROP_EFFECT, effect, (uint32_t)sizeof(effect),
                                       &effect_length) > 0)
    {
        *move = file_paste_effect_is_move(effect, effect_length);
    }
    (void)sxn_close(handle);
    return found;
}

uint64_t desktop_clipboard_sequence(void)
{
    struct savanxp_clipboard_info info;
    long handle = sxn_clipboard_open(0);
    long result;

    if (handle < 0)
    {
        return 0;
    }
    result = sxn_clipboard_info(handle, &info);
    (void)sxn_close(handle);
    return result < 0 ? 0 : info.sequence;
}

static void desktop_clipboard_clear(void)
{
    long handle = sxn_clipboard_open(1);

    if (handle >= 0)
    {
        (void)sxn_clipboard_set(handle, 0, 0u);
        (void)sxn_close(handle);
    }
}

/* ---- the drag's store ------------------------------------------------------------
 *
 * A drag carries what Copy carries, in /dev/dragdata
 * (docs/desktop/DRAG_AND_DROP.md): the file's URI and its path as text. */

int desktop_dragdata_put(const char *path)
{
    char list[FILE_PASTE_LIST_CAPACITY];
    struct savanxp_clipboard_entry entries[2];
    int length = file_paste_list_from_path(path, list, sizeof(list));
    long handle;
    long result;

    if (length < 0)
    {
        return -1;
    }
    memset(entries, 0, sizeof(entries));
    snprintf(entries[0].name, sizeof(entries[0].name), "%s", SAVANXP_CLIPBOARD_URI_LIST);
    entries[0].data = (uint64_t)(uintptr_t)list;
    entries[0].length = (uint32_t)length;
    snprintf(entries[1].name, sizeof(entries[1].name), "%s", SAVANXP_CLIPBOARD_TEXT);
    entries[1].data = (uint64_t)(uintptr_t)path;
    entries[1].length = (uint32_t)strlen(path);
    handle = sxn_dragdata_open(1);
    if (handle < 0)
    {
        return -1;
    }
    result = sxn_clipboard_set(handle, entries, 2u);
    (void)sxn_close(handle);
    return result < 0 ? -1 : 0;
}

int desktop_dragdata_has_files(void)
{
    char name[SAVANXP_CLIPBOARD_NAME_CAPACITY];
    long handle = sxn_dragdata_open(0);
    uint32_t index;
    int found = 0;

    if (handle < 0)
    {
        return 0;
    }
    /* The names are enough to answer; the data is read on the drop. */
    for (index = 0; index < SAVANXP_CLIPBOARD_MAX_FORMATS && !found; ++index)
    {
        if (sxn_clipboard_format(handle, index, name, 0) != 0)
        {
            break;
        }
        found = strcmp(name, SAVANXP_CLIPBOARD_URI_LIST) == 0;
    }
    (void)sxn_close(handle);
    return found;
}

int desktop_dragdata_source(char *path, size_t capacity)
{
    char list[FILE_PASTE_LIST_CAPACITY * 2];
    uint32_t length = 0;
    long handle = sxn_dragdata_open(0);
    long copied;

    if (handle < 0)
    {
        return 0;
    }
    copied = sxn_clipboard_get(handle, SAVANXP_CLIPBOARD_URI_LIST, list, (uint32_t)sizeof(list), &length);
    (void)sxn_close(handle);
    if (copied <= 0)
    {
        return 0;
    }
    if (length > sizeof(list))
    {
        return -1;
    }
    return file_paste_path_from_list(list, length, path, capacity);
}

/* ---- the transfer -------------------------------------------------------------- */

int desktop_transfer_running(void)
{
    return file_copy_running(&g_op);
}

const char *desktop_transfer_name(void)
{
    return g_name;
}

static void transfer_run(unsigned long budget_ms)
{
    unsigned long started = desktop_uptime_ms();

    while (file_copy_running(&g_op) && desktop_uptime_ms() - started < budget_ms)
    {
        (void)file_copy_step(&g_op);
    }
}

/* What the person hears once it is over: nothing for a paste that worked,
 * as the Explorer, and a message for one that failed. `close_dialog` is 0
 * when the dialog closes itself (its Cancel). */
static void transfer_finish(int close_dialog)
{
    char line[FILE_COPY_PATH_CAPACITY + 64];

    if (close_dialog && desktop_popup_is_open(DESKTOP_POPUP_PROGRESS))
    {
        desktop_toggle_popup(DESKTOP_POPUP_PROGRESS);
    }
    g_ended = 1;
    switch (g_op.state)
    {
    case FILE_COPY_DONE:
        desktop_log("desktop: %s '%s' as '%s'\n", g_move ? "moved" : "copied", g_source_name, g_name);
        if (g_move)
        {
            /* What was cut is where it belongs now: the clipboard no longer
             * offers it, as in Windows and Files. */
            desktop_clipboard_clear();
        }
        break;
    case FILE_COPY_FAILED:
        desktop_log("desktop: the %s of '%s' failed at %s (%d)\n", g_move ? "move" : "copy", g_source_name,
                    g_op.failed_path, g_op.error);
        snprintf(line, sizeof(line), "Cannot %s '%s': %s.", g_move ? "move" : "copy",
                 file_paste_base_name(g_op.failed_path), strerror(g_op.error));
        desktop_confirm(g_move ? "Error Moving File" : "Error Copying File", line, 0, 0);
        break;
    case FILE_COPY_CANCELLED:
        desktop_log("desktop: the %s of '%s' was cancelled\n", g_move ? "move" : "copy", g_source_name);
        break;
    default:
        break;
    }
}

int desktop_transfer_start(const char *source, const char *folder, int move)
{
    char target[FILE_COPY_PATH_CAPACITY];
    char message[FILE_COPY_PATH_CAPACITY + 64];
    char parent[FILE_COPY_PATH_CAPACITY];
    int result;

    if (file_copy_running(&g_op))
    {
        desktop_confirm("Desktop", "Wait for the copy under way to finish.", 0, 0);
        return -1;
    }
    snprintf(g_source_name, sizeof(g_source_name), "%s", file_paste_base_name(source));
    switch (file_paste_plan(source, folder, move, g_name, sizeof(g_name), target, sizeof(target)))
    {
    case FILE_PASTE_ALREADY_THERE:
        return 1;
    case FILE_PASTE_NO_FREE_NAME:
        desktop_confirm("Desktop", "Cannot find a free name for the copy.", 0, 0);
        return -1;
    case FILE_PASTE_TOO_LONG:
        desktop_confirm("Desktop", "The path is too long.", 0, 0);
        return -1;
    default:
        break;
    }
    g_move = move;
    g_ended = 0;
    g_op.report = 0;
    result = file_copy_begin(&g_op, source, target, move ? FILE_COPY_MOVE : 0);
    if (result < 0)
    {
        file_paste_describe(result, move, g_source_name, g_name, message, sizeof(message));
        desktop_confirm(move ? "Error Moving File" : "Error Copying File", message, 0, 0);
        return -1;
    }
    file_paste_parent(source, parent, sizeof(parent));
    snprintf(g_route, sizeof(g_route), "From '%s' to '%s'", file_paste_base_name(parent),
             file_paste_base_name(folder));
    g_started_ms = desktop_uptime_ms();
    transfer_run(TRANSFER_DIALOG_DELAY_MS);
    if (!file_copy_running(&g_op))
    {
        transfer_finish(1);
        return 0;
    }
    g_repaint_ms = desktop_uptime_ms();
    desktop_toggle_popup(DESKTOP_POPUP_PROGRESS);
    return 0;
}

int desktop_transfer_tick(void)
{
    if (file_copy_running(&g_op))
    {
        unsigned long now;

        transfer_run(TRANSFER_SLICE_MS);
        if (!file_copy_running(&g_op))
        {
            transfer_finish(1);
        }
        else if ((now = desktop_uptime_ms()) - g_repaint_ms >= TRANSFER_REPAINT_MS)
        {
            g_repaint_ms = now;
            desktop_repaint_popup(DESKTOP_POPUP_PROGRESS);
        }
    }
    if (g_ended)
    {
        g_ended = 0;
        return 1;
    }
    return 0;
}

/* Cancel, from the dialog: it closes with the action this returns. */
static uint32_t transfer_cancel(void)
{
    if (file_copy_running(&g_op))
    {
        file_copy_cancel(&g_op);
        transfer_finish(0);
    }
    return DESKTOP_ACTION_CLOSE;
}

/* ---- the progress dialog --------------------------------------------------------- */

static int g_cancel_pressed;
static int g_cancel_hot;
static uint32_t g_last_buttons;

/* Work done and to do in one unit: bytes, and a little for every entry, so
 * a tree of empty files still moves the bar (as Files counts it). */
static unsigned long long transfer_units(unsigned long long bytes, unsigned int items)
{
    return bytes + (unsigned long long)items * 4096ull;
}

static struct sx_rect cancel_rect(void)
{
    return sx_rect_make(PROGRESS_WIDTH - PROGRESS_MARGIN - PROGRESS_BUTTON_WIDTH,
                        PROGRESS_HEIGHT - PROGRESS_MARGIN - PROGRESS_BUTTON_HEIGHT, PROGRESS_BUTTON_WIDTH,
                        PROGRESS_BUTTON_HEIGHT);
}

static int progress_open(void)
{
    g_cancel_pressed = 0;
    g_cancel_hot = 0;
    g_last_buttons = 0;
    return file_copy_running(&g_op) ? 0 : -1;
}

static void progress_close(void)
{
}

static uint32_t progress_pointer(struct desktop_surface *gfx, const struct savanxp_gui_pointer_event *pointer)
{
    uint32_t down = pointer->buttons & ~g_last_buttons;
    uint32_t up = g_last_buttons & ~pointer->buttons;
    int over = sx_rect_contains_point(cancel_rect(), pointer->x, pointer->y);
    uint32_t actions = DESKTOP_ACTION_NONE;

    (void)gfx;
    g_last_buttons = pointer->buttons;
    if (over != g_cancel_hot)
    {
        g_cancel_hot = over;
        actions |= DESKTOP_ACTION_REPAINT;
    }
    if ((down & SAVANXP_MOUSE_BUTTON_LEFT) != 0 && over)
    {
        g_cancel_pressed = 1;
        actions |= DESKTOP_ACTION_REPAINT;
    }
    else if ((up & SAVANXP_MOUSE_BUTTON_LEFT) != 0)
    {
        int pressed = g_cancel_pressed;

        g_cancel_pressed = 0;
        actions |= DESKTOP_ACTION_REPAINT;
        if (pressed && over)
        {
            actions |= transfer_cancel();
        }
    }
    return actions;
}

uint32_t desktop_progress_key(const struct savanxp_input_event *event)
{
    if (event->type == SAVANXP_INPUT_EVENT_KEY_DOWN &&
        (event->key == SAVANXP_KEY_ESC || event->key == SAVANXP_KEY_ENTER || event->key == ' '))
    {
        return transfer_cancel();
    }
    return DESKTOP_ACTION_NONE;
}

static void progress_texts(char *current, size_t current_capacity, char *time_left, size_t time_capacity, int *value)
{
    unsigned long long total = transfer_units(g_op.total_bytes, g_op.total_items);
    unsigned long long done = transfer_units(g_op.done_bytes, g_op.done_items);
    unsigned long elapsed = desktop_uptime_ms() - g_started_ms;

    time_left[0] = '\0';
    *value = 0;
    if (g_op.state == FILE_COPY_COUNTING)
    {
        snprintf(current, current_capacity, "Preparing to %s...", g_move ? "move" : "copy");
        return;
    }
    if (g_op.state == FILE_COPY_REMOVING)
    {
        snprintf(current, current_capacity, "Removing the originals...");
    }
    else
    {
        snprintf(current, current_capacity, "%s", file_paste_base_name(g_op.current));
    }
    done = done > total ? total : done;
    *value = total == 0 ? 0 : (int)(done * PROGRESS_SCALE / total);
    /* An estimate needs something to go on: a second of work and some of it
     * done. */
    if (elapsed >= 1000u && done > 0 && done < total)
    {
        unsigned long long remaining_ms = (unsigned long long)elapsed * (total - done) / done;
        unsigned long seconds = (unsigned long)(remaining_ms / 1000ull) + 1u;

        if (seconds < 60u)
        {
            snprintf(time_left, time_capacity, "%lu Second%s Remaining", seconds, seconds == 1u ? "" : "s");
        }
        else
        {
            unsigned long minutes = (seconds + 59u) / 60u;
            snprintf(time_left, time_capacity, "%lu Minute%s Remaining", minutes, minutes == 1u ? "" : "s");
        }
    }
}

static void progress_paint(struct desktop_surface *gfx)
{
    struct sx_bitmap bitmap;
    struct sx_painter painter;
    struct sx_rect frame = sx_rect_make(0, 0, (int)gfx->info.width, (int)gfx->info.height);
    struct sx_rect button = cancel_rect();
    struct sx_rect bar;
    char current[FILE_COPY_PATH_CAPACITY];
    char time_left[64];
    int text_height = gfx_text_height();
    int top = PROGRESS_CAPTION_HEIGHT + PROGRESS_MARGIN;
    int inner = PROGRESS_WIDTH - PROGRESS_MARGIN * 2;
    int sunken = g_cancel_pressed && g_cancel_hot;
    int value = 0;
    int filled;

    progress_texts(current, sizeof(current), time_left, sizeof(time_left), &value);
    sx_bitmap_wrap(&bitmap, gfx->pixels, &gfx->info, SX_PIXEL_FORMAT_BGRX8888);
    sx_painter_init(&painter, &bitmap);
    sx_painter_fill_rect(&painter, frame, SXGUI_COLOR_FACE);
    desktop_bevel(&painter, frame, 0);
    sx_painter_fill_rect(&painter, sx_rect_make(2, 2, frame.width - 4, PROGRESS_CAPTION_HEIGHT), SXGUI_COLOR_SELECT);
    sx_painter_draw_text(&painter, 6, 2 + (PROGRESS_CAPTION_HEIGHT - text_height) / 2,
                         g_move ? "Moving..." : "Copying...", SXGUI_COLOR_SELECT_TEXT);
    sx_painter_draw_text(&painter, PROGRESS_MARGIN, top, current, SXGUI_COLOR_TEXT);
    sx_painter_draw_text(&painter, PROGRESS_MARGIN, top + PROGRESS_ROW, g_route, SXGUI_COLOR_TEXT);

    /* The bar: sunken, filled with the selection colour as far as it got. */
    bar = sx_rect_make(PROGRESS_MARGIN, top + PROGRESS_ROW * 2, inner, 18);
    sx_painter_fill_rect(&painter, bar, SXGUI_COLOR_FIELD);
    desktop_bevel(&painter, bar, 1);
    filled = (bar.width - 4) * value / PROGRESS_SCALE;
    if (filled > 0)
    {
        sx_painter_fill_rect(&painter, sx_rect_make(bar.x + 2, bar.y + 2, filled, bar.height - 4), SXGUI_COLOR_SELECT);
    }

    sx_painter_draw_text(&painter, PROGRESS_MARGIN, button.y + (button.height - text_height) / 2, time_left,
                         SXGUI_COLOR_TEXT);
    sx_painter_fill_rect(&painter, button, SXGUI_COLOR_FACE);
    /* Cancel is the default button: Enter, Space and Esc press it. */
    sx_painter_fill_rect(&painter, sx_rect_make(button.x - 1, button.y - 1, button.width + 2, 1), SXGUI_COLOR_TEXT);
    sx_painter_fill_rect(&painter, sx_rect_make(button.x - 1, button.y + button.height, button.width + 2, 1),
                         SXGUI_COLOR_TEXT);
    sx_painter_fill_rect(&painter, sx_rect_make(button.x - 1, button.y, 1, button.height), SXGUI_COLOR_TEXT);
    sx_painter_fill_rect(&painter, sx_rect_make(button.x + button.width, button.y, 1, button.height), SXGUI_COLOR_TEXT);
    desktop_bevel(&painter, button, sunken);
    sx_painter_draw_text(&painter, button.x + (button.width - gfx_text_width("Cancel")) / 2 + (sunken ? 1 : 0),
                         button.y + (button.height - text_height) / 2 + (sunken ? 1 : 0), "Cancel", SXGUI_COLOR_TEXT);
}

const struct desktop_popup_ops desktop_progress_ops = {
    PROGRESS_WIDTH,
    PROGRESS_HEIGHT,
    0,
    progress_open,
    progress_close,
    progress_pointer,
    0,
    progress_paint,
    1,
    0,
    0,
};
