/*
 * listview.c -- SysListView32, the list view (WIN32_WORDPAD_ROADMAP.md,
 * WP8e), as far as comdlg32's Open and Save As dialogs use it: items with a
 * text, an image, a state and a parameter, laid out as the List view lays
 * them out (top to bottom, then column after column, scrolled sideways),
 * one selection, its notifications, and the pointer and the keyboard. Every
 * view is drawn as the List view; the other views are not written. See
 * docs/userland/WIN32.md, "Open and Save As".
 */
#include "comctl32_private.h"

/* Space around an item's label, between its icon and its label, and
 * between columns. */
#define LABEL_PAD 2
#define ICON_GAP 2
#define COLUMN_GAP 8
/* The narrowest a column gets. */
#define MIN_COLUMN 40

typedef struct lv_item {
    WCHAR *text;
    int image;
    UINT state;
    LPARAM param;
} lv_item;

typedef struct list_view {
    HWND hwnd;
    lv_item *items;
    int count;
    int capacity;
    HIMAGELIST images[3];
    DWORD view;
    DWORD ex_style;
    HFONT font;
    int has_focus;
    int item_height;
    int column_width;
    int rows;       /* items per column */
    int first;      /* first column shown */
    int columns;    /* columns the items fill */
    int visible;    /* columns that fit whole */
    WCHAR search[32];
    int search_length;
    DWORD search_time;
} list_view;

typedef struct nm_item_activate {
    NMHDR hdr;
    int iItem;
    int iSubItem;
    UINT uNewState;
    UINT uOldState;
    UINT uChanged;
    POINT ptAction;
    LPARAM lParam;
    UINT uKeyFlags;
} nm_item_activate;

static list_view *lv_of(HWND h) {
    return (list_view *)GetWindowLongW(h, 0);
}

static HFONT lv_font(const list_view *v) {
    return v->font != NULL ? v->font : (HFONT)GetStockObject(SYSTEM_FONT);
}

static int text_length(const WCHAR *text) {
    int n = 0;
    while (text != NULL && text[n] != 0) {
        ++n;
    }
    return n;
}

static WCHAR *copy_text(const WCHAR *text) {
    const int n = text_length(text);
    WCHAR *copy = cc_alloc((unsigned)(n + 1) * sizeof(WCHAR));
    if (copy != NULL) {
        for (int i = 0; i < n; ++i) {
            copy[i] = text[i];
        }
        copy[n] = 0;
    }
    return copy;
}

static WCHAR fold(WCHAR c) {
    return c >= 'a' && c <= 'z' ? (WCHAR)(c - 32) : c;
}

/* ---- Notifications ------------------------------------------------------------------------- */

static LRESULT notify(list_view *v, UINT code, NMHDR *header) {
    header->hwndFrom = v->hwnd;
    header->idFrom = (UINT_PTR)GetDlgCtrlID(v->hwnd);
    header->code = code;
    HWND parent = GetParent(v->hwnd);
    return parent != NULL ? SendMessageW(parent, WM_NOTIFY, header->idFrom, (LPARAM)header) : 0;
}

static LRESULT notify_code(list_view *v, UINT code) {
    NMHDR header;
    return notify(v, code, &header);
}

static LRESULT notify_item(list_view *v, UINT code, int index, UINT new_state, UINT old_state, UINT changed) {
    NMLISTVIEW n;
    cc_zero(&n, sizeof n);
    n.iItem = index;
    n.uNewState = new_state;
    n.uOldState = old_state;
    n.uChanged = changed;
    if (index >= 0 && index < v->count) {
        n.lParam = v->items[index].param;
    }
    return notify(v, code, &n.hdr);
}

static void notify_activate(list_view *v, UINT code, int index, int x, int y) {
    nm_item_activate n;
    cc_zero(&n, sizeof n);
    n.iItem = index;
    n.ptAction.x = x;
    n.ptAction.y = y;
    if (index >= 0 && index < v->count) {
        n.lParam = v->items[index].param;
    }
    notify(v, code, &n.hdr);
}

/* ---- Layout -------------------------------------------------------------------------------- */

static void icon_size(const list_view *v, int *cx, int *cy) {
    *cx = 0;
    *cy = 0;
    if (v->images[LVSIL_SMALL] != NULL) {
        ImageList_GetIconSize(v->images[LVSIL_SMALL], cx, cy);
    }
}

static int label_width(HDC dc, const WCHAR *text) {
    SIZE s = {0, 0};
    GetTextExtentPoint32W(dc, text != NULL ? text : (const WCHAR *)L"", text_length(text), &s);
    return s.cx;
}

/* The columns' width from the widest label, the items' height from the
 * font and the icons, then how many fit, and the scroll bar. */
static void layout(list_view *v) {
    int cx;
    int cy;
    icon_size(v, &cx, &cy);
    HDC dc = GetDC(v->hwnd);
    HGDIOBJ old = SelectObject(dc, lv_font(v));
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    int widest = 0;
    for (int i = 0; i < v->count; ++i) {
        const int w = label_width(dc, v->items[i].text);
        if (w > widest) {
            widest = w;
        }
    }
    SelectObject(dc, old);
    ReleaseDC(v->hwnd, dc);

    v->item_height = (tm.tmHeight > cy ? tm.tmHeight : cy) + 1;
    v->column_width = cx + (cx > 0 ? ICON_GAP : 0) + widest + 2 * LABEL_PAD + COLUMN_GAP;
    if (v->column_width < MIN_COLUMN) {
        v->column_width = MIN_COLUMN;
    }
    for (int pass = 0; pass < 2; ++pass) {
        RECT client;
        GetClientRect(v->hwnd, &client);
        v->rows = client.bottom / v->item_height;
        if (v->rows < 1) {
            v->rows = 1;
        }
        v->columns = (v->count + v->rows - 1) / v->rows;
        v->visible = client.right / v->column_width;
        if (v->visible < 1) {
            v->visible = 1;
        }
        const int needs_bar = v->columns > v->visible && !(GetWindowLongW(v->hwnd, GWL_STYLE) & LVS_NOSCROLL);
        SCROLLINFO si;
        cc_zero(&si, sizeof si);
        si.cbSize = sizeof si;
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMin = 0;
        si.nMax = needs_bar ? v->columns - 1 : 0;
        si.nPage = needs_bar ? (UINT)v->visible : 0;
        if (v->first > v->columns - v->visible) {
            v->first = v->columns - v->visible;
        }
        if (v->first < 0 || !needs_bar) {
            v->first = 0;
        }
        si.nPos = v->first;
        SetScrollInfo(v->hwnd, SB_HORZ, &si, TRUE);
    }
}

static void changed(list_view *v) {
    layout(v);
    InvalidateRect(v->hwnd, NULL, TRUE);
}

/* Where an item is: the whole cell, its icon or its label. */
static void item_rect(const list_view *v, int index, int part, RECT *r) {
    int cx;
    int cy;
    icon_size(v, &cx, &cy);
    const int column = index / v->rows - v->first;
    const int row = index % v->rows;
    r->left = column * v->column_width;
    r->top = row * v->item_height;
    r->right = r->left + v->column_width - COLUMN_GAP;
    r->bottom = r->top + v->item_height;
    if (part == LVIR_ICON) {
        r->right = r->left + cx;
    } else if (part == LVIR_LABEL) {
        r->left += cx + (cx > 0 ? ICON_GAP : 0);
        HDC dc = GetDC(v->hwnd);
        HGDIOBJ old = SelectObject(dc, lv_font(v));
        r->right = r->left + label_width(dc, v->items[index].text) + 2 * LABEL_PAD;
        SelectObject(dc, old);
        ReleaseDC(v->hwnd, dc);
    }
}

static int hit_test(const list_view *v, int x, int y, UINT *flags) {
    if (flags != NULL) {
        *flags = LVHT_NOWHERE;
    }
    if (x < 0 || y < 0 || v->item_height <= 0) {
        return -1;
    }
    const int row = y / v->item_height;
    const int column = x / v->column_width + v->first;
    if (row >= v->rows) {
        return -1;
    }
    const int index = column * v->rows + row;
    if (index < 0 || index >= v->count) {
        return -1;
    }
    RECT icon;
    RECT label;
    item_rect(v, index, LVIR_ICON, &icon);
    item_rect(v, index, LVIR_LABEL, &label);
    if (x >= icon.left && x < icon.right) {
        if (flags != NULL) {
            *flags = LVHT_ONITEMICON;
        }
        return index;
    }
    if (x >= label.left && x < label.right) {
        if (flags != NULL) {
            *flags = LVHT_ONITEMLABEL;
        }
        return index;
    }
    return -1;
}

static void ensure_visible(list_view *v, int index) {
    if (index < 0 || index >= v->count) {
        return;
    }
    const int column = index / v->rows;
    int first = v->first;
    if (column < first) {
        first = column;
    } else if (column >= first + v->visible) {
        first = column - v->visible + 1;
    }
    if (first != v->first) {
        v->first = first;
        changed(v);
    }
}

/* ---- Painting ------------------------------------------------------------------------------ */

static void paint(list_view *v, HDC dc) {
    RECT client;
    GetClientRect(v->hwnd, &client);
    FillRect(dc, &client, GetSysColorBrush(COLOR_WINDOW));
    HGDIOBJ old = SelectObject(dc, lv_font(v));
    SetBkMode(dc, TRANSPARENT);
    const int show_always = (GetWindowLongW(v->hwnd, GWL_STYLE) & LVS_SHOWSELALWAYS) != 0;
    const int start = v->first * v->rows;
    const int end = (v->first + v->visible + 1) * v->rows;
    for (int i = start; i < v->count && i < end; ++i) {
        const lv_item *it = &v->items[i];
        RECT icon;
        RECT label;
        item_rect(v, i, LVIR_ICON, &icon);
        item_rect(v, i, LVIR_LABEL, &label);
        const int selected = (it->state & LVIS_SELECTED) != 0 && (v->has_focus || show_always);
        if (v->images[LVSIL_SMALL] != NULL && it->image >= 0) {
            int cx;
            int cy;
            icon_size(v, &cx, &cy);
            ImageList_Draw(v->images[LVSIL_SMALL], it->image, dc, icon.left, icon.top + (v->item_height - cy) / 2,
                           selected && v->has_focus ? ILD_SELECTED : ILD_NORMAL);
        }
        if (selected) {
            FillRect(dc, &label, GetSysColorBrush(v->has_focus ? COLOR_HIGHLIGHT : COLOR_BTNFACE));
        }
        SetTextColor(dc, GetSysColor(selected && v->has_focus ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
        RECT text = label;
        text.left += LABEL_PAD;
        DrawTextW(dc, it->text != NULL ? it->text : (const WCHAR *)L"", -1, &text,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        if (v->has_focus && (it->state & LVIS_FOCUSED) != 0) {
            DrawFocusRect(dc, &label);
        }
    }
    SelectObject(dc, old);
}

/* ---- Items --------------------------------------------------------------------------------- */

static void invalidate_item(list_view *v, int index) {
    if (index >= 0 && index < v->count) {
        RECT r;
        item_rect(v, index, LVIR_BOUNDS, &r);
        InvalidateRect(v->hwnd, &r, TRUE);
    }
}

/* One item's state changed under mask, with LVN_ITEMCHANGING (which may
 * refuse it) and LVN_ITEMCHANGED. */
static BOOL set_state_one(list_view *v, int index, UINT state, UINT mask) {
    lv_item *it = &v->items[index];
    const UINT now = (it->state & ~mask) | (state & mask);
    if (now == it->state) {
        return TRUE;
    }
    if (notify_item(v, LVN_ITEMCHANGING, index, now, it->state, LVIF_STATE)) {
        return FALSE;
    }
    const UINT before = it->state;
    it->state = now;
    invalidate_item(v, index);
    notify_item(v, LVN_ITEMCHANGED, index, now, before, LVIF_STATE);
    return TRUE;
}

/* A state for one item, or for all with -1. One item focused, and with
 * LVS_SINGLESEL one selected: the others lose it first. */
static BOOL set_state(list_view *v, int index, UINT state, UINT mask) {
    if (index == -1) {
        for (int i = 0; i < v->count; ++i) {
            set_state_one(v, i, state, mask);
        }
        return TRUE;
    }
    if (index < 0 || index >= v->count) {
        return FALSE;
    }
    const int single = (GetWindowLongW(v->hwnd, GWL_STYLE) & LVS_SINGLESEL) != 0;
    for (int i = 0; i < v->count; ++i) {
        if (i == index) {
            continue;
        }
        UINT drop = 0;
        if ((mask & state & LVIS_FOCUSED) != 0) {
            drop |= LVIS_FOCUSED;
        }
        if (single && (mask & state & LVIS_SELECTED) != 0) {
            drop |= LVIS_SELECTED;
        }
        if ((v->items[i].state & drop) != 0) {
            set_state_one(v, i, 0, drop);
        }
    }
    return set_state_one(v, index, state, mask);
}

static int focused_item(const list_view *v) {
    for (int i = 0; i < v->count; ++i) {
        if (v->items[i].state & LVIS_FOCUSED) {
            return i;
        }
    }
    return -1;
}

static int insert_item(list_view *v, const LVITEMW *in) {
    if (in == NULL) {
        return -1;
    }
    if (v->count == v->capacity) {
        const int capacity = v->capacity == 0 ? 16 : v->capacity * 2;
        lv_item *items = cc_alloc((unsigned)capacity * sizeof(lv_item));
        if (items == NULL) {
            return -1;
        }
        for (int i = 0; i < v->count; ++i) {
            items[i] = v->items[i];
        }
        cc_free(v->items);
        v->items = items;
        v->capacity = capacity;
    }
    int index = in->iItem;
    if (index < 0 || index > v->count) {
        index = v->count;
    }
    for (int i = v->count; i > index; --i) {
        v->items[i] = v->items[i - 1];
    }
    lv_item *it = &v->items[index];
    cc_zero(it, sizeof *it);
    if (in->mask & LVIF_TEXT) {
        it->text = copy_text(in->pszText);
    }
    if (in->mask & LVIF_IMAGE) {
        it->image = in->iImage;
    }
    if (in->mask & LVIF_PARAM) {
        it->param = in->lParam;
    }
    if (in->mask & LVIF_STATE) {
        it->state = in->state & in->stateMask;
    }
    ++v->count;
    changed(v);
    notify_item(v, LVN_INSERTITEM, index, 0, 0, 0);
    return index;
}

static void free_item(lv_item *it) {
    cc_free(it->text);
    it->text = NULL;
}

static BOOL delete_item(list_view *v, int index) {
    if (index < 0 || index >= v->count) {
        return FALSE;
    }
    notify_item(v, LVN_DELETEITEM, index, 0, 0, 0);
    free_item(&v->items[index]);
    for (int i = index; i + 1 < v->count; ++i) {
        v->items[i] = v->items[i + 1];
    }
    --v->count;
    changed(v);
    return TRUE;
}

static void delete_all(list_view *v) {
    if (v->count == 0) {
        return;
    }
    const LRESULT quiet = notify_item(v, LVN_DELETEALLITEMS, -1, 0, 0, 0);
    for (int i = 0; i < v->count; ++i) {
        if (!quiet) {
            notify_item(v, LVN_DELETEITEM, i, 0, 0, 0);
        }
        free_item(&v->items[i]);
    }
    v->count = 0;
    v->first = 0;
    changed(v);
}

static int copy_out(const WCHAR *text, WCHAR *to, int room) {
    if (to == NULL || room <= 0) {
        return 0;
    }
    int n = 0;
    for (; text != NULL && text[n] != 0 && n < room - 1; ++n) {
        to[n] = text[n];
    }
    to[n] = 0;
    return n;
}

static BOOL get_item(list_view *v, LVITEMW *out) {
    if (out == NULL || out->iItem < 0 || out->iItem >= v->count) {
        return FALSE;
    }
    const lv_item *it = &v->items[out->iItem];
    if (out->mask & LVIF_TEXT) {
        copy_out(it->text, out->pszText, out->cchTextMax);
    }
    if (out->mask & LVIF_IMAGE) {
        out->iImage = it->image;
    }
    if (out->mask & LVIF_PARAM) {
        out->lParam = it->param;
    }
    if (out->mask & LVIF_STATE) {
        out->state = it->state & out->stateMask;
    }
    return TRUE;
}

static BOOL set_item(list_view *v, const LVITEMW *in) {
    if (in == NULL || in->iItem < 0 || in->iItem >= v->count) {
        return FALSE;
    }
    lv_item *it = &v->items[in->iItem];
    if (in->mask & LVIF_TEXT) {
        cc_free(it->text);
        it->text = copy_text(in->pszText);
    }
    if (in->mask & LVIF_IMAGE) {
        it->image = in->iImage;
    }
    if (in->mask & LVIF_PARAM) {
        it->param = in->lParam;
    }
    if (in->mask & (LVIF_TEXT | LVIF_IMAGE)) {
        changed(v);
    }
    if (in->mask & LVIF_STATE) {
        set_state(v, in->iItem, in->state, in->stateMask);
    }
    return TRUE;
}

/* LVM_GETNEXTITEM: the next item after start (or the first with -1) that
 * has every state flags asks for, or the neighbour in a direction. */
static int next_item(const list_view *v, int start, UINT flags) {
    const UINT want = flags & (LVNI_FOCUSED | LVNI_SELECTED);
    if (flags & (LVNI_ABOVE | LVNI_BELOW | LVNI_TOLEFT | LVNI_TORIGHT)) {
        int i = start;
        for (;;) {
            if (flags & LVNI_ABOVE) {
                i = i % v->rows == 0 ? -1 : i - 1;
            } else if (flags & LVNI_BELOW) {
                i = i % v->rows == v->rows - 1 ? -1 : i + 1;
            } else if (flags & LVNI_TOLEFT) {
                i -= v->rows;
            } else {
                i += v->rows;
            }
            if (i < 0 || i >= v->count) {
                return -1;
            }
            if ((v->items[i].state & want) == want) {
                return i;
            }
        }
    }
    for (int i = start + 1; i < v->count; ++i) {
        if ((v->items[i].state & want) == want) {
            return i;
        }
    }
    return -1;
}

static int find_item(const list_view *v, int start, const LVFINDINFOW *f) {
    if (f == NULL) {
        return -1;
    }
    for (int i = start + 1; i < v->count; ++i) {
        const lv_item *it = &v->items[i];
        if (f->flags & LVFI_PARAM) {
            if (it->param == f->lParam) {
                return i;
            }
            continue;
        }
        if ((f->flags & (LVFI_STRING | LVFI_PARTIAL)) && f->psz != NULL && it->text != NULL) {
            int k = 0;
            while (f->psz[k] != 0 && fold(f->psz[k]) == fold(it->text[k])) {
                ++k;
            }
            if (f->psz[k] == 0 && ((f->flags & LVFI_PARTIAL) || it->text[k] == 0)) {
                return i;
            }
        }
    }
    return -1;
}

/* ---- Input --------------------------------------------------------------------------------- */

/* The item the user moved to: focused, the only one selected, in sight. */
static void move_to(list_view *v, int index) {
    if (index < 0 || index >= v->count) {
        return;
    }
    set_state(v, index, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
    ensure_visible(v, index);
}

static void key_down(list_view *v, WPARAM key) {
    NMLVKEYDOWN n;
    cc_zero(&n, sizeof n);
    n.wVKey = (WORD)key;
    notify(v, LVN_KEYDOWN, &n.hdr);
    const int at = focused_item(v);
    int to = at;
    switch (key) {
    case VK_UP:
        to = at < 0 ? 0 : at - 1;
        break;
    case VK_DOWN:
        to = at < 0 ? 0 : at + 1;
        break;
    case VK_LEFT:
        to = at < 0 ? 0 : at - v->rows;
        break;
    case VK_RIGHT:
        to = at < 0 ? 0 : at + v->rows;
        if (to >= v->count && at / v->rows < v->columns - 1) {
            to = v->count - 1;
        }
        break;
    case VK_HOME:
        to = 0;
        break;
    case VK_END:
        to = v->count - 1;
        break;
    case VK_PRIOR:
        to = at < 0 ? 0 : at - v->rows * v->visible;
        if (to < 0) {
            to = 0;
        }
        break;
    case VK_NEXT:
        to = at < 0 ? 0 : at + v->rows * v->visible;
        if (to >= v->count) {
            to = v->count - 1;
        }
        break;
    case VK_SPACE:
        if (at >= 0) {
            move_to(v, at);
        }
        return;
    case VK_RETURN:
        notify_code(v, NM_RETURN);
        return;
    default:
        return;
    }
    if (to >= 0 && to < v->count && to != at) {
        move_to(v, to);
    }
}

/* Typing finds the next item whose label starts with what was typed; a
 * pause starts a new search. */
static void char_typed(list_view *v, WCHAR c) {
    if (c < ' ' || v->count == 0) {
        return;
    }
    const DWORD now = (DWORD)GetMessageTime();
    if (now - v->search_time > 1000u) {
        v->search_length = 0;
    }
    v->search_time = now;
    if (v->search_length < 31) {
        v->search[v->search_length++] = c;
    }
    v->search[v->search_length] = 0;
    const int at = focused_item(v);
    LVFINDINFOW f;
    cc_zero(&f, sizeof f);
    f.flags = LVFI_PARTIAL;
    f.psz = v->search;
    const int from = v->search_length == 1 ? at : at - 1;
    int found = find_item(v, from, &f);
    if (found < 0) {
        found = find_item(v, -1, &f);
    }
    if (found >= 0) {
        move_to(v, found);
    }
}

static void scroll(list_view *v, int request) {
    int first = v->first;
    switch (request) {
    case SB_LINELEFT:
        --first;
        break;
    case SB_LINERIGHT:
        ++first;
        break;
    case SB_PAGELEFT:
        first -= v->visible;
        break;
    case SB_PAGERIGHT:
        first += v->visible;
        break;
    case SB_THUMBTRACK:
    case SB_THUMBPOSITION: {
        SCROLLINFO si;
        cc_zero(&si, sizeof si);
        si.cbSize = sizeof si;
        si.fMask = SIF_TRACKPOS;
        GetScrollInfo(v->hwnd, SB_HORZ, &si);
        first = si.nTrackPos;
        break;
    }
    case SB_LEFT:
        first = 0;
        break;
    case SB_RIGHT:
        first = v->columns;
        break;
    default:
        return;
    }
    if (first > v->columns - v->visible) {
        first = v->columns - v->visible;
    }
    if (first < 0) {
        first = 0;
    }
    if (first != v->first) {
        v->first = first;
        changed(v);
    }
}

/* ---- The window procedure -------------------------------------------------------------------- */

static LRESULT CALLBACK lv_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    list_view *v = lv_of(h);
    if (v == NULL && msg != WM_NCCREATE) {
        return DefWindowProcW(h, msg, w, l);
    }
    switch (msg) {
    case WM_NCCREATE:
        v = cc_alloc(sizeof(list_view));
        if (v == NULL) {
            return FALSE;
        }
        v->hwnd = h;
        v->view = (DWORD)GetWindowLongW(h, GWL_STYLE) & LVS_TYPEMASK;
        v->rows = 1;
        v->item_height = 1;
        v->column_width = MIN_COLUMN;
        SetWindowLongW(h, 0, (LONG)v);
        return DefWindowProcW(h, msg, w, l);
    case WM_CREATE:
        layout(v);
        return 0;
    case WM_NCDESTROY: {
        const int shared = (GetWindowLongW(h, GWL_STYLE) & LVS_SHAREIMAGELISTS) != 0;
        for (int i = 0; i < v->count; ++i) {
            free_item(&v->items[i]);
        }
        for (int i = 0; i < 3; ++i) {
            if (!shared && v->images[i] != NULL) {
                ImageList_Destroy(v->images[i]);
            }
        }
        cc_free(v->items);
        cc_free(v);
        SetWindowLongW(h, 0, 0);
        return DefWindowProcW(h, msg, w, l);
    }
    case WM_SETFONT:
        v->font = (HFONT)w;
        layout(v);
        if (l) {
            InvalidateRect(h, NULL, TRUE);
        }
        return 0;
    case WM_GETFONT:
        return (LRESULT)v->font;
    case WM_SIZE:
    case WM_STYLECHANGED:
        changed(v);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        paint(v, dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    case WM_SETFOCUS:
        v->has_focus = 1;
        InvalidateRect(h, NULL, TRUE);
        notify_code(v, NM_SETFOCUS);
        return 0;
    case WM_KILLFOCUS:
        v->has_focus = 0;
        InvalidateRect(h, NULL, TRUE);
        notify_code(v, NM_KILLFOCUS);
        return 0;
    case WM_LBUTTONDOWN: {
        const int x = (short)LOWORD(l);
        const int y = (short)HIWORD(l);
        SetFocus(h);
        const int index = hit_test(v, x, y, NULL);
        if (index >= 0) {
            move_to(v, index);
        } else {
            set_state(v, -1, 0, LVIS_SELECTED);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const int x = (short)LOWORD(l);
        const int y = (short)HIWORD(l);
        notify_activate(v, NM_CLICK, hit_test(v, x, y, NULL), x, y);
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        const int x = (short)LOWORD(l);
        const int y = (short)HIWORD(l);
        notify_activate(v, NM_DBLCLK, hit_test(v, x, y, NULL), x, y);
        return 0;
    }
    case WM_RBUTTONUP: {
        const int x = (short)LOWORD(l);
        const int y = (short)HIWORD(l);
        notify_activate(v, NM_RCLICK, hit_test(v, x, y, NULL), x, y);
        return 0;
    }
    case WM_KEYDOWN:
        key_down(v, w);
        return 0;
    case WM_CHAR:
        char_typed(v, (WCHAR)w);
        return 0;
    case WM_HSCROLL:
        scroll(v, LOWORD(w));
        return 0;

    case LVM_GETIMAGELIST:
        return w < 3 ? (LRESULT)v->images[w] : 0;
    case LVM_SETIMAGELIST: {
        if (w >= 3) {
            return 0;
        }
        HIMAGELIST previous = v->images[w];
        v->images[w] = (HIMAGELIST)l;
        changed(v);
        return (LRESULT)previous;
    }
    case LVM_GETITEMCOUNT:
        return v->count;
    case LVM_INSERTITEMW:
        return insert_item(v, (const LVITEMW *)l);
    case LVM_GETITEMW:
        return get_item(v, (LVITEMW *)l);
    case LVM_SETITEMW:
        return set_item(v, (const LVITEMW *)l);
    case LVM_DELETEITEM:
        return delete_item(v, (int)w);
    case LVM_DELETEALLITEMS:
        delete_all(v);
        return TRUE;
    case LVM_GETNEXTITEM:
        return next_item(v, (int)w, (UINT)LOWORD(l));
    case LVM_FINDITEMW:
        return find_item(v, (int)w, (const LVFINDINFOW *)l);
    case LVM_GETITEMRECT: {
        RECT *r = (RECT *)l;
        if (r == NULL || (int)w < 0 || (int)w >= v->count) {
            return FALSE;
        }
        item_rect(v, (int)w, r->left, r);
        return TRUE;
    }
    case LVM_HITTEST: {
        LVHITTESTINFO *info = (LVHITTESTINFO *)l;
        if (info == NULL) {
            return -1;
        }
        info->iItem = hit_test(v, info->pt.x, info->pt.y, &info->flags);
        info->iSubItem = 0;
        return info->iItem;
    }
    case LVM_ENSUREVISIBLE:
        ensure_visible(v, (int)w);
        return TRUE;
    case LVM_GETTOPINDEX:
        return v->first * v->rows;
    case LVM_GETCOUNTPERPAGE:
        return v->rows * v->visible;
    case LVM_SETITEMSTATE: {
        const LVITEMW *in = (const LVITEMW *)l;
        return in != NULL ? set_state(v, (int)w, in->state, in->stateMask) : FALSE;
    }
    case LVM_GETITEMSTATE:
        return (int)w >= 0 && (int)w < v->count ? v->items[w].state & (UINT)l : 0;
    case LVM_GETSELECTEDCOUNT: {
        int n = 0;
        for (int i = 0; i < v->count; ++i) {
            n += (v->items[i].state & LVIS_SELECTED) != 0;
        }
        return n;
    }
    case LVM_GETITEMTEXTW: {
        LVITEMW *out = (LVITEMW *)l;
        if (out == NULL || (int)w < 0 || (int)w >= v->count) {
            return 0;
        }
        return copy_out(v->items[w].text, out->pszText, out->cchTextMax);
    }
    case LVM_SETITEMTEXTW: {
        const LVITEMW *in = (const LVITEMW *)l;
        if (in == NULL || (int)w < 0 || (int)w >= v->count) {
            return FALSE;
        }
        cc_free(v->items[w].text);
        v->items[w].text = copy_text(in->pszText);
        changed(v);
        return TRUE;
    }
    case LVM_SETEXTENDEDLISTVIEWSTYLE: {
        const DWORD previous = v->ex_style;
        const DWORD mask = w != 0 ? (DWORD)w : 0xffffffffu;
        v->ex_style = (v->ex_style & ~mask) | ((DWORD)l & mask);
        return previous;
    }
    case LVM_GETEXTENDEDLISTVIEWSTYLE:
        return v->ex_style;
    case LVM_SETVIEW:
        if (w > LV_VIEW_LIST) {
            return -1;
        }
        v->view = (DWORD)w;
        changed(v);
        return 1;
    case LVM_GETVIEW:
        return v->view;
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

BOOL cc_register_listview(HINSTANCE instance) {
    WNDCLASSW wc;
    cc_zero(&wc, sizeof wc);
    wc.style = CS_GLOBALCLASS | CS_DBLCLKS;
    wc.lpfnWndProc = lv_proc;
    wc.cbWndExtra = sizeof(void *);
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = WC_LISTVIEWW;
    return RegisterClassW(&wc) != 0;
}
