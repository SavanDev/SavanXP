/*
 * ole32.dll -- file monikers and the running object table
 * (WIN32_WORDPAD_ROADMAP.md, WP9). MFC registers each document it opens or
 * saves under a file moniker of its path, and tells the user "the document
 * may already be open" when it cannot: their failure is not tolerated, as
 * WP9 measured, so both are here. There is one apartment and no other
 * process asks, so the table is the process's alone and a moniker names a
 * path and nothing else: binding through one finds nothing to start. Bind
 * contexts are here for the monikers' sake.
 */
#include <windows.h>

typedef unsigned int u32;
typedef long HRESULT;
typedef unsigned long ULONG;

LPVOID WINAPI CoTaskMemAlloc(SIZE_T cb);
__declspec(dllimport) void *WINAPI SxwHeapAllocate(u32 size, u32 zero);
__declspec(dllimport) int WINAPI SxwHeapFree(void *pointer);

#define S_OK 0L
#define S_FALSE 1L
#define E_NOTIMPL ((HRESULT)0x80004001L)
#define E_NOINTERFACE ((HRESULT)0x80004002L)
#define E_POINTER ((HRESULT)0x80004003L)
#define E_INVALIDARG ((HRESULT)0x80070057L)
#define E_OUTOFMEMORY ((HRESULT)0x8007000EL)
#define MK_S_REDUCED_TO_SELF ((HRESULT)0x000401E2L)
#define MK_S_MONIKERALREADYREGISTERED ((HRESULT)0x000401E7L)
#define MK_E_UNAVAILABLE ((HRESULT)0x800401E3L)
#define MK_E_NOINVERSE ((HRESULT)0x800401ECL)
#define MK_E_NOPREFIX ((HRESULT)0x800401EEL)
#define MK_E_NOTBOUND ((HRESULT)0x800401E9L)
#define E_FAIL ((HRESULT)0x80004005L)
#define MKSYS_FILEMONIKER 2u
#define ROTFLAGS_REGISTRATIONKEEPSALIVE 1u

typedef struct guid {
    DWORD Data1;
    WORD Data2;
    WORD Data3;
    BYTE Data4[8];
} guid;

/* The OLE interfaces' identifiers: {000000xx-0000-0000-C000-000000000046}. */
static int is_ole_iid(const guid *iid, DWORD data1) {
    static const BYTE k_tail[8] = {0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    if (iid == NULL || iid->Data1 != data1 || iid->Data2 != 0 || iid->Data3 != 0) {
        return 0;
    }
    for (int i = 0; i < 8; ++i) {
        if (iid->Data4[i] != k_tail[i]) {
            return 0;
        }
    }
    return 1;
}

#define IID_IUNKNOWN 0x00000000u
#define IID_IMONIKER 0x0000000Fu
#define IID_IRUNNINGOBJECTTABLE 0x00000010u
#define IID_IPERSISTSTREAM 0x00000109u
#define IID_IPERSIST 0x0000010Cu
#define CLSID_FILEMONIKER 0x00000303u

typedef struct unknown unknown;

typedef struct unknown_vtbl {
    HRESULT(WINAPI *QueryInterface)(unknown *self, const guid *iid, void **object);
    ULONG(WINAPI *AddRef)(unknown *self);
    ULONG(WINAPI *Release)(unknown *self);
} unknown_vtbl;

struct unknown {
    const unknown_vtbl *lpVtbl;
};

/* ---- File monikers ------------------------------------------------------------------------ */

typedef struct moniker moniker;

typedef struct moniker_vtbl {
    HRESULT(WINAPI *QueryInterface)(moniker *self, const guid *iid, void **object);
    ULONG(WINAPI *AddRef)(moniker *self);
    ULONG(WINAPI *Release)(moniker *self);
    HRESULT(WINAPI *GetClassID)(moniker *self, guid *clsid);
    HRESULT(WINAPI *IsDirty)(moniker *self);
    HRESULT(WINAPI *Load)(moniker *self, void *stream);
    HRESULT(WINAPI *Save)(moniker *self, void *stream, BOOL clear_dirty);
    HRESULT(WINAPI *GetSizeMax)(moniker *self, void *size);
    HRESULT(WINAPI *BindToObject)(moniker *self, void *bc, moniker *left, const guid *iid, void **object);
    HRESULT(WINAPI *BindToStorage)(moniker *self, void *bc, moniker *left, const guid *iid, void **object);
    HRESULT(WINAPI *Reduce)(moniker *self, void *bc, DWORD how_far, moniker **left, moniker **reduced);
    HRESULT(WINAPI *ComposeWith)(moniker *self, moniker *right, BOOL only_if_not_generic, moniker **composite);
    HRESULT(WINAPI *Enum)(moniker *self, BOOL forward, void **enumerator);
    HRESULT(WINAPI *IsEqual)(moniker *self, moniker *other);
    HRESULT(WINAPI *Hash)(moniker *self, DWORD *hash);
    HRESULT(WINAPI *IsRunning)(moniker *self, void *bc, moniker *left, moniker *newly_running);
    HRESULT(WINAPI *GetTimeOfLastChange)(moniker *self, void *bc, moniker *left, FILETIME *time);
    HRESULT(WINAPI *Inverse)(moniker *self, moniker **inverse);
    HRESULT(WINAPI *CommonPrefixWith)(moniker *self, moniker *other, moniker **prefix);
    HRESULT(WINAPI *RelativePathTo)(moniker *self, moniker *other, moniker **relative);
    HRESULT(WINAPI *GetDisplayName)(moniker *self, void *bc, moniker *left, LPWSTR *name);
    HRESULT(WINAPI *ParseDisplayName)(moniker *self, void *bc, moniker *left, LPWSTR name, ULONG *eaten,
                                      moniker **out);
    HRESULT(WINAPI *IsSystemMoniker)(moniker *self, DWORD *mksys);
} moniker_vtbl;

struct moniker {
    const moniker_vtbl *lpVtbl;
    ULONG refs;
    u32 length;
    WCHAR path[1]; /* length + 1 units */
};

static const moniker_vtbl k_file_moniker;

static moniker *file_moniker_of(moniker *m) {
    return m != NULL && m->lpVtbl == &k_file_moniker ? m : NULL;
}

static WCHAR upper(WCHAR c) {
    return c >= 'a' && c <= 'z' ? (WCHAR)(c - 'a' + 'A') : c;
}

static HRESULT none(void **out, HRESULT hr) {
    if (out != NULL) {
        *out = NULL;
    }
    return hr;
}

static HRESULT WINAPI fm_query(moniker *self, const guid *iid, void **object) {
    if (object == NULL) {
        return E_POINTER;
    }
    if (is_ole_iid(iid, IID_IUNKNOWN) || is_ole_iid(iid, IID_IPERSIST) || is_ole_iid(iid, IID_IPERSISTSTREAM) ||
        is_ole_iid(iid, IID_IMONIKER)) {
        *object = self;
        ++self->refs;
        return S_OK;
    }
    return none(object, E_NOINTERFACE);
}

static ULONG WINAPI fm_add_ref(moniker *self) {
    return ++self->refs;
}

static ULONG WINAPI fm_release(moniker *self) {
    const ULONG refs = --self->refs;
    if (refs == 0u) {
        SxwHeapFree(self);
    }
    return refs;
}

static HRESULT WINAPI fm_class(moniker *self, guid *clsid) {
    (void)self;
    if (clsid == NULL) {
        return E_POINTER;
    }
    static const guid k_clsid = {CLSID_FILEMONIKER, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    *clsid = k_clsid;
    return S_OK;
}

static HRESULT WINAPI fm_is_dirty(moniker *self) {
    (void)self;
    return S_FALSE;
}

static HRESULT WINAPI fm_load(moniker *self, void *stream) {
    (void)self;
    (void)stream;
    return E_NOTIMPL;
}

static HRESULT WINAPI fm_save(moniker *self, void *stream, BOOL clear_dirty) {
    (void)self;
    (void)stream;
    (void)clear_dirty;
    return E_NOTIMPL;
}

static HRESULT WINAPI fm_size_max(moniker *self, void *size) {
    (void)self;
    (void)size;
    return E_NOTIMPL;
}

static HRESULT WINAPI fm_bind(moniker *self, void *bc, moniker *left, const guid *iid, void **object) {
    (void)self;
    (void)bc;
    (void)left;
    (void)iid;
    return none(object, MK_E_UNAVAILABLE);
}

/* Windows XP's file moniker wants a bind context for this and for its
 * display name, and refuses without one (fixtures/ole). */
static HRESULT WINAPI fm_reduce(moniker *self, void *bc, DWORD how_far, moniker **left, moniker **reduced) {
    (void)how_far;
    (void)left;
    if (reduced == NULL || bc == NULL) {
        return E_INVALIDARG;
    }
    *reduced = self;
    ++self->refs;
    return MK_S_REDUCED_TO_SELF;
}

static HRESULT WINAPI fm_compose(moniker *self, moniker *right, BOOL only_if_not_generic, moniker **composite) {
    (void)self;
    (void)right;
    (void)only_if_not_generic;
    return none((void **)composite, E_NOTIMPL);
}

static HRESULT WINAPI fm_enum(moniker *self, BOOL forward, void **enumerator) {
    (void)self;
    (void)forward;
    return none(enumerator, S_OK); /* a file moniker has no parts */
}

static HRESULT WINAPI fm_is_equal(moniker *self, moniker *other) {
    const moniker *o = file_moniker_of(other);
    if (o == NULL || o->length != self->length) {
        return S_FALSE;
    }
    for (u32 i = 0; i < self->length; ++i) {
        if (upper(self->path[i]) != upper(o->path[i])) {
            return S_FALSE;
        }
    }
    return S_OK;
}

static HRESULT WINAPI fm_hash(moniker *self, DWORD *hash) {
    if (hash == NULL) {
        return E_POINTER;
    }
    DWORD h = 0;
    for (u32 i = 0; i < self->length; ++i) {
        h = h * 31u + upper(self->path[i]);
    }
    *hash = h;
    return S_OK;
}

static HRESULT rot_find_time(moniker *name, FILETIME *time, int *found);

static HRESULT WINAPI fm_is_running(moniker *self, void *bc, moniker *left, moniker *newly_running) {
    (void)bc;
    (void)left;
    if (newly_running != NULL && fm_is_equal(self, newly_running) == S_OK) {
        return S_OK;
    }
    int found = 0;
    rot_find_time(self, NULL, &found);
    return found ? S_OK : S_FALSE;
}

static HRESULT WINAPI fm_time(moniker *self, void *bc, moniker *left, FILETIME *time) {
    (void)bc;
    (void)left;
    if (time == NULL) {
        return E_POINTER;
    }
    int found = 0;
    return rot_find_time(self, time, &found);
}

static HRESULT WINAPI fm_inverse(moniker *self, moniker **inverse) {
    (void)self;
    return none((void **)inverse, MK_E_NOINVERSE);
}

static HRESULT WINAPI fm_prefix(moniker *self, moniker *other, moniker **prefix) {
    (void)self;
    (void)other;
    return none((void **)prefix, MK_E_NOPREFIX);
}

static HRESULT WINAPI fm_relative(moniker *self, moniker *other, moniker **relative) {
    (void)self;
    (void)other;
    return none((void **)relative, E_NOTIMPL);
}

static HRESULT WINAPI fm_display(moniker *self, void *bc, moniker *left, LPWSTR *name) {
    (void)left;
    if (name == NULL || bc == NULL) {
        return E_INVALIDARG;
    }
    *name = (LPWSTR)CoTaskMemAlloc((self->length + 1u) * sizeof(WCHAR));
    if (*name == NULL) {
        return E_OUTOFMEMORY;
    }
    for (u32 i = 0; i <= self->length; ++i) {
        (*name)[i] = self->path[i];
    }
    return S_OK;
}

static HRESULT WINAPI fm_parse(moniker *self, void *bc, moniker *left, LPWSTR name, ULONG *eaten, moniker **out) {
    (void)self;
    (void)bc;
    (void)left;
    (void)name;
    if (eaten != NULL) {
        *eaten = 0;
    }
    return none((void **)out, E_NOTIMPL);
}

static HRESULT WINAPI fm_system(moniker *self, DWORD *mksys) {
    (void)self;
    if (mksys == NULL) {
        return E_POINTER;
    }
    *mksys = MKSYS_FILEMONIKER;
    return S_OK;
}

static const moniker_vtbl k_file_moniker = {
    fm_query,   fm_add_ref, fm_release,  fm_class,    fm_is_dirty, fm_load,     fm_save,      fm_size_max,
    fm_bind,    fm_bind,    fm_reduce,   fm_compose,  fm_enum,     fm_is_equal, fm_hash,      fm_is_running,
    fm_time,    fm_inverse, fm_prefix,   fm_relative, fm_display,  fm_parse,    fm_system,
};

/* The path as given; Windows keeps it so, and shows it so again. */
HRESULT WINAPI CreateFileMoniker(LPCWSTR lpszPathName, void **ppmk) {
    if (ppmk == NULL) {
        return E_INVALIDARG;
    }
    *ppmk = NULL;
    if (lpszPathName == NULL) {
        return E_INVALIDARG;
    }
    u32 length = 0;
    while (lpszPathName[length] != 0) {
        ++length;
    }
    moniker *m = (moniker *)SxwHeapAllocate(sizeof(moniker) + length * sizeof(WCHAR), 0);
    if (m == NULL) {
        return E_OUTOFMEMORY;
    }
    m->lpVtbl = &k_file_moniker;
    m->refs = 1;
    m->length = length;
    for (u32 i = 0; i <= length; ++i) {
        m->path[i] = lpszPathName[i];
    }
    *ppmk = m;
    return S_OK;
}

/* ---- The running object table ------------------------------------------------------------- */

typedef struct registration {
    DWORD cookie; /* 0 for a free entry */
    moniker *name;
    unknown *object;
    int strong;
    FILETIME changed;
} registration;

#define MAX_REGISTRATIONS 64

static registration g_running[MAX_REGISTRATIONS];
static DWORD g_next_cookie = 1;

static int same_name(moniker *a, moniker *b) {
    return a->lpVtbl->IsEqual(a, b) == S_OK;
}

static registration *find_running(moniker *name) {
    for (u32 i = 0; i < MAX_REGISTRATIONS; ++i) {
        if (g_running[i].cookie != 0u && same_name(g_running[i].name, name)) {
            return &g_running[i];
        }
    }
    return NULL;
}

static HRESULT rot_find_time(moniker *name, FILETIME *time, int *found) {
    registration *r = find_running(name);
    *found = r != NULL;
    if (r == NULL) {
        return MK_E_UNAVAILABLE;
    }
    if (time != NULL) {
        *time = r->changed;
    }
    return S_OK;
}

typedef struct running_table running_table;

typedef struct running_table_vtbl {
    HRESULT(WINAPI *QueryInterface)(running_table *self, const guid *iid, void **object);
    ULONG(WINAPI *AddRef)(running_table *self);
    ULONG(WINAPI *Release)(running_table *self);
    HRESULT(WINAPI *Register)(running_table *self, DWORD flags, unknown *object, moniker *name, DWORD *cookie);
    HRESULT(WINAPI *Revoke)(running_table *self, DWORD cookie);
    HRESULT(WINAPI *IsRunning)(running_table *self, moniker *name);
    HRESULT(WINAPI *GetObject)(running_table *self, moniker *name, unknown **object);
    HRESULT(WINAPI *NoteChangeTime)(running_table *self, DWORD cookie, FILETIME *time);
    HRESULT(WINAPI *GetTimeOfLastChange)(running_table *self, moniker *name, FILETIME *time);
    HRESULT(WINAPI *EnumRunning)(running_table *self, void **enumerator);
} running_table_vtbl;

struct running_table {
    const running_table_vtbl *lpVtbl;
};

static HRESULT WINAPI rot_query(running_table *self, const guid *iid, void **object) {
    if (object == NULL) {
        return E_POINTER;
    }
    if (is_ole_iid(iid, IID_IUNKNOWN) || is_ole_iid(iid, IID_IRUNNINGOBJECTTABLE)) {
        *object = self;
        return S_OK;
    }
    return none(object, E_NOINTERFACE);
}

/* The table lives as long as the process. */
static ULONG WINAPI rot_add_ref(running_table *self) {
    (void)self;
    return 2;
}

static ULONG WINAPI rot_release(running_table *self) {
    (void)self;
    return 1;
}

/* The name is kept with a reference; the object with one only for a
 * registration that keeps it alive, as Windows holds a weak one otherwise.
 * A name already registered is registered again, and said so. */
static HRESULT WINAPI rot_register(running_table *self, DWORD flags, unknown *object, moniker *name, DWORD *cookie) {
    (void)self;
    if (cookie != NULL) {
        *cookie = 0;
    }
    if (object == NULL || name == NULL || cookie == NULL) {
        return E_INVALIDARG;
    }
    const HRESULT hr = find_running(name) != NULL ? MK_S_MONIKERALREADYREGISTERED : S_OK;
    for (u32 i = 0; i < MAX_REGISTRATIONS; ++i) {
        registration *r = &g_running[i];
        if (r->cookie == 0u) {
            r->cookie = g_next_cookie++;
            r->name = name;
            r->object = object;
            r->strong = (flags & ROTFLAGS_REGISTRATIONKEEPSALIVE) != 0u;
            r->changed.dwLowDateTime = 0;
            r->changed.dwHighDateTime = 0;
            GetSystemTimeAsFileTime(&r->changed);
            name->lpVtbl->AddRef(name);
            if (r->strong) {
                object->lpVtbl->AddRef(object);
            }
            *cookie = r->cookie;
            return hr;
        }
    }
    return E_OUTOFMEMORY;
}

static registration *by_cookie(DWORD cookie) {
    for (u32 i = 0; cookie != 0u && i < MAX_REGISTRATIONS; ++i) {
        if (g_running[i].cookie == cookie) {
            return &g_running[i];
        }
    }
    return NULL;
}

static HRESULT WINAPI rot_revoke(running_table *self, DWORD cookie) {
    (void)self;
    registration *r = by_cookie(cookie);
    if (r == NULL) {
        return E_INVALIDARG;
    }
    moniker *name = r->name;
    unknown *object = r->strong ? r->object : NULL;
    r->cookie = 0;
    r->name = NULL;
    r->object = NULL;
    name->lpVtbl->Release(name);
    if (object != NULL) {
        object->lpVtbl->Release(object);
    }
    return S_OK;
}

static HRESULT WINAPI rot_is_running(running_table *self, moniker *name) {
    (void)self;
    return name != NULL && find_running(name) != NULL ? S_OK : S_FALSE;
}

static HRESULT WINAPI rot_get_object(running_table *self, moniker *name, unknown **object) {
    (void)self;
    if (object == NULL) {
        return E_POINTER;
    }
    registration *r = name != NULL ? find_running(name) : NULL;
    if (r == NULL) {
        return none((void **)object, MK_E_UNAVAILABLE);
    }
    *object = r->object;
    r->object->lpVtbl->AddRef(r->object);
    return S_OK;
}

static HRESULT WINAPI rot_note_change(running_table *self, DWORD cookie, FILETIME *time) {
    (void)self;
    registration *r = by_cookie(cookie);
    if (r == NULL || time == NULL) {
        return E_INVALIDARG;
    }
    r->changed = *time;
    return S_OK;
}

static HRESULT WINAPI rot_change_time(running_table *self, moniker *name, FILETIME *time) {
    (void)self;
    if (name == NULL || time == NULL) {
        return E_INVALIDARG;
    }
    int found = 0;
    return rot_find_time(name, time, &found);
}

static HRESULT WINAPI rot_enum(running_table *self, void **enumerator) {
    (void)self;
    return none(enumerator, E_NOTIMPL);
}

static const running_table_vtbl k_running_table_vtbl = {
    rot_query,       rot_add_ref,     rot_release,     rot_register,   rot_revoke,
    rot_is_running,  rot_get_object,  rot_note_change, rot_change_time, rot_enum,
};

static running_table g_table = {&k_running_table_vtbl};

/* The reserved word is not looked at, as Windows XP does not (fixtures/ole). */
HRESULT WINAPI GetRunningObjectTable(DWORD reserved, void **pprot) {
    (void)reserved;
    if (pprot == NULL) {
        return E_INVALIDARG;
    }
    *pprot = &g_table;
    return S_OK;
}

/* ---- Bind contexts ------------------------------------------------------------------------ */

/* What a moniker is bound through: objects held until the context goes,
 * its options, and the running object table. Named parameters are not
 * kept; nothing here binds by them. */

#define IID_IBINDCTX 0x0000000Eu
#define MAX_BOUND 16

typedef struct bind_context bind_context;

typedef struct bind_options {
    DWORD cbStruct;
    DWORD grfFlags;
    DWORD grfMode;
    DWORD dwTickCountDeadline;
} bind_options;

typedef struct bind_context_vtbl {
    HRESULT(WINAPI *QueryInterface)(bind_context *self, const guid *iid, void **object);
    ULONG(WINAPI *AddRef)(bind_context *self);
    ULONG(WINAPI *Release)(bind_context *self);
    HRESULT(WINAPI *RegisterObjectBound)(bind_context *self, unknown *object);
    HRESULT(WINAPI *RevokeObjectBound)(bind_context *self, unknown *object);
    HRESULT(WINAPI *ReleaseBoundObjects)(bind_context *self);
    HRESULT(WINAPI *SetBindOptions)(bind_context *self, bind_options *options);
    HRESULT(WINAPI *GetBindOptions)(bind_context *self, bind_options *options);
    HRESULT(WINAPI *GetRunningObjectTable)(bind_context *self, void **table);
    HRESULT(WINAPI *RegisterObjectParam)(bind_context *self, LPWSTR key, unknown *object);
    HRESULT(WINAPI *GetObjectParam)(bind_context *self, LPWSTR key, unknown **object);
    HRESULT(WINAPI *EnumObjectParam)(bind_context *self, void **enumerator);
    HRESULT(WINAPI *RevokeObjectParam)(bind_context *self, LPWSTR key);
} bind_context_vtbl;

struct bind_context {
    const bind_context_vtbl *lpVtbl;
    ULONG refs;
    bind_options options;
    unknown *bound[MAX_BOUND];
};

static HRESULT WINAPI bc_query(bind_context *self, const guid *iid, void **object) {
    if (object == NULL) {
        return E_POINTER;
    }
    if (is_ole_iid(iid, IID_IUNKNOWN) || is_ole_iid(iid, IID_IBINDCTX)) {
        *object = self;
        ++self->refs;
        return S_OK;
    }
    return none(object, E_NOINTERFACE);
}

static ULONG WINAPI bc_add_ref(bind_context *self) {
    return ++self->refs;
}

static HRESULT WINAPI bc_release_bound(bind_context *self) {
    for (u32 i = 0; i < MAX_BOUND; ++i) {
        unknown *o = self->bound[i];
        self->bound[i] = NULL;
        if (o != NULL) {
            o->lpVtbl->Release(o);
        }
    }
    return S_OK;
}

static ULONG WINAPI bc_release(bind_context *self) {
    const ULONG refs = --self->refs;
    if (refs == 0u) {
        bc_release_bound(self);
        SxwHeapFree(self);
    }
    return refs;
}

static HRESULT WINAPI bc_register_bound(bind_context *self, unknown *object) {
    if (object == NULL) {
        return E_INVALIDARG;
    }
    for (u32 i = 0; i < MAX_BOUND; ++i) {
        if (self->bound[i] == NULL) {
            self->bound[i] = object;
            object->lpVtbl->AddRef(object);
            return S_OK;
        }
    }
    return E_OUTOFMEMORY;
}

static HRESULT WINAPI bc_revoke_bound(bind_context *self, unknown *object) {
    for (u32 i = 0; i < MAX_BOUND; ++i) {
        if (self->bound[i] == object && object != NULL) {
            self->bound[i] = NULL;
            object->lpVtbl->Release(object);
            return S_OK;
        }
    }
    return MK_E_NOTBOUND;
}

static HRESULT WINAPI bc_set_options(bind_context *self, bind_options *options) {
    if (options == NULL) {
        return E_INVALIDARG;
    }
    const DWORD size = options->cbStruct < sizeof self->options ? options->cbStruct : sizeof self->options;
    const BYTE *from = (const BYTE *)options;
    BYTE *to = (BYTE *)&self->options;
    for (DWORD i = sizeof(DWORD); i < size; ++i) {
        to[i] = from[i];
    }
    return S_OK;
}

static HRESULT WINAPI bc_get_options(bind_context *self, bind_options *options) {
    if (options == NULL) {
        return E_INVALIDARG;
    }
    const DWORD size = options->cbStruct < sizeof self->options ? options->cbStruct : sizeof self->options;
    const BYTE *from = (const BYTE *)&self->options;
    BYTE *to = (BYTE *)options;
    for (DWORD i = sizeof(DWORD); i < size; ++i) {
        to[i] = from[i];
    }
    return S_OK;
}

static HRESULT WINAPI bc_table(bind_context *self, void **table) {
    (void)self;
    return GetRunningObjectTable(0, table);
}

static HRESULT WINAPI bc_register_param(bind_context *self, LPWSTR key, unknown *object) {
    (void)self;
    (void)key;
    (void)object;
    return E_NOTIMPL;
}

static HRESULT WINAPI bc_get_param(bind_context *self, LPWSTR key, unknown **object) {
    (void)self;
    (void)key;
    return none((void **)object, E_FAIL);
}

static HRESULT WINAPI bc_enum_param(bind_context *self, void **enumerator) {
    (void)self;
    return none(enumerator, E_NOTIMPL);
}

static HRESULT WINAPI bc_revoke_param(bind_context *self, LPWSTR key) {
    (void)self;
    (void)key;
    return E_FAIL;
}

static const bind_context_vtbl k_bind_context_vtbl = {
    bc_query,       bc_add_ref,     bc_release,        bc_register_bound, bc_revoke_bound,
    bc_release_bound, bc_set_options, bc_get_options,  bc_table,          bc_register_param,
    bc_get_param,   bc_enum_param,  bc_revoke_param,
};

HRESULT WINAPI CreateBindCtx(DWORD reserved, void **ppbc) {
    (void)reserved;
    if (ppbc == NULL) {
        return E_INVALIDARG;
    }
    bind_context *bc = (bind_context *)SxwHeapAllocate(sizeof *bc, 1);
    if (bc == NULL) {
        *ppbc = NULL;
        return E_OUTOFMEMORY;
    }
    bc->lpVtbl = &k_bind_context_vtbl;
    bc->refs = 1;
    bc->options.cbStruct = sizeof bc->options;
    bc->options.grfMode = 2u; /* STGM_READWRITE */
    *ppbc = bc;
    return S_OK;
}
