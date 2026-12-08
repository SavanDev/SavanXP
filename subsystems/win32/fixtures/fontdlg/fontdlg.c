/*
 * fontdlg.exe -- The WP8d fixture of the Font dialog
 * (WIN32_WORDPAD_ROADMAP.md, WP8): ChooseFontW from comdlg32.dll,
 * Microsoft's on Windows XP and SSW's here, asked what MFC's CFontDialog
 * and WordPad's Format Font ask of it.
 *
 * The dialog is modal, so the fixture drives it from its hook: the hook
 * posts itself a message from WM_INITDIALOG and runs each case's steps when
 * it arrives, inside the dialog's own loop. It writes comdlg32's template,
 * what each call answers, the dialog's windows, its lists and what it hands
 * back. Only the Liberation faces are listed, which it gives Windows XP from
 * the files next to it: every other face differs between the two systems.
 * Window handles are never written.
 */
#include <windows.h>
#include <commdlg.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

#define CLIENT_WIDTH 420
#define CLIENT_HEIGHT 320
#define stc7 0x0446
#define WM_STEP (WM_APP + 1)

static HINSTANCE g_instance;
static HWND g_main;
static HWND g_dialog;
static CHOOSEFONTW g_cf;
static LOGFONTW g_lf;
static WCHAR g_style[64];
static UINT_PTR g_timer;
/* The steps the hook runs once the dialog is up. */
static void (*g_steps)(void);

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

/* The program's message loop: a modeless dialog's keys go through
 * IsDialogMessageW first. */
static void pump(void) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        if (g_dialog != NULL && IsWindow(g_dialog) && IsDialogMessageW(g_dialog, &m)) {
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

static void copy_text(WCHAR *to, const char *from) {
    int i = 0;
    for (; from[i] != 0; ++i) {
        to[i] = (WCHAR)from[i];
    }
    to[i] = 0;
}

static void say_class(HWND h) {
    WCHAR name[64];
    name[0] = 0;
    GetClassNameW(h, name, 64);
    say_w(name);
}

static void say_text(HWND h) {
    WCHAR text[80];
    text[0] = 0;
    GetWindowTextW(h, text, 80);
    say(" ");
    say_w(text);
}

static void say_cd_error(void) {
    say(" error ");
    say_hex(CommDlgExtendedError());
}

/* ---- Windows ------------------------------------------------------------------------------- */

static void say_style(HWND h) {
    say(" style ");
    say_hex((unsigned long)GetWindowLongW(h, GWL_STYLE));
    say(" ex ");
    say_hex((unsigned long)GetWindowLongW(h, GWL_EXSTYLE));
}

/* Where a control is in the dialog's client area, and what it is. */
static void say_child(HWND child, HWND parent) {
    RECT r;
    GetWindowRect(child, &r);
    POINT a = {r.left, r.top};
    POINT b = {r.right, r.bottom};
    ScreenToClient(parent, &a);
    ScreenToClient(parent, &b);
    nl("    ");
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
static void say_font(HWND h) {
    HFONT f = (HFONT)SendMessageW(h, WM_GETFONT, 0, 0);
    nl("    font ");
    if (f == NULL) {
        say("none");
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
static void say_focus(void) {
    HWND f = GetFocus();
    nl("    focus ");
    if (f == NULL) {
        say("none");
        return;
    }
    if (f == g_dialog) {
        say("the dialog");
        return;
    }
    HWND p = GetParent(f);
    if (p != g_dialog && p != NULL && GetParent(p) == g_dialog) {
        say("inside ");
        say_int(GetDlgCtrlID(p));
        say(" ");
    }
    say_class(f);
    say(" ");
    say_int(GetDlgCtrlID(f));
}

static int starts_with(const WCHAR *text, const char *prefix) {
    for (int i = 0; prefix[i] != 0; ++i) {
        if (text[i] != (WCHAR)prefix[i]) {
            return 0;
        }
    }
    return 1;
}

/* A combo box's item heights and its own children, which the owner's
 * WM_MEASUREITEM sizes. */
static void say_combo(HWND combo) {
    nl("      items ");
    say_int((long)SendMessageW(combo, CB_GETITEMHEIGHT, (WPARAM)-1, 0));
    say(" ");
    say_int((long)SendMessageW(combo, CB_GETITEMHEIGHT, 0, 0));
    for (HWND ch = GetWindow(combo, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
        RECT r;
        GetWindowRect(ch, &r);
        POINT a = {r.left, r.top};
        POINT b = {r.right, r.bottom};
        ScreenToClient(combo, &a);
        ScreenToClient(combo, &b);
        say(" ");
        say_class(ch);
        say(" ");
        say_int(a.x);
        say(",");
        say_int(a.y);
        say(",");
        say_int(b.x);
        say(",");
        say_int(b.y);
    }
}

/* The dialog whole: its window, font, owner, controls and focus. */
static void say_dialog(void) {
    RECT w;
    RECT c;
    GetWindowRect(g_dialog, &w);
    GetClientRect(g_dialog, &c);
    nl("  window ");
    say_int(w.right - w.left);
    say("x");
    say_int(w.bottom - w.top);
    say(" client ");
    say_int(c.right);
    say("x");
    say_int(c.bottom);
    say(IsWindowVisible(g_dialog) ? " visible" : " hidden");
    say_style(g_dialog);
    say_text(g_dialog);
    say_font(g_dialog);
    nl("    owner main ");
    say_yes(GetWindow(g_dialog, GW_OWNER) == g_main);
    say(" owner enabled ");
    say_yes(IsWindowEnabled(g_main));
    say(" active ");
    say_yes(GetActiveWindow() == g_dialog);
    for (HWND ch = GetWindow(g_dialog, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
        say_child(ch, g_dialog);
        WCHAR name[16];
        name[0] = 0;
        GetClassNameW(ch, name, 16);
        if (starts_with(name, "ComboBox")) {
            say_combo(ch);
        }
    }
    say_focus();
}

/* A combo box's items and its selection; with a prefix, only the items
 * that start with it. The colours' data is written too: the other lists'
 * is Windows XP's own pointers. */
static void say_list(int id, const char *name, const char *prefix) {
    HWND c = GetDlgItem(g_dialog, id);
    nl("    list ");
    say(name);
    if (c == NULL) {
        say(" missing");
        return;
    }
    const int count = (int)SendMessageW(c, CB_GETCOUNT, 0, 0);
    const int sel = (int)SendMessageW(c, CB_GETCURSEL, 0, 0);
    int shown = 0;
    for (int i = 0; i < count; ++i) {
        WCHAR text[80];
        text[0] = 0;
        if (SendMessageW(c, CB_GETLBTEXTLEN, i, 0) >= 80) {
            continue;
        }
        SendMessageW(c, CB_GETLBTEXT, i, (LPARAM)text);
        if (prefix != NULL && !starts_with(text, prefix)) {
            continue;
        }
        nl("      ");
        say(i == sel ? "* " : "  ");
        say_w(text);
        if (id == cmb4) {
            say(" data ");
            say_hex((unsigned long)SendMessageW(c, CB_GETITEMDATA, i, 0));
        }
        ++shown;
    }
    nl("      shown ");
    say_int(shown);
    if (prefix == NULL) {
        say(" count ");
        say_int(count);
        say(" sel ");
        say_int(sel);
    } else {
        say(" selected one shown ");
        WCHAR text[80];
        text[0] = 0;
        if (sel >= 0 && SendMessageW(c, CB_GETLBTEXTLEN, sel, 0) < 80) {
            SendMessageW(c, CB_GETLBTEXT, sel, (LPARAM)text);
        }
        say_yes(sel >= 0 && starts_with(text, prefix));
    }
    say(" text");
    say_text(c);
}

static void say_logfont(const char *what, const LOGFONTW *lf) {
    nl("    ");
    say(what);
    say(" height ");
    say_int(lf->lfHeight);
    say(" width ");
    say_int(lf->lfWidth);
    say(" esc ");
    say_int(lf->lfEscapement);
    say(" orient ");
    say_int(lf->lfOrientation);
    say(" weight ");
    say_int(lf->lfWeight);
    say(" italic ");
    say_int(lf->lfItalic);
    say(" underline ");
    say_int(lf->lfUnderline);
    say(" strike ");
    say_int(lf->lfStrikeOut);
    nl("      charset ");
    say_int(lf->lfCharSet);
    say(" out ");
    say_int(lf->lfOutPrecision);
    say(" clip ");
    say_int(lf->lfClipPrecision);
    say(" quality ");
    say_int(lf->lfQuality);
    say(" pitch ");
    say_hex(lf->lfPitchAndFamily);
    say(" face ");
    say_w(lf->lfFaceName);
}

/* What the dialog holds now: the lists, the checks, the sample's
 * description, and the font it would hand back. */
static void say_state(void) {
    nl("  state");
    say_list(cmb1, "face", "Liberation");
    say_list(cmb2, "style", NULL);
    say_list(cmb3, "size", NULL);
    say_list(cmb4, "color", NULL);
    say_list(cmb5, "script", NULL);
    const int checks[] = {chx1, chx2};
    const char *names[] = {"strikeout", "underline"};
    nl("    checks");
    for (int i = 0; i < 2; ++i) {
        HWND b = GetDlgItem(g_dialog, checks[i]);
        say(" ");
        say(names[i]);
        say(" ");
        say_int(b != NULL ? (long)SendMessageW(b, BM_GETCHECK, 0, 0) : -1);
    }
    nl("    sample");
    say_text(GetDlgItem(g_dialog, stc5));
    nl("    about");
    say_text(GetDlgItem(g_dialog, stc6));
    LOGFONTW lf;
    memset(&lf, 0, sizeof lf);
    SendMessageW(g_dialog, WM_CHOOSEFONT_GETLOGFONT, 0, (LPARAM)&lf);
    say_logfont("getlogfont", &lf);
}

/* ---- Templates ----------------------------------------------------------------------------- */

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

/* comdlg32's own template, which a program's custom template copies. */
static void resources(void) {
    nl("resource");
    HMODULE comdlg = GetModuleHandleW(W("comdlg32.dll"));
    nl("  comdlg32 ");
    say_yes(comdlg != NULL);
    HRSRC r = FindResourceW(comdlg, MAKEINTRESOURCEW(FORMATDLGORD31), MAKEINTRESOURCEW(5));
    nl("  dialog ");
    say_int(FORMATDLGORD31);
    say(" ");
    say_yes(r != NULL);
    if (r != NULL) {
        say_template(LockResource(LoadResource(comdlg, r)));
    }
}

/* ---- Driving the dialog -------------------------------------------------------------------- */

/* A message box the dialog raises is read and dismissed from a timer, which
 * its own modal loop runs: its button is clicked, as Windows XP's box does
 * not take a WM_COMMAND posted to it. */
static void CALLBACK box_timer(HWND h, UINT msg, UINT_PTR id, DWORD time) {
    (void)h;
    (void)msg;
    (void)time;
    KillTimer(NULL, id);
    g_timer = 0;
    HWND box = GetActiveWindow();
    nl("    message box ");
    if (box == NULL || box == g_dialog) {
        say("none");
        return;
    }
    say_class(box);
    say_text(box);
    nl("     ");
    say_text(GetDlgItem(box, 0xffff));
    say(" owner dialog ");
    say_yes(GetWindow(box, GW_OWNER) == g_dialog);
    for (HWND ch = GetWindow(box, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
        WCHAR name[16];
        name[0] = 0;
        GetClassNameW(ch, name, 16);
        if (starts_with(name, "Button")) {
            nl("      button ");
            say_int(GetDlgCtrlID(ch));
            say_text(ch);
            SendMessageW(ch, BM_CLICK, 0, 0);
            return;
        }
    }
}

static void arm_box(void) {
    g_timer = SetTimer(NULL, 0, 40, box_timer);
}

static void disarm_box(void) {
    if (g_timer != 0) {
        KillTimer(NULL, g_timer);
        g_timer = 0;
    }
}

static void click(int id, const char *name) {
    nl("  click ");
    say(name);
    HWND b = GetDlgItem(g_dialog, id);
    if (b == NULL) {
        say(" missing");
        return;
    }
    arm_box();
    SendMessageW(b, BM_CLICK, 0, 0);
    if (IsWindow(g_dialog) && IsWindowEnabled(g_dialog)) {
        disarm_box();
    }
}

/* An item picked in a list, as a click in it tells the dialog. */
static void pick(int id, const char *name, const char *text) {
    nl("  pick ");
    say(name);
    say(" ");
    say(text);
    HWND c = GetDlgItem(g_dialog, id);
    WCHAR w[64];
    copy_text(w, text);
    const int i = (int)SendMessageW(c, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)w);
    if (id != cmb1) {
        say(" at ");
        say_int(i);
    }
    SendMessageW(c, CB_SETCURSEL, (WPARAM)i, 0);
    SendMessageW(g_dialog, WM_COMMAND, MAKEWPARAM(id, CBN_SELCHANGE), (LPARAM)c);
}

/* Text typed into a list's edit box, as typing tells the dialog. */
static void type_in(int id, const char *name, const char *text) {
    nl("  type ");
    say(name);
    say(" ");
    say(text);
    HWND c = GetDlgItem(g_dialog, id);
    WCHAR w[64];
    copy_text(w, text);
    SetWindowTextW(c, w);
    SendMessageW(g_dialog, WM_COMMAND, MAKEWPARAM(id, CBN_EDITCHANGE), (LPARAM)c);
}

static UINT_PTR CALLBACK hook(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_INITDIALOG: {
        const CHOOSEFONTW *cf = (const CHOOSEFONTW *)l;
        g_dialog = h;
        nl("    hook WM_INITDIALOG the struct ");
        say_yes(cf == &g_cf);
        say(" custom ");
        say_hex(cf != NULL ? (unsigned long)cf->lCustData : 0);
        say(" visible ");
        say_yes(IsWindowVisible(h));
        PostMessageW(h, WM_STEP, 0, 0);
        return TRUE;
    }
    case WM_STEP:
        nl("    hook step visible ");
        say_yes(IsWindowVisible(h));
        if (g_steps != NULL) {
            g_steps();
        }
        return TRUE;
    case WM_COMMAND:
        if (HIWORD(w) == BN_CLICKED && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL)) {
            nl("    hook WM_COMMAND ");
            say_int(LOWORD(w));
        }
        return FALSE;
    case WM_DESTROY:
        nl("    hook WM_DESTROY");
        return FALSE;
    default:
        return FALSE;
    }
}

static void set_face(LOGFONTW *lf, const char *face, int height, int weight, int italic) {
    memset(lf, 0, sizeof *lf);
    lf->lfHeight = height;
    lf->lfWeight = weight;
    lf->lfItalic = (BYTE)italic;
    lf->lfCharSet = ANSI_CHARSET;
    copy_text(lf->lfFaceName, face);
}

static void prepare(DWORD flags, void (*steps)(void)) {
    memset(&g_cf, 0, sizeof g_cf);
    g_cf.lStructSize = sizeof g_cf;
    g_cf.hwndOwner = g_main;
    g_cf.lpLogFont = &g_lf;
    g_cf.Flags = flags;
    g_cf.rgbColors = RGB(128, 0, 0);
    g_cf.lCustData = 0x5678;
    g_cf.lpfnHook = hook;
    g_cf.hInstance = g_instance;
    g_steps = steps;
}

/* Runs one and writes what it hands back. */
static void run(const char *label) {
    nl("ChooseFontW ");
    say(label);
    say(" flags ");
    say_hex(g_cf.Flags);
    g_dialog = NULL;
    const BOOL r = ChooseFontW(&g_cf);
    disarm_box();
    nl("  -> ");
    say_yes(r);
    say_cd_error();
    say(" owner enabled ");
    say_yes(IsWindowEnabled(g_main));
    nl("  flags ");
    say_hex(g_cf.Flags);
    say(" points ");
    say_int(g_cf.iPointSize);
    say(" color ");
    say_hex(g_cf.rgbColors);
    say(" type ");
    say_hex(g_cf.nFontType);
    if (g_cf.lpszStyle != NULL) {
        say(" style ");
        say_w(g_cf.lpszStyle);
    }
    say_logfont("logfont", &g_lf);
    g_dialog = NULL;
    pump();
}

/* ---- Owner-drawn combo boxes --------------------------------------------------------------- */

static int g_measure_answer;

/* The heights an owner-drawn combo box takes from its owner, then from the
 * dialog font: what the Font dialog's lists are made of, apart from it. */
static void say_owned(HWND c, const char *when) {
    RECT r;
    GetWindowRect(c, &r);
    nl("    ");
    say(when);
    say(" height ");
    say_int(r.bottom - r.top);
    say_combo(c);
}

static void owned_combos(void) {
    nl("owner-drawn combo boxes");
    const DWORD styles[2] = {CBS_SIMPLE | CBS_OWNERDRAWFIXED | CBS_AUTOHSCROLL | CBS_SORT | CBS_HASSTRINGS |
                                 CBS_DISABLENOSCROLL | WS_VSCROLL | WS_TABSTOP,
                             CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP};
    const char *names[2] = {"simple", "drop-down list"};
    LOGFONTW lf;
    memset(&lf, 0, sizeof lf);
    lf.lfHeight = -11;
    lf.lfWeight = FW_NORMAL;
    copy_text(lf.lfFaceName, "MS Shell Dlg");
    HFONT font = CreateFontIndirectW(&lf);
    for (int i = 0; i < 2; ++i) {
        nl("  ");
        say(names[i]);
        g_measure_answer = 14;
        HWND c = CreateWindowExW(0, W("ComboBox"), W(""), WS_CHILD | WS_VISIBLE | styles[i], 10, 10, 147, 124, g_main,
                                 (HMENU)(INT_PTR)(300 + i), g_instance, NULL);
        g_measure_answer = 0;
        say_owned(c, "made");
        SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
        say_owned(c, "font");
        DestroyWindow(c);
    }
    DeleteObject(font);
}

/* ---- The cases ----------------------------------------------------------------------------- */

static void refused(const char *label) {
    nl("ChooseFontW ");
    say(label);
    const BOOL r = ChooseFontW(&g_cf);
    nl("  -> ");
    say_yes(r);
    say_cd_error();
}

static void errors(void) {
    nl("errors");
    prepare(CF_SCREENFONTS, NULL);
    g_cf.lStructSize = 0;
    refused("size 0");
    prepare(CF_SCREENFONTS | CF_ENABLEHOOK, NULL);
    g_cf.lpfnHook = NULL;
    refused("no hook");
    prepare(CF_SCREENFONTS | CF_ENABLETEMPLATE, NULL);
    g_cf.lpTemplateName = MAKEINTRESOURCEW(999);
    refused("missing template");
}

/* What the dialog answers when asked to measure its owner-drawn lists. */
static void say_measure(int id, const char *name) {
    const UINT items[2] = {(UINT)-1, 0};
    nl("    measure ");
    say(name);
    for (int i = 0; i < 2; ++i) {
        MEASUREITEMSTRUCT mi;
        memset(&mi, 0, sizeof mi);
        mi.CtlType = ODT_COMBOBOX;
        mi.CtlID = (UINT)id;
        mi.itemID = items[i];
        mi.itemHeight = 99;
        SendMessageW(g_dialog, WM_MEASUREITEM, (WPARAM)id, (LPARAM)&mi);
        say(i == 0 ? " field " : " item ");
        say_int((long)mi.itemHeight);
    }
}

static void first_steps(void) {
    say_measure(cmb1, "face");
    say_measure(cmb3, "size");
    say_measure(cmb4, "color");
    say_dialog();
    say_state();
    pick(cmb2, "style", "Bold");
    pick(cmb3, "size", "16");
    click(chx1, "strikeout");
    click(chx2, "underline");
    pick(cmb4, "color", "Blue");
    say_state();
    click(IDOK, "ok");
}

/* What WordPad asks: effects, starting from the selection's font. */
static void first(void) {
    set_face(&g_lf, "Liberation Sans", -16, FW_NORMAL, 0);
    prepare(CF_SCREENFONTS | CF_EFFECTS | CF_INITTOLOGFONTSTRUCT | CF_ENABLEHOOK, first_steps);
    run("effects");
}

static void face_steps(void) {
    say_state();
    pick(cmb1, "face", "Liberation Mono");
    say_state();
    pick(cmb2, "style", "Italic");
    type_in(cmb3, "size", "13");
    say_state();
    type_in(cmb3, "size", "11");
    click(IDOK, "ok");
}

static void faces(void) {
    set_face(&g_lf, "Liberation Sans", -16, FW_BOLD, 1);
    prepare(CF_SCREENFONTS | CF_EFFECTS | CF_INITTOLOGFONTSTRUCT | CF_ENABLEHOOK, face_steps);
    run("faces");
}

static void cancel_steps(void) {
    say_dialog();
    say_state();
    click(IDCANCEL, "cancel");
}

/* No starting font and no effects; Cancel. */
static void plain(void) {
    set_face(&g_lf, "Liberation Serif", -20, FW_NORMAL, 0);
    prepare(CF_SCREENFONTS | CF_ENABLEHOOK, cancel_steps);
    run("plain");
}

static void mixed_steps(void) {
    say_state();
    click(IDOK, "ok");
}

/* A selection whose face, style and size are mixed, as WordPad says it,
 * with Help; OK with nothing chosen. */
static void mixed(void) {
    set_face(&g_lf, "Liberation Serif", -16, FW_NORMAL, 0);
    prepare(CF_SCREENFONTS | CF_EFFECTS | CF_INITTOLOGFONTSTRUCT | CF_ENABLEHOOK | CF_SHOWHELP | CF_NOFACESEL |
                CF_NOSTYLESEL | CF_NOSIZESEL,
            mixed_steps);
    run("mixed");
}

static void chosen_steps(void) {
    say_state();
    pick(cmb1, "face", "Liberation Serif");
    pick(cmb2, "style", "Italic");
    type_in(cmb3, "size", "14");
    say_state();
    nl("  flags ");
    say_hex(g_cf.Flags);
    click(IDOK, "ok");
}

/* The same, with a face, style and size chosen before OK. */
static void mixed_chosen(void) {
    set_face(&g_lf, "Liberation Serif", -16, FW_NORMAL, 0);
    prepare(CF_SCREENFONTS | CF_EFFECTS | CF_INITTOLOGFONTSTRUCT | CF_ENABLEHOOK | CF_NOFACESEL | CF_NOSTYLESEL |
                CF_NOSIZESEL,
            chosen_steps);
    run("mixed then chosen");
}

static void limit_steps(void) {
    say_list(cmb3, "size", NULL);
    type_in(cmb3, "size", "30");
    click(IDOK, "ok");
    say_state();
    type_in(cmb3, "size", "abc");
    click(IDOK, "ok");
    say_state();
    click(IDCANCEL, "cancel");
}

static void limits(void) {
    set_face(&g_lf, "Liberation Sans", -16, FW_NORMAL, 0);
    prepare(CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT | CF_ENABLEHOOK | CF_LIMITSIZE, limit_steps);
    g_cf.nSizeMin = 10;
    g_cf.nSizeMax = 14;
    run("limits");
}

static void fixed_steps(void) {
    say_list(cmb1, "face", "Liberation");
    click(IDCANCEL, "cancel");
}

static void fixed(void) {
    memset(&g_lf, 0, sizeof g_lf);
    prepare(CF_SCREENFONTS | CF_ENABLEHOOK | CF_TTONLY | CF_FIXEDPITCHONLY, fixed_steps);
    run("fixed pitch");
}

static void style_steps(void) {
    say_state();
    click(IDOK, "ok");
}

/* CF_USESTYLE: the style comes in and goes out by name; both kinds of
 * printer and screen fonts without a printer, as MFC's CRichEditView asks. */
static void named_style(void) {
    set_face(&g_lf, "Liberation Sans", -12, FW_NORMAL, 0);
    copy_text(g_style, "Bold Italic");
    prepare(CF_BOTH | CF_NOVECTORFONTS | CF_EFFECTS | CF_INITTOLOGFONTSTRUCT | CF_ENABLEHOOK | CF_USESTYLE,
            style_steps);
    g_cf.lpszStyle = g_style;
    run("style by name");
}

/* ---- The owner ----------------------------------------------------------------------------- */

static void add_liberation(void) {
    static const char *const k_files[12] = {"LSANS", "LSANSB", "LSANSI", "LSANSZ", "LSERIF", "LSERIFB",
                                            "LSERIFI", "LSERIFZ", "LMONO", "LMONOB", "LMONOI", "LMONOZ"};
    WCHAR path[300];
    DWORD n = GetModuleFileNameW(NULL, path, 260);
    while (n > 0 && path[n - 1] != '\\') {
        --n;
    }
    for (unsigned i = 0; i < 12; ++i) {
        DWORD k = n;
        for (const char *c = k_files[i]; *c != 0; ++c) {
            path[k++] = (WCHAR)*c;
        }
        for (const char *c = ".TTF"; *c != 0; ++c) {
            path[k++] = (WCHAR)*c;
        }
        path[k] = 0;
        AddFontResourceW(path);
    }
}

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_MEASUREITEM && g_measure_answer != 0) {
        MEASUREITEMSTRUCT *mi = (MEASUREITEMSTRUCT *)l;
        nl("    WM_MEASUREITEM ");
        say((int)mi->itemID == -1 ? "field" : "item");
        say(" offered ");
        say_int((long)mi->itemHeight);
        mi->itemHeight = (UINT)g_measure_answer;
        return TRUE;
    }
    if (msg == WM_CLOSE) {
        DestroyWindow(h);
        return 0;
    }
    return DefWindowProcW(h, msg, w, l);
}

static void make_main(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = g_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = W("FontDialogFixture");
    RegisterClassW(&wc);
    RECT frame = {0, 0, CLIENT_WIDTH, CLIENT_HEIGHT};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    g_main = CreateWindowExW(0, W("FontDialogFixture"), W("fontdlg"), WS_OVERLAPPEDWINDOW, 40, 40,
                             frame.right - frame.left, frame.bottom - frame.top, NULL, NULL, g_instance, NULL);
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    add_liberation();
    say("fontdlg.exe");
    make_main();
    ShowWindow(g_main, SW_SHOWNORMAL);
    UpdateWindow(g_main);
    pump();

    resources();
    owned_combos();
    errors();
    first();
    faces();
    plain();
    mixed();
    mixed_chosen();
    limits();
    fixed();
    named_style();

    nl("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
