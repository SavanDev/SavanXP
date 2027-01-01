/*
 * status.c -- msctls_statusbar32, the status bar (WIN32_WORDPAD_ROADMAP.md,
 * WP8a), as Windows XP's comctl32.dll version 5 answered and drew
 * fixtures/statusbar: parts with text in three places, owner-drawn parts,
 * the simple mode MFC's menu help uses, a size grip, and a height that
 * follows the font. See docs/userland/WIN32.md, "Status bar".
 */
#include "comctl32_private.h"

#define MAX_PARTS 255
/* SB_GETBORDERS: none at the sides, two rows above, two pixels between
 * parts. */
#define BORDER_X 0
#define BORDER_Y 2
#define BORDER_GAP 2
/* The size grip's square, and where the pointer resizes the parent. */
#define GRIP_SIZE 13
#define GRIP_HIT 14
/* SB_GETRECT keeps a part this far from the right edge, grip or not. */
#define RECT_RIGHT_GAP 15
#define CLR_DEFAULT 0xff000000u

typedef struct sb_part {
    int edge;       /* its right edge, -1 for the client area's */
    WORD type;      /* SBT_ flags */
    WCHAR *text;    /* NULL when owner-drawn */
    int length;
    ULONG_PTR data; /* an owner-drawn part's lParam */
} sb_part;

typedef struct status {
    HWND hwnd;
    sb_part parts[MAX_PARTS];
    int count;
    sb_part simple_part; /* SB_SIMPLEID's */
    int simple;
    HFONT font;         /* WM_SETFONT's, NULL for the default */
    HFONT default_font; /* the status font of SPI_GETNONCLIENTMETRICS */
    int min_height;
    COLORREF back;
    int resizing;
} status;

static status *status_of(HWND h) {
    return (status *)GetWindowLongW(h, 0);
}

static HFONT current_font(const status *s) {
    return s->font != NULL ? s->font : s->default_font;
}

static void notify(status *s, UINT code, NMHDR *header, int size) {
    (void)size;
    header->hwndFrom = s->hwnd;
    header->idFrom = (UINT_PTR)GetDlgCtrlID(s->hwnd);
    header->code = code;
    HWND parent = GetParent(s->hwnd);
    if (parent != NULL) {
        SendMessageW(parent, WM_NOTIFY, header->idFrom, (LPARAM)header);
    }
}

/* ---- Geometry ---------------------------------------------------------------------------- */

/* The height the font asks for: its line, its internal leading (2 without
 * one) and a border above and below, but never less than a small icon's
 * 16 rows with them, nor than SB_SETMINHEIGHT's; then the two rows above
 * the parts. Fitted to Windows XP: 20 with Tahoma at -11, 28 with
 * Liberation Sans at -20, 42 with a minimum of 40. */
static int wanted_height(const status *s) {
    HDC dc = GetDC(s->hwnd);
    HGDIOBJ old = SelectObject(dc, current_font(s));
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(s->hwnd, dc);
    const int border = GetSystemMetrics(SM_CYBORDER);
    const int margin = tm.tmInternalLeading != 0 ? tm.tmInternalLeading : 2;
    int inner = tm.tmHeight + margin + 2 * border;
    const int icon = GetSystemMetrics(SM_CYSMICON) + 2 * border;
    if (inner < icon) {
        inner = icon;
    }
    if (inner < s->min_height) {
        inner = s->min_height;
    }
    return inner + BORDER_Y;
}

/* Along the parent's bottom (or top, CCS_TOP) and its whole width, unless
 * the program places it (CCS_NORESIZE). SB_SETMINHEIGHT waits for this. */
static void reposition(status *s) {
    const DWORD style = (DWORD)GetWindowLongW(s->hwnd, GWL_STYLE);
    HWND parent = GetParent(s->hwnd);
    if ((style & CCS_NORESIZE) != 0 || parent == NULL || s->resizing) {
        return;
    }
    RECT p;
    GetClientRect(parent, &p);
    const int height = wanted_height(s);
    int y = (style & CCS_BOTTOM) == CCS_TOP ? 0 : p.bottom - height;
    if ((style & CCS_NOPARENTALIGN) != 0) {
        RECT now;
        GetWindowRect(s->hwnd, &now);
        MapWindowPoints(NULL, parent, (POINT *)&now, 2);
        y = now.top;
    }
    s->resizing = 1;
    SetWindowPos(s->hwnd, NULL, 0, y, p.right, height, SWP_NOZORDER | SWP_NOACTIVATE);
    s->resizing = 0;
}

static int part_left(const status *s, int i) {
    return i == 0 ? BORDER_X : s->parts[i - 1].edge + BORDER_GAP;
}

/* Where a part is drawn: to its edge, or to the client area's right for -1
 * and for an edge beyond it. */
static RECT draw_rect(const status *s, int i) {
    RECT c;
    GetClientRect(s->hwnd, &c);
    RECT r;
    r.left = part_left(s, i);
    r.top = BORDER_Y;
    r.right = s->parts[i].edge == -1 || s->parts[i].edge > c.right ? c.right : s->parts[i].edge;
    r.bottom = c.bottom;
    return r;
}

static RECT simple_rect(const status *s) {
    RECT c;
    GetClientRect(s->hwnd, &c);
    c.top = BORDER_Y;
    return c;
}

/* SB_GETRECT: as drawn, but kept RECT_RIGHT_GAP from the right edge. */
static RECT reported_rect(const status *s, int i) {
    RECT c;
    GetClientRect(s->hwnd, &c);
    RECT r = draw_rect(s, i);
    const int limit = c.right - RECT_RIGHT_GAP;
    if (s->parts[i].edge == -1 || s->parts[i].edge > limit) {
        r.right = limit;
    }
    return r;
}

/* ---- Painting ---------------------------------------------------------------------------- */

static HBRUSH back_brush(const status *s, int *made) {
    *made = s->back != CLR_DEFAULT;
    return *made ? CreateSolidBrush(s->back) : GetSysColorBrush(COLOR_BTNFACE);
}

/* The text in up to three places: before the first tab on the left, after
 * it centred, after a second on the right (SBT_NOTABPARSING: all of it on
 * the left). It keeps two pixels from either side of the part, centred in
 * its height. */
static void draw_text(const sb_part *p, HDC dc, const RECT *r) {
    if (p->text == 0 || p->length == 0) {
        return;
    }
    RECT box = *r;
    box.left += 2;
    box.right -= 2;
    box.top += 1;
    box.bottom -= 1;
    static const UINT k_align[3] = {DT_LEFT, DT_CENTER, DT_RIGHT};
    int start = 0;
    int place = 0;
    for (int i = 0; i <= p->length; ++i) {
        const int ends = i == p->length || (p->text[i] == '\t' && (p->type & SBT_NOTABPARSING) == 0 && place < 2);
        if (!ends) {
            continue;
        }
        if (i > start) {
            RECT t = box;
            DrawTextW(dc, p->text + start, i - start, &t,
                      k_align[place] | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        }
        start = i + 1;
        ++place;
    }
}

static void draw_part(status *s, const sb_part *p, int index, HDC dc, const RECT *r, HBRUSH back) {
    RECT inner = *r;
    if ((p->type & SBT_NOBORDERS) == 0) {
        RECT edge = *r;
        DrawEdge(dc, &edge, (p->type & SBT_POPOUT) != 0 ? BDR_RAISEDINNER : BDR_SUNKENOUTER, BF_RECT);
    }
    InflateRect(&inner, -1, -1);
    FillRect(dc, &inner, back);
    if ((p->type & SBT_OWNERDRAW) != 0) {
        DRAWITEMSTRUCT d;
        d.CtlType = 0;
        d.CtlID = (UINT)GetDlgCtrlID(s->hwnd);
        d.itemID = (UINT)index;
        d.itemAction = ODA_DRAWENTIRE;
        d.itemState = 0;
        d.hwndItem = s->hwnd;
        d.hDC = dc;
        d.rcItem = inner;
        d.itemData = p->data;
        HWND parent = GetParent(s->hwnd);
        if (parent != NULL) {
            SendMessageW(parent, WM_DRAWITEM, d.CtlID, (LPARAM)&d);
        }
        return;
    }
    draw_text(p, dc, r);
}

/* The size grip: with SBARS_SIZEGRIP, and without it where it would work,
 * a parent that can be resized with the bar in its client area's
 * bottom-right corner, as Windows XP draws it. Not while the parent is
 * maximized (not measured). */
static int has_grip(const status *s) {
    HWND parent = GetParent(s->hwnd);
    if (parent == NULL || IsZoomed(parent)) {
        return 0;
    }
    if ((GetWindowLongW(s->hwnd, GWL_STYLE) & SBARS_SIZEGRIP) != 0) {
        return 1;
    }
    if ((GetWindowLongW(parent, GWL_STYLE) & WS_THICKFRAME) == 0) {
        return 0;
    }
    RECT p;
    RECT r;
    GetClientRect(parent, &p);
    GetWindowRect(s->hwnd, &r);
    MapWindowPoints(NULL, parent, (POINT *)&r, 2);
    return r.right == p.right && r.bottom == p.bottom;
}

/* The classic size grip: in a 12-pixel square, diagonals of one highlight
 * pixel and two shadow pixels, then one of face, from the bottom-right
 * corner outward; a row and a column of face beyond it. */
static void draw_grip(HDC dc, const RECT *c, HBRUSH back) {
    RECT g = {c->right - GRIP_SIZE, c->bottom - GRIP_SIZE, c->right, c->bottom};
    FillRect(dc, &g, back);
    const COLORREF light = GetSysColor(COLOR_BTNHIGHLIGHT);
    const COLORREF shadow = GetSysColor(COLOR_BTNSHADOW);
    for (int y = 0; y < GRIP_SIZE - 1; ++y) {
        for (int x = 0; x < GRIP_SIZE - 1; ++x) {
            const int d = x + y - (GRIP_SIZE - 2);
            if (d < 0) {
                continue;
            }
            const int k = d % 4;
            if (k == 0) {
                SetPixel(dc, g.left + x, g.top + y, light);
            } else if (k != 3) {
                SetPixel(dc, g.left + x, g.top + y, shadow);
            }
        }
    }
}

static void paint(status *s) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(s->hwnd, &ps);
    int made = 0;
    HBRUSH back = back_brush(s, &made);
    HGDIOBJ old = SelectObject(dc, current_font(s));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
    RECT c;
    GetClientRect(s->hwnd, &c);
    if (s->simple) {
        RECT r = simple_rect(s);
        draw_part(s, &s->simple_part, SB_SIMPLEID, dc, &r, back);
    } else {
        for (int i = 0; i < s->count; ++i) {
            RECT r = draw_rect(s, i);
            RECT both;
            if (r.right <= r.left || !IntersectRect(&both, &r, &ps.rcPaint)) {
                continue;
            }
            draw_part(s, &s->parts[i], i, dc, &r, back);
        }
    }
    if (has_grip(s)) {
        draw_grip(dc, &c, back);
    }
    SelectObject(dc, old);
    if (made) {
        DeleteObject(back);
    }
    EndPaint(s->hwnd, &ps);
}

/* ---- Texts and parts --------------------------------------------------------------------- */

static void clear_part(sb_part *p) {
    cc_free(p->text);
    p->text = 0;
    p->length = 0;
    p->data = 0;
}

static int set_part_text(sb_part *p, WORD type, const WCHAR *text) {
    clear_part(p);
    p->type = type;
    if ((type & SBT_OWNERDRAW) != 0) {
        p->data = (ULONG_PTR)text;
        return 1;
    }
    int n = 0;
    while (text != 0 && text[n] != 0) {
        ++n;
    }
    p->text = (WCHAR *)cc_alloc((unsigned)(n + 1) * sizeof(WCHAR));
    if (p->text == 0) {
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        p->text[i] = text[i];
    }
    p->length = n;
    return 1;
}

/* SB_SETTEXT: the part is painted again at once, without erasing, so a
 * part that changes to SBT_NOBORDERS keeps its old border until the whole
 * control is erased, as on Windows XP. */
static LRESULT set_text(status *s, WPARAM w, const WCHAR *text) {
    const int index = (int)(w & 0xff);
    const WORD type = (WORD)(w & 0xff00);
    if (index == SB_SIMPLEID) {
        if (!set_part_text(&s->simple_part, type, text)) {
            return 0;
        }
        if (s->simple) {
            InvalidateRect(s->hwnd, NULL, FALSE);
            UpdateWindow(s->hwnd);
        }
        return 1;
    }
    if (index >= s->count) {
        return 0;
    }
    if (!set_part_text(&s->parts[index], type, text)) {
        return 0;
    }
    if (!s->simple) {
        RECT r = draw_rect(s, index);
        InvalidateRect(s->hwnd, &r, FALSE);
        UpdateWindow(s->hwnd);
    }
    return 1;
}

/* SB_GETTEXT and SB_GETTEXTLENGTH: the length and the type; an owner-drawn
 * part answers its data, and its length as the type alone. The simple
 * mode's text is not read back. */
static LRESULT get_text(const status *s, int index, WCHAR *out) {
    if (index < 0 || index >= s->count) {
        return 0;
    }
    const sb_part *p = &s->parts[index];
    if ((p->type & SBT_OWNERDRAW) != 0) {
        return out != 0 ? (LRESULT)p->data : MAKELONG(0, p->type);
    }
    if (out != 0) {
        for (int i = 0; i < p->length; ++i) {
            out[i] = p->text[i];
        }
        out[p->length] = 0;
    }
    return MAKELONG(p->length, p->type);
}

static LRESULT set_parts(status *s, int n, const int *edges) {
    if (n <= 0 || n > MAX_PARTS || edges == 0) {
        return 0;
    }
    for (int i = n; i < s->count; ++i) {
        clear_part(&s->parts[i]);
        s->parts[i].type = 0;
    }
    for (int i = 0; i < n; ++i) {
        s->parts[i].edge = edges[i];
    }
    s->count = n;
    InvalidateRect(s->hwnd, NULL, TRUE);
    return 1;
}

static LRESULT get_parts(const status *s, int n, int *edges) {
    for (int i = 0; edges != 0 && i < n && i < s->count; ++i) {
        edges[i] = s->parts[i].edge;
    }
    return s->count;
}

static void set_simple(status *s, int simple) {
    simple = simple != 0;
    if (simple == s->simple) {
        return;
    }
    s->simple = simple;
    NMHDR h;
    notify(s, SBN_SIMPLEMODECHANGE, &h, sizeof h);
    InvalidateRect(s->hwnd, NULL, TRUE);
}

/* ---- The pointer ------------------------------------------------------------------------- */

/* Which part x falls in: 255 in the simple mode, -2 past the last. */
static int part_at(const status *s, int x) {
    if (s->simple) {
        return SB_SIMPLEID;
    }
    for (int i = 0; i < s->count; ++i) {
        const RECT r = draw_rect(s, i);
        if (x < r.right) {
            return i;
        }
    }
    return -2;
}

static void mouse_notify(status *s, UINT code, LPARAM l) {
    NMMOUSE m;
    m.pt.x = (SHORT)LOWORD(l);
    m.pt.y = (SHORT)HIWORD(l);
    m.dwItemSpec = (DWORD_PTR)(LONG_PTR)part_at(s, m.pt.x);
    m.dwItemData = 0;
    m.dwHitInfo = 0;
    notify(s, code, &m.hdr, sizeof m);
}

/* The right edge of the bar resizes the parent where the grip is drawn. */
static LRESULT hit_test(status *s, LPARAM l) {
    POINT p = {(SHORT)LOWORD(l), (SHORT)HIWORD(l)};
    ScreenToClient(s->hwnd, &p);
    RECT c;
    GetClientRect(s->hwnd, &c);
    if (has_grip(s) && p.x >= c.right - GRIP_HIT && p.x < c.right && p.y >= 0 && p.y < c.bottom) {
        return HTBOTTOMRIGHT;
    }
    return HTCLIENT;
}

/* ---- The window -------------------------------------------------------------------------- */

static status *create(HWND h) {
    status *s = (status *)cc_alloc(sizeof *s);
    if (s == 0) {
        return 0;
    }
    s->hwnd = h;
    s->count = 1;
    s->parts[0].edge = -1;
    s->back = CLR_DEFAULT;
    NONCLIENTMETRICSW m;
    m.cbSize = sizeof m;
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0)) {
        s->default_font = CreateFontIndirectW(&m.lfStatusFont);
    }
    SetWindowLongW(h, 0, (LONG)s);
    return s;
}

static void destroy(status *s) {
    SetWindowLongW(s->hwnd, 0, 0);
    for (int i = 0; i < MAX_PARTS; ++i) {
        clear_part(&s->parts[i]);
    }
    clear_part(&s->simple_part);
    if (s->default_font != NULL) {
        DeleteObject(s->default_font);
    }
    cc_free(s);
}

static LRESULT CALLBACK status_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCCREATE) {
        if (create(h) == 0) {
            return FALSE;
        }
        return DefWindowProcW(h, msg, w, l);
    }
    status *s = status_of(h);
    if (s == 0) {
        return DefWindowProcW(h, msg, w, l);
    }
    switch (msg) {
    case WM_CREATE: {
        HWND parent = GetParent(h);
        if (parent != NULL) {
            SendMessageW(parent, WM_NOTIFYFORMAT, (WPARAM)h, NF_QUERY);
        }
        reposition(s);
        return 0;
    }
    case WM_NCDESTROY:
        destroy(s);
        return DefWindowProcW(h, msg, w, l);
    case WM_SIZE:
        reposition(s);
        return 0;
    case WM_ERASEBKGND: {
        RECT c;
        GetClientRect(h, &c);
        int made = 0;
        HBRUSH back = back_brush(s, &made);
        FillRect((HDC)w, &c, back);
        if (made) {
            DeleteObject(back);
        }
        return 1;
    }
    case WM_PAINT:
        paint(s);
        return 0;
    case WM_NCHITTEST:
        return hit_test(s, l);

    case WM_SETFONT:
        s->font = (HFONT)w;
        reposition(s);
        if (LOWORD(l) != 0) {
            InvalidateRect(h, NULL, TRUE);
        }
        return 0;
    case WM_GETFONT:
        return (LRESULT)current_font(s);
    case WM_SETTEXT:
        return set_text(s, 0, (const WCHAR *)l);
    case WM_GETTEXTLENGTH:
        return s->count > 0 && s->parts[0].text != 0 ? s->parts[0].length : 0;
    case WM_GETTEXT: {
        WCHAR *out = (WCHAR *)l;
        const int room = (int)w;
        if (out == 0 || room <= 0 || s->count == 0) {
            return 0;
        }
        const sb_part *p = &s->parts[0];
        int n = p->text != 0 ? p->length : 0;
        if (n > room - 1) {
            n = room - 1;
        }
        for (int i = 0; i < n; ++i) {
            out[i] = p->text[i];
        }
        out[n] = 0;
        return n;
    }

    case SB_SETTEXTW:
        return set_text(s, w, (const WCHAR *)l);
    case SB_GETTEXTW:
        return get_text(s, (int)w, (WCHAR *)l);
    case SB_GETTEXTLENGTHW:
        return get_text(s, (int)w, 0);
    case SB_SETPARTS:
        return set_parts(s, (int)w, (const int *)l);
    case SB_GETPARTS:
        return get_parts(s, (int)w, (int *)l);
    case SB_GETBORDERS: {
        int *b = (int *)l;
        if (b == 0) {
            return 0;
        }
        b[0] = BORDER_X;
        b[1] = BORDER_Y;
        b[2] = BORDER_GAP;
        return 1;
    }
    case SB_SETMINHEIGHT:
        s->min_height = (int)w;
        return 0;
    case SB_SIMPLE:
        set_simple(s, (int)w);
        return 0;
    case SB_ISSIMPLE:
        return s->simple;
    case SB_GETRECT: {
        RECT *r = (RECT *)l;
        const int i = (int)w;
        if (r == 0 || s->simple || i < 0 || i >= s->count) {
            return 0;
        }
        *r = reported_rect(s, i);
        return 1;
    }
    case SB_SETBKCOLOR: {
        const COLORREF old = s->back;
        s->back = (COLORREF)l;
        InvalidateRect(h, NULL, TRUE);
        return (LRESULT)old;
    }

    case WM_LBUTTONUP:
        mouse_notify(s, NM_CLICK, l);
        return 0;
    case WM_LBUTTONDBLCLK:
        mouse_notify(s, NM_DBLCLK, l);
        return 0;
    case WM_RBUTTONUP:
        mouse_notify(s, NM_RCLICK, l);
        return 0;
    case WM_RBUTTONDBLCLK:
        mouse_notify(s, NM_RDBLCLK, l);
        return 0;
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

BOOL cc_register_status(HINSTANCE instance) {
    WNDCLASSEXW wc;
    wc.cbSize = sizeof wc;
    wc.style = CS_GLOBALCLASS | CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = status_proc;
    wc.cbClsExtra = 0;
    wc.cbWndExtra = sizeof(void *);
    wc.hInstance = instance;
    wc.hIcon = NULL;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszMenuName = NULL;
    wc.lpszClassName = STATUSCLASSNAMEW;
    wc.hIconSm = NULL;
    return RegisterClassExW(&wc) != 0;
}

HWND WINAPI CreateStatusWindowW(LONG style, LPCWSTR lpszText, HWND hwndParent, UINT wID) {
    return CreateWindowExW(0, STATUSCLASSNAMEW, lpszText, (DWORD)style | WS_CHILD, 0, 0, 0, 0, hwndParent,
                           (HMENU)(UINT_PTR)wID, cc_instance, NULL);
}

void WINAPI MenuHelp(UINT uMsg, WPARAM wParam, LPARAM lParam, HMENU hMainMenu, HINSTANCE hInst,
                     HWND hwndStatus, UINT *lpwIDs) {
    if (uMsg != WM_MENUSELECT || hwndStatus == NULL || lpwIDs == NULL) {
        return;
    }
    const UINT flags = HIWORD(wParam);
    const UINT item = LOWORD(wParam);
    const HMENU menu = (HMENU)lParam;
    if (flags == 0xffffu && menu == NULL) {
        SendMessageW(hwndStatus, SB_SIMPLE, FALSE, 0);
        return;
    }
    WCHAR text[256];
    text[0] = 0;
    UINT str_id = 0;
    if ((flags & MF_SEPARATOR) == 0) {
        if ((flags & MF_POPUP) != 0) {
            if (menu == hMainMenu) {
                str_id = lpwIDs[1] + item;
            } else {
                HMENU sub = GetSubMenu(menu, (int)item);
                for (UINT i = 2; lpwIDs[i] != 0 || lpwIDs[i + 1] != 0; i += 2) {
                    if ((HMENU)(UINT_PTR)lpwIDs[i + 1] == sub && sub != NULL) {
                        str_id = lpwIDs[i];
                        break;
                    }
                }
            }
        } else if ((flags & MF_SYSMENU) == 0) {
            str_id = lpwIDs[0] + item;
        }
        if (str_id != 0) {
            LoadStringW(hInst, str_id, text, (int)(sizeof(text) / sizeof(text[0])));
        }
    }
    SendMessageW(hwndStatus, SB_SETTEXTW, SB_SIMPLEID | SBT_NOBORDERS, (LPARAM)text);
    SendMessageW(hwndStatus, SB_SIMPLE, TRUE, 0);
}

/* Subtracts visible child bars listed in lpInfo from hWnd's client rect.
 * lpInfo holds (present, controlId) pairs terminated by (0, 0); the first
 * pair describes the menu/unused slot and is skipped. */
void WINAPI GetEffectiveClientRect(HWND hWnd, LPRECT lprc, const INT *lpInfo) {
    if (lprc == NULL) {
        return;
    }
    GetClientRect(hWnd, lprc);
    if (lpInfo == NULL) {
        return;
    }
    const INT *p = lpInfo + 2;
    while (p[0] != 0 || p[1] != 0) {
        if (p[0] != 0) {
            HWND child = GetDlgItem(hWnd, p[1]);
            if (child != NULL && (GetWindowLongW(child, GWL_STYLE) & WS_VISIBLE) != 0) {
                RECT r;
                GetWindowRect(child, &r);
                MapWindowPoints(NULL, hWnd, (POINT *)&r, 2);
                const int cw = lprc->right - lprc->left;
                const int ch = lprc->bottom - lprc->top;
                const int rw = r.right - r.left;
                const int rh = r.bottom - r.top;
                if (rh < ch && rw >= cw / 2) {
                    if (r.top <= lprc->top && r.bottom > lprc->top) {
                        lprc->top = r.bottom;
                    } else if (r.bottom >= lprc->bottom && r.top < lprc->bottom) {
                        lprc->bottom = r.top;
                    }
                } else if (rw < cw && rh >= ch / 2) {
                    if (r.left <= lprc->left && r.right > lprc->left) {
                        lprc->left = r.right;
                    } else if (r.right >= lprc->right && r.left < lprc->right) {
                        lprc->right = r.left;
                    }
                }
            }
        }
        p += 2;
    }
}
