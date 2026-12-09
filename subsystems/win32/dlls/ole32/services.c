/*
 * ole32.dll -- the rest of what WordPad and MFC reach (WIN32_WORDPAD_ROADMAP.md,
 * WP9): COM's initialization, the drop targets windows register, an OLE
 * clipboard that never holds anything, storage mediums released, and the
 * calls that hand back an object SavanXP has none of (item and composite
 * monikers, structured storage, class factories), which fail with their out
 * pointer set to NULL, as Windows sets it when they fail.
 */
#include <windows.h>

typedef unsigned int u32;
typedef long HRESULT;
typedef unsigned long ULONG;

#define S_OK 0L
#define S_FALSE 1L
#define E_NOTIMPL ((HRESULT)0x80004001L)
#define E_INVALIDARG ((HRESULT)0x80070057L)
#define E_OUTOFMEMORY ((HRESULT)0x8007000EL)
#define REGDB_E_CLASSNOTREG ((HRESULT)0x80040154L)
#define DRAGDROP_E_NOTREGISTERED ((HRESULT)0x80040100L)
#define DRAGDROP_E_ALREADYREGISTERED ((HRESULT)0x80040101L)
#define DRAGDROP_E_INVALIDHWND ((HRESULT)0x80040102L)
#define CO_E_NOTINITIALIZED ((HRESULT)0x800401F0L)
#define E_FAIL ((HRESULT)0x80004005L)

/* How many OleInitialize calls are outstanding (ole32.c). */
extern u32 g_ole_initialized;

/* ---- COM ---------------------------------------------------------------------------------- */

/* One apartment, the process's: S_OK the first time, S_FALSE after, as
 * Windows answers a thread that has already initialized it. */
u32 g_com_initialized;

HRESULT WINAPI CoInitialize(LPVOID pvReserved) {
    (void)pvReserved;
    return g_com_initialized++ == 0u ? S_OK : S_FALSE;
}

void WINAPI CoUninitialize(void) {
    if (g_com_initialized != 0u) {
        --g_com_initialized;
    }
}

/* No class was loaded from a DLL, so none is unused. */
void WINAPI CoFreeUnusedLibraries(void) {}

/* ---- Drop targets ------------------------------------------------------------------------- */

/* A window's IDropTarget, kept with a reference until it is revoked. The
 * desktop's drag and drop does not call them yet (the roadmap's "OLE is the
 * minimum WordPad and MFC need"); they are kept so that registering,
 * revoking and their errors are Windows'. */

typedef struct com_object com_object;

typedef struct unknown_vtbl {
    HRESULT(WINAPI *QueryInterface)(com_object *self, const void *iid, void **object);
    ULONG(WINAPI *AddRef)(com_object *self);
    ULONG(WINAPI *Release)(com_object *self);
} unknown_vtbl;

struct com_object {
    const unknown_vtbl *lpVtbl;
};

#define MAX_DROP_TARGETS 64

typedef struct drop_target {
    HWND window;
    com_object *target;
} drop_target;

static drop_target g_targets[MAX_DROP_TARGETS];

static drop_target *find_target(HWND window) {
    for (u32 i = 0; i < MAX_DROP_TARGETS; ++i) {
        if (g_targets[i].window == window && window != NULL) {
            return &g_targets[i];
        }
    }
    return NULL;
}

/* Before OleInitialize Windows XP answers CO_E_NOTINITIALIZED
 * (fixtures/ole). */
HRESULT WINAPI RegisterDragDrop(HWND hwnd, LPVOID pDropTarget) {
    if (g_ole_initialized == 0u) {
        return CO_E_NOTINITIALIZED;
    }
    if (pDropTarget == NULL) {
        return E_INVALIDARG;
    }
    if (!IsWindow(hwnd)) {
        return DRAGDROP_E_INVALIDHWND;
    }
    if (find_target(hwnd) != NULL) {
        return DRAGDROP_E_ALREADYREGISTERED;
    }
    drop_target *free_slot = NULL;
    for (u32 i = 0; free_slot == NULL && i < MAX_DROP_TARGETS; ++i) {
        if (g_targets[i].window == NULL) {
            free_slot = &g_targets[i];
        }
    }
    if (free_slot == NULL) {
        return E_OUTOFMEMORY;
    }
    free_slot->window = hwnd;
    free_slot->target = (com_object *)pDropTarget;
    free_slot->target->lpVtbl->AddRef(free_slot->target);
    return S_OK;
}

HRESULT WINAPI RevokeDragDrop(HWND hwnd) {
    drop_target *entry = find_target(hwnd);
    if (entry == NULL) {
        return IsWindow(hwnd) ? DRAGDROP_E_NOTREGISTERED : DRAGDROP_E_INVALIDHWND;
    }
    com_object *target = entry->target;
    entry->window = NULL;
    entry->target = NULL;
    target->lpVtbl->Release(target);
    return S_OK;
}

/* ---- The OLE clipboard -------------------------------------------------------------------- */

/* Copy and paste go through user32's clipboard (WP5); nothing is ever put
 * on the OLE one, so no data object is current, and flushing it fails as
 * Windows XP's does with none (fixtures/ole). */
HRESULT WINAPI OleFlushClipboard(void) {
    return E_FAIL;
}

HRESULT WINAPI OleIsCurrentClipboard(LPVOID pDataObj) {
    (void)pDataObj;
    return S_FALSE;
}

/* ---- Storage mediums ---------------------------------------------------------------------- */

typedef struct stg_medium {
    DWORD tymed;
    void *handle; /* the union: an HGLOBAL, an HBITMAP, an interface */
    com_object *pUnkForRelease;
} stg_medium;

#define TYMED_HGLOBAL 1u
#define TYMED_ISTREAM 4u
#define TYMED_ISTORAGE 8u
#define TYMED_GDI 16u

/* What holds the medium's data is freed, or its owner told; the medium is
 * marked empty, its handle left as it was, as Windows XP leaves it
 * (fixtures/ole). Metafiles and files are not made anywhere here. */
void WINAPI ReleaseStgMedium(LPVOID pmedium) {
    stg_medium *m = (stg_medium *)pmedium;
    if (m == NULL) {
        return;
    }
    if (m->pUnkForRelease != NULL) {
        m->pUnkForRelease->lpVtbl->Release(m->pUnkForRelease);
    } else if (m->handle != NULL) {
        switch (m->tymed) {
        case TYMED_HGLOBAL: GlobalFree((HGLOBAL)m->handle); break;
        case TYMED_GDI: DeleteObject((HGDIOBJ)m->handle); break;
        case TYMED_ISTREAM:
        case TYMED_ISTORAGE: ((com_object *)m->handle)->lpVtbl->Release((com_object *)m->handle); break;
        default: break;
        }
    }
    m->tymed = 0;
    m->pUnkForRelease = NULL;
}

/* ---- What SavanXP has none of ------------------------------------------------------------- */

/* Each sets its out pointer to NULL and fails. */
static HRESULT none(void **out, HRESULT hr) {
    if (out != NULL) {
        *out = NULL;
    }
    return hr;
}

/* Monikers other than a file's (moniker.c). */
HRESULT WINAPI CreateItemMoniker(LPCWSTR lpszDelim, LPCWSTR lpszItem, void **ppmk) {
    (void)lpszDelim;
    (void)lpszItem;
    return none(ppmk, E_NOTIMPL);
}
HRESULT WINAPI CreateGenericComposite(void *pmkFirst, void *pmkRest, void **ppmkComposite) {
    (void)pmkFirst;
    (void)pmkRest;
    return none(ppmkComposite, E_NOTIMPL);
}

/* Memory interfaces and structured storage (WP11). */
HRESULT WINAPI CoGetMalloc(DWORD dwMemContext, void **ppMalloc) {
    (void)dwMemContext;
    return none(ppMalloc, E_NOTIMPL);
}
HRESULT WINAPI CreateStreamOnHGlobal(HGLOBAL hGlobal, BOOL fDeleteOnRelease, void **ppstm) {
    (void)hGlobal;
    (void)fDeleteOnRelease;
    return none(ppstm, E_NOTIMPL);
}
HRESULT WINAPI CreateILockBytesOnHGlobal(HGLOBAL hGlobal, BOOL fDeleteOnRelease, void **pplkbyt) {
    (void)hGlobal;
    (void)fDeleteOnRelease;
    return none(pplkbyt, E_NOTIMPL);
}
HRESULT WINAPI GetHGlobalFromILockBytes(void *plkbyt, HGLOBAL *phglobal) {
    (void)plkbyt;
    return none((void **)phglobal, E_NOTIMPL);
}
HRESULT WINAPI StgCreateDocfileOnILockBytes(void *plkbyt, DWORD grfMode, DWORD reserved, void **ppstgOpen) {
    (void)plkbyt;
    (void)grfMode;
    (void)reserved;
    return none(ppstgOpen, E_NOTIMPL);
}
HRESULT WINAPI StgOpenStorageOnILockBytes(void *plkbyt, void *pstgPriority, DWORD grfMode, void *snbExclude,
                                          DWORD reserved, void **ppstgOpen) {
    (void)plkbyt;
    (void)pstgPriority;
    (void)grfMode;
    (void)snbExclude;
    (void)reserved;
    return none(ppstgOpen, E_NOTIMPL);
}
HRESULT WINAPI StgCreateDocfile(LPCWSTR pwcsName, DWORD grfMode, DWORD reserved, void **ppstgOpen) {
    (void)pwcsName;
    (void)grfMode;
    (void)reserved;
    return none(ppstgOpen, E_NOTIMPL);
}
HRESULT WINAPI StgOpenStorage(LPCWSTR pwcsName, void *pstgPriority, DWORD grfMode, void *snbExclude, DWORD reserved,
                              void **ppstgOpen) {
    (void)pwcsName;
    (void)pstgPriority;
    (void)grfMode;
    (void)snbExclude;
    (void)reserved;
    return none(ppstgOpen, E_NOTIMPL);
}

/* The OLE clipboard's data object and the advise holders. */
HRESULT WINAPI OleGetClipboard(void **ppDataObj) {
    return none(ppDataObj, E_NOTIMPL);
}
HRESULT WINAPI CreateDataAdviseHolder(void **ppDAHolder) {
    return none(ppDAHolder, E_NOTIMPL);
}
HRESULT WINAPI CreateOleAdviseHolder(void **ppOAHolder) {
    return none(ppOAHolder, E_NOTIMPL);
}

/* No class is registered, so none can be made. */
HRESULT WINAPI CoGetClassObject(const void *rclsid, DWORD dwClsContext, void *pServerInfo, const void *riid,
                                void **ppv) {
    (void)rclsid;
    (void)dwClsContext;
    (void)pServerInfo;
    (void)riid;
    return none(ppv, REGDB_E_CLASSNOTREG);
}
HRESULT WINAPI CoCreateInstance(const void *rclsid, void *pUnkOuter, DWORD dwClsContext, const void *riid,
                                void **ppv) {
    (void)rclsid;
    (void)pUnkOuter;
    (void)dwClsContext;
    (void)riid;
    return none(ppv, REGDB_E_CLASSNOTREG);
}
