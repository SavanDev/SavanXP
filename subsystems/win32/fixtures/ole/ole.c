/*
 * ole.exe -- The WP9 fixture of what WordPad and MFC ask of OLE
 * (WIN32_WORDPAD_ROADMAP.md, WP9): ole32.dll and oledlg.dll, Microsoft's on
 * Windows XP and SSW's here.
 *
 * It initializes COM and OLE in turn, registers and revokes a drop target
 * (before OLE too), turns class identifiers into text and back, asks the
 * registry for a class that is not there, asks the OLE clipboard, releases
 * a storage medium, makes file monikers and compares them, registers them
 * in the running object table and finds them there, and asks oledlg to put
 * an object's verbs in a menu when there is no object. Reference counts are
 * written only for what Windows does not marshal.
 */
#include <windows.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

typedef long HRESULT;
typedef unsigned long ULONG;

typedef struct guid {
    DWORD Data1;
    WORD Data2;
    WORD Data3;
    BYTE Data4[8];
} guid;

DECLSPEC_IMPORT HRESULT WINAPI CoInitialize(void *reserved);
DECLSPEC_IMPORT void WINAPI CoUninitialize(void);
DECLSPEC_IMPORT HRESULT WINAPI OleInitialize(void *reserved);
DECLSPEC_IMPORT void WINAPI OleUninitialize(void);
DECLSPEC_IMPORT int WINAPI StringFromGUID2(const guid *g, WCHAR *text, int capacity);
DECLSPEC_IMPORT HRESULT WINAPI StringFromCLSID(const guid *g, WCHAR **text);
DECLSPEC_IMPORT HRESULT WINAPI CLSIDFromString(const WCHAR *text, guid *g);
DECLSPEC_IMPORT HRESULT WINAPI OleRegGetUserType(const guid *g, DWORD form, WCHAR **text);
DECLSPEC_IMPORT void WINAPI CoTaskMemFree(void *p);
DECLSPEC_IMPORT HRESULT WINAPI RegisterDragDrop(HWND hwnd, void *target);
DECLSPEC_IMPORT HRESULT WINAPI RevokeDragDrop(HWND hwnd);
DECLSPEC_IMPORT HRESULT WINAPI OleFlushClipboard(void);
DECLSPEC_IMPORT HRESULT WINAPI OleIsCurrentClipboard(void *data);
DECLSPEC_IMPORT void WINAPI ReleaseStgMedium(void *medium);
DECLSPEC_IMPORT HRESULT WINAPI CreateFileMoniker(const WCHAR *path, void **moniker);
DECLSPEC_IMPORT HRESULT WINAPI GetRunningObjectTable(DWORD reserved, void **table);
DECLSPEC_IMPORT HRESULT WINAPI CreateBindCtx(DWORD reserved, void **bc);
DECLSPEC_IMPORT BOOL WINAPI OleUIAddVerbMenuW(void *object, const WCHAR *type, HMENU menu, UINT pos, UINT first,
                                              UINT last, BOOL convert, UINT convert_id, HMENU *submenu);
DECLSPEC_IMPORT UINT WINAPI OleUIInsertObjectW(void *data);
DECLSPEC_IMPORT UINT WINAPI OleUIPasteSpecialW(void *data);

static void say_hr(HRESULT hr) {
    say_hex((unsigned long)hr);
}

/* ---- An object that counts its references ---------------------------------------------- */

typedef struct object object;

typedef struct object_vtbl {
    HRESULT(WINAPI *QueryInterface)(object *self, const guid *iid, void **out);
    ULONG(WINAPI *AddRef)(object *self);
    ULONG(WINAPI *Release)(object *self);
    /* IDropTarget's four, never called here */
    HRESULT(WINAPI *DragEnter)(object *self, void *data, DWORD keys, POINT pt, DWORD *effect);
    HRESULT(WINAPI *DragOver)(object *self, DWORD keys, POINT pt, DWORD *effect);
    HRESULT(WINAPI *DragLeave)(object *self);
    HRESULT(WINAPI *Drop)(object *self, void *data, DWORD keys, POINT pt, DWORD *effect);
} object_vtbl;

struct object {
    const object_vtbl *lpVtbl;
    long refs;
};

static int is_unknown_or(const guid *iid, DWORD other) {
    static const BYTE k_tail[8] = {0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    if ((iid->Data1 != 0 && iid->Data1 != other) || iid->Data2 != 0 || iid->Data3 != 0) {
        return 0;
    }
    for (int i = 0; i < 8; ++i) {
        if (iid->Data4[i] != k_tail[i]) {
            return 0;
        }
    }
    return 1;
}

static HRESULT WINAPI obj_query(object *self, const guid *iid, void **out) {
    if (is_unknown_or(iid, 0x00000122u)) { /* IDropTarget */
        *out = self;
        ++self->refs;
        return 0;
    }
    *out = NULL;
    return (HRESULT)0x80004002L;
}
static ULONG WINAPI obj_add_ref(object *self) {
    return (ULONG)++self->refs;
}
static ULONG WINAPI obj_release(object *self) {
    return (ULONG)--self->refs;
}
static HRESULT WINAPI obj_enter(object *s, void *d, DWORD k, POINT p, DWORD *e) {
    (void)s, (void)d, (void)k, (void)p, (void)e;
    return 0;
}
static HRESULT WINAPI obj_over(object *s, DWORD k, POINT p, DWORD *e) {
    (void)s, (void)k, (void)p, (void)e;
    return 0;
}
static HRESULT WINAPI obj_leave(object *s) {
    (void)s;
    return 0;
}
static HRESULT WINAPI obj_drop(object *s, void *d, DWORD k, POINT p, DWORD *e) {
    (void)s, (void)d, (void)k, (void)p, (void)e;
    return 0;
}
static const object_vtbl k_object_vtbl = {obj_query, obj_add_ref, obj_release, obj_enter,
                                          obj_over,  obj_leave,   obj_drop};

/* ---- Monikers and the table, as far as this fixture calls them -------------------------- */

typedef struct moniker moniker;
typedef struct moniker_vtbl {
    HRESULT(WINAPI *QueryInterface)(moniker *self, const guid *iid, void **out);
    ULONG(WINAPI *AddRef)(moniker *self);
    ULONG(WINAPI *Release)(moniker *self);
    HRESULT(WINAPI *GetClassID)(moniker *self, guid *clsid);
    void *persist[4];
    void *bind[2];
    HRESULT(WINAPI *Reduce)(moniker *self, void *bc, DWORD how_far, moniker **left, moniker **reduced);
    void *compose;
    void *enumerate;
    HRESULT(WINAPI *IsEqual)(moniker *self, moniker *other);
    void *hash_running_time_inverse_prefix_relative[6];
    HRESULT(WINAPI *GetDisplayName)(moniker *self, void *bc, moniker *left, WCHAR **name);
    void *parse;
    HRESULT(WINAPI *IsSystemMoniker)(moniker *self, DWORD *mksys);
} moniker_vtbl;
struct moniker {
    const moniker_vtbl *lpVtbl;
};

typedef struct table table;
typedef struct table_vtbl {
    HRESULT(WINAPI *QueryInterface)(table *self, const guid *iid, void **out);
    ULONG(WINAPI *AddRef)(table *self);
    ULONG(WINAPI *Release)(table *self);
    HRESULT(WINAPI *Register)(table *self, DWORD flags, object *o, moniker *name, DWORD *cookie);
    HRESULT(WINAPI *Revoke)(table *self, DWORD cookie);
    HRESULT(WINAPI *IsRunning)(table *self, moniker *name);
    HRESULT(WINAPI *GetObject)(table *self, moniker *name, object **out);
} table_vtbl;
struct table {
    const table_vtbl *lpVtbl;
};

/* ---- Steps ---------------------------------------------------------------------------- */

static HWND g_main;

static void initializing(void) {
    line("CoInitialize");
    say_hr(CoInitialize(NULL));
    line("OleInitialize");
    say_hr(OleInitialize(NULL));
    line("OleInitialize again");
    say_hr(OleInitialize(NULL));
    line("CoInitialize again");
    say_hr(CoInitialize(NULL));
    CoUninitialize();
    OleUninitialize();
    OleUninitialize();
    CoUninitialize();
}

static void identifiers(void) {
    const guid g = {0x73FDDC80, 0xAEA9, 0x101A, {0x98, 0xA7, 0x00, 0xAA, 0x00, 0x37, 0x49, 0x59}};
    WCHAR text[64];
    line("StringFromGUID2 38");
    say_int(StringFromGUID2(&g, text, 38));
    line("StringFromGUID2 39");
    const int n = StringFromGUID2(&g, text, 39);
    say_int(n);
    say(" ");
    say_w(text);
    WCHAR *owned = NULL;
    line("StringFromCLSID");
    say_hr(StringFromCLSID(&g, &owned));
    if (owned != NULL) {
        say(" ");
        say_w(owned);
        CoTaskMemFree(owned);
    }
    static const char *const k_texts[] = {
        "{73fddc80-aea9-101a-98a7-00aa00374959}", "73FDDC80-AEA9-101A-98A7-00AA00374959",
        "{73FDDC80-AEA9-101A-98A7-00AA0037495G}", "{73FDDC80-AEA9-101A-98A7-00AA00374959}x",
        "{73FDDC80-AEA9-101A-98A7-00AA0037495}", "", 0};
    for (int i = 0; i <= 6; ++i) {
        WCHAR wide[64];
        int k = 0;
        if (k_texts[i] != 0) {
            for (; k_texts[i][k] != 0; ++k) {
                wide[k] = (WCHAR)k_texts[i][k];
            }
        }
        wide[k] = 0;
        guid out = {0x11111111, 0x2222, 0x3333, {4, 4, 4, 4, 4, 4, 4, 4}};
        line("CLSIDFromString ");
        say(k_texts[i] != 0 ? "[" : "NULL");
        if (k_texts[i] != 0) {
            say(k_texts[i]);
            say("]");
        }
        say(" -> ");
        say_hr(CLSIDFromString(i == 6 ? NULL : wide, &out));
        say(" ");
        say_hex(out.Data1);
        say(" ");
        say_hex(out.Data4[7]);
    }
    const guid missing = {0x5A5A5A5A, 0x1234, 0x5678, {1, 2, 3, 4, 5, 6, 7, 8}};
    for (DWORD form = 1; form <= 3; ++form) {
        WCHAR *name = (WCHAR *)1;
        line("OleRegGetUserType unregistered form ");
        say_int((long)form);
        say(" -> ");
        say_hr(OleRegGetUserType(&missing, form, &name));
        say(name == NULL ? " NULL" : " set");
    }
}

static void drop_targets(void) {
    object target = {&k_object_vtbl, 1};
    line("RegisterDragDrop before OleInitialize");
    say_hr(RegisterDragDrop(g_main, &target));
    OleInitialize(NULL);
    line("RegisterDragDrop NULL target");
    say_hr(RegisterDragDrop(g_main, NULL));
    line("RegisterDragDrop bad window");
    say_hr(RegisterDragDrop((HWND)0x1234, &target));
    line("RegisterDragDrop");
    say_hr(RegisterDragDrop(g_main, &target));
    say(" refs ");
    say_int(target.refs);
    line("RegisterDragDrop again");
    say_hr(RegisterDragDrop(g_main, &target));
    line("RevokeDragDrop");
    say_hr(RevokeDragDrop(g_main));
    say(" refs ");
    say_int(target.refs);
    line("RevokeDragDrop again");
    say_hr(RevokeDragDrop(g_main));
    line("RevokeDragDrop bad window");
    say_hr(RevokeDragDrop((HWND)0x1234));
}

typedef struct medium {
    DWORD tymed;
    HGLOBAL global;
    void *owner;
} medium;

static void clipboard_and_mediums(void) {
    line("OleIsCurrentClipboard NULL");
    say_hr(OleIsCurrentClipboard(NULL));
    line("OleFlushClipboard");
    say_hr(OleFlushClipboard());
    medium m = {1, GlobalAlloc(GMEM_MOVEABLE, 16), NULL};
    ReleaseStgMedium(&m);
    line("ReleaseStgMedium HGLOBAL: tymed ");
    say_int((long)m.tymed);
    say(m.global == NULL ? " handle NULL" : " handle kept");
    object owner = {&k_object_vtbl, 1};
    medium owned = {1, GlobalAlloc(GMEM_MOVEABLE, 16), &owner};
    HGLOBAL kept = owned.global;
    ReleaseStgMedium(&owned);
    line("ReleaseStgMedium with an owner: refs ");
    say_int(owner.refs);
    say(GlobalSize(kept) != 0 ? " memory kept" : " memory freed");
    GlobalFree(kept);
}

static void monikers(void) {
    moniker *a = NULL;
    moniker *b = NULL;
    moniker *c = NULL;
    line("CreateFileMoniker");
    say_hr(CreateFileMoniker(W("C:\\docs\\Letter.rtf"), (void **)&a));
    CreateFileMoniker(W("c:\\DOCS\\letter.RTF"), (void **)&b);
    CreateFileMoniker(W("C:\\docs\\Other.rtf"), (void **)&c);
    if (a == NULL || b == NULL || c == NULL) {
        return;
    }
    WCHAR *name = NULL;
    line("GetDisplayName no bind context");
    say_hr(a->lpVtbl->GetDisplayName(a, NULL, NULL, &name));
    moniker *reduced = NULL;
    line("Reduce no bind context");
    say_hr(a->lpVtbl->Reduce(a, NULL, 0, NULL, &reduced));
    say(reduced == NULL ? " NULL" : " set");
    object *bc = NULL;
    line("CreateBindCtx");
    say_hr(CreateBindCtx(0, (void **)&bc));
    if (bc == NULL) {
        return;
    }
    name = NULL;
    line("GetDisplayName");
    say_hr(a->lpVtbl->GetDisplayName(a, bc, NULL, &name));
    if (name != NULL) {
        say(" ");
        say_w(name);
        CoTaskMemFree(name);
    }
    DWORD mksys = 0;
    line("IsSystemMoniker");
    say_hr(a->lpVtbl->IsSystemMoniker(a, &mksys));
    say(" ");
    say_int((long)mksys);
    guid clsid = {0};
    line("GetClassID");
    say_hr(a->lpVtbl->GetClassID(a, &clsid));
    say(" ");
    say_hex(clsid.Data1);
    line("IsEqual other case");
    say_hr(a->lpVtbl->IsEqual(a, b));
    line("IsEqual other file");
    say_hr(a->lpVtbl->IsEqual(a, c));
    line("Reduce");
    say_hr(a->lpVtbl->Reduce(a, bc, 0, NULL, &reduced));
    say(reduced == a ? " itself" : " another");
    if (reduced != NULL) {
        reduced->lpVtbl->Release(reduced);
    }

    table *rot = NULL;
    line("GetRunningObjectTable 1");
    say_hr(GetRunningObjectTable(1, (void **)&rot));
    line("GetRunningObjectTable 0");
    say_hr(GetRunningObjectTable(0, (void **)&rot));
    if (rot == NULL) {
        return;
    }
    object doc = {&k_object_vtbl, 1};
    DWORD first = 0;
    DWORD second = 0;
    line("Register");
    say_hr(rot->lpVtbl->Register(rot, 0, &doc, a, &first));
    say(first != 0 ? " cookie" : " no cookie");
    line("IsRunning same file");
    say_hr(rot->lpVtbl->IsRunning(rot, b));
    line("IsRunning other file");
    say_hr(rot->lpVtbl->IsRunning(rot, c));
    object *found = NULL;
    line("GetObject");
    say_hr(rot->lpVtbl->GetObject(rot, b, &found));
    say(found == &doc ? " the document" : " not it");
    if (found != NULL) {
        found->lpVtbl->Release(found);
    }
    line("Register again");
    say_hr(rot->lpVtbl->Register(rot, 0, &doc, b, &second));
    say(second != 0 && second != first ? " another cookie" : " same or none");
    line("Revoke");
    say_hr(rot->lpVtbl->Revoke(rot, first));
    line("IsRunning after one revoke");
    say_hr(rot->lpVtbl->IsRunning(rot, a));
    line("Revoke the other");
    say_hr(rot->lpVtbl->Revoke(rot, second));
    line("IsRunning after both");
    say_hr(rot->lpVtbl->IsRunning(rot, a));
    found = (object *)1;
    line("GetObject after both");
    say_hr(rot->lpVtbl->GetObject(rot, a, &found));
    say(found == NULL ? " NULL" : " set");
    line("Revoke again");
    say_hr(rot->lpVtbl->Revoke(rot, first));
    rot->lpVtbl->Release(rot);
    bc->lpVtbl->Release(bc);
    a->lpVtbl->Release(a);
    b->lpVtbl->Release(b);
    c->lpVtbl->Release(c);
}

static void verb_menu(void) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 100, W("&Before"));
    AppendMenuW(menu, MF_STRING, 101, W("O&bject placeholder"));
    AppendMenuW(menu, MF_STRING, 102, W("&After"));
    HMENU sub = (HMENU)1;
    line("OleUIAddVerbMenuW no object");
    say_int(OleUIAddVerbMenuW(NULL, W("Thing"), menu, 1, 500, 600, TRUE, 700, &sub));
    say(sub == NULL ? " submenu NULL" : " submenu set");
    const int count = GetMenuItemCount(menu);
    line("  items ");
    say_int(count);
    for (int i = 0; i < count; ++i) {
        WCHAR text[64];
        GetMenuStringW(menu, (UINT)i, text, 64, MF_BYPOSITION);
        line("  item ");
        say_int(i);
        say(" id ");
        say_int((long)GetMenuItemID(menu, i));
        say(" state ");
        say_hex(GetMenuState(menu, (UINT)i, MF_BYPOSITION));
        say(" ");
        say_w(text);
    }
    line("OleUIAddVerbMenuW no menu");
    say_int(OleUIAddVerbMenuW(NULL, W("Thing"), NULL, 1, 500, 600, TRUE, 700, &sub));
    DestroyMenu(menu);
    line("OleUIInsertObjectW NULL");
    say_int((long)OleUIInsertObjectW(NULL));
    line("OleUIPasteSpecialW NULL");
    say_int((long)OleUIPasteSpecialW(NULL));
}

void start(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = W("OleFixture");
    RegisterClassW(&wc);
    g_main = CreateWindowExW(0, W("OleFixture"), W("ole"), WS_OVERLAPPEDWINDOW, 40, 40, 200, 100, NULL, NULL,
                             wc.hInstance, NULL);
    say("ole.exe");
    initializing();
    identifiers();
    drop_targets();
    clipboard_and_mediums();
    monikers();
    verb_menu();
    OleUninitialize();
    DestroyWindow(g_main);
    say("\r\n");
    ExitProcess(0);
}
