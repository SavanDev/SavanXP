/*
 * finddlg.exe -- The WP8d fixture of the Find and Replace dialogs
 * (WIN32_WORDPAD_ROADMAP.md, WP8): FindTextW and ReplaceTextW from
 * comdlg32.dll, Microsoft's on Windows XP and SSW's here, asked what MFC's
 * CFindReplaceDialog and WordPad ask of them.
 *
 * It writes comdlg32's templates, what each call answers, the dialogs'
 * windows and controls, and every FINDMSGSTRING and HELPMSGSTRING the owner
 * is sent, after clicks, typing and keys, the keys going through
 * IsDialogMessageW as a program's message loop sends them. Window handles
 * and the registered messages' numbers are never written: they differ from
 * run to run.
 */
#include <windows.h>
#include <commdlg.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

#define CLIENT_WIDTH 420
#define CLIENT_HEIGHT 320
#define TEXT_UNITS 64

static HINSTANCE g_instance;
static HWND g_main;
static HWND g_dialog;
static UINT g_find_message;
static UINT g_help_message;
static FINDREPLACEW g_fr;
static WCHAR g_find[TEXT_UNITS];
static WCHAR g_replace[TEXT_UNITS];
/* What the hook answers for a click on Find Next: TRUE keeps it from the
 * dialog. */
static int g_hook_eats_ok;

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
    if (f == g_main) {
        say("the owner");
        return;
    }
    if (f == g_dialog) {
        say("the dialog");
        return;
    }
    say(GetParent(f) == g_dialog ? "dialog " : "elsewhere ");
    say_class(f);
    say(" ");
    say_int(GetDlgCtrlID(f));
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
    say(" parent main ");
    say_yes(GetParent(g_dialog) == g_main);
    say(" active ");
    say_yes(GetActiveWindow() == g_dialog);
    for (HWND ch = GetWindow(g_dialog, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
        say_child(ch, g_dialog);
    }
    say_focus();
}

/* The edit boxes and the check boxes, as the dialog holds them now. */
static void say_state(void) {
    nl("    state");
    const int edits[] = {edt1, edt2};
    for (int i = 0; i < 2; ++i) {
        HWND e = GetDlgItem(g_dialog, edits[i]);
        if (e == NULL) {
            continue;
        }
        DWORD from = 0;
        DWORD to = 0;
        SendMessageW(e, EM_GETSEL, (WPARAM)&from, (LPARAM)&to);
        say(" edt");
        say_int(i + 1);
        say_text(e);
        say(" sel ");
        say_int((long)from);
        say(",");
        say_int((long)to);
        say(" limit ");
        say_int((long)SendMessageW(e, EM_GETLIMITTEXT, 0, 0));
    }
    const int checks[] = {chx1, chx2, rad1, rad2};
    const char *names[] = {"chx1", "chx2", "rad1", "rad2"};
    for (int i = 0; i < 4; ++i) {
        HWND b = GetDlgItem(g_dialog, checks[i]);
        if (b != NULL) {
            say(" ");
            say(names[i]);
            say(" ");
            say_int((long)SendMessageW(b, BM_GETCHECK, 0, 0));
        }
    }
    const int buttons[] = {IDOK, psh1, psh2};
    const char *labels[] = {"ok", "psh1", "psh2"};
    for (int i = 0; i < 3; ++i) {
        HWND b = GetDlgItem(g_dialog, buttons[i]);
        if (b != NULL) {
            say(" ");
            say(labels[i]);
            say(IsWindowEnabled(b) ? " on" : " off");
        }
    }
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

/* comdlg32's own templates, which a program's custom template copies. */
static void resources(void) {
    nl("resource");
    HMODULE comdlg = GetModuleHandleW(W("comdlg32.dll"));
    nl("  comdlg32 ");
    say_yes(comdlg != NULL);
    const UINT ids[] = {FINDDLGORD, REPLACEDLGORD};
    for (int i = 0; i < 2; ++i) {
        HRSRC r = FindResourceW(comdlg, MAKEINTRESOURCEW(ids[i]), MAKEINTRESOURCEW(5));
        nl("  dialog ");
        say_int(ids[i]);
        say(" ");
        say_yes(r != NULL);
        if (r != NULL) {
            say_template(LockResource(LoadResource(comdlg, r)));
        }
    }
}

/* ---- Driving the dialog -------------------------------------------------------------------- */

static void click(int id, const char *name) {
    nl("  click ");
    say(name);
    HWND b = GetDlgItem(g_dialog, id);
    if (b == NULL) {
        say(" missing");
        return;
    }
    SendMessageW(b, BM_CLICK, 0, 0);
    pump();
}

/* A key pressed on the focused control, through the message loop. */
static void key(UINT vk, const char *name) {
    nl("  key ");
    say(name);
    HWND f = GetFocus();
    PostMessageW(f, WM_KEYDOWN, vk, 1);
    PostMessageW(f, WM_KEYUP, vk, (LPARAM)0xc0000001u);
    pump();
    if (g_dialog != NULL && IsWindow(g_dialog)) {
        say_focus();
    }
}

/* Alt and a letter: the dialog's mnemonic. */
static void alt(char letter) {
    nl("  alt ");
    const char text[2] = {letter, 0};
    say(text);
    HWND f = GetFocus();
    PostMessageW(f, WM_SYSCHAR, (WPARAM)letter, (LPARAM)0x20000001);
    pump();
    if (g_dialog != NULL && IsWindow(g_dialog)) {
        say_focus();
    }
}

/* Characters typed into the focused control. */
static void type(const char *text) {
    nl("  type ");
    say(text);
    HWND f = GetFocus();
    for (int i = 0; text[i] != 0; ++i) {
        PostMessageW(f, WM_CHAR, (WPARAM)text[i], 1);
    }
    pump();
}

static void set_edit(int id, const char *text) {
    nl("  set edt");
    say_int(id == edt1 ? 1 : 2);
    say(" ");
    say(text);
    WCHAR w[TEXT_UNITS];
    copy_text(w, text);
    SetDlgItemTextW(g_dialog, id, w);
    pump();
}

static UINT_PTR CALLBACK hook(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_INITDIALOG: {
        const FINDREPLACEW *fr = (const FINDREPLACEW *)l;
        nl("    hook WM_INITDIALOG the struct ");
        say_yes(fr == &g_fr);
        say(" copy ");
        say_yes(fr != NULL && fr != &g_fr && fr->lCustData == g_fr.lCustData);
        say(" custom ");
        say_hex(fr != NULL ? (unsigned long)fr->lCustData : 0);
        say(" controls ");
        say_yes(GetDlgItem(h, edt1) != NULL);
        say(" visible ");
        say_yes(IsWindowVisible(h));
        return TRUE;
    }
    case WM_COMMAND:
        if (HIWORD(w) == BN_CLICKED) {
            nl("    hook WM_COMMAND ");
            say_int(LOWORD(w));
            if (LOWORD(w) == IDOK && g_hook_eats_ok) {
                g_hook_eats_ok = 0;
                say(" kept");
                return TRUE;
            }
        }
        return FALSE;
    case WM_DESTROY:
        nl("    hook WM_DESTROY");
        return FALSE;
    default:
        return FALSE;
    }
}

static void prepare(DWORD flags, const char *find, const char *replace) {
    memset(&g_fr, 0, sizeof g_fr);
    copy_text(g_find, find);
    copy_text(g_replace, replace);
    g_fr.lStructSize = sizeof g_fr;
    g_fr.hwndOwner = g_main;
    g_fr.hInstance = g_instance;
    g_fr.Flags = flags;
    g_fr.lpstrFindWhat = g_find;
    g_fr.lpstrReplaceWith = g_replace;
    g_fr.wFindWhatLen = TEXT_UNITS;
    g_fr.wReplaceWithLen = TEXT_UNITS;
    g_fr.lCustData = 0x1234;
    g_fr.lpfnHook = hook;
}

/* Opens one; NULL is written with the error. */
static int open(int replace, const char *label) {
    nl(replace ? "ReplaceTextW " : "FindTextW ");
    say(label);
    say(" flags ");
    say_hex(g_fr.Flags);
    g_dialog = replace ? ReplaceTextW(&g_fr) : FindTextW(&g_fr);
    nl("  -> ");
    say_yes(g_dialog != NULL);
    if (g_dialog == NULL) {
        say_cd_error();
        return 0;
    }
    say(" flags now ");
    say_hex(g_fr.Flags);
    pump();
    return 1;
}

static void close_dialog(void) {
    if (g_dialog != NULL && IsWindow(g_dialog)) {
        nl("  DestroyWindow");
        DestroyWindow(g_dialog);
        pump();
    }
    g_dialog = NULL;
}

/* A call that must fail; a dialog made anyway is closed. */
static void refused(int replace, const char *label) {
    if (open(replace, label)) {
        close_dialog();
    }
    g_dialog = NULL;
}

static void errors(void) {
    nl("errors");
    prepare(FR_DOWN, "x", "y");
    g_fr.lStructSize = 0;
    refused(0, "size 0");
    prepare(FR_DOWN, "x", "y");
    g_fr.lStructSize = sizeof g_fr + 4;
    refused(0, "size 44");
    prepare(FR_DOWN, "x", "y");
    g_fr.wFindWhatLen = 0;
    refused(0, "find length 0");
    prepare(FR_DOWN, "x", "y");
    g_fr.wReplaceWithLen = 0;
    refused(1, "replace length 0");
    prepare(FR_DOWN, "x", "y");
    g_fr.hwndOwner = NULL;
    refused(0, "no owner");
    prepare(FR_DOWN | FR_ENABLEHOOK, "x", "y");
    g_fr.lpfnHook = NULL;
    refused(0, "hook flag without a hook");
}

/* The Find dialog as WordPad opens it, driven by the pointer and by the
 * keyboard. */
static void find(void) {
    prepare(FR_DOWN, "hello", "");
    if (!open(0, "down")) {
        return;
    }
    say_dialog();
    say_state();
    click(IDOK, "Find Next");
    click(chx1, "whole word");
    click(chx2, "match case");
    click(rad1, "up");
    say_state();
    click(IDOK, "Find Next");
    set_edit(edt1, "");
    say_state();
    click(IDOK, "Find Next (disabled)");
    set_edit(edt1, "World");
    say_state();
    SetFocus(GetDlgItem(g_dialog, edt1));
    pump();
    say_focus();
    type("s!");
    say_state();
    key(VK_RETURN, "Enter");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_DOWN, "Down");
    say_state();
    alt('c');
    alt('w');
    alt('d');
    alt('n');
    say_state();
    alt('f');
    key(VK_ESCAPE, "Escape");
    nl("  window ");
    say_yes(g_dialog != NULL && IsWindow(g_dialog));
    nl("  struct flags ");
    say_hex(g_fr.Flags);
    say(" find ");
    say_w(g_find);
    g_dialog = NULL;
}

/* What the flags take away or hide. */
static void variants(void) {
    prepare(FR_MATCHCASE | FR_WHOLEWORD, "up", "");
    if (open(0, "up, case and word")) {
        say_state();
        close_dialog();
    }
    prepare(FR_DOWN | FR_HIDEUPDOWN | FR_HIDEMATCHCASE | FR_HIDEWHOLEWORD, "", "");
    if (open(0, "hide")) {
        say_dialog();
        say_state();
        close_dialog();
    }
    prepare(FR_DOWN | FR_NOUPDOWN | FR_NOMATCHCASE | FR_NOWHOLEWORD | FR_SHOWHELP, "abc", "");
    if (open(0, "disable and help")) {
        say_dialog();
        click(pshHelp, "Help");
        click(chx2, "match case (disabled)");
        say_state();
        close_dialog();
    }
    prepare(FR_DOWN, "abcdefghij", "");
    g_fr.wFindWhatLen = 6;
    if (open(0, "short buffer")) {
        say_state();
        set_edit(edt1, "0123456789");
        say_state();
        click(IDOK, "Find Next");
        close_dialog();
    }
}

/* MFC's way: a hook on every dialog. */
static void hooked(void) {
    prepare(FR_DOWN | FR_ENABLEHOOK, "hook", "");
    if (!open(0, "hooked")) {
        return;
    }
    g_hook_eats_ok = 1;
    click(IDOK, "Find Next (kept by the hook)");
    click(IDOK, "Find Next");
    click(IDCANCEL, "Cancel");
    nl("  window ");
    say_yes(g_dialog != NULL && IsWindow(g_dialog));
    g_dialog = NULL;
}

static void replace(void) {
    prepare(FR_DOWN | FR_ENABLEHOOK, "cat", "dog");
    if (!open(1, "hooked")) {
        return;
    }
    say_dialog();
    say_state();
    click(IDOK, "Find Next");
    click(psh1, "Replace");
    click(psh2, "Replace All");
    set_edit(edt2, "bird");
    click(chx2, "match case");
    click(psh1, "Replace");
    set_edit(edt1, "");
    say_state();
    set_edit(edt1, "cow");
    set_edit(edt2, "");
    say_state();
    click(psh2, "Replace All");
    SetFocus(GetDlgItem(g_dialog, edt1));
    pump();
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    key(VK_TAB, "Tab");
    alt('r');
    alt('a');
    alt('p');
    say_focus();
    nl("  WM_CLOSE");
    SendMessageW(g_dialog, WM_CLOSE, 0, 0);
    pump();
    nl("  window ");
    say_yes(g_dialog != NULL && IsWindow(g_dialog));
    g_dialog = NULL;

    prepare(FR_SHOWHELP | FR_NOMATCHCASE | FR_HIDEWHOLEWORD, "", "x");
    if (open(1, "help, no case, no word")) {
        say_dialog();
        say_state();
        close_dialog();
    }
}

/* ---- The owner ----------------------------------------------------------------------------- */

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg != 0 && (msg == g_find_message || msg == g_help_message)) {
        const FINDREPLACEW *fr = (const FINDREPLACEW *)l;
        nl(msg == g_find_message ? "    owner FINDMSGSTRING" : "    owner HELPMSGSTRING");
        say(" wParam ");
        say(w == 0 ? "0" : (HWND)w == g_dialog ? "the dialog" : "other");
        say(" struct ");
        say_yes(fr == &g_fr);
        if (fr != NULL) {
            say(" flags ");
            say_hex(fr->Flags);
            say(" find ");
            say_w(fr->lpstrFindWhat);
            if (fr->lpstrReplaceWith != NULL) {
                say(" replace ");
                say_w(fr->lpstrReplaceWith);
            }
        }
        say(" dialog alive ");
        say_yes(g_dialog != NULL && IsWindow(g_dialog));
        return 0;
    }
    switch (msg) {
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

static void make_main(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = g_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = W("FindDialogFixture");
    RegisterClassW(&wc);
    RECT frame = {0, 0, CLIENT_WIDTH, CLIENT_HEIGHT};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    g_main = CreateWindowExW(0, W("FindDialogFixture"), W("finddlg"), WS_OVERLAPPEDWINDOW, 40, 40,
                             frame.right - frame.left, frame.bottom - frame.top, NULL, NULL, g_instance, NULL);
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    g_find_message = RegisterWindowMessageW(FINDMSGSTRINGW);
    g_help_message = RegisterWindowMessageW(HELPMSGSTRINGW);
    say("finddlg.exe: messages ");
    say_yes(g_find_message >= 0xc000 && g_help_message >= 0xc000 && g_find_message != g_help_message);
    make_main();
    ShowWindow(g_main, SW_SHOWNORMAL);
    UpdateWindow(g_main);
    pump();

    resources();
    errors();
    find();
    variants();
    hooked();
    replace();

    nl("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
