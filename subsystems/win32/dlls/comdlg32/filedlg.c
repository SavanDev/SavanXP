/*
 * filedlg.c -- Open and Save As (GetOpenFileNameW, GetSaveFileNameW) and
 * GetFileTitleW (WIN32_WORDPAD_ROADMAP.md, WP8e), drawn here as Win32
 * windows (decision D2), as Windows XP RTM's comdlg32.dll answered
 * fixtures/filedlg: the Explorer-style dialog from template 1547, its
 * folder list, the program's own template and hook as a child dialog
 * inside it, the CDM_ messages and the CDN_ notifications. See
 * docs/userland/WIN32.md, "Open and Save As".
 */
#include <windows.h>
#include <commdlg.h>
#include <commctrl.h>

#include "comdlg32_private.h"

#define PATH_ROOM 520
#define OFN_SIZE_400 76u
#define OFN_SIZE_500 88u

/* The toolbar's commands, as Windows XP numbers them. */
#define CMD_UP 40961
#define CMD_NEW_FOLDER 40962
#define CMD_VIEW_MENU 40970
#define CMD_BACK 40971
#define CMD_VIEW_LIST 40980
#define BTNS_WHOLEDROPDOWN_ 0x0080

/* The pictures in places.bmp. */
#define PICTURE_FOLDER 0
#define PICTURE_DOCUMENT 1
#define PICTURE_DESKTOP 2
#define PICTURE_COMPUTER 3
#define PICTURE_DRIVE 4

/* Look in's items: what each one opens. */
#define LOOK_DESKTOP 0
#define LOOK_COMPUTER 1
#define LOOK_FOLDER 2
#define LOOK_MAX 40
#define HISTORY_MAX 16
/* Posted to the dialog after a type change: CDN_SELCHANGE then. */
#define FD_TYPE_SETTLED (WM_USER + 50)

const WCHAR cd_view_class[] = L"SHELLDLL_DefView";

typedef struct entry {
    WCHAR name[MAX_PATH];
    int folder;
} entry;

typedef struct look_item {
    int kind;
    int indent;
    int picture;
    WCHAR path[PATH_ROOM]; /* a folder's full path, or a drive's root */
} look_item;

typedef struct file_dialog {
    OPENFILENAMEW *ofn;
    int save;
    HWND dialog;
    HWND hook;
    HWND toolbar;
    HWND view;
    HWND list;
    HWND look;
    HIMAGELIST places;
    HIMAGELIST tools;
    /* The folder shown, "" for My Computer; the patterns the list shows. */
    WCHAR folder[PATH_ROOM];
    WCHAR spec[PATH_ROOM];
    WCHAR def_ext[64];
    entry *entries;
    int count;
    int capacity;
    entry held; /* the one being placed while sorting */
    look_item look_items[LOOK_MAX];
    int look_count;
    WCHAR history[HISTORY_MAX][PATH_ROOM];
    int history_count;
    int filter_index; /* the last type CDN_TYPECHANGE told of */
    int type_closing; /* a type chosen in the dropped list: CBN_CLOSEUP tells again */
    int selchange_due; /* the posted CDN_SELCHANGE of a type change is still owed */
    /* The starting file's name as the name box shows it (no extension) and
     * in full: the full one counts while the box still holds the short. */
    WCHAR shown_name[MAX_PATH];
    WCHAR full_name[MAX_PATH];
} file_dialog;

/* ---- Text ---------------------------------------------------------------------------------- */

static void zero(void *p, unsigned n) {
    volatile unsigned char *bytes = p;
    for (unsigned i = 0; i < n; ++i) {
        bytes[i] = 0;
    }
}

static int wlen(const WCHAR *s) {
    int n = 0;
    while (s != NULL && s[n] != 0) {
        ++n;
    }
    return n;
}

static void wcopy(WCHAR *to, const WCHAR *from, int room) {
    int n = 0;
    for (; from != NULL && from[n] != 0 && n < room - 1; ++n) {
        to[n] = from[n];
    }
    if (room > 0) {
        to[n] = 0;
    }
}

static void wappend(WCHAR *to, const WCHAR *from, int room) {
    const int n = wlen(to);
    wcopy(to + n, from, room - n);
}

static WCHAR fold(WCHAR c) {
    return c >= 'a' && c <= 'z' ? (WCHAR)(c - 32) : c;
}

static int wsame(const WCHAR *a, const WCHAR *b) {
    int i = 0;
    for (; a[i] != 0 && b[i] != 0; ++i) {
        if (fold(a[i]) != fold(b[i])) {
            return 0;
        }
    }
    return a[i] == b[i];
}

static int is_separator(WCHAR c) {
    return c == '\\' || c == '/';
}

/* Where a name begins in a path: after its last '\\', '/' or ':'. */
static int name_start(const WCHAR *path) {
    int start = 0;
    for (int i = 0; path[i] != 0; ++i) {
        if (is_separator(path[i]) || path[i] == ':') {
            start = i + 1;
        }
    }
    return start;
}

/* The extension's first character in a name, or -1. */
static int extension_start(const WCHAR *name) {
    int dot = -1;
    for (int i = 0; name[i] != 0; ++i) {
        if (name[i] == '.') {
            dot = i;
        }
    }
    return dot >= 0 ? dot + 1 : -1;
}

static int has_wildcard(const WCHAR *s) {
    for (int i = 0; s[i] != 0; ++i) {
        if (s[i] == '*' || s[i] == '?') {
            return 1;
        }
    }
    return 0;
}

/* A name against one pattern, '*' and '?' without case; "*.*" matches a
 * name without a dot, as Windows does. */
static int match(const WCHAR *pattern, const WCHAR *name) {
    if (pattern[0] == '*' && pattern[1] == '.' && pattern[2] == '*' && pattern[3] == 0) {
        return 1;
    }
    const WCHAR *star = NULL;
    const WCHAR *resume = NULL;
    while (*name != 0) {
        if (*pattern == '*') {
            star = pattern++;
            resume = name;
        } else if (*pattern == '?' || (*pattern != 0 && fold(*pattern) == fold(*name))) {
            ++pattern;
            ++name;
        } else if (star != NULL) {
            pattern = star + 1;
            name = ++resume;
        } else {
            return 0;
        }
    }
    while (*pattern == '*') {
        ++pattern;
    }
    return *pattern == 0;
}

/* A name against a spec of patterns separated by ';'. */
static int matches_spec(const WCHAR *spec, const WCHAR *name) {
    WCHAR one[PATH_ROOM];
    int i = 0;
    for (;;) {
        int n = 0;
        while (spec[i] == ' ') {
            ++i;
        }
        while (spec[i] != 0 && spec[i] != ';' && n < PATH_ROOM - 1) {
            one[n++] = spec[i++];
        }
        while (n > 0 && one[n - 1] == ' ') {
            --n;
        }
        one[n] = 0;
        if (n > 0 && match(one, name)) {
            return 1;
        }
        if (spec[i] == 0) {
            return 0;
        }
        ++i;
    }
}

/* A folder and a name joined by one '\\'. */
static void join(WCHAR *to, const WCHAR *folder, const WCHAR *name, int room) {
    wcopy(to, folder, room);
    const int n = wlen(to);
    if (n > 0 && !is_separator(to[n - 1])) {
        wappend(to, L"\\", room);
    }
    wappend(to, name, room);
}

static int is_folder(const WCHAR *path) {
    const DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static int exists(const WCHAR *path) {
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

/* ---- GetFileTitleW ------------------------------------------------------------------------- */

/* The name a path shows: after its last '\\' or ':' ('/' is part of the
 * name, as Windows XP answered), without a trailing
 * '\\' or "\\.". Windows XP also hides the extension of a registered type;
 * SSW's HKEY_CLASSES_ROOT holds none. 0 when it fits, otherwise the room
 * it needs; -1 for a bare root, as Windows XP answered. */
short WINAPI GetFileTitleW(LPCWSTR lpszFile, LPWSTR Buf, WORD cchSize) {
    if (lpszFile == NULL || lpszFile[0] == 0) {
        return -10;
    }
    WCHAR path[PATH_ROOM];
    wcopy(path, lpszFile, PATH_ROOM);
    int n = wlen(path);
    for (;;) {
        if (n > 0 && path[n - 1] == '\\') {
            path[--n] = 0;
        } else if (n > 1 && path[n - 1] == '.' && path[n - 2] == '\\') {
            n -= 2;
            path[n] = 0;
        } else {
            break;
        }
    }
    int start = 0;
    for (int i = 0; i < n; ++i) {
        if (path[i] == '\\' || path[i] == ':') {
            start = i + 1;
        }
    }
    const int length = n - start;
    if (length <= 0) {
        return -1;
    }
    if (Buf == NULL || cchSize < length + 1) {
        return (short)(length + 1);
    }
    wcopy(Buf, path + start, length + 1);
    return 0;
}

/* ---- Notifications ------------------------------------------------------------------------- */

/* A CDN_ notification to the hook's dialog, from the common dialog; what
 * the hook set as its result. */
static LRESULT notify(file_dialog *d, UINT code, WCHAR *file) {
    if (d->hook == NULL) {
        return 0;
    }
    OFNOTIFYW n;
    n.hdr.hwndFrom = d->dialog;
    n.hdr.idFrom = 0;
    n.hdr.code = code;
    n.lpOFN = d->ofn;
    n.pszFile = file;
    if (code == CDN_SELCHANGE) {
        d->selchange_due = 0;
    }
    SetWindowLongW(d->hook, DWL_MSGRESULT, 0);
    SendMessageW(d->hook, WM_NOTIFY, 0, (LPARAM)&n);
    return d->hook != NULL && IsWindow(d->hook) ? GetWindowLongW(d->hook, DWL_MSGRESULT) : 0;
}

static void edit_text(file_dialog *d, WCHAR *to, int room) {
    to[0] = 0;
    GetDlgItemTextW(d->dialog, edt1, to, room);
    if (d->full_name[0] != 0 && wsame(to, d->shown_name)) {
        wcopy(to, d->full_name, room);
    }
}

/* ---- The folder list ----------------------------------------------------------------------- */

static void clear_entries(file_dialog *d) {
    d->count = 0;
}

/* An entry copied field by field: the DLL links no memcpy. */
static void put_entry(entry *to, const entry *from) {
    wcopy(to->name, from->name, MAX_PATH);
    to->folder = from->folder;
}

static entry *add_entry(file_dialog *d) {
    if (d->count == d->capacity) {
        const int capacity = d->capacity == 0 ? 64 : d->capacity * 2;
        entry *grown = (entry *)LocalAlloc(LMEM_FIXED, (SIZE_T)capacity * sizeof(entry));
        if (grown == NULL) {
            return NULL;
        }
        for (int i = 0; i < d->count; ++i) {
            put_entry(&grown[i], &d->entries[i]);
        }
        if (d->entries != NULL) {
            LocalFree(d->entries);
        }
        d->entries = grown;
        d->capacity = capacity;
    }
    return &d->entries[d->count++];
}

/* Folders first, then files, each by name without case. */
static int before(const entry *a, const entry *b) {
    if (a->folder != b->folder) {
        return a->folder;
    }
    return CompareStringW(0x0400, NORM_IGNORECASE, a->name, -1, b->name, -1) == 1; /* LOCALE_USER_DEFAULT, CSTR_LESS_THAN */
}

static void sort_entries(file_dialog *d) {
    entry *held = &d->held;
    for (int i = 1; i < d->count; ++i) {
        put_entry(held, &d->entries[i]);
        int j = i;
        while (j > 0 && before(held, &d->entries[j - 1])) {
            put_entry(&d->entries[j], &d->entries[j - 1]);
            --j;
        }
        put_entry(&d->entries[j], held);
    }
}

static void add_drives(file_dialog *d) {
    const DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (drives & (1u << i)) {
            entry *e = add_entry(d);
            if (e == NULL) {
                return;
            }
            e->name[0] = (WCHAR)('A' + i);
            e->name[1] = ':';
            e->name[2] = '\\';
            e->name[3] = 0;
            e->folder = 1;
        }
    }
}

/* The folder's subfolders and the files the spec matches, without hidden
 * and system ones. */
static void read_folder(file_dialog *d) {
    clear_entries(d);
    if (d->folder[0] == 0) {
        add_drives(d);
        return;
    }
    WCHAR pattern[PATH_ROOM];
    join(pattern, d->folder, L"*", PATH_ROOM);
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(pattern, &f);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (f.cFileName[0] == '.' && (f.cFileName[1] == 0 || (f.cFileName[1] == '.' && f.cFileName[2] == 0))) {
            continue;
        }
        if ((f.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0 &&
            !(d->ofn->Flags & OFN_FORCESHOWHIDDEN)) {
            continue;
        }
        const int folder = (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (!folder && !matches_spec(d->spec, f.cFileName)) {
            continue;
        }
        entry *e = add_entry(d);
        if (e == NULL) {
            break;
        }
        wcopy(e->name, f.cFileName, MAX_PATH);
        e->folder = folder;
    } while (FindNextFileW(h, &f));
    FindClose(h);
    sort_entries(d);
}

/* The list filled from the entries, the first item focused and none
 * selected. */
static void fill_list(file_dialog *d) {
    SendMessageW(d->list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(d->list, LVM_DELETEALLITEMS, 0, 0);
    for (int i = 0; i < d->count; ++i) {
        LVITEMW item;
        item.mask = LVIF_TEXT | LVIF_IMAGE | LVIF_PARAM;
        item.iItem = i;
        item.iSubItem = 0;
        item.pszText = d->entries[i].name;
        item.iImage = d->folder[0] == 0 ? PICTURE_DRIVE : d->entries[i].folder ? PICTURE_FOLDER : PICTURE_DOCUMENT;
        item.lParam = i;
        SendMessageW(d->list, LVM_INSERTITEMW, 0, (LPARAM)&item);
    }
    if (d->count > 0) {
        LVITEMW state;
        state.state = LVIS_FOCUSED;
        state.stateMask = LVIS_FOCUSED;
        SendMessageW(d->list, LVM_SETITEMSTATE, 0, (LPARAM)&state);
    }
    SendMessageW(d->list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(d->list, NULL, TRUE);
}

/* ---- Look in ------------------------------------------------------------------------------- */

static void drive_label(const WCHAR *root, WCHAR *to, int room) {
    WCHAR volume[64];
    volume[0] = 0;
    GetVolumeInformationW(root, volume, 64, NULL, NULL, NULL, NULL, 0);
    wcopy(to, volume[0] != 0 ? volume : (const WCHAR *)L"Local Disk", room);
    WCHAR tail[6] = {' ', '(', root[0], ':', ')', 0};
    wappend(to, tail, room);
}

static void add_look(file_dialog *d, int kind, int indent, int picture, const WCHAR *path) {
    if (d->look_count == LOOK_MAX) {
        return;
    }
    look_item *it = &d->look_items[d->look_count++];
    it->kind = kind;
    it->indent = indent;
    it->picture = picture;
    wcopy(it->path, path, PATH_ROOM);
}

static void look_text(const look_item *it, WCHAR *to, int room) {
    if (it->kind == LOOK_DESKTOP) {
        wcopy(to, L"Desktop", room);
    } else if (it->kind == LOOK_COMPUTER) {
        wcopy(to, L"My Computer", room);
    } else if (it->path[3] == 0 && it->path[1] == ':') {
        drive_label(it->path, to, room);
    } else {
        wcopy(to, it->path + name_start(it->path), room);
    }
}

/* Look in's items: Desktop, My Computer, its drives (every drive while
 * the list is dropped, only the folder's otherwise), then each folder down
 * to the one shown, which is selected. */
static void fill_look(file_dialog *d, int dropped) {
    d->look_count = 0;
    add_look(d, LOOK_DESKTOP, 0, PICTURE_DESKTOP, L"");
    add_look(d, LOOK_COMPUTER, 1, PICTURE_COMPUTER, L"");
    int selected = d->folder[0] == 0 ? 1 : -1;
    const DWORD drives = dropped ? GetLogicalDrives() : 0;
    const int own = d->folder[0] != 0 ? fold(d->folder[0]) - 'A' : -1;
    for (int i = 0; i < 26; ++i) {
        if (i != own && !(drives & (1u << i))) {
            continue;
        }
        WCHAR root[4] = {(WCHAR)('A' + i), ':', '\\', 0};
        add_look(d, LOOK_FOLDER, 2, PICTURE_DRIVE, root);
        if (i != own) {
            continue;
        }
        selected = d->look_count - 1;
        WCHAR path[PATH_ROOM];
        wcopy(path, root, PATH_ROOM);
        int at = 3;
        int indent = 3;
        while (d->folder[at] != 0) {
            int end = at;
            while (d->folder[end] != 0 && !is_separator(d->folder[end])) {
                ++end;
            }
            WCHAR part[PATH_ROOM];
            wcopy(part, d->folder + at, end - at + 1);
            join(path, path, part, PATH_ROOM);
            add_look(d, LOOK_FOLDER, indent++, PICTURE_FOLDER, path);
            selected = d->look_count - 1;
            at = d->folder[end] != 0 ? end + 1 : end;
        }
    }
    SendMessageW(d->look, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < d->look_count; ++i) {
        WCHAR text[PATH_ROOM];
        look_text(&d->look_items[i], text, PATH_ROOM);
        SendMessageW(d->look, CB_ADDSTRING, 0, (LPARAM)text);
    }
    SendMessageW(d->look, CB_SETCURSEL, (WPARAM)selected, 0);
}

static void draw_look(file_dialog *d, const DRAWITEMSTRUCT *di) {
    if (di->itemID == (UINT)-1 || (int)di->itemID >= d->look_count) {
        FillRect(di->hDC, &di->rcItem, GetSysColorBrush(COLOR_WINDOW));
        return;
    }
    const look_item *it = &d->look_items[di->itemID];
    const int in_field = (di->itemState & ODS_COMBOBOXEDIT) != 0;
    const int x = di->rcItem.left + 2 + (in_field ? 0 : it->indent * 10);
    const int selected = (di->itemState & ODS_SELECTED) != 0;
    FillRect(di->hDC, &di->rcItem, GetSysColorBrush(COLOR_WINDOW));
    ImageList_Draw(d->places, it->picture, di->hDC, x, di->rcItem.top + (di->rcItem.bottom - di->rcItem.top - 16) / 2,
                   ILD_NORMAL);
    WCHAR text[PATH_ROOM];
    look_text(it, text, PATH_ROOM);
    RECT label = di->rcItem;
    label.left = x + 16 + 3;
    SIZE size = {0, 0};
    GetTextExtentPoint32W(di->hDC, text, wlen(text), &size);
    label.right = label.left + size.cx + 4;
    if (label.right > di->rcItem.right) {
        label.right = di->rcItem.right;
    }
    if (selected) {
        FillRect(di->hDC, &label, GetSysColorBrush(COLOR_HIGHLIGHT));
    }
    SetBkMode(di->hDC, TRANSPARENT);
    SetTextColor(di->hDC, GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
    RECT t = label;
    t.left += 2;
    DrawTextW(di->hDC, text, -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (selected && (di->itemState & ODS_FOCUS) != 0) {
        DrawFocusRect(di->hDC, &label);
    }
}

/* ---- Moving between folders ---------------------------------------------------------------- */

static void update_toolbar(file_dialog *d) {
    SendMessageW(d->toolbar, TB_ENABLEBUTTON, CMD_BACK, d->history_count > 0);
    SendMessageW(d->toolbar, TB_ENABLEBUTTON, CMD_UP, d->folder[0] != 0);
    SendMessageW(d->toolbar, TB_ENABLEBUTTON, CMD_NEW_FOLDER, d->folder[0] != 0);
}

/* The folder shown becomes path ("" for My Computer); the old one is
 * remembered for Back unless going back. */
static void show_folder(file_dialog *d, const WCHAR *path, int remember) {
    if (remember && !wsame(path, d->folder)) {
        if (d->history_count == HISTORY_MAX) {
            for (int i = 1; i < HISTORY_MAX; ++i) {
                wcopy(d->history[i - 1], d->history[i], PATH_ROOM);
            }
            --d->history_count;
        }
        wcopy(d->history[d->history_count++], d->folder, PATH_ROOM);
    }
    WCHAR full[PATH_ROOM];
    if (path[0] != 0) {
        GetFullPathNameW(path, PATH_ROOM, full, NULL);
    } else {
        full[0] = 0;
    }
    wcopy(d->folder, full, PATH_ROOM);
    read_folder(d);
    fill_list(d);
    fill_look(d, 0);
    update_toolbar(d);
}

/* A move the user asked for: the folder, then CDN_FOLDERCHANGE and
 * CDN_SELCHANGE, as Windows XP sends them. */
static void go_to(file_dialog *d, const WCHAR *path, int remember) {
    show_folder(d, path, remember);
    notify(d, CDN_FOLDERCHANGE, NULL);
    notify(d, CDN_SELCHANGE, NULL);
}

static void go_up(file_dialog *d) {
    if (d->folder[0] == 0) {
        return;
    }
    WCHAR parent[PATH_ROOM];
    wcopy(parent, d->folder, PATH_ROOM);
    int n = wlen(parent);
    if (n <= 3) {
        go_to(d, L"", 1);
        return;
    }
    while (n > 0 && !is_separator(parent[n - 1])) {
        --n;
    }
    parent[n > 3 ? n - 1 : n] = 0;
    go_to(d, parent, 1);
}

static void go_back(file_dialog *d) {
    if (d->history_count == 0) {
        return;
    }
    WCHAR path[PATH_ROOM];
    wcopy(path, d->history[--d->history_count], PATH_ROOM);
    go_to(d, path, 0);
}

static void new_folder(file_dialog *d) {
    if (d->folder[0] == 0) {
        return;
    }
    WCHAR path[PATH_ROOM];
    join(path, d->folder, L"New Folder", PATH_ROOM);
    for (int i = 2; exists(path) && i < 100; ++i) {
        WCHAR name[32] = L"New Folder (";
        WCHAR digits[4];
        int k = 0;
        if (i >= 10) {
            digits[k++] = (WCHAR)('0' + i / 10);
        }
        digits[k++] = (WCHAR)('0' + i % 10);
        digits[k] = 0;
        wappend(name, digits, 32);
        wappend(name, L")", 32);
        join(path, d->folder, name, PATH_ROOM);
    }
    if (CreateDirectoryW(path, NULL)) {
        show_folder(d, d->folder, 0);
    }
}

/* ---- Types --------------------------------------------------------------------------------- */

/* The pattern of the filter's index'th pair (from 1), or NULL. */
static const WCHAR *filter_pattern(const WCHAR *filter, int index) {
    if (filter == NULL) {
        return NULL;
    }
    const WCHAR *p = filter;
    for (int i = 1; *p != 0; ++i) {
        p += wlen(p) + 1;
        if (*p == 0) {
            return NULL;
        }
        if (i == index) {
            return p;
        }
        p += wlen(p) + 1;
    }
    return NULL;
}

static void fill_types(file_dialog *d) {
    HWND types = GetDlgItem(d->dialog, cmb1);
    const WCHAR *p = d->ofn->lpstrFilter;
    while (p != NULL && *p != 0) {
        SendMessageW(types, CB_ADDSTRING, 0, (LPARAM)p);
        p += wlen(p) + 1;
        if (*p == 0) {
            break;
        }
        p += wlen(p) + 1;
    }
    int index = (int)d->ofn->nFilterIndex;
    const int count = (int)SendMessageW(types, CB_GETCOUNT, 0, 0);
    if (index < 1 || index > count) {
        index = 1;
    }
    SendMessageW(types, CB_SETCURSEL, (WPARAM)(index - 1), 0);
    const WCHAR *pattern = filter_pattern(d->ofn->lpstrFilter, index);
    wcopy(d->spec, pattern != NULL ? pattern : (const WCHAR *)L"*.*", PATH_ROOM);
    d->filter_index = index;
}

/* The type chosen in the list: its patterns shown, CDN_TYPECHANGE. */
static void type_chosen(file_dialog *d) {
    const int index = (int)SendMessageW(GetDlgItem(d->dialog, cmb1), CB_GETCURSEL, 0, 0) + 1;
    if (index < 1 || index == d->filter_index) {
        return;
    }
    d->filter_index = index;
    d->ofn->nFilterIndex = (DWORD)index;
    const WCHAR *pattern = filter_pattern(d->ofn->lpstrFilter, index);
    wcopy(d->spec, pattern != NULL ? pattern : (const WCHAR *)L"*.*", PATH_ROOM);
    /* A type with one extension becomes the default extension, when there
     * is one, until CDM_SETDEFEXT says otherwise (fixtures/filedlg, "save
     * type extension" and "save template"). */
    if (d->def_ext[0] != 0 && pattern != NULL && pattern[0] == '*' && pattern[1] == '.' && pattern[2] != 0) {
        int plain = 1;
        for (const WCHAR *c = pattern + 2; *c != 0; ++c) {
            if (*c == '*' || *c == '?' || *c == ';' || *c == '.') {
                plain = 0;
            }
        }
        if (plain) {
            wcopy(d->def_ext, pattern + 2, 64);
        }
    }
    read_folder(d);
    fill_list(d);
    /* Windows XP tells the hook twice when the type is picked from the
     * dropped list (CBN_SELENDOK and CBN_CLOSEUP), then posts the
     * selection change (fixtures/filedlg). */
    d->type_closing = (int)SendMessageW(GetDlgItem(d->dialog, cmb1), CB_GETDROPPEDSTATE, 0, 0) != 0;
    notify(d, CDN_TYPECHANGE, NULL);
    d->selchange_due = 1;
    PostMessageW(d->dialog, FD_TYPE_SETTLED, 0, 0);
}

/* ---- OK ------------------------------------------------------------------------------------ */

static int box(file_dialog *d, const WCHAR *text, UINT type) {
    WCHAR title[128];
    title[0] = 0;
    GetWindowTextW(d->dialog, title, 128);
    return MessageBoxW(d->dialog, text, title, type);
}

/* What the dialog hands back for a full path: the program's buffers, the
 * offsets and the flags. FALSE when lpstrFile is too small: its first
 * WORD then holds the room needed. */
static BOOL hand_back(file_dialog *d, const WCHAR *path) {
    OPENFILENAMEW *ofn = d->ofn;
    const int length = wlen(path);
    const int name = name_start(path);
    const int ext = extension_start(path + name);
    ofn->nFileOffset = (WORD)name;
    ofn->nFileExtension = (WORD)(ext >= 0 ? name + ext : length);
    if (ofn->lpstrFileTitle != NULL && ofn->nMaxFileTitle > 0) {
        wcopy(ofn->lpstrFileTitle, path + name, (int)ofn->nMaxFileTitle);
    }
    /* Measured against the program's own extension, not CDM_SETDEFEXT's. */
    const WCHAR *def_ext = ofn->lpstrDefExt;
    if (def_ext != NULL && def_ext[0] != 0 && (ext < 0 || !wsame(path + name + ext, def_ext))) {
        ofn->Flags |= OFN_EXTENSIONDIFFERENT;
    } else {
        ofn->Flags &= ~(DWORD)OFN_EXTENSIONDIFFERENT;
    }
    if (!(ofn->Flags & OFN_HIDEREADONLY)) {
        if (IsDlgButtonChecked(d->dialog, chx1) == BST_CHECKED) {
            ofn->Flags |= OFN_READONLY;
        } else {
            ofn->Flags &= ~(DWORD)OFN_READONLY;
        }
    }
    if (ofn->lpstrFile == NULL || (int)ofn->nMaxFile < length + 1) {
        if (ofn->lpstrFile != NULL && ofn->nMaxFile >= 2) {
            ofn->lpstrFile[0] = (WCHAR)(length + 1);
            ofn->lpstrFile[1] = 0;
        }
        cd_set_error(FNERR_BUFFERTOOSMALL);
        return FALSE;
    }
    wcopy(ofn->lpstrFile, path, (int)ofn->nMaxFile);
    return TRUE;
}

/* The current directory moved to the chosen file's folder, unless the
 * program asked for OFN_NOCHANGEDIR. */
static void change_directory(file_dialog *d, const WCHAR *path) {
    if (d->ofn->Flags & OFN_NOCHANGEDIR) {
        return;
    }
    const int name = name_start(path);
    WCHAR folder[PATH_ROOM];
    wcopy(folder, path, PATH_ROOM);
    folder[name > 3 ? name - 1 : name] = 0;
    SetCurrentDirectoryW(folder);
}

/* The file chosen: checked against the flags, handed back, told to the
 * hook (CDN_FILEOK may keep the dialog open), and the dialog ended. */
static void choose_file(file_dialog *d, const WCHAR *typed, WCHAR *path) {
    OPENFILENAMEW *ofn = d->ofn;
    const int name = name_start(path);
    if (extension_start(path + name) < 0 && d->def_ext[0] != 0 && (d->save || !exists(path))) {
        WCHAR with[PATH_ROOM];
        wcopy(with, path, PATH_ROOM);
        wappend(with, L".", PATH_ROOM);
        wappend(with, d->def_ext, PATH_ROOM);
        if (d->save || exists(with)) {
            wcopy(path, with, PATH_ROOM);
        }
    }
    if (!d->save && (ofn->Flags & OFN_FILEMUSTEXIST) && !exists(path)) {
        notify(d, CDN_SELCHANGE, NULL);
        WCHAR text[PATH_ROOM + 96];
        wcopy(text, typed, PATH_ROOM + 96);
        wappend(text, L"\nFile not found.\nPlease verify the correct file name was given.", PATH_ROOM + 96);
        box(d, text, MB_OK | MB_ICONWARNING);
        return;
    }
    if (d->save && (ofn->Flags & OFN_OVERWRITEPROMPT) && exists(path)) {
        notify(d, CDN_SELCHANGE, NULL);
        WCHAR text[PATH_ROOM + 64];
        wcopy(text, path, PATH_ROOM + 64);
        wappend(text, L" already exists.\nDo you want to replace it?", PATH_ROOM + 64);
        if (box(d, text, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
            return;
        }
    }
    if (!hand_back(d, path)) {
        /* Windows XP moves the current directory even then. */
        change_directory(d, path);
        EndDialog(d->dialog, FALSE);
        return;
    }
    if (notify(d, CDN_FILEOK, NULL) != 0) {
        return;
    }
    change_directory(d, path);
    cd_set_error(0);
    EndDialog(d->dialog, TRUE);
}

/* OK: an empty name opens the item selected in the list or shows the
 * folder again; a name with a wildcard becomes the list's patterns; a
 * folder is opened; anything else is the file chosen. */
static void accept(file_dialog *d) {
    WCHAR typed[PATH_ROOM];
    edit_text(d, typed, PATH_ROOM);
    if (typed[0] == 0) {
        const int at = (int)SendMessageW(d->list, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED);
        if (at >= 0 && at < d->count) {
            WCHAR path[PATH_ROOM];
            join(path, d->folder, d->entries[at].name, PATH_ROOM);
            if (d->entries[at].folder || d->folder[0] == 0) {
                go_to(d, path, 1);
            } else {
                choose_file(d, d->entries[at].name, path);
            }
            return;
        }
        go_to(d, d->folder, 0);
        return;
    }
    WCHAR path[PATH_ROOM];
    const int absolute = is_separator(typed[0]) || (typed[0] != 0 && typed[1] == ':');
    if (absolute || d->folder[0] == 0) {
        GetFullPathNameW(typed, PATH_ROOM, path, NULL);
    } else {
        WCHAR joined[PATH_ROOM];
        join(joined, d->folder, typed, PATH_ROOM);
        GetFullPathNameW(joined, PATH_ROOM, path, NULL);
    }
    if (has_wildcard(typed)) {
        const int name = name_start(path);
        wcopy(d->spec, path + name, PATH_ROOM);
        WCHAR folder[PATH_ROOM];
        wcopy(folder, path, PATH_ROOM);
        folder[name > 3 ? name - 1 : name] = 0;
        go_to(d, name > 0 ? folder : d->folder, 1);
        return;
    }
    if (is_folder(path)) {
        go_to(d, path, 1);
        return;
    }
    choose_file(d, typed, path);
}

/* ---- CDM_ messages ------------------------------------------------------------------------- */

/* A text into the program's buffer: the room it needs, and the text only
 * when it fits (CDM_GETFILEPATH, CDM_GETFOLDERPATH), or cut to the room
 * (CDM_GETSPEC). */
static LRESULT give_text(const WCHAR *text, WPARAM room, LPARAM buffer, int cut) {
    const int need = wlen(text) + 1;
    WCHAR *to = (WCHAR *)buffer;
    if (to != NULL && room > 0 && (cut || (int)room >= need)) {
        wcopy(to, text, (int)room);
    }
    return need;
}

static LRESULT cdm(file_dialog *d, UINT msg, WPARAM w, LPARAM l) {
    WCHAR text[PATH_ROOM];
    switch (msg) {
    case CDM_GETSPEC:
        edit_text(d, text, PATH_ROOM);
        return give_text(text, w, l, 1);
    case CDM_GETFILEPATH: {
        WCHAR typed[PATH_ROOM];
        edit_text(d, typed, PATH_ROOM);
        if (typed[0] == 0) {
            wcopy(text, d->folder, PATH_ROOM);
        } else {
            join(text, d->folder, typed, PATH_ROOM);
        }
        return give_text(text, w, l, 0);
    }
    case CDM_GETFOLDERPATH:
        return give_text(d->folder, w, l, 0);
    case CDM_GETFOLDERIDLIST:
        return 0;
    case CDM_SETCONTROLTEXT:
        /* Windows XP keeps its own text on OK. */
        if ((int)w != IDOK) {
            SetDlgItemTextW(d->dialog, (int)w, (const WCHAR *)l);
        }
        return 0;
    case CDM_HIDECONTROL: {
        HWND c = GetDlgItem(d->dialog, (int)w);
        if (c != NULL) {
            ShowWindow(c, SW_HIDE);
            EnableWindow(c, FALSE);
        }
        return 0;
    }
    case CDM_SETDEFEXT:
        wcopy(d->def_ext, (const WCHAR *)l, 64);
        return 0;
    default:
        return 0;
    }
}

/* ---- The folder view ------------------------------------------------------------------------- */

/* SHELLDLL_DefView, the window the list sits in, as Windows XP's shell
 * makes it: it passes the list's notifications to the dialog. The Print
 * dialog's printer list sits in one too. */
static LRESULT CALLBACK view_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_SIZE: {
        HWND list = GetWindow(h, GW_CHILD);
        if (list != NULL) {
            MoveWindow(list, 0, 0, LOWORD(l), HIWORD(l), TRUE);
        }
        return 0;
    }
    case WM_SETFOCUS: {
        HWND list = GetWindow(h, GW_CHILD);
        if (list != NULL) {
            SetFocus(list);
        }
        return 0;
    }
    case WM_NOTIFY:
        return SendMessageW(GetParent(h), WM_NOTIFY, w, l);
    case WM_ERASEBKGND:
        return 1;
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

void cd_register_view(void) {
    WNDCLASSW wc;
    if (GetClassInfoW(cd_instance, cd_view_class, &wc)) {
        return;
    }
    zero(&wc, sizeof wc);
    wc.lpfnWndProc = view_proc;
    wc.hInstance = cd_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = cd_view_class;
    RegisterClassW(&wc);
}

static RECT rect_in_dialog(HWND dialog, HWND control) {
    RECT r;
    GetWindowRect(control, &r);
    MapWindowPoints(NULL, dialog, (POINT *)&r, 2);
    return r;
}

HIMAGELIST cd_load_pictures(int id, int count) {
    HIMAGELIST list = ImageList_Create(16, 16, ILC_COLOR24 | ILC_MASK, count, 4);
    HBITMAP strip = LoadBitmapW(cd_instance, MAKEINTRESOURCEW(id));
    if (list != NULL && strip != NULL) {
        ImageList_AddMasked(list, strip, RGB(255, 0, 255));
    }
    if (strip != NULL) {
        DeleteObject(strip);
    }
    return list;
}

/* The toolbar where the template keeps a place for it, after that place. */
static void make_toolbar(file_dialog *d) {
    HWND place = GetDlgItem(d->dialog, stc1);
    const RECT r = rect_in_dialog(d->dialog, place);
    d->toolbar = CreateWindowExW(0, TOOLBARCLASSNAMEW, NULL,
                                 WS_CHILD | WS_VISIBLE | WS_GROUP | WS_TABSTOP | 0x8945, r.left, r.top,
                                 r.right - r.left, r.bottom - r.top, d->dialog, (HMENU)(UINT_PTR)stc1, cd_instance,
                                 NULL);
    SetWindowPos(d->toolbar, place, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SendMessageW(d->toolbar, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
    d->tools = cd_load_pictures(800, 13);
    SendMessageW(d->toolbar, TB_SETIMAGELIST, 0, (LPARAM)d->tools);
    TBBUTTON buttons[4];
    zero(buttons, sizeof buttons);
    static const int commands[4] = {CMD_BACK, CMD_UP, CMD_NEW_FOLDER, CMD_VIEW_MENU};
    static const int images[4] = {12, 8, 11, 2};
    for (int i = 0; i < 4; ++i) {
        buttons[i].iBitmap = images[i];
        buttons[i].idCommand = commands[i];
        buttons[i].fsState = i == 0 ? 0 : TBSTATE_ENABLED;
        buttons[i].fsStyle = i == 3 ? BTNS_WHOLEDROPDOWN_ : 0;
        buttons[i].iString = -1;
    }
    SendMessageW(d->toolbar, TB_ADDBUTTONSW, 4, (LPARAM)buttons);
}

/* The folder view where the template keeps lst1, after it. */
static void make_view(file_dialog *d) {
    cd_register_view();
    HWND place = GetDlgItem(d->dialog, lst1);
    /* lst1 stays a hidden place with a sunken edge, as Windows XP leaves it. */
    SetWindowLongW(place, GWL_STYLE, GetWindowLongW(place, GWL_STYLE) & ~(LONG)(WS_BORDER | WS_HSCROLL));
    SetWindowLongW(place, GWL_EXSTYLE, GetWindowLongW(place, GWL_EXSTYLE) | WS_EX_CLIENTEDGE);
    const RECT r = rect_in_dialog(d->dialog, place);
    d->view = CreateWindowExW(0, cd_view_class, NULL, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | WS_TABSTOP,
                              r.left, r.top, r.right - r.left, r.bottom - r.top, d->dialog, (HMENU)(UINT_PTR)lst2,
                              cd_instance, NULL);
    SetWindowPos(d->view, place, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    d->list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"FolderView",
                              WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | LVS_SINGLESEL |
                                  LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS | LVS_EDITLABELS,
                              0, 0, r.right - r.left, r.bottom - r.top, d->view, (HMENU)1, cd_instance, NULL);
    SendMessageW(d->list, WM_SETFONT, SendMessageW(d->dialog, WM_GETFONT, 0, 0), FALSE);
    d->places = cd_load_pictures(801, 5);
    SendMessageW(d->list, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)d->places);
    SendMessageW(d->list, LVM_SETVIEW, LV_VIEW_LIST, 0);
}

/* The program's template or an empty one as a child of the dialog, with
 * the hook as its procedure; its controls go below the dialog's, which
 * grows to hold them. */
static void make_hook_dialog(file_dialog *d) {
    OPENFILENAMEW *ofn = d->ofn;
    const void *data = NULL;
    if (ofn->Flags & OFN_ENABLETEMPLATEHANDLE) {
        data = LockResource((HGLOBAL)ofn->hInstance);
    } else if (ofn->Flags & OFN_ENABLETEMPLATE) {
        HRSRC r = FindResourceW(ofn->hInstance, ofn->lpTemplateName, MAKEINTRESOURCEW(5));
        data = r != NULL ? LockResource(LoadResource(ofn->hInstance, r)) : NULL;
    }
    /* Windows XP's empty template: WS_CHILD | DS_CONTROL | DS_SETFONT |
     * DS_FIXEDSYS | DS_3DLOOK, no size, in the dialog's font. */
    static const WORD k_empty[] = {0x044c, 0x4000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 8, 'M', 'S', ' ', 'S', 'h', 'e', 'l', 'l',
                                   ' ', 'D', 'l', 'g', 0};
    const int template_given = data != NULL;
    if (!template_given) {
        data = k_empty;
    }
    DLGPROC proc = (ofn->Flags & OFN_ENABLEHOOK) != 0 ? (DLGPROC)ofn->lpfnHook : NULL;
    if (proc == NULL && !template_given) {
        return;
    }
    RECT client;
    GetClientRect(d->dialog, &client);
    d->hook = CreateDialogIndirectParamW(template_given ? ofn->hInstance : cd_instance, (const DLGTEMPLATE *)data,
                                         d->dialog, proc, (LPARAM)ofn);
    if (d->hook == NULL) {
        return;
    }
    SetWindowLongW(d->hook, GWL_EXSTYLE, GetWindowLongW(d->hook, GWL_EXSTYLE) | WS_EX_CONTROLPARENT);
    /* Its size from the template's, in its own dialog units. */
    const WORD *t = (const WORD *)data;
    const int ex = t[0] == 1 && t[1] == 0xffff;
    RECT own = {0, 0, (short)t[ex ? 11 : 7], (short)t[ex ? 12 : 8]};
    MapDialogRect(d->hook, &own);
    const int width = own.right;
    const int height = own.bottom;
    for (HWND c = GetWindow(d->hook, GW_CHILD); c != NULL; c = GetWindow(c, GW_HWNDNEXT)) {
        RECT r = rect_in_dialog(d->hook, c);
        SetWindowPos(c, NULL, r.left, r.top + client.bottom, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    const int grow_x = width > client.right ? width - client.right : 0;
    if (height > 0 || grow_x > 0) {
        RECT frame;
        GetWindowRect(d->dialog, &frame);
        SetWindowPos(d->dialog, NULL, 0, 0, frame.right - frame.left + grow_x, frame.bottom - frame.top + height,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    GetClientRect(d->dialog, &client);
    SetWindowPos(d->hook, HWND_BOTTOM, 0, 0, width, client.bottom, SWP_NOACTIVATE);
    ShowWindow(d->hook, SW_SHOWNA);
}

/* The folder the dialog starts in and the name it starts with: from a
 * path in lpstrFile, else lpstrInitialDir, else the current directory. */
static void start_place(file_dialog *d, WCHAR *folder, WCHAR *name) {
    OPENFILENAMEW *ofn = d->ofn;
    folder[0] = 0;
    name[0] = 0;
    if (ofn->lpstrFile != NULL && ofn->lpstrFile[0] != 0) {
        WCHAR full[PATH_ROOM];
        GetFullPathNameW(ofn->lpstrFile, PATH_ROOM, full, NULL);
        const int start = name_start(ofn->lpstrFile);
        if (start > 0 && is_folder(full)) {
            wcopy(folder, full, PATH_ROOM);
        } else {
            wcopy(name, ofn->lpstrFile + start, PATH_ROOM);
            if (start > 0) {
                const int at = name_start(full);
                wcopy(folder, full, PATH_ROOM);
                folder[at > 3 ? at - 1 : at] = 0;
                if (!is_folder(folder)) {
                    folder[0] = 0;
                }
            }
        }
    }
    if (folder[0] == 0 && ofn->lpstrInitialDir != NULL && is_folder(ofn->lpstrInitialDir)) {
        GetFullPathNameW(ofn->lpstrInitialDir, PATH_ROOM, folder, NULL);
    }
    if (folder[0] == 0) {
        GetCurrentDirectoryW(PATH_ROOM, folder);
    }
}

/* The dialog ends 8 pixels below its lowest control left showing: hiding
 * Open as read-only and Help shortens it, as on Windows XP. */
static void fit_height(file_dialog *d) {
    int lowest = 0;
    for (HWND c = GetWindow(d->dialog, GW_CHILD); c != NULL; c = GetWindow(c, GW_HWNDNEXT)) {
        if (!(GetWindowLongW(c, GWL_STYLE) & WS_VISIBLE)) {
            continue;
        }
        const RECT r = rect_in_dialog(d->dialog, c);
        const int bottom = r.bottom;
        if (bottom > lowest) {
            lowest = bottom;
        }
    }
    RECT client;
    GetClientRect(d->dialog, &client);
    const int shrink = client.bottom - (lowest + 8);
    if (shrink > 0) {
        RECT frame;
        GetWindowRect(d->dialog, &frame);
        SetWindowPos(d->dialog, NULL, 0, 0, frame.right - frame.left, frame.bottom - frame.top - shrink,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

static void init_dialog(file_dialog *d) {
    OPENFILENAMEW *ofn = d->ofn;
    SetWindowLongW(d->dialog, GWL_EXSTYLE, GetWindowLongW(d->dialog, GWL_EXSTYLE) | WS_EX_CONTROLPARENT);
    if (ofn->lpstrTitle != NULL) {
        SetWindowTextW(d->dialog, ofn->lpstrTitle);
    } else if (d->save) {
        SetWindowTextW(d->dialog, L"Save As");
    }
    if (d->save) {
        SetDlgItemTextW(d->dialog, stc4, L"Save &in:");
        SetDlgItemTextW(d->dialog, stc2, L"Save as &type:");
        SetDlgItemTextW(d->dialog, IDOK, L"&Save");
    }
    d->look = GetDlgItem(d->dialog, cmb2);
    if (ofn->Flags & OFN_HIDEREADONLY) {
        HWND c = GetDlgItem(d->dialog, chx1);
        ShowWindow(c, SW_HIDE);
        EnableWindow(c, FALSE);
    } else if (ofn->Flags & OFN_READONLY) {
        CheckDlgButton(d->dialog, chx1, BST_CHECKED);
    }
    if (!(ofn->Flags & OFN_SHOWHELP)) {
        HWND c = GetDlgItem(d->dialog, pshHelp);
        ShowWindow(c, SW_HIDE);
        EnableWindow(c, FALSE);
    }
    fit_height(d);
    make_toolbar(d);
    make_view(d);
    fill_types(d);
    /* Both lists drop on Down (fixtures/filedlg, "save named"). */
    SendDlgItemMessageW(d->dialog, cmb1, CB_SETEXTENDEDUI, TRUE, 0);
    SendDlgItemMessageW(d->dialog, cmb2, CB_SETEXTENDEDUI, TRUE, 0);
    WCHAR folder[PATH_ROOM];
    WCHAR name[PATH_ROOM];
    start_place(d, folder, name);
    show_folder(d, folder, 0);
    make_hook_dialog(d);
    notify(d, CDN_INITDONE, NULL);
    notify(d, CDN_FOLDERCHANGE, NULL);
    /* An existing file is named without its extension, as Windows XP
     * shows it (fixtures/filedlg); the full name still counts. */
    WCHAR path[PATH_ROOM];
    join(path, d->folder, name, PATH_ROOM);
    const int ext = extension_start(name);
    if (ext > 1 && d->folder[0] != 0 && exists(path) && !is_folder(path)) {
        wcopy(d->full_name, name, MAX_PATH);
        wcopy(d->shown_name, name, MAX_PATH);
        d->shown_name[ext - 1] = 0;
        name[ext - 1] = 0;
        /* The program's buffer loses the extension too: a cancelled
         * dialog leaves it so (fixtures/filedlg, "save existing file,
         * asked"). */
        WCHAR *given = d->ofn->lpstrFile;
        if (given != NULL) {
            const int dot = name_start(given) + extension_start(given + name_start(given)) - 1;
            if (dot > 0 && given[dot] == '.') {
                given[dot] = 0;
            }
        }
    }
    SetDlgItemTextW(d->dialog, edt1, name);
    /* The name starts selected, so typing replaces it (fixtures/filedlg,
     * "save named"). */
    SendDlgItemMessageW(d->dialog, edt1, EM_SETSEL, 0, -1);
    SetFocus(GetDlgItem(d->dialog, edt1));
}

/* ---- The dialog procedure -------------------------------------------------------------------- */

static void list_notified(file_dialog *d, const NMHDR *n) {
    if (n->hwndFrom != d->list) {
        return;
    }
    if (n->code == LVN_ITEMCHANGED) {
        const NMLISTVIEW *lv = (const NMLISTVIEW *)n;
        if (((lv->uNewState ^ lv->uOldState) & LVIS_SELECTED) == 0) {
            return;
        }
        if ((lv->uNewState & LVIS_SELECTED) && GetFocus() == d->list && lv->iItem >= 0 && lv->iItem < d->count &&
            !d->entries[lv->iItem].folder && d->folder[0] != 0) {
            SetDlgItemTextW(d->dialog, edt1, d->entries[lv->iItem].name);
        }
        notify(d, CDN_SELCHANGE, NULL);
    } else if (n->code == NM_DBLCLK) {
        const int at = ((const NMLISTVIEW *)n)->iItem;
        if (at >= 0 && at < d->count) {
            WCHAR path[PATH_ROOM];
            join(path, d->folder, d->entries[at].name, PATH_ROOM);
            if (d->entries[at].folder || d->folder[0] == 0) {
                go_to(d, path, 1);
            } else {
                SetDlgItemTextW(d->dialog, edt1, L"");
                choose_file(d, d->entries[at].name, path);
            }
        }
    }
}

static void view_menu(file_dialog *d) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | MF_CHECKED, CMD_VIEW_LIST, L"&List");
    RECT r;
    SendMessageW(d->toolbar, TB_GETRECT, CMD_VIEW_MENU, (LPARAM)&r);
    MapWindowPoints(d->toolbar, NULL, (POINT *)&r, 2);
    TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_TOPALIGN, r.left, r.bottom, 0, d->dialog, NULL);
    DestroyMenu(menu);
}

static const WCHAR *tool_tip(UINT_PTR id) {
    switch (id) {
    case CMD_BACK:
        return L"Back";
    case CMD_UP:
        return L"Up One Level";
    case CMD_NEW_FOLDER:
        return L"Create New Folder";
    case CMD_VIEW_MENU:
        return L"View Menu";
    default:
        return NULL;
    }
}

static INT_PTR CALLBACK file_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    file_dialog *d = (file_dialog *)GetPropW(h, L"SxwFileDialog");
    switch (msg) {
    case WM_INITDIALOG:
        d = (file_dialog *)l;
        d->dialog = h;
        SetPropW(h, L"SxwFileDialog", (HANDLE)d);
        init_dialog(d);
        return FALSE;
    case WM_MEASUREITEM: {
        MEASUREITEMSTRUCT *mi = (MEASUREITEMSTRUCT *)l;
        if (mi->CtlID == cmb2) {
            mi->itemHeight = 16;
            return TRUE;
        }
        return FALSE;
    }
    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT *di = (const DRAWITEMSTRUCT *)l;
        if (d != NULL && di->CtlID == cmb2) {
            draw_look(d, di);
            return TRUE;
        }
        return FALSE;
    }
    case WM_DESTROY:
        RemovePropW(h, L"SxwFileDialog");
        return FALSE;
    default:
        break;
    }
    if (d == NULL) {
        return FALSE;
    }
    if (msg >= CDM_FIRST && msg <= CDM_SETDEFEXT) {
        SetWindowLongW(h, DWL_MSGRESULT, (LONG)cdm(d, msg, w, l));
        return TRUE;
    }
    switch (msg) {
    case FD_TYPE_SETTLED:
        /* Only one, when the Save that followed sent its own first
         * (fixtures/filedlg, "save existing file as another type"). */
        if (d->selchange_due) {
            notify(d, CDN_SELCHANGE, NULL);
        }
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDOK:
            if (d->filter_index != (int)SendMessageW(GetDlgItem(h, cmb1), CB_GETCURSEL, 0, 0) + 1) {
                type_chosen(d);
            }
            accept(d);
            return TRUE;
        case IDCANCEL:
            cd_set_error(0);
            EndDialog(h, FALSE);
            return TRUE;
        case pshHelp:
            notify(d, CDN_HELP, NULL);
            return TRUE;
        case cmb1:
            if (HIWORD(w) == CBN_SELENDOK) {
                type_chosen(d);
            } else if (HIWORD(w) == CBN_CLOSEUP && d->type_closing) {
                d->type_closing = 0;
                notify(d, CDN_TYPECHANGE, NULL);
            }
            return TRUE;
        case cmb2:
            if (HIWORD(w) == CBN_DROPDOWN) {
                fill_look(d, 1);
            } else if (HIWORD(w) == CBN_SELENDOK) {
                const int at = (int)SendMessageW(d->look, CB_GETCURSEL, 0, 0);
                if (at >= 0 && at < d->look_count) {
                    WCHAR path[PATH_ROOM];
                    wcopy(path, d->look_items[at].kind == LOOK_FOLDER ? d->look_items[at].path : (const WCHAR *)L"",
                          PATH_ROOM);
                    go_to(d, path, 1);
                }
            } else if (HIWORD(w) == CBN_CLOSEUP) {
                fill_look(d, 0);
            }
            return TRUE;
        case CMD_BACK:
            go_back(d);
            return TRUE;
        case CMD_UP:
            go_up(d);
            return TRUE;
        case CMD_NEW_FOLDER:
            new_folder(d);
            return TRUE;
        default:
            return FALSE;
        }
    case WM_NOTIFY: {
        const NMHDR *n = (const NMHDR *)l;
        if (n->hwndFrom == d->toolbar && n->code == TBN_DROPDOWN) {
            view_menu(d);
            SetWindowLongW(h, DWL_MSGRESULT, TBDDRET_DEFAULT);
            return TRUE;
        }
        if (n->code == TTN_GETDISPINFOW) {
            NMTTDISPINFOW *tip = (NMTTDISPINFOW *)l;
            const WCHAR *text = tool_tip(n->idFrom);
            if (text != NULL) {
                tip->lpszText = (LPWSTR)text;
            }
            return TRUE;
        }
        list_notified(d, n);
        return FALSE;
    }
    default:
        return FALSE;
    }
}

/* ---- The entry points ------------------------------------------------------------------------ */

static BOOL run(OPENFILENAMEW *ofn, int save) {
    if (ofn == NULL || (ofn->lStructSize != OFN_SIZE_400 && ofn->lStructSize != OFN_SIZE_500)) {
        cd_set_error(CDERR_STRUCTSIZE);
        return FALSE;
    }
    cd_set_error(0);
    if (!save && (ofn->Flags & OFN_FILEMUSTEXIST)) {
        ofn->Flags |= OFN_PATHMUSTEXIST;
    }
    file_dialog *d = (file_dialog *)LocalAlloc(LPTR, sizeof(file_dialog));
    if (d == NULL) {
        cd_set_error(CDERR_MEMALLOCFAILURE);
        return FALSE;
    }
    d->ofn = ofn;
    d->save = save;
    if (ofn->lpstrDefExt != NULL) {
        wcopy(d->def_ext, ofn->lpstrDefExt, 64);
    }
    const INT_PTR result = DialogBoxParamW(cd_instance, MAKEINTRESOURCEW(NEWFILEOPENORD), ofn->hwndOwner, file_proc,
                                           (LPARAM)d);
    if (d->places != NULL) {
        ImageList_Destroy(d->places);
    }
    if (d->tools != NULL) {
        ImageList_Destroy(d->tools);
    }
    if (d->entries != NULL) {
        LocalFree(d->entries);
    }
    LocalFree(d);
    if (result == -1) {
        cd_set_error(CDERR_DIALOGFAILURE);
        return FALSE;
    }
    return result == TRUE;
}

BOOL WINAPI GetOpenFileNameW(LPOPENFILENAMEW lpofn) {
    return run(lpofn, 0);
}

BOOL WINAPI GetSaveFileNameW(LPOPENFILENAMEW lpofn) {
    return run(lpofn, 1);
}
