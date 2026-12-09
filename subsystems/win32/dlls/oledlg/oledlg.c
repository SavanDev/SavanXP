/*
 * oledlg.dll -- the OLE user interface dialogs MFC delay-loads
 * (docs/roadmaps/open/WIN32_WORDPAD_ROADMAP.md, WP9). SavanXP has no OLE
 * servers and no OLE clipboard, so every dialog ends as cancelled without
 * showing a window: Insert Object would list nothing and Paste Special would
 * find nothing to paste. OleUIAddVerbMenuW is what MFC calls each time a menu
 * holding the object verbs opens; with no object it leaves the item as
 * Windows does then, a grayed "&Object".
 */
#define SXW_BUILDING_OLEDLG
#include <windows.h>

#define OLEUI_CANCEL 2u
#define OLEUI_ERR_STRUCTURENULL 101u

/* Every OLEUI*W structure starts with its size; a NULL one is refused. */
static UINT cancelled(const void *structure) {
    return structure == NULL ? OLEUI_ERR_STRUCTURENULL : OLEUI_CANCEL;
}

UINT WINAPI OleUIInsertObjectW(void *lpio) { return cancelled(lpio); }
UINT WINAPI OleUIPasteSpecialW(void *lpps) { return cancelled(lpps); }
UINT WINAPI OleUIEditLinksW(void *lpel) { return cancelled(lpel); }
UINT WINAPI OleUIChangeIconW(void *lpci) { return cancelled(lpci); }
UINT WINAPI OleUIConvertW(void *lpcv) { return cancelled(lpcv); }
UINT WINAPI OleUIBusyW(void *lpbz) { return cancelled(lpbz); }
UINT WINAPI OleUIChangeSourceW(void *lpcs) { return cancelled(lpcs); }
UINT WINAPI OleUIObjectPropertiesW(void *lpop) { return cancelled(lpop); }

/* Nothing is linked, so there is nothing to update: done at once. */
BOOL WINAPI OleUIUpdateLinksW(void *lpOleUILinkCntr, HWND hwndParent, LPWSTR lpszTitle, int cLinks) {
    (void)lpOleUILinkCntr;
    (void)hwndParent;
    (void)lpszTitle;
    (void)cLinks;
    return TRUE;
}

/* The item at uPos becomes "&Object", grayed, with the first verb's id: what
 * Windows does when there is no object or it lists no verbs. With an object
 * it does the same, since no server here could tell its verbs. */
BOOL WINAPI OleUIAddVerbMenuW(void *lpOleObj, LPCWSTR lpszShortType, HMENU hMenu, UINT uPos, UINT uIDVerbMin,
                              UINT uIDVerbMax, BOOL bAddConvert, UINT idConvert, HMENU *lphMenu) {
    static const WCHAR k_object[] = {'&', 'O', 'b', 'j', 'e', 'c', 't', 0};
    (void)lpOleObj;
    (void)lpszShortType;
    (void)uIDVerbMax;
    (void)bAddConvert;
    (void)idConvert;
    if (hMenu == NULL || lphMenu == NULL) {
        return FALSE;
    }
    *lphMenu = NULL;
    RemoveMenu(hMenu, uPos, MF_BYPOSITION);
    InsertMenuW(hMenu, uPos, MF_BYPOSITION | MF_STRING | MF_GRAYED, uIDVerbMin, k_object);
    return FALSE;
}
