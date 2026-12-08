/*
 * propsheet.exe -- The WP8c fixture of the common controls
 * (WIN32_WORDPAD_ROADMAP.md, WP8): SysTabControl32 and PropertySheetW from
 * comctl32.dll, Microsoft's on Windows XP (the system's own, version 5
 * without a manifest) and SSW's here, asked what MFC's CPropertySheet and
 * CPropertyPage and WordPad's Options sheet ask of them.
 *
 * It writes what each call answers, where each window is, what the pages
 * and the parent are sent, and the tab control's pixels, row by row.
 * Window handles are never written: they differ from run to run.
 */
#include <windows.h>
#include <commctrl.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

DECLSPEC_IMPORT BOOL WINAPI InitCommonControlsEx(const INITCOMMONCONTROLSEX *icc);

#define CLIENT_WIDTH 420
#define CLIENT_HEIGHT 320
#define TAB_ID 100
#define MAX_PAGES 4

static HINSTANCE g_instance;
static HWND g_main;
static int g_log;
/* Liberation Sans, whose widths are Windows XP's here: every tab control
 * gets it, so the tabs' sizes and pixels do not hang on the system's
 * dialog font. */
static HFONT g_font;

/* The fixture links no C runtime; provide the compiler's memory helpers. */
void *memcpy(void *to, const void *from, unsigned int n) {
    unsigned char *t = to;
    const unsigned char *f = from;
    for (unsigned int i = 0; i < n; ++i) {
        t[i] = f[i];
    }
    return to;
}

void *memset(void *buffer, int value, unsigned int n) {
    volatile unsigned char *bytes = buffer;
    for (unsigned int i = 0; i < n; ++i) {
        bytes[i] = (unsigned char)value;
    }
    return buffer;
}

/* A new line and its text. */
static void nl(const char *text) {
    say("\r\n");
    say(text);
}

static void pump(void) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

static void say_answer(const char *what, long value) {
    nl("  ");
    say(what);
    say(" -> ");
    say_int(value);
}

static void say_rect(const RECT *r) {
    say_int(r->left);
    say(",");
    say_int(r->top);
    say(",");
    say_int(r->right);
    say(",");
    say_int(r->bottom);
}

static void say_text(HWND h) {
    WCHAR text[80];
    text[0] = 0;
    GetWindowTextW(h, text, 80);
    say(" ");
    say_w(text);
}

static void say_class(HWND h) {
    WCHAR name[64];
    name[0] = 0;
    GetClassNameW(h, name, 64);
    say_w(name);
}

/* ---- Pixels -------------------------------------------------------------------------------- */

/* A rectangle of a DC, row by row: each run of one colour. */
static void show_at(HDC dc, int x0, int y0, int width, int height, const char *label) {
    nl("  pixels ");
    say(label);
    say(" ");
    say_int(x0);
    say(",");
    say_int(y0);
    say(" ");
    say_int(width);
    say("x");
    say_int(height);
    for (int y = 0; y < height; ++y) {
        nl("    ");
        say_int(y0 + y);
        say(":");
        int x = 0;
        while (x < width) {
            const COLORREF c = GetPixel(dc, x0 + x, y0 + y);
            int n = 1;
            while (x + n < width && GetPixel(dc, x0 + x + n, y0 + y) == c) {
                ++n;
            }
            say(" ");
            say_hex(c & 0xffffffu);
            say("*");
            say_int(n);
            x += n;
        }
    }
}

/* A tab control's pixels outside `inner`, where a page covers it: the rows
 * above and below and the bands left and right. */
static void show_frame(HWND tab, const RECT *inner, const char *label) {
    RECT r;
    GetClientRect(tab, &r);
    HDC dc = GetDC(tab);
    nl("  frame ");
    say(label);
    show_at(dc, 0, 0, r.right, inner->top, "above");
    show_at(dc, 0, inner->top, inner->left, inner->bottom - inner->top, "left");
    show_at(dc, inner->right, inner->top, r.right - inner->right, inner->bottom - inner->top, "right");
    show_at(dc, 0, inner->bottom, r.right, r.bottom - inner->bottom, "below");
    ReleaseDC(tab, dc);
}

/* ---- Windows ------------------------------------------------------------------------------- */

static void say_style(HWND h) {
    say(" style ");
    say_hex((unsigned long)GetWindowLongW(h, GWL_STYLE));
    say(" ex ");
    say_hex((unsigned long)GetWindowLongW(h, GWL_EXSTYLE));
}

/* Where a window is in its parent's client area, and what it is. */
static void say_child(HWND child, HWND parent, const char *indent) {
    RECT r;
    GetWindowRect(child, &r);
    POINT a = {r.left, r.top};
    POINT b = {r.right, r.bottom};
    ScreenToClient(parent, &a);
    ScreenToClient(parent, &b);
    nl(indent);
    say_class(child);
    say(" id ");
    say_int(GetDlgCtrlID(child));
    say(" at ");
    say_int(a.x);
    say(",");
    say_int(a.y);
    say(",");
    say_int(b.x);
    say(",");
    say_int(b.y);
    say(IsWindowVisible(child) ? " visible" : " hidden");
    say(IsWindowEnabled(child) ? " enabled" : " disabled");
    say_style(child);
    say_text(child);
}

static void say_children(HWND parent, const char *indent) {
    for (HWND c = GetWindow(parent, GW_CHILD); c != NULL; c = GetWindow(c, GW_HWNDNEXT)) {
        say_child(c, parent, indent);
    }
}

static void say_size(HWND h) {
    RECT w;
    RECT c;
    GetWindowRect(h, &w);
    GetClientRect(h, &c);
    nl("  window ");
    say_int(w.right - w.left);
    say("x");
    say_int(w.bottom - w.top);
    say(" client ");
    say_int(c.right);
    say("x");
    say_int(c.bottom);
    say_style(h);
    say_text(h);
}

static void say_font(HWND h) {
    HFONT f = (HFONT)SendMessageW(h, WM_GETFONT, 0, 0);
    nl("    font ");
    if (f == NULL) {
        say("none");
        return;
    }
    if (f == g_font) {
        say("liberation");
        return;
    }
    LOGFONTW lf;
    memset(&lf, 0, sizeof lf);
    GetObjectW(f, sizeof lf, &lf);
    say_int(lf.lfHeight);
    say(" ");
    say_int(lf.lfWeight);
    say(" ");
    say_w(lf.lfFaceName);
}

/* ---- Dialog templates ---------------------------------------------------------------------- */

static const WORD *say_sz_or_ord(const WORD *p, const char *what) {
    say(" ");
    say(what);
    say(" ");
    if (*p == 0xffff) {
        say("#");
        say_int(p[1]);
        return p + 2;
    }
    say_w((const WCHAR *)p);
    while (*p != 0) {
        ++p;
    }
    return p + 1;
}

static const WORD *align_dword(const WORD *p) {
    return (const WORD *)(((ULONG_PTR)p + 3u) & ~(ULONG_PTR)3u);
}

/* A DLGTEMPLATE or DLGTEMPLATEEX, header and items. */
static void say_template(const void *data) {
    const WORD *p = data;
    const int ex = p[0] == 1 && p[1] == 0xffff;
    DWORD style;
    DWORD exstyle;
    int count;
    if (ex) {
        exstyle = *(const DWORD *)(p + 4);
        style = *(const DWORD *)(p + 6);
        count = p[8];
        p += 9;
    } else {
        style = *(const DWORD *)p;
        exstyle = *(const DWORD *)(p + 2);
        count = p[4];
        p += 5;
    }
    nl("    template ");
    say(ex ? "ex" : "classic");
    say(" style ");
    say_hex(style);
    say(" ex ");
    say_hex(exstyle);
    say(" items ");
    say_int(count);
    say(" at ");
    say_int((short)p[0]);
    say(",");
    say_int((short)p[1]);
    say(" size ");
    say_int((short)p[2]);
    say(",");
    say_int((short)p[3]);
    p += 4;
    nl("     ");
    p = say_sz_or_ord(p, "menu");
    p = say_sz_or_ord(p, "class");
    p = say_sz_or_ord(p, "title");
    if (style & DS_SETFONT) {
        say(" font ");
        say_int(p[0]);
        p += ex ? 3 : 1;
        say(" ");
        say_w((const WCHAR *)p);
        while (*p != 0) {
            ++p;
        }
        ++p;
    }
    for (int i = 0; i < count; ++i) {
        p = align_dword(p);
        DWORD istyle;
        DWORD iex;
        DWORD id;
        if (ex) {
            iex = *(const DWORD *)(p + 2);
            istyle = *(const DWORD *)(p + 4);
            p += 6;
        } else {
            istyle = *(const DWORD *)p;
            iex = *(const DWORD *)(p + 2);
            p += 4;
        }
        const short x = (short)p[0];
        const short y = (short)p[1];
        const short cx = (short)p[2];
        const short cy = (short)p[3];
        p += 4;
        if (ex) {
            id = *(const DWORD *)p;
            p += 2;
        } else {
            id = p[0];
            p += 1;
        }
        nl("      item ");
        say_int((long)id);
        say(" style ");
        say_hex(istyle);
        say(" ex ");
        say_hex(iex);
        say(" ");
        say_int(x);
        say(",");
        say_int(y);
        say(",");
        say_int(cx);
        say(",");
        say_int(cy);
        p = say_sz_or_ord(p, "class");
        p = say_sz_or_ord(p, "text");
        p += 1 + (*p + 1) / 2;
    }
}

/* Builds a classic DLGTEMPLATE in memory, as a resource compiler lays it
 * out. */
typedef struct {
    WORD words[512];
    int n;
    WORD *count;
} builder;

static void put(builder *b, WORD w) {
    b->words[b->n++] = w;
}

static void put32(builder *b, DWORD d) {
    put(b, (WORD)(d & 0xffffu));
    put(b, (WORD)(d >> 16));
}

static void put_text(builder *b, const char *text) {
    while (*text != 0) {
        put(b, (WORD)(unsigned char)*text++);
    }
    put(b, 0);
}

static void begin_template(builder *b, DWORD style, int cx, int cy, const char *caption) {
    b->n = 0;
    put32(b, style | DS_SETFONT);
    put32(b, 0);
    b->count = &b->words[b->n];
    put(b, 0);
    put(b, 0);
    put(b, 0);
    put(b, (WORD)cx);
    put(b, (WORD)cy);
    put(b, 0);
    put(b, 0);
    put_text(b, caption);
    put(b, 8);
    put_text(b, "MS Shell Dlg");
}

static void add_item(builder *b, DWORD style, int x, int y, int cx, int cy, WORD id, WORD class_ordinal,
                     const char *text) {
    if (b->n & 1) {
        put(b, 0);
    }
    put32(b, style | WS_CHILD | WS_VISIBLE);
    put32(b, 0);
    put(b, (WORD)x);
    put(b, (WORD)y);
    put(b, (WORD)cx);
    put(b, (WORD)cy);
    put(b, id);
    put(b, 0xffff);
    put(b, class_ordinal);
    put_text(b, text);
    put(b, 0);
    ++*b->count;
}

/* ---- The comctl32 resource MFC reads ------------------------------------------------------- */

/* MFC's AfxGetPropSheetFont finds comctl32's own sheet template, 1006, and
 * gives its font to every page; the template is what the sheet is made
 * from. */
static void sheet_resource(void) {
    nl("resource");
    HMODULE comctl = GetModuleHandleW(W("comctl32.dll"));
    nl("  comctl32 ");
    say_yes(comctl != NULL);
    const UINT ids[] = {1006, 1020};
    for (int i = 0; i < 2; ++i) {
        HRSRC r = FindResourceW(comctl, MAKEINTRESOURCEW(ids[i]), MAKEINTRESOURCEW(5));
        nl("  dialog ");
        say_int(ids[i]);
        say(" ");
        say_yes(r != NULL);
        if (r != NULL) {
            say_template(LockResource(LoadResource(comctl, r)));
        }
    }
}

/* ---- Tab control --------------------------------------------------------------------------- */

static HWND g_tab;
static int g_veto;

static LRESULT tab_send(UINT msg, WPARAM w, LPARAM l) {
    return SendMessageW(g_tab, msg, w, l);
}

static void insert_tab(int index, const WCHAR *text, LPARAM param) {
    TCITEMW item;
    memset(&item, 0, sizeof item);
    item.mask = TCIF_TEXT | TCIF_PARAM;
    item.pszText = (LPWSTR)text;
    item.lParam = param;
    nl("  TCM_INSERTITEMW ");
    say_int(index);
    say(" ");
    say_w(text);
    say(" -> ");
    say_int((long)tab_send(TCM_INSERTITEMW, (WPARAM)index, (LPARAM)&item));
}

static void say_tabs(HWND tab) {
    const int count = (int)SendMessageW(tab, TCM_GETITEMCOUNT, 0, 0);
    nl("  count ");
    say_int(count);
    say(" cursel ");
    say_int((long)SendMessageW(tab, TCM_GETCURSEL, 0, 0));
    say(" focus ");
    say_int((long)SendMessageW(tab, TCM_GETCURFOCUS, 0, 0));
    say(" rows ");
    say_int((long)SendMessageW(tab, TCM_GETROWCOUNT, 0, 0));
    for (int i = 0; i < count; ++i) {
        RECT r = {-7, -7, -7, -7};
        const LRESULT ok = SendMessageW(tab, TCM_GETITEMRECT, (WPARAM)i, (LPARAM)&r);
        WCHAR text[40];
        text[0] = 0;
        /* Room after the item for the extra bytes a control keeps per
         * item (TCM_SETITEMEXTRA), which TCM_GETITEMW copies over lParam
         * and beyond. */
        union {
            TCITEMW item;
            BYTE bytes[64];
        } u;
        memset(u.bytes, 0xcc, sizeof u.bytes);
        TCITEMW item;
        memset(&item, 0, sizeof item);
        item.mask = TCIF_TEXT | TCIF_PARAM | TCIF_STATE | TCIF_IMAGE;
        item.dwStateMask = 0xffffffffu;
        item.pszText = text;
        item.cchTextMax = 40;
        item.lParam = -7;
        item.iImage = -7;
        u.item = item;
        const LRESULT got = SendMessageW(tab, TCM_GETITEMW, (WPARAM)i, (LPARAM)&u.item);
        item = u.item;
        int extra = 0;
        for (int b = (int)sizeof(TCITEMW); b < (int)sizeof u.bytes; ++b) {
            if (u.bytes[b] != 0xcc) {
                extra = b - (int)sizeof(TCITEMW) + 1;
            }
        }
        nl("    item ");
        say_int(i);
        say(" rect ");
        say_int((long)ok);
        say(" ");
        say_rect(&r);
        say(" get ");
        say_int((long)got);
        say(" ");
        say_w(text);
        say(" param ");
        if (tab == g_tab) {
            say_int((long)item.lParam);
        } else {
            say(item.lParam != 0 ? "set" : "zero");
        }
        say(" beyond ");
        say_int(extra);
        say(" state ");
        say_int((long)item.dwState);
        say(" image ");
        say_int(item.iImage);
    }
}

static void say_adjust(HWND tab) {
    RECT r;
    GetClientRect(tab, &r);
    nl("  TCM_ADJUSTRECT FALSE ");
    say_rect(&r);
    SendMessageW(tab, TCM_ADJUSTRECT, FALSE, (LPARAM)&r);
    say(" -> ");
    say_rect(&r);
    nl("  TCM_ADJUSTRECT TRUE ");
    say_rect(&r);
    SendMessageW(tab, TCM_ADJUSTRECT, TRUE, (LPARAM)&r);
    say(" -> ");
    say_rect(&r);
}

static void hit(int x, int y) {
    TCHITTESTINFO info;
    info.pt.x = x;
    info.pt.y = y;
    info.flags = 0x7777;
    nl("  TCM_HITTEST ");
    say_int(x);
    say(",");
    say_int(y);
    say(" -> ");
    say_int((long)tab_send(TCM_HITTEST, 0, (LPARAM)&info));
    say(" flags ");
    say_int((long)info.flags);
}

static void centre_of(HWND tab, int index, int *x, int *y) {
    RECT r;
    SendMessageW(tab, TCM_GETITEMRECT, (WPARAM)index, (LPARAM)&r);
    *x = (r.left + r.right) / 2;
    *y = (r.top + r.bottom) / 2;
}

static void click(HWND tab, int index) {
    int x;
    int y;
    centre_of(tab, index, &x, &y);
    nl("  click ");
    say_int(index);
    SendMessageW(tab, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
    SendMessageW(tab, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    pump();
}

static void key(HWND h, UINT vk) {
    nl("  key ");
    say_int((long)vk);
    SendMessageW(h, WM_KEYDOWN, vk, 1);
    SendMessageW(h, WM_KEYUP, vk, (LPARAM)0xc0000001u);
    pump();
}

static void tab_pixels(const char *label) {
    RECT r;
    GetClientRect(g_tab, &r);
    RedrawWindow(g_tab, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
    HDC dc = GetDC(g_tab);
    show_at(dc, 0, 0, r.right, 26, label);
    show_at(dc, 0, r.bottom - 3, r.right, 3, "bottom");
    ReleaseDC(g_tab, dc);
}

static void tab(void) {
    nl("tab");
    g_tab = CreateWindowExW(0, WC_TABCONTROLW, W(""), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 10, 10, 300, 100,
                            g_main, (HMENU)TAB_ID, g_instance, NULL);
    nl("  created ");
    say_yes(g_tab != NULL);
    say_style(g_tab);
    say_font(g_tab);
    tab_send(WM_SETFONT, (WPARAM)g_font, FALSE);
    say_tabs(g_tab);
    say_adjust(g_tab);

    insert_tab(0, W("Text"), 10);
    say_answer("cursel", (long)tab_send(TCM_GETCURSEL, 0, 0));
    insert_tab(1, W("Rich Text"), 11);
    insert_tab(5, W("Embedded"), 12);
    insert_tab(1, W("Write"), 13);
    say_tabs(g_tab);
    say_adjust(g_tab);

    TCITEMW item;
    memset(&item, 0, sizeof item);
    item.mask = TCIF_TEXT;
    item.pszText = (LPWSTR)W("Word");
    say_answer("TCM_SETITEMW 1 Word", (long)tab_send(TCM_SETITEMW, 1, (LPARAM)&item));
    say_answer("TCM_SETCURSEL 2", (long)tab_send(TCM_SETCURSEL, 2, 0));
    say_answer("TCM_SETCURSEL 9", (long)tab_send(TCM_SETCURSEL, 9, 0));
    say_tabs(g_tab);

    int x;
    int y;
    centre_of(g_tab, 1, &x, &y);
    hit(x, y);
    hit(x, 60);
    hit(299, 5);
    tab_pixels("tabs");

    click(g_tab, 0);
    say_tabs(g_tab);
    g_veto = 1;
    click(g_tab, 3);
    g_veto = 0;
    say_tabs(g_tab);
    click(g_tab, 0);

    SetFocus(g_tab);
    pump();
    tab_pixels("focused");
    key(g_tab, VK_RIGHT);
    key(g_tab, VK_RIGHT);
    key(g_tab, VK_LEFT);
    key(g_tab, VK_END);
    key(g_tab, VK_HOME);
    key(g_tab, VK_LEFT);
    say_tabs(g_tab);
    SetFocus(g_main);
    pump();

    say_answer("TCM_DELETEITEM 1", (long)tab_send(TCM_DELETEITEM, 1, 0));
    say_tabs(g_tab);
    say_answer("TCM_DELETEITEM 7", (long)tab_send(TCM_DELETEITEM, 7, 0));
    say_answer("TCM_DELETEALLITEMS", (long)tab_send(TCM_DELETEALLITEMS, 0, 0));
    say_tabs(g_tab);
    DestroyWindow(g_tab);
    g_tab = NULL;
    pump();

    /* A narrow multi-line control: how many rows six tabs take. */
    g_tab = CreateWindowExW(0, WC_TABCONTROLW, W(""), WS_CHILD | WS_VISIBLE | TCS_MULTILINE, 10, 10, 150, 120,
                            g_main, (HMENU)TAB_ID, g_instance, NULL);
    tab_send(WM_SETFONT, (WPARAM)g_font, FALSE);
    nl("multiline");
    insert_tab(0, W("Text"), 0);
    insert_tab(1, W("Rich Text"), 1);
    insert_tab(2, W("Word"), 2);
    insert_tab(3, W("Write"), 3);
    insert_tab(4, W("Embedded"), 4);
    insert_tab(5, W("Last"), 5);
    say_tabs(g_tab);
    say_adjust(g_tab);
    say_answer("TCM_SETCURSEL 1", (long)tab_send(TCM_SETCURSEL, 1, 0));
    say_tabs(g_tab);
    DestroyWindow(g_tab);
    g_tab = NULL;
    pump();
}

/* What a font gives the tabs: its metrics, the texts' widths, and the
 * control's minimum tab width. */
static void say_metrics(HFONT font, const char *label) {
    HDC dc = GetDC(g_main);
    HGDIOBJ old = SelectObject(dc, font);
    TEXTMETRICW tm;
    memset(&tm, 0, sizeof tm);
    GetTextMetricsW(dc, &tm);
    nl("  metrics ");
    say(label);
    say(" height ");
    say_int(tm.tmHeight);
    say(" ascent ");
    say_int(tm.tmAscent);
    say(" average ");
    say_int(tm.tmAveCharWidth);
    say(" leading ");
    say_int(tm.tmExternalLeading);
    static const char *const texts[] = {"Text", "Rich Text", "Word", "Write", "Embedded", "Last"};
    for (int i = 0; i < 6; ++i) {
        WCHAR w[16];
        int n = 0;
        for (; texts[i][n] != 0; ++n) {
            w[n] = (WCHAR)texts[i][n];
        }
        SIZE size = {0, 0};
        GetTextExtentPoint32W(dc, w, n, &size);
        say(" ");
        say(texts[i]);
        say("=");
        say_int(size.cx);
    }
    SelectObject(dc, old);
    ReleaseDC(g_main, dc);
    HWND t = CreateWindowExW(0, WC_TABCONTROLW, W(""), WS_CHILD, 0, 0, 300, 100, g_main, (HMENU)(TAB_ID + 2),
                             g_instance, NULL);
    if (font != NULL) {
        SendMessageW(t, WM_SETFONT, (WPARAM)font, FALSE);
    }
    nl("    TCM_SETMINTABWIDTH -> ");
    say_int((long)SendMessageW(t, TCM_SETMINTABWIDTH, 0, 30));
    say(" then ");
    say_int((long)SendMessageW(t, TCM_SETMINTABWIDTH, 0, -1));
    DestroyWindow(t);
}

/* What TCM_GETITEMRECT answers for controls made like the sheet's. */
static void rect_variant(const char *label, DWORD style, int extra, int font) {
    HWND t = CreateWindowExW(WS_EX_NOPARENTNOTIFY, WC_TABCONTROLW, W(""), WS_CHILD | style, 10, 10, 300, 100, g_main,
                             (HMENU)(TAB_ID + 1), g_instance, NULL);
    if (font) {
        SendMessageW(t, WM_SETFONT, (WPARAM)g_font, FALSE);
    }
    if (extra) {
        nl("  TCM_SETITEMEXTRA -> ");
        say_int((long)SendMessageW(t, TCM_SETITEMEXTRA, (WPARAM)extra, 0));
    }
    BYTE item[64];
    memset(item, 0, sizeof item);
    TCITEMW *ti = (TCITEMW *)item;
    ti->mask = TCIF_TEXT;
    ti->pszText = (LPWSTR)W("Text");
    SendMessageW(t, TCM_INSERTITEMW, 0, (LPARAM)item);
    RECT r = {-7, -7, -7, -7};
    const LRESULT ok = SendMessageW(t, TCM_GETITEMRECT, 0, (LPARAM)&r);
    nl("  variant ");
    say(label);
    say(" rect ");
    say_int((long)ok);
    say(" ");
    say_rect(&r);
    r.left = r.top = r.right = r.bottom = -7;
    nl("    item 3 rect ");
    say_int((long)SendMessageW(t, TCM_GETITEMRECT, 3, (LPARAM)&r));
    say(" ");
    say_rect(&r);
    ShowWindow(t, SW_SHOW);
    r.left = r.top = r.right = r.bottom = -7;
    nl("    shown rect ");
    say_int((long)SendMessageW(t, TCM_GETITEMRECT, 0, (LPARAM)&r));
    say(" ");
    say_rect(&r);
    DestroyWindow(t);
}

static void rect_variants(void) {
    nl("variants");
    say_metrics(g_font, "liberation");
    rect_variant("plain", WS_VISIBLE, 0, 1);
    rect_variant("hidden", 0, 0, 1);
    rect_variant("sheet style", WS_VISIBLE | WS_CLIPSIBLINGS | WS_GROUP | WS_TABSTOP | TCS_MULTILINE, 0, 1);
    rect_variant("extra 4", WS_VISIBLE, 4, 1);
    rect_variant("extra 8 multiline", WS_VISIBLE | TCS_MULTILINE, 8, 1);
    pump();
}

/* ---- Property sheets ------------------------------------------------------------------------ */

/* The first version of PROPSHEETPAGEW, 40 bytes: MFC 4.2 passes an array
 * of these, and the sheet steps through it by each page's dwSize. */
typedef struct {
    DWORD dwSize;
    DWORD dwFlags;
    HINSTANCE hInstance;
    const DLGTEMPLATE *pResource;
    HICON hIcon;
    LPCWSTR pszTitle;
    DLGPROC pfnDlgProc;
    LPARAM lParam;
    LPFNPSPCALLBACKW pfnCallback;
    UINT *pcRefParent;
} page_v1;

static builder g_templates[MAX_PAGES];
static page_v1 g_pages[MAX_PAGES];
static HWND g_page_windows[MAX_PAGES];
static HWND g_sheet;
static int g_refuse;
static WNDPROC g_sheet_proc;
static HHOOK g_hook;

static int page_index(HWND h) {
    for (int i = 0; i < MAX_PAGES; ++i) {
        if (g_page_windows[i] == h && h != NULL) {
            return i;
        }
    }
    return -1;
}

static const char *psn_name(UINT code) {
    switch (code) {
    case PSN_SETACTIVE:
        return "PSN_SETACTIVE";
    case PSN_KILLACTIVE:
        return "PSN_KILLACTIVE";
    case PSN_APPLY:
        return "PSN_APPLY";
    case PSN_RESET:
        return "PSN_RESET";
    case PSN_HELP:
        return "PSN_HELP";
    case PSN_QUERYCANCEL:
        return "PSN_QUERYCANCEL";
    case PSN_TRANSLATEACCELERATOR:
        return "PSN_TRANSLATEACCELERATOR";
    case PSN_QUERYINITIALFOCUS:
        return "PSN_QUERYINITIALFOCUS";
    case PSN_FIRST - 11:
        return "PSN_LASTCHANCEAPPLY";
    default:
        return NULL;
    }
}

static INT_PTR CALLBACK page_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_INITDIALOG: {
        const PROPSHEETPAGEW *p = (const PROPSHEETPAGEW *)l;
        const int index = (int)p->lParam;
        if (index >= 0 && index < MAX_PAGES) {
            g_page_windows[index] = h;
        }
        nl("    page ");
        say_int(index);
        say(" WM_INITDIALOG ");
        say(p == (const PROPSHEETPAGEW *)&g_pages[index] ? "caller's" : "copy");
        say(" size ");
        say_int((long)p->dwSize);
        say(" flags ");
        say_hex(p->dwFlags);
        say(" focus ");
        say_yes(w != 0);
        say_style(h);
        return TRUE;
    }
    case WM_NOTIFY: {
        const PSHNOTIFY *n = (const PSHNOTIFY *)l;
        const char *name = psn_name(n->hdr.code);
        nl("    page ");
        say_int(page_index(h));
        say(" ");
        if (name != NULL) {
            say(name);
        } else {
            say("notify ");
            say_int((long)(int)n->hdr.code);
        }
        say(" from ");
        say(n->hdr.hwndFrom == g_sheet ? "sheet" : "other");
        say(" id ");
        say_int((long)n->hdr.idFrom);
        if (n->hdr.code == PSN_QUERYINITIALFOCUS) {
            say(" control ");
            say_int(GetDlgCtrlID((HWND)n->lParam));
        } else if (n->hdr.code == PSN_TRANSLATEACCELERATOR) {
            const MSG *m = (const MSG *)n->lParam;
            say(" message ");
            say_hex(m->message);
            say(" key ");
            say_int((long)m->wParam);
        } else {
            say(" lParam ");
            say_int((long)n->lParam);
        }
        if (n->hdr.code == PSN_KILLACTIVE && g_refuse && page_index(h) == 1) {
            g_refuse = 0;
            say(" refused");
            SetWindowLongW(h, DWL_MSGRESULT, TRUE);
            return TRUE;
        }
        return FALSE;
    }
    case WM_DESTROY:
        nl("    page ");
        say_int(page_index(h));
        say(" WM_DESTROY");
        return FALSE;
    default:
        return FALSE;
    }
}

static UINT CALLBACK page_callback(HWND h, UINT msg, PROPSHEETPAGEW *p) {
    nl("    page ");
    say_int((long)p->lParam);
    say(" callback ");
    say(msg == PSPCB_CREATE ? "PSPCB_CREATE" : msg == PSPCB_RELEASE ? "PSPCB_RELEASE" : "other");
    say(" window ");
    say_yes(h != NULL);
    say(" ");
    say(p == (PROPSHEETPAGEW *)&g_pages[p->lParam] ? "caller's" : "copy");
    return 1;
}

static void make_page(int index, DWORD flags, const char *title) {
    builder *b = &g_templates[index];
    switch (index) {
    case 0:
        begin_template(b, WS_CHILD | WS_DISABLED | WS_CAPTION, 200, 110, "Text");
        add_item(b, BS_GROUPBOX, 7, 7, 186, 50, 1001, 0x0080, "Wrap");
        add_item(b, BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, 14, 20, 80, 10, 1002, 0x0080, "None");
        add_item(b, BS_AUTORADIOBUTTON, 14, 32, 80, 10, 1003, 0x0080, "Window");
        add_item(b, BS_AUTOCHECKBOX | WS_GROUP | WS_TABSTOP, 7, 64, 80, 10, 1004, 0x0080, "Ruler");
        break;
    case 1:
        begin_template(b, WS_CHILD | WS_DISABLED | WS_CAPTION, 180, 120, "Ignored");
        add_item(b, BS_AUTOCHECKBOX | WS_TABSTOP, 7, 7, 80, 10, 2001, 0x0080, "Bar");
        add_item(b, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 7, 24, 100, 14, 2002, 0x0081, "");
        break;
    case 2:
        begin_template(b, WS_CHILD | WS_DISABLED | WS_CAPTION, 150, 60, "Embedded");
        add_item(b, BS_AUTOCHECKBOX | WS_TABSTOP, 7, 7, 80, 10, 3001, 0x0080, "Wide");
        break;
    default:
        begin_template(b, WS_CHILD | WS_DISABLED | WS_CAPTION, 100, 40, "Write");
        add_item(b, SS_LEFT, 7, 7, 60, 8, 4001, 0x0082, "Last");
        break;
    }
    page_v1 *p = &g_pages[index];
    memset(p, 0, sizeof *p);
    p->dwSize = PROPSHEETPAGEW_V1_SIZE;
    p->dwFlags = PSP_DLGINDIRECT | PSP_USECALLBACK | flags;
    p->hInstance = g_instance;
    p->pResource = (const DLGTEMPLATE *)b->words;
    p->pfnDlgProc = page_proc;
    p->lParam = index;
    p->pfnCallback = page_callback;
    if (title != NULL) {
        static WCHAR titles[MAX_PAGES][16];
        int i = 0;
        for (; title[i] != 0; ++i) {
            titles[index][i] = (WCHAR)(unsigned char)title[i];
        }
        titles[index][i] = 0;
        p->pszTitle = titles[index];
    }
}

static int CALLBACK sheet_callback(HWND h, UINT msg, LPARAM l) {
    if (msg == PSCB_PRECREATE) {
        nl("  PSCB_PRECREATE window ");
        say_yes(h != NULL);
        /* The template comctl32 hands over: its resource, or a copy. */
        HMODULE comctl = GetModuleHandleW(W("comctl32.dll"));
        HRSRC r = FindResourceW(comctl, MAKEINTRESOURCEW(1006), MAKEINTRESOURCEW(5));
        const void *resource = r != NULL ? LockResource(LoadResource(comctl, r)) : NULL;
        say(" the resource itself ");
        say_yes((const void *)l == resource);
        say_template((const void *)l);
    } else if (msg == PSCB_INITIALIZED) {
        nl("  PSCB_INITIALIZED window ");
        say_yes(h != NULL);
        say(" lParam ");
        say_int((long)l);
    } else {
        nl("  sheet callback ");
        say_int((long)msg);
    }
    return 0;
}

/* MFC's CPropertySheet::OnInitDialog, before comctl32's: the tab control
 * shrunk to 32 dialog units high, so pages smaller than the template's
 * make a smaller sheet; and here, Liberation Sans for the tabs. */
static LRESULT CALLBACK sheet_subclass(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_INITDIALOG) {
        HWND tab = GetDlgItem(h, 0x3020);
        nl("  sheet WM_INITDIALOG tab ");
        say_yes(tab != NULL);
        if (tab != NULL) {
            RECT old;
            GetWindowRect(tab, &old);
            POINT a = {old.left, old.top};
            POINT b = {old.right, old.bottom};
            ScreenToClient(h, &a);
            ScreenToClient(h, &b);
            RECT fresh = {0, 0, 0, 32};
            MapDialogRect(h, &fresh);
            say(" at ");
            say_int(a.x);
            say(",");
            say_int(a.y);
            say(",");
            say_int(b.x);
            say(",");
            say_int(b.y);
            say(" 32 units ");
            say_int(fresh.bottom);
            say_style(tab);
            say_font(tab);
            if (fresh.bottom < b.y) {
                SetWindowPos(tab, NULL, 0, 0, b.x - a.x, b.y - a.y - fresh.bottom,
                             SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE);
            }
            SendMessageW(tab, WM_SETFONT, (WPARAM)g_font, FALSE);
            nl("    children before");
            say_children(h, "      ");
        }
        const LRESULT r = CallWindowProcW(g_sheet_proc, h, msg, w, l);
        nl("  sheet WM_INITDIALOG -> ");
        say_int((long)r);
        return r;
    }
    if (msg == WM_NOTIFY) {
        const NMHDR *n = (const NMHDR *)l;
        nl("    sheet WM_NOTIFY ");
        say_int((long)(int)n->code);
        say(" id ");
        say_int((long)n->idFrom);
    }
    if (msg == WM_COMMAND) {
        nl("  sheet WM_COMMAND ");
        say_int(LOWORD(w));
        say(" code ");
        say_int(HIWORD(w));
    }
    return CallWindowProcW(g_sheet_proc, h, msg, w, l);
}

static LRESULT CALLBACK cbt_hook(int code, WPARAM w, LPARAM l) {
    if (code == HCBT_CREATEWND && g_sheet_proc == NULL) {
        HWND h = (HWND)w;
        WCHAR name[16];
        name[0] = 0;
        GetClassNameW(h, name, 16);
        const CBT_CREATEWNDW *c = (const CBT_CREATEWNDW *)l;
        if (name[0] == '#' && name[1] == '3' && !(c->lpcs->style & WS_CHILD)) {
            nl("  hook: sheet created style ");
            say_hex((unsigned long)c->lpcs->style);
            say(" ex ");
            say_hex((unsigned long)c->lpcs->dwExStyle);
            g_sheet = h;
            g_sheet_proc = (WNDPROC)SetWindowLongW(h, GWL_WNDPROC, (LONG)sheet_subclass);
        }
    }
    return CallNextHookEx(g_hook, code, w, l);
}

static void say_focus(void) {
    HWND f = GetFocus();
    nl("    focus ");
    if (f == NULL) {
        say("none");
        return;
    }
    HWND parent = GetParent(f);
    const int page = page_index(parent);
    if (page >= 0) {
        say("page ");
        say_int(page);
        say(" ");
    } else if (parent == g_sheet) {
        say("sheet ");
    } else if (f == g_sheet) {
        say("the sheet itself");
        return;
    }
    say_class(f);
    say(" ");
    say_int(GetDlgCtrlID(f));
}

static void sheet_key(UINT vk) {
    MSG m;
    memset(&m, 0, sizeof m);
    m.hwnd = GetFocus();
    m.message = WM_KEYDOWN;
    m.wParam = vk;
    m.lParam = 1;
    nl("  PSM_ISDIALOGMESSAGE key ");
    say_int((long)vk);
    const LRESULT r = SendMessageW(g_sheet, PSM_ISDIALOGMESSAGE, 0, (LPARAM)&m);
    nl("    -> ");
    say_int((long)r);
    m.message = WM_KEYUP;
    m.lParam = (LPARAM)0xc0000001u;
    SendMessageW(g_sheet, PSM_ISDIALOGMESSAGE, 0, (LPARAM)&m);
    pump();
    say_focus();
}

/* The sheet's children top to bottom: pages by index, others by id. */
static void say_zorder(void) {
    nl("    zorder");
    for (HWND c = GetWindow(g_sheet, GW_CHILD); c != NULL; c = GetWindow(c, GW_HWNDNEXT)) {
        const int page = page_index(c);
        if (page >= 0) {
            say(" p");
            say_int(page);
        } else {
            say(" ");
            say_int(GetDlgCtrlID(c));
        }
    }
}

static void say_current(void) {
    HWND page = (HWND)SendMessageW(g_sheet, PSM_GETCURRENTPAGEHWND, 0, 0);
    nl("  PSM_GETCURRENTPAGEHWND -> ");
    if (page == NULL) {
        say("none");
    } else {
        say("page ");
        say_int(page_index(page));
    }
    if (g_sheet != NULL && IsWindow(g_sheet)) {
        say_zorder();
    }
}

static void say_sheet(void) {
    say_size(g_sheet);
    say_font(g_sheet);
    say_children(g_sheet, "    ");
    HWND tab = (HWND)SendMessageW(g_sheet, PSM_GETTABCONTROL, 0, 0);
    nl("  PSM_GETTABCONTROL ");
    say(tab == GetDlgItem(g_sheet, 0x3020) ? "0x3020" : "other");
    say_tabs(tab);
    say_adjust(tab);
    say_current();
    for (int i = 0; i < MAX_PAGES; ++i) {
        if (g_page_windows[i] != NULL && IsWindow(g_page_windows[i])) {
            nl("  page ");
            say_int(i);
            say_child(g_page_windows[i], g_sheet, " ");
            say_children(g_page_windows[i], "    ");
        }
    }
}

static void sheet_pixels(const char *label) {
    HWND tab = GetDlgItem(g_sheet, 0x3020);
    HWND page = (HWND)SendMessageW(g_sheet, PSM_GETCURRENTPAGEHWND, 0, 0);
    RedrawWindow(g_sheet, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    pump();
    RECT r;
    GetWindowRect(page, &r);
    POINT a = {r.left, r.top};
    POINT b = {r.right, r.bottom};
    ScreenToClient(tab, &a);
    ScreenToClient(tab, &b);
    RECT inner = {a.x, a.y, b.x, b.y};
    show_frame(tab, &inner, label);
}

static void reset_pages(void) {
    for (int i = 0; i < MAX_PAGES; ++i) {
        g_page_windows[i] = NULL;
    }
}

/* As MFC's CPropertySheet::DoModal makes WordPad's Options sheet: the
 * first versions of the structures, the pages by value and indirect, a
 * callback, modeless, and the sheet subclassed by a CBT hook as it is
 * created. */
static void sheet(void) {
    nl("sheet");
    reset_pages();
    make_page(0, 0, NULL);
    make_page(1, PSP_USETITLE, "Rich Text");
    make_page(2, 0, NULL);
    PROPSHEETHEADERW h;
    memset(&h, 0, sizeof h);
    h.dwSize = PROPSHEETHEADERW_V1_SIZE;
    h.dwFlags = PSH_PROPSHEETPAGE | PSH_MODELESS | PSH_USECALLBACK;
    h.hwndParent = g_main;
    h.hInstance = g_instance;
    h.pszCaption = W("Sheet");
    h.nPages = 3;
    h.nStartPage = 1;
    h.ppsp = (LPCPROPSHEETPAGEW)g_pages;
    h.pfnCallback = sheet_callback;
    g_sheet = NULL;
    g_sheet_proc = NULL;
    g_hook = SetWindowsHookExW(WH_CBT, cbt_hook, NULL, GetCurrentThreadId());
    HWND made = (HWND)PropertySheetW(&h);
    UnhookWindowsHookEx(g_hook);
    nl("  PropertySheetW -> ");
    say(made == NULL ? "none" : made == g_sheet ? "the sheet" : "other");
    say(" owner enabled ");
    say_yes(IsWindowEnabled(g_main));
    pump();
    say_sheet();
    say_focus();
    sheet_pixels("start");

    HWND apply = GetDlgItem(g_sheet, 0x3021);
    nl("  PSM_CHANGED");
    SendMessageW(g_sheet, PSM_CHANGED, (WPARAM)g_page_windows[1], 0);
    say(" apply enabled ");
    say_yes(IsWindowEnabled(apply));
    nl("  PSM_UNCHANGED");
    SendMessageW(g_sheet, PSM_UNCHANGED, (WPARAM)g_page_windows[1], 0);
    say(" apply enabled ");
    say_yes(IsWindowEnabled(apply));
    SendMessageW(g_sheet, PSM_CHANGED, (WPARAM)g_page_windows[1], 0);

    nl("  PSM_PRESSBUTTON apply, first");
    say_focus();
    SendMessageW(g_sheet, PSM_PRESSBUTTON, PSBTN_APPLYNOW, 0);
    pump();
    nl("    apply enabled ");
    say_yes(IsWindowEnabled(apply));
    SendMessageW(g_sheet, PSM_CHANGED, (WPARAM)g_page_windows[1], 0);

    nl("  PSM_SETCURSEL 0");
    say_answer("result", (long)SendMessageW(g_sheet, PSM_SETCURSEL, 0, 0));
    say_current();
    nl("  PSM_SETCURSEL 2");
    say_answer("result", (long)SendMessageW(g_sheet, PSM_SETCURSEL, 2, 0));
    say_current();
    HWND tab = GetDlgItem(g_sheet, 0x3020);
    click(tab, 1);
    say_current();
    g_refuse = 1;
    click(tab, 0);
    say_current();
    g_refuse = 1;
    nl("  PSM_SETCURSEL 2 refused");
    say_answer("result", (long)SendMessageW(g_sheet, PSM_SETCURSEL, 2, 0));
    g_refuse = 0;
    say_current();
    say_sheet();
    sheet_pixels("second");

    /* The keyboard, as MFC's PreTranslateMessage hands it to the sheet. */
    SetFocus(tab);
    pump();
    say_focus();
    sheet_key(VK_RIGHT);
    say_current();
    sheet_key(VK_LEFT);
    say_current();
    for (int i = 0; i < 6; ++i) {
        sheet_key(VK_TAB);
    }

    nl("  PSM_SETTITLEW");
    SendMessageW(g_sheet, PSM_SETTITLEW, 0, (LPARAM)W("Changed"));
    say_text(g_sheet);
    SendMessageW(g_sheet, PSM_SETTITLEW, PSH_PROPTITLE, (LPARAM)W("Thing"));
    say_text(g_sheet);

    make_page(3, 0, NULL);
    HPROPSHEETPAGE added = CreatePropertySheetPageW((LPCPROPSHEETPAGEW)&g_pages[3]);
    nl("  CreatePropertySheetPageW ");
    say_yes(added != NULL);
    say_answer("PSM_ADDPAGE", (long)SendMessageW(g_sheet, PSM_ADDPAGE, 0, (LPARAM)added));
    say_tabs(tab);
    say_answer("PSM_SETCURSEL 3", (long)SendMessageW(g_sheet, PSM_SETCURSEL, 3, 0));
    say_current();
    say_sheet();
    say_answer("PSM_SETCURSEL 1", (long)SendMessageW(g_sheet, PSM_SETCURSEL, 1, 0));
    say_current();
    nl("  PSM_REMOVEPAGE 2");
    SendMessageW(g_sheet, PSM_REMOVEPAGE, 2, 0);
    say_tabs(tab);
    say_current();

    nl("  PSM_PRESSBUTTON apply");
    say_focus();
    SendMessageW(g_sheet, PSM_PRESSBUTTON, PSBTN_APPLYNOW, 0);
    pump();
    nl("    apply enabled ");
    say_yes(IsWindowEnabled(apply));
    say_current();

    nl("  WM_COMMAND IDOK");
    SendMessageW(g_sheet, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), (LPARAM)GetDlgItem(g_sheet, IDOK));
    pump();
    say_current();
    nl("  sheet window ");
    say_yes(IsWindow(g_sheet));
    say(" visible ");
    say_yes(IsWindowVisible(g_sheet));
    say(" owner enabled ");
    say_yes(IsWindowEnabled(g_main));
    nl("  DestroyWindow");
    DestroyWindow(g_sheet);
    pump();
    g_sheet = NULL;
}

static int g_modal_press;

static int CALLBACK modal_callback(HWND h, UINT msg, LPARAM l) {
    (void)l;
    if (msg == PSCB_INITIALIZED) {
        g_sheet = h;
        nl("  PSCB_INITIALIZED");
        say_sheet();
        PostMessageW(g_main, WM_APP, 0, 0);
    }
    return 0;
}

/* A modal sheet without the Apply button, ended by its own buttons. */
static void modal(int press, const char *label) {
    nl("modal ");
    say(label);
    reset_pages();
    make_page(0, 0, NULL);
    make_page(2, 0, NULL);
    g_pages[1] = g_pages[2];
    PROPSHEETHEADERW h;
    memset(&h, 0, sizeof h);
    h.dwSize = PROPSHEETHEADERW_V1_SIZE;
    h.dwFlags = PSH_PROPSHEETPAGE | PSH_NOAPPLYNOW | PSH_USECALLBACK;
    h.hwndParent = g_main;
    h.hInstance = g_instance;
    h.pszCaption = W("Modal");
    h.nPages = 2;
    h.ppsp = (LPCPROPSHEETPAGEW)g_pages;
    h.pfnCallback = modal_callback;
    g_modal_press = press;
    const INT_PTR r = PropertySheetW(&h);
    nl("  PropertySheetW -> ");
    say_int((long)r);
    say(" owner enabled ");
    say_yes(IsWindowEnabled(g_main));
    pump();
    g_sheet = NULL;
}

/* ---- The parent ---------------------------------------------------------------------------- */

static const char *notify_name(UINT code) {
    switch (code) {
    case TCN_SELCHANGE:
        return "TCN_SELCHANGE";
    case TCN_SELCHANGING:
        return "TCN_SELCHANGING";
    case TCN_KEYDOWN:
        return "TCN_KEYDOWN";
    case TCN_FOCUSCHANGE:
        return "TCN_FOCUSCHANGE";
    case NM_CLICK:
        return "NM_CLICK";
    case NM_RCLICK:
        return "NM_RCLICK";
    case NM_RELEASEDCAPTURE:
        return "NM_RELEASEDCAPTURE";
    case NM_SETFOCUS:
        return "NM_SETFOCUS";
    case NM_KILLFOCUS:
        return "NM_KILLFOCUS";
    default:
        return NULL;
    }
}

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_NOTIFY:
        if (g_log) {
            const NMHDR *n = (const NMHDR *)l;
            const char *name = notify_name(n->code);
            nl("    WM_NOTIFY ");
            if (name != NULL) {
                say(name);
            } else {
                say_int((long)(int)n->code);
            }
            say(" id ");
            say_int((long)n->idFrom);
            say(" from ");
            say(n->hwndFrom == g_tab && g_tab != NULL ? "tab"
                : n->hwndFrom == g_sheet && g_sheet != NULL ? "sheet"
                : page_index(n->hwndFrom) >= 0 ? "page"
                : "other");
            if (n->hwndFrom == g_tab && g_tab != NULL) {
                say(" cursel ");
                say_int((long)SendMessageW(g_tab, TCM_GETCURSEL, 0, 0));
            }
            if (n->code == TCN_KEYDOWN) {
                const NMTCKEYDOWN *k = (const NMTCKEYDOWN *)l;
                say(" key ");
                say_int(k->wVKey);
                say(" flags ");
                say_hex(k->flags);
            }
            if (n->code == TCN_SELCHANGING && g_veto) {
                say(" vetoed");
                return TRUE;
            }
        }
        return 0;
    case WM_APP:
        nl("  in the modal loop");
        say_sheet();
        say_focus();
        PostMessageW(g_sheet, PSM_PRESSBUTTON, (WPARAM)g_modal_press, 0);
        return 0;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

/* LSANS.TTF beside the program on Windows XP, as statusbar.exe takes it;
 * SSW has Liberation Sans already. */
static void make_font(void) {
    WCHAR path[300];
    DWORD n = GetModuleFileNameW(NULL, path, 260);
    while (n > 0 && path[n - 1] != '\\') {
        --n;
    }
    for (const char *c = "LSANS.TTF"; *c != 0; ++c) {
        path[n++] = (WCHAR)*c;
    }
    path[n] = 0;
    AddFontResourceW(path);
    LOGFONTW lf = {0};
    lf.lfHeight = -11;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = ANSI_CHARSET;
    const WCHAR *face = W("Liberation Sans");
    for (int i = 0; face[i] != 0; ++i) {
        lf.lfFaceName[i] = face[i];
    }
    g_font = CreateFontIndirectW(&lf);
}

static void make_main(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = g_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = W("PropertySheetFixture");
    RegisterClassW(&wc);
    RECT frame = {0, 0, CLIENT_WIDTH, CLIENT_HEIGHT};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    g_main = CreateWindowExW(0, W("PropertySheetFixture"), W("propsheet"), WS_OVERLAPPEDWINDOW, 40, 40,
                             frame.right - frame.left, frame.bottom - frame.top, NULL, NULL, g_instance, NULL);
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    make_font();
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_TAB_CLASSES};
    say("propsheet.exe: InitCommonControlsEx ");
    say_int(InitCommonControlsEx(&icc));
    make_main();
    ShowWindow(g_main, SW_SHOWNORMAL);
    UpdateWindow(g_main);
    pump();
    g_log = 1;

    sheet_resource();
    tab();
    rect_variants();
    sheet();
    modal(PSBTN_CANCEL, "cancel");
    modal(PSBTN_OK, "ok");

    g_log = 0;
    nl("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
