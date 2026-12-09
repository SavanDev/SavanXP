/*
 * commctrl.exe -- The WP8b fixture of the common controls
 * (WIN32_WORDPAD_ROADMAP.md, WP8): image lists, msctls_toolbar32 and
 * tooltips_class32 from comctl32.dll, Microsoft's on Windows XP (the
 * system's own, version 5 without a manifest) and SSW's here, asked what
 * MFC's CToolBar, CToolTipCtrl and CImageList and WordPad ask of them.
 *
 * It writes what each call answers and the controls' pixels, row by row.
 * The parent writes what the controls send it.
 */
#include <windows.h>
#include <commctrl.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

DECLSPEC_IMPORT BOOL WINAPI InitCommonControlsEx(const INITCOMMONCONTROLSEX *icc);

#define CLIENT_WIDTH 420
#define CLIENT_HEIGHT 320

static HINSTANCE g_instance;
static HWND g_main;
static int g_log;
/* Liberation Sans, whose widths are Windows XP's here: every toolbar and
 * tooltip gets it, so their sizes and pixels do not hang on the system's
 * dialog font. */
static HFONT g_font;

/* The fixture links no C runtime; provide the compiler's memory helpers. */
void *memcpy(void *to, const void *from, unsigned int n) {
    unsigned char *t = to;
    const unsigned char *f = from;
    for (unsigned int i = 0; i < n; ++i) {
        t[i] = f[i];
    }
    return to;
}

void *memset(void *buffer, int value, unsigned int n) {
    volatile unsigned char *bytes = buffer;
    for (unsigned int i = 0; i < n; ++i) {
        bytes[i] = (unsigned char)value;
    }
    return buffer;
}

static void pump(void) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

static void say_answer(const char *what, long value) {
    line("  ");
    say(what);
    say(" -> ");
    say_int(value);
}

/* ---- Pixels -------------------------------------------------------------------------------- */

/* A rectangle of a DC, row by row: each run of one colour. */
static void show_at(HDC dc, int x0, int y0, int width, int height, const char *label) {
    line("  pixels ");
    say(label);
    say(" ");
    say_int(width);
    say("x");
    say_int(height);
    for (int y = 0; y < height; ++y) {
        line("    ");
        say_int(y);
        say(":");
        int x = 0;
        while (x < width) {
            const COLORREF c = GetPixel(dc, x0 + x, y0 + y);
            int n = 1;
            while (x + n < width && GetPixel(dc, x0 + x + n, y0 + y) == c) {
                ++n;
            }
            say(" ");
            say_hex(c & 0xffffffu);
            say("*");
            say_int(n);
            x += n;
        }
    }
}

static void show_pixels(HDC dc, int width, int height, const char *label) {
    show_at(dc, 0, 0, width, height, label);
}

/* A 16x16 picture: a border of `edge`, a cross of `cross` and the rest
 * `fill`, so a mask has something to cut. */
static HBITMAP make_picture(COLORREF edge, COLORREF cross, COLORREF fill) {
    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);
    HBITMAP bm = CreateCompatibleBitmap(screen, 16, 16);
    HGDIOBJ old = SelectObject(dc, bm);
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            COLORREF c = fill;
            if (x == 0 || y == 0 || x == 15 || y == 15) {
                c = edge;
            } else if (x == y || x == 15 - y) {
                c = cross;
            }
            SetPixel(dc, x, y, c);
        }
    }
    SelectObject(dc, old);
    DeleteDC(dc);
    ReleaseDC(NULL, screen);
    return bm;
}

/* ---- Image lists --------------------------------------------------------------------------- */

static void imagelist(void) {
    line("imagelist");
    HIMAGELIST list = ImageList_Create(16, 16, ILC_COLOR | ILC_MASK, 2, 2);
    line("  ImageList_Create ");
    say(list != NULL ? "yes" : "no");
    say_answer("count", ImageList_GetImageCount(list));
    say_answer("bk color", (long)ImageList_GetBkColor(list));
    int cx = -7;
    int cy = -7;
    say_answer("GetIconSize", ImageList_GetIconSize(list, &cx, &cy));
    line("    size ");
    say_int(cx);
    say(",");
    say_int(cy);

    /* A strip of two pictures, added whole. */
    HDC screen = GetDC(NULL);
    HDC strip_dc = CreateCompatibleDC(screen);
    HBITMAP strip = CreateCompatibleBitmap(screen, 32, 16);
    HGDIOBJ old = SelectObject(strip_dc, strip);
    HDC one_dc = CreateCompatibleDC(screen);
    HBITMAP one = make_picture(0x0000ff, 0x00ff00, 0xffffff);
    HGDIOBJ old_one = SelectObject(one_dc, one);
    BitBlt(strip_dc, 0, 0, 16, 16, one_dc, 0, 0, SRCCOPY);
    SelectObject(one_dc, old_one);
    DeleteObject(one);
    one = make_picture(0xff0000, 0x0000ff, 0x808080);
    old_one = SelectObject(one_dc, one);
    BitBlt(strip_dc, 16, 0, 16, 16, one_dc, 0, 0, SRCCOPY);
    SelectObject(one_dc, old_one);
    DeleteObject(one);
    DeleteDC(one_dc);
    SelectObject(strip_dc, old);
    DeleteDC(strip_dc);
    ReleaseDC(NULL, screen);

    say_answer("ImageList_Add strip", ImageList_Add(list, strip, NULL));
    say_answer("count", ImageList_GetImageCount(list));
    say_answer("ImageList_Add again", ImageList_Add(list, strip, NULL));
    say_answer("count", ImageList_GetImageCount(list));

    HDC draw_dc = GetDC(g_main);
    RECT back = {0, 0, 40, 40};
    HBRUSH white = CreateSolidBrush(0xffffff);
    FillRect(draw_dc, &back, white);
    DeleteObject(white);
    say_answer("Draw 0 normal", ImageList_Draw(list, 0, draw_dc, 0, 0, ILD_NORMAL));
    say_answer("Draw 1 normal", ImageList_Draw(list, 1, draw_dc, 18, 0, ILD_NORMAL));
    show_pixels(draw_dc, 36, 18, "normal");

    RECT back2 = {0, 20, 40, 60};
    HBRUSH black = CreateSolidBrush(0x000000);
    FillRect(draw_dc, &back2, black);
    DeleteObject(black);
    say_answer("Draw 0 transparent", ImageList_Draw(list, 0, draw_dc, 0, 20, ILD_TRANSPARENT));
    say_answer("Draw 1 transparent", ImageList_Draw(list, 1, draw_dc, 18, 20, ILD_TRANSPARENT));
    show_pixels(draw_dc, 36, 38, "transparent");

    say_answer("SetBkColor", (long)ImageList_SetBkColor(list, 0x00ffff));
    say_answer("bk color", (long)ImageList_GetBkColor(list));

    IMAGEINFO info = {0};
    say_answer("GetImageInfo 1", ImageList_GetImageInfo(list, 1, &info));
    line("    rect ");
    say_int(info.rcImage.left);
    say(",");
    say_int(info.rcImage.top);
    say(",");
    say_int(info.rcImage.right);
    say(",");
    say_int(info.rcImage.bottom);
    line("    image ");
    say(info.hbmImage != NULL ? "yes" : "no");
    say(" mask ");
    say(info.hbmMask != NULL ? "yes" : "no");

    say_answer("SetIconSize 8,8", ImageList_SetIconSize(list, 8, 8));
    say_answer("GetIconSize", ImageList_GetIconSize(list, &cx, &cy));
    line("    size ");
    say_int(cx);
    say(",");
    say_int(cy);
    say_answer("SetIconSize 16,16", ImageList_SetIconSize(list, 16, 16));

    HIMAGELIST copy = ImageList_Duplicate(list);
    line("  ImageList_Duplicate ");
    say(copy != NULL ? "yes" : "no");
    say_answer("count", ImageList_GetImageCount(copy));
    say_answer("Remove 0", ImageList_Remove(list, 0));
    say_answer("count", ImageList_GetImageCount(list));
    say_answer("copy's count", ImageList_GetImageCount(copy));
    say_answer("Remove all", ImageList_Remove(list, -1));
    say_answer("count", ImageList_GetImageCount(list));
    say_answer("ImageList_Destroy", ImageList_Destroy(list));
    say_answer("copy destroy", ImageList_Destroy(copy));
    ReleaseDC(g_main, draw_dc);
}


/* ---- Toolbar ------------------------------------------------------------------------------- */

static HWND g_bar;
static HWND g_tip;

static LRESULT bar(UINT msg, WPARAM w, LPARAM l) {
    return SendMessageW(g_bar, msg, w, l);
}

static void say_button(int index) {
    TBBUTTON b;
    unsigned char *p = (unsigned char *)&b;
    for (unsigned i = 0; i < sizeof b; ++i) {
        p[i] = 0x5a;
    }
    const LRESULT ok = bar(TB_GETBUTTON, (WPARAM)index, (LPARAM)&b);
    line("  TB_GETBUTTON ");
    say_int(index);
    say(" -> ");
    say_int((long)ok);
    say(" bitmap ");
    say_int(b.iBitmap);
    say(" command ");
    say_int(b.idCommand);
    say(" state ");
    say_hex(b.fsState);
    say(" style ");
    say_hex(b.fsStyle);
    say(" data ");
    say_hex((unsigned long)b.dwData);
    say(" string ");
    say_int((long)b.iString);
    RECT r = {0};
    const LRESULT rk = bar(TB_GETITEMRECT, (WPARAM)index, (LPARAM)&r);
    line("    TB_GETITEMRECT -> ");
    say_int((long)rk);
    say(" ");
    say_int(r.left);
    say(",");
    say_int(r.top);
    say(",");
    say_int(r.right);
    say(",");
    say_int(r.bottom);
}

static void toolbar(void) {
    line("toolbar");
    g_bar = CreateWindowExW(0, TOOLBARCLASSNAMEW, W(""), WS_CHILD | WS_VISIBLE | TBSTYLE_TOOLTIPS | CCS_NODIVIDER |
                                CCS_NORESIZE, 0, 0, 300, 40, g_main, (HMENU)300, g_instance, NULL);
    line("  made ");
    say(g_bar != NULL ? "yes" : "no");
    bar(WM_SETFONT, (WPARAM)g_font, FALSE);
    pump();
    say_answer("TB_BUTTONSTRUCTSIZE", bar(TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0));
    say_answer("TB_SETBITMAPSIZE", bar(TB_SETBITMAPSIZE, 0, MAKELONG(16, 15)));
    say_answer("TB_ADDBITMAP", bar(TB_ADDBITMAP, 3, (LPARAM)&(TBADDBITMAP){g_instance, 1}));
    say_answer("TB_BUTTONCOUNT empty", bar(TB_BUTTONCOUNT, 0, 0));

    /* Texts whose glyphs SSW draws in Liberation Sans pixel for pixel as
     * Windows XP does (docs/userland/WIN32.md, "Text": a round capital
     * such as O is not yet), two of them sharing an initial for
     * TB_MAPACCELERATORW. */
    WCHAR names[64];
    const WCHAR *source = W("New\0Save\0Spin\0Swap\0\0");
    int n = 0;
    while (source[n] != 0 || source[n + 1] != 0) {
        names[n] = source[n];
        ++n;
    }
    names[n] = names[n + 1] = 0;
    say_answer("TB_ADDSTRINGW", bar(TB_ADDSTRINGW, 0, (LPARAM)names));

    TBBUTTON buttons[5];
    unsigned char *p = (unsigned char *)buttons;
    for (unsigned i = 0; i < sizeof buttons; ++i) {
        p[i] = 0;
    }
    buttons[0].iBitmap = 0;
    buttons[0].idCommand = 101;
    buttons[0].fsState = TBSTATE_ENABLED;
    buttons[0].fsStyle = TBSTYLE_BUTTON;
    buttons[0].iString = 0;
    buttons[1].iBitmap = 1;
    buttons[1].idCommand = 102;
    buttons[1].fsState = TBSTATE_ENABLED | TBSTATE_CHECKED;
    buttons[1].fsStyle = TBSTYLE_CHECK;
    buttons[1].iString = 1;
    buttons[2].iBitmap = 2;
    buttons[2].idCommand = 103;
    buttons[2].fsState = 0;
    buttons[2].fsStyle = TBSTYLE_BUTTON;
    buttons[2].iString = 2;
    buttons[3].fsStyle = TBSTYLE_SEP;
    buttons[4].iBitmap = 0;
    buttons[4].idCommand = 104;
    buttons[4].fsState = TBSTATE_ENABLED;
    buttons[4].fsStyle = TBSTYLE_DROPDOWN;
    buttons[4].iString = 3;
    say_answer("TB_ADDBUTTONSW", bar(TB_ADDBUTTONSW, 5, (LPARAM)buttons));
    say_answer("TB_BUTTONCOUNT", bar(TB_BUTTONCOUNT, 0, 0));
    for (int i = 0; i < 5; ++i) {
        say_button(i);
    }
    say_answer("TB_COMMANDTOINDEX 102", bar(TB_COMMANDTOINDEX, 102, 0));
    say_answer("TB_COMMANDTOINDEX 999", bar(TB_COMMANDTOINDEX, 999, 0));
    RECT r = {-7, -7, -7, -7};
    say_answer("TB_GETRECT 103", bar(TB_GETRECT, 103, (LPARAM)&r));
    line("    ");
    say_int(r.left);
    say(",");
    say_int(r.top);
    say(",");
    say_int(r.right);
    say(",");
    say_int(r.bottom);
    {
        const LRESULT size = bar(TB_GETBUTTONSIZE, 0, 0);
        line("  TB_GETBUTTONSIZE -> ");
        say_int(LOWORD(size));
        say(",");
        say_int(HIWORD(size));
    }
    say_answer("TB_GETROWS", bar(TB_GETROWS, 0, 0));
    {
        SIZE sz = {-7, -7};
        line("  TB_GETMAXSIZE -> ");
        say_int((long)bar(TB_GETMAXSIZE, 0, (LPARAM)&sz));
        say(" ");
        say_int(sz.cx);
        say(",");
        say_int(sz.cy);
    }

    line("  states");
    say_answer("TB_ISBUTTONENABLED 101", bar(TB_ISBUTTONENABLED, 101, 0));
    say_answer("TB_ISBUTTONCHECKED 102", bar(TB_ISBUTTONCHECKED, 102, 0));
    say_answer("TB_ISBUTTONENABLED 103", bar(TB_ISBUTTONENABLED, 103, 0));
    say_answer("TB_ENABLEBUTTON 103", bar(TB_ENABLEBUTTON, 103, 1));
    say_answer("TB_ISBUTTONENABLED 103", bar(TB_ISBUTTONENABLED, 103, 0));
    say_answer("TB_CHECKBUTTON 101", bar(TB_CHECKBUTTON, 101, 1));
    say_answer("TB_ISBUTTONCHECKED 101", bar(TB_ISBUTTONCHECKED, 101, 0));
    say_answer("TB_GETSTATE 101", bar(TB_GETSTATE, 101, 0));
    say_answer("TB_SETSTATE 101", bar(TB_SETSTATE, 101, MAKELONG(TBSTATE_ENABLED | TBSTATE_PRESSED, 0)));
    say_answer("TB_GETSTATE 101", bar(TB_GETSTATE, 101, 0));
    say_answer("TB_PRESSBUTTON 102", bar(TB_PRESSBUTTON, 102, 0));
    say_answer("TB_ISBUTTONPRESSED 102", bar(TB_ISBUTTONPRESSED, 102, 0));
    say_answer("TB_HIDEBUTTON 103", bar(TB_HIDEBUTTON, 103, 1));
    say_answer("TB_ISBUTTONHIDDEN 103", bar(TB_ISBUTTONHIDDEN, 103, 0));
    say_answer("TB_INDETERMINATE 104", bar(TB_INDETERMINATE, 104, 1));
    say_answer("TB_ISBUTTONINDETERMINATE 104", bar(TB_ISBUTTONINDETERMINATE, 104, 0));
    say_answer("TB_SETSTATE 103", bar(TB_SETSTATE, 103, MAKELONG(TBSTATE_ENABLED, 0)));

    line("  text");
    {
        WCHAR text[64] = {0};
        const LRESULT got = bar(TB_GETBUTTONTEXTW, 102, (LPARAM)text);
        line("  TB_GETBUTTONTEXTW 102 -> ");
        say_int((long)got);
        say(" ");
        say_w(text);
    }

    line("  insert and delete");
    {
        TBBUTTON extra;
        unsigned char *q = (unsigned char *)&extra;
        for (unsigned i = 0; i < sizeof extra; ++i) {
            q[i] = 0;
        }
        extra.iBitmap = 1;
        extra.idCommand = 105;
        extra.fsState = TBSTATE_ENABLED;
        extra.fsStyle = TBSTYLE_BUTTON;
        extra.iString = 1;
        say_answer("TB_INSERTBUTTONW 1", bar(TB_INSERTBUTTONW, 1, (LPARAM)&extra));
        say_answer("TB_BUTTONCOUNT", bar(TB_BUTTONCOUNT, 0, 0));
        say_answer("TB_COMMANDTOINDEX 105", bar(TB_COMMANDTOINDEX, 105, 0));
        say_answer("TB_DELETEBUTTON 1", bar(TB_DELETEBUTTON, 1, 0));
        say_answer("TB_BUTTONCOUNT", bar(TB_BUTTONCOUNT, 0, 0));
        say_answer("TB_COMMANDTOINDEX 105", bar(TB_COMMANDTOINDEX, 105, 0));
    }

    line("  a separator 30 wide, as MFC makes room for a combo box");
    {
        TBBUTTON wide;
        unsigned char *q = (unsigned char *)&wide;
        for (unsigned i = 0; i < sizeof wide; ++i) {
            q[i] = 0;
        }
        wide.iBitmap = 30;
        wide.idCommand = 106;
        wide.fsStyle = TBSTYLE_SEP;
        say_answer("TB_INSERTBUTTONA 1", bar(TB_INSERTBUTTONA, 1, (LPARAM)&wide));
        say_button(1);
        RECT r = {0};
        bar(TB_GETITEMRECT, 1, (LPARAM)&r);
        line("  rect ");
        say_int(r.left);
        say(",");
        say_int(r.right);
        say_answer("TB_DELETEBUTTON 1", bar(TB_DELETEBUTTON, 1, 0));
        say_answer("TB_ADDBUTTONSA 1", bar(TB_ADDBUTTONSA, 1, (LPARAM)&wide));
        const int last = (int)bar(TB_BUTTONCOUNT, 0, 0) - 1;
        say_button(last);
        say_answer("TB_DELETEBUTTON last", bar(TB_DELETEBUTTON, (WPARAM)last, 0));
    }

    line("  hide");
    {
        RECT before = {0};
        bar(TB_GETITEMRECT, 1, (LPARAM)&before);
        say_answer("TB_HIDEBUTTON 102", bar(TB_HIDEBUTTON, 102, 1));
        say_answer("TB_AUTOSIZE", bar(TB_AUTOSIZE, 0, 0));
        RECT after = {0};
        bar(TB_GETITEMRECT, 1, (LPARAM)&after);
        line("  rect before ");
        say_int(before.left);
        say(",");
        say_int(before.right);
        say(" after ");
        say_int(after.left);
        say(",");
        say_int(after.right);
        say_answer("TB_HIDEBUTTON 102 off", bar(TB_HIDEBUTTON, 102, 0));
        bar(TB_AUTOSIZE, 0, 0);
    }

    line("  bitmaps");
    say_answer("TB_CHANGEBITMAP 101", bar(TB_CHANGEBITMAP, 101, 2));
    say_answer("TB_GETBITMAP 101", bar(TB_GETBITMAP, 101, 0));
    say_answer("TB_CHANGEBITMAP 101", bar(TB_CHANGEBITMAP, 101, 0));
    int mapped = -7;
    say_answer("TB_MAPACCELERATORW S", bar(TB_MAPACCELERATORW, 'S', (LPARAM)&mapped));
    line("    index ");
    say_int(mapped);

    line("  clicks");
    bar(TB_GETITEMRECT, 0, (LPARAM)&r);
    const LPARAM at0 = MAKELPARAM((r.left + r.right) / 2, (r.top + r.bottom) / 2);
    PostMessageW(g_bar, WM_LBUTTONDOWN, MK_LBUTTON, at0);
    PostMessageW(g_bar, WM_LBUTTONUP, 0, at0);
    pump();
    bar(TB_GETITEMRECT, 4, (LPARAM)&r);
    const LPARAM at4 = MAKELPARAM((r.left + r.right) / 2, (r.top + r.bottom) / 2);
    PostMessageW(g_bar, WM_LBUTTONDOWN, MK_LBUTTON, at4);
    PostMessageW(g_bar, WM_LBUTTONUP, 0, at4);
    pump();

    /* The whole bar, texts and drop-down included: a plain button, a checked
     * one, a disabled one and the drop-down. */
    line("  pixels");
    bar(TB_SETSTATE, 101, MAKELONG(TBSTATE_ENABLED, 0));
    bar(TB_SETSTATE, 102, MAKELONG(TBSTATE_ENABLED | TBSTATE_CHECKED, 0));
    bar(TB_SETSTATE, 103, MAKELONG(0, 0));
    bar(TB_SETSTATE, 104, MAKELONG(TBSTATE_ENABLED, 0));
    InvalidateRect(g_bar, NULL, TRUE);
    UpdateWindow(g_bar);
    pump();
    SendMessageW(g_bar, WM_PAINT, 0, 0);
    HDC dc = GetDC(g_bar);
    show_pixels(dc, 184, 38, "toolbar");
    ReleaseDC(g_bar, dc);

    say_answer("TB_AUTOSIZE", bar(TB_AUTOSIZE, 0, 0));
    RECT w;
    GetWindowRect(g_bar, &w);
    line("  window ");
    say_int(w.left);
    say(",");
    say_int(w.top);
    say(",");
    say_int(w.right);
    say(",");
    say_int(w.bottom);
    DestroyWindow(g_bar);
    pump();
}

/* A toolbar whose pictures come from an image list, as MFC's CToolBar with
 * a set image list asks for them. */
static void toolbar_imagelist(void) {
    line("toolbar from an image list");
    HIMAGELIST list = ImageList_Create(16, 15, ILC_COLOR, 2, 1);
    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);
    HBITMAP pictures = CreateCompatibleBitmap(screen, 16, 15);
    HGDIOBJ old = SelectObject(dc, pictures);
    for (int y = 0; y < 15; ++y) {
        for (int x = 0; x < 16; ++x) {
            SetPixel(dc, x, y, (x < 8) == (y < 8) ? 0x0000ff : 0xffff00);
        }
    }
    SelectObject(dc, old);
    DeleteDC(dc);
    ReleaseDC(NULL, screen);
    say_answer("ImageList_Add", ImageList_Add(list, pictures, NULL));
    DeleteObject(pictures);

    g_bar = CreateWindowExW(0, TOOLBARCLASSNAMEW, W(""), WS_CHILD | WS_VISIBLE | CCS_NODIVIDER | CCS_NORESIZE,
                            0, 50, 300, 40, g_main, (HMENU)301, g_instance, NULL);
    bar(WM_SETFONT, (WPARAM)g_font, FALSE);
    pump();
    say_answer("TB_SETBITMAPSIZE", bar(TB_SETBITMAPSIZE, 0, MAKELONG(16, 15)));
    say_answer("TB_SETIMAGELIST", bar(TB_SETIMAGELIST, 0, (LPARAM)list));
    say_answer("TB_GETIMAGELIST", bar(TB_GETIMAGELIST, 0, 0) == (LRESULT)list);
    TBBUTTON b;
    unsigned char *q = (unsigned char *)&b;
    for (unsigned i = 0; i < sizeof b; ++i) {
        q[i] = 0;
    }
    b.iBitmap = 0;
    b.idCommand = 201;
    b.fsState = TBSTATE_ENABLED;
    b.fsStyle = TBSTYLE_BUTTON;
    say_answer("TB_ADDBUTTONSW", bar(TB_ADDBUTTONSW, 1, (LPARAM)&b));
    say_answer("TB_AUTOSIZE", bar(TB_AUTOSIZE, 0, 0));
    say_button(0);
    InvalidateRect(g_bar, NULL, TRUE);
    UpdateWindow(g_bar);
    pump();
    HDC show = GetDC(g_bar);
    show_pixels(show, 23, 26, "image list button");
    ReleaseDC(g_bar, show);
    DestroyWindow(g_bar);
    pump();
    ImageList_Destroy(list);
}

/* ---- Tooltip ------------------------------------------------------------------------------- */

static LRESULT tip(UINT msg, WPARAM w, LPARAM l) {
    return SendMessageW(g_tip, msg, w, l);
}

static void fill_toolinfo(TOOLINFOW *t, HWND window, UINT_PTR id, const RECT *r, const WCHAR *text) {
    unsigned char *p = (unsigned char *)t;
    for (unsigned i = 0; i < sizeof *t; ++i) {
        p[i] = 0;
    }
    /* Classic comctl32 expects the v2 size, before lpReserved. */
    t->cbSize = sizeof *t - sizeof t->lpReserved;
    t->uFlags = TTF_TRACK | TTF_ABSOLUTE;
    t->hwnd = window;
    t->uId = id;
    if (r != 0) {
        t->rect = *r;
    }
    t->lpszText = (LPWSTR)text;
}

static void tooltip(void) {
    line("tooltip");
    g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, W(""), WS_POPUP | TTS_ALWAYSTIP, 0, 0, 0, 0, g_main,
                            NULL, g_instance, NULL);
    line("  made ");
    say(g_tip != NULL ? "yes" : "no");
    tip(WM_SETFONT, (WPARAM)g_font, FALSE);
    pump();
    say_answer("count", tip(TTM_GETTOOLCOUNT, 0, 0));
    TOOLINFOW t;
    RECT area = {10, 10, 120, 30};
    fill_toolinfo(&t, g_main, 1, &area, W("first tip"));
    say_answer("ADDTOOL rect", tip(TTM_ADDTOOLW, 0, (LPARAM)&t));
    RECT area2 = {10, 40, 120, 60};
    fill_toolinfo(&t, g_main, 2, &area2, (LPWSTR)-1);
    say_answer("ADDTOOL callback", tip(TTM_ADDTOOLW, 0, (LPARAM)&t));
    say_answer("count", tip(TTM_GETTOOLCOUNT, 0, 0));

    TOOLINFOW got;
    WCHAR text[256] = {0};
    fill_toolinfo(&got, g_main, 1, 0, text);
    say_answer("GETTOOLINFO 1", tip(TTM_GETTOOLINFOW, 0, (LPARAM)&got));
    line("    rect ");
    say_int(got.rect.left);
    say(",");
    say_int(got.rect.top);
    say(",");
    say_int(got.rect.right);
    say(",");
    say_int(got.rect.bottom);
    say(" text ");
    say_w(got.lpszText);
    fill_toolinfo(&got, g_main, 1, 0, text);
    say_answer("ENUMTOOLSW 0", tip(TTM_ENUMTOOLSW, 0, (LPARAM)&got));
    line("    id ");
    say_int((long)got.uId);

    text[0] = 0;
    fill_toolinfo(&got, g_main, 1, 0, text);
    say_answer("GETTEXTW", tip(TTM_GETTEXTW, sizeof text / sizeof text[0], (LPARAM)&got));
    line("    ");
    say_w(text);

    say_answer("SETMAXTIPWIDTH", tip(TTM_SETMAXTIPWIDTH, 0, 80));
    say_answer("GETMAXTIPWIDTH", tip(TTM_GETMAXTIPWIDTH, 0, 0));
    say_answer("SETTIPBKCOLOR", tip(TTM_SETTIPBKCOLOR, 0x00ffff, 0));
    say_answer("GETTIPBKCOLOR", tip(TTM_GETTIPBKCOLOR, 0, 0));
    say_answer("SETTIPTEXTCOLOR", tip(TTM_SETTIPTEXTCOLOR, 0x0000ff, 0));
    say_answer("GETTIPTEXTCOLOR", tip(TTM_GETTIPTEXTCOLOR, 0, 0));
    say_answer("GETDELAYTIME initial", tip(TTM_GETDELAYTIME, TTDT_INITIAL, 0));
    say_answer("SETDELAYTIME initial", tip(TTM_SETDELAYTIME, TTDT_INITIAL, 600));

    TTHITTESTINFOW hit;
    unsigned char *p = (unsigned char *)&hit;
    for (unsigned i = 0; i < sizeof hit; ++i) {
        p[i] = 0;
    }
    hit.hwnd = g_main;
    hit.pt = (POINT){15, 15};
    fill_toolinfo(&hit.ti, g_main, 0, 0, text);
    say_answer("HITTEST", tip(TTM_HITTESTW, 0, (LPARAM)&hit));
    line("    id ");
    say_int((long)hit.ti.uId);

    RECT check = {0, 0, 50, 20};
    say_answer("ADJUSTRECT in", tip(TTM_ADJUSTRECT, 1, (LPARAM)&check));
    line("    ");
    say_int(check.left);
    say(",");
    say_int(check.top);
    say(",");
    say_int(check.right);
    say(",");
    say_int(check.bottom);

    fill_toolinfo(&t, g_main, 1, &area, W("first tip"));
    say_answer("TRACKPOSITION", tip(TTM_TRACKPOSITION, 0, MAKELPARAM(200, 100)));
    say_answer("TRACKACTIVATE", tip(TTM_TRACKACTIVATE, 1, (LPARAM)&t));
    pump();
    RECT tw;
    GetWindowRect(g_tip, &tw);
    line("  tip window ");
    say_int(tw.left);
    say(",");
    say_int(tw.top);
    say(",");
    say_int(tw.right);
    say(",");
    say_int(tw.bottom);
    HDC dc = GetDC(g_tip);
    show_pixels(dc, tw.right - tw.left, tw.bottom - tw.top, "tip");
    ReleaseDC(g_tip, dc);

    tip(TTM_TRACKACTIVATE, 0, (LPARAM)&t);
    fill_toolinfo(&t, g_main, 2, &area2, (LPWSTR)-1);
    say_answer("TRACKPOSITION", tip(TTM_TRACKPOSITION, 0, MAKELPARAM(200, 140)));
    say_answer("TRACKACTIVATE callback", tip(TTM_TRACKACTIVATE, 1, (LPARAM)&t));
    pump();
    GetWindowRect(g_tip, &tw);
    line("  tip window ");
    say_int(tw.left);
    say(",");
    say_int(tw.top);
    say(",");
    say_int(tw.right);
    say(",");
    say_int(tw.bottom);
    dc = GetDC(g_tip);
    show_pixels(dc, tw.right - tw.left, tw.bottom - tw.top, "tip callback");
    ReleaseDC(g_tip, dc);

    say_answer("POP", tip(TTM_POP, 0, 0));
    say_answer("DELTOOL 2", tip(TTM_DELTOOLW, 0, (LPARAM)&t));
    say_answer("count", tip(TTM_GETTOOLCOUNT, 0, 0));
    DestroyWindow(g_tip);
    pump();
}

/* ---- What MFC and WordPad ask besides ------------------------------------------------------ */

static void say_window(HWND h) {
    RECT r;
    GetWindowRect(h, &r);
    line("  window size ");
    say_int(r.right - r.left);
    say("x");
    say_int(r.bottom - r.top);
}

/* ImageList_AddMasked with a picture that is not symmetric, so a mask
 * upside down shows, drawn plain (what the image keeps where the mask is)
 * and transparent over white. */
static void imagelist_masked(void) {
    line("masked image list");
    HIMAGELIST list = ImageList_Create(16, 16, ILC_COLOR | ILC_MASK, 1, 1);
    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);
    HBITMAP picture = CreateCompatibleBitmap(screen, 16, 16);
    HGDIOBJ old = SelectObject(dc, picture);
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            COLORREF c = 0xff00ff;
            if (x < 6 && y < 4) {
                c = 0x0000ff;
            } else if (x >= 12 && x < 14 && y >= 6) {
                c = 0x00ff00;
            }
            SetPixel(dc, x, y, c);
        }
    }
    SelectObject(dc, old);
    DeleteDC(dc);
    ReleaseDC(NULL, screen);
    say_answer("ImageList_AddMasked", ImageList_AddMasked(list, picture, 0xff00ff));
    DeleteObject(picture);
    HDC draw = GetDC(g_main);
    RECT back = {0, 0, 40, 20};
    HBRUSH white = CreateSolidBrush(0xffffff);
    FillRect(draw, &back, white);
    DeleteObject(white);
    say_answer("Draw normal", ImageList_Draw(list, 0, draw, 0, 0, ILD_NORMAL));
    say_answer("Draw transparent", ImageList_Draw(list, 0, draw, 18, 0, ILD_TRANSPARENT));
    show_pixels(draw, 34, 16, "masked");
    ReleaseDC(g_main, draw);
    ImageList_Destroy(list);
}

/* MFC's CToolBar hands TB_ADDBITMAP the strip itself (hInst NULL, nID the
 * HBITMAP) and swaps it with TB_REPLACEBITMAP; a pointer moving over a
 * toolbar with tooltips is relayed to them. */
static void toolbar_handles(void) {
    line("toolbar from a bitmap handle");
    HBITMAP first = LoadBitmapW(g_instance, MAKEINTRESOURCEW(1));
    HBITMAP second = LoadBitmapW(g_instance, MAKEINTRESOURCEW(1));
    g_bar = CreateWindowExW(0, TOOLBARCLASSNAMEW, W(""), WS_CHILD | WS_VISIBLE | TBSTYLE_TOOLTIPS | CCS_NODIVIDER |
                                CCS_NORESIZE, 0, 100, 300, 40, g_main, (HMENU)302, g_instance, NULL);
    bar(WM_SETFONT, (WPARAM)g_font, FALSE);
    pump();
    bar(TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
    say_answer("TB_SETBITMAPSIZE", bar(TB_SETBITMAPSIZE, 0, MAKELONG(16, 15)));
    say_answer("TB_ADDBITMAP handle", bar(TB_ADDBITMAP, 3, (LPARAM)&(TBADDBITMAP){NULL, (UINT_PTR)first}));
    TBBUTTON b;
    unsigned char *q = (unsigned char *)&b;
    for (unsigned i = 0; i < sizeof b; ++i) {
        q[i] = 0;
    }
    b.iBitmap = 2;
    b.idCommand = 401;
    b.fsState = TBSTATE_ENABLED;
    b.fsStyle = TBSTYLE_BUTTON;
    b.iString = -1;
    say_answer("TB_ADDBUTTONSW", bar(TB_ADDBUTTONSW, 1, (LPARAM)&b));
    TBREPLACEBITMAP swap = {NULL, (UINT_PTR)first, NULL, (UINT_PTR)second, 3};
    say_answer("TB_REPLACEBITMAP", bar(TB_REPLACEBITMAP, 0, (LPARAM)&swap));
    say_answer("TB_GETBITMAP 401", bar(TB_GETBITMAP, 401, 0));
    HWND tips = (HWND)bar(TB_GETTOOLTIPS, 0, 0);
    line("  TB_GETTOOLTIPS ");
    say(tips != NULL ? "yes" : "no");
    if (tips != NULL) {
        SendMessageW(tips, WM_SETFONT, (WPARAM)g_font, FALSE);
        const int count = (int)SendMessageW(tips, TTM_GETTOOLCOUNT, 0, 0);
        say_answer("tooltip tools", count);
        for (int k = 0; k < count; ++k) {
            TOOLINFOW t;
            unsigned char *p = (unsigned char *)&t;
            for (unsigned i = 0; i < sizeof t; ++i) {
                p[i] = 0;
            }
            t.cbSize = sizeof t - sizeof t.lpReserved;
            say_answer("ENUMTOOLSW", SendMessageW(tips, TTM_ENUMTOOLSW, (WPARAM)k, (LPARAM)&t));
            /* A window's tool has the window as its id, which changes from
             * run to run: say whose it is instead. */
            line("    flags ");
            say_hex(t.uFlags);
            say(" window ");
            say(t.hwnd == g_bar ? "toolbar" : t.hwnd == g_main ? "main" : "other");
            say(" id ");
            if (t.uId == (UINT_PTR)g_bar) {
                say("toolbar");
            } else {
                say_int((long)t.uId);
            }
            say(" text ");
            say(t.lpszText == LPSTR_TEXTCALLBACKW ? "callback" : t.lpszText == NULL ? "none" : "string");
        }
    }
    SendMessageW(g_bar, WM_MOUSEMOVE, 0, MAKELPARAM(5, 5));
    SendMessageW(g_bar, WM_MOUSEMOVE, 0, MAKELPARAM(250, 5));
    pump();
    line("  mouse moved over it");
    DestroyWindow(g_bar);
    pump();
    DeleteObject(first);
    DeleteObject(second);
}

/* Tool texts of every kind MFC and WordPad give: a callback answered in
 * szText alone, a string resource, an empty string; and the current tool
 * kept when a tool before it goes. */
static void tooltip_texts(void) {
    line("tooltip texts");
    g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, W(""), WS_POPUP | TTS_ALWAYSTIP, 0, 0, 0, 0, g_main,
                            NULL, g_instance, NULL);
    tip(WM_SETFONT, (WPARAM)g_font, FALSE);
    pump();
    TOOLINFOW t;
    RECT area = {10, 10, 120, 30};
    fill_toolinfo(&t, g_main, 11, &area, LPSTR_TEXTCALLBACKW);
    say_answer("ADDTOOL szText callback", tip(TTM_ADDTOOLW, 0, (LPARAM)&t));
    fill_toolinfo(&t, g_main, 12, &area, MAKEINTRESOURCEW(7));
    t.hinst = g_instance;
    say_answer("ADDTOOL resource", tip(TTM_ADDTOOLW, 0, (LPARAM)&t));
    fill_toolinfo(&t, g_main, 13, &area, W(""));
    say_answer("ADDTOOL empty", tip(TTM_ADDTOOLW, 0, (LPARAM)&t));

    for (UINT_PTR id = 11; id <= 13; ++id) {
        WCHAR text[80];
        text[0] = 0;
        TOOLINFOW got;
        fill_toolinfo(&got, g_main, id, 0, text);
        say_answer("GETTEXTW", tip(TTM_GETTEXTW, 80, (LPARAM)&got));
        line("    ");
        say_int((long)id);
        say(" ");
        say_w(text);
    }

    /* The empty one, then the szText one, then the resource one, which
     * stays up: it is the current tool when the first tool goes. */
    static const UINT_PTR order[3] = {13, 11, 12};
    for (int k = 0; k < 3; ++k) {
        fill_toolinfo(&t, g_main, order[k], &area, 0);
        tip(TTM_TRACKPOSITION, 0, MAKELPARAM(200, 180));
        say_answer("TRACKACTIVATE", tip(TTM_TRACKACTIVATE, 1, (LPARAM)&t));
        pump();
        line("    tool ");
        say_int((long)order[k]);
        say(IsWindowVisible(g_tip) ? " shown" : " hidden");
        say_window(g_tip);
        if (k < 2) {
            tip(TTM_TRACKACTIVATE, 0, (LPARAM)&t);
            pump();
        }
    }
    fill_toolinfo(&t, g_main, 11, &area, 0);
    say_answer("DELTOOL 11", tip(TTM_DELTOOLW, 0, (LPARAM)&t));
    TOOLINFOW current;
    fill_toolinfo(&current, g_main, 0, 0, 0);
    say_answer("GETCURRENTTOOLW", tip(TTM_GETCURRENTTOOLW, 0, (LPARAM)&current));
    line("    id ");
    say_int((long)current.uId);
    say_answer("POP", tip(TTM_POP, 0, 0));
    DestroyWindow(g_tip);
    pump();
}

/* ---- Setting up ---------------------------------------------------------------------------- */

static const char *notify_name(UINT code) {
    switch (code) {
    case TBN_DROPDOWN: return "TBN_DROPDOWN";
    case TBN_HOTITEMCHANGE: return "TBN_HOTITEMCHANGE";
    case TTN_GETDISPINFOW: return "TTN_GETDISPINFOW";
    case TTN_SHOW: return "TTN_SHOW";
    case TTN_POP: return "TTN_POP";
    default: return 0;
    }
}

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_COMMAND:
        if (g_log) {
            line("  parent WM_COMMAND id ");
            say_int(LOWORD(w));
            say(" code ");
            say_int(HIWORD(w));
        }
        return 0;
    case WM_NOTIFYFORMAT:
        return NFR_UNICODE;
    case WM_NOTIFY:
        if (g_log) {
            const NMHDR *n = (const NMHDR *)l;
            line("  parent WM_NOTIFY ");
            const char *name = notify_name(n->code);
            if (name != 0) {
                say(name);
            } else {
                say_hex(n->code);
            }
            if (n->code == TTN_GETDISPINFOW && n->idFrom == 11) {
                /* As MFC's CFrameWnd answers: the text in szText, and
                 * lpszText left where the control pointed it. */
                NMTTDISPINFOW *d = (NMTTDISPINFOW *)l;
                const WCHAR *answer = W("only sz");
                for (int i = 0; answer[i] != 0; ++i) {
                    d->szText[i] = answer[i];
                }
                d->szText[7] = 0;
            } else if (n->code == TTN_GETDISPINFOW) {
                NMTTDISPINFOW *d = (NMTTDISPINFOW *)l;
                const WCHAR *answer = W("callback tip");
                for (int i = 0; answer[i] != 0; ++i) {
                    d->szText[i] = answer[i];
                }
                d->szText[12] = 0;
                d->lpszText = d->szText;
            }
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

/* LSANS.TTF beside the program on Windows XP, as statusbar.exe takes it;
 * SSW has Liberation Sans already. */
static void make_font(void) {
    WCHAR path[300];
    DWORD n = GetModuleFileNameW(NULL, path, 260);
    while (n > 0 && path[n - 1] != '\\') {
        --n;
    }
    for (const char *c = "LSANS.TTF"; *c != 0; ++c) {
        path[n++] = (WCHAR)*c;
    }
    path[n] = 0;
    AddFontResourceW(path);
    LOGFONTW lf = {0};
    lf.lfHeight = -11;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = ANSI_CHARSET;
    const WCHAR *face = W("Liberation Sans");
    for (int i = 0; face[i] != 0; ++i) {
        lf.lfFaceName[i] = face[i];
    }
    g_font = CreateFontIndirectW(&lf);
}

static void make_main(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = g_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = W("CommonControlsFixture");
    RegisterClassW(&wc);
    RECT frame = {0, 0, CLIENT_WIDTH, CLIENT_HEIGHT};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    g_main = CreateWindowExW(0, W("CommonControlsFixture"), W("commctrl"), WS_OVERLAPPEDWINDOW, 40, 40,
                             frame.right - frame.left, frame.bottom - frame.top, NULL, NULL, g_instance, NULL);
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    make_font();
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_BAR_CLASSES};
    say("commctrl.exe: InitCommonControlsEx ");
    say_int(InitCommonControlsEx(&icc));
    make_main();
    ShowWindow(g_main, SW_SHOWNORMAL);
    UpdateWindow(g_main);
    pump();
    g_log = 1;

    imagelist();
    toolbar();
    toolbar_imagelist();
    tooltip();
    imagelist_masked();
    toolbar_handles();
    tooltip_texts();

    g_log = 0;
    line("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
