/*
 * richfind.exe -- The WP7d fixture of the RichEdit control
 * (WIN32_WORDPAD_ROADMAP.md, WP7): a RICHEDIT50W window from msftedit.dll,
 * Microsoft's on Windows XP (the system's own) and SSW's here, asked what
 * WordPad and MFC's CRichEditView ask of it besides text, formats and
 * streams.
 *
 * It finds text with EM_FINDTEXT, EM_FINDTEXTW, EM_FINDTEXTEX and
 * EM_FINDTEXTEXW, down and up, by case and by whole word, in ranges of
 * every shape; replaces as MFC's Find and Replace boxes do, with the
 * selection messages they use; asks the IRichEditOle that
 * EM_GETOLEINTERFACE hands out what it holds; and gives the control an
 * IRichEditOleCallback that writes each call the control makes of it,
 * while the control is focused, copies, cuts, pastes, is clicked with the
 * right button and reads an object. The parent writes the control's
 * notifications as they come.
 *
 * The process empties the clipboard first. With the argument "ole" it
 * initializes OLE before anything else, as WordPad does (WP9); without it,
 * it does not.
 */
#include <windows.h>
#include <richedit.h>
#include <richole.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

DECLSPEC_IMPORT HMODULE WINAPI LoadLibraryW(LPCWSTR name);
DECLSPEC_IMPORT HMODULE WINAPI GetModuleHandleW(LPCWSTR name);
DECLSPEC_IMPORT int WINAPI lstrcmpW(LPCWSTR a, LPCWSTR b);
DECLSPEC_IMPORT int WINAPI lstrcmpiW(LPCWSTR a, LPCWSTR b);

#define CLIENT_WIDTH 400
#define CLIENT_HEIGHT 300
#define ID_RICH 100

static HINSTANCE g_instance;
static HWND g_main;
static HWND g_rich;
static int g_log; /* the parent writes notifications */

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

/* ---- Output -------------------------------------------------------------------------------- */

static const char k_hex[] = "0123456789abcdef";

static void say_text(const WCHAR *text, int n) {
    char out[8];
    say("[");
    for (int i = 0; i < n; ++i) {
        const unsigned c = text[i];
        if (c == '\r') {
            say("\\r");
        } else if (c == '\n') {
            say("\\n");
        } else if (c == '\\') {
            say("\\\\");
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

static void say_hr(HRESULT hr) {
    switch (hr) {
    case S_OK: say("S_OK"); break;
    case S_FALSE: say("S_FALSE"); break;
    case E_NOTIMPL: say("E_NOTIMPL"); break;
    case E_NOINTERFACE: say("E_NOINTERFACE"); break;
    case E_POINTER: say("E_POINTER"); break;
    case E_FAIL: say("E_FAIL"); break;
    case E_INVALIDARG: say("E_INVALIDARG"); break;
    case E_OUTOFMEMORY: say("E_OUTOFMEMORY"); break;
    default: say_hex((unsigned long)hr); break;
    }
}

static int wlen(const WCHAR *s) {
    int n = 0;
    while (s[n] != 0) {
        ++n;
    }
    return n;
}

static LRESULT rich(UINT msg, WPARAM w, LPARAM l) {
    return SendMessageW(g_rich, msg, w, l);
}

static void pump(void) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

static void say_flags(DWORD flags) {
    say((flags & FR_DOWN) != 0 ? "down" : "up");
    if ((flags & FR_MATCHCASE) != 0) {
        say("+case");
    }
    if ((flags & FR_WHOLEWORD) != 0) {
        say("+word");
    }
}

static void say_selection(void) {
    CHARRANGE sel;
    rich(EM_EXGETSEL, 0, (LPARAM)&sel);
    say(" sel ");
    say_int(sel.cpMin);
    say("-");
    say_int(sel.cpMax);
}

static void show_text(void) {
    WCHAR text[512];
    GETTEXTEX gt = {0};
    gt.cb = sizeof text;
    gt.flags = GT_DEFAULT;
    gt.codepage = 1200;
    const int n = (int)rich(EM_GETTEXTEX, (WPARAM)&gt, (LPARAM)text);
    line("  text ");
    say_text(text, n);
    say_selection();
}

/* ---- What the parent hears ---------------------------------------------------------------- */

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_COMMAND:
        if (g_log && l != 0) {
            line("  command ");
            switch (HIWORD(w)) {
            case EN_CHANGE: say("EN_CHANGE"); break;
            case EN_UPDATE: say("EN_UPDATE"); break;
            case EN_SETFOCUS: say("EN_SETFOCUS"); break;
            case EN_KILLFOCUS: say("EN_KILLFOCUS"); break;
            default: say_hex(HIWORD(w)); break;
            }
        }
        return 0;
    case WM_NOTIFY:
        if (g_log) {
            const NMHDR *n = (const NMHDR *)l;
            line("  notify ");
            if (n->code == EN_SELCHANGE) {
                const SELCHANGE *s = (const SELCHANGE *)l;
                say("EN_SELCHANGE ");
                say_int(s->chrg.cpMin);
                say("-");
                say_int(s->chrg.cpMax);
                say(" type ");
                say_hex(s->seltyp);
            } else {
                say_hex(n->code);
            }
        }
        return 0;
    case WM_CONTEXTMENU:
        if (g_log) {
            line("  parent WM_CONTEXTMENU");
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

static HWND make_rich(void) {
    return CreateWindowExW(0, MSFTEDIT_CLASS, W(""),
                           WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_NOHIDESEL |
                               ES_SAVESEL,
                           10, 10, 360, 280, g_main, (HMENU)ID_RICH, g_instance, NULL);
}

/* ---- Finding ------------------------------------------------------------------------------- */

static const WCHAR k_find_text[] = L"The cat sat on the mat.\r\n"
                                   L"Cat catalog CAT cat's\r\n"
                                   L"concatenate \x00e9t\x00e9 \x00c9T\x00c9 the end";

static void find_ex_w(DWORD flags, LONG min, LONG max, const WCHAR *what) {
    FINDTEXTEXW ft;
    ft.chrg.cpMin = min;
    ft.chrg.cpMax = max;
    ft.lpstrText = what;
    ft.chrgText.cpMin = -7;
    ft.chrgText.cpMax = -7;
    const LRESULT r = rich(EM_FINDTEXTEXW, flags, (LPARAM)&ft);
    line("  EM_FINDTEXTEXW ");
    say_flags(flags);
    say(" ");
    say_int(min);
    say("..");
    say_int(max);
    say(" ");
    say_text(what, wlen(what));
    say(" -> ");
    say_int((long)r);
    say(" text ");
    say_int(ft.chrgText.cpMin);
    say("-");
    say_int(ft.chrgText.cpMax);
}

static void find_w(DWORD flags, LONG min, LONG max, const WCHAR *what) {
    FINDTEXTW ft;
    ft.chrg.cpMin = min;
    ft.chrg.cpMax = max;
    ft.lpstrText = what;
    const LRESULT r = rich(EM_FINDTEXTW, flags, (LPARAM)&ft);
    line("  EM_FINDTEXTW ");
    say_flags(flags);
    say(" ");
    say_int(min);
    say("..");
    say_int(max);
    say(" ");
    say_text(what, wlen(what));
    say(" -> ");
    say_int((long)r);
}

static void find_a(DWORD flags, LONG min, LONG max, const char *what) {
    FINDTEXTA ft;
    ft.chrg.cpMin = min;
    ft.chrg.cpMax = max;
    ft.lpstrText = what;
    const LRESULT r = rich(EM_FINDTEXT, flags, (LPARAM)&ft);
    line("  EM_FINDTEXT ");
    say_flags(flags);
    say(" ");
    say_int(min);
    say("..");
    say_int(max);
    say(" a[");
    say(what);
    say("] -> ");
    say_int((long)r);
}

/* EM_FINDTEXTEX, given an ANSI string and then a wide one: MFC's Unicode
 * CRichEditCtrl::FindText sends this message with a wide string. */
static void find_ex_a(DWORD flags, LONG min, LONG max, const char *what, const WCHAR *wide) {
    FINDTEXTEXA ft;
    ft.chrg.cpMin = min;
    ft.chrg.cpMax = max;
    ft.lpstrText = what;
    ft.chrgText.cpMin = -7;
    ft.chrgText.cpMax = -7;
    LRESULT r = rich(EM_FINDTEXTEX, flags, (LPARAM)&ft);
    line("  EM_FINDTEXTEX ");
    say_flags(flags);
    say(" a[");
    say(what);
    say("] -> ");
    say_int((long)r);
    say(" text ");
    say_int(ft.chrgText.cpMin);
    say("-");
    say_int(ft.chrgText.cpMax);
    ft.lpstrText = (LPCSTR)wide;
    ft.chrgText.cpMin = -7;
    ft.chrgText.cpMax = -7;
    r = rich(EM_FINDTEXTEX, flags, (LPARAM)&ft);
    line("  EM_FINDTEXTEX ");
    say_flags(flags);
    say(" w");
    say_text(wide, wlen(wide));
    say(" -> ");
    say_int((long)r);
    say(" text ");
    say_int(ft.chrgText.cpMin);
    say("-");
    say_int(ft.chrgText.cpMax);
}

/* Every match, one after the other: down from the start, or up from the
 * end. */
static void find_all(DWORD flags, const WCHAR *what) {
    line("  all ");
    say_flags(flags);
    say(" ");
    say_text(what, wlen(what));
    say(":");
    LONG from = (flags & FR_DOWN) != 0 ? 0 : 1000;
    for (int guard = 0; guard < 20; ++guard) {
        FINDTEXTEXW ft;
        ft.chrg.cpMin = from;
        ft.chrg.cpMax = (flags & FR_DOWN) != 0 ? -1 : 0;
        ft.lpstrText = what;
        const LRESULT r = rich(EM_FINDTEXTEXW, flags, (LPARAM)&ft);
        if (r < 0) {
            break;
        }
        say(" ");
        say_int(ft.chrgText.cpMin);
        say("-");
        say_int(ft.chrgText.cpMax);
        from = (flags & FR_DOWN) != 0 ? ft.chrgText.cpMax : ft.chrgText.cpMin;
    }
}

static void finding(void) {
    line("find");
    rich(WM_SETTEXT, 0, (LPARAM)k_find_text);
    show_text();
    line("  length ");
    say_int((long)rich(WM_GETTEXTLENGTH, 0, 0));

    find_ex_w(FR_DOWN, 0, -1, W("cat"));
    find_ex_w(FR_DOWN, 5, -1, W("cat"));
    find_ex_w(FR_DOWN | FR_MATCHCASE, 0, -1, W("Cat"));
    find_ex_w(FR_DOWN | FR_MATCHCASE, 0, -1, W("CAT"));
    find_ex_w(FR_DOWN | FR_WHOLEWORD, 0, -1, W("cat"));
    find_ex_w(FR_DOWN | FR_WHOLEWORD | FR_MATCHCASE, 0, -1, W("cat"));
    find_ex_w(FR_DOWN, 0, 10, W("mat"));
    find_ex_w(FR_DOWN, 0, 21, W("mat"));
    find_ex_w(FR_DOWN, 0, 22, W("mat"));
    find_ex_w(FR_DOWN, 20, 30, W("mat"));
    find_ex_w(FR_DOWN, 19, 19, W("mat"));
    find_ex_w(FR_DOWN, 0, -1, W("mat.\rCat"));
    find_ex_w(FR_DOWN, 0, -1, W("mat.\r\nCat"));
    find_ex_w(FR_DOWN, 0, -1, W("\r"));
    find_ex_w(FR_DOWN, 30, -1, W("\r"));
    find_ex_w(FR_DOWN, 0, -1, W(""));
    find_ex_w(FR_DOWN, 0, -1, W("zebra"));
    find_ex_w(FR_DOWN, 10, 5, W("cat"));
    find_ex_w(FR_DOWN, 30, 0, W("cat"));
    find_ex_w(FR_DOWN, -1, 0, W("cat"));
    find_ex_w(FR_DOWN, -5, -1, W("cat"));
    find_ex_w(FR_DOWN, 0, 1000, W("end"));
    find_ex_w(FR_DOWN, 100, 1000, W("end"));
    find_ex_w(FR_DOWN, 0, -1, W("\x00e9t\x00e9"));
    find_ex_w(FR_DOWN, 0, -1, W("\x00c9t\x00c9"));
    find_ex_w(FR_DOWN | FR_MATCHCASE, 0, -1, W("\x00c9T\x00c9"));
    find_ex_w(FR_DOWN | FR_WHOLEWORD, 0, -1, W("t"));
    find_ex_w(FR_DOWN | FR_WHOLEWORD, 0, -1, W("cat'"));
    find_ex_w(FR_DOWN | FR_WHOLEWORD, 0, -1, W("at"));
    find_ex_w(FR_DOWN | FR_WHOLEWORD, 0, -1, W(" cat"));
    find_ex_w(FR_DOWN | FR_WHOLEWORD, 0, -1, W("mat."));
    find_ex_w(0, 40, 0, W("cat"));
    find_ex_w(0, 40, -1, W("cat"));
    find_ex_w(0, 0, 40, W("cat"));
    find_ex_w(0, 5, 40, W("cat"));
    find_ex_w(0, -1, 0, W("cat"));
    find_ex_w(0, -1, -1, W("cat"));
    find_ex_w(0, 7, 0, W("cat"));
    find_ex_w(0, 6, 0, W("cat"));
    find_ex_w(0, 1000, 0, W("end"));
    find_ex_w(0, 1000, 0, W("\r"));
    find_ex_w(FR_WHOLEWORD, 60, 0, W("cat"));
    find_ex_w(FR_MATCHCASE, 60, 0, W("Cat"));
    find_ex_w(0, 60, 0, W(""));

    find_all(FR_DOWN, W("cat"));
    find_all(FR_DOWN | FR_WHOLEWORD, W("cat"));
    find_all(FR_DOWN | FR_WHOLEWORD, W("the"));
    find_all(FR_DOWN | FR_MATCHCASE, W("at"));
    find_all(0, W("cat"));
    find_all(FR_WHOLEWORD, W("cat"));
    find_all(0, W("aa"));

    rich(WM_SETTEXT, 0, (LPARAM)W("x-cat cat-x cat_1 cat2 (cat) _cat 'cat' cat\tcat. 1cat \x00e9cat"));
    find_all(FR_DOWN | FR_WHOLEWORD, W("cat"));
    find_all(FR_WHOLEWORD, W("cat"));
    rich(WM_SETTEXT, 0, (LPARAM)W("aaaa banana"));
    find_all(FR_DOWN, W("aa"));
    find_all(FR_DOWN, W("ana"));
    find_all(0, W("ana"));
    rich(WM_SETTEXT, 0, (LPARAM)k_find_text);

    find_w(FR_DOWN, 0, -1, W("cat"));
    find_w(FR_DOWN | FR_WHOLEWORD, 0, -1, W("cat"));
    find_w(0, 40, 0, W("cat"));
    find_w(FR_DOWN, 0, -1, W("zebra"));
    find_a(FR_DOWN, 0, -1, "cat");
    find_a(FR_DOWN | FR_MATCHCASE, 0, -1, "CAT");
    find_a(FR_DOWN, 0, -1, "\xe9t\xe9");
    find_a(0, 40, 0, "cat");
    find_ex_a(FR_DOWN, 0, -1, "cat", W("cat"));
    find_ex_a(FR_DOWN | FR_WHOLEWORD, 5, -1, "cat", W("cat"));
    find_ex_a(0, 40, 0, "sat", W("sat"));
    show_text();
}

/* ---- Find and Replace as MFC's CRichEditView does them -------------------------------------- */

static int g_first_search;
static LONG g_initial;

static LONG find_and_select(DWORD flags, FINDTEXTEXW *ft) {
    const LONG index = (LONG)rich(EM_FINDTEXTEXW, flags, (LPARAM)ft);
    if (index != -1) {
        rich(EM_EXSETSEL, 0, (LPARAM)&ft->chrgText);
    }
    return index;
}

static int find_simple(const WCHAR *what, int match_case, int word, int next) {
    FINDTEXTEXW ft;
    rich(EM_EXGETSEL, 0, (LPARAM)&ft.chrg);
    if (g_first_search) {
        g_initial = next ? ft.chrg.cpMin : ft.chrg.cpMax;
        g_first_search = 0;
    }
    ft.lpstrText = what;
    if (ft.chrg.cpMin != ft.chrg.cpMax) {
        if (next) {
            ft.chrg.cpMin++;
        } else {
            ft.chrg.cpMax = ft.chrg.cpMin;
        }
    }
    DWORD flags = match_case ? FR_MATCHCASE : 0;
    flags |= word ? FR_WHOLEWORD : 0;
    const LONG length = (LONG)rich(WM_GETTEXTLENGTH, 0, 0);
    if (next) {
        ft.chrg.cpMax = length + g_initial;
        flags |= FR_DOWN;
    } else {
        ft.chrg.cpMin = ft.chrg.cpMax;
        ft.chrg.cpMax = 0;
    }
    if (find_and_select(flags, &ft) != -1) {
        return 1;
    }
    if (next && g_initial > 0) {
        ft.chrg.cpMin = 0;
        ft.chrg.cpMax = g_initial;
        g_initial -= length;
        return find_and_select(flags, &ft) != -1;
    }
    return 0;
}

/* MFC's SameAsSelected: the selection's length, then its text. */
static int same_as_selected(const WCHAR *what, int match_case) {
    CHARRANGE sel;
    rich(EM_EXGETSEL, 0, (LPARAM)&sel);
    const int n = wlen(what);
    if (n != sel.cpMax - sel.cpMin) {
        return 0;
    }
    WCHAR text[128];
    const LRESULT got = rich(EM_GETSELTEXT, 0, (LPARAM)text);
    line("  EM_GETSELTEXT -> ");
    say_int((long)got);
    say(" ");
    say_text(text, (int)got);
    return (match_case ? lstrcmpW(what, text) : lstrcmpiW(what, text)) == 0;
}

static void find_next(const WCHAR *what, int match_case, int word, int next) {
    const int found = find_simple(what, match_case, word, next);
    line("  find ");
    say_text(what, wlen(what));
    say(next ? " next" : " previous");
    say(found ? " found" : " not found");
    say_selection();
}

static void replace_one(const WCHAR *what, const WCHAR *with, int can_undo) {
    line("  replace ");
    say_text(what, wlen(what));
    say(" with ");
    say_text(with, wlen(with));
    if (!same_as_selected(what, 0)) {
        say(" (selection differs)");
        find_next(what, 0, 0, 1);
        return;
    }
    rich(EM_REPLACESEL, (WPARAM)can_undo, (LPARAM)with);
    show_text();
    find_next(what, 0, 0, 1);
}

static void replace_all(const WCHAR *what, const WCHAR *with, int word) {
    line("  replace all ");
    say_text(what, wlen(what));
    say(" with ");
    say_text(with, wlen(with));
    if (!same_as_selected(what, 0)) {
        if (!find_simple(what, 0, word, 1)) {
            say(" none");
            return;
        }
    }
    rich(EM_HIDESELECTION, TRUE, FALSE);
    g_first_search = 1;
    int count = 0;
    do {
        rich(EM_REPLACESEL, 0, (LPARAM)with);
        ++count;
    } while (count < 40 && find_simple(what, 0, word, 1));
    rich(EM_HIDESELECTION, FALSE, FALSE);
    line("  replaced ");
    say_int(count);
    show_text();
}

static void say_undo(void) {
    line("  can undo ");
    say_int((long)rich(EM_CANUNDO, 0, 0));
    say(" name ");
    say_int((long)rich(EM_GETUNDONAME, 0, 0));
    say(" can redo ");
    say_int((long)rich(EM_CANREDO, 0, 0));
}

static void replacing(void) {
    line("replace");
    rich(WM_SETTEXT, 0, (LPARAM)W("one cat, two cats; Cat.\r\nconcat cat"));
    rich(EM_EMPTYUNDOBUFFER, 0, 0);
    CHARRANGE start = {0, 0};
    rich(EM_EXSETSEL, 0, (LPARAM)&start);
    show_text();
    g_first_search = 1;
    find_next(W("cat"), 0, 0, 1);
    find_next(W("cat"), 0, 0, 1);
    find_next(W("cat"), 1, 0, 1);
    find_next(W("cat"), 0, 1, 1);
    find_next(W("cat"), 0, 1, 1);
    find_next(W("cat"), 0, 1, 1);
    find_next(W("cat"), 0, 0, 0);
    find_next(W("dog"), 0, 0, 1);

    g_first_search = 1;
    rich(EM_EXSETSEL, 0, (LPARAM)&start);
    find_next(W("cat"), 0, 0, 1);
    replace_one(W("cat"), W("dog"), 1);
    say_undo();
    replace_one(W("CAT"), W("bird"), 0);
    say_undo();
    replace_one(W("zzz"), W("bird"), 0);

    rich(EM_UNDO, 0, 0);
    show_text();
    say_undo();

    CHARRANGE some = {5, 9};
    rich(EM_EXSETSEL, 0, (LPARAM)&some);
    replace_all(W("cat"), W("lion"), 0);
    say_undo();
    rich(EM_EXSETSEL, 0, (LPARAM)&start);
    replace_all(W("o"), W("0"), 0);
    rich(EM_EXSETSEL, 0, (LPARAM)&start);
    replace_all(W("lion"), W(""), 1);
    rich(EM_EXSETSEL, 0, (LPARAM)&start);
    replace_all(W("nothing"), W("x"), 0);
    say_undo();

    line("  EM_SELECTIONTYPE ");
    say_hex((unsigned long)rich(EM_SELECTIONTYPE, 0, 0));
    CHARRANGE all = {0, -1};
    rich(EM_EXSETSEL, 0, (LPARAM)&all);
    line("  EM_SELECTIONTYPE all ");
    say_hex((unsigned long)rich(EM_SELECTIONTYPE, 0, 0));
    WCHAR text[128];
    const LRESULT got = rich(EM_GETSELTEXT, 0, (LPARAM)text);
    line("  EM_GETSELTEXT all -> ");
    say_int((long)got);
    say(" ");
    say_text(text, (int)got);
}

/* ---- IRichEditOle ------------------------------------------------------------------------- */

static const IID k_iid_unknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const IID k_iid_rich_ole = {0x00020D00, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const IID k_iid_callback = {0x00020D03, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const IID k_iid_dispatch = {0x00020400, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const IID k_iid_client_site = {0x00000118, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const IID k_iid_other = {0x12345678, 0x9abc, 0xdef0, {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0}};

static int same_iid(const IID *a, const IID *b) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    for (unsigned i = 0; i < sizeof(IID); ++i) {
        if (x[i] != y[i]) {
            return 0;
        }
    }
    return 1;
}

static void say_iid(const IID *iid) {
    if (same_iid(iid, &k_iid_unknown)) {
        say("IUnknown");
    } else if (same_iid(iid, &k_iid_rich_ole)) {
        say("IRichEditOle");
    } else if (same_iid(iid, &k_iid_callback)) {
        say("IRichEditOleCallback");
    } else if (same_iid(iid, &k_iid_dispatch)) {
        say("IDispatch");
    } else if (same_iid(iid, &k_iid_client_site)) {
        say("IOleClientSite");
    } else if (same_iid(iid, &k_iid_other)) {
        say("other");
    } else {
        say("iid ");
        say_hex(iid->Data1);
    }
}

static void query(IRichEditOle *ole, const IID *iid) {
    void *object = (void *)1;
    const HRESULT hr = ole->lpVtbl->QueryInterface(ole, iid, &object);
    line("  QueryInterface ");
    say_iid(iid);
    say(" -> ");
    say_hr(hr);
    if (object == NULL) {
        say(" null");
    } else if (object == (void *)ole) {
        say(" same");
    } else if (object == (void *)1) {
        say(" untouched");
    } else {
        say(" other");
    }
    if (hr == S_OK && object != NULL) {
        say(" release ");
        say_int((long)((IRichEditOle *)object)->lpVtbl->Release((IRichEditOle *)object));
    }
}

static void get_object(IRichEditOle *ole, LONG iob, LONG cp, DWORD size, DWORD flags) {
    REOBJECT reo;
    unsigned char *b = (unsigned char *)&reo;
    for (unsigned i = 0; i < sizeof reo; ++i) {
        b[i] = 0x5a;
    }
    reo.cbStruct = size;
    reo.cp = cp;
    const HRESULT hr = ole->lpVtbl->GetObject(ole, iob, &reo, flags);
    line("  GetObject ");
    say_int(iob);
    say(" cp ");
    say_int(cp);
    say(" size ");
    say_int((long)size);
    say(" flags ");
    say_hex(flags);
    say(" -> ");
    say_hr(hr);
    say(" cp ");
    say_hex((unsigned long)reo.cp);
}

static void rich_ole(void) {
    line("ole");
    rich(WM_SETTEXT, 0, (LPARAM)W("Some text"));
    line("  EM_GETOLEINTERFACE null -> ");
    say_int((long)rich(EM_GETOLEINTERFACE, 0, 0));
    IRichEditOle *ole = NULL;
    line("  EM_GETOLEINTERFACE -> ");
    say_int((long)rich(EM_GETOLEINTERFACE, 0, (LPARAM)&ole));
    say(ole != NULL ? " object" : " null");
    if (ole == NULL) {
        return;
    }
    IRichEditOle *again = NULL;
    rich(EM_GETOLEINTERFACE, 0, (LPARAM)&again);
    line("  again ");
    say(again == ole ? "same" : "other");
    line("  AddRef ");
    say_int((long)ole->lpVtbl->AddRef(ole));
    line("  Release ");
    say_int((long)ole->lpVtbl->Release(ole));
    line("  Release ");
    say_int((long)again->lpVtbl->Release(again));

    query(ole, &k_iid_unknown);
    query(ole, &k_iid_rich_ole);
    query(ole, &k_iid_callback);
    query(ole, &k_iid_client_site);
    query(ole, &k_iid_other);

    line("  GetObjectCount ");
    say_int(ole->lpVtbl->GetObjectCount(ole));
    line("  GetLinkCount ");
    say_int(ole->lpVtbl->GetLinkCount(ole));
    get_object(ole, 0, 0, sizeof(REOBJECT), REO_GETOBJ_NO_INTERFACES);
    get_object(ole, 1, 0, sizeof(REOBJECT), REO_GETOBJ_ALL_INTERFACES);
    get_object(ole, -1, 0, sizeof(REOBJECT), REO_GETOBJ_NO_INTERFACES);
    get_object(ole, -2, 0, sizeof(REOBJECT), REO_GETOBJ_NO_INTERFACES);
    get_object(ole, -2, 3, sizeof(REOBJECT), REO_GETOBJ_POLEOBJ);
    get_object(ole, 0, 0, 0, REO_GETOBJ_NO_INTERFACES);

    line("  SetHostNames ");
    say_hr(ole->lpVtbl->SetHostNames(ole, "WordPad", "Document"));
    line("  SetLinkAvailable ");
    say_hr(ole->lpVtbl->SetLinkAvailable(ole, 0, TRUE));
    line("  SetDvaspect ");
    say_hr(ole->lpVtbl->SetDvaspect(ole, 0, 1));
    line("  HandsOffStorage ");
    say_hr(ole->lpVtbl->HandsOffStorage(ole, 0));
    line("  SaveCompleted ");
    say_hr(ole->lpVtbl->SaveCompleted(ole, 0, NULL));
    line("  InPlaceDeactivate ");
    say_hr(ole->lpVtbl->InPlaceDeactivate(ole));
    line("  ContextSensitiveHelp ");
    say_hr(ole->lpVtbl->ContextSensitiveHelp(ole, FALSE));

    void *site = (void *)1;
    line("  GetClientSite ");
    say_hr(ole->lpVtbl->GetClientSite(ole, &site));
    say(site == NULL ? " null" : site == (void *)1 ? " untouched" : " object");
    if (site != NULL && site != (void *)1) {
        say(" release ");
        say_int((long)((IRichEditOle *)site)->lpVtbl->Release((IRichEditOle *)site));
    }

    /* A reference kept past the window's end. */
    line("  destroy, then");
    DestroyWindow(g_rich);
    g_rich = make_rich();
    line("  GetObjectCount ");
    say_int(ole->lpVtbl->GetObjectCount(ole));
    line("  SetHostNames ");
    say_hr(ole->lpVtbl->SetHostNames(ole, "WordPad", "Document"));
    line("  Release ");
    say_int((long)ole->lpVtbl->Release(ole));
}

/* ---- IRichEditOleCallback ----------------------------------------------------------------- */

typedef struct logging_callback {
    IRichEditOleCallback iface;
    LONG refs;
} logging_callback;

static logging_callback g_callback;

static void heard(const char *name) {
    line("  callback ");
    say(name);
}

static HRESULT WINAPI cb_query(IRichEditOleCallback *self, REFIID riid, void **object) {
    heard("QueryInterface ");
    say_iid(riid);
    if (same_iid(riid, &k_iid_unknown) || same_iid(riid, &k_iid_callback)) {
        *object = self;
        self->lpVtbl->AddRef(self);
        return S_OK;
    }
    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI cb_add_ref(IRichEditOleCallback *self) {
    (void)self;
    return (ULONG)++g_callback.refs;
}

static ULONG WINAPI cb_release(IRichEditOleCallback *self) {
    (void)self;
    return (ULONG)--g_callback.refs;
}

static HRESULT WINAPI cb_get_new_storage(IRichEditOleCallback *self, void **storage) {
    (void)self;
    heard("GetNewStorage");
    *storage = NULL;
    return E_NOTIMPL;
}

static HRESULT WINAPI cb_get_in_place_context(IRichEditOleCallback *self, void **frame, void **document,
                                              void *info) {
    (void)self;
    (void)frame;
    (void)document;
    (void)info;
    heard("GetInPlaceContext");
    return E_NOTIMPL;
}

static HRESULT WINAPI cb_show_container_ui(IRichEditOleCallback *self, BOOL show) {
    (void)self;
    heard("ShowContainerUI ");
    say_int(show);
    return S_OK;
}

static HRESULT WINAPI cb_query_insert_object(IRichEditOleCallback *self, CLSID *clsid, void *storage, LONG cp) {
    (void)self;
    (void)clsid;
    (void)storage;
    heard("QueryInsertObject cp ");
    say_int(cp);
    return S_OK;
}

static HRESULT WINAPI cb_delete_object(IRichEditOleCallback *self, void *object) {
    (void)self;
    (void)object;
    heard("DeleteObject");
    return S_OK;
}

/* What QueryAcceptData answers: 0 accepts, 1 answers S_FALSE, 2 fails, 3
 * asks for plain text. */
static int g_accept;
static int g_probe_data; /* QueryAcceptData asks the data object */

static void probe_format(IDataObject *data, CLIPFORMAT cf, const char *name, DWORD tymed) {
    FORMATETC f = {cf, NULL, DVASPECT_CONTENT, -1, tymed};
    line("    QueryGetData ");
    say(name);
    say(" tymed ");
    say_int((long)tymed);
    say(" -> ");
    say_hr(data->lpVtbl->QueryGetData(data, &f));
}

static void probe_data(IDataObject *data) {
    const CLIPFORMAT rtf = (CLIPFORMAT)RegisterClipboardFormatW(W("Rich Text Format"));
    probe_format(data, CF_UNICODETEXT, "CF_UNICODETEXT", TYMED_HGLOBAL);
    probe_format(data, CF_TEXT, "CF_TEXT", TYMED_HGLOBAL);
    probe_format(data, rtf, "RTF", TYMED_HGLOBAL);
    probe_format(data, CF_BITMAP, "CF_BITMAP", TYMED_HGLOBAL);
    FORMATETC f = {CF_UNICODETEXT, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM m = {0, NULL, NULL};
    const HRESULT hr = data->lpVtbl->GetData(data, &f, &m);
    line("    GetData CF_UNICODETEXT -> ");
    say_hr(hr);
    if (hr == S_OK) {
        say(" tymed ");
        say_int((long)m.tymed);
        say(m.pUnkForRelease != NULL ? " owner" : " no owner");
        const WCHAR *text = GlobalLock(m.hGlobal);
        if (text != NULL) {
            say(" ");
            say_text(text, wlen(text));
            GlobalUnlock(m.hGlobal);
        }
        if (m.pUnkForRelease != NULL) {
            ((IDataObject *)m.pUnkForRelease)->lpVtbl->Release((IDataObject *)m.pUnkForRelease);
        } else {
            GlobalFree(m.hGlobal);
        }
    }
}

static HRESULT WINAPI cb_query_accept_data(IRichEditOleCallback *self, void *data, CLIPFORMAT *format, DWORD reco,
                                           BOOL really, HGLOBAL picture) {
    (void)self;
    heard("QueryAcceptData data ");
    say(data != NULL ? "yes" : "no");
    say(" format ");
    say_hex(format != NULL ? *format : 0xffffffffu);
    say(" reco ");
    say_int((long)reco);
    say(" really ");
    say_int(really);
    say(" picture ");
    say(picture != NULL ? "yes" : "no");
    if (data != NULL && g_probe_data) {
        probe_data((IDataObject *)data);
    }
    switch (g_accept) {
    case 1: return S_FALSE;
    case 2: return E_FAIL;
    case 3:
        if (format != NULL) {
            *format = CF_UNICODETEXT;
        }
        return S_OK;
    default: return S_OK;
    }
}

static HRESULT WINAPI cb_context_help(IRichEditOleCallback *self, BOOL enter) {
    (void)self;
    heard("ContextSensitiveHelp ");
    say_int(enter);
    return S_OK;
}

static HRESULT WINAPI cb_get_clipboard_data(IRichEditOleCallback *self, CHARRANGE *range, DWORD reco, void **data) {
    (void)self;
    heard("GetClipboardData ");
    if (range != NULL) {
        say_int(range->cpMin);
        say("-");
        say_int(range->cpMax);
    }
    say(" reco ");
    say_int((long)reco);
    if (data != NULL) {
        *data = NULL;
    }
    return E_NOTIMPL;
}

static HRESULT WINAPI cb_get_drag_drop_effect(IRichEditOleCallback *self, BOOL drag, DWORD keys, DWORD *effect) {
    (void)self;
    heard("GetDragDropEffect drag ");
    say_int(drag);
    say(" keys ");
    say_hex(keys);
    say(" effect ");
    say_hex(effect != NULL ? *effect : 0xffffffffu);
    return S_OK;
}

static HRESULT WINAPI cb_get_context_menu(IRichEditOleCallback *self, WORD seltype, void *object, CHARRANGE *range,
                                          HMENU *menu) {
    (void)self;
    heard("GetContextMenu type ");
    say_hex(seltype);
    say(" object ");
    say(object != NULL ? "yes" : "no");
    if (range != NULL) {
        say(" range ");
        say_int(range->cpMin);
        say("-");
        say_int(range->cpMax);
    }
    if (menu != NULL) {
        *menu = NULL;
    }
    return S_OK;
}

static const IRichEditOleCallbackVtbl k_callback_vtbl = {
    cb_query,
    cb_add_ref,
    cb_release,
    cb_get_new_storage,
    cb_get_in_place_context,
    cb_show_container_ui,
    cb_query_insert_object,
    cb_delete_object,
    cb_query_accept_data,
    cb_context_help,
    cb_get_clipboard_data,
    cb_get_drag_drop_effect,
    cb_get_context_menu,
};

static void say_refs(void) {
    say(" refs ");
    say_int(g_callback.refs);
}

static void set_callback(IRichEditOleCallback *cb) {
    line("  EM_SETOLECALLBACK ");
    say(cb != NULL ? "callback" : "null");
    say(" -> ");
    say_int((long)rich(EM_SETOLECALLBACK, 0, (LPARAM)cb));
    say_refs();
}

static void say_answer(LRESULT r) {
    line("  -> ");
    say_int((long)r);
}

/* Whether the character pasted at cp is bold. */
static void say_pasted_bold(LONG cp) {
    CHARRANGE one = {cp, cp + 1};
    rich(EM_EXSETSEL, 0, (LPARAM)&one);
    CHARFORMAT2W cf = {0};
    cf.cbSize = sizeof cf;
    rich(EM_GETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
    line("  pasted bold ");
    say_int((cf.dwEffects & CFE_BOLD) != 0);
}

static void step(const char *what) {
    line(" ");
    say(what);
}

static const char k_object_rtf[] =
    "{\\rtf1 before {\\object\\objemb{\\*\\objclass Paint.Picture}\\objw100\\objh100"
    "{\\*\\objdata 0105}{\\result shown}} after}";

/* A 2 by 2 DIB: the control asks for a storage to keep it in. */
static const char k_pict_rtf[] =
    "{\\rtf1 a{\\pict\\dibitmap0\\picw53\\pich53\\picwgoal600\\pichgoal300 "
    "28000000020000000200000001001800000000001000000000000000000000000000000000000000"
    "ff000000ff0000000000ffffffff0000}b}";

static DWORD CALLBACK read_rtf(DWORD_PTR cookie, LPBYTE buffer, LONG cb, LONG *done) {
    const char **at = (const char **)cookie;
    LONG n = 0;
    while (n < cb && (*at)[n] != 0) {
        buffer[n] = (BYTE)(*at)[n];
        ++n;
    }
    *at += n;
    *done = n;
    return 0;
}

static void callback(void) {
    line("callback");
    g_callback.iface.lpVtbl = &k_callback_vtbl;
    g_callback.refs = 1;
    rich(WM_SETTEXT, 0, (LPARAM)W("Hello world\r\nsecond line"));
    step("right button, no callback");
    rich(WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(20, 8));
    rich(WM_RBUTTONUP, 0, MAKELPARAM(20, 8));
    pump();
    say_selection();
    step("EM_CANPASTE 0, no callback");
    say_answer(rich(EM_CANPASTE, 0, 0));
    set_callback(&g_callback.iface);
    set_callback(&g_callback.iface);
    set_callback(NULL);
    set_callback(&g_callback.iface);

    step("focus");
    SetFocus(g_rich);
    pump();
    step("unfocus");
    SetFocus(g_main);
    pump();
    SetFocus(g_rich);
    pump();

    step("copy");
    CHARRANGE word = {0, 5};
    rich(EM_EXSETSEL, 0, (LPARAM)&word);
    rich(WM_COPY, 0, 0);
    step("cut");
    CHARRANGE second = {6, 11};
    rich(EM_EXSETSEL, 0, (LPARAM)&second);
    rich(WM_CUT, 0, 0);
    show_text();
    step("paste");
    rich(WM_PASTE, 0, 0);
    show_text();
    step("EM_CANPASTE 0");
    say_answer(rich(EM_CANPASTE, 0, 0));
    step("EM_CANPASTE CF_UNICODETEXT");
    say_answer(rich(EM_CANPASTE, CF_UNICODETEXT, 0));
    step("EM_CANPASTE CF_BITMAP");
    say_answer(rich(EM_CANPASTE, CF_BITMAP, 0));
    step("EM_PASTESPECIAL CF_UNICODETEXT");
    say_answer(rich(EM_PASTESPECIAL, CF_UNICODETEXT, 0));
    show_text();

    /* A bold word on the clipboard, pasted as the callback answers. */
    rich(WM_SETTEXT, 0, (LPARAM)W("bold plain"));
    CHARRANGE bold = {0, 4};
    rich(EM_EXSETSEL, 0, (LPARAM)&bold);
    CHARFORMAT2W cf = {0};
    cf.cbSize = sizeof cf;
    cf.dwMask = CFM_BOLD;
    cf.dwEffects = CFE_BOLD;
    rich(EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
    rich(WM_COPY, 0, 0);
    g_probe_data = 1;
    for (g_accept = 0; g_accept < 4; ++g_accept) {
        step("paste, answering ");
        say_int(g_accept);
        /* The same text each time, pasted at its end, after "plain". */
        rich(WM_SETTEXT, 0, (LPARAM)W("bold plain"));
        rich(EM_EXSETSEL, 0, (LPARAM)&bold);
        rich(EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
        CHARRANGE at_plain = {10, 10};
        rich(EM_EXSETSEL, 0, (LPARAM)&at_plain);
        CHARRANGE before;
        rich(EM_EXGETSEL, 0, (LPARAM)&before);
        rich(WM_PASTE, 0, 0);
        show_text();
        say_pasted_bold(before.cpMin);
        g_probe_data = 0;
    }
    g_accept = 0;

    step("right button");
    rich(WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(20, 8));
    rich(WM_RBUTTONUP, 0, MAKELPARAM(20, 8));
    pump();
    say_selection();
    step("WM_CONTEXTMENU");
    rich(WM_CONTEXTMENU, (WPARAM)g_rich, MAKELPARAM(60, 60));
    pump();

    step("object");
    const char *at = k_object_rtf;
    EDITSTREAM es = {(DWORD_PTR)&at, 0, read_rtf};
    say_answer(rich(EM_STREAMIN, SF_RTF, (LPARAM)&es));
    show_text();

    step("picture");
    at = k_pict_rtf;
    say_answer(rich(EM_STREAMIN, SF_RTF, (LPARAM)&es));
    show_text();

    step("ole");
    IRichEditOle *ole = NULL;
    rich(EM_GETOLEINTERFACE, 0, (LPARAM)&ole);
    if (ole != NULL) {
        line("  GetObjectCount ");
        say_int(ole->lpVtbl->GetObjectCount(ole));
        void *site = NULL;
        line("  GetClientSite ");
        say_hr(ole->lpVtbl->GetClientSite(ole, &site));
        if (site != NULL) {
            ((IRichEditOle *)site)->lpVtbl->Release((IRichEditOle *)site);
        }
        ole->lpVtbl->Release(ole);
    }
    say_refs();

    step("destroy");
    DestroyWindow(g_rich);
    pump();
    line(" ");
    say_refs();
    g_rich = make_rich();
}

/* ---- Setting up ---------------------------------------------------------------------------- */

static void make_main(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = g_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = W("RichFindFixture");
    RegisterClassW(&wc);
    RECT frame = {0, 0, CLIENT_WIDTH, CLIENT_HEIGHT};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&frame, style, FALSE);
    g_main = CreateWindowExW(0, W("RichFindFixture"), W("richfind"), style, 40, 40, frame.right - frame.left,
                             frame.bottom - frame.top, NULL, NULL, g_instance, NULL);
}

/* With the argument "ole", OLE is initialized first, through ole32.dll
 * found at run time so that the image imports the same DLLs either way. */
static void initialize_ole(void) {
    const WCHAR *c = GetCommandLineW();
    for (int i = 0; c[i] != 0; ++i) {
        if (c[i] == ' ' && c[i + 1] == 'o' && c[i + 2] == 'l' && c[i + 3] == 'e' && (c[i + 4] == ' ' || c[i + 4] == 0)) {
            typedef HRESULT(WINAPI * initialize)(void *reserved);
            const initialize init = (initialize)GetProcAddress(LoadLibraryW(W("ole32.dll")), "OleInitialize");
            say("OleInitialize ");
            say_hr(init != NULL ? init(NULL) : (HRESULT)0x8007007fL);
            say("\r\n");
            return;
        }
    }
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    initialize_ole();
    say("richfind.exe: msftedit.dll ");
    say(LoadLibraryW(W("msftedit.dll")) != NULL ? "loaded" : "missing");
    make_main();
    g_rich = make_rich();
    say(" ");
    say(g_rich != NULL ? "made" : "failed");
    if (g_rich == NULL) {
        ExitProcess(1);
    }
    ShowWindow(g_main, SW_SHOWNORMAL);
    UpdateWindow(g_main);
    pump();
    rich(EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_SELCHANGE);
    /* What the clipboard holds decides what EM_CANPASTE answers: nothing,
     * whatever ran before. */
    if (OpenClipboard(g_main)) {
        EmptyClipboard();
        CloseClipboard();
    }
    g_log = 1;

    finding();
    pump();
    replacing();
    pump();
    g_log = 0;
    rich_ole();
    pump();
    rich(EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_SELCHANGE);
    g_log = 1;
    callback();
    pump();

    g_log = 0;
    line("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
