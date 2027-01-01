/*
 * mdi.c -- Multiple Document Interface (WF3): the MDICLIENT class,
 * DefFrameProcW, DefMDIChildProcW, TranslateMDISysAccel, the Window menu's
 * child list, cascade and tile, and maximized child title/menu-bar sharing.
 */
#include "user32_private.h"

#define MDI_MAX_CHILDREN 64
#define MDI_CAPTION_HEIGHT 18
#define MDI_BTN_W 16
#define MDI_BTN_H 14
#define MDI_CASCADE_STEP 22
#define MDI_SYS_ICON_W 18

typedef struct mdi_client {
    window *wnd;
    window *frame;
    HMENU window_menu;
    int orig_menu_count; /* items in window_menu before our separator/list */
    int has_separator;
    UINT first_id;
    window *active;
    int maximized;
    int cascade_next;
    int title_saved;
    WCHAR frame_title[MAX_TEXT];
    window *children[MDI_MAX_CHILDREN];
} mdi_client;

static mdi_client *mdi_of(window *w) {
    return w != 0 ? (mdi_client *)w->control : 0;
}

static mdi_client *client_of_child(window *child) {
    if (child == 0 || !child->mdi_child || child->parent == 0) {
        return 0;
    }
    return mdi_of(child->parent);
}

static int child_slot(mdi_client *mc, window *child) {
    for (int i = 0; i < MDI_MAX_CHILDREN; ++i) {
        if (mc->children[i] == child) {
            return i;
        }
    }
    return -1;
}

static int add_child_slot(mdi_client *mc, window *child) {
    for (int i = 0; i < MDI_MAX_CHILDREN; ++i) {
        if (mc->children[i] == 0) {
            mc->children[i] = child;
            return i;
        }
    }
    return -1;
}

static int count_children(mdi_client *mc) {
    int n = 0;
    for (int i = 0; i < MDI_MAX_CHILDREN; ++i) {
        if (mc->children[i] != 0 && window_of(handle_of(mc->children[i])) != 0) {
            ++n;
        }
    }
    return n;
}

static void save_frame_title(mdi_client *mc) {
    if (!mc->title_saved && mc->frame != 0) {
        copy_text(mc->frame_title, mc->frame->text, MAX_TEXT);
        mc->title_saved = 1;
    }
}

static void set_raw_window_title(window *w, const WCHAR *text) {
    if (w == 0) {
        return;
    }
    copy_text(w->text, text, MAX_TEXT);
    if (w->host != 0) {
        u32 arguments[2] = {w->host, (u32)w->text};
        SxwService(SXW_SVC_WINDOW_TITLE, arguments);
    }
}

static void update_frame_title(mdi_client *mc) {
    if (mc->frame == 0) {
        return;
    }
    if (mc->maximized && mc->active != 0 && mc->title_saved) {
        WCHAR buf[MAX_TEXT];
        int n = copy_text(buf, mc->frame_title, MAX_TEXT);
        static const WCHAR k_sep[] = {' ', '-', ' ', '[', 0};
        for (int i = 0; k_sep[i] != 0 && n + 1 < MAX_TEXT; ++i) {
            buf[n++] = k_sep[i];
        }
        const int max_child = MAX_TEXT - n - 2;
        if (max_child > 0) {
            n += copy_text(buf + n, mc->active->text, max_child + 1);
        }
        if (n + 1 < MAX_TEXT) {
            buf[n++] = ']';
        }
        buf[n] = 0;
        set_raw_window_title(mc->frame, buf);
    } else if (mc->title_saved) {
        set_raw_window_title(mc->frame, mc->frame_title);
        mc->title_saved = 0;
    }
}

void mdi_child_title_changed(window *child) {
    mdi_client *mc = client_of_child(child);
    if (mc == 0) {
        return;
    }
    if (mc->maximized && mc->active == child) {
        update_frame_title(mc);
    }
    if (mc->window_menu != NULL) {
        send(mc->wnd, WM_MDIREFRESHMENU, 0, 0);
    }
}

HWND mdi_frame_maximized(const window *frame) {
    if (frame == 0 || frame->mdi_client == 0) {
        return NULL;
    }
    mdi_client *mc = mdi_of(frame->mdi_client);
    if (mc == 0 || !mc->maximized || mc->active == 0) {
        return NULL;
    }
    return handle_of(mc->active);
}

static void refresh_window_menu(mdi_client *mc) {
    if (mc->window_menu == NULL) {
        return;
    }
    while (GetMenuItemCount(mc->window_menu) > mc->orig_menu_count) {
        RemoveMenu(mc->window_menu, (UINT)mc->orig_menu_count, MF_BYPOSITION);
    }
    mc->has_separator = 0;
    int shown = 0;
    for (int i = 0; i < MDI_MAX_CHILDREN && shown < 9; ++i) {
        window *c = mc->children[i];
        if (c == 0 || window_of(handle_of(c)) == 0) {
            mc->children[i] = 0;
            continue;
        }
        if (!mc->has_separator) {
            AppendMenuW(mc->window_menu, MF_SEPARATOR, 0, NULL);
            mc->has_separator = 1;
        }
        WCHAR label[MAX_TEXT + 8];
        label[0] = '&';
        label[1] = (WCHAR)('1' + shown);
        label[2] = ' ';
        copy_text(label + 3, c->text, MAX_TEXT - 4);
        UINT flags = MF_STRING | (c == mc->active ? MF_CHECKED : MF_UNCHECKED);
        AppendMenuW(mc->window_menu, flags, mc->first_id + (UINT)i, label);
        ++shown;
    }
}

static void fit_maximized_child(mdi_client *mc, window *child) {
    if (mc == 0 || child == 0) {
        return;
    }
    int f[4];
    const int cw = client_width(mc->wnd);
    const int ch = client_height(mc->wnd);
    frame_of_child(child, cw, ch, f);
    set_window_pos(child, HWND_TOP, -f[0], -f[1], cw + f[0] + f[2], ch + f[1] + f[3],
                   SWP_NOACTIVATE);
}

static void activate_child(mdi_client *mc, window *next) {
    window *old = mc->active;
    if (next != 0 && (next->parent != mc->wnd || !next->mdi_child)) {
        next = 0;
    }
    if (old == next) {
        return;
    }
    const int was_max = mc->maximized;
    if (old != 0 && window_of(handle_of(old)) != 0) {
        send(old, WM_NCACTIVATE, FALSE, 0);
        send(old, WM_MDIACTIVATE, (WPARAM)handle_of(old), (LPARAM)handle_of(next));
        invalidate_frame(old);
    }
    mc->active = next;
    if (next != 0) {
        set_window_pos(next, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (was_max) {
            next->mdi_restore = next->rect;
            next->style |= WS_MAXIMIZE;
            fit_maximized_child(mc, next);
        }
    }
    if (old != 0 && was_max && window_of(handle_of(old)) != 0) {
        old->style &= ~(DWORD)WS_MAXIMIZE;
        set_window_pos(old, NULL, old->mdi_restore.left, old->mdi_restore.top,
                       old->mdi_restore.right - old->mdi_restore.left,
                       old->mdi_restore.bottom - old->mdi_restore.top,
                       SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (next != 0) {
        send(next, WM_NCACTIVATE, TRUE, 0);
        send(next, WM_MDIACTIVATE, (WPARAM)handle_of(old), (LPARAM)handle_of(next));
        invalidate_frame(next);
        if (g_active == mc->frame) {
            SetFocus(handle_of(next));
        }
    }
    update_frame_title(mc);
    if (mc->frame != 0 && mc->frame->menu != NULL) {
        mdi_menu_set_merged(mc->frame->menu, mc->maximized);
        menu_draw_bar(mc->frame);
    }
    refresh_window_menu(mc);
}

static void maximize_child(mdi_client *mc, window *child) {
    if (child == 0 || child->parent != mc->wnd || !child->mdi_child) {
        return;
    }
    if (mc->active != child) {
        activate_child(mc, child);
    }
    if (mc->maximized && (child->style & WS_MAXIMIZE) != 0) {
        return;
    }
    save_frame_title(mc);
    child->mdi_restore = child->rect;
    child->style &= ~(DWORD)WS_MINIMIZE;
    child->style |= WS_MAXIMIZE;
    mc->maximized = 1;
    fit_maximized_child(mc, child);
    update_frame_title(mc);
    if (mc->frame != 0 && mc->frame->menu != NULL) {
        mdi_menu_set_merged(mc->frame->menu, 1);
        menu_draw_bar(mc->frame);
    }
}

static void restore_child(mdi_client *mc, window *child) {
    if (child == 0 || child->parent != mc->wnd || !child->mdi_child) {
        return;
    }
    const int was_max = (child->style & WS_MAXIMIZE) != 0;
    child->style &= ~(DWORD)(WS_MAXIMIZE | WS_MINIMIZE);
    if (was_max) {
        mc->maximized = 0;
    }
    set_window_pos(child, NULL, child->mdi_restore.left, child->mdi_restore.top,
                   child->mdi_restore.right - child->mdi_restore.left,
                   child->mdi_restore.bottom - child->mdi_restore.top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
    update_frame_title(mc);
    if (mc->frame != 0 && mc->frame->menu != NULL) {
        mdi_menu_set_merged(mc->frame->menu, mc->maximized);
        menu_draw_bar(mc->frame);
    }
}

static void restore_all_maximized(mdi_client *mc) {
    if (mc->maximized && mc->active != 0) {
        restore_child(mc, mc->active);
    }
}

int mdi_child_show(window *w, int nCmdShow) {
    mdi_client *mc = client_of_child(w);
    if (mc == 0) {
        return 0;
    }
    if (nCmdShow == SW_MAXIMIZE || nCmdShow == SW_SHOWMAXIMIZED) {
        send(mc->wnd, WM_MDIMAXIMIZE, (WPARAM)handle_of(w), 0);
        return 1;
    }
    if (nCmdShow == SW_RESTORE) {
        send(mc->wnd, WM_MDIRESTORE, (WPARAM)handle_of(w), 0);
        return 1;
    }
    return 0;
}

static int collect_visible_children(mdi_client *mc, window *out[MDI_MAX_CHILDREN], int skip_disabled) {
    int n = 0;
    for (window *c = mc->wnd->child; c != 0 && n < MDI_MAX_CHILDREN; c = c->next) {
        if (!c->mdi_child || (c->style & WS_VISIBLE) == 0 || (c->style & WS_MINIMIZE) != 0) {
            continue;
        }
        if (skip_disabled && (c->style & WS_DISABLED) != 0) {
            continue;
        }
        out[n++] = c;
    }
    return n;
}

static void cascade_children(mdi_client *mc) {
    restore_all_maximized(mc);
    window *list[MDI_MAX_CHILDREN];
    const int n = collect_visible_children(mc, list, 0);
    if (n == 0) {
        return;
    }
    const int cw = client_width(mc->wnd);
    const int ch = client_height(mc->wnd);
    const int step_px = MDI_CASCADE_STEP;
    const int w = cw > 3 * step_px + 80 ? cw - 3 * step_px : (cw * 3 / 4 > 120 ? cw * 3 / 4 : cw);
    const int h = ch > 3 * step_px + 60 ? ch - 3 * step_px : (ch * 3 / 4 > 80 ? ch * 3 / 4 : ch);
    /* Place bottom-most first so the topmost stays last in the cascade. */
    for (int i = n - 1, step = 0; i >= 0; --i, ++step) {
        const int x = (step * step_px) % (cw > w ? cw - w + 1 : 1);
        const int y = (step * step_px) % (ch > h ? ch - h + 1 : 1);
        list[i]->mdi_restore.left = x;
        list[i]->mdi_restore.top = y;
        list[i]->mdi_restore.right = x + w;
        list[i]->mdi_restore.bottom = y + h;
        set_window_pos(list[i], NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

static void tile_children(mdi_client *mc, UINT flags) {
    restore_all_maximized(mc);
    window *list[MDI_MAX_CHILDREN];
    const int n = collect_visible_children(mc, list, (flags & MDITILE_SKIPDISABLED) != 0);
    if (n == 0) {
        return;
    }
    const int cw = client_width(mc->wnd);
    const int ch = client_height(mc->wnd);
    int rows = 1;
    while (rows * rows <= n) {
        ++rows;
    }
    --rows;
    int cols = (n + rows - 1) / rows;
    if ((flags & MDITILE_HORIZONTAL) != 0) {
        const int tmp = rows;
        rows = cols;
        cols = tmp;
    }
    int idx = 0;
    const int cell_h = ch / rows;
    for (int r = 0; r < rows; ++r) {
        const int y0 = r * cell_h;
        const int cols_in_row = (r == rows - 1) ? (n - idx) : cols;
        const int cell_w = cw / cols_in_row;
        for (int c = 0; c < cols_in_row && idx < n; ++c, ++idx) {
            const int x0 = c * cell_w;
            list[idx]->mdi_restore.left = x0;
            list[idx]->mdi_restore.top = y0;
            list[idx]->mdi_restore.right = x0 + cell_w;
            list[idx]->mdi_restore.bottom = y0 + cell_h;
            set_window_pos(list[idx], NULL, x0, y0, cell_w, cell_h, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
}

/* ---- Child caption drawing and hit testing ---------------------------------- */

static void child_caption_buttons(const window *w, int cap_left, int cap_top, int cap_right,
                                  RECT *rclose, RECT *rmax, RECT *rmin) {
    const int y = cap_top + (MDI_CAPTION_HEIGHT - MDI_BTN_H) / 2;
    int x = cap_right - 2;
    if (rclose != 0) {
        rclose->left = x - MDI_BTN_W;
        rclose->top = y;
        rclose->right = x;
        rclose->bottom = y + MDI_BTN_H;
        x -= MDI_BTN_W + 2;
    }
    if (rmax != 0 && (w->style & WS_MAXIMIZEBOX) != 0) {
        rmax->left = x - MDI_BTN_W;
        rmax->top = y;
        rmax->right = x;
        rmax->bottom = y + MDI_BTN_H;
        x -= MDI_BTN_W;
    } else if (rmax != 0) {
        SetRectEmpty(rmax);
    }
    if (rmin != 0 && (w->style & WS_MINIMIZEBOX) != 0) {
        rmin->left = x - MDI_BTN_W;
        rmin->top = y;
        rmin->right = x;
        rmin->bottom = y + MDI_BTN_H;
    } else if (rmin != 0) {
        SetRectEmpty(rmin);
    }
    (void)cap_left;
}

void mdi_child_nc_paint(window *w, HDC dc, RECT *r) {
    if ((w->style & WS_CAPTION) != WS_CAPTION) {
        return;
    }
    mdi_client *mc = client_of_child(w);
    const int active = mc != 0 ? (mc->active == w) : (g_active == top_of(w));
    RECT cap = {r->left, r->top, r->right, r->top + MDI_CAPTION_HEIGHT};
    if (cap.bottom > r->bottom) {
        cap.bottom = r->bottom;
    }
    fill_rect(dc, &cap, GetSysColor(active ? COLOR_ACTIVECAPTION : COLOR_INACTIVECAPTION));
    RECT rclose, rmax, rmin;
    child_caption_buttons(w, cap.left, cap.top, cap.right, &rclose, &rmax, &rmin);
    DrawFrameControl(dc, &rclose, DFC_CAPTION, DFCS_CAPTIONCLOSE);
    if (!IsRectEmpty(&rmax)) {
        DrawFrameControl(dc, &rmax, DFC_CAPTION,
                         (w->style & WS_MAXIMIZE) != 0 ? DFCS_CAPTIONRESTORE : DFCS_CAPTIONMAX);
    }
    if (!IsRectEmpty(&rmin)) {
        DrawFrameControl(dc, &rmin, DFC_CAPTION, DFCS_CAPTIONMIN);
    }
    int text_right = rclose.left;
    if (!IsRectEmpty(&rmax) && rmax.left < text_right) {
        text_right = rmax.left;
    }
    if (!IsRectEmpty(&rmin) && rmin.left < text_right) {
        text_right = rmin.left;
    }
    RECT title = {cap.left + 4, cap.top, text_right - 2, cap.bottom};
    if (title.right > title.left) {
        COLORREF old = SetTextColor(dc, GetSysColor(active ? COLOR_CAPTIONTEXT : COLOR_INACTIVECAPTIONTEXT));
        SxwSetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, w->text, -1, &title, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SetTextColor(dc, old);
    }
    r->top += MDI_CAPTION_HEIGHT;
}

LRESULT mdi_child_nc_hit(window *w, int px, int py) {
    if ((w->style & WS_CAPTION) != WS_CAPTION) {
        return HTNOWHERE;
    }
    /* px, py are relative to client origin. */
    const int cap_top = -(w->client.top - w->rect.top);
    int edge = 0;
    if ((w->style & WS_THICKFRAME) != 0) {
        edge += 4;
    } else if ((w->style & WS_DLGFRAME) != 0 || (w->ex_style & WS_EX_DLGMODALFRAME) != 0) {
        edge += 3;
    } else if ((w->style & WS_BORDER) != 0) {
        edge += 1;
    }
    if ((w->ex_style & WS_EX_CLIENTEDGE) != 0) {
        edge += 2;
    }
    if ((w->ex_style & WS_EX_STATICEDGE) != 0) {
        edge += 1;
    }
    const int y0 = cap_top + edge;
    const int y1 = y0 + MDI_CAPTION_HEIGHT;
    if (py < y0 || py >= y1) {
        return HTNOWHERE;
    }
    const int left = -(w->client.left - w->rect.left) + edge;
    const int right = left + (w->rect.right - w->rect.left) - 2 * edge;
    if (px < left || px >= right) {
        return HTNOWHERE;
    }
    RECT rclose, rmax, rmin;
    child_caption_buttons(w, left, y0, right, &rclose, &rmax, &rmin);
    POINT pt = {px, py};
    if (PtInRect(&rclose, pt)) {
        return HTCLOSE;
    }
    if (!IsRectEmpty(&rmax) && PtInRect(&rmax, pt)) {
        return HTMAXBUTTON;
    }
    if (!IsRectEmpty(&rmin) && PtInRect(&rmin, pt)) {
        return HTMINBUTTON;
    }
    return HTCAPTION;
}

int mdi_handle_menu_button(window *top, int x, int y) {
    HWND max_child = mdi_frame_maximized(top);
    if (max_child == NULL || top->menu_height == 0) {
        return 0;
    }
    if (y < 0 || y >= top->menu_height) {
        return 0;
    }
    const int w = top->surface.width;
    const int btn_top = (top->menu_height - MDI_BTN_H) / 2;
    if (y < btn_top || y >= btn_top + MDI_BTN_H) {
        return 0;
    }
    RECT rclose = {w - 2 - MDI_BTN_W, btn_top, w - 2, btn_top + MDI_BTN_H};
    RECT rrest = {rclose.left - 2 - MDI_BTN_W, btn_top, rclose.left - 2, btn_top + MDI_BTN_H};
    RECT rmin = {rrest.left - MDI_BTN_W, btn_top, rrest.left, btn_top + MDI_BTN_H};
    POINT pt = {x, y};
    if (PtInRect(&rclose, pt)) {
        send_handle(max_child, WM_SYSCOMMAND, SC_CLOSE, 0);
        return 1;
    }
    if (PtInRect(&rrest, pt)) {
        send_handle(max_child, WM_SYSCOMMAND, SC_RESTORE, 0);
        return 1;
    }
    if (PtInRect(&rmin, pt)) {
        send_handle(max_child, WM_SYSCOMMAND, SC_MINIMIZE, 0);
        return 1;
    }
    return 0;
}

/* ---- MDICLIENT window procedure --------------------------------------------- */

static window *next_child_after(mdi_client *mc, window *from, int prev) {
    window *list[MDI_MAX_CHILDREN];
    int n = 0;
    int idx = -1;
    for (window *c = mc->wnd->child; c != 0 && n < MDI_MAX_CHILDREN; c = c->next) {
        if (c->mdi_child && window_of(handle_of(c)) != 0) {
            if (c == from) {
                idx = n;
            }
            list[n++] = c;
        }
    }
    if (n == 0) {
        return 0;
    }
    if (idx < 0) {
        return list[0];
    }
    const int step = prev ? n - 1 : 1;
    return list[(idx + step) % n];
}

static LRESULT WINAPI mdiclient_proc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    window *w = window_of(hwnd);
    if (w == 0) {
        return 0;
    }
    mdi_client *mc = mdi_of(w);
    if (mc == 0 && message != WM_NCCREATE) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    switch (message) {
    case WM_NCCREATE: {
        mc = SxwHeapAllocate(sizeof(*mc), 1);
        if (mc == 0) {
            return FALSE;
        }
        mc->wnd = w;
        mc->frame = w->parent;
        w->control = mc;
        if (mc->frame != 0) {
            mc->frame->mdi_client = w;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    case WM_CREATE: {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lParam;
        if (cs != NULL && cs->lpCreateParams != NULL) {
            const CLIENTCREATESTRUCT *ccs = (const CLIENTCREATESTRUCT *)cs->lpCreateParams;
            mc->window_menu = (HMENU)ccs->hWindowMenu;
            mc->first_id = ccs->idFirstChild;
            mc->orig_menu_count = mc->window_menu != NULL ? GetMenuItemCount(mc->window_menu) : 0;
        }
        return 0;
    }
    case WM_DESTROY:
        if (mc->frame != 0 && mc->frame->mdi_client == w) {
            mc->frame->mdi_client = 0;
        }
        if (mc->title_saved) {
            set_raw_window_title(mc->frame, mc->frame_title);
            mc->title_saved = 0;
        }
        return 0;
    case WM_NCDESTROY:
        SxwHeapFree(mc);
        w->control = 0;
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_SIZE:
        if (mc->maximized && mc->active != 0 && window_of(handle_of(mc->active)) != 0) {
            fit_maximized_child(mc, mc->active);
        }
        return 0;
    case WM_MDICREATE: {
        const MDICREATESTRUCTW *mcs = (const MDICREATESTRUCTW *)lParam;
        if (mcs == NULL || mcs->szClass == NULL) {
            return 0;
        }
        const int cw = client_width(w);
        const int ch = client_height(w);
        int x = mcs->x;
        int y = mcs->y;
        int cx = mcs->cx;
        int cy = mcs->cy;
        if (x == CW_USEDEFAULT) {
            x = (mc->cascade_next * MDI_CASCADE_STEP) % (cw > 120 ? cw / 3 : 1);
            y = (mc->cascade_next * MDI_CASCADE_STEP) % (ch > 80 ? ch / 3 : 1);
            mc->cascade_next = (mc->cascade_next + 1) % 8;
        }
        if (cx == CW_USEDEFAULT) {
            cx = cw * 3 / 4 > 120 ? cw * 3 / 4 : cw;
            cy = ch * 3 / 4 > 80 ? ch * 3 / 4 : ch;
        }
        DWORD style = WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | WS_VISIBLE;
        if ((w->style & MDIS_ALLCHILDSTYLES) != 0) {
            style |= mcs->style;
        } else {
            style |= mcs->style | WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
        }
        const int want_max = mc->maximized || (mcs->style & WS_MAXIMIZE) != 0;
        HWND child_h = CreateWindowExW(WS_EX_MDICHILD, mcs->szClass, mcs->szTitle,
                                       style & ~(DWORD)(WS_MAXIMIZE | WS_VISIBLE), x, y, cx, cy, hwnd, NULL,
                                       (HINSTANCE)mcs->hOwner, (LPVOID)mcs);
        window *child = window_of(child_h);
        if (child == 0) {
            return 0;
        }
        child->mdi_child = 1;
        child->mdi_restore = child->rect;
        add_child_slot(mc, child);
        if (want_max) {
            save_frame_title(mc);
            mc->maximized = 1;
        }
        ShowWindow(child_h, SW_SHOW);
        activate_child(mc, child);
        if (want_max) {
            child->style |= WS_MAXIMIZE;
            fit_maximized_child(mc, child);
            update_frame_title(mc);
            if (mc->frame != 0 && mc->frame->menu != NULL) {
                mdi_menu_set_merged(mc->frame->menu, 1);
                menu_draw_bar(mc->frame);
            }
        }
        return (LRESULT)child_h;
    }
    case WM_MDIDESTROY: {
        window *child = window_of((HWND)wParam);
        if (child == 0 || child->parent != w || !child->mdi_child) {
            return 0;
        }
        const int slot = child_slot(mc, child);
        window *fallback = 0;
        if (mc->active == child) {
            for (window *c = w->child; c != 0; c = c->next) {
                if (c != child && c->mdi_child && window_of(handle_of(c)) != 0) {
                    fallback = c;
                    break;
                }
            }
        }
        if (slot >= 0) {
            mc->children[slot] = 0;
        }
        if (mc->active == child) {
            if (fallback != 0) {
                activate_child(mc, fallback);
            } else {
                send(child, WM_NCACTIVATE, FALSE, 0);
                send(child, WM_MDIACTIVATE, (WPARAM)handle_of(child), 0);
                mc->active = 0;
                mc->maximized = 0;
                update_frame_title(mc);
                if (mc->frame != 0 && mc->frame->menu != NULL) {
                    mdi_menu_set_merged(mc->frame->menu, 0);
                    menu_draw_bar(mc->frame);
                }
            }
        }
        DestroyWindow((HWND)wParam);
        if (count_children(mc) == 0 && mc->maximized) {
            mc->maximized = 0;
            update_frame_title(mc);
            if (mc->frame != 0 && mc->frame->menu != NULL) {
                mdi_menu_set_merged(mc->frame->menu, 0);
                menu_draw_bar(mc->frame);
            }
        }
        refresh_window_menu(mc);
        return 0;
    }
    case WM_MDIACTIVATE:
        activate_child(mc, window_of((HWND)wParam));
        return 0;
    case WM_MDIMAXIMIZE:
        maximize_child(mc, window_of((HWND)wParam));
        return 0;
    case WM_MDIRESTORE:
        restore_child(mc, window_of((HWND)wParam));
        return 0;
    case WM_MDINEXT: {
        window *from = wParam != 0 ? window_of((HWND)wParam) : mc->active;
        window *next = next_child_after(mc, from, lParam != 0);
        if (next != 0 && next != mc->active) {
            if (from != 0 && lParam == 0) {
                set_window_pos(from, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            activate_child(mc, next);
        }
        return 0;
    }
    case WM_MDICASCADE:
        cascade_children(mc);
        return TRUE;
    case WM_MDITILE:
        tile_children(mc, (UINT)wParam);
        return TRUE;
    case WM_MDIICONARRANGE:
        return 0;
    case WM_MDIGETACTIVE:
        if (lParam != 0) {
            *(BOOL *)lParam = mc->maximized ? TRUE : FALSE;
        }
        return (LRESULT)handle_of(mc->active);
    case WM_MDISETMENU: {
        HMENU old_menu = mc->frame != 0 ? mc->frame->menu : NULL;
        if (wParam != 0 && mc->frame != 0) {
            SetMenu(handle_of(mc->frame), (HMENU)wParam);
        }
        if (lParam != 0) {
            mc->window_menu = (HMENU)lParam;
            mc->orig_menu_count = GetMenuItemCount(mc->window_menu);
            mc->has_separator = 0;
            refresh_window_menu(mc);
        }
        return (LRESULT)old_menu;
    }
    case WM_MDIREFRESHMENU:
        refresh_window_menu(mc);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

/* ---- Exported MDI procedures ------------------------------------------------ */

LRESULT WINAPI DefFrameProcW(HWND hWnd, HWND hWndMDIClient, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    window *client_w = window_of(hWndMDIClient);
    mdi_client *mc = client_w != 0 ? mdi_of(client_w) : 0;
    if (mc != 0) {
        switch (uMsg) {
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) {
                set_window_pos(client_w, NULL, 0, 0, LOWORD(lParam), HIWORD(lParam),
                               SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        case WM_SETFOCUS:
            if (mc->active != 0) {
                SetFocus(handle_of(mc->active));
                return 0;
            }
            break;
        case WM_COMMAND: {
            const UINT id = LOWORD(wParam);
            if (mc->window_menu != NULL && id >= mc->first_id && id < mc->first_id + MDI_MAX_CHILDREN) {
                window *child = mc->children[id - mc->first_id];
                if (child != 0 && window_of(handle_of(child)) != 0) {
                    send(client_w, WM_MDIACTIVATE, (WPARAM)handle_of(child), 0);
                    return 0;
                }
            }
            break;
        }
        case WM_NEXTMENU:
            return 0;
        default:
            break;
        }
    }
    return DefWindowProcW(hWnd, uMsg, wParam, lParam);
}

LRESULT WINAPI DefMDIChildProcW(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    window *w = window_of(hWnd);
    mdi_client *mc = w != 0 ? client_of_child(w) : 0;
    switch (uMsg) {
    case WM_CHILDACTIVATE:
        if (mc != 0) {
            send(mc->wnd, WM_MDIACTIVATE, (WPARAM)hWnd, 0);
        }
        return 0;
    case WM_SETTEXT: {
        const LRESULT res = DefWindowProcW(hWnd, uMsg, wParam, lParam);
        mdi_child_title_changed(w);
        return res;
    }
    case WM_CLOSE:
        if (mc != 0) {
            send(mc->wnd, WM_MDIDESTROY, (WPARAM)hWnd, 0);
            return 0;
        }
        break;
    case WM_SYSCOMMAND:
        if (mc != 0) {
            switch (wParam & 0xfff0u) {
            case SC_MAXIMIZE:
                send(mc->wnd, WM_MDIMAXIMIZE, (WPARAM)hWnd, 0);
                return 0;
            case SC_RESTORE:
                send(mc->wnd, WM_MDIRESTORE, (WPARAM)hWnd, 0);
                return 0;
            case SC_CLOSE:
                send(w, WM_CLOSE, 0, 0);
                return 0;
            case SC_NEXTWINDOW:
                send(mc->wnd, WM_MDINEXT, (WPARAM)hWnd, 0);
                return 0;
            case SC_PREVWINDOW:
                send(mc->wnd, WM_MDINEXT, (WPARAM)hWnd, 1);
                return 0;
            default:
                break;
            }
        }
        break;
    case WM_NCLBUTTONDOWN:
        if (mc != 0) {
            if (wParam == HTCLOSE) {
                send(w, WM_SYSCOMMAND, SC_CLOSE, lParam);
                return 0;
            }
            if (wParam == HTMAXBUTTON) {
                send(w, WM_SYSCOMMAND, (w->style & WS_MAXIMIZE) != 0 ? SC_RESTORE : SC_MAXIMIZE, lParam);
                return 0;
            }
            if (wParam == HTMINBUTTON) {
                send(w, WM_SYSCOMMAND, SC_MINIMIZE, lParam);
                return 0;
            }
            if (mc->active != w) {
                send(mc->wnd, WM_MDIACTIVATE, (WPARAM)hWnd, 0);
            }
        }
        break;
    case WM_MOUSEACTIVATE:
        if (mc != 0 && mc->active != w) {
            send(mc->wnd, WM_MDIACTIVATE, (WPARAM)hWnd, 0);
        }
        return MA_ACTIVATE;
    case WM_SIZE:
        if (mc != 0 && mc->active == w && mc->maximized) {
            update_frame_title(mc);
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hWnd, uMsg, wParam, lParam);
}

BOOL WINAPI TranslateMDISysAccel(HWND hWndClient, LPMSG lpMsg) {
    if (lpMsg == NULL || (lpMsg->message != WM_KEYDOWN && lpMsg->message != WM_SYSKEYDOWN)) {
        return FALSE;
    }
    window *cw = window_of(hWndClient);
    mdi_client *mc = cw != 0 ? mdi_of(cw) : 0;
    if (mc == 0 || mc->active == 0) {
        return FALSE;
    }
    const int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (!ctrl) {
        return FALSE;
    }
    const int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    switch (lpMsg->wParam) {
    case VK_F4:
        send(mc->active, WM_SYSCOMMAND, SC_CLOSE, 0);
        return TRUE;
    case VK_F6:
    case VK_TAB:
        send(cw, WM_MDINEXT, (WPARAM)handle_of(mc->active), shift ? 1 : 0);
        return TRUE;
    default:
        return FALSE;
    }
}

void register_mdi_client(void) {
    static const WCHAR k_name[] = {'M', 'D', 'I', 'C', 'L', 'I', 'E', 'N', 'T', 0};
    register_system_class(CS_VREDRAW | CS_HREDRAW, mdiclient_proc, k_name, 0xc0fe,
                          (HBRUSH)(COLOR_APPWORKSPACE + 1), 16);
}
