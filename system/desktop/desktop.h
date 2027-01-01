#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "abi/savanxp_abi.h"
#include "sxgfx/gfx2d.h"
#include "sxgfx/pixels.h"
#include "sxgfx/sxgui.h"
#include "wm/wm_shell_protocol.h"

/*
 * The desktop: one process that owns everything the shell shows -- the
 * background, the taskbar, the Start menu and the taskbar's popups -- as
 * windows with roles (docs/desktop/DESKTOP_ARCHITECTURE.md). windowd starts it
 * as the shell and knows nothing about what any of those windows shows: their
 * sizes, places and behaviour are decided here.
 *
 * A SUN program (docs/userland/SUN.md): desktop.c runs the windows over
 * sxnwm and the loop; every other desktop_*.c is a module that paints one
 * window and reacts to its pointer. What the shell's data needs from the
 * system goes through shell/shell_io.h (shell_io_sun.c).
 */

/* What a module paints into: one of the desktop's windows, as its surface. */
struct desktop_surface
{
    struct savanxp_fb_info info;
    uint32_t *pixels;
};

/* desktop_sys.c: the little the modules ask of the system themselves. */
/* Milliseconds since boot. */
unsigned long desktop_uptime_ms(void);
/* A line on the desktop's standard error, which reaches the serial log. */
void desktop_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* The date and time, UTC, from the system clock; 0 with `valid` set, or -1
 * when the machine never gave a date. */
int desktop_realtime(struct savanxp_realtime *out);
/* The window list windowd keeps for the shell (wm/wm_shell_protocol.h), or 0
 * before the desktop connected. */
const struct savanxp_wm_window_list *desktop_window_list(void);

/* Window ids of the desktop process (savanxp_wm_window_request.window_id).
 * 0 is the main window, which windowd gives the background role. Higher ids
 * stack above lower ones: the tray/level-1 cascade sits above the Start menu,
 * the level-2 cascade above level 1, a context menu over a cascade above both
 * levels, and End Program above everything else. */
enum desktop_window_id
{
    DESKTOP_WINDOW_BACKGROUND = 0,
    DESKTOP_WINDOW_TASKBAR = 1,
    DESKTOP_WINDOW_START_MENU = 2,
    DESKTOP_WINDOW_TRAY_POPUP = 3,
    DESKTOP_WINDOW_SUBMENU_2 = 4,
    DESKTOP_WINDOW_CONTEXT_OVER = 5,
    /* "Not responding": centred, a question rather than a menu. */
    DESKTOP_WINDOW_HUNG_DIALOG = 6,
};

enum desktop_popup
{
    DESKTOP_POPUP_START_MENU = 0,
    DESKTOP_POPUP_VOLUME = 1,
    DESKTOP_POPUP_CLOCK = 2,
    DESKTOP_POPUP_KEYBOARD = 3,
    DESKTOP_POPUP_HUNG = 4,
    /* The background's and a task button's right-click menu, in the Start
     * menu's window; a pinned shortcut's, in the tray's window over the open
     * Start menu; a program's in a cascade, in DESKTOP_WINDOW_CONTEXT_OVER
     * above both cascade levels. */
    DESKTOP_POPUP_CONTEXT_MENU = 5,
    /* A question about an icon (delete it?), in the Start menu's window too. */
    DESKTOP_POPUP_CONFIRM = 6,
    /* Shut Down or Restart, in the Start menu's window as well. */
    DESKTOP_POPUP_SHUTDOWN = 7,
    /* The Start menu's level-1 cascade (Programs, Settings), in the tray's window. */
    DESKTOP_POPUP_SUBMENU = 8,
    /* A copy or a move under way (desktop_transfer.c), in the Start menu's
     * window like the questions. */
    DESKTOP_POPUP_PROGRESS = 9,
    DESKTOP_POPUP_NETWORK = 10,
    /* The level-2 cascade (a Programs group such as Accessories). */
    DESKTOP_POPUP_SUBMENU_GROUP = 11,
    DESKTOP_POPUP_COUNT = 12,
};

/* Bits a module's pointer or tick handler returns. */
#define DESKTOP_ACTION_NONE 0u
#define DESKTOP_ACTION_REPAINT 0x1u
/* Close the popup that returned it (a layout was chosen, a program launched). */
#define DESKTOP_ACTION_CLOSE 0x2u
/* Something the taskbar shows changed (volume, mute, keyboard layout): it
 * refreshes now instead of at its next poll. */
#define DESKTOP_ACTION_TASKBAR_CHANGED 0x4u

/* The taskbar's strip at the bottom of the screen. Its thickness is the
 * desktop's to choose; windowd reserves whatever the panel asks for. */
#define DESKTOP_TASKBAR_HEIGHT 28

/* One popup kind. `width` and `height` are its surface; `anchor_right` puts it
 * at the right end of the taskbar (the tray corner) instead of the left. A
 * popup opened at a point (desktop_open_popup_at) ignores both anchors. */
struct desktop_popup_ops
{
    int width;
    int height;
    int anchor_right;
    /* Prepares the popup's state each time it opens. Non-zero refuses to open
     * (for instance the volume popup without an audio device). */
    int (*open)(void);
    void (*close)(void);
    uint32_t (*pointer)(struct desktop_surface *gfx, const struct savanxp_gui_pointer_event *pointer);
    /* Called every loop; may be 0. */
    uint32_t (*tick)(void);
    void (*paint)(struct desktop_surface *gfx);
    /* 1: centred on the screen and not dismissed by a press elsewhere (a
     * dialog); 0: anchored to the taskbar, closed by a press elsewhere. */
    int centered;
    /* The pointer is over the desktop background or the taskbar now, so it is
     * no longer over this popup. windowd sends no such event: there is always
     * a window under the pointer, so the popup is simply not told any more.
     * Moving onto an application window is not reported. May be 0. */
    uint32_t (*pointer_left)(void);
    /* The surface size, asked each time it opens, for a popup whose size
     * depends on its content; overrides `width` and `height`. May be 0. */
    void (*measure)(int *width, int *height);
};

extern const struct desktop_popup_ops desktop_startmenu_ops;
extern const struct desktop_popup_ops desktop_volume_ops;
extern const struct desktop_popup_ops desktop_network_ops;
int desktop_network_refresh(void);
void desktop_network_shutdown(void);
void desktop_network_paint_badge(struct sx_painter *painter, int x, int y);
extern const struct desktop_popup_ops desktop_clock_ops;
extern const struct desktop_popup_ops desktop_keyboard_ops;
extern const struct desktop_popup_ops desktop_hung_ops;
extern const struct desktop_popup_ops desktop_contextmenu_ops;
extern const struct desktop_popup_ops desktop_confirm_ops;
extern const struct desktop_popup_ops desktop_shutdown_ops;
extern const struct desktop_popup_ops desktop_submenu_ops;
extern const struct desktop_popup_ops desktop_submenu_group_ops;
extern const struct desktop_popup_ops desktop_progress_ops;

/* desktop_contextmenu.c: shows `menu` at the screen point (x, y); the id of
 * the item chosen goes to `command` once the menu is closed. */
void desktop_context_menu(const struct sxgui_menu *menu, void (*command)(int id), int x, int y);
/* The same, over the open Start menu, which stays open behind it. */
void desktop_context_menu_over_start_menu(const struct sxgui_menu *menu, void (*command)(int id), int x, int y);
/* The same, over the Start menu's open cascade, which stays open too. */
void desktop_context_menu_over_submenu(const struct sxgui_menu *menu, void (*command)(int id), int x, int y);
/* The open context menu's keys (arrows, Enter, Esc). */
uint32_t desktop_context_menu_key(const struct savanxp_input_event *event);

/* desktop_confirm.c: a centred question, Yes/No (`yes_no`) or only OK. The
 * answer goes to `answer` (which may be 0), once the dialog is closed. */
void desktop_confirm(const char *title, const char *text, int yes_no, void (*answer)(int yes));
uint32_t desktop_confirm_key(const struct savanxp_input_event *event);

/* desktop_shutdown.c: the Shut Down dialog, opened with `option` chosen. Yes
 * powers off or restarts; the keys go to desktop_shutdown_key while it is
 * open. */
#define DESKTOP_SHUTDOWN_POWER_OFF 0
#define DESKTOP_SHUTDOWN_RESTART 1
void desktop_shutdown_dialog(int option);
uint32_t desktop_shutdown_key(const struct savanxp_input_event *event);

/* desktop_submenu.c: the Start menu's cascade and progman's catalog behind
 * it. A source is what one cascade lists. */
#define DESKTOP_SUBMENU_PROGRAMS 0
#define DESKTOP_SUBMENU_SETTINGS 1
/* Rebuilds the catalog if the disk under it changed since the last time. */
void desktop_submenu_refresh_catalog(void);
/* Non-zero when `source` would list nothing. */
int desktop_submenu_is_empty(int source);
/* What the next cascade opened lists. */
void desktop_submenu_select(int source);
/* Which progman group index the level-2 cascade lists. */
void desktop_submenu_select_group(int group_index);
/* Called when the pointer moves back onto the Start menu, clearing stale
 * hover and arrow-scroll state on any open cascade. */
void desktop_submenu_parent_entered(void);

/* desktop_startmenu.c: whether the banner shows the edition after the system
 * name (on by default). Even on, it shows only when the menu is tall enough
 * for both; a visual setting can turn it off. */
void desktop_startmenu_set_show_edition(int show);
/* What the cascade tells its menu. The pointer moved
 * onto the cascade: keep it open and its entry lit. The cascade closed. */
void desktop_startmenu_submenu_entered(void);
void desktop_startmenu_submenu_closed(void);

/* desktop_transfer.c: files cut, copied and pasted, with Files' formats and
 * copy engine (docs/desktop/DESKTOP_ICONS.md, "Cut, Copy and Paste"). */
/* Puts the file at `path` on the clipboard, cut (`move`) or copied. 0, or -1. */
int desktop_clipboard_put(const char *path, int move);
/* What the clipboard offers to paste: 1 with a path (and whether it was cut),
 * 0 with none, -1 with several items. */
int desktop_clipboard_source(char *path, size_t capacity, int *move);
/* The clipboard's sequence, which rises with every change; 0 unread. */
uint64_t desktop_clipboard_sequence(void);
/* Copies or moves `source` into `folder`, as Paste in Files does: in the call
 * for a moment, then on behind the progress dialog. 0 when it started or is
 * done, 1 for a move into the folder it is in, -1 when refused (the person
 * was told). */
int desktop_transfer_start(const char *source, const char *folder, int move);
int desktop_transfer_running(void);
/* Carries a transfer on, every loop. 1 once one ended since the last call:
 * the folders it touched changed. */
int desktop_transfer_tick(void);
/* The name the last transfer gave its item where it went. */
const char *desktop_transfer_name(void);
/* A drag's data, /dev/dragdata (docs/desktop/DRAG_AND_DROP.md): what an icon
 * dragged off the desktop leaves there, 0 or -1; whether the drag over the
 * desktop carries files, by its formats' names; the one path it names, 1,
 * or 0 for none and -1 for several. */
int desktop_dragdata_put(const char *path);
int desktop_dragdata_has_files(void);
int desktop_dragdata_source(char *path, size_t capacity);
/* The progress dialog's keys: Esc, Enter and Space cancel. */
uint32_t desktop_progress_key(const struct savanxp_input_event *event);
/* desktop_view.c: the icons on the background (docs/desktop/DESKTOP_ICONS.md). */
void desktop_view_init(const struct savanxp_fb_info *info);
void desktop_view_resize(const struct savanxp_fb_info *info);
/* Re-reads the Desktop folder now and then; non-zero when it changed. */
int desktop_view_tick(void);
void desktop_view_paint(struct sx_painter *painter, const struct savanxp_fb_info *info);
uint32_t desktop_view_pointer(const struct savanxp_gui_pointer_event *pointer);
uint32_t desktop_view_key(const struct savanxp_input_event *event);
/* A drag record for the background. For ENTER and OVER, `*reply` is the effect
 * the desktop would take at that point (0 for none), which desktop.c answers
 * with. DESKTOP_ACTION_REPAINT when the icons changed. */
uint32_t desktop_view_drag(const struct savanxp_wm_drag_event *drag, uint32_t *reply);

/* desktop_hung.c: the window the dialog is about (its id is its pid). */
void desktop_hung_set_target(uint32_t window_id, const char *title);
uint32_t desktop_hung_target(void);
/* desktop.c: the user answered for this window; do not ask again until windowd
 * clears and sets its flag anew. */
void desktop_hung_dismissed(uint32_t window_id);

/* What desktop.c offers the modules. */
void desktop_toggle_popup(enum desktop_popup popup);
void desktop_close_popups(void);
void desktop_open_task_manager(void);
int desktop_popup_is_open(enum desktop_popup popup);
/* Closes every other popup and opens this one with its top-left corner at the
 * screen point (x, y), flipped left or up where it would not fit above the
 * taskbar, as Windows places a context menu. */
void desktop_open_popup_at(enum desktop_popup popup, int x, int y);
/* Opens this popup at the point as desktop_open_popup_at does, but in the
 * cascade's window, leaving the Start menu open under it. */
void desktop_open_popup_over_start_menu(enum desktop_popup popup, int x, int y);
/* Opens this popup at the point, over the Start menu and both cascade
 * levels, in DESKTOP_WINDOW_CONTEXT_OVER. */
void desktop_open_popup_over_submenu(enum desktop_popup popup, int x, int y);
/* The screen point of the open popup's top-left corner: 0, or -1 when it is
 * not open. */
int desktop_popup_origin(enum desktop_popup popup, int *x, int *y);
/* Closes the context menu, wherever it is open. */
void desktop_close_context_menu(void);
/* Closes and opens the Start menu again, measured anew (a shortcut was
 * unpinned). Nothing when it is not open. */
void desktop_reopen_start_menu(void);
/* Opens the Start menu's cascade with its top-left corner at the screen point
 * (x, y), moved up or left only as far as it takes to fit above the taskbar.
 * The Start menu stays open. */
void desktop_open_submenu(int x, int y);
void desktop_close_submenu(void);
/* Opens the level-2 cascade beside the level-1 cascade spanning
 * [parent_x, parent_x + parent_width), flipped to the left when it does not
 * fit to the right. */
void desktop_open_submenu_group(int parent_x, int parent_width, int y);
void desktop_close_submenu_group(void);
/* The open popup of this kind must be painted again; for a module that
 * changes another one's state (the cascade lighting its Start menu entry). */
void desktop_repaint_popup(enum desktop_popup popup);
/* The background must be painted again (an icon changed). */
void desktop_repaint_background(void);
/* The wallpaper changed: it is drawn again, not only the icons over it. */
void desktop_wallpaper_changed(void);
/* Starts a drag from the background, allowing `effects`, while the left
 * button is held on it (sxnwm_drag_start). 0, or a negative status. */
long desktop_drag_start(uint32_t effects);
/* The desktop's main window, for launching programs from it. */
const struct desktop_surface *desktop_main_window(void);
/* Starts a program; it connects to windowd for its own window. */
long desktop_launch(const char *path, uint32_t launch_flags);
/* Sends a request on the shell's request pipe (wm/wm_shell_protocol.h). */
void desktop_shell_request(const struct savanxp_wm_shell_request *request);

/* The Win95 bevel every desktop surface draws with. */
void desktop_bevel(struct sx_painter *painter, struct sx_rect rect, int sunken);

/* desktop_taskbar.c */
int desktop_taskbar_init(void);
void desktop_taskbar_shutdown(void);
uint32_t desktop_taskbar_pointer(const struct desktop_surface *gfx, const struct savanxp_gui_pointer_event *pointer);
uint32_t desktop_taskbar_tick(void);
/* Re-reads volume, mute and keyboard layout now. Non-zero if any changed. */
int desktop_taskbar_refresh_indicators(void);
void desktop_taskbar_paint(struct desktop_surface *gfx);
/* The first window windowd marks as not responding: 1 with its id and title,
 * 0 if none. From the last snapshot of the window list. */
int desktop_taskbar_not_responding(uint32_t *window_id, char *title, size_t capacity);
/* The id of the active application window, from the last snapshot of the
 * window list; 0 when the desktop has the focus or nothing is open. */
uint32_t desktop_taskbar_active_window(void);
/* The small icon of the window that process `pid` shows, from the last
 * snapshot of the window list: the window's own icon, or the generic one when
 * it brought none. 0 when the process has no window. `storage` describes the
 * pixels in place, so the result is valid until the next snapshot. */
struct desktop_embedded_bitmap;
const struct desktop_embedded_bitmap *desktop_taskbar_process_icon(
    uint32_t pid, struct desktop_embedded_bitmap *storage);
