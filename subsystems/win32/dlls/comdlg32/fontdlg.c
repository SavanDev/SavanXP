/*
 * fontdlg.c -- The Font dialog (ChooseFontW), as Windows XP's comdlg32.dll
 * makes it (fixtures/fontdlg measured it): modal, listing the faces gdi32
 * enumerates with their styles, sizes and scripts, and handing the choice
 * back in the program's CHOOSEFONTW and LOGFONTW.
 */
#include <windows.h>
#include <commdlg.h>

#include "comdlg32_private.h"

#define RT_DIALOG_ID 5
#define DEFAULT_POINTS 10

static const WCHAR k_property[] = L"SxwChooseFont";

/* The Effects colours, in Windows XP's order. */
static const struct {
    COLORREF color;
    const WCHAR *name;
} k_colors[16] = {
    {RGB(0, 0, 0), L"Black"},         {RGB(128, 0, 0), L"Maroon"},    {RGB(0, 128, 0), L"Green"},
    {RGB(128, 128, 0), L"Olive"},     {RGB(0, 0, 128), L"Navy"},      {RGB(128, 0, 128), L"Purple"},
    {RGB(0, 128, 128), L"Teal"},      {RGB(128, 128, 128), L"Gray"},  {RGB(192, 192, 192), L"Silver"},
    {RGB(255, 0, 0), L"Red"},         {RGB(0, 255, 0), L"Lime"},      {RGB(255, 255, 0), L"Yellow"},
    {RGB(0, 0, 255), L"Blue"},        {RGB(255, 0, 255), L"Fuchsia"}, {RGB(0, 255, 255), L"Aqua"},
    {RGB(255, 255, 255), L"White"},
};

/* The styles every face is offered in; an italic one hands back lfItalic
 * 255, as Windows XP does. */
static const struct {
    const WCHAR *name;
    LONG weight;
    BYTE italic;
} k_styles[4] = {
    {L"Regular", FW_NORMAL, 0},
    {L"Italic", FW_NORMAL, 255},
    {L"Bold", FW_BOLD, 0},
    {L"Bold Italic", FW_BOLD, 255},
};

/* The sizes a scalable face offers. */
static const int k_sizes[16] = {8, 9, 10, 11, 12, 14, 16, 18, 20, 22, 24, 26, 28, 36, 48, 72};

static CHOOSEFONTW *data_of(HWND h) {
    return (CHOOSEFONTW *)GetPropW(h, k_property);
}

static void zero(void *p, unsigned n) {
    volatile unsigned char *b = p;
    for (unsigned i = 0; i < n; ++i) {
        b[i] = 0;
    }
}

static void copy_w(WCHAR *to, const WCHAR *from, int units) {
    int i = 0;
    for (; i < units - 1 && from[i] != 0; ++i) {
        to[i] = from[i];
    }
    to[i] = 0;
}

static int append(WCHAR *to, int at, const WCHAR *text) {
    while (*text != 0) {
        to[at++] = *text++;
    }
    to[at] = 0;
    return at;
}

static void int_text(WCHAR *to, int v) {
    WCHAR digits[12];
    int n = 0;
    int i = 0;
    if (v < 0) {
        to[i++] = '-';
        v = -v;
    }
    do {
        digits[n++] = (WCHAR)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    while (n > 0) {
        to[i++] = digits[--n];
    }
    to[i] = 0;
}

/* A size typed or picked: digits, with spaces around them. */
static int text_points(const WCHAR *t, int *points) {
    int v = 0;
    int i = 0;
    while (t[i] == ' ') {
        ++i;
    }
    if (t[i] < '0' || t[i] > '9') {
        return 0;
    }
    for (; t[i] >= '0' && t[i] <= '9'; ++i) {
        v = v * 10 + (t[i] - '0');
    }
    while (t[i] == ' ') {
        ++i;
    }
    if (t[i] != 0) {
        return 0;
    }
    *points = v;
    return 1;
}

static int screen_dpi(void) {
    HDC dc = GetDC(NULL);
    const int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(NULL, dc);
    return dpi > 0 ? dpi : 96;
}

static int list_find(HWND h, int id, const WCHAR *text) {
    return (int)SendDlgItemMessageW(h, id, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)text);
}

static void list_select(HWND h, int id, int index) {
    SendDlgItemMessageW(h, id, CB_SETCURSEL, (WPARAM)index, 0);
}

/* ---- The lists ----------------------------------------------------------------------------- */

typedef struct face_scan {
    HWND dialog;
    DWORD flags;
    BYTE charsets[32];
    int count;
} face_scan;

/* One face per family; its data keeps the font type and the enumeration's
 * pitch and family, which the LOGFONTW handed back carries. */
static int CALLBACK add_face(const LOGFONTW *lf, const TEXTMETRICW *tm, DWORD type, LPARAM param) {
    const face_scan *f = (const face_scan *)param;
    (void)tm;
    if ((f->flags & CF_TTONLY) && (type & TRUETYPE_FONTTYPE) == 0) {
        return 1;
    }
    if ((f->flags & CF_FIXEDPITCHONLY) && (lf->lfPitchAndFamily & 3) != FIXED_PITCH) {
        return 1;
    }
    if ((f->flags & CF_SCALABLEONLY) && (type & RASTER_FONTTYPE) != 0) {
        return 1;
    }
    if ((f->flags & CF_NOVERTFONTS) && lf->lfFaceName[0] == '@') {
        return 1;
    }
    if (list_find(f->dialog, cmb1, lf->lfFaceName) != CB_ERR) {
        return 1;
    }
    HWND list = GetDlgItem(f->dialog, cmb1);
    const int i = (int)SendMessageW(list, CB_ADDSTRING, 0, (LPARAM)lf->lfFaceName);
    if (i >= 0) {
        SendMessageW(list, CB_SETITEMDATA, (WPARAM)i, MAKELONG(type, lf->lfPitchAndFamily));
    }
    return 1;
}

static void fill_faces(HWND h, DWORD flags) {
    face_scan f;
    zero(&f, sizeof f);
    f.dialog = h;
    f.flags = flags;
    LOGFONTW lf;
    zero(&lf, sizeof lf);
    lf.lfCharSet = DEFAULT_CHARSET;
    HDC dc = GetDC(NULL);
    EnumFontFamiliesExW(dc, &lf, add_face, (LPARAM)&f, 0);
    ReleaseDC(NULL, dc);
}

static void fill_styles(HWND h) {
    HWND list = GetDlgItem(h, cmb2);
    SendMessageW(list, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < 4; ++i) {
        SendMessageW(list, CB_ADDSTRING, 0, (LPARAM)k_styles[i].name);
    }
}

static void fill_sizes(HWND h, const CHOOSEFONTW *cf) {
    HWND list = GetDlgItem(h, cmb3);
    SendMessageW(list, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < 16; ++i) {
        const int size = k_sizes[i];
        if ((cf->Flags & CF_LIMITSIZE) && (size < cf->nSizeMin || size > cf->nSizeMax)) {
            continue;
        }
        WCHAR text[12];
        int_text(text, size);
        /* In order of size: the list sorts its strings. */
        SendMessageW(list, CB_INSERTSTRING, (WPARAM)-1, (LPARAM)text);
    }
}

static int CALLBACK add_script(const LOGFONTW *lf, const TEXTMETRICW *tm, DWORD type, LPARAM param) {
    face_scan *f = (face_scan *)param;
    const ENUMLOGFONTEXW *elf = (const ENUMLOGFONTEXW *)lf;
    (void)tm;
    (void)type;
    for (int i = 0; i < f->count; ++i) {
        if (f->charsets[i] == lf->lfCharSet) {
            return 1;
        }
    }
    if (f->count < 32) {
        f->charsets[f->count++] = lf->lfCharSet;
        HWND list = GetDlgItem(f->dialog, cmb5);
        const int i = (int)SendMessageW(list, CB_ADDSTRING, 0, (LPARAM)elf->elfScript);
        if (i >= 0) {
            SendMessageW(list, CB_SETITEMDATA, (WPARAM)i, lf->lfCharSet);
        }
    }
    return 1;
}

/* The scripts of the face chosen, none without one; the first selected. */
static void fill_scripts(HWND h) {
    SendDlgItemMessageW(h, cmb5, CB_RESETCONTENT, 0, 0);
    const int i = (int)SendDlgItemMessageW(h, cmb1, CB_GETCURSEL, 0, 0);
    if (i < 0 || SendDlgItemMessageW(h, cmb1, CB_GETLBTEXTLEN, (WPARAM)i, 0) >= LF_FACESIZE) {
        return;
    }
    face_scan f;
    zero(&f, sizeof f);
    f.dialog = h;
    LOGFONTW lf;
    zero(&lf, sizeof lf);
    lf.lfCharSet = DEFAULT_CHARSET;
    SendDlgItemMessageW(h, cmb1, CB_GETLBTEXT, (WPARAM)i, (LPARAM)lf.lfFaceName);
    HDC dc = GetDC(NULL);
    EnumFontFamiliesExW(dc, &lf, add_script, (LPARAM)&f, 0);
    ReleaseDC(NULL, dc);
    list_select(h, cmb5, 0);
}

/* ---- The font the dialog holds ------------------------------------------------------------- */

/* What the dialog holds, as WM_CHOOSEFONT_GETLOGFONT and OK hand it back.
 * Whether a face, style and size are chosen is said in the program's flags
 * (CF_NOFACESEL, CF_NOSTYLESEL, CF_NOSIZESEL, each set or cleared); a
 * missing size counts as 10 points. */
static void get_logfont(HWND h, CHOOSEFONTW *cf, LOGFONTW *lf, int *points_out, WORD *type_out) {
    zero(lf, sizeof *lf);
    cf->Flags &= ~(DWORD)(CF_NOFACESEL | CF_NOSTYLESEL | CF_NOSIZESEL);
    WORD type = 0;
    WCHAR face[LF_FACESIZE];
    face[0] = 0;
    GetDlgItemTextW(h, cmb1, face, LF_FACESIZE);
    const int f = face[0] != 0 ? list_find(h, cmb1, face) : CB_ERR;
    if (f >= 0) {
        const DWORD data = (DWORD)SendDlgItemMessageW(h, cmb1, CB_GETITEMDATA, (WPARAM)f, 0);
        copy_w(lf->lfFaceName, face, LF_FACESIZE);
        lf->lfOutPrecision = 3;  /* OUT_STROKE_PRECIS */
        lf->lfClipPrecision = 2; /* CLIP_STROKE_PRECIS */
        lf->lfQuality = 1;       /* DRAFT_QUALITY */
        lf->lfPitchAndFamily = (BYTE)HIWORD(data);
        type = (WORD)(LOWORD(data) | SCREEN_FONTTYPE);
        const int sc = (int)SendDlgItemMessageW(h, cmb5, CB_GETCURSEL, 0, 0);
        if (sc >= 0) {
            lf->lfCharSet = (BYTE)SendDlgItemMessageW(h, cmb5, CB_GETITEMDATA, (WPARAM)sc, 0);
        }
    } else {
        cf->Flags |= CF_NOFACESEL;
    }
    WCHAR style[32];
    style[0] = 0;
    GetDlgItemTextW(h, cmb2, style, 32);
    const int st = style[0] != 0 ? list_find(h, cmb2, style) : CB_ERR;
    lf->lfWeight = FW_NORMAL;
    if (st >= 0 && st < 4) {
        lf->lfWeight = k_styles[st].weight;
        lf->lfItalic = k_styles[st].italic;
    } else {
        cf->Flags |= CF_NOSTYLESEL;
    }
    type |= lf->lfWeight >= FW_BOLD ? BOLD_FONTTYPE : 0;
    type |= lf->lfItalic != 0 ? ITALIC_FONTTYPE : 0;
    if ((type & (BOLD_FONTTYPE | ITALIC_FONTTYPE)) == 0) {
        type |= REGULAR_FONTTYPE;
    }
    WCHAR size[16];
    size[0] = 0;
    GetDlgItemTextW(h, cmb3, size, 16);
    int points = 0;
    if (!text_points(size, &points)) {
        cf->Flags |= CF_NOSIZESEL;
        points = DEFAULT_POINTS;
    }
    lf->lfHeight = -MulDiv(points, screen_dpi(), 72);
    if (cf->Flags & CF_EFFECTS) {
        lf->lfStrikeOut = IsDlgButtonChecked(h, chx1) == BST_CHECKED;
        lf->lfUnderline = IsDlgButtonChecked(h, chx2) == BST_CHECKED;
    }
    if (points_out != NULL) {
        *points_out = points;
    }
    if (type_out != NULL) {
        *type_out = type;
    }
}

/* The program's font, with the style CF_USESTYLE names, chosen in the
 * lists. */
static void choose(HWND h, const CHOOSEFONTW *cf, const LOGFONTW *lf) {
    list_select(h, cmb1, list_find(h, cmb1, lf->lfFaceName));
    int st = (lf->lfWeight >= FW_BOLD ? 2 : 0) + (lf->lfItalic != 0 ? 1 : 0);
    if ((cf->Flags & CF_USESTYLE) && cf->lpszStyle != NULL && cf->lpszStyle[0] != 0) {
        const int named = list_find(h, cmb2, cf->lpszStyle);
        if (named >= 0) {
            st = named;
        }
    }
    list_select(h, cmb2, st);
    if (lf->lfHeight != 0) {
        const int height = lf->lfHeight < 0 ? -lf->lfHeight : lf->lfHeight;
        WCHAR text[12];
        int_text(text, MulDiv(height, 72, screen_dpi()));
        const int at = list_find(h, cmb3, text);
        list_select(h, cmb3, at);
        if (at < 0) {
            SetDlgItemTextW(h, cmb3, text);
        }
    }
    if (cf->Flags & CF_EFFECTS) {
        CheckDlgButton(h, chx1, lf->lfStrikeOut ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, chx2, lf->lfUnderline ? BST_CHECKED : BST_UNCHECKED);
    }
    fill_scripts(h);
    const int n = (int)SendDlgItemMessageW(h, cmb5, CB_GETCOUNT, 0, 0);
    for (int i = 0; i < n; ++i) {
        if ((BYTE)SendDlgItemMessageW(h, cmb5, CB_GETITEMDATA, (WPARAM)i, 0) == lf->lfCharSet) {
            list_select(h, cmb5, i);
            break;
        }
    }
}

/* ---- Drawing ------------------------------------------------------------------------------- */

/* An item of the owner-drawn lists: its text, after a swatch in the colour
 * list. Windows XP's TrueType mark in the face list is not drawn; its room
 * is left. */
static void draw_item(HWND h, const DRAWITEMSTRUCT *d) {
    /* The combo box, not hwndItem: a list's item comes from the list. */
    HWND combo = GetDlgItem(h, (int)d->CtlID);
    const int selected = (d->itemState & ODS_SELECTED) != 0;
    FillRect(d->hDC, &d->rcItem, GetSysColorBrush(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW));
    if (d->itemID != (UINT)-1) {
        WCHAR text[LF_FACESIZE + 32];
        text[0] = 0;
        if (SendMessageW(combo, CB_GETLBTEXTLEN, d->itemID, 0) < LF_FACESIZE + 32) {
            SendMessageW(combo, CB_GETLBTEXT, d->itemID, (LPARAM)text);
        }
        RECT r = d->rcItem;
        r.left += 2;
        if (d->CtlID == cmb4) {
            RECT swatch = {r.left, r.top + 2, r.left + 24, r.bottom - 2};
            HBRUSH b = CreateSolidBrush((COLORREF)SendMessageW(combo, CB_GETITEMDATA, d->itemID, 0));
            FillRect(d->hDC, &swatch, b);
            DeleteObject(b);
            FrameRect(d->hDC, &swatch, GetSysColorBrush(COLOR_WINDOWTEXT));
            r.left = swatch.right + 4;
        } else if (d->CtlID == cmb1) {
            r.left += 20;
        }
        SetBkMode(d->hDC, TRANSPARENT);
        SetTextColor(d->hDC, GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
        DrawTextW(d->hDC, text, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    }
    if (d->itemState & ODS_FOCUS) {
        DrawFocusRect(d->hDC, &d->rcItem);
    }
}

static void sample_rect(HWND h, RECT *r) {
    GetWindowRect(GetDlgItem(h, stc5), r);
    MapWindowPoints(NULL, h, (POINT *)r, 2);
}

/* The sample, in the font and colour chosen, where the hidden stc5 is. */
static void paint_sample(HWND h, CHOOSEFONTW *cf) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT r;
    sample_rect(h, &r);
    const DWORD flags = cf->Flags;
    LOGFONTW lf;
    get_logfont(h, cf, &lf, NULL, NULL);
    cf->Flags = flags;
    HFONT font = CreateFontIndirectW(&lf);
    HGDIOBJ old = SelectObject(dc, font);
    COLORREF color = GetSysColor(COLOR_WINDOWTEXT);
    const int c = (int)SendDlgItemMessageW(h, cmb4, CB_GETCURSEL, 0, 0);
    if ((flags & CF_EFFECTS) && c >= 0) {
        color = (COLORREF)SendDlgItemMessageW(h, cmb4, CB_GETITEMDATA, (WPARAM)c, 0);
    }
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    WCHAR text[32];
    text[0] = 0;
    GetDlgItemTextW(h, stc5, text, 32);
    DrawTextW(dc, text, -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX | DT_NOCLIP);
    SelectObject(dc, old);
    DeleteObject(font);
    EndPaint(h, &ps);
}

static void sample_changed(HWND h) {
    RECT r;
    sample_rect(h, &r);
    InvalidateRect(h, &r, TRUE);
}

/* ---- The dialog ---------------------------------------------------------------------------- */

/* The dialog font's height: what the owner-drawn lists' items measure. */
static int dialog_text_height(HWND h) {
    HDC dc = GetDC(h);
    HGDIOBJ old = SelectObject(dc, (HFONT)SendMessageW(h, WM_GETFONT, 0, 0));
    TEXTMETRICW tm;
    zero(&tm, sizeof tm);
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(h, dc);
    return tm.tmHeight;
}

/* Windows XP measures the lists' items at the font's height and their
 * selection fields a pixel more (fixtures/fontdlg asks it). */
static void measure_item(HWND h, MEASUREITEMSTRUCT *mi) {
    const int height = dialog_text_height(h);
    mi->itemHeight = (UINT)((int)mi->itemID == -1 ? height + 1 : height);
}

/* The face and size lists end as Windows XP leaves them: their edit as
 * high as a plain combo box's, the font's height and two, and the combo
 * box no taller than its list. */
static void fit_list(HWND h, int id) {
    HWND c = GetDlgItem(h, id);
    if (c == NULL || (GetWindowLongW(c, GWL_STYLE) & 3) != CBS_SIMPLE) {
        return;
    }
    SendMessageW(c, CB_SETITEMHEIGHT, (WPARAM)-1, dialog_text_height(h) + 2);
    HWND list = NULL;
    for (HWND ch = GetWindow(c, GW_CHILD); ch != NULL; ch = GetWindow(ch, GW_HWNDNEXT)) {
        WCHAR name[16];
        name[0] = 0;
        GetClassNameW(ch, name, 16);
        if (name[0] == 'C') {
            list = ch;
        }
    }
    if (list == NULL) {
        return;
    }
    RECT box;
    RECT r;
    GetWindowRect(c, &box);
    GetWindowRect(list, &r);
    SetWindowPos(c, NULL, 0, 0, box.right - box.left, r.bottom - box.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

/* A control the flags leave out is hidden and disabled. */
static void take_away(HWND h, int id) {
    HWND c = GetDlgItem(h, id);
    if (c != NULL) {
        EnableWindow(c, FALSE);
        ShowWindow(c, SW_HIDE);
    }
}

static void clear(HWND h, int id) {
    list_select(h, id, -1);
    SetDlgItemTextW(h, id, L"");
}

static void init_dialog(HWND h, CHOOSEFONTW *cf) {
    SetPropW(h, k_property, cf);
    /* Windows XP's comdlg32 makes its dialogs control parents. */
    SetWindowLongW(h, GWL_EXSTYLE, GetWindowLongW(h, GWL_EXSTYLE) | WS_EX_CONTROLPARENT);
    const DWORD flags = cf->Flags;
    fit_list(h, cmb1);
    fit_list(h, cmb3);
    if ((flags & CF_APPLY) == 0) {
        take_away(h, psh3);
    }
    if ((flags & CF_SHOWHELP) == 0) {
        take_away(h, pshHelp);
    }
    if (flags & CF_EFFECTS) {
        HWND colors = GetDlgItem(h, cmb4);
        for (int i = 0; i < 16; ++i) {
            const int at = (int)SendMessageW(colors, CB_ADDSTRING, 0, (LPARAM)k_colors[i].name);
            SendMessageW(colors, CB_SETITEMDATA, (WPARAM)at, k_colors[i].color);
            if (k_colors[i].color == cf->rgbColors) {
                SendMessageW(colors, CB_SETCURSEL, (WPARAM)at, 0);
            }
        }
    } else {
        const int ids[] = {grp1, chx1, chx2, stc4, cmb4};
        for (int i = 0; i < 5; ++i) {
            take_away(h, ids[i]);
        }
    }
    fill_faces(h, flags);
    fill_styles(h);
    fill_sizes(h, cf);
    if ((flags & CF_INITTOLOGFONTSTRUCT) && cf->lpLogFont != NULL) {
        choose(h, cf, cf->lpLogFont);
    } else {
        /* No font to start from: no face, Regular, 10 points, and the
         * program's LOGFONTW is told so at once. */
        list_select(h, cmb2, 0);
        WCHAR text[12];
        int_text(text, DEFAULT_POINTS);
        list_select(h, cmb3, list_find(h, cmb3, text));
        if (cf->lpLogFont != NULL) {
            get_logfont(h, cf, cf->lpLogFont, NULL, NULL);
            cf->Flags = flags;
        }
    }
    if (flags & CF_NOFACESEL) {
        clear(h, cmb1);
        SendDlgItemMessageW(h, cmb5, CB_RESETCONTENT, 0, 0);
    }
    if (flags & CF_NOSTYLESEL) {
        clear(h, cmb2);
    }
    if (flags & CF_NOSIZESEL) {
        clear(h, cmb3);
    }
}

/* OK: the size checked, then the program's structs filled. */
static void accept(HWND h, CHOOSEFONTW *cf) {
    WCHAR text[16];
    text[0] = 0;
    GetDlgItemTextW(h, cmb3, text, 16);
    int points = 0;
    const int number = text_points(text, &points);
    if (text[0] != 0 && (cf->Flags & CF_LIMITSIZE) && (!number || points < cf->nSizeMin || points > cf->nSizeMax)) {
        WCHAR message[80];
        WCHAR low[12];
        WCHAR high[12];
        int_text(low, cf->nSizeMin);
        int_text(high, cf->nSizeMax);
        int n = append(message, 0, L"Size must be between ");
        n = append(message, n, low);
        n = append(message, n, L" and ");
        n = append(message, n, high);
        append(message, n, L" points.");
        MessageBoxW(h, message, L"Font", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (text[0] != 0 && !number) {
        /* Not measured: what Windows XP says without CF_LIMITSIZE. */
        MessageBoxW(h, L"Size must be a number.", L"Font", MB_OK | MB_ICONINFORMATION);
        return;
    }
    LOGFONTW lf;
    WORD type = 0;
    get_logfont(h, cf, &lf, &points, &type);
    if (cf->lpLogFont != NULL) {
        *cf->lpLogFont = lf;
    }
    cf->iPointSize = points * 10;
    cf->nFontType = type;
    if (cf->Flags & CF_EFFECTS) {
        const int c = (int)SendDlgItemMessageW(h, cmb4, CB_GETCURSEL, 0, 0);
        if (c >= 0) {
            cf->rgbColors = (COLORREF)SendDlgItemMessageW(h, cmb4, CB_GETITEMDATA, (WPARAM)c, 0);
        }
    }
    if ((cf->Flags & CF_USESTYLE) && cf->lpszStyle != NULL) {
        GetDlgItemTextW(h, cmb2, cf->lpszStyle, LF_FACESIZE);
    }
    EndDialog(h, TRUE);
}

static INT_PTR CALLBACK font_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_MEASUREITEM) {
        /* Asked while the lists are made, before WM_INITDIALOG. */
        measure_item(h, (MEASUREITEMSTRUCT *)l);
        return TRUE;
    }
    if (msg == WM_INITDIALOG) {
        CHOOSEFONTW *cf = (CHOOSEFONTW *)l;
        init_dialog(h, cf);
        if (cf->Flags & CF_ENABLEHOOK) {
            return (INT_PTR)cf->lpfnHook(h, msg, w, (LPARAM)cf);
        }
        return TRUE;
    }
    CHOOSEFONTW *cf = data_of(h);
    if (cf == NULL) {
        return FALSE;
    }
    if (cf->Flags & CF_ENABLEHOOK) {
        const UINT_PTR r = cf->lpfnHook(h, msg, w, l);
        if (r != 0) {
            return (INT_PTR)r;
        }
    }
    switch (msg) {
    case WM_CHOOSEFONT_GETLOGFONT:
        get_logfont(h, cf, (LOGFONTW *)l, NULL, NULL);
        return TRUE;
    case WM_DESTROY:
        RemovePropW(h, k_property);
        return FALSE;
    case WM_DRAWITEM:
        draw_item(h, (const DRAWITEMSTRUCT *)l);
        return TRUE;
    case WM_PAINT:
        paint_sample(h, cf);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDOK:
            accept(h, cf);
            return TRUE;
        case IDCANCEL:
            EndDialog(h, FALSE);
            return TRUE;
        case cmb1:
            if (HIWORD(w) == CBN_SELCHANGE) {
                /* A face picked keeps the style and size chosen. */
                fill_scripts(h);
            }
            sample_changed(h);
            return TRUE;
        case cmb2:
        case cmb3:
        case cmb4:
        case cmb5:
        case chx1:
        case chx2:
            sample_changed(h);
            return FALSE;
        default:
            return FALSE;
        }
    default:
        return FALSE;
    }
}

/* The template: the program's by handle or by name, or comdlg32's own. */
static const DLGTEMPLATE *template_of(const CHOOSEFONTW *cf) {
    HINSTANCE module = cd_instance;
    LPCWSTR name = MAKEINTRESOURCEW(FORMATDLGORD31);
    if (cf->Flags & CF_ENABLETEMPLATEHANDLE) {
        return (const DLGTEMPLATE *)cf->hInstance;
    }
    if (cf->Flags & CF_ENABLETEMPLATE) {
        module = cf->hInstance;
        name = cf->lpTemplateName;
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
 * hook, the template. */
BOOL WINAPI ChooseFontW(LPCHOOSEFONTW lpcf) {
    if (lpcf == NULL || lpcf->lStructSize != sizeof(CHOOSEFONTW)) {
        cd_set_error(CDERR_STRUCTSIZE);
        return FALSE;
    }
    if ((lpcf->Flags & CF_ENABLEHOOK) != 0 && lpcf->lpfnHook == NULL) {
        cd_set_error(CDERR_NOHOOK);
        return FALSE;
    }
    const DLGTEMPLATE *t = template_of(lpcf);
    if (t == NULL) {
        return FALSE;
    }
    cd_set_error(0);
    const INT_PTR r = DialogBoxIndirectParamW(cd_instance, t, lpcf->hwndOwner, font_proc, (LPARAM)lpcf);
    if (r == -1) {
        cd_set_error(CDERR_DIALOGFAILURE);
        return FALSE;
    }
    return r != 0;
}
