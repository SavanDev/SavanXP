/*
 * ole.c -- The RichEdit control's side of OLE (WIN32_WORDPAD_ROADMAP.md,
 * WP7d), as Windows XP's msftedit.dll answers fixtures/richfind in a
 * process that has not initialized OLE: the IRichEditOle EM_GETOLEINTERFACE
 * hands out, which holds no objects; the client sites it makes; the
 * IDataObject over the clipboard the control hands the callback; and the
 * calls the control makes of EM_SETOLECALLBACK's IRichEditOleCallback.
 * See docs/userland/WIN32.md, "OLE".
 */
#include "msftedit_private.h"

static const IID k_iid_unknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const IID k_iid_rich_ole = {0x00020D00, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const IID k_iid_client_site = {0x00000118, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const IID k_iid_data_object = {0x0000010E, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

#define DV_E_CLIPFORMAT ((HRESULT)0x8004006AL)

static int same_iid(REFIID a, const IID *b) {
    const BYTE *x = (const BYTE *)a;
    const BYTE *y = (const BYTE *)b;
    for (unsigned i = 0; i < sizeof(IID); ++i) {
        if (x[i] != y[i]) {
            return 0;
        }
    }
    return 1;
}

/* ---- IRichEditOle ------------------------------------------------------------------------ */

/* One per control, made the first time it is asked for. The control holds
 * one reference and drops it when its window goes; the object outlives the
 * window while anyone else holds one. Its IUnknown is a pointer of its own
 * that shares the count, as Windows XP's is. */
typedef struct inner_unknown inner_unknown;

typedef struct inner_unknown_vtbl {
    HRESULT(WINAPI *QueryInterface)(inner_unknown *self, REFIID riid, void **object);
    ULONG(WINAPI *AddRef)(inner_unknown *self);
    ULONG(WINAPI *Release)(inner_unknown *self);
} inner_unknown_vtbl;

struct inner_unknown {
    const inner_unknown_vtbl *lpVtbl;
};

typedef struct rich_ole {
    IRichEditOle iface;
    inner_unknown unknown;
    LONG refs;
} rich_ole;

static rich_ole *ole_of(IRichEditOle *self) {
    return (rich_ole *)self;
}

static rich_ole *ole_of_unknown(inner_unknown *self) {
    return (rich_ole *)((BYTE *)self - (BYTE *)&((rich_ole *)0)->unknown);
}

static HRESULT query(rich_ole *o, REFIID riid, void **object) {
    if (object == 0) {
        return E_POINTER;
    }
    if (same_iid(riid, &k_iid_unknown)) {
        *object = &o->unknown;
    } else if (same_iid(riid, &k_iid_rich_ole)) {
        *object = &o->iface;
    } else {
        *object = 0;
        return E_NOINTERFACE;
    }
    ++o->refs;
    return S_OK;
}

static ULONG release(rich_ole *o) {
    const LONG refs = --o->refs;
    if (refs == 0) {
        rich_free(o);
    }
    return (ULONG)refs;
}

static HRESULT WINAPI ole_query(IRichEditOle *self, REFIID riid, void **object) {
    return query(ole_of(self), riid, object);
}

static ULONG WINAPI ole_add_ref(IRichEditOle *self) {
    return (ULONG)++ole_of(self)->refs;
}

static ULONG WINAPI ole_release(IRichEditOle *self) {
    return release(ole_of(self));
}

static HRESULT WINAPI unknown_query(inner_unknown *self, REFIID riid, void **object) {
    return query(ole_of_unknown(self), riid, object);
}

static ULONG WINAPI unknown_add_ref(inner_unknown *self) {
    return (ULONG)++ole_of_unknown(self)->refs;
}

static ULONG WINAPI unknown_release(inner_unknown *self) {
    return release(ole_of_unknown(self));
}

/* A client site: a new object for each call, which does nothing. */
typedef struct client_site {
    const void *const *vtbl;
    LONG refs;
} client_site;

static HRESULT WINAPI site_query(client_site *self, REFIID riid, void **object) {
    if (object == 0) {
        return E_POINTER;
    }
    if (same_iid(riid, &k_iid_unknown) || same_iid(riid, &k_iid_client_site)) {
        *object = self;
        ++self->refs;
        return S_OK;
    }
    *object = 0;
    return E_NOINTERFACE;
}

static ULONG WINAPI site_add_ref(client_site *self) {
    return (ULONG)++self->refs;
}

static ULONG WINAPI site_release(client_site *self) {
    const LONG refs = --self->refs;
    if (refs == 0) {
        rich_free(self);
    }
    return (ULONG)refs;
}

static HRESULT WINAPI site_not_implemented(client_site *self) {
    (void)self;
    return E_NOTIMPL;
}

static HRESULT WINAPI site_not_implemented_1(client_site *self, void *a) {
    (void)self;
    (void)a;
    return E_NOTIMPL;
}

static HRESULT WINAPI site_not_implemented_3(client_site *self, DWORD a, DWORD b, void *c) {
    (void)self;
    (void)a;
    (void)b;
    (void)c;
    return E_NOTIMPL;
}

/* IOleClientSite: QueryInterface, AddRef, Release, SaveObject, GetMoniker,
 * GetContainer, ShowObject, OnShowWindow, RequestNewObjectLayout. */
static const void *const k_site_vtbl[9] = {
    (const void *)site_query,
    (const void *)site_add_ref,
    (const void *)site_release,
    (const void *)site_not_implemented,
    (const void *)site_not_implemented_3,
    (const void *)site_not_implemented_1,
    (const void *)site_not_implemented,
    (const void *)site_not_implemented_1,
    (const void *)site_not_implemented,
};

static HRESULT WINAPI ole_get_client_site(IRichEditOle *self, void **site) {
    (void)self;
    if (site == 0) {
        return E_INVALIDARG;
    }
    client_site *s = (client_site *)rich_alloc(sizeof *s);
    if (s == 0) {
        *site = 0;
        return E_OUTOFMEMORY;
    }
    s->vtbl = k_site_vtbl;
    s->refs = 1;
    *site = s;
    return S_OK;
}

static LONG WINAPI ole_get_object_count(IRichEditOle *self) {
    (void)self;
    return 0;
}

static LONG WINAPI ole_get_link_count(IRichEditOle *self) {
    (void)self;
    return 0;
}

/* There are no objects: every index, the selection's and a cp's alike, is
 * an invalid argument, and the structure is left as it was. */
static HRESULT WINAPI ole_get_object(IRichEditOle *self, LONG iob, REOBJECT *reobject, DWORD flags) {
    (void)self;
    (void)iob;
    (void)reobject;
    (void)flags;
    return E_INVALIDARG;
}

/* Inserting needs an OLE object, which nothing here can make (WP9). */
static HRESULT WINAPI ole_insert_object(IRichEditOle *self, REOBJECT *reobject) {
    (void)self;
    return reobject == 0 ? E_INVALIDARG : E_FAIL;
}

static HRESULT WINAPI ole_convert_object(IRichEditOle *self, LONG iob, REFCLSID clsid, LPCSTR user_type) {
    (void)self;
    (void)iob;
    (void)clsid;
    (void)user_type;
    return E_INVALIDARG;
}

static HRESULT WINAPI ole_activate_as(IRichEditOle *self, REFCLSID clsid, REFCLSID as) {
    (void)self;
    (void)clsid;
    (void)as;
    return E_NOTIMPL;
}

static HRESULT WINAPI ole_set_host_names(IRichEditOle *self, LPCSTR app, LPCSTR document) {
    (void)self;
    (void)app;
    (void)document;
    return S_OK;
}

static HRESULT WINAPI ole_set_link_available(IRichEditOle *self, LONG iob, BOOL available) {
    (void)self;
    (void)iob;
    (void)available;
    return E_INVALIDARG;
}

static HRESULT WINAPI ole_set_dvaspect(IRichEditOle *self, LONG iob, DWORD dvaspect) {
    (void)self;
    (void)iob;
    (void)dvaspect;
    return E_INVALIDARG;
}

static HRESULT WINAPI ole_hands_off_storage(IRichEditOle *self, LONG iob) {
    (void)self;
    (void)iob;
    return E_INVALIDARG;
}

static HRESULT WINAPI ole_save_completed(IRichEditOle *self, LONG iob, void *storage) {
    (void)self;
    (void)iob;
    (void)storage;
    return E_INVALIDARG;
}

static HRESULT WINAPI ole_in_place_deactivate(IRichEditOle *self) {
    (void)self;
    return S_OK;
}

static HRESULT WINAPI ole_context_sensitive_help(IRichEditOle *self, BOOL enter) {
    (void)self;
    (void)enter;
    return S_OK;
}

static HRESULT WINAPI ole_get_clipboard_data(IRichEditOle *self, CHARRANGE *range, DWORD reco, void **data) {
    (void)self;
    (void)range;
    (void)reco;
    if (data != 0) {
        *data = 0;
    }
    return E_NOTIMPL;
}

static HRESULT WINAPI ole_import_data_object(IRichEditOle *self, void *data, CLIPFORMAT format, HGLOBAL picture) {
    (void)self;
    (void)data;
    (void)format;
    (void)picture;
    return E_NOTIMPL;
}

static const IRichEditOleVtbl k_ole_vtbl = {
    ole_query,
    ole_add_ref,
    ole_release,
    ole_get_client_site,
    ole_get_object_count,
    ole_get_link_count,
    ole_get_object,
    ole_insert_object,
    ole_convert_object,
    ole_activate_as,
    ole_set_host_names,
    ole_set_link_available,
    ole_set_dvaspect,
    ole_hands_off_storage,
    ole_save_completed,
    ole_in_place_deactivate,
    ole_context_sensitive_help,
    ole_get_clipboard_data,
    ole_import_data_object,
};

static const inner_unknown_vtbl k_unknown_vtbl = {
    unknown_query,
    unknown_add_ref,
    unknown_release,
};

/* EM_GETOLEINTERFACE: 1, and with somewhere to put it, the object with a
 * reference for the caller. */
LRESULT rich_ole_interface(rich *r, void **out) {
    if (out == 0) {
        return 1;
    }
    if (r->ole == 0) {
        rich_ole *o = (rich_ole *)rich_alloc(sizeof *o);
        if (o == 0) {
            *out = 0;
            return 0;
        }
        o->iface.lpVtbl = &k_ole_vtbl;
        o->unknown.lpVtbl = &k_unknown_vtbl;
        o->refs = 1;
        r->ole = o;
    }
    ++r->ole->refs;
    *out = &r->ole->iface;
    return 1;
}

/* ---- The callback ------------------------------------------------------------------------ */

/* EM_SETOLECALLBACK: the control keeps a reference to the callback until
 * its window goes. Windows XP's answers NULL with 0 and keeps the one it
 * had. */
LRESULT rich_set_ole_callback(rich *r, IRichEditOleCallback *callback) {
    if (callback == 0) {
        return 0;
    }
    if (callback != r->ole_callback) {
        callback->lpVtbl->AddRef(callback);
        if (r->ole_callback != 0) {
            r->ole_callback->lpVtbl->Release(r->ole_callback);
        }
        r->ole_callback = callback;
    }
    return 1;
}

void rich_ole_detach(rich *r) {
    if (r->ole_callback != 0) {
        IRichEditOleCallback *callback = r->ole_callback;
        r->ole_callback = 0;
        callback->lpVtbl->Release(callback);
    }
    if (r->ole != 0) {
        rich_ole *o = r->ole;
        r->ole = 0;
        release(o);
    }
}

/* A copy or a cut asks the callback for the data first, with RECO_COPY for
 * both, as Windows XP's control does. What the callback could give would go
 * on OLE's clipboard, which is not kept (WIN32_WORDPAD_ROADMAP.md, "OLE is
 * the minimum WordPad and MFC need"), so the control copies by itself
 * whatever it answers. */
void rich_callback_copy(rich *r, int min, int max) {
    if (r->ole_callback == 0) {
        return;
    }
    CHARRANGE range;
    range.cpMin = min;
    range.cpMax = max;
    void *data = 0;
    const HRESULT hr = r->ole_callback->lpVtbl->GetClipboardData(r->ole_callback, &range, RECO_COPY, &data);
    if (hr == S_OK && data != 0) {
        ((IDataObject *)data)->lpVtbl->Release((IDataObject *)data);
    }
}

/* ---- IDataObject over the clipboard -------------------------------------------------------- */

/* What the control hands QueryAcceptData: the clipboard, read when asked. */
typedef struct clip_data {
    IDataObject iface;
    LONG refs;
    HWND owner;
} clip_data;

static UINT rtf_clip_format(void) {
    static UINT format;
    if (format == 0) {
        format = RegisterClipboardFormatW(L"Rich Text Format");
    }
    return format;
}

static int offered(UINT format) {
    return format == CF_UNICODETEXT || format == CF_TEXT || format == CF_OEMTEXT || format == rtf_clip_format();
}

static HRESULT check_format(const FORMATETC *f) {
    if (f == 0) {
        return E_INVALIDARG;
    }
    if (!offered(f->cfFormat) || !IsClipboardFormatAvailable(f->cfFormat)) {
        return DV_E_CLIPFORMAT;
    }
    if ((f->tymed & TYMED_HGLOBAL) == 0) {
        return DV_E_TYMED;
    }
    return S_OK;
}

static HRESULT WINAPI data_query(IDataObject *self, REFIID riid, void **object) {
    if (object == 0) {
        return E_POINTER;
    }
    if (same_iid(riid, &k_iid_unknown) || same_iid(riid, &k_iid_data_object)) {
        *object = self;
        ++((clip_data *)self)->refs;
        return S_OK;
    }
    *object = 0;
    return E_NOINTERFACE;
}

static ULONG WINAPI data_add_ref(IDataObject *self) {
    return (ULONG)++((clip_data *)self)->refs;
}

static ULONG WINAPI data_release(IDataObject *self) {
    clip_data *d = (clip_data *)self;
    const LONG refs = --d->refs;
    if (refs == 0) {
        rich_free(d);
    }
    return (ULONG)refs;
}

/* A copy of the clipboard's data, which the caller frees (no owner). */
static HRESULT WINAPI data_get(IDataObject *self, FORMATETC *format, STGMEDIUM *medium) {
    const HRESULT hr = check_format(format);
    if (hr != S_OK) {
        return hr;
    }
    if (medium == 0) {
        return E_INVALIDARG;
    }
    if (!OpenClipboard(((clip_data *)self)->owner)) {
        return E_FAIL;
    }
    HANDLE h = GetClipboardData(format->cfFormat);
    const BYTE *from = h != NULL ? (const BYTE *)GlobalLock(h) : 0;
    if (from == 0) {
        CloseClipboard();
        return DV_E_CLIPFORMAT;
    }
    const SIZE_T size = GlobalSize(h);
    HGLOBAL copy = GlobalAlloc(GMEM_MOVEABLE, size);
    BYTE *to = copy != NULL ? (BYTE *)GlobalLock(copy) : 0;
    for (SIZE_T i = 0; to != 0 && i < size; ++i) {
        to[i] = from[i];
    }
    GlobalUnlock(h);
    CloseClipboard();
    if (to == 0) {
        if (copy != NULL) {
            GlobalFree(copy);
        }
        return E_OUTOFMEMORY;
    }
    GlobalUnlock(copy);
    medium->tymed = TYMED_HGLOBAL;
    medium->hGlobal = copy;
    medium->pUnkForRelease = 0;
    return S_OK;
}

static HRESULT WINAPI data_get_here(IDataObject *self, FORMATETC *format, STGMEDIUM *medium) {
    (void)self;
    (void)format;
    (void)medium;
    return E_NOTIMPL;
}

static HRESULT WINAPI data_query_get(IDataObject *self, FORMATETC *format) {
    (void)self;
    return check_format(format);
}

static HRESULT WINAPI data_canonical(IDataObject *self, FORMATETC *in, FORMATETC *out) {
    (void)self;
    (void)in;
    (void)out;
    return E_NOTIMPL;
}

static HRESULT WINAPI data_set(IDataObject *self, FORMATETC *format, STGMEDIUM *medium, BOOL release_it) {
    (void)self;
    (void)format;
    (void)medium;
    (void)release_it;
    return E_NOTIMPL;
}

static HRESULT WINAPI data_enum(IDataObject *self, DWORD direction, void **formats) {
    (void)self;
    (void)direction;
    if (formats != 0) {
        *formats = 0;
    }
    return E_NOTIMPL;
}

static HRESULT WINAPI data_advise(IDataObject *self, FORMATETC *format, DWORD flags, void *sink, DWORD *connection) {
    (void)self;
    (void)format;
    (void)flags;
    (void)sink;
    (void)connection;
    return OLE_E_ADVISENOTSUPPORTED;
}

static HRESULT WINAPI data_unadvise(IDataObject *self, DWORD connection) {
    (void)self;
    (void)connection;
    return OLE_E_ADVISENOTSUPPORTED;
}

static HRESULT WINAPI data_enum_advise(IDataObject *self, void **advises) {
    (void)self;
    (void)advises;
    return OLE_E_ADVISENOTSUPPORTED;
}

static const IDataObjectVtbl k_data_vtbl = {
    data_query, data_add_ref, data_release, data_get, data_get_here, data_query_get,
    data_canonical, data_set, data_enum, data_advise, data_unadvise, data_enum_advise,
};

/* Whether a paste (`really`) or EM_CANPASTE may go on: the callback's
 * QueryAcceptData, given the clipboard and the format asked for (0 for
 * the control's choice), must answer S_OK. Windows XP's control pastes
 * what it would have pasted whatever format the callback writes back. */
int rich_callback_accept(rich *r, UINT format, int really) {
    if (r->ole_callback == 0) {
        return 1;
    }
    clip_data *d = (clip_data *)rich_alloc(sizeof *d);
    if (d == 0) {
        return 0;
    }
    d->iface.lpVtbl = &k_data_vtbl;
    d->refs = 1;
    d->owner = r->hwnd;
    CLIPFORMAT asked = (CLIPFORMAT)format;
    const HRESULT hr =
        r->ole_callback->lpVtbl->QueryAcceptData(r->ole_callback, &d->iface, &asked, RECO_PASTE, really, NULL);
    data_release(&d->iface);
    return hr == S_OK;
}

/* WM_CONTEXTMENU with a callback: the menu it gives, if any, is tracked
 * with the parent as its owner, and the message goes no further. Without a
 * callback it goes to DefWindowProc, and on to the parent. */
int rich_callback_context_menu(rich *r, WORD seltype, int x, int y) {
    if (r->ole_callback == 0) {
        return 0;
    }
    CHARRANGE range;
    range.cpMin = r->anchor < r->caret ? r->anchor : r->caret;
    range.cpMax = r->anchor < r->caret ? r->caret : r->anchor;
    HMENU menu = NULL;
    const HRESULT hr = r->ole_callback->lpVtbl->GetContextMenu(r->ole_callback, seltype, NULL, &range, &menu);
    if (hr >= 0 && menu != NULL) {
        TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_RIGHTBUTTON, x, y, 0, GetParent(r->hwnd), NULL);
        DestroyMenu(menu);
    }
    return 1;
}

/* An \object or a \pict read in: Windows XP's control asks the callback
 * for a storage to load it into, OLE initialized or not. With one it keeps
 * a picture as a static metafile object; that needs structured storage on
 * memory, which ole32 does not have before WP11, so here the storage a
 * program might give is let go. A picture is dropped, as Windows XP drops it
 * when the callback gives none, and an object's \result is shown. */
void rich_object_found(rich *r) {
    if (r->ole_callback == 0) {
        return;
    }
    void *storage = 0;
    const HRESULT hr = r->ole_callback->lpVtbl->GetNewStorage(r->ole_callback, &storage);
    if (hr == S_OK && storage != 0) {
        ((IDataObject *)storage)->lpVtbl->Release((IDataObject *)storage);
    }
}
