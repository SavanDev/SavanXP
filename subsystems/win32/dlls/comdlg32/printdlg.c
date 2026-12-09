/*
 * printdlg.c -- Print and Page Setup: PrintDlgW, PrintDlgExW and
 * PageSetupDlgW (WIN32_WORDPAD_ROADMAP.md, WP8e). SavanXP has no printer
 * (D3), so each answers as Windows XP RTM's comdlg32.dll does with none
 * installed, as fixtures/printdlg measured it: a question to install one,
 * then a failure, or the Print sheet with an empty list of printers whose
 * only way out is Cancel. See docs/userland/WIN32.md, "Print and Page
 * Setup".
 */
#include <windows.h>
#include <commdlg.h>
#include <commctrl.h>

#include "comdlg32_private.h"

#define S_OK_ 0L
#define E_FAIL_ ((long)0x80004005L)
#define E_HANDLE_ ((long)0x80070006L)
#define E_INVALIDARG_ ((long)0x80070057L)

/* The General page's templates and the ids in them (comdlg32.rc). */
#define GENERAL_TEMPLATE 100
#define GENERAL_LARGE_TEMPLATE 101
#define LOWER_TEMPLATE 1549
#define ID_PRINTERS_LIST 1000
#define ID_PRINTERS_VIEW 1001
#define ID_PRINT_TO_FILE 1002
#define ID_PREFERENCES 1010
#define ID_SELECT_LABEL 1011
#define ID_LOWER_PLACE 1073
#define ID_ALL 1056
#define ID_SELECTION 1057
#define ID_CURRENT_PAGE 1058
#define ID_PAGES 1059
#define ID_RANGES_HELP 1088
#define ID_RANGE_HELP 1089
#define ID_COPIES_LABEL 1090
#define ID_COLLATE 1040
#define ID_RANGES 1152
#define ID_COPIES 1153
#define ID_UPDOWN 9999
#define PICTURE_ADD_PRINTER 5

/* Posted to the General page once the sheet is on screen. */
#define WM_PRINT_SHOWN (WM_USER + 50)

#define PRINT_HOOKS                                                                                                   \
    (PD_ENABLEPRINTHOOK | PD_ENABLESETUPHOOK | PD_ENABLEPRINTTEMPLATE | PD_ENABLESETUPTEMPLATE |                      \
     PD_ENABLEPRINTTEMPLATEHANDLE | PD_ENABLESETUPTEMPLATEHANDLE)

static const WCHAR k_no_printer[] = L"Before you can perform printer-related tasks such as page setup or printing a "
                                    L"document, you need to install a printer. Do you want to install a printer now?";

/* What the Print sheet shows, from a PRINTDLGW or a PRINTDLGEXW. */
typedef struct print_sheet {
    int ex;
    DWORD flags;
    int warn;
    WCHAR ranges[128];
    DWORD copies;
    DWORD max_ranges;
    HINSTANCE lower_instance;
    LPCWSTR lower_name;
    HGLOBAL lower_handle;
    HWND sheet;
    HWND page;
    HWND lower;
    HWND list;
    HIMAGELIST pictures;
} print_sheet;

static int wlen(const WCHAR *s) {
    int n = 0;
    while (s[n] != 0) {
        ++n;
    }
    return n;
}

/* Appends what fits of from to to, which holds room characters. */
static void wappend(WCHAR *to, int room, const WCHAR *from) {
    int at = wlen(to);
    for (int i = 0; from[i] != 0 && at < room - 1; ++i) {
        to[at++] = from[i];
    }
    to[at] = 0;
}

static void zero(void *p, unsigned n) {
    volatile unsigned char *bytes = p;
    for (unsigned i = 0; i < n; ++i) {
        bytes[i] = 0;
    }
}

/* ---- The question to install a printer -------------------------------------------------------- */

/* Windows XP asks it with the owner's title, "Printing Error" without an
 * owner. A yes installs nothing: there is no printer to install. */
static void ask_to_install(HWND owner, int times) {
    WCHAR title[128];
    title[0] = 0;
    if (owner != NULL && IsWindow(owner)) {
        GetWindowTextW(owner, title, 128);
    } else {
        owner = NULL;
        wappend(title, 128, L"Printing Error");
    }
    for (int i = 0; i < times; ++i) {
        MessageBoxW(owner, k_no_printer, title, MB_YESNO | MB_ICONQUESTION);
    }
}

/* ---- The page ranges -------------------------------------------------------------------------- */

static void append_number(WCHAR *to, int room, DWORD n) {
    WCHAR rev[12];
    int r = 0;
    do {
        rev[r++] = (WCHAR)('0' + n % 10u);
        n /= 10u;
    } while (n != 0);
    int at = wlen(to);
    while (r > 0 && at < room - 1) {
        to[at++] = rev[--r];
    }
    to[at] = 0;
}

static void append_range(WCHAR *to, int room, DWORD from, DWORD upto) {
    if (to[0] != 0) {
        wappend(to, room, L",");
    }
    append_number(to, room, from);
    if (upto != from) {
        wappend(to, room, L"-");
        append_number(to, room, upto);
    }
}

/* ---- The lower part: page range and copies ---------------------------------------------------- */

static void set_style(HWND h, DWORD add, DWORD remove) {
    SetWindowLongW(h, GWL_STYLE, (LONG)(((DWORD)GetWindowLongW(h, GWL_STYLE) | add) & ~remove));
}

static void show_one(HWND dialog, int id, int shown) {
    HWND h = GetDlgItem(dialog, id);
    if (h != NULL) {
        EnableWindow(h, shown);
        ShowWindow(h, shown ? SW_SHOWNA : SW_HIDE);
    }
}

static void init_lower(print_sheet *p, HWND h) {
    static const int radios[4] = {ID_ALL, ID_SELECTION, ID_CURRENT_PAGE, ID_PAGES};
    const int chosen = (p->flags & PD_PAGENUMS)      ? ID_PAGES
                       : (p->flags & PD_SELECTION)   ? ID_SELECTION
                       : (p->flags & PD_CURRENTPAGE) ? ID_CURRENT_PAGE
                                                     : ID_ALL;
    /* With no printer nothing in it can be changed. The tab stop sits on
     * the chosen button, as the dialog manager moves it. */
    for (int i = 0; i < 4; ++i) {
        HWND r = GetDlgItem(h, radios[i]);
        if (r == NULL) {
            continue;
        }
        SendMessageW(r, BM_SETCHECK, radios[i] == chosen ? BST_CHECKED : BST_UNCHECKED, 0);
        set_style(r, radios[i] == chosen ? WS_TABSTOP : 0, radios[i] == chosen ? 0 : WS_TABSTOP);
        EnableWindow(r, FALSE);
    }
    if (!(p->flags & PD_NOPAGENUMS)) {
        SetDlgItemTextW(h, ID_RANGES, p->ranges);
    }
    EnableWindow(GetDlgItem(h, ID_RANGES), FALSE);
    show_one(h, ID_RANGES_HELP, !(p->flags & PD_NOPAGENUMS) && p->max_ranges > 1);
    show_one(h, ID_RANGE_HELP, !(p->flags & PD_NOPAGENUMS) && p->max_ranges <= 1);
    WCHAR copies[12];
    copies[0] = 0;
    append_number(copies, 12, p->copies);
    HWND edit = GetDlgItem(h, ID_COPIES);
    if (edit != NULL) {
        SetWindowTextW(edit, copies);
        EnableWindow(edit, FALSE);
        /* The copies box made room for the arrows, then the arrows placed
         * against its right edge, where Windows XP has them. */
        RECT r;
        GetWindowRect(edit, &r);
        MapWindowPoints(NULL, h, (POINT *)&r, 2);
        const int right = r.right;
        SetWindowPos(edit, NULL, right - 47, r.top, 47, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        CreateUpDownControl(WS_CHILD | WS_VISIBLE | WS_DISABLED | UDS_SETBUDDYINT | UDS_ALIGNRIGHT |
                                              UDS_ARROWKEYS | UDS_NOTHOUSANDS,
                                          0, 0, 17, r.bottom - r.top, h, ID_UPDOWN, cd_instance, edit, 9999, 1,
                                          (int)p->copies);
    }
    EnableWindow(GetDlgItem(h, ID_COLLATE), FALSE);
}

static INT_PTR CALLBACK lower_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    (void)w;
    if (msg == WM_INITDIALOG) {
        init_lower((print_sheet *)l, h);
        return FALSE;
    }
    return FALSE;
}

/* The program's template (PD_ENABLEPRINTTEMPLATE or its handle) or 1549,
 * as a child of the page over the place group 1073 keeps for it. */
static void make_lower(print_sheet *p) {
    HWND place = GetDlgItem(p->page, ID_LOWER_PLACE);
    RECT r;
    GetWindowRect(place, &r);
    MapWindowPoints(NULL, p->page, (POINT *)&r, 2);
    const void *data = NULL;
    if (p->lower_handle != NULL) {
        data = LockResource(p->lower_handle);
    } else {
        HRSRC res = FindResourceW(p->lower_instance, p->lower_name, MAKEINTRESOURCEW(5));
        if (res != NULL) {
            data = LockResource(LoadResource(p->lower_instance, res));
        }
    }
    if (data == NULL) {
        return;
    }
    p->lower = CreateDialogIndirectParamW(p->lower_instance, (const DLGTEMPLATE *)data, p->page, lower_proc,
                                          (LPARAM)p);
    if (p->lower == NULL) {
        return;
    }
    SetWindowLongW(p->lower, GWL_EXSTYLE, GetWindowLongW(p->lower, GWL_EXSTYLE) | WS_EX_CONTROLPARENT);
    SetWindowPos(p->lower, HWND_BOTTOM, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE);
    ShowWindow(p->lower, SW_SHOWNA);
}

/* ---- The General page ----------------------------------------------------------------------- */

/* The printer list: a SHELLDLL_DefView over the hidden list box, first in
 * the page's order, holding the shell's list view with Add Printer alone.
 * The "Select Printer" label goes inside it, hidden, where Windows XP
 * leaves it. */
static void make_printers(print_sheet *p) {
    cd_register_view();
    HWND place = GetDlgItem(p->page, ID_PRINTERS_LIST);
    SetWindowLongW(place, GWL_STYLE, GetWindowLongW(place, GWL_STYLE) & ~(LONG)(WS_BORDER | WS_HSCROLL));
    SetWindowLongW(place, GWL_EXSTYLE, GetWindowLongW(place, GWL_EXSTYLE) | WS_EX_CLIENTEDGE);
    RECT r;
    GetWindowRect(place, &r);
    MapWindowPoints(NULL, p->page, (POINT *)&r, 2);
    HWND view = CreateWindowExW(0, cd_view_class, NULL,
                                WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | WS_TABSTOP, r.left,
                                r.top, r.right - r.left, r.bottom - r.top, p->page,
                                (HMENU)(UINT_PTR)ID_PRINTERS_VIEW, cd_instance, NULL);
    SetWindowPos(view, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    HWND label = GetDlgItem(p->page, ID_SELECT_LABEL);
    if (label != NULL) {
        RECT lr;
        GetWindowRect(label, &lr);
        MapWindowPoints(NULL, p->page, (POINT *)&lr, 2);
        SetParent(label, view);
        SetWindowPos(label, NULL, lr.left, lr.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    p->list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"FolderView",
                              WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | LVS_ICON | LVS_SINGLESEL |
                                  LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS | LVS_AUTOARRANGE | LVS_EDITLABELS |
                                  LVS_ALIGNLEFT,
                              0, 0, r.right - r.left, r.bottom - r.top, view, (HMENU)1, cd_instance, NULL);
    SendMessageW(p->list, WM_SETFONT, SendMessageW(p->page, WM_GETFONT, 0, 0), FALSE);
    p->pictures = cd_load_pictures(801, 6);
    SendMessageW(p->list, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)p->pictures);
    LVITEMW item;
    zero(&item, sizeof item);
    item.mask = LVIF_TEXT | LVIF_IMAGE;
    item.pszText = (LPWSTR)L"Add Printer";
    item.iImage = PICTURE_ADD_PRINTER;
    SendMessageW(p->list, LVM_INSERTITEMW, 0, (LPARAM)&item);
}

static void init_general(print_sheet *p, HWND h) {
    p->page = h;
    p->sheet = GetParent(h);
    make_printers(p);
    EnableWindow(GetDlgItem(h, ID_PRINT_TO_FILE), FALSE);
    if (p->flags & PD_HIDEPRINTTOFILE) {
        ShowWindow(GetDlgItem(h, ID_PRINT_TO_FILE), SW_HIDE);
    }
    EnableWindow(GetDlgItem(h, ID_PREFERENCES), FALSE);
    make_lower(p);
    HWND print = GetDlgItem(p->sheet, IDOK);
    SetWindowTextW(print, L"&Print");
    EnableWindow(print, FALSE);
    PostMessageW(h, WM_PRINT_SHOWN, 0, 0);
}

static INT_PTR CALLBACK general_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    (void)w;
    print_sheet *p = (print_sheet *)GetWindowLongW(h, DWL_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        const PROPSHEETPAGEW *page = (const PROPSHEETPAGEW *)l;
        p = (print_sheet *)page->lParam;
        SetWindowLongW(h, DWL_USER, (LONG)p);
        init_general(p, h);
        return FALSE;
    }
    case WM_PRINT_SHOWN:
        /* The question comes over the sheet once it is on screen, titled
         * as the sheet; Windows XP's Print button is no longer the default
         * one after it. */
        if (p != NULL && p->warn) {
            MessageBoxW(p->sheet, k_no_printer, L"Print", MB_YESNO | MB_ICONQUESTION);
            SendMessageW(GetDlgItem(p->sheet, IDOK), BM_SETSTYLE, BS_PUSHBUTTON, TRUE);
        }
        if (p != NULL && p->list != NULL) {
            SetFocus(p->list);
        }
        return TRUE;
    case WM_NOTIFY: {
        const NMHDR *n = (const NMHDR *)l;
        if (n->code == PSN_SETACTIVE || n->code == PSN_KILLACTIVE || n->code == PSN_APPLY) {
            SetWindowLongW(h, DWL_MSGRESULT, 0);
            return TRUE;
        }
        return FALSE;
    }
    default:
        return FALSE;
    }
}

/* Windows XP's Print sheet clips its children, which comctl32's own
 * template does not ask for. */
static int CALLBACK sheet_callback(HWND h, UINT msg, LPARAM l) {
    (void)h;
    if (msg == PSCB_PRECREATE && l != 0) {
        DLGTEMPLATE *t = (DLGTEMPLATE *)l;
        if (((const WORD *)t)[1] == 0xffff) {
            ((DWORD *)t)[3] |= WS_CLIPCHILDREN; /* DLGTEMPLATEEX: its style after helpID and exStyle */
        } else {
            t->style |= WS_CLIPCHILDREN;
        }
    }
    return 0;
}

/* The sheet: its General page and the program's own pages after it. */
static void run_sheet(print_sheet *p, HWND owner, HINSTANCE instance, HPROPSHEETPAGE *extra, DWORD extra_count,
                      DWORD start) {
    (void)instance;
    PROPSHEETPAGEW general;
    zero(&general, sizeof general);
    general.dwSize = sizeof general;
    general.hInstance = cd_instance;
    general.pszTemplate =
        MAKEINTRESOURCEW((p->flags & PD_USELARGETEMPLATE) ? GENERAL_LARGE_TEMPLATE : GENERAL_TEMPLATE);
    general.pfnDlgProc = general_proc;
    general.lParam = (LPARAM)p;
    HPROPSHEETPAGE pages[17];
    DWORD count = 0;
    pages[count++] = CreatePropertySheetPageW(&general);
    for (DWORD i = 0; i < extra_count && count < 17; ++i) {
        pages[count++] = extra[i];
    }
    PROPSHEETHEADERW header;
    zero(&header, sizeof header);
    header.dwSize = sizeof header;
    header.dwFlags = PSH_USECALLBACK | (p->ex ? 0 : PSH_NOAPPLYNOW);
    header.pfnCallback = sheet_callback;
    header.hwndParent = owner;
    header.hInstance = cd_instance;
    header.pszCaption = L"Print";
    header.nPages = count;
    header.nStartPage = start == START_PAGE_GENERAL ? 0 : start + 1;
    header.phpage = pages;
    PropertySheetW(&header);
    if (p->pictures != NULL) {
        ImageList_Destroy(p->pictures);
    }
}

/* The lower part's template: comdlg32's 1549, or the program's. */
static void use_print_template(print_sheet *p, DWORD flags, HINSTANCE instance, LPCWSTR name, HGLOBAL handle) {
    p->lower_instance = cd_instance;
    p->lower_name = MAKEINTRESOURCEW(LOWER_TEMPLATE);
    if (flags & PD_ENABLEPRINTTEMPLATEHANDLE) {
        p->lower_handle = handle;
        p->lower_instance = cd_instance;
    } else if (flags & PD_ENABLEPRINTTEMPLATE) {
        p->lower_instance = instance;
        p->lower_name = name;
    }
}

/* ---- PrintDlgW ---------------------------------------------------------------------------------- */

BOOL WINAPI PrintDlgW(LPPRINTDLGW lppd) {
    if (lppd == NULL || lppd->lStructSize != sizeof(PRINTDLGW)) {
        cd_set_error(CDERR_STRUCTSIZE);
        return FALSE;
    }
    const DWORD flags = lppd->Flags;
    if (((flags & PD_ENABLEPRINTHOOK) && lppd->lpfnPrintHook == NULL) ||
        ((flags & PD_ENABLESETUPHOOK) && lppd->lpfnSetupHook == NULL)) {
        cd_set_error(CDERR_NOHOOK);
        return FALSE;
    }
    if (flags & PD_RETURNDEFAULT) {
        cd_set_error(lppd->hDevMode != NULL || lppd->hDevNames != NULL ? PDERR_RETDEFFAILURE : PDERR_NODEFAULTPRN);
        return FALSE;
    }
    /* Without hooks or templates Windows XP shows its new Print sheet; with
     * them, for Print Setup or without an owner, the old dialog, which
     * asks twice (once for Print Setup) and fails. */
    if (!(flags & (PD_PRINTSETUP | PRINT_HOOKS)) && lppd->hwndOwner != NULL && IsWindow(lppd->hwndOwner)) {
        print_sheet p;
        zero(&p, sizeof p);
        p.flags = flags;
        p.warn = !(flags & PD_NOWARNING);
        p.copies = lppd->nCopies;
        p.max_ranges = 1;
        append_range(p.ranges, 128, lppd->nFromPage, lppd->nToPage);
        use_print_template(&p, 0, NULL, NULL, NULL);
        run_sheet(&p, lppd->hwndOwner, lppd->hInstance, NULL, 0, START_PAGE_GENERAL);
        cd_set_error(0);
        return FALSE;
    }
    if (!(flags & PD_NOWARNING)) {
        ask_to_install(lppd->hwndOwner, (flags & PD_PRINTSETUP) ? 1 : 2);
    }
    cd_set_error(PDERR_NODEFAULTPRN);
    return FALSE;
}

/* ---- PageSetupDlgW -------------------------------------------------------------------------------- */

BOOL WINAPI PageSetupDlgW(LPPAGESETUPDLGW lppsd) {
    if (lppsd == NULL || lppsd->lStructSize != sizeof(PAGESETUPDLGW)) {
        cd_set_error(CDERR_STRUCTSIZE);
        return FALSE;
    }
    const DWORD flags = lppsd->Flags;
    if (((flags & PSD_ENABLEPAGESETUPHOOK) && lppsd->lpfnPageSetupHook == NULL) ||
        ((flags & PSD_ENABLEPAGEPAINTHOOK) && lppsd->lpfnPagePaintHook == NULL)) {
        cd_set_error(CDERR_NOHOOK);
        return FALSE;
    }
    /* Windows XP asks even for PSD_RETURNDEFAULT. */
    if (!(flags & PSD_NOWARNING)) {
        ask_to_install(lppsd->hwndOwner, 1);
    }
    cd_set_error(PDERR_NODEFAULTPRN);
    return FALSE;
}

/* ---- PrintDlgExW ---------------------------------------------------------------------------------- */

/* Windows XP leaves CommDlgExtendedError alone and answers in the HRESULT. */
long WINAPI PrintDlgExW(LPPRINTDLGEXW lppd) {
    if (lppd == NULL || lppd->lStructSize != sizeof(PRINTDLGEXW)) {
        return E_INVALIDARG_;
    }
    if (lppd->hwndOwner == NULL || !IsWindow(lppd->hwndOwner)) {
        return E_HANDLE_;
    }
    if (lppd->dwResultAction != 0) {
        return E_INVALIDARG_;
    }
    const DWORD flags = lppd->Flags;
    if (!(flags & PD_NOPAGENUMS)) {
        if (lppd->nMaxPageRanges == 0 || lppd->lpPageRanges == NULL || lppd->nPageRanges > lppd->nMaxPageRanges) {
            return E_INVALIDARG_;
        }
        for (DWORD i = 0; i < lppd->nPageRanges; ++i) {
            const PRINTPAGERANGE *r = &lppd->lpPageRanges[i];
            if (r->nFromPage < lppd->nMinPage || r->nToPage > lppd->nMaxPage || r->nFromPage > r->nToPage) {
                return E_INVALIDARG_;
            }
        }
    }
    if (lppd->nPropertyPages != 0 && lppd->lphPropertyPages == NULL) {
        return E_INVALIDARG_;
    }
    if (lppd->nStartPage != START_PAGE_GENERAL && lppd->nStartPage >= lppd->nPropertyPages) {
        return E_INVALIDARG_;
    }
    if (flags & PD_RETURNDEFAULT) {
        return E_FAIL_;
    }
    print_sheet p;
    zero(&p, sizeof p);
    p.ex = 1;
    p.flags = flags;
    p.warn = !(flags & PD_NOWARNING);
    p.copies = lppd->nCopies;
    p.max_ranges = lppd->nMaxPageRanges;
    if (!(flags & PD_NOPAGENUMS)) {
        for (DWORD i = 0; i < lppd->nPageRanges; ++i) {
            append_range(p.ranges, 128, lppd->lpPageRanges[i].nFromPage, lppd->lpPageRanges[i].nToPage);
        }
    }
    /* With PD_ENABLEPRINTTEMPLATEHANDLE, hInstance holds the template. */
    use_print_template(&p, flags, lppd->hInstance, lppd->lpPrintTemplateName, (HGLOBAL)lppd->hInstance);
    run_sheet(&p, lppd->hwndOwner, lppd->hInstance, (HPROPSHEETPAGE *)lppd->lphPropertyPages, lppd->nPropertyPages,
              lppd->nStartPage);
    lppd->dwResultAction = PD_RESULT_CANCEL;
    return S_OK_;
}
