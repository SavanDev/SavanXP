/*
 * richole.h -- The RichEdit control's OLE interfaces, written for C
 * (WIN32_WORDPAD_ROADMAP.md, WP7d): IRichEditOle, which EM_GETOLEINTERFACE
 * hands out, IRichEditOleCallback, which EM_SETOLECALLBACK takes, and the
 * IDataObject the control hands the callback, with the few COM types they
 * need. The layouts and values are the Windows
 * SDK's; the interfaces OLE would pass through them (storages, client
 * sites, data objects, OLE objects) are opaque pointers here.
 */
#ifndef SAVANXP_WIN32_RICHOLE_H
#define SAVANXP_WIN32_RICHOLE_H

#include <windows.h>
#include <richedit.h>

/* ---- COM ------------------------------------------------------------- */

#ifndef SAVANXP_WIN32_COM_TYPES
#define SAVANXP_WIN32_COM_TYPES
typedef long HRESULT;
typedef unsigned long ULONG;

typedef struct _GUID {
    DWORD Data1;
    WORD Data2;
    WORD Data3;
    BYTE Data4[8];
} GUID;

typedef GUID IID;
typedef GUID CLSID;
typedef const IID *REFIID;
typedef const CLSID *REFCLSID;
typedef WORD CLIPFORMAT;

#define S_OK ((HRESULT)0L)
#define S_FALSE ((HRESULT)1L)
#define E_NOTIMPL ((HRESULT)0x80004001L)
#define E_NOINTERFACE ((HRESULT)0x80004002L)
#define E_POINTER ((HRESULT)0x80004003L)
#define E_FAIL ((HRESULT)0x80004005L)
#define E_OUTOFMEMORY ((HRESULT)0x8007000EL)
#define E_INVALIDARG ((HRESULT)0x80070057L)
#endif

/* ---- IDataObject ------------------------------------------------------- */

#define DVASPECT_CONTENT 1
#define TYMED_NULL 0
#define TYMED_HGLOBAL 1
#define DV_E_FORMATETC ((HRESULT)0x80040064L)
#define DV_E_TYMED ((HRESULT)0x80040069L)
#define DV_E_LINDEX ((HRESULT)0x80040068L)
#define DV_E_DVASPECT ((HRESULT)0x8004006BL)
#define OLE_E_ADVISENOTSUPPORTED ((HRESULT)0x80040003L)

typedef struct tagFORMATETC {
    CLIPFORMAT cfFormat;
    void *ptd;
    DWORD dwAspect;
    LONG lindex;
    DWORD tymed;
} FORMATETC;

typedef struct tagSTGMEDIUM {
    DWORD tymed;
    HGLOBAL hGlobal; /* the union's member for TYMED_HGLOBAL */
    void *pUnkForRelease;
} STGMEDIUM;

typedef struct IDataObject IDataObject;

typedef struct IDataObjectVtbl {
    HRESULT(WINAPI *QueryInterface)(IDataObject *self, REFIID riid, void **object);
    ULONG(WINAPI *AddRef)(IDataObject *self);
    ULONG(WINAPI *Release)(IDataObject *self);
    HRESULT(WINAPI *GetData)(IDataObject *self, FORMATETC *format, STGMEDIUM *medium);
    HRESULT(WINAPI *GetDataHere)(IDataObject *self, FORMATETC *format, STGMEDIUM *medium);
    HRESULT(WINAPI *QueryGetData)(IDataObject *self, FORMATETC *format);
    HRESULT(WINAPI *GetCanonicalFormatEtc)(IDataObject *self, FORMATETC *in, FORMATETC *out);
    HRESULT(WINAPI *SetData)(IDataObject *self, FORMATETC *format, STGMEDIUM *medium, BOOL release);
    HRESULT(WINAPI *EnumFormatEtc)(IDataObject *self, DWORD direction, void **formats);
    HRESULT(WINAPI *DAdvise)(IDataObject *self, FORMATETC *format, DWORD flags, void *sink, DWORD *connection);
    HRESULT(WINAPI *DUnadvise)(IDataObject *self, DWORD connection);
    HRESULT(WINAPI *EnumDAdvise)(IDataObject *self, void **advises);
} IDataObjectVtbl;

struct IDataObject {
    const IDataObjectVtbl *lpVtbl;
};

/* ---- Objects in the text ----------------------------------------------- */

#define REO_GETOBJ_NO_INTERFACES 0x00000000
#define REO_GETOBJ_POLEOBJ 0x00000001
#define REO_GETOBJ_PSTG 0x00000002
#define REO_GETOBJ_POLESITE 0x00000004
#define REO_GETOBJ_ALL_INTERFACES 0x00000007

#define REO_CP_SELECTION ((ULONG)-1L)
#define REO_IOB_SELECTION ((ULONG)-1L)
#define REO_IOB_USE_CP ((ULONG)-2L)

#define RECO_PASTE 0x00000000
#define RECO_DROP 0x00000001
#define RECO_COPY 0x00000002
#define RECO_CUT 0x00000003
#define RECO_DRAG 0x00000004

typedef struct _reobject {
    DWORD cbStruct;
    LONG cp;
    CLSID clsid;
    void *poleobj;
    void *pstg;
    void *polesite;
    SIZE sizel;
    DWORD dvaspect;
    DWORD dwFlags;
    DWORD dwUser;
} REOBJECT;

/* ---- IRichEditOle -------------------------------------------------------- */

typedef struct IRichEditOle IRichEditOle;

typedef struct IRichEditOleVtbl {
    HRESULT(WINAPI *QueryInterface)(IRichEditOle *self, REFIID riid, void **object);
    ULONG(WINAPI *AddRef)(IRichEditOle *self);
    ULONG(WINAPI *Release)(IRichEditOle *self);
    HRESULT(WINAPI *GetClientSite)(IRichEditOle *self, void **site);
    LONG(WINAPI *GetObjectCount)(IRichEditOle *self);
    LONG(WINAPI *GetLinkCount)(IRichEditOle *self);
    HRESULT(WINAPI *GetObject)(IRichEditOle *self, LONG iob, REOBJECT *reobject, DWORD flags);
    HRESULT(WINAPI *InsertObject)(IRichEditOle *self, REOBJECT *reobject);
    HRESULT(WINAPI *ConvertObject)(IRichEditOle *self, LONG iob, REFCLSID clsid, LPCSTR user_type);
    HRESULT(WINAPI *ActivateAs)(IRichEditOle *self, REFCLSID clsid, REFCLSID as);
    HRESULT(WINAPI *SetHostNames)(IRichEditOle *self, LPCSTR app, LPCSTR document);
    HRESULT(WINAPI *SetLinkAvailable)(IRichEditOle *self, LONG iob, BOOL available);
    HRESULT(WINAPI *SetDvaspect)(IRichEditOle *self, LONG iob, DWORD dvaspect);
    HRESULT(WINAPI *HandsOffStorage)(IRichEditOle *self, LONG iob);
    HRESULT(WINAPI *SaveCompleted)(IRichEditOle *self, LONG iob, void *storage);
    HRESULT(WINAPI *InPlaceDeactivate)(IRichEditOle *self);
    HRESULT(WINAPI *ContextSensitiveHelp)(IRichEditOle *self, BOOL enter);
    HRESULT(WINAPI *GetClipboardData)(IRichEditOle *self, CHARRANGE *range, DWORD reco, void **data);
    HRESULT(WINAPI *ImportDataObject)(IRichEditOle *self, void *data, CLIPFORMAT format, HGLOBAL picture);
} IRichEditOleVtbl;

struct IRichEditOle {
    const IRichEditOleVtbl *lpVtbl;
};

/* ---- IRichEditOleCallback ------------------------------------------------ */

typedef struct IRichEditOleCallback IRichEditOleCallback;

typedef struct IRichEditOleCallbackVtbl {
    HRESULT(WINAPI *QueryInterface)(IRichEditOleCallback *self, REFIID riid, void **object);
    ULONG(WINAPI *AddRef)(IRichEditOleCallback *self);
    ULONG(WINAPI *Release)(IRichEditOleCallback *self);
    HRESULT(WINAPI *GetNewStorage)(IRichEditOleCallback *self, void **storage);
    HRESULT(WINAPI *GetInPlaceContext)(IRichEditOleCallback *self, void **frame, void **document, void *info);
    HRESULT(WINAPI *ShowContainerUI)(IRichEditOleCallback *self, BOOL show);
    HRESULT(WINAPI *QueryInsertObject)(IRichEditOleCallback *self, CLSID *clsid, void *storage, LONG cp);
    HRESULT(WINAPI *DeleteObject)(IRichEditOleCallback *self, void *object);
    HRESULT(WINAPI *QueryAcceptData)(IRichEditOleCallback *self, void *data, CLIPFORMAT *format, DWORD reco,
                                     BOOL really, HGLOBAL picture);
    HRESULT(WINAPI *ContextSensitiveHelp)(IRichEditOleCallback *self, BOOL enter);
    HRESULT(WINAPI *GetClipboardData)(IRichEditOleCallback *self, CHARRANGE *range, DWORD reco, void **data);
    HRESULT(WINAPI *GetDragDropEffect)(IRichEditOleCallback *self, BOOL drag, DWORD key_state, DWORD *effect);
    HRESULT(WINAPI *GetContextMenu)(IRichEditOleCallback *self, WORD seltype, void *object, CHARRANGE *range,
                                    HMENU *menu);
} IRichEditOleCallbackVtbl;

struct IRichEditOleCallback {
    const IRichEditOleCallbackVtbl *lpVtbl;
};

_Static_assert(sizeof(REOBJECT) == 56, "REOBJECT is the SDK's size");
_Static_assert(sizeof(FORMATETC) == 20, "FORMATETC is the SDK's size");
_Static_assert(sizeof(STGMEDIUM) == 12, "STGMEDIUM is the SDK's size");

#endif
