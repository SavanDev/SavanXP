/*
 * tab.c -- SysTabControl32, the tab control (WIN32_WORDPAD_ROADMAP.md,
 * WP8c), as Windows XP's comctl32.dll version 5 answered and drew
 * fixtures/propsheet: tabs on top in the classic style, one row or several,
 * the selection by pointer and by keyboard with its notifications, and the
 * extra bytes per item a property sheet keeps. See docs/userland/WIN32.md,
 * "Tab control and property sheets".
 */
#include "comctl32_private.h"

/* Space left and right of a tab's text, and above it. */
#define PAD_X 6
#define PAD_Y 3
/* A row is the font's height and this much more. */
#define ROW_EXTRA 5
/* The first row starts here, and tabs this far from the sides. */
#define TABS_TOP 2
#define TABS_SIDE 2
/* The display area: inside the body by these. */
#define DISPLAY_SIDE 4
#define DISPLAY_TOP 2
/* The default minimum width is this many average characters, and the
 * padding. */
#define MIN_TAB_CHARS 6
#define DEFAULT_EXTRA 4

typedef struct tab_item {
    WCHAR *text;
    int image;
    DWORD state;
    RECT rect; /* where it is, unselected */
    int row;   /* its row before the rows are turned */
    BYTE *extra;
} tab_item;

typedef struct tab_control {
    HWND hwnd;
    tab_item *items;
    int count;
    int capacity;
    int selected;
    int focused;
    int extra_size;
    int rows;
    int row_height;
    int min_width; /* TCM_SETMINTABWIDTH's, -1 for the default */
    HFONT font;
    int has_focus;
} tab_control;

static tab_control *tab_of(HWND h) {
    return (tab_control *)GetWindowLongW(h, 0);
}

static HFONT tab_font(const tab_control *t) {
    return t->font != NULL ? t->font : (HFONT)GetStockObject(SYSTEM_FONT);
}

static LRESULT notify(tab_control *t, UINT code, NMHDR *header) {
    header->hwndFrom = t->hwnd;
    header->idFrom = (UINT_PTR)GetDlgCtrlID(t->hwnd);
    header->code = code;
    HWND parent = GetParent(t->hwnd);
    return parent != NULL ? SendMessageW(parent, WM_NOTIFY, header->idFrom, (LPARAM)header) : 0;
}

static LRESULT notify_code(tab_control *t, UINT code) {
    NMHDR header;
    return notify(t, code, &header);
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

/* ---- Layout -------------------------------------------------------------------------------- */

typedef struct font_metrics {
    int height;
    int average;
} font_metrics;

static font_metrics metrics_of(const tab_control *t, HDC dc) {
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    (void)t;
    font_metrics m = {tm.tmHeight, tm.tmAveCharWidth};
    return m;
}

static int default_min_width(const font_metrics *m) {
    return MIN_TAB_CHARS * m->average + 2 * PAD_X;
}

/* Every tab's place: widths from the text and the minimum, rows filled
 * left to right and, when there are several, each stretched to the
 * control's width, the row holding the selection turned to the bottom. */
static void layout(tab_control *t) {
    RECT client;
    GetClientRect(t->hwnd, &client);
    HDC dc = GetDC(t->hwnd);
    HGDIOBJ old = SelectObject(dc, tab_font(t));
    const font_metrics m = metrics_of(t, dc);
    t->row_height = m.height + ROW_EXTRA;
    const int min_width = t->min_width >= 0 ? t->min_width : default_min_width(&m);
    const int multiline = (GetWindowLongW(t->hwnd, GWL_STYLE) & TCS_MULTILINE) != 0;
    const int limit = client.right - TABS_SIDE;
    int x = TABS_SIDE;
    int row = 0;
    for (int i = 0; i < t->count; ++i) {
        tab_item *item = &t->items[i];
        SIZE size = {0, 0};
        GetTextExtentPoint32W(dc, item->text != NULL ? item->text : L"", text_length(item->text), &size);
        int width = size.cx + 2 * PAD_X;
        if (width < min_width) {
            width = min_width;
        }
        if (multiline && x != TABS_SIDE && x + width > limit) {
            ++row;
            x = TABS_SIDE;
        }
        item->row = row;
        item->rect.left = x;
        item->rect.right = x + width;
        x += width;
    }
    SelectObject(dc, old);
    ReleaseDC(t->hwnd, dc);
    t->rows = t->count > 0 ? row + 1 : 0;

    /* Several rows: each row's spare width shared among its tabs, the
     * first ones taking the remainder. */
    if (t->rows > 1) {
        for (int r = 0; r < t->rows; ++r) {
            int first = -1;
            int last = -1;
            for (int i = 0; i < t->count; ++i) {
                if (t->items[i].row == r) {
                    if (first < 0) {
                        first = i;
                    }
                    last = i;
                }
            }
            if (first < 0) {
                continue;
            }
            const int n = last - first + 1;
            const int spare = limit - t->items[last].rect.right;
            const int share = spare / n;
            int remainder = spare - share * n;
            int left = TABS_SIDE;
            for (int i = first; i <= last; ++i) {
                int width = t->items[i].rect.right - t->items[i].rect.left + share;
                if (remainder > 0) {
                    ++width;
                    --remainder;
                }
                t->items[i].rect.left = left;
                t->items[i].rect.right = left + width;
                left += width;
            }
        }
    }

    /* The rows turned so the selection's is last, next to the body. */
    const int selected_row = t->selected >= 0 && t->selected < t->count ? t->items[t->selected].row : t->rows - 1;
    for (int i = 0; i < t->count; ++i) {
        const int shown = t->rows > 0 ? ((t->items[i].row - selected_row - 1) % t->rows + t->rows) % t->rows : 0;
        t->items[i].rect.top = TABS_TOP + shown * t->row_height;
        t->items[i].rect.bottom = t->items[i].rect.top + t->row_height;
    }
}

/* Where the body starts: below the rows, or at the top without tabs. */
static int body_top(const tab_control *t) {
    return t->rows > 0 ? TABS_TOP + t->rows * t->row_height : 0;
}

static void adjust_rect(tab_control *t, BOOL larger, RECT *r) {
    const int top = body_top(t) + DISPLAY_TOP + (t->rows > 0 ? 0 : DISPLAY_SIDE - DISPLAY_TOP);
    if (larger) {
        r->left -= DISPLAY_SIDE;
        r->top -= top;
        r->right += DISPLAY_SIDE;
        r->bottom += DISPLAY_SIDE;
    } else {
        r->left += DISPLAY_SIDE;
        r->top += top;
        r->right -= DISPLAY_SIDE;
        r->bottom -= DISPLAY_SIDE;
    }
}

static void changed(tab_control *t) {
    layout(t);
    InvalidateRect(t->hwnd, NULL, TRUE);
}

/* ---- Drawing ------------------------------------------------------------------------------- */

static void fill(HDC dc, int left, int top, int right, int bottom, int colour) {
    if (right <= left || bottom <= top) {
        return;
    }
    RECT r = {left, top, right, bottom};
    FillRect(dc, &r, GetSysColorBrush(colour));
}

/* A tab's outline: the top two rows rounded, white on the left and the
 * shadow and the dark shadow on the right, down to `bottom`. */
static void draw_outline(HDC dc, int l, int t, int r, int b) {
    fill(dc, l + 2, t, r - 2, t + 1, COLOR_3DHILIGHT);
    fill(dc, l + 1, t + 1, l + 2, t + 2, COLOR_3DHILIGHT);
    fill(dc, r - 2, t + 1, r - 1, t + 2, COLOR_3DDKSHADOW);
    fill(dc, l, t + 2, l + 1, b, COLOR_3DHILIGHT);
    fill(dc, r - 2, t + 2, r - 1, b, COLOR_3DSHADOW);
    fill(dc, r - 1, t + 2, r, b, COLOR_3DDKSHADOW);
}

static void draw_text(tab_control *t, HDC dc, const tab_item *item, int left, int top) {
    if (item->text == NULL) {
        return;
    }
    (void)t;
    TextOutW(dc, left + PAD_X, top + PAD_Y, item->text, text_length(item->text));
}

static void paint(tab_control *t, HDC dc) {
    RECT client;
    GetClientRect(t->hwnd, &client);
    const int w = client.right;
    const int h = client.bottom;
    fill(dc, 0, 0, w, h, COLOR_3DFACE);

    /* The body: white above and on the left, the shadows below and on the
     * right. */
    const int top = body_top(t);
    fill(dc, 0, top, w - 1, top + 1, COLOR_3DHILIGHT);
    fill(dc, 0, top, 1, h - 1, COLOR_3DHILIGHT);
    fill(dc, 1, h - 2, w - 1, h - 1, COLOR_3DSHADOW);
    fill(dc, w - 2, top + 1, w - 1, h - 1, COLOR_3DSHADOW);
    fill(dc, w - 1, top, w, h, COLOR_3DDKSHADOW);
    fill(dc, 0, h - 1, w, h, COLOR_3DDKSHADOW);

    HGDIOBJ old_font = SelectObject(dc, tab_font(t));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
    /* With the face as background colour the focus rectangle's inverted
     * dots come out in the text colour, as Windows XP draws them. */
    SetBkColor(dc, GetSysColor(COLOR_3DFACE));
    for (int i = 0; i < t->count; ++i) {
        if (i == t->selected) {
            continue;
        }
        const RECT *r = &t->items[i].rect;
        draw_outline(dc, r->left, r->top, r->right, r->bottom);
        draw_text(t, dc, &t->items[i], r->left, r->top);
    }
    /* The selection last, two pixels larger on three sides and joined to
     * the body. */
    if (t->selected >= 0 && t->selected < t->count) {
        const tab_item *item = &t->items[t->selected];
        const int l = item->rect.left - 2;
        const int tp = item->rect.top - 2;
        const int r = item->rect.right + 2;
        const int b = item->rect.bottom + 1;
        fill(dc, l + 1, tp + 1, r - 2, b, COLOR_3DFACE);
        draw_outline(dc, l, tp, r, b);
        draw_text(t, dc, item, item->rect.left, tp);
        if (t->has_focus) {
            RECT focus = {l + 3, tp + 3, r - 3, b - 2};
            DrawFocusRect(dc, &focus);
        }
    }
    SelectObject(dc, old_font);
}

/* ---- Items --------------------------------------------------------------------------------- */

static int grow(tab_control *t) {
    if (t->count < t->capacity) {
        return 1;
    }
    const int capacity = t->capacity == 0 ? 8 : t->capacity * 2;
    tab_item *items = cc_alloc((unsigned)capacity * sizeof(tab_item));
    if (items == NULL) {
        return 0;
    }
    for (int i = 0; i < t->count; ++i) {
        items[i] = t->items[i];
    }
    cc_free(t->items);
    t->items = items;
    t->capacity = capacity;
    return 1;
}

static void set_fields(tab_control *t, tab_item *item, const TCITEMW *in) {
    if (in->mask & TCIF_TEXT) {
        cc_free(item->text);
        item->text = copy_text(in->pszText);
    }
    if (in->mask & TCIF_IMAGE) {
        item->image = in->iImage;
    }
    if (in->mask & TCIF_PARAM) {
        const BYTE *from = (const BYTE *)&in->lParam;
        for (int i = 0; i < t->extra_size; ++i) {
            item->extra[i] = from[i];
        }
    }
    if (in->mask & TCIF_STATE) {
        item->state = (item->state & ~in->dwStateMask) | (in->dwState & in->dwStateMask);
    }
}

static LRESULT insert_item(tab_control *t, int index, const TCITEMW *in) {
    if (in == NULL || index < 0 || !grow(t)) {
        return -1;
    }
    if (index > t->count) {
        index = t->count;
    }
    tab_item item;
    cc_zero(&item, sizeof item);
    item.image = -1;
    item.extra = cc_alloc((unsigned)(t->extra_size > 0 ? t->extra_size : 1));
    set_fields(t, &item, in);
    for (int i = t->count; i > index; --i) {
        t->items[i] = t->items[i - 1];
    }
    t->items[index] = item;
    ++t->count;
    if (t->count == 1) {
        t->selected = 0;
        t->focused = 0;
    } else {
        if (t->selected >= index) {
            ++t->selected;
        }
        if (t->focused >= index) {
            ++t->focused;
        }
    }
    changed(t);
    return index;
}

static LRESULT get_item(tab_control *t, int index, TCITEMW *out) {
    if (out == NULL || index < 0 || index >= t->count) {
        return FALSE;
    }
    const tab_item *item = &t->items[index];
    if (out->mask & TCIF_TEXT) {
        if (out->pszText != NULL && out->cchTextMax > 0) {
            int n = 0;
            for (; item->text != NULL && item->text[n] != 0 && n < out->cchTextMax - 1; ++n) {
                out->pszText[n] = item->text[n];
            }
            out->pszText[n] = 0;
        }
    }
    if (out->mask & TCIF_IMAGE) {
        out->iImage = item->image;
    }
    if (out->mask & TCIF_PARAM) {
        BYTE *to = (BYTE *)&out->lParam;
        for (int i = 0; i < t->extra_size; ++i) {
            to[i] = item->extra[i];
        }
    }
    if (out->mask & TCIF_STATE) {
        DWORD state = item->state;
        if (index == t->selected) {
            state |= TCIS_BUTTONPRESSED;
        }
        out->dwState = state & out->dwStateMask;
    }
    return TRUE;
}

static void free_item(tab_item *item) {
    cc_free(item->text);
    cc_free(item->extra);
}

static LRESULT delete_item(tab_control *t, int index) {
    if (index < 0 || index >= t->count) {
        return FALSE;
    }
    free_item(&t->items[index]);
    for (int i = index; i < t->count - 1; ++i) {
        t->items[i] = t->items[i + 1];
    }
    --t->count;
    if (t->selected == index) {
        t->selected = -1;
    } else if (t->selected > index) {
        --t->selected;
    }
    if (t->focused == index) {
        t->focused = t->selected;
    } else if (t->focused > index) {
        --t->focused;
    }
    if (t->count == 0) {
        t->selected = -1;
        t->focused = -1;
    }
    changed(t);
    return TRUE;
}

static void delete_all(tab_control *t) {
    for (int i = 0; i < t->count; ++i) {
        free_item(&t->items[i]);
    }
    t->count = 0;
    t->selected = -1;
    t->focused = -1;
    changed(t);
}

static int hit_test(tab_control *t, int x, int y, UINT *flags) {
    for (int i = 0; i < t->count; ++i) {
        const RECT *r = &t->items[i].rect;
        if (x >= r->left && x < r->right && y >= r->top && y < r->bottom) {
            if (flags != NULL) {
                *flags = TCHT_ONITEMLABEL;
            }
            return i;
        }
    }
    if (flags != NULL) {
        *flags = TCHT_NOWHERE;
    }
    return -1;
}

/* A change of selection the user asked for: TCN_SELCHANGING, which the
 * parent may refuse, then TCN_SELCHANGE. */
static void select_by_user(tab_control *t, int index) {
    if (index < 0 || index >= t->count || index == t->selected) {
        return;
    }
    if (notify_code(t, TCN_SELCHANGING) != 0) {
        return;
    }
    t->selected = index;
    t->focused = index;
    changed(t);
    notify_code(t, TCN_SELCHANGE);
}

static void key_down(tab_control *t, WPARAM key, LPARAM l) {
    NMTCKEYDOWN k;
    cc_zero(&k, sizeof k);
    k.wVKey = (WORD)key;
    k.flags = HIWORD(l);
    notify(t, TCN_KEYDOWN, &k.hdr);
    int index = t->selected;
    switch (key) {
    case VK_LEFT:
    case VK_UP:
        index = t->selected - 1;
        break;
    case VK_RIGHT:
    case VK_DOWN:
        index = t->selected + 1;
        break;
    case VK_HOME:
        index = 0;
        break;
    case VK_END:
        index = t->count - 1;
        break;
    default:
        return;
    }
    select_by_user(t, index);
}

/* ---- The window procedure -------------------------------------------------------------------- */

static LRESULT CALLBACK tab_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    tab_control *t = tab_of(h);
    if (t == NULL && msg != WM_NCCREATE) {
        return DefWindowProcW(h, msg, w, l);
    }
    switch (msg) {
    case WM_NCCREATE:
        t = cc_alloc(sizeof(tab_control));
        if (t == NULL) {
            return FALSE;
        }
        t->hwnd = h;
        /* Windows XP always clips a tab control's siblings: the pages
         * of a property sheet lie over it. */
        SetWindowLongW(h, GWL_STYLE, GetWindowLongW(h, GWL_STYLE) | WS_CLIPSIBLINGS);
        t->selected = -1;
        t->focused = -1;
        t->extra_size = DEFAULT_EXTRA;
        t->min_width = -1;
        SetWindowLongW(h, 0, (LONG)t);
        return DefWindowProcW(h, msg, w, l);
    case WM_CREATE:
        layout(t);
        return 0;
    case WM_NCDESTROY:
        for (int i = 0; i < t->count; ++i) {
            free_item(&t->items[i]);
        }
        cc_free(t->items);
        cc_free(t);
        SetWindowLongW(h, 0, 0);
        return DefWindowProcW(h, msg, w, l);
    case WM_SETFONT:
        t->font = (HFONT)w;
        layout(t);
        if (l) {
            InvalidateRect(h, NULL, TRUE);
        }
        return 0;
    case WM_GETFONT:
        return (LRESULT)tab_font(t);
    case WM_SIZE:
    case WM_STYLECHANGED:
        changed(t);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        paint(t, dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    case WM_SETFOCUS:
        t->has_focus = 1;
        InvalidateRect(h, NULL, TRUE);
        return 0;
    case WM_KILLFOCUS:
        t->has_focus = 0;
        InvalidateRect(h, NULL, TRUE);
        return 0;
    case WM_LBUTTONDOWN: {
        const int index = hit_test(t, (short)LOWORD(l), (short)HIWORD(l), NULL);
        if (GetWindowLongW(h, GWL_STYLE) & TCS_FOCUSONBUTTONDOWN) {
            SetFocus(h);
        }
        select_by_user(t, index);
        return 0;
    }
    case WM_LBUTTONUP:
        notify_code(t, NM_CLICK);
        return 0;
    case WM_RBUTTONUP:
        notify_code(t, NM_RCLICK);
        return 0;
    case WM_KEYDOWN:
        key_down(t, w, l);
        return 0;

    case TCM_GETITEMCOUNT:
        return t->count;
    case TCM_INSERTITEMW:
        return insert_item(t, (int)w, (const TCITEMW *)l);
    case TCM_SETITEMW: {
        const TCITEMW *in = (const TCITEMW *)l;
        if (in == NULL || (int)w < 0 || (int)w >= t->count) {
            return FALSE;
        }
        set_fields(t, &t->items[w], in);
        changed(t);
        return TRUE;
    }
    case TCM_GETITEMW:
        return get_item(t, (int)w, (TCITEMW *)l);
    case TCM_DELETEITEM:
        return delete_item(t, (int)w);
    case TCM_DELETEALLITEMS:
        delete_all(t);
        return TRUE;
    case TCM_GETITEMRECT: {
        RECT *r = (RECT *)l;
        if (r == NULL) {
            return FALSE;
        }
        if ((int)w < 0 || (int)w >= t->count) {
            r->left = r->top = r->right = 0;
            r->bottom = t->row_height;
            return FALSE;
        }
        *r = t->items[w].rect;
        return TRUE;
    }
    case TCM_GETCURSEL:
        return t->selected;
    case TCM_SETCURSEL: {
        const int index = (int)w;
        if (index < 0 || index >= t->count) {
            return -1;
        }
        const int previous = t->selected;
        t->selected = index;
        t->focused = index;
        changed(t);
        return previous;
    }
    case TCM_GETCURFOCUS:
        return t->focused;
    case TCM_SETCURFOCUS:
        if ((int)w >= 0 && (int)w < t->count) {
            select_by_user(t, (int)w);
        }
        return 0;
    case TCM_HITTEST: {
        TCHITTESTINFO *info = (TCHITTESTINFO *)l;
        return info != NULL ? hit_test(t, info->pt.x, info->pt.y, &info->flags) : -1;
    }
    case TCM_SETITEMEXTRA:
        if (t->count != 0 || (int)w < 0) {
            return FALSE;
        }
        t->extra_size = (int)w;
        return TRUE;
    case TCM_ADJUSTRECT:
        if (l != 0) {
            adjust_rect(t, (BOOL)w, (RECT *)l);
        }
        return 0;
    case TCM_GETROWCOUNT:
        return t->rows;
    case TCM_SETMINTABWIDTH: {
        HDC dc = GetDC(h);
        HGDIOBJ old = SelectObject(dc, tab_font(t));
        const font_metrics m = metrics_of(t, dc);
        SelectObject(dc, old);
        ReleaseDC(h, dc);
        const int previous = t->min_width >= 0 ? t->min_width : default_min_width(&m);
        t->min_width = (int)l < 0 ? -1 : (int)l;
        changed(t);
        return previous;
    }
    case TCM_GETIMAGELIST:
    case TCM_GETTOOLTIPS:
        return 0;
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

BOOL cc_register_tab(HINSTANCE instance) {
    WNDCLASSW wc;
    cc_zero(&wc, sizeof wc);
    wc.style = CS_GLOBALCLASS | CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = tab_proc;
    wc.cbWndExtra = sizeof(void *);
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = WC_TABCONTROLW;
    return RegisterClassW(&wc) != 0;
}
