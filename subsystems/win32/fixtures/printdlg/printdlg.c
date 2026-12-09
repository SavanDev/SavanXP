/*
 * printdlg.exe -- The WP8e fixture of Print and Page Setup with no printer
 * installed (WIN32_WORDPAD_ROADMAP.md, WP8 and D3): PrintDlgW, PrintDlgExW
 * and PageSetupDlgW from comdlg32.dll, Microsoft's on a Windows XP that has
 * no printer and SSW's here, asked what MFC and WordPad ask of them.
 *
 * Each call runs with a timer that describes any window it opens (a message
 * box, a dialog), then answers it with No, else Cancel, else its first
 * button, so a question to install a printer is always declined. What the
 * call leaves in its struct is written after it. comctl32's up-down
 * control, which the dialog puts beside its number of copies, is driven on
 * its own first. Window handles are never written.
 */
#include <windows.h>
#include <commdlg.h>
#include <commctrl.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

DECLSPEC_IMPORT long WINAPI OleInitialize(void *reserved);
DECLSPEC_IMPORT void WINAPI OleUninitialize(void);

static HINSTANCE g_instance;
static HWND g_main;
static UINT_PTR g_timer;
static HWND g_seen;
static int g_tries;
static int g_log; /* the main window writes the up-down's messages */

void *memset(void *buffer, int value, unsigned int n) {
    volatile unsigned char *bytes = buffer;
    for (unsigned int i = 0; i < n; ++i) {
        bytes[i] = (unsigned char)value;
    }
    return buffer;
}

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

static void say_class(HWND h) {
    WCHAR name[64];
    name[0] = 0;
    GetClassNameW(h, name, 64);
    say_w(name);
}

static void say_text(HWND h) {
    WCHAR text[600];
    text[0] = 0;
    GetWindowTextW(h, text, 600);
    say(" ");
    say_w(text);
}

static void say_cd_error(void) {
    say(" error ");
    say_hex(CommDlgExtendedError());
}

/* ---- Templates ---------------------------------------------------------------------------- */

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
        if (ex) {
            say(" weight ");
            say_int(p[1]);
            say(" italic ");
            say_int(p[2] & 0xff);
            say(" charset ");
            say_int(p[2] >> 8);
        }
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

/* The General page's templates and the lower part's. */
static void resources(void) {
    nl("resource");
    HMODULE comdlg = GetModuleHandleW(W("comdlg32.dll"));
    static const int ids[] = {100, 101, 1549};
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; ++i) {
        const int id = ids[i];
        HRSRC r = FindResourceW(comdlg, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(5));
        if (r == NULL) {
            continue;
        }
        nl("  dialog ");
        say_int(id);
        say_template(LockResource(LoadResource(comdlg, r)));
    }
}

/* ---- The windows a call opens ---------------------------------------------------------------- */

/* A list view's items, by their text. */
static void say_list(HWND list, int depth) {
    const int count = (int)SendMessageW(list, 0x1004 /* LVM_GETITEMCOUNT */, 0, 0);
    say("\r\n");
    for (int i = 0; i < depth; ++i) {
        say("  ");
    }
    say("items ");
    say_int(count);
    for (int i = 0; i < count && i < 8; ++i) {
        WCHAR text[128];
        struct {
            UINT mask;
            int iItem;
            int iSubItem;
            UINT state;
            UINT stateMask;
            LPWSTR pszText;
            int cchTextMax;
            int iImage;
            LPARAM lParam;
            int iIndent;
        } item;
        memset(&item, 0, sizeof item);
        text[0] = 0;
        item.mask = 1; /* LVIF_TEXT */
        item.iItem = i;
        item.pszText = text;
        item.cchTextMax = 128;
        SendMessageW(list, 0x1073 /* LVM_GETITEMTEXTW */, (WPARAM)i, (LPARAM)&item);
        say(" ");
        say_w(text);
    }
}

static void say_tree(HWND parent, int depth) {
    for (HWND ch = GetWindow(parent, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
        RECT r;
        GetWindowRect(ch, &r);
        MapWindowPoints(NULL, parent, (POINT *)&r, 2);
        say("\r\n");
        for (int i = 0; i < depth; ++i) {
            say("  ");
        }
        say_class(ch);
        say(" ");
        say_int(GetDlgCtrlID(ch));
        say(" at ");
        say_int(r.left);
        say(",");
        say_int(r.top);
        say(" ");
        say_int(r.right - r.left);
        say("x");
        say_int(r.bottom - r.top);
        say(IsWindowVisible(ch) ? " visible" : " hidden");
        say(IsWindowEnabled(ch) ? " enabled" : " disabled");
        say(" style ");
        say_hex((unsigned long)GetWindowLongW(ch, GWL_STYLE));
        say(" ex ");
        say_hex((unsigned long)GetWindowLongW(ch, GWL_EXSTYLE));
        say_text(ch);
        WCHAR cls[32];
        cls[0] = 0;
        GetClassNameW(ch, cls, 32);
        if (cls[0] == 'S' && cls[1] == 'y' && cls[3] == 'L') {
            say_list(ch, depth + 1);
        } else if (depth < 9) {
            say_tree(ch, depth + 1);
        }
    }
}

/* A message box: user32's, so its children without their geometry. */
static void describe_box(HWND w) {
    nl("    message box");
    say_text(w);
    say(" owner main ");
    say_yes(GetWindow(w, GW_OWNER) == g_main);
    HWND owner = GetWindow(w, GW_OWNER);
    if (owner != NULL && owner != g_main) {
        say(" owner ");
        say_class(owner);
        say_text(owner);
        say(IsWindowVisible(owner) ? " visible" : " hidden");
    }
    for (HWND ch = GetWindow(w, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
        nl("      ");
        say_class(ch);
        say(" ");
        say_int(GetDlgCtrlID(ch));
        say(" style ");
        say_hex((unsigned long)GetWindowLongW(ch, GWL_STYLE));
        say_text(ch);
    }
    HWND f = GetFocus();
    nl("    focus ");
    say_int(f != NULL ? GetDlgCtrlID(f) : -1);
}

static void describe(HWND w) {
    if (GetDlgItem(w, 0xffff) != NULL && GetDlgItem(w, IDNO) != NULL) {
        describe_box(w);
        return;
    }
    RECT r;
    GetClientRect(w, &r);
    nl("    window ");
    say_class(w);
    say_text(w);
    say(" owner main ");
    say_yes(GetWindow(w, GW_OWNER) == g_main);
    HWND owner = GetWindow(w, GW_OWNER);
    if (owner != NULL && owner != g_main) {
        say(" owner ");
        say_class(owner);
        say_text(owner);
        say(IsWindowVisible(owner) ? " visible" : " hidden");
    }

    say(" client ");
    say_int(r.right);
    say("x");
    say_int(r.bottom);
    say(" style ");
    say_hex((unsigned long)GetWindowLongW(w, GWL_STYLE));
    say(" ex ");
    say_hex((unsigned long)GetWindowLongW(w, GWL_EXSTYLE));
    say_tree(w, 3);
    HWND f = GetFocus();
    nl("    focus ");
    if (f == NULL) {
        say("none");
    } else {
        say_class(f);
        say(" ");
        say_int(GetDlgCtrlID(f));
    }
}

/* The answer to a window: No, else Cancel, else its first button. */
static void answer(HWND w) {
    HWND b = GetDlgItem(w, IDNO);
    const char *name = "No";
    if (b == NULL) {
        b = GetDlgItem(w, IDCANCEL);
        name = "Cancel";
    }
    if (b == NULL) {
        for (HWND ch = GetWindow(w, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
            WCHAR cls[16];
            cls[0] = 0;
            GetClassNameW(ch, cls, 16);
            if (cls[0] == 'B' && cls[1] == 'u') {
                b = ch;
                name = "the first button";
                break;
            }
        }
    }
    nl("    answered ");
    if (b == NULL) {
        say("by WM_CLOSE");
        PostMessageW(w, WM_CLOSE, 0, 0);
        return;
    }
    say(name);
    SendMessageW(b, BM_CLICK, 0, 0);
}

static void CALLBACK window_timer(HWND h, UINT msg, UINT_PTR id, DWORD time) {
    (void)h;
    (void)msg;
    (void)id;
    (void)time;
    HWND w = GetActiveWindow();
    if (w == NULL || w == g_main) {
        return;
    }
    if (w == g_seen) {
        if (++g_tries > 20) {
            nl("    still open, closed");
            PostMessageW(w, WM_CLOSE, 0, 0);
            g_tries = 0;
        }
        return;
    }
    g_seen = w;
    g_tries = 0;
    describe(w);
    answer(w);
}

static void arm(void) {
    g_seen = NULL;
    g_tries = 0;
    g_timer = SetTimer(NULL, 0, 300, window_timer);
}

static void disarm(void) {
    KillTimer(NULL, g_timer);
    g_timer = 0;
    pump();
}

/* ---- Hooks ------------------------------------------------------------------------------------ */

static UINT_PTR CALLBACK hook(HWND h, UINT msg, WPARAM w, LPARAM l) {
    (void)h;
    (void)w;
    (void)l;
    if (msg == WM_INITDIALOG) {
        nl("    hook WM_INITDIALOG");
    }
    return 0;
}

/* ---- PrintDlgW -------------------------------------------------------------------------------- */

static void say_pd(const PRINTDLGW *pd) {
    nl("    devmode ");
    say_yes(pd->hDevMode != NULL);
    say(" devnames ");
    say_yes(pd->hDevNames != NULL);
    say(" dc ");
    say_yes(pd->hDC != NULL);
    say(" flags ");
    say_hex(pd->Flags);
    say(" pages ");
    say_int(pd->nFromPage);
    say("-");
    say_int(pd->nToPage);
    say(" of ");
    say_int(pd->nMinPage);
    say("-");
    say_int(pd->nMaxPage);
    say(" copies ");
    say_int(pd->nCopies);
}

static void print_case(const char *label, DWORD size, HWND owner, DWORD flags, int with_devmode, int give_hook) {
    PRINTDLGW pd;
    memset(&pd, 0, sizeof pd);
    pd.lStructSize = size;
    pd.hwndOwner = owner;
    pd.Flags = flags;
    pd.nFromPage = 2;
    pd.nToPage = 3;
    pd.nMinPage = 1;
    pd.nMaxPage = 9;
    pd.nCopies = 1;
    if (give_hook) {
        pd.lpfnPrintHook = hook;
        pd.lpfnSetupHook = hook;
    }
    if (with_devmode) {
        pd.hDevMode = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, 220);
    }
    nl("PrintDlgW ");
    say(label);
    arm();
    const BOOL ok = PrintDlgW(&pd);
    disarm();
    nl("    returned ");
    say_int(ok);
    say_cd_error();
    say_pd(&pd);
}

/* ---- PageSetupDlgW ---------------------------------------------------------------------------- */

static void say_rect(const RECT *r) {
    say_int(r->left);
    say(",");
    say_int(r->top);
    say(",");
    say_int(r->right);
    say(",");
    say_int(r->bottom);
}

static void page_case(const char *label, DWORD size, HWND owner, DWORD flags, int give_hook) {
    PAGESETUPDLGW ps;
    memset(&ps, 0, sizeof ps);
    ps.lStructSize = size;
    ps.hwndOwner = owner;
    ps.Flags = flags;
    ps.rtMargin.left = 1250;
    ps.rtMargin.top = 1000;
    ps.rtMargin.right = 1250;
    ps.rtMargin.bottom = 1000;
    if (give_hook) {
        ps.lpfnPageSetupHook = hook;
    }
    nl("PageSetupDlgW ");
    say(label);
    arm();
    const BOOL ok = PageSetupDlgW(&ps);
    disarm();
    nl("    returned ");
    say_int(ok);
    say_cd_error();
    nl("    devmode ");
    say_yes(ps.hDevMode != NULL);
    say(" devnames ");
    say_yes(ps.hDevNames != NULL);
    say(" flags ");
    say_hex(ps.Flags);
    say(" paper ");
    say_int(ps.ptPaperSize.x);
    say("x");
    say_int(ps.ptPaperSize.y);
    say(" min ");
    say_rect(&ps.rtMinMargin);
    say(" margins ");
    say_rect(&ps.rtMargin);
}

/* ---- PrintDlgExW ------------------------------------------------------------------------------ */

static void printex_case(const char *label, DWORD size, HWND owner, DWORD flags);

/* Variants of one valid call, to find what Windows XP refuses. */
static void printex_bare(const char *label, DWORD flags, DWORD ranges_max, DWORD copies, DWORD start) {
    PRINTPAGERANGE ranges[4];
    memset(ranges, 0, sizeof ranges);
    PRINTDLGEXW pd;
    memset(&pd, 0, sizeof pd);
    pd.lStructSize = sizeof pd;
    pd.hwndOwner = g_main;
    pd.Flags = flags;
    pd.nMaxPageRanges = ranges_max;
    pd.lpPageRanges = ranges_max != 0 ? ranges : NULL;
    pd.nMinPage = 1;
    pd.nMaxPage = 9;
    pd.nCopies = copies;
    pd.nStartPage = start;
    nl("PrintDlgExW bare ");
    say(label);
    arm();
    const long hr = PrintDlgExW(&pd);
    disarm();
    nl("    returned ");
    say_hex((unsigned long)hr);
    say(" action ");
    say_int((long)pd.dwResultAction);
    say(" flags ");
    say_hex(pd.Flags);
    say(" dc ");
    say_yes(pd.hDC != NULL);
}

static void printex_ranges(const char *label, DWORD flags, DWORD count, DWORD from, DWORD to, DWORD action) {
    PRINTPAGERANGE ranges[4];
    memset(ranges, 0, sizeof ranges);
    ranges[0].nFromPage = from;
    ranges[0].nToPage = to;
    PRINTDLGEXW pd;
    memset(&pd, 0, sizeof pd);
    pd.lStructSize = sizeof pd;
    pd.hwndOwner = g_main;
    pd.Flags = flags | PD_NOWARNING;
    pd.nPageRanges = count;
    pd.nMaxPageRanges = 4;
    pd.lpPageRanges = ranges;
    pd.nMinPage = 1;
    pd.nMaxPage = 9;
    pd.nCopies = 1;
    pd.nStartPage = START_PAGE_GENERAL;
    pd.dwResultAction = action;
    nl("PrintDlgExW ");
    say(label);
    arm();
    const long hr = PrintDlgExW(&pd);
    disarm();
    nl("    returned ");
    say_hex((unsigned long)hr);
    say(" action ");
    say_int((long)pd.dwResultAction);
    say(" ranges ");
    say_int((long)pd.nPageRanges);
}

static void printex_case(const char *label, DWORD size, HWND owner, DWORD flags) {
    PRINTPAGERANGE ranges[4];
    memset(ranges, 0, sizeof ranges);
    ranges[0].nFromPage = 2;
    ranges[0].nToPage = 3;
    PRINTDLGEXW pd;
    memset(&pd, 0, sizeof pd);
    pd.lStructSize = size;
    pd.hwndOwner = owner;
    pd.Flags = flags;
    pd.nPageRanges = 1;
    pd.nMaxPageRanges = 4;
    pd.lpPageRanges = ranges;
    pd.nMinPage = 1;
    pd.nMaxPage = 9;
    pd.nCopies = 1;
    pd.nStartPage = START_PAGE_GENERAL;
    pd.dwResultAction = 7;
    nl("PrintDlgExW ");
    say(label);
    arm();
    const long hr = PrintDlgExW(&pd);
    disarm();
    nl("    returned ");
    say_hex((unsigned long)hr);
    say_cd_error();
    say(" action ");
    say_int((long)pd.dwResultAction);
    nl("    devmode ");
    say_yes(pd.hDevMode != NULL);
    say(" devnames ");
    say_yes(pd.hDevNames != NULL);
    say(" dc ");
    say_yes(pd.hDC != NULL);
    say(" flags ");
    say_hex(pd.Flags);
    say(" ranges ");
    say_int((long)pd.nPageRanges);
    say(" ");
    say_int((long)ranges[0].nFromPage);
    say("-");
    say_int((long)ranges[0].nToPage);
    say(" copies ");
    say_int((long)pd.nCopies);
}

/* ---- The up-down control ---------------------------------------------------------------------- */

static void say_place(const char *name, HWND h) {
    RECT r;
    GetWindowRect(h, &r);
    MapWindowPoints(NULL, g_main, (POINT *)&r, 2);
    nl("    ");
    say(name);
    say(" at ");
    say_int(r.left);
    say(",");
    say_int(r.top);
    say(" ");
    say_int(r.right - r.left);
    say("x");
    say_int(r.bottom - r.top);
    say(" style ");
    say_hex((unsigned long)GetWindowLongW(h, GWL_STYLE));
    say_text(h);
}

static void say_updown(HWND ud) {
    const LRESULT range = SendMessageW(ud, UDM_GETRANGE, 0, 0);
    const LRESULT pos = SendMessageW(ud, UDM_GETPOS, 0, 0);
    nl("    range ");
    say_hex((unsigned long)range);
    say(" pos ");
    say_hex((unsigned long)pos);
    HWND buddy = (HWND)SendMessageW(ud, UDM_GETBUDDY, 0, 0);
    say(" buddy text");
    if (buddy != NULL) {
        say_text(buddy);
    } else {
        say(" none");
    }
}

static void press(HWND target, WPARAM key, const char *name) {
    nl("  key ");
    say(name);
    SendMessageW(target, WM_KEYDOWN, key, 0);
    SendMessageW(target, WM_KEYUP, key, 0);
}

static void click_half(HWND ud, int upper, const char *name) {
    RECT r;
    GetClientRect(ud, &r);
    const LPARAM at = MAKELPARAM(r.right / 2, upper ? r.bottom / 4 : r.bottom * 3 / 4);
    nl("  click ");
    say(name);
    SendMessageW(ud, WM_LBUTTONDOWN, MK_LBUTTON, at);
    SendMessageW(ud, WM_LBUTTONUP, 0, at);
}

static void updown_checks(void) {
    nl("up-down");
    g_log = 1;
    HWND edit = CreateWindowExW(WS_EX_CLIENTEDGE, W("Edit"), W(""), WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 20, 20,
                                80, 20, g_main, (HMENU)300, g_instance, NULL);
    HWND ud = CreateUpDownControl(WS_CHILD | WS_VISIBLE | UDS_SETBUDDYINT | UDS_ALIGNRIGHT | UDS_ARROWKEYS, 0, 0, 17, 10,
                                  g_main, 301, g_instance, edit, 2000, 0, 1500);
    nl("  CreateUpDownControl 0 to 2000 at 1500");
    say_place("edit", edit);
    say_place("up-down", ud);
    say_updown(ud);
    press(edit, VK_UP, "Up in the edit");
    say_updown(ud);
    press(edit, VK_DOWN, "Down in the edit");
    say_updown(ud);
    click_half(ud, 1, "the upper half");
    say_updown(ud);
    click_half(ud, 0, "the lower half");
    say_updown(ud);
    nl("  UDM_SETPOS 2000, Up");
    SendMessageW(ud, UDM_SETPOS, 0, MAKELONG(2000, 0));
    press(edit, VK_UP, "Up at the top");
    say_updown(ud);
    nl("  text abc");
    SetWindowTextW(edit, W("abc"));
    say_updown(ud);
    nl("  text 12");
    SetWindowTextW(edit, W("12"));
    say_updown(ud);
    nl("  UDM_SETBASE 16 answered ");
    say_int((long)SendMessageW(ud, UDM_SETBASE, 16, 0));
    say_updown(ud);
    nl("  UDM_SETPOS 300 answered ");
    say_hex((unsigned long)SendMessageW(ud, UDM_SETPOS, 0, MAKELONG(300, 0)));
    say_updown(ud);
    SendMessageW(ud, UDM_SETBASE, 10, 0);
    nl("  UDM_SETRANGE 5 to 1 (reversed), pos 3");
    SendMessageW(ud, UDM_SETRANGE, 0, MAKELONG(1, 5));
    SendMessageW(ud, UDM_SETPOS, 0, MAKELONG(3, 0));
    say_updown(ud);
    press(edit, VK_UP, "Up");
    say_updown(ud);
    nl("  UDM_SETPOS 9 answered ");
    say_hex((unsigned long)SendMessageW(ud, UDM_SETPOS, 0, MAKELONG(9, 0)));
    say_updown(ud);
    int lo = -1;
    int hi = -1;
    SendMessageW(ud, UDM_GETRANGE32, (WPARAM)&lo, (LPARAM)&hi);
    nl("  UDM_GETRANGE32 ");
    say_int(lo);
    say(" ");
    say_int(hi);

    HWND edit2 = CreateWindowExW(WS_EX_CLIENTEDGE, W("Edit"), W("7"), WS_CHILD | WS_VISIBLE, 160, 20, 80, 20, g_main,
                                 (HMENU)302, g_instance, NULL);
    HWND ud2 = CreateWindowExW(0, UPDOWN_CLASSW, NULL,
                               WS_CHILD | WS_VISIBLE | UDS_AUTOBUDDY | UDS_ALIGNLEFT | UDS_SETBUDDYINT | UDS_WRAP |
                                   UDS_NOTHOUSANDS,
                               0, 0, 15, 30, g_main, (HMENU)303, g_instance, NULL);
    nl("  CreateWindowExW auto buddy, left, wrap: the edit ");
    say_yes((HWND)SendMessageW(ud2, UDM_GETBUDDY, 0, 0) == edit2);
    say_place("edit", edit2);
    say_place("up-down", ud2);
    say_updown(ud2);
    nl("  UDM_SETRANGE 0 to 3, pos 3");
    SendMessageW(ud2, UDM_SETRANGE, 0, MAKELONG(3, 0));
    SendMessageW(ud2, UDM_SETPOS, 0, MAKELONG(3, 0));
    click_half(ud2, 1, "the upper half at the top");
    say_updown(ud2);
    nl("  UDM_SETPOS 1234 answered ");
    SendMessageW(ud2, UDM_SETRANGE, 0, MAKELONG(5000, 0));
    say_hex((unsigned long)SendMessageW(ud2, UDM_SETPOS, 0, MAKELONG(1234, 0)));
    say_updown(ud2);
    g_log = 0;
    DestroyWindow(ud2);
    DestroyWindow(edit2);
    DestroyWindow(ud);
    DestroyWindow(edit);
    pump();
}

/* ---- The program -------------------------------------------------------------------------- */

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (g_log && msg == WM_NOTIFY) {
        const NMUPDOWN *n = (const NMUPDOWN *)l;
        if (n->hdr.code == UDN_DELTAPOS) {
            nl("    UDN_DELTAPOS id ");
            say_int((long)n->hdr.idFrom);
            say(" pos ");
            say_int(n->iPos);
            say(" delta ");
            say_int(n->iDelta);
        }
        return 0;
    }
    if (g_log && (msg == WM_VSCROLL || msg == WM_HSCROLL)) {
        nl(msg == WM_VSCROLL ? "    WM_VSCROLL " : "    WM_HSCROLL ");
        say(LOWORD(w) == SB_THUMBPOSITION ? "SB_THUMBPOSITION" : LOWORD(w) == SB_ENDSCROLL ? "SB_ENDSCROLL" : "other");
        say(" ");
        say_int((short)HIWORD(w));
        say(" from up-down ");
        say_yes(l != 0 && GetDlgCtrlID((HWND)l) >= 301);
        return 0;
    }
    if (msg == WM_CLOSE) {
        DestroyWindow(h);
        return 0;
    }
    return DefWindowProcW(h, msg, w, l);
}

static void make_main(void) {
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = main_proc;
    wc.hInstance = g_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = W("PrintDialogFixture");
    RegisterClassW(&wc);
    g_main = CreateWindowExW(0, W("PrintDialogFixture"), W("printdlg"), WS_OVERLAPPEDWINDOW, 40, 40, 400, 300, NULL,
                             NULL, g_instance, NULL);
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    say("printdlg.exe");
    make_main();
    ShowWindow(g_main, SW_SHOWNORMAL);
    UpdateWindow(g_main);
    pump();

    resources();
    nl("sizes ");
    say_int((long)sizeof(PRINTDLGW));
    say(" ");
    say_int((long)sizeof(PAGESETUPDLGW));
    say(" ");
    say_int((long)sizeof(PRINTDLGEXW));

    updown_checks();
    print_case("size 0", 0, g_main, 0, 0, 1);
    print_case("default", sizeof(PRINTDLGW), g_main, PD_RETURNDEFAULT, 0, 1);
    print_case("default with a devmode", sizeof(PRINTDLGW), g_main, PD_RETURNDEFAULT, 1, 1);
    print_case("default, no warning", sizeof(PRINTDLGW), g_main, PD_RETURNDEFAULT | PD_NOWARNING, 0, 1);
    print_case("hook asked, none given", sizeof(PRINTDLGW), g_main, PD_ENABLEPRINTHOOK | PD_NOWARNING, 0, 0);
    print_case("as WordPad prints", sizeof(PRINTDLGW), g_main,
               PD_ALLPAGES | PD_USEDEVMODECOPIES | PD_NOSELECTION | PD_HIDEPRINTTOFILE | PD_ENABLEPRINTHOOK, 0, 1);
    print_case("plain", sizeof(PRINTDLGW), g_main, 0, 0, 1);
    print_case("no warning", sizeof(PRINTDLGW), g_main, PD_NOWARNING, 0, 1);
    print_case("print hook, no warning", sizeof(PRINTDLGW), g_main, PD_ENABLEPRINTHOOK | PD_NOWARNING, 0, 1);
    print_case("no owner", sizeof(PRINTDLGW), NULL, 0, 0, 1);
    print_case("setup", sizeof(PRINTDLGW), g_main, PD_PRINTSETUP | PD_ENABLESETUPHOOK, 0, 1);
    print_case("setup, no warning", sizeof(PRINTDLGW), g_main, PD_PRINTSETUP | PD_NOWARNING, 0, 1);
    print_case("return dc", sizeof(PRINTDLGW), g_main, PD_RETURNDC, 0, 1);

    page_case("size 0", 0, g_main, 0, 1);
    page_case("default", sizeof(PAGESETUPDLGW), g_main, PSD_RETURNDEFAULT, 1);
    page_case("default, no warning", sizeof(PAGESETUPDLGW), g_main, PSD_RETURNDEFAULT | PSD_NOWARNING, 1);
    page_case("as WordPad sets it up", sizeof(PAGESETUPDLGW), g_main,
              PSD_MARGINS | PSD_INTHOUSANDTHSOFINCHES | PSD_ENABLEPAGESETUPHOOK, 1);
    page_case("no warning", sizeof(PAGESETUPDLGW), g_main, PSD_MARGINS | PSD_NOWARNING, 1);
    page_case("hook asked, none given", sizeof(PAGESETUPDLGW), g_main, PSD_ENABLEPAGESETUPHOOK | PSD_NOWARNING, 0);

    printex_case("size 0, before OLE", 0, g_main, 0);
    printex_case("no owner, before OLE", sizeof(PRINTDLGEXW), NULL, 0);
    printex_case("before OLE", sizeof(PRINTDLGEXW), g_main, PD_NOSELECTION);
    nl("OleInitialize ");
    say_hex((unsigned long)OleInitialize(NULL));
    printex_case("size 0", 0, g_main, 0);
    printex_case("no owner", sizeof(PRINTDLGEXW), NULL, 0);
    printex_case("default", sizeof(PRINTDLGEXW), g_main, PD_RETURNDEFAULT);
    printex_case("dialog", sizeof(PRINTDLGEXW), g_main, PD_NOSELECTION);
    printex_case("dialog, no warning", sizeof(PRINTDLGEXW), g_main, PD_NOSELECTION | PD_NOWARNING);
    printex_bare("no page numbers", PD_NOPAGENUMS, 0, 1, START_PAGE_GENERAL);
    printex_ranges("one range 2-3", 0, 1, 2, 3, 0);
    printex_ranges("one range 2-3, page numbers", PD_PAGENUMS, 1, 2, 3, 0);
    printex_ranges("one range 1-9", 0, 1, 1, 9, 0);
    printex_ranges("no range, result 7", 0, 0, 0, 0, 7);
    printex_ranges("one range 0-0", 0, 1, 0, 0, 0);
    printex_bare("no page numbers, no warning", PD_NOPAGENUMS | PD_NOWARNING, 0, 1, START_PAGE_GENERAL);
    printex_bare("ranges, none yet", 0, 4, 1, START_PAGE_GENERAL);
    printex_bare("no copies", PD_NOPAGENUMS, 0, 0, START_PAGE_GENERAL);
    printex_bare("start page 0", PD_NOPAGENUMS, 0, 1, 0);
    printex_bare("default, no page numbers", PD_RETURNDEFAULT | PD_NOPAGENUMS, 0, 1, START_PAGE_GENERAL);
    printex_bare("as WordPad prints", PD_ALLPAGES | PD_USEDEVMODECOPIES | PD_NOSELECTION | PD_HIDEPRINTTOFILE | PD_NOCURRENTPAGE,
                 4, 1, START_PAGE_GENERAL);
    OleUninitialize();

    nl("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
