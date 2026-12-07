/*
 * tooltip.c -- tooltips_class32 (WIN32_WORDPAD_ROADMAP.md, WP8b), as
 * Windows XP's comctl32.dll version 5 answered and drew it for
 * fixtures/commctrl. MFC's CToolTipCtrl is the consumer this follows: the
 * tools, the text callbacks, the delays and the classic tip window.
 */
#include "comctl32_private.h"

#define TOOLTIPS_TIMER 1
#define TOOL_MAX_TEXT 1024

typedef struct tt_tool {
    TOOLINFOW info;
    WCHAR *text; /* a copy of lpszText when it was a string */
} tt_tool;

typedef struct tooltip {
    HWND hwnd;
    tt_tool *tools;
    int count;
    int capacity;
    int enabled;
    int current; /* the tool the pointer is on, -1 for none */
    int shown;
    int ever_shown;
    int tracking;
    POINT track_position;
    COLORREF bk;
    COLORREF text_color;
    int max_tip_width;
    RECT margin;
    int delay[4];
    HFONT font;
    int font_owned; /* the status font made at creation, not WM_SETFONT's */
    UINT_PTR timer;
    int title_icon;
    WCHAR title[64];
} tooltip;

static tooltip *tt_of(HWND h) {
    return (tooltip *)GetWindowLongW(h, 0);
}

static void copy_toolinfo(TOOLINFOW *to, const TOOLINFOW *from) {
    unsigned char *t = (unsigned char *)to;
    const unsigned char *f = (const unsigned char *)from;
    const unsigned size = from->cbSize < sizeof *to ? from->cbSize : sizeof *to;
    for (unsigned i = 0; i < sizeof *to; ++i) {
        t[i] = i < size ? f[i] : 0;
    }
    to->cbSize = sizeof *to;
}

static WCHAR *copy_text(const WCHAR *text) {
    if (text == 0) {
        return 0;
    }
    int n = 0;
    while (text[n] != 0) {
        ++n;
    }
    WCHAR *out = (WCHAR *)cc_alloc((unsigned)(n + 1) * sizeof(WCHAR));
    if (out == 0) {
        return 0;
    }
    for (int i = 0; i <= n; ++i) {
        out[i] = text[i];
    }
    return out;
}

static void free_tool(tt_tool *t) {
    cc_free(t->text);
    t->text = 0;
}

/* Keeps a copy of the tool's text when lpszText is a string. A callback
 * (LPSTR_TEXTCALLBACKW) and a string resource's id (MAKEINTRESOURCE, with
 * hinst) are kept as they are and resolved when the text is wanted. */
static void store_text(tt_tool *t) {
    t->text = 0;
    if (t->info.lpszText != LPSTR_TEXTCALLBACKW && !IS_INTRESOURCE(t->info.lpszText)) {
        t->text = copy_text(t->info.lpszText);
        t->info.lpszText = t->text;
    }
}

/* Copies text into buffer, cut to room characters with the terminator. */
static const WCHAR *copy_into(WCHAR *buffer, int room, const WCHAR *text) {
    int n = 0;
    while (text != 0 && text[n] != 0 && n < room - 1) {
        buffer[n] = text[n];
        ++n;
    }
    buffer[n] = 0;
    return buffer;
}

/* A string resource's text, or an empty one. */
static const WCHAR *load_text(HINSTANCE hinst, const WCHAR *id, WCHAR *buffer, int room) {
    buffer[0] = 0;
    if (id != 0 && LoadStringW(hinst, (UINT)(ULONG_PTR)id, buffer, room) <= 0) {
        buffer[0] = 0;
    }
    return buffer;
}

static int ensure_room(tooltip *tt, int extra) {
    if (tt->count + extra <= tt->capacity) {
        return 1;
    }
    int capacity = tt->capacity == 0 ? 8 : tt->capacity * 2;
    while (capacity < tt->count + extra) {
        capacity *= 2;
    }
    tt_tool *grown = (tt_tool *)cc_alloc((unsigned)capacity * sizeof *grown);
    if (grown == 0) {
        return 0;
    }
    for (int i = 0; i < tt->count; ++i) {
        grown[i] = tt->tools[i];
    }
    cc_free(tt->tools);
    tt->tools = grown;
    tt->capacity = capacity;
    return 1;
}

static HWND owner_window(tooltip *tt) {
    return GetWindow(tt->hwnd, GW_OWNER);
}

/* Where a tool's notifications go: the window that holds the tool, as
 * Windows sends them, else the tooltip's owner or parent. */
static HWND notify_window(tooltip *tt, const tt_tool *t) {
    if (t != 0 && t->info.hwnd != NULL) {
        return t->info.hwnd;
    }
    HWND owner = owner_window(tt);
    return owner != NULL ? owner : GetParent(tt->hwnd);
}

/* Sends a tool's notification; idFrom is the tool's id, which MFC reads
 * as the command a tip belongs to. */
static LRESULT notify_tool(tooltip *tt, const tt_tool *t, UINT code, NMHDR *header) {
    header->hwndFrom = tt->hwnd;
    header->idFrom = t != 0 ? t->info.uId : (UINT_PTR)GetDlgCtrlID(tt->hwnd);
    header->code = code;
    HWND target = notify_window(tt, t);
    return target != NULL ? SendMessageW(target, WM_NOTIFY, header->idFrom, (LPARAM)header) : 0;
}

/* The text of a tool, never NULL: its own copy, its string resource, or
 * what the window that holds it answers to TTN_GETDISPINFOW when it is a
 * callback. The answer may come in szText (MFC writes it there), through
 * lpszText, or as a resource id in lpszText with hinst; it is copied into
 * buffer, since szText dies with the notification. TTF_DI_SETITEM keeps
 * the answer as the tool's text. */
static const WCHAR *tool_text(tooltip *tt, int index, WCHAR *buffer, int room) {
    tt_tool *t = &tt->tools[index];
    buffer[0] = 0;
    if (t->info.lpszText == 0) {
        return buffer;
    }
    if (t->info.lpszText != LPSTR_TEXTCALLBACKW) {
        if (IS_INTRESOURCE(t->info.lpszText)) {
            return load_text(t->info.hinst, t->info.lpszText, buffer, room);
        }
        return t->info.lpszText;
    }
    NMTTDISPINFOW info;
    unsigned char *p = (unsigned char *)&info;
    for (unsigned i = 0; i < sizeof info; ++i) {
        p[i] = 0;
    }
    info.lpszText = info.szText;
    info.uFlags = t->info.uFlags;
    info.lParam = t->info.lParam;
    notify_tool(tt, t, TTN_GETDISPINFOW, &info.hdr);
    if (info.lpszText == info.szText) {
        info.szText[sizeof info.szText / sizeof info.szText[0] - 1] = 0;
        copy_into(buffer, room, info.szText);
    } else if (IS_INTRESOURCE(info.lpszText)) {
        load_text(info.hinst, info.lpszText, buffer, room);
    } else {
        copy_into(buffer, room, info.lpszText);
    }
    if ((info.uFlags & TTF_DI_SETITEM) != 0) {
        WCHAR *kept = copy_text(buffer);
        if (kept != 0) {
            free_tool(t);
            t->text = kept;
            t->info.lpszText = kept;
        }
    }
    return buffer;
}

/* The tool under a point. Tools with a rect go first: a window's tool
 * covers the whole window (a toolbar's covers its buttons' tools), so it
 * only answers where no rect does. */
static int tool_at(tooltip *tt, POINT screen) {
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < tt->count; ++i) {
            const TOOLINFOW *t = &tt->tools[i].info;
            const int window_tool = (t->uFlags & TTF_IDISHWND) != 0;
            if (window_tool != pass) {
                continue;
            }
            RECT r;
            if (window_tool) {
                GetWindowRect((HWND)t->uId, &r);
            } else {
                r = t->rect;
                MapWindowPoints(t->hwnd, NULL, (POINT *)&r, 2);
            }
            if (screen.x >= r.left && screen.x < r.right && screen.y >= r.top && screen.y < r.bottom) {
                return i;
            }
        }
    }
    return -1;
}

/* Windows XP's classic tip, measured: the text sits 2 from the client's left
 * and 1 from its top, and the window is the text and the margins plus 6 wide
 * and 4 high, its WS_BORDER included. TTM_ADJUSTRECT answers -3,-2,+2,+1,
 * which is not the tip's own geometry. */
#define TEXT_LEFT 2
#define TEXT_TOP 1
#define EXTRA_CX 6
#define EXTRA_CY 4

/* A flag Windows XP keeps on every tool added through TTM_ADDTOOLW, and
 * shows in TTM_ENUMTOOLSW and TTM_GETTOOLINFOW: the tool's text is Unicode. */
#define TTF_UNICODE_TOOL 0x0040

/* NM_CUSTOMDRAW: Windows XP asks the tool's window when it measures the text
 * and each time it paints the tip. */
static LRESULT custom_draw(tooltip *tt, HDC dc, const RECT *r, UINT flags) {
    if (tt->current < 0 || tt->current >= tt->count) {
        return CDRF_DODEFAULT;
    }
    NMTTCUSTOMDRAW cd;
    unsigned char *p = (unsigned char *)&cd;
    for (unsigned i = 0; i < sizeof cd; ++i) {
        p[i] = 0;
    }
    cd.nmcd.dwDrawStage = CDDS_PREPAINT;
    cd.nmcd.hdc = dc;
    cd.nmcd.rc = *r;
    cd.uDrawFlags = flags;
    return notify_tool(tt, &tt->tools[tt->current], NM_CUSTOMDRAW, &cd.nmcd.hdr);
}

/* The tip's size for a text: its lines, wrapped at max_tip_width when one is
 * set, with the margins and the room around the text. */
static void tip_size(tooltip *tt, const WCHAR *text, int *cx, int *cy) {
    HDC dc = GetDC(tt->hwnd);
    HGDIOBJ old = SelectObject(dc, tt->font);
    RECT measure = {0, 0, 0, 0};
    custom_draw(tt, dc, &measure, DT_CALCRECT | DT_NOPREFIX | DT_SINGLELINE);
    int width = 0;
    int lines = 0;
    int limit = tt->max_tip_width > 0 ? tt->max_tip_width : 10000;
    int n = 0;
    while (text != 0 && text[n] != 0) {
        ++n;
    }
    /* One pass per line, always at least one: a line ends at a newline or,
     * past the limit, at the last space that fits (or the last character
     * that fits, keeping one per line), and every pass moves forward. */
    int start = 0;
    do {
        int end = start;
        while (end < n && text[end] != '\n') {
            ++end;
        }
        int stop = end;
        int next = end < n ? end + 1 : end;
        SIZE sz = {0, 0};
        GetTextExtentPoint32W(dc, text + start, end - start, &sz);
        if (sz.cx > limit && end - start > 1) {
            int fit = start + 1;
            for (int i = start + 2; i <= end; ++i) {
                SIZE part;
                GetTextExtentPoint32W(dc, text + start, i - start, &part);
                if (part.cx > limit) {
                    break;
                }
                fit = i;
            }
            stop = fit;
            next = fit;
            for (int i = fit; i > start; --i) {
                if (i < end && text[i] == ' ') {
                    stop = i;
                    next = i + 1;
                    break;
                }
            }
            while (next < end && text[next] == ' ') {
                ++next;
            }
            GetTextExtentPoint32W(dc, text + start, stop - start, &sz);
        }
        width = (int)sz.cx > width ? (int)sz.cx : width;
        ++lines;
        start = next;
    } while (start < n);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(tt->hwnd, dc);
    *cx = width + tt->margin.left + tt->margin.right + EXTRA_CX;
    *cy = lines * tm.tmHeight + tt->margin.top + tt->margin.bottom + EXTRA_CY;
}

static void paint(tooltip *tt) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(tt->hwnd, &ps);
    RECT all;
    GetClientRect(tt->hwnd, &all);
    const UINT flags = DT_LEFT | DT_TOP | DT_NOPREFIX | (tt->max_tip_width > 0 ? DT_WORDBREAK : DT_SINGLELINE);
    /* The text first, then NM_CUSTOMDRAW: Windows XP's order. */
    WCHAR buffer[TOOL_MAX_TEXT];
    const WCHAR *text = tt->current >= 0 ? tool_text(tt, tt->current, buffer, TOOL_MAX_TEXT) : 0;
    const LRESULT answer = custom_draw(tt, dc, &all, flags);
    if ((answer & CDRF_SKIPDEFAULT) == 0) {
        HBRUSH back = CreateSolidBrush(tt->bk);
        FillRect(dc, &all, back);
        DeleteObject(back);
        if (text != 0) {
            HGDIOBJ old = SelectObject(dc, tt->font);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, tt->text_color);
            RECT inner = all;
            inner.left += TEXT_LEFT + tt->margin.left;
            inner.top += TEXT_TOP + tt->margin.top;
            inner.right -= tt->margin.right;
            DrawTextW(dc, text, -1, &inner, flags);
            SelectObject(dc, old);
        }
    }
    EndPaint(tt->hwnd, &ps);
}

/* Sizes and places the tip for the current tool. When the tip is being
 * shown, TTN_SHOW goes out between asking for the text and showing the
 * window, the order Windows XP sends them in; a tool whose text is empty
 * is not shown at all and does not become the current tool, as on XP. */
static void place(tooltip *tt, int showing) {
    if (tt->current < 0) {
        return;
    }
    WCHAR buffer[TOOL_MAX_TEXT];
    const WCHAR *text = tool_text(tt, tt->current, buffer, TOOL_MAX_TEXT);
    if (showing && text[0] == 0) {
        tt->shown = 0;
        tt->current = -1;
        return;
    }
    int cx = 0;
    int cy = 0;
    tip_size(tt, text, &cx, &cy);
    int x = tt->track_position.x;
    int y = tt->track_position.y;
    if (!tt->tracking) {
        POINT cursor;
        GetCursorPos(&cursor);
        x = cursor.x + 16;
        y = cursor.y + 16;
    }
    if (showing) {
        NMHDR note;
        notify_tool(tt, &tt->tools[tt->current], TTN_SHOW, &note);
    }
    SetWindowPos(tt->hwnd, HWND_TOPMOST, x, y, cx, cy, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    /* Windows XP paints a tip window three times the first time it shows
     * and once every time after; the program sees each paint as a
     * NM_CUSTOMDRAW (and a TTN_GETDISPINFOW for a callback). */
    const int paints = showing && !tt->ever_shown ? 3 : 1;
    if (showing) {
        tt->ever_shown = 1;
    }
    for (int i = 0; i < paints; ++i) {
        InvalidateRect(tt->hwnd, NULL, TRUE);
        UpdateWindow(tt->hwnd);
    }
}

static void show_tip(tooltip *tt) {
    if (!tt->enabled || tt->current < 0 || tt->shown) {
        return;
    }
    tt->shown = 1;
    place(tt, 1);
}

static void hide_tip(tooltip *tt) {
    if (!tt->shown) {
        return;
    }
    tt->shown = 0;
    ShowWindow(tt->hwnd, SW_HIDE);
    NMHDR note;
    notify_tool(tt, tt->current >= 0 && tt->current < tt->count ? &tt->tools[tt->current] : 0, TTN_POP, &note);
}

static void relay(tooltip *tt, const MSG *m) {
    if (m == 0 || m->message != WM_MOUSEMOVE) {
        return;
    }
    POINT p = {(short)LOWORD(m->lParam), (short)HIWORD(m->lParam)};
    ClientToScreen(m->hwnd, &p);
    const int at = tool_at(tt, p);
    if (at != tt->current) {
        tt->current = at;
        hide_tip(tt);
        if (tt->timer != 0) {
            KillTimer(tt->hwnd, tt->timer);
            tt->timer = 0;
        }
        if (at >= 0 && tt->enabled) {
            tt->timer = SetTimer(tt->hwnd, TOOLTIPS_TIMER, (UINT)tt->delay[TTDT_INITIAL], NULL);
        }
    }
}

static LRESULT CALLBACK tooltip_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCCREATE) {
        tooltip *tt = (tooltip *)cc_alloc(sizeof *tt);
        if (tt == 0) {
            return FALSE;
        }
        tt->hwnd = h;
        tt->enabled = 1;
        tt->current = -1;
        tt->bk = GetSysColor(COLOR_INFOBK);
        tt->text_color = GetSysColor(COLOR_INFOTEXT);
        tt->max_tip_width = -1;
        tt->delay[TTDT_AUTOMATIC] = 5000;
        tt->delay[TTDT_RESHOW] = 100;
        tt->delay[TTDT_AUTOPOP] = 5000;
        tt->delay[TTDT_INITIAL] = 500;
        NONCLIENTMETRICSW m;
        m.cbSize = sizeof m;
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0)) {
            tt->font = CreateFontIndirectW(&m.lfStatusFont);
            tt->font_owned = tt->font != NULL;
        }
        SetWindowLongW(h, 0, (LONG)tt);
        /* Windows XP's tip is a popup with a one-pixel WS_BORDER, whatever
         * style the program gave it. */
        const DWORD style = (DWORD)GetWindowLongW(h, GWL_STYLE);
        SetWindowLongW(h, GWL_STYLE, (LONG)((style & ~(DWORD)(WS_CHILD | WS_DLGFRAME)) | WS_POPUP | WS_BORDER));
        return DefWindowProcW(h, msg, w, l);
    }
    tooltip *tt = tt_of(h);
    if (tt == 0) {
        return DefWindowProcW(h, msg, w, l);
    }
    switch (msg) {
    case WM_NCDESTROY:
        SetWindowLongW(h, 0, 0);
        for (int i = 0; i < tt->count; ++i) {
            free_tool(&tt->tools[i]);
        }
        cc_free(tt->tools);
        if (tt->font_owned) {
            DeleteObject(tt->font);
        }
        cc_free(tt);
        return DefWindowProcW(h, msg, w, l);
    case WM_SETFONT:
        /* The program's font stays the program's. */
        if (tt->font_owned) {
            DeleteObject(tt->font);
            tt->font_owned = 0;
        }
        tt->font = (HFONT)w;
        if (LOWORD(l) != 0) {
            InvalidateRect(h, NULL, TRUE);
        }
        return 0;
    case WM_GETFONT:
        return (LRESULT)tt->font;
    case WM_PAINT:
        paint(tt);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_TIMER:
        if (w == TOOLTIPS_TIMER) {
            KillTimer(h, TOOLTIPS_TIMER);
            tt->timer = 0;
            show_tip(tt);
        }
        return 0;

    case TTM_ACTIVATE:
        tt->enabled = w != 0;
        if (!tt->enabled) {
            hide_tip(tt);
        }
        return 0;
    case TTM_ADDTOOLW: {
        const TOOLINFOW *from = (const TOOLINFOW *)l;
        if (from == 0 || !ensure_room(tt, 1)) {
            return 0;
        }
        tt_tool *t = &tt->tools[tt->count++];
        copy_toolinfo(&t->info, from);
        t->info.uFlags |= TTF_UNICODE_TOOL;
        store_text(t);
        return 1;
    }
    case TTM_DELTOOLW: {
        const TOOLINFOW *from = (const TOOLINFOW *)l;
        for (int i = 0; from != 0 && i < tt->count; ++i) {
            if (tt->tools[i].info.hwnd == from->hwnd && tt->tools[i].info.uId == from->uId) {
                if (tt->current == i) {
                    hide_tip(tt);
                    tt->current = -1;
                }
                free_tool(&tt->tools[i]);
                for (int k = i; k + 1 < tt->count; ++k) {
                    tt->tools[k] = tt->tools[k + 1];
                }
                --tt->count;
                /* The tools after it moved down one place. */
                if (tt->current > i) {
                    --tt->current;
                }
                /* Windows XP answers 0 even when it deleted the tool. */
                return 0;
            }
        }
        return 0;
    }
    case TTM_GETTOOLINFOW:
    case TTM_SETTOOLINFOW: {
        TOOLINFOW *to = (TOOLINFOW *)l;
        if (to == 0) {
            return 0;
        }
        for (int i = 0; i < tt->count; ++i) {
            tt_tool *t = &tt->tools[i];
            if (t->info.hwnd != to->hwnd || t->info.uId != to->uId) {
                continue;
            }
            if (msg == TTM_GETTOOLINFOW) {
                copy_toolinfo(to, &t->info);
                if (to->lpszText == 0 && t->text != 0) {
                    to->lpszText = t->text;
                }
            } else {
                free_tool(t);
                copy_toolinfo(&t->info, to);
                store_text(t);
            }
            return 1;
        }
        return 0;
    }
    case TTM_NEWTOOLRECTW: {
        const TOOLINFOW *from = (const TOOLINFOW *)l;
        for (int i = 0; from != 0 && i < tt->count; ++i) {
            if (tt->tools[i].info.hwnd == from->hwnd && tt->tools[i].info.uId == from->uId) {
                tt->tools[i].info.rect = from->rect;
                return 1;
            }
        }
        return 0;
    }
    case TTM_GETTOOLCOUNT:
        return tt->count;
    case TTM_ENUMTOOLSW: {
        const int index = (int)w;
        TOOLINFOW *to = (TOOLINFOW *)l;
        if (index < 0 || index >= tt->count || to == 0) {
            return 0;
        }
        copy_toolinfo(to, &tt->tools[index].info);
        return 1;
    }
    case TTM_GETCURRENTTOOLW: {
        TOOLINFOW *to = (TOOLINFOW *)l;
        if (tt->current < 0 || to == 0) {
            return 0;
        }
        copy_toolinfo(to, &tt->tools[tt->current].info);
        return 1;
    }
    case TTM_RELAYEVENT:
        relay(tt, (const MSG *)l);
        return 0;
    case TTM_WINDOWFROMPOINT: {
        POINT *p = (POINT *)l;
        if (p == 0) {
            return 0;
        }
        HWND under = WindowFromPoint(*p);
        for (int i = 0; i < tt->count; ++i) {
            const TOOLINFOW *t = &tt->tools[i].info;
            HWND owner = (t->uFlags & TTF_IDISHWND) != 0 ? (HWND)t->uId : t->hwnd;
            if (under == owner) {
                return (LRESULT)owner;
            }
        }
        return (LRESULT)under;
    }
    case TTM_HITTESTW: {
        TTHITTESTINFOW *hit = (TTHITTESTINFOW *)l;
        if (hit == 0) {
            return 0;
        }
        for (int i = 0; i < tt->count; ++i) {
            const TOOLINFOW *t = &tt->tools[i].info;
            /* Windows XP looks the tool up by the window and id the caller
             * gives in ti, not by the point alone. */
            if (t->hwnd != hit->hwnd || t->uId != hit->ti.uId) {
                continue;
            }
            RECT r;
            if ((t->uFlags & TTF_IDISHWND) != 0) {
                GetWindowRect((HWND)t->uId, &r);
                MapWindowPoints(NULL, hit->hwnd, (POINT *)&r, 2);
            } else {
                r = t->rect;
            }
            if (hit->pt.x >= r.left && hit->pt.x < r.right && hit->pt.y >= r.top && hit->pt.y < r.bottom) {
                copy_toolinfo(&hit->ti, t);
                return 1;
            }
        }
        return 0;
    }
    case TTM_GETTEXTW:
    case TTM_UPDATETIPTEXTW: {
        TOOLINFOW *to = (TOOLINFOW *)l;
        if (to == 0) {
            return 0;
        }
        for (int i = 0; i < tt->count; ++i) {
            tt_tool *t = &tt->tools[i];
            if (t->info.hwnd != to->hwnd || t->info.uId != to->uId) {
                continue;
            }
            if (msg == TTM_GETTEXTW) {
                if (to->lpszText == 0) {
                    return 0;
                }
                /* Version 5 has no size in wParam; its callers give 80. */
                const int room = (int)w > 0 ? (int)w : 80;
                WCHAR buffer[TOOL_MAX_TEXT];
                const WCHAR *text = tool_text(tt, i, buffer, TOOL_MAX_TEXT);
                copy_into(to->lpszText, room, text);
                /* Windows XP fills the text and still answers 0. */
                return 0;
            } else {
                free_tool(t);
                t->info.hinst = to->hinst;
                t->info.lpszText = to->lpszText;
                store_text(t);
            }
            return 1;
        }
        return 0;
    }
    case TTM_TRACKACTIVATE: {
        const TOOLINFOW *from = (const TOOLINFOW *)l;
        if (w != 0) {
            tt->tracking = 1;
            for (int i = 0; from != 0 && i < tt->count; ++i) {
                if (tt->tools[i].info.hwnd == from->hwnd && tt->tools[i].info.uId == from->uId) {
                    tt->current = i;
                    break;
                }
            }
            show_tip(tt);
            return 1;
        }
        tt->tracking = 0;
        hide_tip(tt);
        return 0;
    }
    case TTM_TRACKPOSITION:
        tt->track_position.x = (short)LOWORD(l);
        tt->track_position.y = (short)HIWORD(l);
        if (tt->shown) {
            place(tt, 0);
        }
        return 0;
    case TTM_POP:
        hide_tip(tt);
        return 0;
    case TTM_POPUP:
        show_tip(tt);
        return 0;
    case TTM_UPDATE:
        if (tt->shown) {
            place(tt, 0);
        }
        return 0;
    case TTM_SETDELAYTIME: {
        const int kind = (int)LOWORD(w);
        const int value = (int)(short)LOWORD(l);
        if (kind < 0 || kind > 3) {
            return 0;
        }
        tt->delay[kind] = value;
        /* Windows XP answers 0, not the previous delay. */
        return 0;
    }
    case TTM_GETDELAYTIME: {
        const int kind = (int)w;
        return kind >= 0 && kind <= 3 ? tt->delay[kind] : 0;
    }
    case TTM_SETMAXTIPWIDTH: {
        const int old = tt->max_tip_width;
        tt->max_tip_width = (int)l;
        return old;
    }
    case TTM_GETMAXTIPWIDTH:
        return tt->max_tip_width;
    case TTM_SETTIPBKCOLOR: {
        tt->bk = (COLORREF)w;
        /* Windows XP answers 0, not the previous colour. */
        return 0;
    }
    case TTM_SETTIPTEXTCOLOR: {
        tt->text_color = (COLORREF)w;
        return 0;
    }
    case TTM_GETTIPBKCOLOR:
        return (LRESULT)tt->bk;
    case TTM_GETTIPTEXTCOLOR:
        return (LRESULT)tt->text_color;
    case TTM_SETMARGIN: {
        const RECT *r = (const RECT *)l;
        if (r == 0) {
            return 0;
        }
        tt->margin = *r;
        return 0;
    }
    case TTM_GETMARGIN: {
        RECT *r = (RECT *)l;
        if (r != 0) {
            *r = tt->margin;
        }
        return 0;
    }
    case TTM_SETTITLEW: {
        tt->title_icon = (int)w;
        const WCHAR *text = (const WCHAR *)l;
        int n = 0;
        while (text != 0 && text[n] != 0 && n < 63) {
            tt->title[n] = text[n];
            ++n;
        }
        tt->title[n] = 0;
        return 0;
    }
    case TTM_GETTITLE: {
        TTGETTITLE *t = (TTGETTITLE *)l;
        if (t == 0) {
            return 0;
        }
        t->dwSize = sizeof *t;
        t->uTitleBitmap = (UINT)tt->title_icon;
        t->cch = 0;
        while (tt->title[t->cch] != 0) {
            if (t->pszTitle != 0) {
                t->pszTitle[t->cch] = tt->title[t->cch];
            }
            ++t->cch;
        }
        return 0;
    }
    case TTM_GETBUBBLESIZE: {
        const TOOLINFOW *from = (const TOOLINFOW *)l;
        if (from == 0) {
            return 0;
        }
        WCHAR buffer[TOOL_MAX_TEXT];
        for (int i = 0; i < tt->count; ++i) {
            if (tt->tools[i].info.hwnd == from->hwnd && tt->tools[i].info.uId == from->uId) {
                const WCHAR *text = tool_text(tt, i, buffer, TOOL_MAX_TEXT);
                SIZE sz = {0, 0};
                int cx, cy;
                tip_size(tt, text, &cx, &cy);
                sz.cx = cx;
                sz.cy = cy;
                return MAKELONG(sz.cx, sz.cy);
            }
        }
        return 0;
    }
    case TTM_ADJUSTRECT: {
        RECT *r = (RECT *)l;
        if (r == 0) {
            return 0;
        }
        /* From the text's rect to the window's, and back; Windows XP's
         * numbers, which leave the bottom a pixel short of the tip's own. */
        const int sign = w != 0 ? 1 : -1;
        r->left -= sign * 3;
        r->top -= sign * 2;
        r->right += sign * 2;
        r->bottom += sign * 1;
        return 1;
    }
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

BOOL cc_register_tooltip(HINSTANCE instance) {
    WNDCLASSEXW wc;
    wc.cbSize = sizeof wc;
    wc.style = CS_GLOBALCLASS | CS_DBLCLKS;
    wc.lpfnWndProc = tooltip_proc;
    wc.cbClsExtra = 0;
    wc.cbWndExtra = sizeof(void *);
    wc.hInstance = instance;
    wc.hIcon = NULL;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszMenuName = NULL;
    wc.lpszClassName = TOOLTIPS_CLASSW;
    wc.hIconSm = NULL;
    return RegisterClassExW(&wc) != 0;
}
