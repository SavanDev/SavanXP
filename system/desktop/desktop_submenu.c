#include "desktop.h"

#include "shell/desktop_icons.h"
#include "shell/progman_registry.h"
#include "shell/shell_io.h"
#include "shell/shortcut.h"
#include "shell/start_pins.h"
#include "start_logo.h"

#include <stdio.h>

/*
 * The Start menu's two-level cascade (docs/desktop/START_MENU.md):
 *
 *   level 1 (DESKTOP_POPUP_SUBMENU, window id 3):
 *     Programs lists every progman group except Settings as a folder row that
 *     opens level 2 to the right. Settings lists Screen Capture and the
 *     Settings group's items directly.
 *
 *   level 2 (DESKTOP_POPUP_SUBMENU_GROUP, window id 4):
 *     Lists the items of the selected Programs group.
 *
 * The catalog is kept between openings and rebuilt only when
 * progman_registry_disk_signature() says the disk under it changed: building
 * it reads every binary in /bin. What does not fit on the screen scrolls with
 * the wheel or, as in Windows 98, by resting the pointer on the arrow strips
 * the list grows at its top and bottom when it overflows.
 *
 * Launching a program closes the whole menu stack. Resting on a group row in
 * level 1 opens its level-2 cascade after SUBMENU_CASCADE_DELAY_MS, or at once
 * on a click. While the pointer is inside a cascade its parent row stays lit.
 *
 * A right click on a program opens its context menu where it was, over the
 * cascade (DESKTOP_WINDOW_CONTEXT_OVER), leaving the Start menu and open
 * cascades behind it with the row lit, as in Windows XP: Open, Pin to Start
 * Menu and Send To Desktop. While it is open neither cascade follows the
 * pointer; a press on either only closes the context menu.
 */

#define SUBMENU_MARGIN 2
#define SUBMENU_ROW_HEIGHT 22
#define SUBMENU_ICON_SIZE 16
#define SUBMENU_ICON_GAP 6
/* Room right of the longest name, as a Windows menu leaves. Group menus carry
 * a cascade arrow on the right, so they reserve extra space for it. */
#define SUBMENU_TEXT_PAD 18
#define SUBMENU_ARROW_PAD 24
#define SUBMENU_MIN_WIDTH 140
#define SUBMENU_MAX_WIDTH 320
#define SUBMENU_MAX_ROWS (PROGMAN_MAX_GROUPS + PROGMAN_MAX_ITEMS + 1)
/* The arrow strips of an overflowing list, and how fast resting on one
 * scrolls it: 8 pixels every 40 ms, a row in about a tenth of a second. */
#define SUBMENU_SCROLL_STRIP_HEIGHT 12
#define SUBMENU_SCROLL_STEP 8
#define SUBMENU_SCROLL_INTERVAL_MS 40ul
/* Same default hover delay as desktop_startmenu.c. */
#define SUBMENU_CASCADE_DELAY_MS 400ul
#define SUBMENU_ARROW_NONE (-1)
#define SUBMENU_ARROW_UP 0
#define SUBMENU_ARROW_DOWN 1

#define SUBMENU_ROW_GROUP 0
#define SUBMENU_ROW_ITEM 1
#define SUBMENU_ROW_CAPTURE 2

/* The progman group whose items Settings lists; every other group is a
 * Programs group. */
#define SUBMENU_SETTINGS_GROUP "Settings"

struct submenu_row
{
    int kind;
    int group;
    int item;
};

/* A selection closes Start after the cascade has detached. */
enum submenu_selection
{
    SUBMENU_SELECTION_NONE,
    SUBMENU_SELECTION_PROGRAM,
    SUBMENU_SELECTION_CAPTURE,
};

struct submenu_state
{
    int level;
    enum desktop_popup popup;
    struct submenu_row rows[SUBMENU_MAX_ROWS];
    int row_count;
    int width;
    int height;
    /* Where the rows scroll: the view minus the arrow strips, if any. */
    int list_y;
    int list_height;
    int scroll;
    /* The arrow strip the pointer rests on, and when it scrolls next. */
    int hot_arrow;
    unsigned long next_scroll_ms;
    int hot_row;
    int pressed_row;
    int right_pressed_row;
    uint32_t last_buttons;
    enum submenu_selection selection;
    /* Level 1 only: the group row whose level-2 cascade is open, and the one
     * it switches to once child_due_ms passes (-1 = closed). */
    int open_child_row;
    int pending_child_row;
    unsigned long child_due_ms;
};

static struct submenu_state g_levels[2] = {
    {.level = 0, .popup = DESKTOP_POPUP_SUBMENU},
    {.level = 1, .popup = DESKTOP_POPUP_SUBMENU_GROUP},
};

static int g_source = DESKTOP_SUBMENU_PROGRAMS;
static int g_selected_group = -1;

/* The program whose context menu is open, kept by path since the catalog may
 * be rebuilt under it. */
static char g_menu_path[PROGMAN_PATH_CAPACITY];
static uint32_t g_menu_launch_flags = 0;

#define SUBMENU_CMD_OPEN 1
#define SUBMENU_CMD_PIN 2
#define SUBMENU_CMD_DESKTOP 3

static const struct sxgui_menu_item k_program_items[] = {
    {"Open", SUBMENU_CMD_OPEN, 0},
    {0, 0, 0},
    {"Pin to Start Menu", SUBMENU_CMD_PIN, 0},
    {"Send To Desktop", SUBMENU_CMD_DESKTOP, 0},
};

static const struct sxgui_menu k_program_menu = {
    "Program",
    k_program_items,
    (int)(sizeof(k_program_items) / sizeof(k_program_items[0])),
};

/* The catalog, and the disk signature taken right after building it. */
static int g_catalog_built = 0;
static uint32_t g_catalog_signature = 0;

static int path_is_launchable(const char *path)
{
    struct shell_io_info info;

    if (path == 0 || path[0] == '\0')
    {
        return 0;
    }
    return shell_io_query(path, &info) == 0;
}

/* The same stages, in the same order, as progman.c:build_catalog (see
 * progman_registry.h). Rebuilds only when the disk changed since last time. */
void desktop_submenu_refresh_catalog(void)
{
    if (g_catalog_built && progman_registry_disk_signature() == g_catalog_signature)
    {
        return;
    }
    (void)progman_registry_load_file();
    (void)progman_registry_prune_missing(path_is_launchable);
    (void)progman_registry_scan_programs(path_is_launchable);
    if (progman_item_count() == 0)
    {
        progman_registry_load_defaults();
        (void)progman_registry_prune_missing(path_is_launchable);
    }
    (void)progman_registry_apply_sxe();
    g_catalog_signature = progman_registry_disk_signature();
    g_catalog_built = 1;
}

static int group_is_settings(const struct progman_group *group)
{
    return group != 0 && strcmp(group->name, SUBMENU_SETTINGS_GROUP) == 0;
}

static int group_in_source(const struct progman_group *group, int source)
{
    return source == DESKTOP_SUBMENU_SETTINGS ? group_is_settings(group) : !group_is_settings(group);
}

/* Programs lists each non-Settings group as a cascading folder row. Settings
 * lists Screen Capture and the Settings group's items directly. */
static int build_rows(int source, struct submenu_row *rows, int capacity)
{
    int count = 0;
    int group;
    int item;

    if (source == DESKTOP_SUBMENU_SETTINGS)
    {
        if (capacity > 0)
        {
            rows[count++] = (struct submenu_row){SUBMENU_ROW_CAPTURE, -1, -1};
        }
        for (group = 0; group < progman_group_count(); ++group)
        {
            const struct progman_group *info = progman_group_at(group);

            if (info == 0 || !group_in_source(info, source) || info->item_count == 0)
            {
                continue;
            }
            for (item = 0; item < info->item_count && count < capacity; ++item)
            {
                if (progman_group_item_at(group, item) == 0)
                {
                    break;
                }
                rows[count].kind = SUBMENU_ROW_ITEM;
                rows[count].group = group;
                rows[count].item = item;
                ++count;
            }
        }
        return count;
    }

    for (group = 0; group < progman_group_count() && count < capacity; ++group)
    {
        const struct progman_group *info = progman_group_at(group);

        if (info == 0 || !group_in_source(info, source) || info->item_count == 0)
        {
            continue;
        }
        rows[count].kind = SUBMENU_ROW_GROUP;
        rows[count].group = group;
        rows[count].item = -1;
        ++count;
    }
    return count;
}

static int build_group_rows(int group_index, struct submenu_row *rows, int capacity)
{
    const struct progman_group *info;
    int count = 0;
    int item;

    if (group_index < 0 || group_index >= progman_group_count())
    {
        return 0;
    }
    info = progman_group_at(group_index);
    if (info == 0)
    {
        return 0;
    }
    for (item = 0; item < info->item_count && count < capacity; ++item)
    {
        if (progman_group_item_at(group_index, item) == 0)
        {
            break;
        }
        rows[count].kind = SUBMENU_ROW_ITEM;
        rows[count].group = group_index;
        rows[count].item = item;
        ++count;
    }
    return count;
}

int desktop_submenu_is_empty(int source)
{
    struct submenu_row probe[1];

    return build_rows(source, probe, 1) == 0;
}

void desktop_submenu_select(int source)
{
    g_source = source == DESKTOP_SUBMENU_SETTINGS ? DESKTOP_SUBMENU_SETTINGS : DESKTOP_SUBMENU_PROGRAMS;
}

void desktop_submenu_select_group(int group_index)
{
    g_selected_group = group_index;
}

int desktop_submenu_source(void)
{
    return g_source;
}

static int content_height(const struct submenu_state *state)
{
    return state->row_count * SUBMENU_ROW_HEIGHT;
}

static int row_top(const struct submenu_state *state, int index)
{
    (void)state;
    return index * SUBMENU_ROW_HEIGHT;
}

static const struct progman_item *row_program(const struct submenu_row *row)
{
    return row->kind == SUBMENU_ROW_ITEM ? progman_group_item_at(row->group, row->item) : 0;
}

static const char *row_label(const struct submenu_row *row)
{
    if (row->kind == SUBMENU_ROW_GROUP)
    {
        const struct progman_group *group = progman_group_at(row->group);

        return (group != 0 && group->name[0] != '\0') ? group->name : "Programs";
    }
    if (row->kind == SUBMENU_ROW_CAPTURE)
    {
        return "Screen Capture";
    }
    const struct progman_item *item = row_program(row);
    return item != 0 ? item->name : "";
}

/* The view is the whole inside of the frame: no banner, no footer. */
static int view_height(const struct submenu_state *state)
{
    return state->height - SUBMENU_MARGIN * 2;
}

static int overflows(const struct submenu_state *state)
{
    return content_height(state) > view_height(state);
}

static int max_scroll(const struct submenu_state *state)
{
    int overflow = content_height(state) - state->list_height;

    return overflow > 0 ? overflow : 0;
}

/* The program's context menu is open over a cascade. */
static int program_menu_open(void)
{
    return desktop_popup_is_open(DESKTOP_POPUP_CONTEXT_MENU);
}

static void clear_level_hover(struct submenu_state *state)
{
    state->hot_arrow = SUBMENU_ARROW_NONE;
    if (!program_menu_open() && state->hot_row >= 0)
    {
        state->hot_row = -1;
        desktop_repaint_popup(state->popup);
    }
}

void desktop_submenu_parent_entered(void)
{
    g_levels[0].pending_child_row = g_levels[0].open_child_row;
    clear_level_hover(&g_levels[0]);
    clear_level_hover(&g_levels[1]);
}

static void level1_child_entered(void)
{
    desktop_startmenu_submenu_entered();
    g_levels[0].pending_child_row = g_levels[0].open_child_row;
    clear_level_hover(&g_levels[0]);
}

static void level1_child_closed(void)
{
    if (g_levels[0].open_child_row != -1)
    {
        g_levels[0].open_child_row = -1;
        desktop_repaint_popup(DESKTOP_POPUP_SUBMENU);
    }
    g_levels[0].pending_child_row = -1;
}

static void level1_apply_child(int row)
{
    struct submenu_state *state = &g_levels[0];
    int origin_x;
    int origin_y;
    int row_y;

    if (row == state->open_child_row)
    {
        state->pending_child_row = state->open_child_row;
        return;
    }
    if (row < 0 || row >= state->row_count || state->rows[row].kind != SUBMENU_ROW_GROUP)
    {
        desktop_close_submenu_group();
        state->open_child_row = -1;
        state->pending_child_row = -1;
        return;
    }
    if (desktop_popup_origin(DESKTOP_POPUP_SUBMENU, &origin_x, &origin_y) != 0)
    {
        return;
    }
    row_y = origin_y + state->list_y + row_top(state, row) - state->scroll - SUBMENU_MARGIN;
    desktop_submenu_select_group(state->rows[row].group);
    desktop_open_submenu_group(origin_x, state->width, row_y);
    state->open_child_row = desktop_popup_is_open(DESKTOP_POPUP_SUBMENU_GROUP) ? row : -1;
    state->pending_child_row = state->open_child_row;
}

static void level1_want_child(int row)
{
    struct submenu_state *state = &g_levels[0];

    if (row == state->pending_child_row)
    {
        return;
    }
    state->pending_child_row = row;
    state->child_due_ms = desktop_uptime_ms() + SUBMENU_CASCADE_DELAY_MS;
}

/* Sized to its content, as a Windows menu is: as wide as the longest name,
 * as tall as its rows, but never taller than the work area. */
static void level_measure(struct submenu_state *state, int *width, int *height)
{
    const struct desktop_surface *main_window = desktop_main_window();
    int work_height = (int)main_window->info.height - DESKTOP_TASKBAR_HEIGHT;
    int widest = 0;
    int has_groups = 0;
    int index;

    if (state->level == 0)
    {
        desktop_submenu_refresh_catalog();
        state->row_count = build_rows(g_source, state->rows, SUBMENU_MAX_ROWS);
    }
    else
    {
        state->row_count = build_group_rows(g_selected_group, state->rows, SUBMENU_MAX_ROWS);
    }
    for (index = 0; index < state->row_count; ++index)
    {
        int text = gfx_text_width(row_label(&state->rows[index]));

        if (text > widest)
        {
            widest = text;
        }
        if (state->rows[index].kind == SUBMENU_ROW_GROUP)
        {
            has_groups = 1;
        }
    }
    state->width = SUBMENU_MARGIN * 2 + SUBMENU_ICON_GAP + SUBMENU_ICON_SIZE + SUBMENU_ICON_GAP + widest +
                   (has_groups ? SUBMENU_ARROW_PAD : SUBMENU_TEXT_PAD);
    state->width = state->width < SUBMENU_MIN_WIDTH ? SUBMENU_MIN_WIDTH : state->width;
    state->width = state->width > SUBMENU_MAX_WIDTH ? SUBMENU_MAX_WIDTH : state->width;
    state->height = SUBMENU_MARGIN * 2 + (state->row_count > 0 ? content_height(state) : SUBMENU_ROW_HEIGHT);
    if (work_height > 0 && state->height > work_height)
    {
        state->height = work_height;
    }
    *width = state->width;
    *height = state->height;
}

static int level_open(struct submenu_state *state)
{
    int strip = overflows(state) ? SUBMENU_SCROLL_STRIP_HEIGHT : 0;

    state->list_y = SUBMENU_MARGIN + strip;
    state->list_height = view_height(state) - strip * 2;
    state->scroll = 0;
    state->hot_arrow = SUBMENU_ARROW_NONE;
    state->next_scroll_ms = 0;
    state->hot_row = -1;
    state->pressed_row = -1;
    state->right_pressed_row = -1;
    state->last_buttons = 0;
    state->selection = SUBMENU_SELECTION_NONE;
    state->open_child_row = -1;
    state->pending_child_row = -1;
    state->child_due_ms = 0;
    return 0;
}

/* What the program's context menu chose, once it has closed; 0 when it was
 * dismissed, which leaves the menus as they were. Each choice closes the
 * whole menu, as in Windows XP. */
static void program_command(int id)
{
    static const char *const k_pin_results[] = {
        0,
        "It is already on the Start menu.",
        "The Start menu is full: unpin something first.",
        "Cannot pin it to the Start menu.",
    };

    if (id == 0)
    {
        return;
    }
    desktop_close_popups();
    if (id == SUBMENU_CMD_OPEN)
    {
        (void)desktop_launch(g_menu_path, g_menu_launch_flags);
    }
    else if (id == SUBMENU_CMD_PIN)
    {
        enum start_pin_result result = start_pins_pin(g_menu_path);

        if (result != START_PIN_DONE && (int)result < (int)(sizeof(k_pin_results) / sizeof(k_pin_results[0])))
        {
            desktop_confirm("Start Menu", k_pin_results[result], 0, 0);
        }
    }
    else if (id == SUBMENU_CMD_DESKTOP)
    {
        if (shortcut_send_to_desktop(g_menu_path) != 0)
        {
            desktop_confirm("Desktop", "Cannot create the shortcut.", 0, 0);
        }
    }
}

static void level_close(struct submenu_state *state)
{
    enum submenu_selection selection = state->selection;

    state->selection = SUBMENU_SELECTION_NONE;
    state->right_pressed_row = -1;
    desktop_close_context_menu();
    if (state->level == 0)
    {
        desktop_close_submenu_group();
        state->open_child_row = -1;
        state->pending_child_row = -1;
        desktop_startmenu_submenu_closed();
    }
    else
    {
        level1_child_closed();
    }
    if (selection != SUBMENU_SELECTION_NONE)
    {
        desktop_close_popups();
    }
    if (selection == SUBMENU_SELECTION_CAPTURE)
    {
        const struct savanxp_wm_shell_request request = {.action = SAVANXP_WM_SHELL_CAPTURE};
        desktop_shell_request(&request);
    }
}

static struct sx_rect arrow_rect(const struct submenu_state *state, int arrow)
{
    int y = arrow == SUBMENU_ARROW_UP ? SUBMENU_MARGIN
                                      : SUBMENU_MARGIN + view_height(state) - SUBMENU_SCROLL_STRIP_HEIGHT;

    return sx_rect_make(SUBMENU_MARGIN, y, state->width - SUBMENU_MARGIN * 2, SUBMENU_SCROLL_STRIP_HEIGHT);
}

/* The arrow strip under the point, or SUBMENU_ARROW_NONE (also when the list
 * fits and there are no strips). */
static int arrow_hit(const struct submenu_state *state, int x, int y)
{
    int arrow;

    if (!overflows(state))
    {
        return SUBMENU_ARROW_NONE;
    }
    for (arrow = SUBMENU_ARROW_UP; arrow <= SUBMENU_ARROW_DOWN; ++arrow)
    {
        if (sx_rect_contains_point(arrow_rect(state, arrow), x, y))
        {
            return arrow;
        }
    }
    return SUBMENU_ARROW_NONE;
}

static int item_hit(const struct submenu_state *state, int x, int y)
{
    int relative = y - state->list_y + state->scroll;
    int index;

    if (x < SUBMENU_MARGIN || x >= state->width - SUBMENU_MARGIN || y < state->list_y ||
        y >= state->list_y + state->list_height || relative < 0)
    {
        return -1;
    }
    index = relative / SUBMENU_ROW_HEIGHT;
    return index < state->row_count ? index : -1;
}

static void clamp_scroll(struct submenu_state *state)
{
    if (state->scroll < 0)
    {
        state->scroll = 0;
    }
    if (state->scroll > max_scroll(state))
    {
        state->scroll = max_scroll(state);
    }
}

static uint32_t level_pointer(struct submenu_state *state, struct desktop_surface *gfx,
                              const struct savanxp_gui_pointer_event *pointer)
{
    uint32_t down = pointer->buttons & ~state->last_buttons;
    uint32_t up = state->last_buttons & ~pointer->buttons;
    int arrow = arrow_hit(state, pointer->x, pointer->y);
    int row;
    uint32_t actions = DESKTOP_ACTION_NONE;

    (void)gfx;
    state->last_buttons = pointer->buttons;
    /* Under the program's context menu the row it is about stays lit and
     * nothing else answers; a press only closes the context menu. */
    if (program_menu_open())
    {
        state->hot_arrow = SUBMENU_ARROW_NONE;
        if (down != 0)
        {
            desktop_close_context_menu();
            state->pressed_row = -1;
            state->right_pressed_row = -1;
        }
        return DESKTOP_ACTION_NONE;
    }
    if (state->level == 0)
    {
        desktop_startmenu_submenu_entered();
        clear_level_hover(&g_levels[1]);
    }
    else
    {
        level1_child_entered();
    }
    if (arrow != state->hot_arrow)
    {
        /* Arriving on a strip scrolls at once; level_tick keeps going. */
        state->hot_arrow = arrow;
        state->next_scroll_ms = 0;
    }
    if (pointer->wheel != 0)
    {
        /* Three rows per notch, like the editor. */
        state->scroll -= pointer->wheel * 3 * SUBMENU_ROW_HEIGHT;
        clamp_scroll(state);
        actions |= DESKTOP_ACTION_REPAINT;
    }
    row = item_hit(state, pointer->x, pointer->y);
    if (row != state->hot_row)
    {
        state->hot_row = row;
        actions |= DESKTOP_ACTION_REPAINT;
    }
    if (state->level == 0)
    {
        if (row >= 0 && state->rows[row].kind == SUBMENU_ROW_GROUP)
        {
            level1_want_child(row);
        }
        else
        {
            level1_want_child(-1);
        }
    }
    if ((down & SAVANXP_MOUSE_BUTTON_LEFT) != 0)
    {
        state->pressed_row = row;
        if (state->level == 0 && row >= 0 && state->rows[row].kind == SUBMENU_ROW_GROUP &&
            row != state->open_child_row)
        {
            level1_apply_child(row);
            actions |= DESKTOP_ACTION_REPAINT;
        }
    }
    else if ((up & SAVANXP_MOUSE_BUTTON_LEFT) != 0)
    {
        if (row >= 0 && row == state->pressed_row)
        {
            const struct progman_item *item = row_program(&state->rows[row]);

            if (state->rows[row].kind == SUBMENU_ROW_CAPTURE)
            {
                state->selection = SUBMENU_SELECTION_CAPTURE;
                actions |= DESKTOP_ACTION_CLOSE;
            }
            else if (item != 0 && desktop_launch(item->path, item->launch_flags) >= 0)
            {
                state->selection = SUBMENU_SELECTION_PROGRAM;
                actions |= DESKTOP_ACTION_CLOSE;
            }
        }
        state->pressed_row = -1;
    }
    if ((down & SAVANXP_MOUSE_BUTTON_RIGHT) != 0)
    {
        state->right_pressed_row = row;
    }
    else if ((up & SAVANXP_MOUSE_BUTTON_RIGHT) != 0)
    {
        /* As on Windows, the menu opens on the release. */
        int origin_x;
        int origin_y;
        const struct progman_item *item =
            (row >= 0 && row == state->right_pressed_row) ? row_program(&state->rows[row]) : 0;

        if (item != 0 && desktop_popup_origin(state->popup, &origin_x, &origin_y) == 0)
        {
            int can_pin = start_pins_can_pin(item->path);
            static struct sxgui_menu_item items[sizeof(k_program_items) / sizeof(k_program_items[0])];
            static struct sxgui_menu menu;

            snprintf(g_menu_path, sizeof(g_menu_path), "%s", item->path);
            g_menu_launch_flags = item->launch_flags;
            /* Pin to Start Menu takes what Files' takes. */
            memcpy(items, k_program_items, sizeof(items));
            items[2].flags = can_pin ? 0u : SXGUI_MENU_DISABLED;
            menu = k_program_menu;
            menu.items = items;
            state->hot_row = row;
            state->hot_arrow = SUBMENU_ARROW_NONE;
            desktop_context_menu_over_submenu(&menu, program_command, origin_x + pointer->x, origin_y + pointer->y);
            actions |= DESKTOP_ACTION_REPAINT;
        }
        state->right_pressed_row = -1;
    }
    return actions;
}

/* Resting on an arrow strip scrolls without any pointer event arriving, and
 * resting on a group row opens its cascade after SUBMENU_CASCADE_DELAY_MS. */
static uint32_t level_tick(struct submenu_state *state)
{
    uint32_t actions = DESKTOP_ACTION_NONE;
    unsigned long now;

    if (program_menu_open())
    {
        return DESKTOP_ACTION_NONE;
    }
    now = desktop_uptime_ms();
    if (state->hot_arrow != SUBMENU_ARROW_NONE && now >= state->next_scroll_ms)
    {
        int previous = state->scroll;

        state->scroll += state->hot_arrow == SUBMENU_ARROW_UP ? -SUBMENU_SCROLL_STEP : SUBMENU_SCROLL_STEP;
        clamp_scroll(state);
        if (state->scroll != previous)
        {
            state->next_scroll_ms = now + SUBMENU_SCROLL_INTERVAL_MS;
            actions |= DESKTOP_ACTION_REPAINT;
        }
    }
    if (state->level == 0 && state->pending_child_row != state->open_child_row && now >= state->child_due_ms)
    {
        level1_apply_child(state->pending_child_row);
        actions |= DESKTOP_ACTION_REPAINT;
    }
    return actions;
}

/* The pointer went to the background or the taskbar: stop scrolling and keep
 * any open child cascade alive, as in Windows. */
static uint32_t level_pointer_left(struct submenu_state *state)
{
    state->hot_arrow = SUBMENU_ARROW_NONE;
    if (state->level == 0)
    {
        state->pending_child_row = state->open_child_row;
    }
    if (state->hot_row >= 0 && !program_menu_open())
    {
        state->hot_row = -1;
        return DESKTOP_ACTION_REPAINT;
    }
    return DESKTOP_ACTION_NONE;
}

static void draw_asset(
    struct sx_painter *painter,
    const struct savanxp_embedded_bitmap_asset *asset,
    int x,
    int y)
{
    struct savanxp_fb_info info;
    struct sx_bitmap bitmap;

    if (asset == 0 || asset->pixels == 0 || asset->width == 0 || asset->height == 0)
    {
        return;
    }
    info.width = asset->width;
    info.height = asset->height;
    info.pitch = asset->width * 4u;
    info.bpp = 32;
    info.buffer_size = info.pitch * asset->height;
    sx_bitmap_wrap(&bitmap, (uint32_t *)asset->pixels, &info, SX_PIXEL_FORMAT_BGRA8888);
    sx_painter_blit_bitmap(painter, &bitmap, x, y);
}

static void draw_icon(struct sx_painter *painter, const struct desktop_embedded_bitmap *icon, int x, int y)
{
    struct sx_bitmap bitmap;
    struct savanxp_fb_info info;

    if (icon == 0 || icon->pixels == 0 || icon->width == 0 || icon->height == 0)
    {
        return;
    }
    info.width = icon->width;
    info.height = icon->height;
    info.pitch = icon->width * (uint32_t)sizeof(uint32_t);
    info.bpp = 32u;
    info.buffer_size = info.pitch * icon->height;
    sx_bitmap_wrap(&bitmap, (uint32_t *)icon->pixels, &info, SX_PIXEL_FORMAT_BGRA8888);
    if (icon->width == SUBMENU_ICON_SIZE && icon->height == SUBMENU_ICON_SIZE)
    {
        sx_painter_blit_bitmap(painter, &bitmap, x, y);
        return;
    }
    /* Shrinking averages (bilinear), which is what
     * docs/roadmaps/done/SXGFX_ROADMAP.md asks for icons; growing a 16x16
     * drawing doubles its pixels instead of blurring it. */
    sx_painter_draw_scaled_bitmap(
        painter,
        &bitmap,
        sx_rect_make(x, y, SUBMENU_ICON_SIZE, SUBMENU_ICON_SIZE),
        sx_rect_make(0, 0, (int)icon->width, (int)icon->height),
        (icon->width > SUBMENU_ICON_SIZE || icon->height > SUBMENU_ICON_SIZE) ? SX_SCALE_BILINEAR : SX_SCALE_NEAREST);
}

/* A miniature display with a white crop frame over its blue screen. */
static void draw_capture_icon(struct sx_painter *painter, int x, int y)
{
    sx_painter_fill_rect(painter, sx_rect_make(x, y + 1, 16, 12), 0x243747u);
    sx_painter_fill_rect(painter, sx_rect_make(x + 1, y + 2, 14, 10), 0x9cb8cbu);
    sx_painter_fill_rect(painter, sx_rect_make(x + 2, y + 3, 12, 8), 0x21789bu);
    sx_painter_fill_rect(painter, sx_rect_make(x + 6, y + 13, 4, 2), 0x5a6e7eu);
    sx_painter_fill_rect(painter, sx_rect_make(x + 4, y + 15, 8, 1), 0x243747u);

    sx_painter_hline(painter, x + 4, y + 4, 3, 0xffffffu);
    sx_painter_hline(painter, x + 9, y + 4, 3, 0xffffffu);
    sx_painter_hline(painter, x + 4, y + 9, 3, 0xffffffu);
    sx_painter_hline(painter, x + 9, y + 9, 3, 0xffffffu);
    sx_painter_fill_rect(painter, sx_rect_make(x + 4, y + 5, 1, 4), 0xffffffu);
    sx_painter_fill_rect(painter, sx_rect_make(x + 11, y + 5, 1, 4), 0xffffffu);
}

static void draw_up_arrow(struct sx_painter *painter, struct sx_rect rect, uint32_t colour)
{
    sxchrome_draw_arrow(painter, rect, SXCHROME_ARROW_UP, colour);
}

static void draw_down_arrow(struct sx_painter *painter, struct sx_rect rect, uint32_t colour)
{
    sxchrome_draw_arrow(painter, rect, SXCHROME_ARROW_DOWN, colour);
}

/* An arrow that can still scroll is black; one at its end of the list is
 * etched grey, the way Windows greys a menu arrow that has nothing left. */
static void paint_arrow(const struct submenu_state *state, struct sx_painter *painter, int arrow, int enabled)
{
    struct sx_rect rect = arrow_rect(state, arrow);
    sxchrome_glyph_fn draw = arrow == SUBMENU_ARROW_UP ? draw_up_arrow : draw_down_arrow;

    sx_painter_fill_rect(painter, rect, SXGUI_COLOR_FACE);
    if (enabled)
    {
        draw(painter, rect, SXGUI_COLOR_TEXT);
    }
    else
    {
        sxchrome_draw_glyph_disabled(painter, rect, draw);
    }
}

static void paint_row(const struct submenu_state *state, struct sx_painter *painter, int index, struct sx_rect rect)
{
    const struct submenu_row *row = &state->rows[index];
    int text_y = rect.y + (rect.height - gfx_text_height()) / 2;
    int icon_x = rect.x + SUBMENU_ICON_GAP;
    int icon_y = rect.y + (rect.height - SUBMENU_ICON_SIZE) / 2;
    int text_x = icon_x + SUBMENU_ICON_SIZE + SUBMENU_ICON_GAP;
    int selected;
    uint32_t text_color;
    int clip_right;

    if (row->kind == SUBMENU_ROW_GROUP)
    {
        /* Lit under the pointer, or while its level-2 cascade is open and the
         * pointer is not on another row of this menu. */
        selected = (index == state->hot_row) || (state->hot_row < 0 && index == state->open_child_row);
        text_color = selected ? SXGUI_COLOR_SELECT_TEXT : SXGUI_COLOR_TEXT;
        sx_painter_fill_rect(painter, rect, selected ? SXGUI_COLOR_SELECT : SXGUI_COLOR_FACE);
        draw_asset(painter, &k_programs_icon, icon_x, icon_y);
        clip_right = rect.x + rect.width - 16;
        if (clip_right > text_x &&
            sx_painter_push_clip(painter, sx_rect_make(text_x, rect.y, clip_right - text_x, rect.height)))
        {
            sx_painter_draw_text(painter, text_x, text_y, row_label(row), text_color);
            sx_painter_pop_clip(painter);
        }
        sxchrome_draw_arrow(painter, sx_rect_make(rect.x + rect.width - 14, rect.y, 8, rect.height),
                            SXCHROME_ARROW_RIGHT, text_color);
        return;
    }

    {
        const struct progman_item *item = row_program(row);

        selected = (index == state->hot_row);
        text_color = selected ? SXGUI_COLOR_SELECT_TEXT : SXGUI_COLOR_TEXT;
        sx_painter_fill_rect(painter, rect, selected ? SXGUI_COLOR_SELECT : SXGUI_COLOR_FACE);
        if (row->kind == SUBMENU_ROW_CAPTURE)
        {
            draw_capture_icon(painter, icon_x, icon_y);
        }
        else if (item != 0)
        {
            /* Prefer the native 16x16 drawing for this menu. */
            const struct desktop_embedded_bitmap *icon = progman_item_icon_small(item);
            if (icon == 0)
            {
                icon = progman_item_icon(item);
            }
            if (icon == 0)
            {
                icon = desktop_icon_small((enum desktop_icon_id)item->icon_id);
            }
            draw_icon(painter, icon, icon_x, icon_y);
        }
        clip_right = rect.x + rect.width - 2;
        if (clip_right > text_x &&
            sx_painter_push_clip(painter, sx_rect_make(text_x, rect.y, clip_right - text_x, rect.height)))
        {
            sx_painter_draw_text(painter, text_x, text_y, row_label(row), text_color);
            sx_painter_pop_clip(painter);
        }
    }
}

static void level_paint(const struct submenu_state *state, struct desktop_surface *gfx)
{
    struct sx_bitmap bitmap;
    struct sx_painter painter;
    struct sx_rect frame = sx_rect_make(0, 0, (int)gfx->info.width, (int)gfx->info.height);
    struct sx_rect list;
    int index;

    sx_bitmap_wrap(&bitmap, gfx->pixels, &gfx->info, SX_PIXEL_FORMAT_BGRX8888);
    sx_painter_init(&painter, &bitmap);
    sx_painter_fill_rect(&painter, frame, SXGUI_COLOR_FACE);
    sxchrome_draw_raised(&painter, frame);
    if (overflows(state))
    {
        paint_arrow(state, &painter, SUBMENU_ARROW_UP, state->scroll > 0);
        paint_arrow(state, &painter, SUBMENU_ARROW_DOWN, state->scroll < max_scroll(state));
    }
    list = sx_rect_make(SUBMENU_MARGIN, state->list_y, frame.width - SUBMENU_MARGIN * 2, state->list_height);
    if (!sx_painter_push_clip(&painter, list))
    {
        return;
    }
    if (state->row_count == 0)
    {
        sx_painter_draw_text(
            &painter,
            list.x + SUBMENU_ICON_GAP,
            list.y + (SUBMENU_ROW_HEIGHT - gfx_text_height()) / 2,
            "(Empty)",
            SXGUI_COLOR_DISABLED_TEXT);
    }
    for (index = 0; index < state->row_count; ++index)
    {
        int y = list.y + row_top(state, index) - state->scroll;

        /* A row entirely outside the list is not drawn at all. */
        if (y + SUBMENU_ROW_HEIGHT <= list.y || y >= list.y + list.height)
        {
            continue;
        }
        paint_row(state, &painter, index, sx_rect_make(list.x, y, list.width, SUBMENU_ROW_HEIGHT));
    }
    sx_painter_pop_clip(&painter);
}

static int submenu_open(void) { return level_open(&g_levels[0]); }
static void submenu_close(void) { level_close(&g_levels[0]); }
static uint32_t submenu_pointer(struct desktop_surface *gfx, const struct savanxp_gui_pointer_event *pointer)
{
    return level_pointer(&g_levels[0], gfx, pointer);
}
static uint32_t submenu_tick(void) { return level_tick(&g_levels[0]); }
static void submenu_paint(struct desktop_surface *gfx) { level_paint(&g_levels[0], gfx); }
static uint32_t submenu_pointer_left(void) { return level_pointer_left(&g_levels[0]); }
static void submenu_measure(int *width, int *height) { level_measure(&g_levels[0], width, height); }

static int submenu_group_open(void) { return level_open(&g_levels[1]); }
static void submenu_group_close(void) { level_close(&g_levels[1]); }
static uint32_t submenu_group_pointer(struct desktop_surface *gfx, const struct savanxp_gui_pointer_event *pointer)
{
    return level_pointer(&g_levels[1], gfx, pointer);
}
static uint32_t submenu_group_tick(void) { return level_tick(&g_levels[1]); }
static void submenu_group_paint(struct desktop_surface *gfx) { level_paint(&g_levels[1], gfx); }
static uint32_t submenu_group_pointer_left(void) { return level_pointer_left(&g_levels[1]); }
static void submenu_group_measure(int *width, int *height) { level_measure(&g_levels[1], width, height); }

const struct desktop_popup_ops desktop_submenu_ops = {
    SUBMENU_MIN_WIDTH,
    SUBMENU_ROW_HEIGHT,
    0,
    submenu_open,
    submenu_close,
    submenu_pointer,
    submenu_tick,
    submenu_paint,
    0,
    submenu_pointer_left,
    submenu_measure,
};

const struct desktop_popup_ops desktop_submenu_group_ops = {
    SUBMENU_MIN_WIDTH,
    SUBMENU_ROW_HEIGHT,
    0,
    submenu_group_open,
    submenu_group_close,
    submenu_group_pointer,
    submenu_group_tick,
    submenu_group_paint,
    0,
    submenu_group_pointer_left,
    submenu_group_measure,
};
