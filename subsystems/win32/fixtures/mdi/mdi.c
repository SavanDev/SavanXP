/*
 * mdi.exe -- The WF3 fixture (WIN32_WINFILE_ROADMAP.md, WF3):
 *   - gdi32!GetLayout and user32 helpers (CharLowerW, CharUpperBuffW,
 *     GetDoubleClickTime, wvsprintfW, InternalGetWindowText, SetCursor,
 *     DestroyIcon, DrawFrameControl)
 *   - Owner-drawn LBS_EXTENDEDSEL | LBS_MULTICOLUMN ListBox
 *   - comctl32 CreateToolbarEx, CreateStatusWindowW, MenuHelp (#2), and
 *     GetEffectiveClientRect (#4)
 *   - MDI frame, MDICLIENT, three children, Window menu list/checkmarks,
 *     WM_MDIACTIVATE / WM_MDINEXT / WM_MDIMAXIMIZE / WM_MDIRESTORE /
 *     WM_MDITILE / WM_MDICASCADE / WM_MDIDESTROY, and TranslateMDISysAccel.
 */
#include <stdarg.h>
#include <windows.h>
#include <commctrl.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

DECLSPEC_IMPORT HMODULE WINAPI GetModuleHandleW(LPCWSTR name);
DECLSPEC_IMPORT BOOL WINAPI InitCommonControlsEx(const INITCOMMONCONTROLSEX *icc);
DECLSPEC_IMPORT int __cdecl wsprintfW(LPWSTR lpOut, LPCWSTR lpFmt, ...);

#define ID_TOOLBAR 300
#define ID_STATUS 301
#define ID_MDICLIENT 302
#define ID_FIRST_CHILD 500
#define ID_LISTBOX 310

static HINSTANCE g_instance;
static HWND g_frame;
static HWND g_client;
static HWND g_toolbar;
static HWND g_status;
static WNDPROC g_status_orig;
static HMENU g_main_menu;
static HMENU g_win_menu;
static int g_log;
static int g_child_id;

void *memcpy(void *to, const void *from, unsigned int n) {
    unsigned char *t = to;
    const unsigned char *f = from;
    for (unsigned int i = 0; i < n; ++i) {
        t[i] = f[i];
    }
    return to;
}

static void say_rect(const RECT *r) {
    say_int(r->left);
    say(",");
    say_int(r->top);
    say(" ");
    say_int(r->right - r->left);
    say("x");
    say_int(r->bottom - r->top);
}

static void dump_win_menu(void) {
    const int count = GetMenuItemCount(g_win_menu);
    say("  winmenu count=");
    say_int(count);
    for (int i = 0; i < count; ++i) {
        WCHAR text[128];
        text[0] = 0;
        GetMenuStringW(g_win_menu, (UINT)i, text, 128, MF_BYPOSITION);
        const UINT st = GetMenuState(g_win_menu, (UINT)i, MF_BYPOSITION);
        const UINT id = GetMenuItemID(g_win_menu, i);
        say(" [");
        say_int(i);
        say(" id=");
        say_int((int)id);
        if ((st & MF_SEPARATOR) != 0) {
            say(" SEP");
        } else {
            say(" ");
            say_w(text);
            if ((st & MF_CHECKED) != 0) {
                say("*");
            }
        }
        say("]");
    }
    say("\n");
}

static void say_title(const char *tag, HWND h) {
    WCHAR buf[128];
    buf[0] = 0;
    InternalGetWindowText(h, buf, 128);
    say(tag);
    say(" title=");
    say_w(buf);
    say("\n");
}

static void say_child_win_rect(const char *name, HWND h) {
    RECT r;
    GetWindowRect(h, &r);
    MapWindowPoints(NULL, g_client, (POINT *)&r, 2);
    say("  ");
    say(name);
    say(" win=");
    say_rect(&r);
    say("\n");
}

static int format_v(LPWSTR out, LPCWSTR fmt, ...) {
    va_list args;
    va_start(args, fmt);
    const int n = wvsprintfW(out, fmt, args);
    va_end(args);
    return n;
}

static LRESULT WINAPI status_sub_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == SB_SIMPLE) {
        say("  sb SB_SIMPLE w=");
        say_int((int)w);
        say("\n");
    } else if (msg == SB_SETTEXTW) {
        say("  sb SB_SETTEXTW w=");
        say_hex((unsigned long)w);
        say(" ");
        if (l != 0) {
            say_w((const WCHAR *)l);
        } else {
            say("null");
        }
        say("\n");
    }
    return CallWindowProcW(g_status_orig, h, msg, w, l);
}

static const char *child_label(HWND h) {
    if (h == NULL) {
        return "none";
    }
    const LONG id = GetWindowLongW(h, 0);
    if (id == 1) return "Alpha";
    if (id == 2) return "Beta";
    if (id == 3) return "Gamma";
    return "other";
}

static void say_active(const char *tag) {
    BOOL max = FALSE;
    HWND a = (HWND)SendMessageW(g_client, WM_MDIGETACTIVE, 0, (LPARAM)&max);
    say(tag);
    say(" active=");
    say(child_label(a));
    say(" max=");
    say_int(max ? 1 : 0);
    say("\n");
}

static void test_helpers(void) {
    HDC dc = GetDC(NULL);
    say("GetLayout=");
    say_int((int)GetLayout(dc));
    say(" bad=");
    say_int(GetLayout(NULL) == GDI_ERROR ? -1 : 0);
    say("\n");

    WCHAR ch = (WCHAR)(ULONG_PTR)CharLowerW((LPWSTR)(ULONG_PTR)'Q');
    WCHAR str[] = L"AbC\x00c9Z";
    CharLowerW(str);
    say("CharLowerW=");
    char cbuf[2] = {(char)ch, 0};
    say(cbuf);
    say(" ");
    say_w(str);
    say(" ");
    say_int(str[3] == 0x00e9 ? 1 : 0);
    DWORD up = CharUpperBuffW(str, 5);
    say(" CharUpperBuffW=");
    say_int((int)up);
    say(" ");
    say_w(str);
    say(" ");
    say_int(str[3] == 0x00c9 ? 1 : 0);
    say("\n");

    UINT dct = GetDoubleClickTime();
    say("GetDoubleClickTime=");
    say_int(dct > 0 ? 1 : 0);
    say("\n");

    WCHAR fmt[64];
    int n = wsprintfW(fmt, W("%s=%d:%02x"), W("wf3"), 42, 0x0a);
    say("wsprintfW=");
    say_int(n);
    say(" ");
    say_w(fmt);
    say("\n");

    WCHAR fmtv[64];
    int nv = format_v(fmtv, W("%s:%d:%X"), W("va"), 7, 0x2b);
    say("wvsprintfW=");
    say_int(nv);
    say(" ");
    say_w(fmtv);
    say("\n");

    HCURSOR c1 = LoadCursorW(NULL, IDC_ARROW);
    HCURSOR old = SetCursor(c1);
    HCURSOR old2 = SetCursor(old);
    say("SetCursor=");
    say_int(old2 == c1 ? 1 : 0);
    say("\n");

    HICON ic = LoadIconW(NULL, IDI_APPLICATION);
    say("DestroyIcon=");
    say_int(DestroyIcon(ic) ? 1 : 0);
    say(" bad=");
    say_int(DestroyIcon((HICON)0x1234) ? 1 : 0);
    say("\n");

    HDC mdc = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, 32, 32);
    HGDIOBJ ob = SelectObject(mdc, bmp);
    RECT fr = {0, 0, 16, 16};
    BOOL df1 = DrawFrameControl(mdc, &fr, DFC_CAPTION, DFCS_CAPTIONCLOSE);
    BOOL df2 = DrawFrameControl(mdc, &fr, DFC_SCROLL, DFCS_SCROLLDOWN);
    BOOL df3 = DrawFrameControl(mdc, &fr, DFC_BUTTON, DFCS_BUTTONCHECK | DFCS_CHECKED);
    BOOL df4 = DrawFrameControl(mdc, &fr, DFC_MENU, DFCS_MENUCHECK);
    SelectObject(mdc, ob);
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(NULL, dc);
    say("DrawFrameControl=");
    say_int(df1 ? 1 : 0);
    say_int(df2 ? 1 : 0);
    say_int(df3 ? 1 : 0);
    say_int(df4 ? 1 : 0);
    say("\n");
}

static LRESULT WINAPI child_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_CREATE: {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)l;
        const MDICREATESTRUCTW *mcs = (const MDICREATESTRUCTW *)cs->lpCreateParams;
        SetWindowLongW(h, 0, (LONG)mcs->lParam);
        return 0;
    }
    case WM_MDIACTIVATE:
        if (g_log) {
            say("  WM_MDIACTIVATE self=");
            say(child_label(h));
            say(" deact=");
            say(child_label((HWND)w));
            say(" act=");
            say(child_label((HWND)l));
            say("\n");
        }
        return 0;
    case WM_SIZE:
        if (g_log) {
            say("  WM_SIZE ");
            say(child_label(h));
            say(" kind=");
            say_int((int)w);
            if (w == SIZE_MAXIMIZED) {
                RECT mc;
                GetClientRect(g_client, &mc);
                say(" eq_client=");
                say_int((LOWORD(l) == (mc.right - mc.left) && HIWORD(l) == (mc.bottom - mc.top)) ? 1 : 0);
            }
            say("\n");
        }
        break;
    default:
        break;
    }
    return DefMDIChildProcW(h, msg, w, l);
}

static LRESULT WINAPI frame_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_MEASUREITEM: {
        MEASUREITEMSTRUCT *mi = (MEASUREITEMSTRUCT *)l;
        if (mi->CtlID == ID_LISTBOX) {
            mi->itemHeight = 16;
            return TRUE;
        }
        break;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefFrameProcW(h, g_client, msg, w, l);
}

static HWND make_child(const WCHAR *title, int x, int y, int cx, int cy) {
    MDICREATESTRUCTW mcs;
    mcs.szClass = W("MdiChild");
    mcs.szTitle = title;
    mcs.hOwner = g_instance;
    mcs.x = x;
    mcs.y = y;
    mcs.cx = cx;
    mcs.cy = cy;
    mcs.style = 0;
    mcs.lParam = ++g_child_id;
    return (HWND)SendMessageW(g_client, WM_MDICREATE, 0, (LPARAM)&mcs);
}

static void test_listbox(void) {
    HWND lb = CreateWindowExW(0, W("ListBox"), NULL,
                              WS_CHILD | LBS_OWNERDRAWFIXED | LBS_EXTENDEDSEL | LBS_MULTICOLUMN |
                                  LBS_HASSTRINGS | WS_HSCROLL,
                              0, 0, 200, 56, g_frame, (HMENU)ID_LISTBOX, g_instance, NULL);
    SendMessageW(lb, LB_SETCOLUMNWIDTH, 80, 0);
    SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)W("one"));
    SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)W("two"));
    SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)W("three"));
    SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)W("four"));
    SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)W("five"));
    SendMessageW(lb, LB_SETSEL, TRUE, 1);
    SendMessageW(lb, LB_SETSEL, TRUE, 3);
    int sel[4] = {-1, -1, -1, -1};
    const int count = (int)SendMessageW(lb, LB_GETSELCOUNT, 0, 0);
    const int got = (int)SendMessageW(lb, LB_GETSELITEMS, 4, (LPARAM)sel);
    RECT r0 = {0}, r3 = {0};
    SendMessageW(lb, LB_GETITEMRECT, 0, (LPARAM)&r0);
    SendMessageW(lb, LB_GETITEMRECT, 3, (LPARAM)&r3);
    say("listbox count=");
    say_int((int)SendMessageW(lb, LB_GETCOUNT, 0, 0));
    say(" sel=");
    say_int(count);
    say(" got=");
    say_int(got);
    say(" [");
    say_int(sel[0]);
    say(",");
    say_int(sel[1]);
    say("] r0=");
    say_rect(&r0);
    say(" r3=");
    say_rect(&r3);
    say("\n");
    DestroyWindow(lb);
}

static void test_bars(void) {
    TBBUTTON buttons[4];
    unsigned char *b = (unsigned char *)buttons;
    for (unsigned i = 0; i < sizeof buttons; ++i) {
        b[i] = 0;
    }
    buttons[0].iBitmap = 0;
    buttons[0].idCommand = 100;
    buttons[0].fsState = TBSTATE_ENABLED;
    buttons[0].fsStyle = TBSTYLE_BUTTON;
    buttons[1].fsStyle = TBSTYLE_SEP;
    buttons[2].iBitmap = 1;
    buttons[2].idCommand = 101;
    buttons[2].fsState = TBSTATE_ENABLED;
    buttons[2].fsStyle = TBSTYLE_BUTTON;
    buttons[3].iBitmap = 2;
    buttons[3].idCommand = 200;
    buttons[3].fsState = TBSTATE_ENABLED;
    buttons[3].fsStyle = TBSTYLE_BUTTON;

    g_toolbar = CreateToolbarEx(g_frame, WS_CHILD | WS_VISIBLE | CCS_TOP, ID_TOOLBAR, 0, NULL, 0, buttons, 4,
                                24, 22, 16, 15, sizeof(TBBUTTON));
    g_status = CreateStatusWindowW(WS_CHILD | WS_VISIBLE | CCS_BOTTOM, W("Ready"), g_frame, ID_STATUS);
    g_status_orig = (WNDPROC)SetWindowLongW(g_status, GWL_WNDPROC, (LONG)status_sub_proc);
    say("toolbar=");
    say_int(g_toolbar != NULL ? 1 : 0);
    say(" buttons=");
    say_int((int)SendMessageW(g_toolbar, TB_BUTTONCOUNT, 0, 0));
    say(" status=");
    say_int(g_status != NULL ? 1 : 0);
    say("\n");

    RECT tb_r, sb_r, eff, cli;
    GetClientRect(g_frame, &cli);
    GetWindowRect(g_toolbar, &tb_r);
    GetWindowRect(g_status, &sb_r);
    INT info[8] = {1, 0, 1, ID_STATUS, 1, ID_TOOLBAR, 0, 0};
    GetEffectiveClientRect(g_frame, &eff, info);
    say("bars_hidden cli=");
    say_int(cli.right - cli.left);
    say("x");
    say_int(cli.bottom - cli.top);
    say(" eff_dx=");
    say_int((eff.right - eff.left) - (cli.right - cli.left));
    say(" eff_top_eq_tbh=");
    say_int(eff.top == (tb_r.bottom - tb_r.top) ? 1 : 0);
    say(" eff_bot_eq_cli_m_sbh=");
    say_int(eff.bottom == (cli.bottom - (sb_r.bottom - sb_r.top)) ? 1 : 0);
    say("\n");

    ShowWindow(g_frame, SW_SHOW);
    GetClientRect(g_frame, &cli);
    GetWindowRect(g_toolbar, &tb_r);
    GetWindowRect(g_status, &sb_r);
    GetEffectiveClientRect(g_frame, &eff, info);
    say("bars_shown cli=");
    say_int(cli.right - cli.left);
    say("x");
    say_int(cli.bottom - cli.top);
    say(" eff_dx=");
    say_int((eff.right - eff.left) - (cli.right - cli.left));
    say(" eff_top_eq_tbh=");
    say_int(eff.top == (tb_r.bottom - tb_r.top) ? 1 : 0);
    say(" eff_bot_eq_cli_m_sbh=");
    say_int(eff.bottom == (cli.bottom - (sb_r.bottom - sb_r.top)) ? 1 : 0);
    say("\n");

    UINT ids[6] = {2000, 1000, 0, 0, 0, 0};
    say("menuhelp popup\n");
    MenuHelp(WM_MENUSELECT, MAKEWPARAM(0, MF_POPUP), (LPARAM)g_main_menu, g_main_menu, g_instance, g_status, ids);
    say("  simple=");
    say_int((int)SendMessageW(g_status, SB_ISSIMPLE, 0, 0));
    say("\n");

    say("menuhelp item\n");
    MenuHelp(WM_MENUSELECT, MAKEWPARAM(100, 0), (LPARAM)GetSubMenu(g_main_menu, 0), g_main_menu, g_instance,
             g_status, ids);
    say("  simple=");
    say_int((int)SendMessageW(g_status, SB_ISSIMPLE, 0, 0));
    say("\n");

    say("menuhelp sep\n");
    MenuHelp(WM_MENUSELECT, MAKEWPARAM(0, MF_SEPARATOR), (LPARAM)GetSubMenu(g_main_menu, 0), g_main_menu,
             g_instance, g_status, ids);
    say("  simple=");
    say_int((int)SendMessageW(g_status, SB_ISSIMPLE, 0, 0));
    say("\n");

    say("menuhelp close\n");
    MenuHelp(WM_MENUSELECT, MAKEWPARAM(0, 0xffff), 0, g_main_menu, g_instance, g_status, ids);
    say("  simple=");
    say_int((int)SendMessageW(g_status, SB_ISSIMPLE, 0, 0));
    say("\n");
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);

    test_helpers();

    WNDCLASSW wc;
    unsigned char *p = (unsigned char *)&wc;
    for (unsigned i = 0; i < sizeof wc; ++i) {
        p[i] = 0;
    }
    wc.lpfnWndProc = frame_proc;
    wc.hInstance = g_instance;
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszMenuName = MAKEINTRESOURCEW(1);
    wc.lpszClassName = W("MdiFrame");
    RegisterClassW(&wc);

    wc.lpfnWndProc = child_proc;
    wc.cbWndExtra = 8;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszMenuName = NULL;
    wc.lpszClassName = W("MdiChild");
    RegisterClassW(&wc);

    RECT adj = {0, 0, 600, 400};
    AdjustWindowRectEx(&adj, WS_OVERLAPPEDWINDOW, TRUE, 0);
    g_frame = CreateWindowExW(0, W("MdiFrame"), W("MDI Frame"), WS_OVERLAPPEDWINDOW, 40, 40,
                              adj.right - adj.left, adj.bottom - adj.top, NULL, NULL, g_instance, NULL);
    g_main_menu = GetMenu(g_frame);
    g_win_menu = GetSubMenu(g_main_menu, 1);

    test_listbox();
    test_bars();

    CLIENTCREATESTRUCT ccs;
    ccs.hWindowMenu = g_win_menu;
    ccs.idFirstChild = ID_FIRST_CHILD;
    g_client = CreateWindowExW(WS_EX_CLIENTEDGE, W("MDICLIENT"), NULL,
                               WS_CHILD | WS_CLIPCHILDREN | WS_VISIBLE, 0, 0, 480, 300, g_frame,
                               (HMENU)ID_MDICLIENT, g_instance, &ccs);
    say("mdiclient=");
    say_int(g_client != NULL ? 1 : 0);
    say(" orig_menu_count=");
    say_int(GetMenuItemCount(g_main_menu));
    say("\n");

    g_log = 1;
    say("create children\n");
    HWND c1 = make_child(W("Alpha"), 0, 0, 200, 140);
    HWND c2 = make_child(W("Beta"), 20, 20, 200, 140);
    HWND c3 = make_child(W("Gamma"), 40, 40, 200, 140);
    say_active("after create");
    dump_win_menu();

    say("command switch to Alpha\n");
    SendMessageW(g_frame, WM_COMMAND, ID_FIRST_CHILD, 0);
    say_active("after cmd");
    dump_win_menu();

    say("mdinext\n");
    SendMessageW(g_client, WM_MDINEXT, 0, 0);
    say_active("after next");

    MSG km;
    km.hwnd = c1;
    km.message = WM_KEYDOWN;
    km.wParam = VK_TAB;
    km.lParam = 0;
    km.time = 0;
    km.pt.x = 0;
    km.pt.y = 0;
    say("TranslateMDISysAccel tab=");
    say_int(TranslateMDISysAccel(g_client, &km) ? 1 : 0);
    km.wParam = 'A';
    say(" a=");
    say_int(TranslateMDISysAccel(g_client, &km) ? 1 : 0);
    km.message = WM_CHAR;
    km.wParam = VK_F4;
    say(" char=");
    say_int(TranslateMDISysAccel(g_client, &km) ? 1 : 0);
    say("\n");

    say("maximize Beta\n");
    SendMessageW(g_client, WM_MDIMAXIMIZE, (WPARAM)c2, 0);
    say_active("after max");
    say_title("frame", g_frame);
    say("  bar_diff=");
    say_int(GetMenuItemCount(g_main_menu) - 2);
    RECT mc_c, b_c;
    GetClientRect(g_client, &mc_c);
    GetClientRect(c2, &b_c);
    say("  client_eq=");
    say_int((b_c.right - b_c.left) == (mc_c.right - mc_c.left) &&
                    (b_c.bottom - b_c.top) == (mc_c.bottom - mc_c.top)
                ? 1
                : 0);
    say("\n");

    say("rename maximized Beta\n");
    SetWindowTextW(c2, W("Beta 2"));
    say_title("frame", g_frame);

    say("switch to Gamma while maximized\n");
    SendMessageW(g_client, WM_MDIACTIVATE, (WPARAM)c3, 0);
    say_active("after max switch");
    say_title("frame", g_frame);

    say("restore Gamma\n");
    SendMessageW(g_client, WM_MDIRESTORE, (WPARAM)c3, 0);
    say_active("after restore");
    say_title("frame", g_frame);
    say("  bar_count_after_restore=");
    say_int(GetMenuItemCount(g_main_menu));
    say("\n");

    say("tile horizontal\n");
    SendMessageW(g_client, WM_MDITILE, MDITILE_HORIZONTAL, 0);
    say_child_win_rect("Alpha", c1);
    say_child_win_rect("Beta", c2);
    say_child_win_rect("Gamma", c3);

    say("tile vertical\n");
    SendMessageW(g_client, WM_MDITILE, MDITILE_VERTICAL, 0);
    say_child_win_rect("Alpha", c1);
    say_child_win_rect("Beta", c2);
    say_child_win_rect("Gamma", c3);

    say("cascade\n");
    SendMessageW(g_client, WM_MDICASCADE, 0, 0);
    RECT ra, rb, rg, mc;
    GetClientRect(g_client, &mc);
    GetWindowRect(c1, &ra);
    MapWindowPoints(NULL, g_client, (POINT *)&ra, 2);
    GetWindowRect(c2, &rb);
    MapWindowPoints(NULL, g_client, (POINT *)&rb, 2);
    GetWindowRect(c3, &rg);
    MapWindowPoints(NULL, g_client, (POINT *)&rg, 2);
    const int dx1 = rb.left - ra.left;
    const int dy1 = rb.top - ra.top;
    const int dx2 = rg.left - rb.left;
    const int dy2 = rg.top - rb.top;
    const int wa = ra.right - ra.left;
    const int ha = ra.bottom - ra.top;
    say("  origin0=");
    say_int((ra.left == 0 && ra.top == 0) ? 1 : 0);
    say(" pos_step=");
    say_int((dx1 > 0 && dy1 > 0) ? 1 : 0);
    say(" step_eq=");
    say_int((dx1 == dx2 && dy1 == dy2 && dx1 == dy1) ? 1 : 0);
    say(" size_eq=");
    say_int((wa == rb.right - rb.left && wa == rg.right - rg.left && ha == rb.bottom - rb.top &&
             ha == rg.bottom - rg.top)
                ? 1
                : 0);
    say(" fits=");
    say_int((rg.right <= mc.right && rg.bottom <= mc.bottom) ? 1 : 0);
    say("\n");

    say("destroy children\n");
    SendMessageW(g_client, WM_MDIDESTROY, (WPARAM)c3, 0);
    say_active("after destroy Gamma");
    dump_win_menu();
    SendMessageW(g_client, WM_MDIDESTROY, (WPARAM)c2, 0);
    SendMessageW(g_client, WM_MDIDESTROY, (WPARAM)c1, 0);
    say_active("after destroy all");
    dump_win_menu();

    g_log = 0;
    DestroyWindow(g_frame);
    ExitProcess(0);
}
