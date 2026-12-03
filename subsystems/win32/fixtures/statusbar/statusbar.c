/*
 * statusbar.exe -- The WP8a fixture of the common controls
 * (WIN32_WORDPAD_ROADMAP.md, WP8): msctls_statusbar32 from comctl32.dll,
 * Microsoft's on Windows XP (the system's own, version 5 without a
 * manifest) and SSW's here, asked what MFC's CStatusBar and WordPad ask
 * of it, and the interface metrics MFC takes its font from.
 *
 * It writes SPI_GETNONCLIENTMETRICS; makes status bars with and without a
 * size grip, aligned by the control and placed by the program as MFC
 * places them; sets parts, texts of every kind, an owner-drawn part, a
 * minimum height, a font and the simple mode, and reads back the parts,
 * borders, rectangles, texts and sizes; moves the parent; clicks and
 * double-clicks each part with both buttons (mouse messages posted to the
 * control); asks where the size grip is; and writes the control's pixels,
 * its texts empty, row by row. The parent writes what the control sends
 * it.
 */
#include <windows.h>
#include <commctrl.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

DECLSPEC_IMPORT HMODULE WINAPI GetModuleHandleW(LPCWSTR name);
DECLSPEC_IMPORT BOOL WINAPI InitCommonControlsEx(const INITCOMMONCONTROLSEX *icc);

#define CLIENT_WIDTH 400
#define CLIENT_HEIGHT 300
#define ID_STATUS 200

static HINSTANCE g_instance;
static HWND g_main;
static HWND g_bar;
static int g_log;

/* The compiler copies structures with memcpy; the fixture links no C
 * runtime, so it brings its own. */
void *memcpy(void *to, const void *from, unsigned int n) {
    unsigned char *t = to;
    const unsigned char *f = from;
    for (unsigned int i = 0; i < n; ++i) {
        t[i] = f[i];
    }
    return to;
}

static const char k_hex[] = "0123456789abcdef";

static void say_text(const WCHAR *text, int n) {
    char out[8];
    say("[");
    for (int i = 0; i < n; ++i) {
        const unsigned c = text[i];
        if (c == '\t') {
            say("\\t");
        } else if (c >= 0x20 && c < 0x7f) {
            out[0] = (char)c;
            out[1] = 0;
            say(out);
        } else {
            out[0] = '\\';
            out[1] = 'u';
            out[2] = k_hex[(c >> 12) & 15u];
            out[3] = k_hex[(c >> 8) & 15u];
            out[4] = k_hex[(c >> 4) & 15u];
            out[5] = k_hex[c & 15u];
            out[6] = 0;
            say(out);
        }
    }
    say("]");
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

static void say_font(const LOGFONTW *lf) {
    say("height ");
    say_int(lf->lfHeight);
    say(" width ");
    say_int(lf->lfWidth);
    say(" weight ");
    say_int(lf->lfWeight);
    say(" italic ");
    say_int(lf->lfItalic);
    say(" charset ");
    say_int(lf->lfCharSet);
    say(" quality ");
    say_int(lf->lfQuality);
    say(" pitch ");
    say_int(lf->lfPitchAndFamily);
    say(" face ");
    int n = 0;
    while (n < 32 && lf->lfFaceName[n] != 0) {
        ++n;
    }
    say_text(lf->lfFaceName, n);
}

static LRESULT bar(UINT msg, WPARAM w, LPARAM l) {
    return SendMessageW(g_bar, msg, w, l);
}

static void pump(void) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

/* ---- What the parent hears ---------------------------------------------------------------- */

static const char *notify_name(UINT code) {
    switch (code) {
    case NM_CLICK: return "NM_CLICK";
    case NM_DBLCLK: return "NM_DBLCLK";
    case NM_RCLICK: return "NM_RCLICK";
    case NM_RDBLCLK: return "NM_RDBLCLK";
    case SBN_SIMPLEMODECHANGE: return "SBN_SIMPLEMODECHANGE";
    default: return 0;
    }
}

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_NOTIFYFORMAT:
        if (g_log) {
            line("  parent WM_NOTIFYFORMAT ");
            say(l == NF_QUERY ? "NF_QUERY" : l == NF_REQUERY ? "NF_REQUERY" : "?");
            say((HWND)w == g_bar ? " from bar" : " from other");
        }
        return NFR_UNICODE;
    case WM_NOTIFY:
        if (g_log) {
            const NMHDR *n = (const NMHDR *)l;
            line("  parent WM_NOTIFY id ");
            say_int((long)w);
            say(" ");
            const char *name = notify_name(n->code);
            if (name != 0) {
                say(name);
            } else {
                say_hex(n->code);
            }
            if (n->code == NM_CLICK || n->code == NM_DBLCLK || n->code == NM_RCLICK || n->code == NM_RDBLCLK) {
                const NMMOUSE *m = (const NMMOUSE *)l;
                /* Windows XP leaves dwItemData and dwHitInfo unset. */
                say(" item ");
                say_int((long)m->dwItemSpec);
                say(" pt ");
                say_int(m->pt.x);
                say(",");
                say_int(m->pt.y);
            }
        }
        return 0;
    case WM_DRAWITEM:
        if (g_log) {
            const DRAWITEMSTRUCT *d = (const DRAWITEMSTRUCT *)l;
            line("  parent WM_DRAWITEM id ");
            say_int((long)w);
            /* Windows XP's status bar leaves CtlType, itemAction and
             * itemState unset. */
            say(" ctl ");
            say_int((long)d->CtlID);
            say(" item ");
            say_int((long)d->itemID);
            say(d->hwndItem == g_bar ? " bar" : " other");
            say(" rect ");
            say_rect(&d->rcItem);
            say(" data ");
            say_hex((unsigned long)d->itemData);
        }
        return TRUE;
    case WM_COMMAND:
        if (g_log) {
            line("  parent WM_COMMAND ");
            say_hex((unsigned long)w);
        }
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

static LRESULT CALLBACK panel_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NOTIFYFORMAT) {
        return NFR_UNICODE;
    }
    return DefWindowProcW(h, msg, w, l);
}

/* ---- Reading the control back ------------------------------------------------------------- */

static void show_geometry(void) {
    RECT r;
    GetWindowRect(g_bar, &r);
    MapWindowPoints(NULL, g_main, (POINT *)&r, 2);
    line("  window ");
    say_rect(&r);
    GetClientRect(g_bar, &r);
    say(" client ");
    say_rect(&r);
    say(" style ");
    say_hex((unsigned long)GetWindowLongW(g_bar, GWL_STYLE));
}

static void show_parts(void) {
    int edges[8];
    for (int i = 0; i < 8; ++i) {
        edges[i] = -7;
    }
    const int n = (int)bar(SB_GETPARTS, 8, (LPARAM)edges);
    line("  parts ");
    say_int(n);
    say(":");
    for (int i = 0; i < n && i < 8; ++i) {
        say(" ");
        say_int(edges[i]);
    }
    for (int i = 0; i < n && i < 8; ++i) {
        RECT r = {-7, -7, -7, -7};
        const LRESULT ok = bar(SB_GETRECT, (WPARAM)i, (LPARAM)&r);
        line("    rect ");
        say_int(i);
        say(" -> ");
        say_int((long)ok);
        say(" ");
        say_rect(&r);
        WCHAR text[64];
        const LRESULT got = bar(SB_GETTEXTW, (WPARAM)i, (LPARAM)text);
        const LRESULT length = bar(SB_GETTEXTLENGTHW, (WPARAM)i, 0);
        say(" text ");
        say_hex((unsigned long)got);
        say(" length ");
        say_hex((unsigned long)length);
        if ((HIWORD(got) & SBT_OWNERDRAW) == 0) {
            say(" ");
            say_text(text, LOWORD(got));
        }
    }
}

static void show_borders(void) {
    int b[3] = {-7, -7, -7};
    const LRESULT ok = bar(SB_GETBORDERS, 0, (LPARAM)b);
    line("  borders -> ");
    say_int((long)ok);
    say(" ");
    say_int(b[0]);
    say(",");
    say_int(b[1]);
    say(",");
    say_int(b[2]);
}

/* The control's client area, row by row: each run of one colour. */
static void show_pixels(const char *label) {
    RECT r;
    GetClientRect(g_bar, &r);
    UpdateWindow(g_bar);
    HDC dc = GetDC(g_bar);
    line("  pixels ");
    say(label);
    say(" ");
    say_int(r.right);
    say("x");
    say_int(r.bottom);
    for (int y = 0; y < r.bottom; ++y) {
        line("    ");
        say_int(y);
        say(":");
        int x = 0;
        while (x < r.right) {
            const COLORREF c = GetPixel(dc, x, y);
            int n = 1;
            while (x + n < r.right && GetPixel(dc, x + n, y) == c) {
                ++n;
            }
            say(" ");
            say_hex(c & 0xffffffu);
            say("*");
            say_int(n);
            x += n;
        }
    }
    ReleaseDC(g_bar, dc);
}

/* A call's answer, written after what the call made the parent write. */
static void say_answer(const char *what, LRESULT r) {
    line("  ");
    say(what);
    say(" -> ");
    say_int((long)r);
}

static void set_text(int part, WORD type, const WCHAR *text) {
    const LRESULT r = bar(SB_SETTEXTW, (WPARAM)(part | type), (LPARAM)text);
    line("  SB_SETTEXTW ");
    say_int(part);
    say(" type ");
    say_hex(type);
    say(" -> ");
    say_int((long)r);
}

static void set_parts(int n, const int *edges) {
    const LRESULT r = bar(SB_SETPARTS, (WPARAM)n, (LPARAM)edges);
    line("  SB_SETPARTS ");
    say_int(n);
    say(" -> ");
    say_int((long)r);
}

static void make_bar(DWORD style, int x, int y, int w, int h) {
    g_bar = CreateWindowExW(0, STATUSCLASSNAMEW, W(""), WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_main,
                            (HMENU)ID_STATUS, g_instance, NULL);
    line("  made ");
    say(g_bar != NULL ? "yes" : "no");
    say(" style ");
    say_hex(style);
    pump();
}

/* ---- The sections ------------------------------------------------------------------------- */

static void metrics(void) {
    line("metrics");
    NONCLIENTMETRICSW m;
    unsigned char *b = (unsigned char *)&m;
    for (unsigned i = 0; i < sizeof m; ++i) {
        b[i] = 0x5a;
    }
    m.cbSize = sizeof m;
    const BOOL ok = SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0);
    line("  SPI_GETNONCLIENTMETRICS -> ");
    say_int(ok);
    say(" size ");
    say_int((long)m.cbSize);
    line("  border ");
    say_int(m.iBorderWidth);
    say(" scroll ");
    say_int(m.iScrollWidth);
    say(",");
    say_int(m.iScrollHeight);
    say(" caption ");
    say_int(m.iCaptionWidth);
    say(",");
    say_int(m.iCaptionHeight);
    say(" small caption ");
    say_int(m.iSmCaptionWidth);
    say(",");
    say_int(m.iSmCaptionHeight);
    say(" menu ");
    say_int(m.iMenuWidth);
    say(",");
    say_int(m.iMenuHeight);
    line("  caption font ");
    say_font(&m.lfCaptionFont);
    line("  small caption font ");
    say_font(&m.lfSmCaptionFont);
    line("  menu font ");
    say_font(&m.lfMenuFont);
    line("  status font ");
    say_font(&m.lfStatusFont);
    line("  message font ");
    say_font(&m.lfMessageFont);
    m.cbSize = sizeof m - 4;
    line("  SPI_GETNONCLIENTMETRICS short -> ");
    say_int(SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof m - 4, &m, 0));
}

static void aligned(void) {
    line("aligned");
    make_bar(SBARS_SIZEGRIP, 0, 0, 0, 0);
    show_geometry();
    show_borders();
    show_parts();
    line("  WM_GETFONT ");
    say(bar(WM_GETFONT, 0, 0) != 0 ? "font" : "null");
    line("  SB_ISSIMPLE ");
    say_int((long)bar(SB_ISSIMPLE, 0, 0));
    show_pixels("empty");

    static const int k_three[3] = {100, 200, -1};
    set_parts(3, k_three);
    show_parts();
    show_pixels("three parts");
    set_text(0, 0, W("plain"));
    set_text(1, SBT_NOBORDERS, W("no borders"));
    set_text(2, SBT_POPOUT, W("popout"));
    show_parts();
    set_text(1, SBT_NOBORDERS, W(""));
    set_text(2, SBT_POPOUT, W(""));
    set_text(0, 0, W(""));
    show_pixels("kinds");
    InvalidateRect(g_bar, NULL, TRUE);
    show_pixels("kinds repainted");
    set_text(0, 0, W("left\tcenter\tright"));
    set_text(1, SBT_NOTABPARSING, W("a\tb"));
    set_text(2, SBT_OWNERDRAW, (const WCHAR *)0x12345678);
    show_parts();
    UpdateWindow(g_bar);
    InvalidateRect(g_bar, NULL, TRUE);
    UpdateWindow(g_bar);
    pump();
    set_text(5, 0, W("beyond"));
    set_text(255, 0, W("simple's"));

    line("  WM_SETTEXT -> ");
    say_int((long)bar(WM_SETTEXT, 0, (LPARAM)W("window text")));
    WCHAR text[64];
    line("  WM_GETTEXT -> ");
    const LRESULT n = bar(WM_GETTEXT, 64, (LPARAM)text);
    say_int((long)n);
    say(" ");
    say_text(text, (int)n);
    line("  WM_GETTEXTLENGTH -> ");
    say_int((long)bar(WM_GETTEXTLENGTH, 0, 0));
    show_parts();

    static const int k_many[6] = {50, 90, 130, 170, 210, 380};
    set_parts(6, k_many);
    show_parts();
    static const int k_one[1] = {-1};
    set_parts(1, k_one);
    show_parts();
    set_parts(0, k_one);
    show_parts();
    static const int k_wide[2] = {150, 1000};
    set_parts(2, k_wide);
    show_parts();
    set_parts(300, k_wide);

    line("simple");
    set_parts(3, k_three);
    say_answer("SB_SIMPLE 1", bar(SB_SIMPLE, TRUE, 0));
    line("  SB_ISSIMPLE ");
    say_int((long)bar(SB_ISSIMPLE, 0, 0));
    set_text(SB_SIMPLEID, 0, W("menu help"));
    set_text(0, 0, W("part zero"));
    {
        RECT r = {-7, -7, -7, -7};
        line("  SB_GETRECT 0 -> ");
        say_int((long)bar(SB_GETRECT, 0, (LPARAM)&r));
        say(" ");
        say_rect(&r);
        const LRESULT got = bar(SB_GETTEXTW, SB_SIMPLEID, (LPARAM)text);
        line("  SB_GETTEXTW simple -> ");
        say_hex((unsigned long)got);
        say(" ");
        say_text(text, LOWORD(got));
    }
    line("  WM_GETTEXTLENGTH -> ");
    say_int((long)bar(WM_GETTEXTLENGTH, 0, 0));
    set_text(SB_SIMPLEID, 0, W(""));
    show_pixels("simple");
    say_answer("SB_SIMPLE 1 again", bar(SB_SIMPLE, TRUE, 0));
    say_answer("SB_SIMPLE 0", bar(SB_SIMPLE, FALSE, 0));
    show_parts();

    line("height");
    line("  SB_SETMINHEIGHT 40 -> ");
    say_int((long)bar(SB_SETMINHEIGHT, 40, 0));
    show_geometry();
    bar(WM_SIZE, 0, 0);
    show_geometry();
    bar(SB_SETMINHEIGHT, 0, 0);
    bar(WM_SIZE, 0, 0);
    show_geometry();
    LOGFONTW lf = {0};
    lf.lfHeight = -20;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = ANSI_CHARSET;
    const WCHAR *face = W("Liberation Sans");
    for (int i = 0; face[i] != 0; ++i) {
        lf.lfFaceName[i] = face[i];
    }
    HFONT big = CreateFontIndirectW(&lf);
    bar(WM_SETFONT, (WPARAM)big, FALSE);
    line("  WM_GETFONT ");
    say(bar(WM_GETFONT, 0, 0) == (LRESULT)big ? "the one set" : "other");
    show_geometry();
    bar(WM_SIZE, 0, 0);
    show_geometry();
    show_borders();
    show_parts();
    bar(WM_SETFONT, 0, FALSE);
    bar(WM_SIZE, 0, 0);
    show_geometry();
    DeleteObject(big);

    line("hit");
    RECT client;
    GetClientRect(g_bar, &client);
    const int ys[2] = {client.bottom - 2, 3};
    const int xs[4] = {client.right - 2, client.right - 10, client.right - 20, 50};
    for (int j = 0; j < 2; ++j) {
        for (int i = 0; i < 4; ++i) {
            POINT p = {xs[i], ys[j]};
            ClientToScreen(g_bar, &p);
            line("  WM_NCHITTEST ");
            say_int(xs[i]);
            say(",");
            say_int(ys[j]);
            say(" -> ");
            say_int((long)bar(WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)));
        }
    }

    line("  sweep at the bottom:");
    for (int dx = 1; dx <= 20; ++dx) {
        POINT p = {client.right - dx, client.bottom - 1};
        ClientToScreen(g_bar, &p);
        say(" ");
        say_int((long)bar(WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)));
    }

    line("mouse");
    set_parts(3, k_three);
    static const int k_short[3] = {100, 200, 300};
    set_parts(3, k_short);
    const int px[4] = {20, 150, 250, 350};
    for (int i = 0; i < 4; ++i) {
        const LPARAM at = MAKELPARAM(px[i], 5);
        PostMessageW(g_bar, WM_LBUTTONDOWN, MK_LBUTTON, at);
        PostMessageW(g_bar, WM_LBUTTONUP, 0, at);
        PostMessageW(g_bar, WM_LBUTTONDBLCLK, MK_LBUTTON, at);
        PostMessageW(g_bar, WM_LBUTTONUP, 0, at);
        PostMessageW(g_bar, WM_RBUTTONDOWN, MK_RBUTTON, at);
        PostMessageW(g_bar, WM_RBUTTONUP, 0, at);
        PostMessageW(g_bar, WM_RBUTTONDBLCLK, MK_RBUTTON, at);
        PostMessageW(g_bar, WM_RBUTTONUP, 0, at);
        pump();
    }
    bar(SB_SIMPLE, TRUE, 0);
    pump();
    PostMessageW(g_bar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(150, 5));
    PostMessageW(g_bar, WM_LBUTTONUP, 0, MAKELPARAM(150, 5));
    pump();
    bar(SB_SIMPLE, FALSE, 0);
    pump();
    DestroyWindow(g_bar);
    pump();
}

/* As MFC's CStatusBar makes and places it: no alignment of its own. */
static void placed(void) {
    line("placed");
    make_bar(SBARS_SIZEGRIP | CCS_NOPARENTALIGN | CCS_NOMOVEY | CCS_NODIVIDER | CCS_NORESIZE, 0, 0, 0, 0);
    show_geometry();
    MoveWindow(g_bar, 0, 270, 400, 30, TRUE);
    pump();
    show_geometry();
    bar(WM_SIZE, 0, 0);
    show_geometry();
    show_borders();
    static const int k_mfc[4] = {250, 300, 350, 380};
    set_parts(4, k_mfc);
    show_parts();
    show_pixels("placed");
    DestroyWindow(g_bar);
    pump();

    line("no grip");
    make_bar(0, 0, 0, 0, 0);
    show_geometry();
    static const int k_two[2] = {200, -1};
    set_parts(2, k_two);
    show_parts();
    show_pixels("no grip");
    {
        POINT p = {398, 18};
        ClientToScreen(g_bar, &p);
        say_answer("WM_NCHITTEST 398,18", bar(WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)));
    }
    DestroyWindow(g_bar);
    pump();

    /* A parent the program resizes: a child window, since a top-level
     * window's size is the window manager's on SavanXP. It cannot be
     * resized by the user, so the bar has no grip. */
    line("parent");
    HWND panel = CreateWindowExW(0, W("StatusBarPanel"), W(""), WS_CHILD | WS_VISIBLE, 10, 10, 300, 200, g_main,
                                 NULL, g_instance, NULL);
    g_bar = CreateWindowExW(0, STATUSCLASSNAMEW, W(""), WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP, 0, 0, 0, 0, panel,
                            (HMENU)ID_STATUS, g_instance, NULL);
    pump();
    show_geometry();
    MoveWindow(panel, 10, 10, 350, 250, TRUE);
    pump();
    show_geometry();
    bar(WM_SIZE, 0, 0);
    show_geometry();
    static const int k_panel[2] = {100, -1};
    set_parts(2, k_panel);
    show_parts();
    {
        POINT p = {345, 18};
        ClientToScreen(g_bar, &p);
        say_answer("WM_NCHITTEST 345,18", bar(WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)));
    }
    show_pixels("panel");
    DestroyWindow(panel);
    pump();

    line("top");
    make_bar(CCS_TOP, 0, 0, 0, 0);
    show_geometry();
    show_pixels("top");
    DestroyWindow(g_bar);
    pump();
}

/* ---- Where text goes ------------------------------------------------------------------------ */

/* The box of what is not the face colour inside x0..x1, y0..y1. */
static void say_ink(HDC dc, int x0, int y0, int x1, int y1) {
    int left = 10000, top = 10000, right = -1, bottom = -1;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            if ((GetPixel(dc, x, y) & 0xffffffu) != (GetSysColor(COLOR_BTNFACE) & 0xffffffu)) {
                left = x < left ? x : left;
                right = x > right ? x : right;
                top = y < top ? y : top;
                bottom = y > bottom ? y : bottom;
            }
        }
    }
    say(" ink ");
    if (right < 0) {
        say("none");
        return;
    }
    say_int(left);
    say(",");
    say_int(top);
    say(",");
    say_int(right + 1);
    say(",");
    say_int(bottom + 1);
}

static void ink_case(const char *label, WORD type, const WCHAR *t0, const WCHAR *t1) {
    set_text(0, type, t0);
    set_text(1, type, t1);
    InvalidateRect(g_bar, NULL, TRUE);
    UpdateWindow(g_bar);
    HDC dc = GetDC(g_bar);
    RECT c;
    GetClientRect(g_bar, &c);
    line("  ");
    say(label);
    say(" part 0");
    say_ink(dc, 1, 3, 199, c.bottom - 1);
    say(" part 1");
    say_ink(dc, 203, 3, c.right - 16, c.bottom - 1);
    ReleaseDC(g_bar, dc);
}

/* Liberation Sans, whose widths are Windows XP's here: where each kind of
 * text is drawn, as boxes of ink. */
static void ink(void) {
    line("ink");
    make_bar(SBARS_SIZEGRIP, 0, 0, 0, 0);
    static const int k_two[2] = {200, -1};
    set_parts(2, k_two);
    for (int size = 0; size < 2; ++size) {
        LOGFONTW lf = {0};
        lf.lfHeight = size == 0 ? -11 : -20;
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = ANSI_CHARSET;
        const WCHAR *face = W("Liberation Sans");
        for (int i = 0; face[i] != 0; ++i) {
            lf.lfFaceName[i] = face[i];
        }
        HFONT font = CreateFontIndirectW(&lf);
        bar(WM_SETFONT, (WPARAM)font, FALSE);
        show_geometry();
        ink_case("left", 0, W("Hi"), W("Hi"));
        ink_case("I", 0, W("I"), W("I"));
        ink_case("center", 0, W("\tI"), W("\tI"));
        ink_case("right", 0, W("\t\tI"), W("\t\tI"));
        ink_case("three", 0, W("I\tI\tI"), W("I\tI\tI"));
        ink_case("noborders", SBT_NOBORDERS, W("I"), W("\t\tI"));
        ink_case("popout", SBT_POPOUT, W("I"), W("\t\tI"));
        ink_case("notabs", SBT_NOTABPARSING, W("I\tI"), W("\tI"));
        bar(SB_SIMPLE, TRUE, 0);
        set_text(SB_SIMPLEID, 0, W("I"));
        UpdateWindow(g_bar);
        HDC dc = GetDC(g_bar);
        line("  simple");
        say_ink(dc, 1, 3, 380, 19);
        ReleaseDC(g_bar, dc);
        bar(SB_SIMPLE, FALSE, 0);
        bar(WM_SETFONT, 0, FALSE);
        DeleteObject(font);
    }
    DestroyWindow(g_bar);
    pump();
}

static int has_argument(const char *word) {
    const WCHAR *c = GetCommandLineW();
    for (int i = 0; c[i] != 0; ++i) {
        if (c[i] != ' ') {
            continue;
        }
        int k = 0;
        while (word[k] != 0 && c[i + 1 + k] == (WCHAR)word[k]) {
            ++k;
        }
        if (word[k] == 0 && (c[i + 1 + k] == 0 || c[i + 1 + k] == ' ')) {
            return 1;
        }
    }
    return 0;
}

/* ---- Setting up ---------------------------------------------------------------------------- */

static void add_liberation(void) {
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
}

static void make_main(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = g_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = W("StatusBarFixture");
    RegisterClassW(&wc);
    wc.lpfnWndProc = panel_proc;
    wc.lpszClassName = W("StatusBarPanel");
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassW(&wc);
    RECT frame = {0, 0, CLIENT_WIDTH, CLIENT_HEIGHT};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    g_main = CreateWindowExW(0, W("StatusBarFixture"), W("statusbar"), WS_OVERLAPPEDWINDOW, 40, 40,
                             frame.right - frame.left, frame.bottom - frame.top, NULL, NULL, g_instance, NULL);
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    add_liberation();
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_BAR_CLASSES};
    say("statusbar.exe: InitCommonControlsEx ");
    say_int(InitCommonControlsEx(&icc));
    make_main();
    ShowWindow(g_main, SW_SHOWNORMAL);
    UpdateWindow(g_main);
    pump();
    g_log = 1;

    if (has_argument("ink")) {
        ink();
    } else {
        metrics();
        aligned();
        placed();
    }

    g_log = 0;
    line("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
