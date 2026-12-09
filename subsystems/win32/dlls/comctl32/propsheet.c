/*
 * propsheet.c -- PropertySheetW and its pages (WIN32_WORDPAD_ROADMAP.md,
 * WP8c), as Windows XP's comctl32.dll version 5 answered fixtures/propsheet
 * and as MFC's CPropertySheet drives it: a dialog made from comctl32's own
 * template 1006, a tab per page, pages made the first time they are shown,
 * modal or modeless, and the PSN_ notifications in Windows XP's order. See
 * docs/userland/WIN32.md, "Tab control and property sheets".
 */
#include "comctl32_private.h"

#define IDC_TAB 0x3020
#define IDC_APPLY 0x3021
#define SHEET_TEMPLATE 1006
#define PSN_LASTCHANCEAPPLY (PSN_FIRST - 11)
#define PSNRET_MESSAGEHANDLED 2
/* Each tab keeps its page's window and record (TCM_SETITEMEXTRA). */
#define TAB_EXTRA 8

typedef struct _PSP {
    PROPSHEETPAGEW page; /* the caller's, copied; dwSize as given */
} psp;

typedef struct sheet_page {
    psp *data;
    HWND hwnd;
    int changed;
} sheet_page;

typedef struct sheet {
    HWND hwnd;
    HWND tab;
    PROPSHEETHEADERW header;
    sheet_page *pages;
    int count;
    int capacity;
    int current;
    int modeless;
    int ended;
    INT_PTR restart; /* ID_PSRESTARTWINDOWS or ID_PSREBOOTSYSTEM */
} sheet;

static sheet *sheet_of(HWND h) {
    return (sheet *)GetWindowLongW(h, DWL_USER);
}

/* ---- Pages --------------------------------------------------------------------------------- */

/* A copy of the caller's page: as many bytes as its dwSize says, the rest
 * of the current structure zeroed. */
static psp *copy_page(const PROPSHEETPAGEW *page) {
    if (page == NULL || page->dwSize < PROPSHEETPAGEW_V1_SIZE) {
        return NULL;
    }
    const unsigned size = page->dwSize > sizeof(PROPSHEETPAGEW) ? page->dwSize : sizeof(PROPSHEETPAGEW);
    psp *copy = cc_alloc(size);
    if (copy == NULL) {
        return NULL;
    }
    const BYTE *from = (const BYTE *)page;
    BYTE *to = (BYTE *)copy;
    for (unsigned i = 0; i < page->dwSize; ++i) {
        to[i] = from[i];
    }
    return copy;
}

static const BYTE *page_template(const PROPSHEETPAGEW *page) {
    if (page->dwFlags & PSP_DLGINDIRECT) {
        return (const BYTE *)page->pResource;
    }
    HRSRC r = FindResourceW(page->hInstance, page->pszTemplate, MAKEINTRESOURCEW(5));
    return r != NULL ? LockResource(LoadResource(page->hInstance, r)) : NULL;
}

static int is_extended(const BYTE *t) {
    return ((const WORD *)t)[0] == 1 && ((const WORD *)t)[1] == 0xffff;
}

static const WORD *skip_sz_or_ord(const WORD *p) {
    if (*p == 0xffff) {
        return p + 2;
    }
    while (*p != 0) {
        ++p;
    }
    return p + 1;
}

/* The template's size in dialog units, and its caption. */
static void template_size(const BYTE *t, int *cx, int *cy) {
    const WORD *w = (const WORD *)t;
    const int at = is_extended(t) ? 11 : 7;
    *cx = (short)w[at];
    *cy = (short)w[at + 1];
}

static const WCHAR *template_caption(const BYTE *t) {
    const WORD *p = (const WORD *)t + (is_extended(t) ? 13 : 9);
    p = skip_sz_or_ord(p); /* the menu */
    p = skip_sz_or_ord(p); /* the class */
    return (const WCHAR *)p;
}

/* How many bytes a template takes, header and items. */
static unsigned template_bytes(const BYTE *t) {
    const int ex = is_extended(t);
    const WORD *w = (const WORD *)t;
    const DWORD style = ex ? *(const DWORD *)(w + 6) : *(const DWORD *)w;
    const int items = ex ? w[8] : w[4];
    const WORD *p = w + (ex ? 13 : 9);
    p = skip_sz_or_ord(p);
    p = skip_sz_or_ord(p);
    p = skip_sz_or_ord(p); /* the caption, never an ordinal */
    if (style & DS_SETFONT) {
        p += ex ? 3 : 1;
        p = skip_sz_or_ord(p);
    }
    for (int i = 0; i < items; ++i) {
        p = (const WORD *)(((ULONG_PTR)p + 3u) & ~(ULONG_PTR)3u);
        p += ex ? 12 : 9;
        p = skip_sz_or_ord(p);
        p = skip_sz_or_ord(p);
        p += 1 + (*p + 1) / 2;
    }
    return (unsigned)((const BYTE *)p - t);
}

static void *copy_bytes(const void *from, unsigned n) {
    BYTE *to = cc_alloc(n);
    if (to != NULL) {
        for (unsigned i = 0; i < n; ++i) {
            to[i] = ((const BYTE *)from)[i];
        }
    }
    return to;
}

static void set_template_style(BYTE *t, DWORD clear, DWORD set, DWORD ex_set) {
    DWORD *style = (DWORD *)(t + (is_extended(t) ? 12 : 0));
    DWORD *ex = (DWORD *)(t + (is_extended(t) ? 8 : 4));
    *style = (*style & ~clear) | set;
    *ex |= ex_set;
}

/* A title given as a string or as a resource of the page's module. */
static const WCHAR *resource_text(HINSTANCE module, LPCWSTR text, WCHAR *buffer, int size) {
    if (!IS_INTRESOURCE(text)) {
        return text;
    }
    buffer[0] = 0;
    LoadStringW(module, (UINT)(ULONG_PTR)text, buffer, size);
    return buffer;
}

static const WCHAR *page_title(const PROPSHEETPAGEW *page, WCHAR *buffer, int size) {
    if (page->dwFlags & PSP_USETITLE) {
        return resource_text(page->hInstance, page->pszTitle, buffer, size);
    }
    const BYTE *t = page_template(page);
    return t != NULL ? template_caption(t) : L"";
}

static UINT page_callback(psp *p, UINT message) {
    if ((p->page.dwFlags & PSP_USECALLBACK) && p->page.pfnCallback != NULL) {
        return p->page.pfnCallback(NULL, message, &p->page);
    }
    return 1;
}

/* ---- Notifications ------------------------------------------------------------------------- */

static LRESULT page_notify(sheet *s, int index, UINT code, LPARAM l) {
    PSHNOTIFY n;
    n.hdr.hwndFrom = s->hwnd;
    n.hdr.idFrom = 0;
    n.hdr.code = code;
    n.lParam = l;
    HWND to = index >= 0 && index < s->count ? s->pages[index].hwnd : NULL;
    return to != NULL ? SendMessageW(to, WM_NOTIFY, 0, (LPARAM)&n) : 0;
}

/* ---- Layout -------------------------------------------------------------------------------- */

static void child_rect(HWND parent, HWND child, RECT *r) {
    GetWindowRect(child, r);
    POINT a = {r->left, r->top};
    POINT b = {r->right, r->bottom};
    ScreenToClient(parent, &a);
    ScreenToClient(parent, &b);
    r->left = a.x;
    r->top = a.y;
    r->right = b.x;
    r->bottom = b.y;
}

/* Where the pages go: the tab control's display area, in the sheet. */
static void page_area(sheet *s, RECT *r) {
    RECT tab;
    child_rect(s->hwnd, s->tab, &tab);
    GetClientRect(s->tab, r);
    SendMessageW(s->tab, TCM_ADJUSTRECT, FALSE, (LPARAM)r);
    OffsetRect(r, tab.left, tab.top);
}

static int button_visible(sheet *s, int id) {
    if (id == IDHELP) {
        return (s->header.dwFlags & PSH_HASHELP) != 0;
    }
    if (id == IDC_APPLY) {
        return (s->header.dwFlags & PSH_NOAPPLYNOW) == 0;
    }
    return 1;
}

/* The tab control grown to the largest page, or kept at its own size if
 * that is larger (its whole size taken as the display area, as Windows
 * XP does); the sheet and its buttons moved by as much; the buttons it
 * shows packed against the right edge, the hidden ones just past it. */
static void lay_out(sheet *s) {
    int width = 0;
    int height = 0;
    for (int i = 0; i < s->count; ++i) {
        const BYTE *t = page_template(&s->pages[i].data->page);
        if (t == NULL) {
            continue;
        }
        int cx;
        int cy;
        template_size(t, &cx, &cy);
        RECT r = {0, 0, cx, cy};
        MapDialogRect(s->hwnd, &r);
        if (r.right > width) {
            width = r.right;
        }
        if (r.bottom > height) {
            height = r.bottom;
        }
    }
    RECT old;
    child_rect(s->hwnd, s->tab, &old);
    const int old_width = old.right - old.left;
    const int old_height = old.bottom - old.top;
    RECT want = {0, 0, width > old_width ? width : old_width, height > old_height ? height : old_height};
    SendMessageW(s->tab, TCM_ADJUSTRECT, TRUE, (LPARAM)&want);
    const int dx = (want.right - want.left) - old_width;
    const int dy = (want.bottom - want.top) - old_height;
    SetWindowPos(s->tab, NULL, 0, 0, old_width + dx, old_height + dy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    RECT frame;
    GetWindowRect(s->hwnd, &frame);
    SetWindowPos(s->hwnd, NULL, 0, 0, frame.right - frame.left + dx, frame.bottom - frame.top + dy,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    RECT client;
    GetClientRect(s->hwnd, &client);
    RECT units = {4, 0, 0, 0};
    MapDialogRect(s->hwnd, &units);
    const int gap = units.left;
    int x = client.right - gap;
    static const int order[] = {IDHELP, IDC_APPLY, IDCANCEL, IDOK};
    for (int i = 0; i < 4; ++i) {
        HWND b = GetDlgItem(s->hwnd, order[i]);
        if (b == NULL) {
            continue;
        }
        RECT r;
        child_rect(s->hwnd, b, &r);
        int left = client.right;
        if (button_visible(s, order[i])) {
            x -= r.right - r.left;
            left = x;
            x -= gap;
        } else {
            ShowWindow(b, SW_HIDE);
            if (order[i] == IDC_APPLY) {
                EnableWindow(b, FALSE);
            }
        }
        SetWindowPos(b, NULL, left, r.top + dy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

/* ---- Showing pages ------------------------------------------------------------------------- */

static void set_tab_data(sheet *s, int index) {
    struct {
        HWND hwnd;
        psp *data;
    } extra = {s->pages[index].hwnd, s->pages[index].data};
    BYTE item[sizeof(TCITEMW) + TAB_EXTRA];
    cc_zero(item, sizeof item);
    TCITEMW *ti = (TCITEMW *)item;
    ti->mask = TCIF_PARAM;
    BYTE *to = (BYTE *)&ti->lParam;
    const BYTE *from = (const BYTE *)&extra;
    for (unsigned i = 0; i < TAB_EXTRA; ++i) {
        to[i] = from[i];
    }
    SendMessageW(s->tab, TCM_SETITEMW, (WPARAM)index, (LPARAM)item);
}

/* A page's window, made the first time it is shown: PSPCB_CREATE, then
 * its template as a hidden child dialog with the control-parent styles,
 * placed over the display area. */
static int make_page(sheet *s, int index) {
    sheet_page *p = &s->pages[index];
    if (p->hwnd != NULL) {
        return 1;
    }
    if (page_callback(p->data, PSPCB_CREATE) == 0) {
        return 0;
    }
    const BYTE *t = page_template(&p->data->page);
    if (t == NULL) {
        return 0;
    }
    BYTE *copy = copy_bytes(t, template_bytes(t));
    if (copy == NULL) {
        return 0;
    }
    /* DS_MODALFRAME and DS_CONTEXTHELP go too, and with them the extended
     * styles they would give (fixtures/printdlg's General page). */
    set_template_style(copy,
                       WS_POPUP | WS_CAPTION | WS_DISABLED | WS_VISIBLE | WS_SYSMENU | WS_THICKFRAME | DS_MODALFRAME |
                           DS_CONTEXTHELP,
                       WS_CHILD | WS_TABSTOP | DS_CONTROL | DS_3DLOOK, WS_EX_CONTROLPARENT);
    p->hwnd = CreateDialogIndirectParamW(p->data->page.hInstance, (const DLGTEMPLATE *)copy, s->hwnd,
                                         p->data->page.pfnDlgProc, (LPARAM)&p->data->page);
    cc_free(copy);
    if (p->hwnd == NULL) {
        return 0;
    }
    RECT area;
    page_area(s, &area);
    SetWindowPos(p->hwnd, NULL, area.left, area.top, area.right - area.left, area.bottom - area.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    set_tab_data(s, index);
    return 1;
}

/* The focus into a page: its first tab stop, or the one
 * PSN_QUERYINITIALFOCUS names. */
static void focus_page(sheet *s, int index) {
    HWND first = GetNextDlgTabItem(s->pages[index].hwnd, NULL, FALSE);
    if (first == NULL) {
        return;
    }
    HWND chosen = (HWND)page_notify(s, index, PSN_QUERYINITIALFOCUS, (LPARAM)first);
    SetFocus(chosen != NULL ? chosen : first);
}

static void update_help(sheet *s) {
    HWND help = GetDlgItem(s->hwnd, IDHELP);
    /* Without PSH_HASHELP the button stays hidden and enabled. */
    if (help != NULL && s->current >= 0 && (s->header.dwFlags & PSH_HASHELP) != 0) {
        EnableWindow(help, (s->pages[s->current].data->page.dwFlags & PSP_HASHELP) != 0);
    }
}

/* Shows a page: PSN_SETACTIVE, the page on top of the others, the old one
 * hidden (sent to the bottom when the tabs changed it), and the focus
 * into the page unless the tab control has it. */
static int show_page(sheet *s, int index, int by_tab) {
    if (index < 0 || index >= s->count || !make_page(s, index)) {
        return 0;
    }
    const int old = s->current;
    if (!by_tab) {
        SendMessageW(s->tab, TCM_SETCURSEL, (WPARAM)index, 0);
    }
    s->current = index;
    page_notify(s, index, PSN_SETACTIVE, 0);
    SetWindowPos(s->pages[index].hwnd, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (old >= 0 && old != index && s->pages[old].hwnd != NULL) {
        if (by_tab) {
            SetWindowPos(s->pages[old].hwnd, HWND_BOTTOM, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_HIDEWINDOW);
        } else {
            ShowWindow(s->pages[old].hwnd, SW_HIDE);
        }
    }
    if (GetFocus() != s->tab) {
        focus_page(s, index);
    }
    update_help(s);
    return 1;
}

/* PSM_SETCURSEL: the current page asked to let go first. */
static int set_current(sheet *s, int index) {
    if (index < 0 || index >= s->count) {
        return 0;
    }
    if (s->current >= 0 && page_notify(s, s->current, PSN_KILLACTIVE, 0) != 0) {
        return 0;
    }
    return show_page(s, index, 0);
}

static int index_of(sheet *s, WPARAM index, LPARAM page) {
    if (page != 0) {
        for (int i = 0; i < s->count; ++i) {
            if ((LPARAM)s->pages[i].data == page) {
                return i;
            }
        }
        return -1;
    }
    return (int)index;
}

/* ---- The buttons --------------------------------------------------------------------------- */

static void set_apply(sheet *s, int enabled) {
    HWND apply = GetDlgItem(s->hwnd, IDC_APPLY);
    if (apply != NULL && button_visible(s, IDC_APPLY)) {
        EnableWindow(apply, enabled);
    }
}

/* Apply and OK: PSN_KILLACTIVE to the current page, PSN_APPLY to every
 * page made so far, then, after Apply, PSN_SETACTIVE again; last
 * PSN_LASTCHANCEAPPLY to them backwards. */
static int apply(sheet *s, int ok) {
    if (s->current >= 0 && page_notify(s, s->current, PSN_KILLACTIVE, 0) != 0) {
        return 0;
    }
    for (int i = 0; i < s->count; ++i) {
        if (s->pages[i].hwnd == NULL) {
            continue;
        }
        const LRESULT r = page_notify(s, i, PSN_APPLY, ok ? 1 : 0);
        if (r == PSNRET_INVALID || r == PSNRET_INVALID_NOCHANGEPAGE) {
            if (r == PSNRET_INVALID && i != s->current) {
                show_page(s, i, 0);
            }
            return 0;
        }
    }
    if (!ok && s->current >= 0) {
        page_notify(s, s->current, PSN_SETACTIVE, 0);
        if (GetFocus() != s->tab) {
            focus_page(s, s->current);
        }
    }
    for (int i = s->count - 1; i >= 0; --i) {
        if (s->pages[i].hwnd != NULL) {
            page_notify(s, i, PSN_LASTCHANCEAPPLY, 1);
        }
        s->pages[i].changed = 0;
    }
    set_apply(s, FALSE);
    return 1;
}

static void end_sheet(sheet *s, INT_PTR result) {
    s->ended = 1;
    if (!s->modeless) {
        EndDialog(s->hwnd, s->restart != 0 && result != 0 ? s->restart : result);
    }
}

static void cancel(sheet *s) {
    if (s->current >= 0 && page_notify(s, s->current, PSN_QUERYCANCEL, 0) != 0) {
        return;
    }
    for (int i = 0; i < s->count; ++i) {
        if (s->pages[i].hwnd != NULL) {
            page_notify(s, i, PSN_RESET, 0);
        }
    }
    end_sheet(s, 0);
}

static void press(sheet *s, int button) {
    switch (button) {
    case PSBTN_OK:
        if (apply(s, 1)) {
            end_sheet(s, 1);
        }
        break;
    case PSBTN_APPLYNOW:
        apply(s, 0);
        break;
    case PSBTN_CANCEL:
        cancel(s);
        break;
    case PSBTN_HELP:
        page_notify(s, s->current, PSN_HELP, 0);
        break;
    default:
        break;
    }
}

/* ---- Adding and removing pages ------------------------------------------------------------- */

static int add_page(sheet *s, int at, psp *data) {
    if (data == NULL) {
        return 0;
    }
    if (s->count == s->capacity) {
        const int capacity = s->capacity == 0 ? 8 : s->capacity * 2;
        sheet_page *pages = cc_alloc((unsigned)capacity * sizeof(sheet_page));
        if (pages == NULL) {
            return 0;
        }
        for (int i = 0; i < s->count; ++i) {
            pages[i] = s->pages[i];
        }
        cc_free(s->pages);
        s->pages = pages;
        s->capacity = capacity;
    }
    if (at < 0 || at > s->count) {
        at = s->count;
    }
    for (int i = s->count; i > at; --i) {
        s->pages[i] = s->pages[i - 1];
    }
    s->pages[at].data = data;
    s->pages[at].hwnd = NULL;
    s->pages[at].changed = 0;
    ++s->count;
    if (s->current >= at && s->tab != NULL) {
        ++s->current;
    }
    if (s->tab != NULL) {
        WCHAR buffer[128];
        TCITEMW item;
        cc_zero(&item, sizeof item);
        item.mask = TCIF_TEXT;
        item.pszText = (LPWSTR)page_title(&data->page, buffer, 128);
        SendMessageW(s->tab, TCM_INSERTITEMW, (WPARAM)at, (LPARAM)&item);
    }
    return 1;
}

static void free_page(psp *data) {
    page_callback(data, PSPCB_RELEASE);
    cc_free(data);
}

static int remove_page(sheet *s, int index) {
    if (index < 0 || index >= s->count) {
        return 0;
    }
    if (index == s->current) {
        const int next = index > 0 ? index - 1 : (s->count > 1 ? 1 : -1);
        if (next >= 0) {
            show_page(s, next, 0);
        }
    }
    sheet_page removed = s->pages[index];
    for (int i = index; i < s->count - 1; ++i) {
        s->pages[i] = s->pages[i + 1];
    }
    --s->count;
    if (s->current > index) {
        --s->current;
    } else if (s->current == index) {
        s->current = -1;
    }
    SendMessageW(s->tab, TCM_DELETEITEM, (WPARAM)index, 0);
    if (s->current >= 0) {
        SendMessageW(s->tab, TCM_SETCURSEL, (WPARAM)s->current, 0);
    }
    if (removed.hwnd != NULL) {
        DestroyWindow(removed.hwnd);
    }
    free_page(removed.data);
    return 1;
}

/* ---- The sheet's dialog procedure ---------------------------------------------------------- */

static void set_title(sheet *s, DWORD flags, LPCWSTR text) {
    WCHAR buffer[128];
    const WCHAR *name = resource_text(s->header.hInstance, text, buffer, 128);
    if (!(flags & PSH_PROPTITLE)) {
        SetWindowTextW(s->hwnd, name);
        return;
    }
    static const WCHAR suffix[] = L" Properties";
    WCHAR title[160];
    int n = 0;
    for (int i = 0; name != NULL && name[i] != 0 && n < 140; ++i) {
        title[n++] = name[i];
    }
    for (int i = 0; suffix[i] != 0; ++i) {
        title[n++] = suffix[i];
    }
    title[n] = 0;
    SetWindowTextW(s->hwnd, title);
}

static int start_page(sheet *s) {
    if (s->header.dwFlags & PSH_USEPSTARTPAGE) {
        WCHAR buffer[128];
        WCHAR wanted[128];
        const WCHAR *name = resource_text(s->header.hInstance, s->header.pStartPage, wanted, 128);
        for (int i = 0; i < s->count; ++i) {
            const WCHAR *title = page_title(&s->pages[i].data->page, buffer, 128);
            int same = 1;
            for (int k = 0; same && (title[k] != 0 || name[k] != 0); ++k) {
                same = title[k] == name[k];
            }
            if (same) {
                return i;
            }
        }
        return 0;
    }
    return s->header.nStartPage < (UINT)s->count ? (int)s->header.nStartPage : 0;
}

static void init_sheet(sheet *s, HWND h) {
    s->hwnd = h;
    SetWindowLongW(h, DWL_USER, (LONG)s);
    set_title(s, s->header.dwFlags, s->header.pszCaption);
    s->tab = GetDlgItem(h, IDC_TAB);
    SendMessageW(s->tab, TCM_SETITEMEXTRA, TAB_EXTRA, 0);
    const int count = s->count;
    s->count = 0;
    s->current = -1;
    for (int i = 0; i < count; ++i) {
        psp *data = s->pages[i].data;
        add_page(s, i, data);
    }
    /* The callback sees the title and the tabs, before the layout and
     * before any page exists, as on Windows XP. */
    if ((s->header.dwFlags & PSH_USECALLBACK) && s->header.pfnCallback != NULL) {
        s->header.pfnCallback(h, PSCB_INITIALIZED, 0);
    }
    lay_out(s);
    show_page(s, start_page(s), 0);
}

static void free_sheet(sheet *s) {
    for (int i = s->count - 1; i >= 0; --i) {
        free_page(s->pages[i].data);
    }
    cc_free(s->pages);
    cc_free(s);
}

static int handle_dialog_message(sheet *s, MSG *m) {
    if (m == NULL) {
        return 0;
    }
    if (m->message >= WM_KEYFIRST && m->message <= WM_KEYLAST && s->current >= 0) {
        HWND page = s->pages[s->current].hwnd;
        if (page != NULL && (m->hwnd == page || IsChild(page, m->hwnd)) &&
            page_notify(s, s->current, PSN_TRANSLATEACCELERATOR, (LPARAM)m) == PSNRET_MESSAGEHANDLED) {
            return 1;
        }
    }
    if (m->message == WM_KEYDOWN && GetKeyState(VK_CONTROL) < 0 &&
        (m->wParam == VK_TAB || m->wParam == VK_PRIOR || m->wParam == VK_NEXT)) {
        const int back = m->wParam == VK_PRIOR || (m->wParam == VK_TAB && GetKeyState(VK_SHIFT) < 0);
        int index = s->current + (back ? -1 : 1);
        if (index < 0) {
            index = s->count - 1;
        } else if (index >= s->count) {
            index = 0;
        }
        set_current(s, index);
        return 1;
    }
    return IsDialogMessageW(s->hwnd, m);
}

static INT_PTR result(HWND h, LRESULT value) {
    SetWindowLongW(h, DWL_MSGRESULT, (LONG)value);
    return TRUE;
}

static INT_PTR CALLBACK sheet_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    sheet *s = sheet_of(h);
    if (msg == WM_INITDIALOG) {
        init_sheet((sheet *)l, h);
        return FALSE;
    }
    if (s == NULL) {
        return FALSE;
    }
    switch (msg) {
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDOK:
            press(s, PSBTN_OK);
            return TRUE;
        case IDCANCEL:
            press(s, PSBTN_CANCEL);
            return TRUE;
        case IDC_APPLY:
            press(s, PSBTN_APPLYNOW);
            return TRUE;
        case IDHELP:
            press(s, PSBTN_HELP);
            return TRUE;
        default:
            return FALSE;
        }
    case WM_NOTIFY: {
        const NMHDR *n = (const NMHDR *)l;
        if (n->hwndFrom != s->tab) {
            return FALSE;
        }
        if (n->code == TCN_SELCHANGING) {
            return result(h, s->current >= 0 && page_notify(s, s->current, PSN_KILLACTIVE, 0) != 0);
        }
        if (n->code == TCN_SELCHANGE) {
            show_page(s, (int)SendMessageW(s->tab, TCM_GETCURSEL, 0, 0), 1);
        }
        return result(h, 0);
    }
    case WM_NCDESTROY:
        SetWindowLongW(h, DWL_USER, 0);
        free_sheet(s);
        return FALSE;

    case PSM_SETCURSEL:
        return result(h, set_current(s, index_of(s, w, l)));
    case PSM_REMOVEPAGE:
        return result(h, remove_page(s, index_of(s, w, l)));
    case PSM_ADDPAGE:
        return result(h, add_page(s, -1, (psp *)l));
    case PSM_INSERTPAGE:
        return result(h, add_page(s, IS_INTRESOURCE(w) ? (int)w : index_of(s, 0, (LPARAM)w) + 1, (psp *)l));
    case PSM_CHANGED:
    case PSM_UNCHANGED: {
        int any = 0;
        for (int i = 0; i < s->count; ++i) {
            if (s->pages[i].hwnd == (HWND)w && w != 0) {
                s->pages[i].changed = msg == PSM_CHANGED;
            }
            any |= s->pages[i].changed;
        }
        set_apply(s, any);
        return result(h, 0);
    }
    case PSM_APPLY:
        return result(h, apply(s, 0));
    case PSM_PRESSBUTTON:
        press(s, (int)w);
        return result(h, 0);
    case PSM_CANCELTOCLOSE: {
        static const WCHAR close[] = L"Close";
        SetDlgItemTextW(h, IDOK, close);
        EnableWindow(GetDlgItem(h, IDCANCEL), FALSE);
        return result(h, 0);
    }
    case PSM_RESTARTWINDOWS:
        s->restart |= ID_PSRESTARTWINDOWS;
        return result(h, 0);
    case PSM_REBOOTSYSTEM:
        s->restart |= ID_PSREBOOTSYSTEM;
        return result(h, 0);
    case PSM_QUERYSIBLINGS:
        for (int i = 0; i < s->count; ++i) {
            if (s->pages[i].hwnd != NULL) {
                const LRESULT r = SendMessageW(s->pages[i].hwnd, PSM_QUERYSIBLINGS, w, l);
                if (r != 0) {
                    return result(h, r);
                }
            }
        }
        return result(h, 0);
    case PSM_SETTITLEW:
        set_title(s, (DWORD)w, (LPCWSTR)l);
        return result(h, 0);
    case PSM_GETTABCONTROL:
        return result(h, (LRESULT)s->tab);
    case PSM_GETCURRENTPAGEHWND:
        return result(h, s->ended || s->current < 0 ? 0 : (LRESULT)s->pages[s->current].hwnd);
    case PSM_ISDIALOGMESSAGE:
        return result(h, handle_dialog_message(s, (MSG *)l));
    case PSM_HWNDTOINDEX:
        for (int i = 0; i < s->count; ++i) {
            if (s->pages[i].hwnd == (HWND)w) {
                return result(h, i);
            }
        }
        return result(h, -1);
    case PSM_INDEXTOHWND:
        return result(h, (int)w >= 0 && (int)w < s->count ? (LRESULT)s->pages[w].hwnd : 0);
    case PSM_PAGETOINDEX:
        return result(h, index_of(s, 0, l));
    case PSM_INDEXTOPAGE:
        return result(h, (int)w >= 0 && (int)w < s->count ? (LRESULT)s->pages[w].data : 0);
    case PSM_GETRESULT:
        return result(h, s->ended ? 1 : -1);
    default:
        return FALSE;
    }
}

/* ---- Entry points -------------------------------------------------------------------------- */

HPROPSHEETPAGE WINAPI CreatePropertySheetPageW(LPCPROPSHEETPAGEW page) {
    return copy_page(page);
}

BOOL WINAPI DestroyPropertySheetPage(HPROPSHEETPAGE page) {
    if (page == NULL) {
        return FALSE;
    }
    free_page(page);
    return TRUE;
}

/* The sheet's template, comctl32's 1006, copied so PSCB_PRECREATE may
 * change it, and made a control parent. */
static BYTE *sheet_template(void) {
    HRSRC r = FindResourceW(cc_instance, MAKEINTRESOURCEW(SHEET_TEMPLATE), MAKEINTRESOURCEW(5));
    const BYTE *t = r != NULL ? LockResource(LoadResource(cc_instance, r)) : NULL;
    return t != NULL ? copy_bytes(t, template_bytes(t)) : NULL;
}

INT_PTR WINAPI PropertySheetW(LPCPROPSHEETHEADERW header) {
    if (header == NULL || header->dwSize < PROPSHEETHEADERW_V1_SIZE ||
        (header->dwFlags & PSH_WIZARD) != 0) {
        return -1;
    }
    sheet *s = cc_alloc(sizeof(sheet));
    if (s == NULL) {
        return -1;
    }
    const unsigned size = header->dwSize < sizeof(PROPSHEETHEADERW) ? header->dwSize : sizeof(PROPSHEETHEADERW);
    for (unsigned i = 0; i < size; ++i) {
        ((BYTE *)&s->header)[i] = ((const BYTE *)header)[i];
    }
    s->current = -1;
    s->modeless = (header->dwFlags & PSH_MODELESS) != 0;
    /* By value, the pages lie dwSize bytes apart; by handle, they are
     * already copies the sheet now owns. */
    const BYTE *next = (const BYTE *)header->ppsp;
    for (UINT i = 0; i < header->nPages; ++i) {
        psp *data;
        if (header->dwFlags & PSH_PROPSHEETPAGE) {
            const PROPSHEETPAGEW *page = (const PROPSHEETPAGEW *)next;
            data = copy_page(page);
            if (page != NULL) {
                next += page->dwSize;
            }
        } else {
            data = header->phpage != NULL ? header->phpage[i] : NULL;
        }
        if (data != NULL) {
            add_page(s, -1, data);
        }
    }
    if (s->count == 0) {
        free_sheet(s);
        return -1;
    }
    BYTE *t = sheet_template();
    if (t == NULL) {
        free_sheet(s);
        return -1;
    }
    if ((header->dwFlags & PSH_USECALLBACK) && header->pfnCallback != NULL) {
        header->pfnCallback(NULL, PSCB_PRECREATE, (LPARAM)t);
    }
    set_template_style(t, 0, 0, WS_EX_CONTROLPARENT);
    INT_PTR r;
    /* Until WM_INITDIALOG the sheet is this function's to free. */
    if (s->modeless) {
        HWND h = CreateDialogIndirectParamW(cc_instance, (const DLGTEMPLATE *)t, header->hwndParent, sheet_proc,
                                            (LPARAM)s);
        r = (INT_PTR)h;
    } else {
        r = DialogBoxIndirectParamW(cc_instance, (const DLGTEMPLATE *)t, header->hwndParent, sheet_proc, (LPARAM)s);
    }
    cc_free(t);
    if (s->modeless && r == 0 && s->hwnd == NULL) {
        free_sheet(s);
    }
    return r;
}
