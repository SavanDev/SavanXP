/*
 * filedlg.exe -- The WP8e fixture of the Open and Save As dialogs
 * (WIN32_WORDPAD_ROADMAP.md, WP8): GetOpenFileNameW, GetSaveFileNameW and
 * GetFileTitleW from comdlg32.dll, Microsoft's on Windows XP and SSW's here,
 * asked what MFC's CFileDialog and WordPad's Open and Save As ask of them.
 *
 * It makes a folder of its own next to itself and drives the dialogs inside
 * it from their hook: the hook posts itself a message once the dialog is up
 * and runs each case's steps when it arrives, inside the dialog's own loop.
 * Paths are written with that folder as <base>, since its drive differs
 * between the systems. Window handles are never written.
 */
#include <windows.h>
#include <commdlg.h>
#include <commctrl.h>

#include "../kernel/print.h"

DECLSPEC_IMPORT int WINAPI lstrcmpiW(LPCWSTR a, LPCWSTR b);

#define W(s) ((const WCHAR *)L##s)

#define WM_STEP (WM_APP + 1)
#ifndef LVM_GETITEMCOUNT
#define LVM_GETITEMCOUNT 0x1004
#endif
#ifndef LVM_GETITEMTEXTW
#define LVM_GETITEMTEXTW 0x1073
#endif
#define LVM_SETITEMSTATE_ 0x102B
#define LVNI_FOCUSED_ 0x0001
#define LVNI_SELECTED_ 0x0002
#define LVIS_FOCUSED_ 0x0001
#define LVIS_SELECTED_ 0x0002
#define LVM_GETNEXTITEM_ 0x100C
#define LVM_GETVIEW_ 0x108F
#define LVM_GETEXSTYLE_ 0x1037

static HINSTANCE g_instance;
static HWND g_main;
static HWND g_hook;   /* the hook's dialog, a child of the common dialog */
static HWND g_dialog; /* the common dialog */
static OPENFILENAMEW g_ofn;
static WCHAR g_file[260];
static WCHAR g_title[64];
static WCHAR g_base[260];
static WCHAR g_home[260];
static int g_base_length;
static UINT_PTR g_timer;
static void (*g_steps)(void);
static int g_step_count;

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

static void copy_text(WCHAR *to, const char *from) {
    int i = 0;
    for (; from[i] != 0; ++i) {
        to[i] = (WCHAR)from[i];
    }
    to[i] = 0;
}

static WCHAR lower(WCHAR c) {
    return c >= 'A' && c <= 'Z' ? (WCHAR)(c + 32) : c;
}

static int starts_with(const WCHAR *text, const char *prefix) {
    for (int i = 0; prefix[i] != 0; ++i) {
        if (text[i] != (WCHAR)prefix[i]) {
            return 0;
        }
    }
    return 1;
}

/* A text with every spelling of the fixture's folder written as <base>. */
static void say_path(const WCHAR *text) {
    WCHAR out[600];
    int n = 0;
    for (int i = 0; text[i] != 0 && n < 590;) {
        int k = 0;
        while (k < g_base_length && text[i + k] != 0 && lower(text[i + k]) == lower(g_base[k])) {
            ++k;
        }
        if (g_base_length > 0 && k == g_base_length) {
            const char *tag = "<base>";
            for (int t = 0; tag[t] != 0; ++t) {
                out[n++] = (WCHAR)tag[t];
            }
            i += k;
        } else {
            out[n++] = text[i++];
        }
    }
    out[n] = 0;
    say_w(out);
}

/* A list's item, with a drive's own name, "Local Disk (E:)", written as
 * <drive>: the drives differ between the systems. */
static void say_item(const WCHAR *t) {
    for (int i = 0; t[i] != 0; ++i) {
        if (t[i] == '(' && t[i + 1] != 0 && t[i + 2] == ':' && t[i + 3] == ')') {
            say("[<drive>]");
            return;
        }
    }
    say_path(t);
}

static void say_class(HWND h) {
    WCHAR name[64];
    name[0] = 0;
    GetClassNameW(h, name, 64);
    say_w(name);
}

static void say_text(HWND h) {
    WCHAR text[300];
    text[0] = 0;
    GetWindowTextW(h, text, 300);
    say(" ");
    say_path(text);
}

static void say_cd_error(void) {
    say(" error ");
    say_hex(CommDlgExtendedError());
}

/* ---- Windows ------------------------------------------------------------------------------- */

static void say_rect_in(HWND child, HWND parent) {
    RECT r;
    GetWindowRect(child, &r);
    POINT a = {r.left, r.top};
    POINT b = {r.right, r.bottom};
    ScreenToClient(parent, &a);
    ScreenToClient(parent, &b);
    say(" at ");
    say_int(a.x);
    say(",");
    say_int(a.y);
    say(",");
    say_int(b.x);
    say(",");
    say_int(b.y);
}

static int is_drive_name(const WCHAR *t) {
    for (int i = 0; t[i] != 0; ++i) {
        if (t[i] == '(' && t[i + 1] != 0 && t[i + 2] == ':' && t[i + 3] == ')') {
            return 1;
        }
    }
    return 0;
}

/* Look in's items: those before the drive, the drive, then the fixture's
 * folder and those below it; the folders between, which differ between
 * the systems, are left out. */
static void say_look(HWND h, const char *indent) {
    const int n = (int)SendMessageW(h, CB_GETCOUNT, 0, 0);
    const int selected = (int)SendMessageW(h, CB_GETCURSEL, 0, 0);
    const WCHAR *base_name = g_base + g_base_length;
    while (base_name > g_base && base_name[-1] != '\\') {
        --base_name;
    }
    say(indent);
    say("look in");
    int state = 0; /* 0 before the drive, 1 between, 2 from the base */
    for (int i = 0; i < n && i < 40; ++i) {
        WCHAR t[300];
        t[0] = 0;
        if (SendMessageW(h, CB_GETLBTEXTLEN, (WPARAM)i, 0) < 299) {
            SendMessageW(h, CB_GETLBTEXT, (WPARAM)i, (LPARAM)t);
        }
        if (state == 1 && lstrcmpiW(t, base_name) == 0) {
            state = 2;
        }
        if (state != 1) {
            say(" ");
            say_item(t);
            if (i == selected) {
                say("*");
            }
        }
        if (state == 0 && is_drive_name(t)) {
            state = 1;
        }
    }
}

static void say_items(HWND h, const WCHAR *cls, const char *indent) {
    if (GetDlgCtrlID(h) == cmb2) {
        say_look(h, indent);
    } else if (starts_with(cls, "ComboBox") && !starts_with(cls, "ComboBoxEx")) {
        const int n = (int)SendMessageW(h, CB_GETCOUNT, 0, 0);
        const DWORD style = (DWORD)GetWindowLongW(h, GWL_STYLE);
        say(indent);
        say("items ");
        say_int(n);
        say(" selected ");
        say_int((long)SendMessageW(h, CB_GETCURSEL, 0, 0));
        if ((style & (CBS_OWNERDRAWFIXED | CBS_OWNERDRAWVARIABLE)) == 0 || (style & CBS_HASSTRINGS) != 0) {
            for (int i = 0; i < n && i < 40; ++i) {
                WCHAR t[300];
                t[0] = 0;
                if (SendMessageW(h, CB_GETLBTEXTLEN, (WPARAM)i, 0) < 299) {
                    SendMessageW(h, CB_GETLBTEXT, (WPARAM)i, (LPARAM)t);
                }
                say(" ");
                say_item(t);
            }
        }
    } else if (starts_with(cls, "SysListView32")) {
        const int n = (int)SendMessageW(h, LVM_GETITEMCOUNT, 0, 0);
        say(indent);
        say("view ");
        say_int((long)SendMessageW(h, LVM_GETVIEW_, 0, 0));
        say(" selected ");
        say_int((long)SendMessageW(h, LVM_GETNEXTITEM_, (WPARAM)-1, LVNI_SELECTED_));
        say(" focused ");
        say_int((long)SendMessageW(h, LVM_GETNEXTITEM_, (WPARAM)-1, LVNI_FOCUSED_));
        say(" items ");
        say_int(n);
        for (int i = 0; i < n && i < 40; ++i) {
            struct {
                UINT mask;
                int iItem, iSubItem;
                UINT state, stateMask;
                LPWSTR pszText;
                int cchTextMax, iImage;
                LPARAM lParam;
                int iIndent;
            } item;
            WCHAR t[300];
            memset(&item, 0, sizeof item);
            t[0] = 0;
            item.iSubItem = 0;
            item.pszText = t;
            item.cchTextMax = 300;
            SendMessageW(h, LVM_GETITEMTEXTW, (WPARAM)i, (LPARAM)&item);
            say(" ");
            say_path(t);
        }
    } else if (starts_with(cls, "ToolbarWindow32")) {
        say(indent);
        const int n = (int)SendMessageW(h, TB_BUTTONCOUNT, 0, 0);
        say("buttons ");
        say_int(n);
        for (int i = 0; i < n; ++i) {
            TBBUTTON b;
            memset(&b, 0, sizeof b);
            SendMessageW(h, TB_GETBUTTON, (WPARAM)i, (LPARAM)&b);
            say(" (");
            say_int(b.idCommand);
            say(" image ");
            say_int(b.iBitmap);
            say(" state ");
            say_hex(b.fsState);
            say(" style ");
            say_hex(b.fsStyle);
            say(")");
        }
    }
}

static void say_tree(HWND parent, HWND origin, int depth) {
    for (HWND ch = GetWindow(parent, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
        WCHAR cls[64];
        cls[0] = 0;
        GetClassNameW(ch, cls, 64);
        say("\r\n");
        for (int i = 0; i < depth; ++i) {
            say("  ");
        }
        say_w(cls);
        say(" id ");
        say_hex((unsigned long)GetDlgCtrlID(ch));
        say_rect_in(ch, origin);
        say(IsWindowVisible(ch) ? " visible" : " hidden");
        say(IsWindowEnabled(ch) ? " enabled" : " disabled");
        say(" style ");
        say_hex((unsigned long)GetWindowLongW(ch, GWL_STYLE));
        say(" ex ");
        say_hex((unsigned long)GetWindowLongW(ch, GWL_EXSTYLE));
        say_text(ch);
        say_items(ch, cls, "\r\n      ");
        if (depth < 5) {
            say_tree(ch, origin, depth + 1);
        }
    }
}

static void say_dialog(void) {
    RECT r;
    GetClientRect(g_dialog, &r);
    nl("    dialog ");
    say_class(g_dialog);
    say_text(g_dialog);
    say(" client ");
    say_int(r.right);
    say("x");
    say_int(r.bottom);
    say(" style ");
    say_hex((unsigned long)GetWindowLongW(g_dialog, GWL_STYLE));
    say(" ex ");
    say_hex((unsigned long)GetWindowLongW(g_dialog, GWL_EXSTYLE));
    say(" owner main ");
    say_yes(GetWindow(g_dialog, GW_OWNER) == g_main);
    say_tree(g_dialog, g_dialog, 3);
    HWND focus = GetFocus();
    nl("    focus ");
    if (focus == NULL) {
        say("none");
    } else {
        say_class(focus);
        say(" id ");
        say_hex((unsigned long)GetDlgCtrlID(focus));
        if (GetDlgCtrlID(focus) == 0x480) {
            DWORD from = 0;
            DWORD to = 0;
            SendMessageW(focus, EM_GETSEL, (WPARAM)&from, (LPARAM)&to);
            say(" sel ");
            say_int((long)from);
            say("-");
            say_int((long)to);
        }
    }
}

/* A length or an offset in a path that starts with the fixture's folder,
 * as base+n: the folder's own length differs between the systems. */
static void say_in_base(long n) {
    say("base+");
    say_int(n - g_base_length);
}

/* What the CDM_ messages answer: the length asked with no room, then the
 * text, then with room for three characters. */
static void ask(UINT msg, const char *name) {
    WCHAR t[300];
    const int path = msg != CDM_GETSPEC;
    void (*say_length)(long) = path ? say_in_base : say_int;
    nl("    ");
    say(name);
    say(" ");
    const LRESULT need = SendMessageW(g_dialog, msg, 0, 0);
    say_length((long)need);
    t[0] = 0;
    const LRESULT got = SendMessageW(g_dialog, msg, 300, (LPARAM)t);
    say(" ");
    say_length((long)got);
    say(" ");
    say_path(t);
    WCHAR small[4] = {'#', '#', '#', 0};
    const LRESULT got3 = SendMessageW(g_dialog, msg, 3, (LPARAM)small);
    say(" small ");
    say_length((long)got3);
    say(" ");
    say_hex(small[0]);
    say(" ");
    say_hex(small[2]);
}

static void ask_all(void) {
    ask(CDM_GETFOLDERPATH, "CDM_GETFOLDERPATH");
    ask(CDM_GETSPEC, "CDM_GETSPEC");
    ask(CDM_GETFILEPATH, "CDM_GETFILEPATH");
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

/* comdlg32's own templates, which a program's own template sits inside. */
static void resources(void) {
    static const int ids[] = {NEWFILEOPENORD};
    nl("resource");
    HMODULE comdlg = GetModuleHandleW(W("comdlg32.dll"));
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; ++i) {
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

/* ---- Driving ------------------------------------------------------------------------------- */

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
    HWND first = NULL;
    for (HWND ch = GetWindow(box, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
        WCHAR name[16];
        name[0] = 0;
        GetClassNameW(ch, name, 16);
        nl("      ");
        say_w(name);
        say(" ");
        say_int(GetDlgCtrlID(ch));
        say(" style ");
        say_hex((unsigned long)GetWindowLongW(ch, GWL_STYLE));
        if (starts_with(name, "Button")) {
            say_text(ch);
            if (first == NULL) {
                first = ch;
            }
        }
    }
    if (first != NULL) {
        SendMessageW(first, BM_CLICK, 0, 0);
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

static void type_name(const char *text) {
    nl("  type ");
    say(text);
    WCHAR w[100];
    copy_text(w, text);
    HWND e = GetDlgItem(g_dialog, edt1);
    SetWindowTextW(e != NULL ? e : GetDlgItem(g_dialog, cmb13), w);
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
    if (IsWindow(g_dialog)) {
        disarm_box();
    }
}

/* The next type: the list dropped, Down, Enter, as the keyboard picks it. */
static void next_type(void) {
    nl("  type list dropped, Down, Enter");
    HWND c = GetDlgItem(g_dialog, cmb1);
    SendMessageW(c, CB_SHOWDROPDOWN, TRUE, 0);
    SendMessageW(c, WM_KEYDOWN, VK_DOWN, 0);
    SendMessageW(c, WM_KEYDOWN, VK_RETURN, 0);
    nl("    dropped ");
    say_yes((int)SendMessageW(c, CB_GETDROPPEDSTATE, 0, 0));
    nl("    index ");
    say_int((long)g_ofn.nFilterIndex);
}

static void say_name(void) {
    WCHAR t[100];
    t[0] = 0;
    GetDlgItemTextW(g_dialog, edt1, t, 100);
    nl("    name ");
    say_path(t);
    nl("    ok ");
    say_text(GetDlgItem(g_dialog, IDOK));
}


static const char *cdn_name(UINT code) {
    switch (code) {
    case CDN_INITDONE:
        return "CDN_INITDONE";
    case CDN_SELCHANGE:
        return "CDN_SELCHANGE";
    case CDN_FOLDERCHANGE:
        return "CDN_FOLDERCHANGE";
    case CDN_SHAREVIOLATION:
        return "CDN_SHAREVIOLATION";
    case CDN_HELP:
        return "CDN_HELP";
    case CDN_FILEOK:
        return "CDN_FILEOK";
    case CDN_TYPECHANGE:
        return "CDN_TYPECHANGE";
    case CDN_INCLUDEITEM:
        return "CDN_INCLUDEITEM";
    default:
        return NULL;
    }
}

static UINT_PTR CALLBACK hook(HWND h, UINT msg, WPARAM w, LPARAM l) {
    (void)w;
    switch (msg) {
    case WM_INITDIALOG: {
        const OPENFILENAMEW *ofn = (const OPENFILENAMEW *)l;
        g_hook = h;
        g_dialog = GetParent(h);
        nl("    hook WM_INITDIALOG the struct ");
        say_yes(ofn == &g_ofn);
        say(" parent visible ");
        say_yes(IsWindowVisible(g_dialog));
        say(" id ");
        say_hex((unsigned long)GetDlgCtrlID(h));
        say(" style ");
        say_hex((unsigned long)GetWindowLongW(h, GWL_STYLE));
        return TRUE;
    }
    case WM_NOTIFY: {
        const OFNOTIFYW *n = (const OFNOTIFYW *)l;
        const char *name = cdn_name(n->hdr.code);
        if (name == NULL) {
            return FALSE;
        }
        nl("    hook ");
        say(name);
        say(" from dialog ");
        say_yes(n->hdr.hwndFrom == g_dialog);
        say(" id ");
        say_int((long)n->hdr.idFrom);
        say(" struct ");
        say_yes(n->lpOFN == &g_ofn);
        say(" index ");
        say_int((long)g_ofn.nFilterIndex);
        if (n->pszFile != NULL) {
            say(" file ");
            say_path(n->pszFile);
        }
        if (n->hdr.code == CDN_INITDONE) {
            PostMessageW(h, WM_STEP, 0, 0);
        }
        if (n->hdr.code == CDN_FOLDERCHANGE || n->hdr.code == CDN_FILEOK) {
            ask(CDM_GETFOLDERPATH, "CDM_GETFOLDERPATH");
            ask(CDM_GETSPEC, "CDM_GETSPEC");
        }
        return FALSE;
    }
    case WM_STEP:
        nl("    hook step ");
        say_int(++g_step_count);
        say(" visible ");
        say_yes(IsWindowVisible(g_dialog));
        if (g_steps != NULL) {
            g_steps();
        }
        return TRUE;
    case WM_DESTROY:
        nl("    hook WM_DESTROY");
        return FALSE;
    default:
        return FALSE;
    }
}

static const WCHAR k_filter[] = L"Zzq files (*.zzq)\0*.zzq\0Zzr files (*.zzr)\0*.zzr\0All files (*.*)\0*.*\0";

static void prepare(DWORD flags, void (*steps)(void)) {
    memset(&g_ofn, 0, sizeof g_ofn);
    g_ofn.lStructSize = OPENFILENAME_SIZE_VERSION_400W;
    g_ofn.hwndOwner = g_main;
    g_ofn.hInstance = g_instance;
    g_ofn.lpstrFilter = (const WCHAR *)k_filter;
    g_ofn.nFilterIndex = 1;
    g_ofn.lpstrFile = g_file;
    g_ofn.nMaxFile = 260;
    g_ofn.lpstrFileTitle = g_title;
    g_ofn.nMaxFileTitle = 64;
    g_ofn.lpstrInitialDir = g_base;
    g_ofn.Flags = OFN_EXPLORER | OFN_ENABLEHOOK | flags;
    g_ofn.lpfnHook = hook;
    g_file[0] = 0;
    g_title[0] = 0;
    g_steps = steps;
    g_step_count = 0;
}

static void say_answer(BOOL ok) {
    nl("  returned ");
    say_int(ok);
    say_cd_error();
    nl("    file ");
    if (!ok && CommDlgExtendedError() == FNERR_BUFFERTOOSMALL) {
        /* Too small: the room needed is its first character. */
        say("needs base+");
        say_int((long)g_file[0] - g_base_length);
        say(" then ");
        say_path(g_file + 1);
    } else {
        say_path(g_file);
    }
    say(" title ");
    say_w(g_title);
    say(" offset ");
    if (g_ofn.nFileOffset != 0) {
        say_in_base(g_ofn.nFileOffset);
    } else {
        say_int(0);
    }
    say(" extension ");
    if (g_ofn.nFileExtension != 0) {
        say_in_base(g_ofn.nFileExtension);
    } else {
        say_int(0);
    }
    say(" index ");
    say_int((long)g_ofn.nFilterIndex);
    say(" flags ");
    say_hex(g_ofn.Flags);
}

/* ---- Cases --------------------------------------------------------------------------------- */

/* A dialog a case leaves open is cancelled after a while, and said so. */
static UINT_PTR g_guard;

static void CALLBACK guard_timer(HWND h, UINT msg, UINT_PTR id, DWORD time) {
    (void)h;
    (void)msg;
    (void)time;
    KillTimer(NULL, id);
    g_guard = 0;
    HWND d = g_dialog != NULL ? g_dialog : GetActiveWindow();
    if (d != NULL && d != g_main && IsWindow(d) && IsWindowEnabled(d)) {
        nl("  guard: still open, cancelled");
        PostMessageW(GetDlgItem(d, IDCANCEL), BM_CLICK, 0, 0);
    }
}

static void guarded_run(const char *label, int save) {
    nl(label);
    g_guard = SetTimer(NULL, 0, 8000, guard_timer);
    const BOOL ok = save ? GetSaveFileNameW(&g_ofn) : GetOpenFileNameW(&g_ofn);
    if (g_guard != 0) {
        KillTimer(NULL, g_guard);
        g_guard = 0;
    }
    say_answer(ok);
    g_dialog = NULL;
    WCHAR cwd[300];
    cwd[0] = 0;
    GetCurrentDirectoryW(300, cwd);
    nl("    current directory ");
    if (lstrcmpiW(cwd, g_home) == 0) {
        say("home");
    } else {
        say_path(cwd);
    }
    SetCurrentDirectoryW(g_home);
}

static void next_step(void) {
    PostMessageW(g_hook, WM_STEP, 0, 0);
}

static void say_list(void) {
    HWND view = GetDlgItem(g_dialog, lst2);
    HWND list = view != NULL ? GetWindow(view, GW_CHILD) : NULL;
    nl("    list");
    if (list == NULL) {
        say(" none");
        return;
    }
    say_items(list, W("SysListView32"), " ");
}

static void open_typed_steps(void) {
    say_dialog();
    say_list();
    ask_all();
    type_name("alpha.zzq");
    ask_all();
    click(IDOK, "Open");
}

static void say_toolbar(void) {
    nl("   ");
    say_items(GetDlgItem(g_dialog, stc1) != NULL ? GetWindow(GetDlgItem(g_dialog, stc1), GW_HWNDNEXT) : NULL,
              W("ToolbarWindow32"), " ");
}

static void open_folder_steps(void) {
    switch (g_step_count) {
    case 1:
        type_name("sub");
        click(IDOK, "Open");
        next_step();
        break;
    case 2:
        say_list();
        say_toolbar();
        say_look(GetDlgItem(g_dialog, cmb2), "\r\n    ");
        ask_all();
        type_name("inner.zzq");
        click(IDOK, "Open");
        break;
    }
}

static void open_missing_steps(void) {
    type_name("nosuch.zzq");
    click(IDOK, "Open");
    ask_all();
    click(IDCANCEL, "Cancel");
}

static void open_wild_steps(void) {
    switch (g_step_count) {
    case 1:
        type_name("*.zzr");
        click(IDOK, "Open");
        next_step();
        break;
    case 2:
        say_list();
        ask_all();
        type_name("al*");
        click(IDOK, "Open");
        next_step();
        break;
    case 3:
        say_list();
        click(IDCANCEL, "Cancel");
        break;
    }
}

static void open_type_steps(void) {
    switch (g_step_count) {
    case 1:
        next_type();
        next_step();
        break;
    case 2:
        say_list();
        ask_all();
        next_type();
        next_step();
        break;
    case 3:
        say_list();
        type_name("gamma.zzr");
        click(IDOK, "Open");
        break;
    }
}

static void open_initial_steps(void) {
    say_name();
    ask_all();
    click(IDOK, "Open");
}

static void save_over_steps(void) {
    say_dialog();
    ask_all();
    type_name("beta");
    ask_all();
    click(IDOK, "Save");
}

static void save_new_steps(void) {
    type_name("newfile");
    click(IDOK, "Save");
}

/* The type picked has one extension: a name typed without one takes the
 * type's, not lpstrDefExt (WordPad's "Text Document"). */
static void save_type_steps(void) {
    next_type();
    type_name("typed");
    click(IDOK, "Save");
}

/* The name the program gave is kept: only the type changes. */
static void save_named_type_steps(void) {
    next_type();
    click(IDOK, "Save");
}

/* What the dialog answers for a name shown without its extension. */
static void save_existing_asked_steps(void) {
    say_name();
    ask_all();
    next_type();
    ask_all();
    nl("  CDM_SETCONTROLTEXT edt1 alpha.zzr");
    SendMessageW(g_dialog, CDM_SETCONTROLTEXT, edt1, (LPARAM)W("alpha.zzr"));
    say_name();
    ask_all();
    click(IDCANCEL, "Cancel");
}

static void save_other_steps(void) {
    type_name("notes.zzr");
    click(IDOK, "Save");
}

static void save_template_steps(void) {
    say_dialog();
    nl("  CDM_HIDECONTROL chx1");
    SendMessageW(g_dialog, CDM_HIDECONTROL, chx1, 0);
    say(IsWindowVisible(GetDlgItem(g_dialog, chx1)) ? " visible" : " hidden");
    say(IsWindowEnabled(GetDlgItem(g_dialog, chx1)) ? " enabled" : " disabled");
    nl("  CDM_SETCONTROLTEXT IDOK");
    SendMessageW(g_dialog, CDM_SETCONTROLTEXT, IDOK, (LPARAM)W("Keep"));
    say_text(GetDlgItem(g_dialog, IDOK));
    nl("  CDM_SETCONTROLTEXT stc3");
    SendMessageW(g_dialog, CDM_SETCONTROLTEXT, stc3, (LPARAM)W("Name:"));
    nl("  CDM_SETDEFEXT txt");
    SendMessageW(g_dialog, CDM_SETDEFEXT, 0, (LPARAM)W("txt"));
    nl("    Keep ");
    say_text(GetDlgItem(g_dialog, IDOK));
    say(" name label");
    say_text(GetDlgItem(g_dialog, stc3));
    type_name("third");
    click(IDOK, "Keep");
}

static void cancel_steps(void) {
    click(IDCANCEL, "Cancel");
}

/* A name given in lpstrFile starts selected, so what is typed replaces
 * it (WordPad's "Documento"). */
static void save_named_steps(void) {
    HWND edit = GetDlgItem(g_dialog, 0x480);
    DWORD from = 0;
    DWORD to = 0;
    SendMessageW(edit, EM_GETSEL, (WPARAM)&from, (LPARAM)&to);
    nl("    name ");
    say_text(edit);
    say(" focused ");
    say_yes(GetFocus() == edit);
    say(" sel ");
    say_int((long)from);
    say("-");
    say_int((long)to);
    /* The type list opens on Down, as the extended UI has it. */
    HWND types = GetDlgItem(g_dialog, cmb1);
    nl("    types extended ui ");
    say_int((long)SendMessageW(types, CB_GETEXTENDEDUI, 0, 0));
    say(" look in ");
    say_int((long)SendMessageW(GetDlgItem(g_dialog, cmb2), CB_GETEXTENDEDUI, 0, 0));
    SendMessageW(types, WM_KEYDOWN, VK_DOWN, 0);
    nl("    Down: dropped ");
    say_yes((int)SendMessageW(types, CB_GETDROPPEDSTATE, 0, 0));
    say(" selected ");
    say_int((long)SendMessageW(types, CB_GETCURSEL, 0, 0));
    SendMessageW(types, WM_KEYDOWN, VK_ESCAPE, 0);
    nl("    Escape: dropped ");
    say_yes((int)SendMessageW(types, CB_GETDROPPEDSTATE, 0, 0));
    click(IDCANCEL, "Cancel");
}


static void errors(void) {
    nl("errors");
    prepare(0, NULL);
    g_ofn.lStructSize = 10;
    guarded_run("  size 10", 0);
    prepare(0, NULL);
    g_ofn.lpfnHook = NULL;
    guarded_run("  no hook", 0);
    prepare(0, NULL);
    g_ofn.Flags = OFN_EXPLORER;
    g_ofn.lpfnHook = NULL;
    guarded_run("  no hook asked", 0);
}

static void cases(void) {
    prepare(OFN_FILEMUSTEXIST | OFN_HIDEREADONLY, open_typed_steps);
    guarded_run("open typed", 0);

    prepare(OFN_FILEMUSTEXIST | OFN_HIDEREADONLY, open_folder_steps);
    guarded_run("open folder", 0);

    prepare(OFN_FILEMUSTEXIST | OFN_HIDEREADONLY, open_missing_steps);
    guarded_run("open missing", 0);

    prepare(OFN_HIDEREADONLY, open_wild_steps);
    guarded_run("open wildcard", 0);

    prepare(OFN_FILEMUSTEXIST, open_type_steps);
    guarded_run("open type", 0);

    prepare(OFN_FILEMUSTEXIST | OFN_HIDEREADONLY, open_initial_steps);
    copy_text(g_file, "beta.zzq");
    guarded_run("open initial", 0);

    prepare(OFN_FILEMUSTEXIST | OFN_HIDEREADONLY, open_typed_steps);
    g_ofn.nMaxFile = 8;
    guarded_run("open small buffer", 0);

    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_over_steps);
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save over", 1);

    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_new_steps);
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save new", 1);

    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_other_steps);
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save other extension", 1);

    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_type_steps);
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save type extension", 1);

    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_ENABLETEMPLATE, save_template_steps);
    g_ofn.lpstrDefExt = W("zzq");
    g_ofn.lpTemplateName = MAKEINTRESOURCEW(100);
    guarded_run("save template", 1);

    prepare(0, cancel_steps);
    guarded_run("open cancelled", 0);

    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_named_steps);
    copy_text(g_file, "Documento");
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save named", 1);

    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_named_type_steps);
    copy_text(g_file, "Documento");
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save named type", 1);

    /* The same with Windows 2000's structure, as WordPad's MFC passes it. */
    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_named_type_steps);
    g_ofn.lStructSize = sizeof g_ofn;
    copy_text(g_file, "Documento");
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save named type, large structure", 1);

    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST | OFN_ENABLESIZING, save_named_type_steps);
    copy_text(g_file, "Documento");
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save named type, sizing", 1);

    /* WordPad's flags: a template with sizing. */
    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST | OFN_ENABLESIZING | OFN_ENABLETEMPLATE,
            save_named_type_steps);
    copy_text(g_file, "Documento");
    g_ofn.lpstrDefExt = W("zzq");
    g_ofn.lpTemplateName = MAKEINTRESOURCEW(100);
    guarded_run("save named type, template", 1);

    /* A file with the given name and the first type's extension exists. */
    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_named_type_steps);
    copy_text(g_file, "alpha");
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save named type, existing", 1);

    /* The program names an existing file, shown without its extension:
     * WordPad saving its document as another type. */
    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_named_type_steps);
    copy_text(g_file, "alpha.zzq");
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save existing file as another type", 1);

    prepare(OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST, save_existing_asked_steps);
    copy_text(g_file, "alpha.zzq");
    g_ofn.lpstrDefExt = W("zzq");
    guarded_run("save existing file, asked", 1);
}

static void titles(void) {
    static const char *const names[] = {
        "C:\\dir\\file.zzq", "file.zzq", "C:\\dir\\", "C:\\", "a/b.zzq", "noext", "x.", "..\\up.zzq",
        "bad|name.zzq", "C:\\dir\\file.zzq.bak", "", "C:\\dir\\fi*le.zzq", "dir\\", "\\\\server\\share\\f.zzr",
        "C:file.zzq", ".zzq", "a\\.", " sp ace .zzq", "a:b.zzq", "<x>.zzq",
    };
    nl("titles");
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        WCHAR in[64];
        WCHAR out[64];
        copy_text(in, names[i]);
        nl("  ");
        say_w(in);
        say(" need ");
        say_int(GetFileTitleW(in, NULL, 0));
        out[0] = '#';
        out[1] = 0;
        const short r = GetFileTitleW(in, out, 64);
        say(" got ");
        say_int(r);
        say(" ");
        say_w(r == 0 ? out : W(""));
        out[0] = '#';
        out[1] = 0;
        say(" small ");
        say_int(GetFileTitleW(in, out, 3));
    }
}

/* ---- The folder ---------------------------------------------------------------------------- */

static void make_file(const char *name) {
    WCHAR path[300];
    int n = 0;
    for (; g_base[n] != 0; ++n) {
        path[n] = g_base[n];
    }
    path[n++] = '\\';
    copy_text(path + n, name);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        CloseHandle(f);
    }
}

static void remove_file(const char *name, int folder) {
    WCHAR path[300];
    int n = 0;
    for (; g_base[n] != 0; ++n) {
        path[n] = g_base[n];
    }
    path[n++] = '\\';
    copy_text(path + n, name);
    if (folder) {
        RemoveDirectoryW(path);
    } else {
        DeleteFileW(path);
    }
}

static void make_folder(void) {
    GetCurrentDirectoryW(260, g_home);
    const DWORD n = GetCurrentDirectoryW(240, g_base);
    int k = (int)n;
    if (k > 0 && g_base[k - 1] == '\\') {
        --k;
    }
    copy_text(g_base + k, "\\fdtest");
    g_base_length = k + 7;
    CreateDirectoryW(g_base, NULL);
    make_file("alpha.zzq");
    make_file("beta.zzq");
    make_file("Delta.zzq");
    make_file("gamma.zzr");
    WCHAR sub[300];
    int i = 0;
    for (; g_base[i] != 0; ++i) {
        sub[i] = g_base[i];
    }
    copy_text(sub + i, "\\sub");
    CreateDirectoryW(sub, NULL);
    make_file("sub\\inner.zzq");
}

static void remove_folder(void) {
    remove_file("sub\\inner.zzq", 0);
    remove_file("sub", 1);
    remove_file("alpha.zzq", 0);
    remove_file("beta.zzq", 0);
    remove_file("Delta.zzq", 0);
    remove_file("gamma.zzr", 0);
    remove_file("newfile.zzq", 0);
    remove_file("notes.zzr", 0);
    remove_file("third.txt", 0);
    remove_file("third.zzq", 0);
    RemoveDirectoryW(g_base);
}

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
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
    wc.lpszClassName = W("FileDialogFixture");
    RegisterClassW(&wc);
    g_main = CreateWindowExW(0, W("FileDialogFixture"), W("filedlg"), WS_OVERLAPPEDWINDOW, 40, 40, 400, 300, NULL,
                             NULL, g_instance, NULL);
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    say("filedlg.exe");
    make_folder();
    make_main();
    ShowWindow(g_main, SW_SHOWNORMAL);
    UpdateWindow(g_main);
    pump();

    resources();
    nl("drives: the folder's ");
    say_yes((GetLogicalDrives() >> (((g_base[0] | 0x20) - 'a') & 31)) & 1);
    titles();
    errors();
    cases();

    remove_folder();
    nl("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
