/*
 * finddlg.c -- The Find and Replace dialogs (FindTextW, ReplaceTextW), as
 * Windows XP's comdlg32.dll makes them (fixtures/finddlg measured them):
 * modeless, owned by the program's window, telling it each click with the
 * registered message FINDMSGSTRING in the program's own FINDREPLACEW.
 */
#include <windows.h>
#include <commdlg.h>

#include "comdlg32_private.h"

#define RT_DIALOG_ID 5
#define FIND_FLAGS (FR_FINDNEXT | FR_REPLACE | FR_REPLACEALL | FR_DIALOGTERM)

static const WCHAR k_property[] = L"SxwFindReplace";

static UINT g_find_message;
static UINT g_help_message;

static FINDREPLACEW *data_of(HWND h) {
    return (FINDREPLACEW *)GetPropW(h, k_property);
}

static int is_replace(HWND h) {
    return GetDlgItem(h, psh1) != NULL;
}

/* Hidden controls are disabled too; the group box only hides. */
static void take_away(HWND h, int id, int hide) {
    HWND c = GetDlgItem(h, id);
    if (c == NULL) {
        return;
    }
    if (id != grp1) {
        EnableWindow(c, FALSE);
    }
    if (hide) {
        ShowWindow(c, SW_HIDE);
    }
}

/* Find Next, Replace and Replace All need something to find. */
static void update_buttons(HWND h) {
    WCHAR first[2];
    first[0] = 0;
    GetDlgItemTextW(h, edt1, first, 2);
    const BOOL on = first[0] != 0;
    const int ids[] = {IDOK, psh1, psh2};
    for (int i = 0; i < 3; ++i) {
        HWND b = GetDlgItem(h, ids[i]);
        if (b != NULL) {
            EnableWindow(b, on);
        }
    }
}

static void init_dialog(HWND h, FINDREPLACEW *fr) {
    SetPropW(h, k_property, fr);
    /* Windows XP's comdlg32 makes its dialogs control parents. */
    SetWindowLongW(h, GWL_EXSTYLE, GetWindowLongW(h, GWL_EXSTYLE) | WS_EX_CONTROLPARENT);
    const DWORD flags = fr->Flags;
    SetDlgItemTextW(h, edt1, fr->lpstrFindWhat);
    if (is_replace(h) && fr->lpstrReplaceWith != NULL) {
        SetDlgItemTextW(h, edt2, fr->lpstrReplaceWith);
    }
    if (GetDlgItem(h, rad1) != NULL) {
        CheckRadioButton(h, rad1, rad2, (flags & FR_DOWN) != 0 ? rad2 : rad1);
        if (flags & (FR_HIDEUPDOWN | FR_NOUPDOWN)) {
            const int hide = (flags & FR_HIDEUPDOWN) != 0;
            take_away(h, rad1, hide);
            take_away(h, rad2, hide);
            if (hide) {
                take_away(h, grp1, 1);
            }
        }
    }
    if (flags & FR_WHOLEWORD) {
        CheckDlgButton(h, chx1, BST_CHECKED);
    }
    if (flags & FR_MATCHCASE) {
        CheckDlgButton(h, chx2, BST_CHECKED);
    }
    if (flags & (FR_HIDEWHOLEWORD | FR_NOWHOLEWORD)) {
        take_away(h, chx1, (flags & FR_HIDEWHOLEWORD) != 0);
    }
    if (flags & (FR_HIDEMATCHCASE | FR_NOMATCHCASE)) {
        take_away(h, chx2, (flags & FR_HIDEMATCHCASE) != 0);
    }
    if ((flags & FR_SHOWHELP) == 0) {
        take_away(h, pshHelp, 1);
    }
    update_buttons(h);
}

/* Find Next, Replace or Replace All: the program's struct is updated from
 * the dialog and the owner told. */
static void tell(HWND h, FINDREPLACEW *fr, DWORD what) {
    DWORD flags = fr->Flags & ~(FIND_FLAGS | FR_WHOLEWORD | FR_MATCHCASE);
    if (!is_replace(h)) {
        flags &= ~(DWORD)FR_DOWN;
        if (IsDlgButtonChecked(h, rad2) == BST_CHECKED) {
            flags |= FR_DOWN;
        }
    }
    if (IsDlgButtonChecked(h, chx1) == BST_CHECKED) {
        flags |= FR_WHOLEWORD;
    }
    if (IsDlgButtonChecked(h, chx2) == BST_CHECKED) {
        flags |= FR_MATCHCASE;
    }
    fr->Flags = flags | what;
    GetDlgItemTextW(h, edt1, fr->lpstrFindWhat, fr->wFindWhatLen);
    if (is_replace(h) && fr->lpstrReplaceWith != NULL && fr->wReplaceWithLen > 0) {
        GetDlgItemTextW(h, edt2, fr->lpstrReplaceWith, fr->wReplaceWithLen);
    }
    SendMessageW(fr->hwndOwner, g_find_message, 0, (LPARAM)fr);
}

/* Cancel, Escape or the close box: the owner is told while the dialog is
 * still there, then it goes. The hook sees nothing after. */
static void terminate(HWND h, FINDREPLACEW *fr) {
    fr->Flags = (fr->Flags & ~(DWORD)FIND_FLAGS) | FR_DIALOGTERM;
    SendMessageW(fr->hwndOwner, g_find_message, 0, (LPARAM)fr);
    RemovePropW(h, k_property);
    DestroyWindow(h);
}

static INT_PTR CALLBACK find_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_INITDIALOG) {
        FINDREPLACEW *fr = (FINDREPLACEW *)l;
        init_dialog(h, fr);
        if ((fr->Flags & FR_ENABLEHOOK) != 0) {
            return (INT_PTR)fr->lpfnHook(h, msg, w, (LPARAM)fr);
        }
        return TRUE;
    }
    FINDREPLACEW *fr = data_of(h);
    if (fr == NULL) {
        return FALSE;
    }
    if (msg == WM_DESTROY) {
        RemovePropW(h, k_property);
        return FALSE;
    }
    if ((fr->Flags & FR_ENABLEHOOK) != 0) {
        const UINT_PTR r = fr->lpfnHook(h, msg, w, l);
        if (r != 0) {
            return (INT_PTR)r;
        }
    }
    if (msg != WM_COMMAND) {
        return FALSE;
    }
    switch (LOWORD(w)) {
    case IDOK:
        tell(h, fr, FR_FINDNEXT);
        return TRUE;
    case psh1:
        tell(h, fr, FR_REPLACE);
        return TRUE;
    case psh2:
        tell(h, fr, FR_REPLACEALL);
        return TRUE;
    case IDCANCEL:
        terminate(h, fr);
        return TRUE;
    case pshHelp:
        SendMessageW(fr->hwndOwner, g_help_message, (WPARAM)h, (LPARAM)fr);
        return TRUE;
    case edt1:
        if (HIWORD(w) == EN_CHANGE) {
            update_buttons(h);
        }
        return TRUE;
    default:
        return FALSE;
    }
}

/* The template: the program's by handle or by name, or comdlg32's own. */
static const DLGTEMPLATE *template_of(const FINDREPLACEW *fr, int replace) {
    HINSTANCE module = cd_instance;
    LPCWSTR name = MAKEINTRESOURCEW(replace ? REPLACEDLGORD : FINDDLGORD);
    if (fr->Flags & FR_ENABLETEMPLATEHANDLE) {
        return (const DLGTEMPLATE *)fr->hInstance;
    }
    if (fr->Flags & FR_ENABLETEMPLATE) {
        module = fr->hInstance;
        name = fr->lpTemplateName;
    }
    HRSRC r = FindResourceW(module, name, MAKEINTRESOURCEW(RT_DIALOG_ID));
    if (r == NULL) {
        cd_set_error(CDERR_FINDRESFAILURE);
        return NULL;
    }
    HGLOBAL g = LoadResource(module, r);
    if (g == NULL) {
        cd_set_error(CDERR_LOADRESFAILURE);
        return NULL;
    }
    return (const DLGTEMPLATE *)LockResource(g);
}

/* The checks, in the order Windows XP makes them: the struct's size, the
 * owner, the find buffer, the hook. The replace buffer is not checked. */
static HWND make(LPFINDREPLACEW fr, int replace) {
    if (fr == NULL || fr->lStructSize != sizeof(FINDREPLACEW)) {
        cd_set_error(CDERR_STRUCTSIZE);
        return NULL;
    }
    if (fr->hwndOwner == NULL || !IsWindow(fr->hwndOwner)) {
        cd_set_error(CDERR_DIALOGFAILURE);
        return NULL;
    }
    if (fr->lpstrFindWhat == NULL || fr->wFindWhatLen == 0) {
        cd_set_error(FRERR_BUFFERLENGTHZERO);
        return NULL;
    }
    if ((fr->Flags & FR_ENABLEHOOK) != 0 && fr->lpfnHook == NULL) {
        cd_set_error(CDERR_NOHOOK);
        return NULL;
    }
    if (g_find_message == 0) {
        g_find_message = RegisterWindowMessageW(FINDMSGSTRINGW);
        g_help_message = RegisterWindowMessageW(HELPMSGSTRINGW);
    }
    const DLGTEMPLATE *t = template_of(fr, replace);
    if (t == NULL) {
        return NULL;
    }
    HWND h = CreateDialogIndirectParamW(cd_instance, t, fr->hwndOwner, find_proc, (LPARAM)fr);
    if (h == NULL) {
        cd_set_error(CDERR_DIALOGFAILURE);
        return NULL;
    }
    cd_set_error(0);
    ShowWindow(h, SW_SHOWNORMAL);
    return h;
}

HWND WINAPI FindTextW(LPFINDREPLACEW lpfr) {
    return make(lpfr, 0);
}

HWND WINAPI ReplaceTextW(LPFINDREPLACEW lpfr) {
    return make(lpfr, 1);
}
