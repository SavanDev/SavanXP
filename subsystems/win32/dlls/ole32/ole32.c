/*
 * ole32.dll -- The minimum WordPad and MFC need from OLE
 * (WIN32_WORDPAD_ROADMAP.md, "OLE is the minimum WordPad and MFC need"):
 * initialization succeeds, a message filter is accepted and none is kept,
 * task memory is the process heap, and external locks hold an object as
 * Windows' stub manager does for one no other apartment knows. Class
 * identifiers are clsid.c's, file monikers and the running object table
 * moniker.c's, drop targets, the OLE clipboard and what fails for want of an
 * object services.c's; the rest of what WordPad and MFC
 * import is declared (declared.txt) and fails.
 */
#include <windows.h>

typedef unsigned int u32;
typedef long HRESULT;
typedef unsigned long ULONG;

__declspec(dllimport) void *WINAPI SxwHeapAllocate(u32 size, u32 zero);
__declspec(dllimport) int WINAPI SxwHeapFree(void *pointer);

#define S_OK 0L
#define S_FALSE 1L

/* Outstanding OleInitialize calls; COM's own count is services.c's. */
u32 g_ole_initialized;
extern u32 g_com_initialized;

/* OLE initializes COM first. S_OK the first time, S_FALSE after, as
 * Windows answers a repeated call; the first OleInitialize is S_OK even when
 * COM was initialized before it. */
HRESULT WINAPI OleInitialize(LPVOID pvReserved) {
    (void)pvReserved;
    const HRESULT com = g_com_initialized++ == 0u ? S_OK : S_FALSE;
    return g_ole_initialized++ == 0u ? S_OK : com;
}

void WINAPI OleUninitialize(void) {
    if (g_ole_initialized != 0u) {
        --g_ole_initialized;
        --g_com_initialized;
    }
}

/* No message filter is ever called: there are no calls between apartments. */
HRESULT WINAPI CoRegisterMessageFilter(LPVOID lpMessageFilter, LPVOID *lplpMessageFilter) {
    (void)lpMessageFilter;
    if (lplpMessageFilter != NULL) {
        *lplpMessageFilter = NULL;
    }
    return S_OK;
}

LPVOID WINAPI CoTaskMemAlloc(SIZE_T cb) {
    return SxwHeapAllocate(cb, 0);
}

void WINAPI CoTaskMemFree(LPVOID pv) {
    if (pv != NULL) {
        SxwHeapFree(pv);
    }
}

/* ---- External locks --------------------------------------------------------------------- */

/* CoLockObjectExternal and CoDisconnectObject keep, per object, what
 * Windows' stub manager keeps for an object no other apartment has asked
 * for: one strong reference while it has external locks, and the count of
 * those locks, told to the object's IExternalConnection when it has one.
 * An object is known by its controlling IUnknown, as COM identifies it. MFC
 * locks its documents and servers this way. */

typedef struct com_object com_object;

typedef struct unknown_vtbl {
    HRESULT(WINAPI *QueryInterface)(com_object *self, const void *iid, void **object);
    ULONG(WINAPI *AddRef)(com_object *self);
    ULONG(WINAPI *Release)(com_object *self);
} unknown_vtbl;

struct com_object {
    const unknown_vtbl *lpVtbl;
};

typedef struct external_connection external_connection;

typedef struct external_connection_vtbl {
    HRESULT(WINAPI *QueryInterface)(external_connection *self, const void *iid, void **object);
    ULONG(WINAPI *AddRef)(external_connection *self);
    ULONG(WINAPI *Release)(external_connection *self);
    DWORD(WINAPI *AddConnection)(external_connection *self, DWORD extconn, DWORD reserved);
    DWORD(WINAPI *ReleaseConnection)(external_connection *self, DWORD extconn, DWORD reserved,
                                     BOOL fLastReleaseCloses);
} external_connection_vtbl;

struct external_connection {
    const external_connection_vtbl *lpVtbl;
};

#define EXTCONN_STRONG 1u
#define E_INVALIDARG ((HRESULT)0x80070057L)
#define E_OUTOFMEMORY ((HRESULT)0x8007000EL)

static const unsigned char k_iid_unknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};
static const unsigned char k_iid_external_connection[16] = {0x19, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};

typedef struct external_lock {
    com_object *identity; /* holds one reference */
    ULONG locks;
} external_lock;

static external_lock *g_locks;
static u32 g_lock_count;
static u32 g_lock_capacity;

/* The object's controlling IUnknown, without a reference of its own. */
static com_object *identity_of(com_object *object) {
    com_object *identity = NULL;
    if (object->lpVtbl->QueryInterface(object, k_iid_unknown, (void **)&identity) != S_OK || identity == NULL) {
        return object;
    }
    identity->lpVtbl->Release(identity);
    return identity;
}

static external_lock *find_lock(com_object *identity) {
    for (u32 i = 0; i < g_lock_count; ++i) {
        if (g_locks[i].identity == identity) {
            return &g_locks[i];
        }
    }
    return NULL;
}

/* Takes the entry out of the table and drops the reference it held. The
 * entry goes first: releasing may run the object's destructor, which may
 * come back here. */
static void drop_lock(external_lock *entry) {
    com_object *identity = entry->identity;
    *entry = g_locks[--g_lock_count];
    identity->lpVtbl->Release(identity);
}

/* Tells the object's IExternalConnection, when it has one. */
static void tell_connection(com_object *identity, int adding, BOOL last_closes) {
    external_connection *connection = NULL;
    if (identity->lpVtbl->QueryInterface(identity, k_iid_external_connection, (void **)&connection) != S_OK ||
        connection == NULL) {
        return;
    }
    if (adding) {
        connection->lpVtbl->AddConnection(connection, EXTCONN_STRONG, 0);
    } else {
        connection->lpVtbl->ReleaseConnection(connection, EXTCONN_STRONG, 0, last_closes);
    }
    connection->lpVtbl->Release(connection);
}

HRESULT WINAPI CoLockObjectExternal(LPVOID pUnk, BOOL fLock, BOOL fLastUnlockReleases) {
    if (pUnk == NULL) {
        return E_INVALIDARG;
    }
    com_object *identity = identity_of((com_object *)pUnk);
    external_lock *entry = find_lock(identity);
    if (fLock) {
        if (entry == NULL) {
            if (g_lock_count == g_lock_capacity) {
                const u32 capacity = g_lock_capacity == 0u ? 8u : g_lock_capacity * 2u;
                external_lock *grown = (external_lock *)SxwHeapAllocate(capacity * sizeof *grown, 0);
                if (grown == NULL) {
                    return E_OUTOFMEMORY;
                }
                for (u32 i = 0; i < g_lock_count; ++i) {
                    grown[i] = g_locks[i];
                }
                if (g_locks != NULL) {
                    SxwHeapFree(g_locks);
                }
                g_locks = grown;
                g_lock_capacity = capacity;
            }
            entry = &g_locks[g_lock_count++];
            entry->identity = identity;
            entry->locks = 0;
            identity->lpVtbl->AddRef(identity);
        }
        ++entry->locks;
        tell_connection(identity, 1, FALSE);
        return S_OK;
    }
    /* Unlocking an object that holds no lock does nothing, and succeeds. */
    if (entry == NULL) {
        return S_OK;
    }
    if (entry->locks > 0u) {
        --entry->locks;
        tell_connection(identity, 0, fLastUnlockReleases);
        entry = find_lock(identity);
    }
    if (entry != NULL && entry->locks == 0u && fLastUnlockReleases) {
        drop_lock(entry);
    }
    return S_OK;
}

/* Drops every external lock and the reference they kept. No other
 * apartment holds a proxy, so there is no one else to disconnect. */
HRESULT WINAPI CoDisconnectObject(LPVOID pUnk, DWORD dwReserved) {
    (void)dwReserved;
    if (pUnk == NULL) {
        return E_INVALIDARG;
    }
    external_lock *entry = find_lock(identity_of((com_object *)pUnk));
    if (entry != NULL) {
        drop_lock(entry);
    }
    return S_OK;
}
