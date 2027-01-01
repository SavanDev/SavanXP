/*
 * toolbar.c -- ToolbarWindow32 (WIN32_WORDPAD_ROADMAP.md, WP8b), as Windows
 * XP's comctl32.dll version 5 answered and drew it for fixtures/commctrl:
 * bitmap strips, buttons of every style and state, separators, the text pool
 * and the integrated tooltip. MFC's CToolBar and WordPad's two bars are the
 * consumers this follows. See docs/userland/WIN32.md, "Toolbar".
 */
#include "comctl32_private.h"

#define W(s) ((const WCHAR *)L##s)

#define DEFAULT_BUTTON_CX 23
#define DEFAULT_BUTTON_CY 22
#define DEFAULT_BITMAP_CX 16
#define DEFAULT_BITMAP_CY 15
#define SEPARATOR_CX 8
#define DEFAULT_INDENT 0
#define BUTTON_PADDING 7
#define TOP_MARGIN 2
#define HOT_NONE (-1)

typedef struct tb_button {
    TBBUTTON b;
    RECT rect;
} tb_button;

/* A bitmap strip as TB_ADDBITMAP gave it: the hinst and id it came by
 * (hinst NULL means id is the HBITMAP itself, as MFC's CToolBar passes it),
 * how many images it holds, and whether the toolbar loaded it and so
 * deletes it. */
typedef struct tb_strip {
    HBITMAP bitmap;
    HINSTANCE hinst;
    UINT_PTR id;
    int images;
    int owned;
    COLORREF transparent; /* its pixel at (0,0), drawn as nothing */
} tb_strip;

typedef struct toolbar {
    HWND hwnd;
    tb_button *buttons;
    int count;
    int capacity;
    tb_strip *strips;
    int strip_count;
    int strip_capacity;
    int strip_images; /* the image indices handed out so far */
    HIMAGELIST imagelist;
    HIMAGELIST hot_imagelist;
    HIMAGELIST disabled_imagelist;
    int bitmap_cx;
    int bitmap_cy;
    int button_cx;
    int button_cy;
    int button_size_set; /* TB_SETBUTTONSIZE fixed it: no measuring */
    int indent;
    int max_text_rows;
    DWORD ex_style;
    HWND tooltips;
    int tooltips_made; /* made, or set by TB_SETTOOLTIPS: never made again */
    WCHAR **strings;
    int string_count;
    int string_capacity;
    int hot;
    int pressed;
    HFONT font;
    UINT padding;
    int top; /* the first row's y */
} toolbar;

static toolbar *tb_of(HWND h) {
    return (toolbar *)GetWindowLongW(h, 0);
}

static LRESULT notify(toolbar *tb, UINT code, NMHDR *header) {
    header->hwndFrom = tb->hwnd;
    header->idFrom = (UINT_PTR)GetDlgCtrlID(tb->hwnd);
    header->code = code;
    HWND parent = GetParent(tb->hwnd);
    if (parent == NULL) {
        return 0;
    }
    return SendMessageW(parent, WM_NOTIFY, header->idFrom, (LPARAM)header);
}

static void zero(void *p, unsigned n) {
    unsigned char *bytes = (unsigned char *)p;
    for (unsigned i = 0; i < n; ++i) {
        bytes[i] = 0;
    }
}

/* ---- Buttons ----------------------------------------------------------------------------- */

static int ensure_room(toolbar *tb, int extra) {
    if (tb->count + extra <= tb->capacity) {
        return 1;
    }
    int capacity = tb->capacity == 0 ? 8 : tb->capacity;
    while (capacity < tb->count + extra) {
        capacity *= 2;
    }
    tb_button *grown = (tb_button *)cc_alloc((unsigned)capacity * sizeof *grown);
    if (grown == 0) {
        return 0;
    }
    for (int i = 0; i < tb->count; ++i) {
        grown[i] = tb->buttons[i];
    }
    cc_free(tb->buttons);
    tb->buttons = grown;
    tb->capacity = capacity;
    return 1;
}

static int visible(const tb_button *b) {
    return (b->b.fsState & TBSTATE_HIDDEN) == 0;
}

static int is_separator(const tb_button *b) {
    return (b->b.fsStyle & TBSTYLE_SEP) != 0;
}

/* The width a separator takes: Windows XP keeps it in iBitmap. */
static int separator_width(const tb_button *b) {
    return b->b.iBitmap > 0 ? b->b.iBitmap : SEPARATOR_CX;
}

/* The text of a button, or NULL: from the string pool (see "Strings"). */
static const WCHAR *button_text(toolbar *tb, const tb_button *b);

/* Moves the buttons' tools to their rects (see "The tooltip"). */
static void tooltip_rects(toolbar *tb);

/* Measures the texts the toolbar shows: the widest text and the tallest one,
 * as Windows XP measures them (the extent, then DrawText for the true size). */
/* The font the texts are measured and drawn in: WM_SETFONT's, else Windows
 * XP's default GUI font, Tahoma at -11, made into *made for the caller to
 * delete. The stock font a DC starts with is System, bold and 16 high,
 * which is not it. */
static HGDIOBJ text_font(toolbar *tb, HFONT *made) {
    *made = NULL;
    if (tb->font != NULL) {
        return tb->font;
    }
    NONCLIENTMETRICSW m;
    m.cbSize = sizeof m;
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0)) {
        *made = CreateFontIndirectW(&m.lfMenuFont);
    }
    return *made != NULL ? (HGDIOBJ)*made : GetStockObject(DEFAULT_GUI_FONT);
}

static void measure_texts(toolbar *tb, int *cx, int *cy) {
    *cx = 0;
    *cy = 0;
    HDC dc = GetDC(tb->hwnd);
    HFONT made = NULL;
    HGDIOBJ old = SelectObject(dc, text_font(tb, &made));
    for (int i = 0; i < tb->count; ++i) {
        const WCHAR *text = button_text(tb, &tb->buttons[i]);
        if (text == 0 || !visible(&tb->buttons[i])) {
            continue;
        }
        int n = 0;
        while (text[n] != 0) {
            ++n;
        }
        SIZE sz;
        GetTextExtentPoint32W(dc, text, n, &sz);
        RECT r = {0, 0, sz.cx, sz.cy};
        DrawTextW(dc, text, -1, &r, DT_CALCRECT | DT_SINGLELINE | DT_VCENTER);
        if (r.right > *cx) {
            *cx = r.right;
        }
        if (r.bottom > *cy) {
            *cy = r.bottom;
        }
    }
    SelectObject(dc, old);
    if (made != NULL) {
        DeleteObject(made);
    }
    ReleaseDC(tb->hwnd, dc);
}

/* Windows XP's button size: 7 of padding around the wider of the text and
 * the bitmap; 6 above and below the bitmap, and the text's height and one
 * more under it when a button has text (16x15 bitmaps make 23x21 buttons
 * without text). */
static void measure_buttons(toolbar *tb) {
    if (tb->button_size_set) {
        return;
    }
    int text_cx, text_cy;
    measure_texts(tb, &text_cx, &text_cy);
    tb->button_cx = BUTTON_PADDING + (text_cx > tb->bitmap_cx ? text_cx : tb->bitmap_cx);
    tb->button_cy = tb->bitmap_cy + BUTTON_PADDING - 1 + (text_cy > 0 ? text_cy + 1 : 0);
}

/* One row from the top, left to right, after the indent; hidden buttons take
 * nothing and have an empty rect, and TBSTATE_WRAP starts a new row. */
static void layout(toolbar *tb) {
    measure_buttons(tb);
    int x = tb->indent;
    int y = tb->top;
    for (int i = 0; i < tb->count; ++i) {
        tb_button *b = &tb->buttons[i];
        if ((b->b.fsState & TBSTATE_WRAP) != 0 && x > tb->indent) {
            x = tb->indent;
            y += tb->button_cy;
        }
        if (!visible(b)) {
            b->rect.left = b->rect.top = b->rect.right = b->rect.bottom = 0;
            continue;
        }
        const int w = is_separator(b) ? separator_width(b) : tb->button_cx;
        b->rect.left = x;
        b->rect.top = y;
        b->rect.right = x + w;
        b->rect.bottom = y + tb->button_cy;
        x += w;
    }
    tooltip_rects(tb);
    InvalidateRect(tb->hwnd, NULL, TRUE);
}

/* The content's size: every row's width, the rows' height. */
static void content_size(toolbar *tb, int *cx, int *cy) {
    int width = 0;
    int height = 0;
    int row_width = tb->indent;
    int row_y = 0;
    for (int i = 0; i < tb->count; ++i) {
        const tb_button *b = &tb->buttons[i];
        if ((b->b.fsState & TBSTATE_WRAP) != 0 && row_width > tb->indent) {
            width = row_width > width ? row_width : width;
            row_y += tb->button_cy;
            row_width = tb->indent;
        }
        if (!visible(b)) {
            continue;
        }
        row_width += is_separator(b) ? separator_width(b) : tb->button_cx;
    }
    width = row_width > width ? row_width : width;
    height = row_y + tb->button_cy;
    *cx = width;
    *cy = height;
}

static int index_of_command(toolbar *tb, int command) {
    for (int i = 0; i < tb->count; ++i) {
        if (!is_separator(&tb->buttons[i]) && tb->buttons[i].b.idCommand == command) {
            return i;
        }
    }
    return -1;
}

static int button_at(toolbar *tb, int x, int y) {
    for (int i = 0; i < tb->count; ++i) {
        const tb_button *b = &tb->buttons[i];
        if (!visible(b) || is_separator(b)) {
            continue;
        }
        if (x >= b->rect.left && x < b->rect.right && y >= b->rect.top && y < b->rect.bottom) {
            return i;
        }
    }
    return -1;
}

/* ---- Strings ----------------------------------------------------------------------------- */

static int strings_add(toolbar *tb, const WCHAR *block) {
    if (block == 0) {
        return -1;
    }
    const int first = tb->string_count;
    const WCHAR *p = block;
    while (*p != 0) {
        int n = 0;
        while (p[n] != 0) {
            ++n;
        }
        if (tb->string_count == tb->string_capacity) {
            const int capacity = tb->string_capacity == 0 ? 8 : tb->string_capacity * 2;
            WCHAR **grown = (WCHAR **)cc_alloc((unsigned)capacity * sizeof *grown);
            if (grown == 0) {
                return -1;
            }
            for (int i = 0; i < tb->string_count; ++i) {
                grown[i] = tb->strings[i];
            }
            cc_free(tb->strings);
            tb->strings = grown;
            tb->string_capacity = capacity;
        }
        WCHAR *copy = (WCHAR *)cc_alloc((unsigned)(n + 1) * sizeof(WCHAR));
        if (copy == 0) {
            return -1;
        }
        for (int i = 0; i < n; ++i) {
            copy[i] = p[i];
        }
        tb->strings[tb->string_count++] = copy;
        p += n + 1;
    }
    return first;
}

static const WCHAR *button_text(toolbar *tb, const tb_button *b) {
    const int index = (int)b->b.iString;
    if (index < 0 || index >= tb->string_count) {
        return 0;
    }
    return tb->strings[index];
}

/* ---- Bitmaps ----------------------------------------------------------------------------- */

/* The images a strip holds: the count the program gave, else as many
 * bitmap widths as fit. */
static int strip_images(toolbar *tb, HBITMAP bitmap, int given) {
    if (given > 0) {
        return given;
    }
    BITMAP bm;
    if (GetObjectW(bitmap, sizeof bm, &bm) != 0 && bm.bmWidth > 0 && tb->bitmap_cx > 0) {
        return bm.bmWidth / tb->bitmap_cx;
    }
    return 1;
}

/* A strip loaded from a resource takes the system's colours, as Windows XP
 * maps it: the four of CreateMappedBitmap (black, dark grey, light grey and
 * white to the button text, shadow, face and highlight) and pure blue to
 * the selection colour, which XP's toolbar was measured to do. */
static void map_colours(HBITMAP bitmap) {
    static const struct {
        COLORREF from;
        int to;
    } k_map[] = {
        {0x000000, COLOR_BTNTEXT},   {0x808080, COLOR_BTNSHADOW}, {0xc0c0c0, COLOR_BTNFACE},
        {0xffffff, COLOR_BTNHIGHLIGHT}, {0xff0000, COLOR_HIGHLIGHT},
    };
    BITMAP bm;
    if (GetObjectW(bitmap, sizeof bm, &bm) == 0) {
        return;
    }
    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(NULL, screen);
    HGDIOBJ old = SelectObject(dc, bitmap);
    for (int y = 0; y < bm.bmHeight; ++y) {
        for (int x = 0; x < bm.bmWidth; ++x) {
            const COLORREF c = GetPixel(dc, x, y) & 0xffffffu;
            for (unsigned k = 0; k < sizeof k_map / sizeof k_map[0]; ++k) {
                if (c == k_map[k].from) {
                    const COLORREF to = GetSysColor(k_map[k].to);
                    if (to != c) {
                        SetPixel(dc, x, y, to);
                    }
                    break;
                }
            }
        }
    }
    SelectObject(dc, old);
    DeleteDC(dc);
}

static COLORREF corner_colour(HBITMAP bitmap) {
    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(NULL, screen);
    HGDIOBJ old = SelectObject(dc, bitmap);
    const COLORREF c = GetPixel(dc, 0, 0) & 0xffffffu;
    SelectObject(dc, old);
    DeleteDC(dc);
    return c;
}

/* The bitmap a TBADDBITMAP or TBREPLACEBITMAP names: with hinst NULL the id
 * is the bitmap itself and stays the program's; otherwise it is a resource
 * the toolbar loads, maps to the system's colours and owns. */
static HBITMAP bitmap_of(HINSTANCE hinst, UINT_PTR id, int *owned) {
    if (hinst == NULL) {
        *owned = 0;
        return (HBITMAP)id;
    }
    *owned = 1;
    HBITMAP bitmap = LoadBitmapW(hinst, (LPCWSTR)id);
    if (bitmap != NULL) {
        map_colours(bitmap);
    }
    return bitmap;
}

static void drop_strip(tb_strip *strip) {
    if (strip->owned && strip->bitmap != NULL) {
        DeleteObject(strip->bitmap);
    }
    strip->bitmap = NULL;
}

static int add_bitmap(toolbar *tb, HINSTANCE hinst, UINT_PTR id, int given) {
    if (tb->strip_count == tb->strip_capacity) {
        const int capacity = tb->strip_capacity == 0 ? 4 : tb->strip_capacity * 2;
        tb_strip *grown = (tb_strip *)cc_alloc((unsigned)capacity * sizeof *grown);
        if (grown == 0) {
            return -1;
        }
        for (int i = 0; i < tb->strip_count; ++i) {
            grown[i] = tb->strips[i];
        }
        cc_free(tb->strips);
        tb->strips = grown;
        tb->strip_capacity = capacity;
    }
    int owned = 0;
    HBITMAP bitmap = bitmap_of(hinst, id, &owned);
    if (bitmap == NULL) {
        return -1;
    }
    tb_strip *strip = &tb->strips[tb->strip_count++];
    strip->bitmap = bitmap;
    strip->hinst = hinst;
    strip->id = id;
    strip->owned = owned;
    strip->transparent = corner_colour(bitmap);
    strip->images = strip_images(tb, bitmap, given);
    const int base = tb->strip_images;
    tb->strip_images += strip->images;
    return base;
}

/* TB_REPLACEBITMAP: the strip that came by hInstOld and nIDOld takes the new
 * bitmap in its place, keeping the image indices the buttons hold. */
static LRESULT replace_bitmap(toolbar *tb, const TBREPLACEBITMAP *r) {
    if (r == 0) {
        return FALSE;
    }
    for (int i = 0; i < tb->strip_count; ++i) {
        tb_strip *strip = &tb->strips[i];
        if (strip->hinst != r->hInstOld || strip->id != r->nIDOld) {
            continue;
        }
        int owned = 0;
        HBITMAP bitmap = bitmap_of(r->hInstNew, r->nIDNew, &owned);
        if (bitmap == NULL) {
            return FALSE;
        }
        drop_strip(strip);
        const int images = strip_images(tb, bitmap, r->nButtons);
        tb->strip_images += images - strip->images;
        strip->bitmap = bitmap;
        strip->hinst = r->hInstNew;
        strip->id = r->nIDNew;
        strip->owned = owned;
        strip->transparent = corner_colour(bitmap);
        strip->images = images;
        InvalidateRect(tb->hwnd, NULL, TRUE);
        return TRUE;
    }
    return FALSE;
}

/* The strip and the place inside it that image `index` has. */
static tb_strip *image_strip(toolbar *tb, int index, int *x) {
    int base = 0;
    for (int i = 0; i < tb->strip_count; ++i) {
        const int images = tb->strips[i].images;
        if (index < base + images) {
            *x = (index - base) * tb->bitmap_cx;
            return &tb->strips[i];
        }
        base += images;
    }
    return 0;
}

/* ---- Painting ---------------------------------------------------------------------------- */

/* A colour no picture is expected to hold: where an image list leaves its
 * background, nothing is drawn. */
#define NOTHING_DRAWN 0x00fe01fdu

static void fill(HDC dc, int left, int top, int right, int bottom, int colour) {
    if (right <= left || bottom <= top) {
        return;
    }
    RECT r = {left, top, right, bottom};
    FillRect(dc, &r, GetSysColorBrush(colour));
}

/* Image `index` at x,y. Its transparent pixels (the strip's colour at (0,0),
 * or what an image list leaves) draw nothing. A disabled button's image is
 * embossed, as Windows XP draws it: every pixel that is neither face nor
 * highlight becomes highlight one pixel down and right, then shadow. */
static void draw_image(toolbar *tb, HDC dc, HDC src, int index, int x, int y, int disabled) {
    const int cx = tb->bitmap_cx;
    const int cy = tb->bitmap_cy;
    HDC screen = GetDC(NULL);
    HDC tmp = CreateCompatibleDC(screen);
    HBITMAP picture = CreateCompatibleBitmap(screen, cx, cy);
    ReleaseDC(NULL, screen);
    HGDIOBJ old_tmp = SelectObject(tmp, picture);
    COLORREF clear = NOTHING_DRAWN;
    int drawn = 0;
    if (tb->imagelist != NULL) {
        HBRUSH back = CreateSolidBrush(clear);
        RECT all = {0, 0, cx, cy};
        FillRect(tmp, &all, back);
        DeleteObject(back);
        drawn = ImageList_Draw(tb->imagelist, index, tmp, 0, 0, ILD_TRANSPARENT);
    } else {
        int sx = 0;
        tb_strip *strip = image_strip(tb, index, &sx);
        if (strip != 0 && strip->bitmap != NULL) {
            HGDIOBJ old = SelectObject(src, strip->bitmap);
            BitBlt(tmp, 0, 0, cx, cy, src, sx, 0, SRCCOPY);
            SelectObject(src, old);
            clear = strip->transparent;
            drawn = 1;
        }
    }
    if (drawn) {
        const COLORREF face = GetSysColor(COLOR_BTNFACE);
        const COLORREF light = GetSysColor(COLOR_BTNHIGHLIGHT);
        const COLORREF shadow = GetSysColor(COLOR_BTNSHADOW);
        for (int pass = disabled ? 0 : 2; pass < 3; ++pass) {
            for (int j = 0; j < cy; ++j) {
                for (int i = 0; i < cx; ++i) {
                    const COLORREF c = GetPixel(tmp, i, j) & 0xffffffu;
                    if (c == clear) {
                        continue;
                    }
                    if (pass == 2) {
                        SetPixel(dc, x + i, y + j, c);
                    } else if (c != face && c != light) {
                        SetPixel(dc, x + i + 1 - pass, y + j + 1 - pass, pass == 0 ? light : shadow);
                    }
                }
            }
            if (disabled && pass == 1) {
                break;
            }
        }
    }
    SelectObject(tmp, old_tmp);
    DeleteObject(picture);
    DeleteDC(tmp);
}

/* Windows XP's classic edges, inside the button's rect. Raised: highlight
 * top and left, dark shadow bottom and right, shadow inside them. Sunken:
 * dark shadow top and left with shadow inside, highlight bottom and right. */
static void draw_edges(HDC dc, const RECT *r, int sunken) {
    const int l = r->left, t = r->top, rt = r->right, b = r->bottom;
    if (!sunken) {
        fill(dc, l, t, rt - 1, t + 1, COLOR_BTNHIGHLIGHT);
        fill(dc, l, t + 1, l + 1, b - 1, COLOR_BTNHIGHLIGHT);
        fill(dc, rt - 1, t, rt, b, COLOR_3DDKSHADOW);
        fill(dc, l, b - 1, rt - 1, b, COLOR_3DDKSHADOW);
        fill(dc, rt - 2, t + 1, rt - 1, b - 1, COLOR_BTNSHADOW);
        fill(dc, l + 1, b - 2, rt - 2, b - 1, COLOR_BTNSHADOW);
    } else {
        fill(dc, l, t, rt - 1, t + 1, COLOR_3DDKSHADOW);
        fill(dc, l, t + 1, l + 1, b - 1, COLOR_3DDKSHADOW);
        fill(dc, rt - 1, t, rt, b, COLOR_BTNHIGHLIGHT);
        fill(dc, l, b - 1, rt - 1, b, COLOR_BTNHIGHLIGHT);
        fill(dc, l + 1, t + 1, rt - 2, t + 2, COLOR_BTNSHADOW);
        fill(dc, l + 1, t + 2, l + 2, b - 2, COLOR_BTNSHADOW);
    }
}

/* A checked button's face: highlight on every other pixel, by the
 * window's own coordinates. */
static void draw_dither(HDC dc, int left, int top, int right, int bottom) {
    const COLORREF light = GetSysColor(COLOR_BTNHIGHLIGHT);
    for (int y = top; y < bottom; ++y) {
        for (int x = left; x < right; ++x) {
            if (((x + y) & 1) != 0) {
                SetPixel(dc, x, y, light);
            }
        }
    }
}

static void draw_button(toolbar *tb, const tb_button *b, HDC dc, HDC src) {
    RECT r = b->rect;
    if (is_separator(b)) {
        /* A classic toolbar leaves its separators empty; a flat one etches
         * a line. */
        if ((GetWindowLongW(tb->hwnd, GWL_STYLE) & TBSTYLE_FLAT) != 0) {
            const int x = r.left + SEPARATOR_CX / 2 - 1;
            fill(dc, x, r.top, x + 1, r.bottom, COLOR_BTNSHADOW);
            fill(dc, x + 1, r.top, x + 2, r.bottom, COLOR_BTNHIGHLIGHT);
        }
        return;
    }
    const int checked = (b->b.fsState & TBSTATE_CHECKED) != 0;
    const int pressed = (b->b.fsState & TBSTATE_PRESSED) != 0;
    const int disabled = (b->b.fsState & TBSTATE_ENABLED) == 0;
    const int sunken = checked || pressed;
    draw_edges(dc, &r, sunken);
    if (checked && !pressed) {
        draw_dither(dc, r.left + 2, r.top + 2, r.right - 2, r.bottom - 2);
    }
    /* A checked or pressed button's image moves right and down, only right
     * in version 6 (fixtures/toolbar). */
    const int shift = sunken ? 1 : 0;
    const int x = r.left + (r.right - r.left - tb->bitmap_cx) / 2 + shift;
    const int y = r.top + 3 + (cc_version6 ? 0 : shift);
    if (b->b.iBitmap >= 0) {
        draw_image(tb, dc, src, b->b.iBitmap, x, y, disabled);
    }
    const WCHAR *text = button_text(tb, b);
    if (text != 0) {
        /* The text under the bitmap, centred; a disabled one embossed. */
        RECT where = {r.left + shift, y + tb->bitmap_cy + 1, r.right + shift, r.bottom};
        const UINT format = DT_CENTER | DT_TOP | DT_SINGLELINE;
        SetBkMode(dc, TRANSPARENT);
        if (disabled) {
            RECT lower = {where.left + 1, where.top + 1, where.right + 1, where.bottom + 1};
            SetTextColor(dc, GetSysColor(COLOR_BTNHIGHLIGHT));
            DrawTextW(dc, text, -1, &lower, format);
            SetTextColor(dc, GetSysColor(COLOR_BTNSHADOW));
        } else {
            SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
        }
        DrawTextW(dc, text, -1, &where, format);
    }
}

/* NM_CUSTOMDRAW: asks the parent about one stage of the painting. */
static LRESULT custom_draw(toolbar *tb, DWORD stage, HDC dc, const RECT *r, const tb_button *b) {
    NMTBCUSTOMDRAW cd;
    zero(&cd, sizeof cd);
    cd.nmcd.dwDrawStage = stage;
    cd.nmcd.hdc = dc;
    cd.nmcd.rc = *r;
    if (b != 0) {
        cd.nmcd.dwItemSpec = (DWORD_PTR)b->b.idCommand;
        cd.nmcd.lItemlParam = (LPARAM)b->b.dwData;
        UINT state = 0;
        if ((b->b.fsState & TBSTATE_PRESSED) != 0) {
            state |= CDIS_SELECTED;
        }
        if ((b->b.fsState & TBSTATE_CHECKED) != 0) {
            state |= CDIS_CHECKED;
        }
        if ((b->b.fsState & TBSTATE_ENABLED) == 0) {
            state |= CDIS_DISABLED;
        }
        if ((b->b.fsState & TBSTATE_INDETERMINATE) != 0) {
            state |= CDIS_INDETERMINATE;
        }
        if ((b->b.fsState & TBSTATE_MARKED) != 0) {
            state |= CDIS_MARKED;
        }
        cd.nmcd.uItemState = state;
    }
    cd.clrText = GetSysColor(COLOR_BTNTEXT);
    cd.clrBtnFace = GetSysColor(COLOR_BTNFACE);
    cd.clrBtnHighlight = GetSysColor(COLOR_BTNHIGHLIGHT);
    cd.clrTextHighlight = GetSysColor(COLOR_HIGHLIGHTTEXT);
    cd.clrHighlightHotTrack = GetSysColor(COLOR_HIGHLIGHT);
    cd.clrMark = GetSysColor(COLOR_HIGHLIGHT);
    cd.nStringBkMode = TRANSPARENT;
    cd.nHLStringBkMode = OPAQUE;
    LRESULT res = notify(tb, NM_CUSTOMDRAW, &cd.nmcd.hdr);
    return res;
}

/* Windows XP asks its parent once per WM_PAINT, and only when the bar has
 * buttons; about erasing only with TBSTYLE_CUSTOMERASE; about each button
 * and the end when the parent's answer asks for them. */
static void paint(toolbar *tb) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(tb->hwnd, &ps);
    RECT all;
    GetClientRect(tb->hwnd, &all);
    const DWORD style = (DWORD)GetWindowLongW(tb->hwnd, GWL_STYLE);
    LRESULT erase = CDRF_DODEFAULT;
    if ((style & TBSTYLE_CUSTOMERASE) != 0) {
        erase = custom_draw(tb, CDDS_PREERASE, dc, &all, 0);
    }
    if ((erase & CDRF_SKIPDEFAULT) == 0) {
        HBRUSH back = GetSysColorBrush(COLOR_BTNFACE);
        FillRect(dc, &all, back);
    }
    if ((erase & CDRF_NOTIFYPOSTERASE) != 0) {
        custom_draw(tb, CDDS_POSTERASE, dc, &all, 0);
    }
    const LRESULT answer = tb->count > 0 ? custom_draw(tb, CDDS_PREPAINT, dc, &all, 0) : CDRF_DODEFAULT;
    if ((answer & CDRF_SKIPDEFAULT) == 0) {
        HFONT made = NULL;
        HGDIOBJ old_font = SelectObject(dc, text_font(tb, &made));
        HDC screen = GetDC(NULL);
        HDC src = CreateCompatibleDC(screen);
        ReleaseDC(NULL, screen);
        for (int i = 0; i < tb->count; ++i) {
            const tb_button *b = &tb->buttons[i];
            RECT both;
            if (!visible(b) || !IntersectRect(&both, &b->rect, &ps.rcPaint)) {
                continue;
            }
            LRESULT item = CDRF_DODEFAULT;
            if ((answer & CDRF_NOTIFYITEMDRAW) != 0 && !is_separator(b)) {
                item = custom_draw(tb, CDDS_ITEMPREPAINT, dc, &b->rect, b);
            }
            if ((item & CDRF_SKIPDEFAULT) == 0) {
                draw_button(tb, b, dc, src);
            }
            if ((item & CDRF_NOTIFYPOSTPAINT) != 0) {
                custom_draw(tb, CDDS_ITEMPOSTPAINT, dc, &b->rect, b);
            }
        }
        DeleteDC(src);
        SelectObject(dc, old_font);
        if (made != NULL) {
            DeleteObject(made);
        }
    }
    if ((answer & CDRF_NOTIFYPOSTPAINT) != 0) {
        custom_draw(tb, CDDS_POSTPAINT, dc, &all, 0);
    }
    EndPaint(tb->hwnd, &ps);
}

/* ---- States ------------------------------------------------------------------------------ */

static LRESULT set_state_one(toolbar *tb, int command, BYTE state, BYTE mask) {
    const int i = index_of_command(tb, command);
    if (i < 0) {
        return 0;
    }
    tb->buttons[i].b.fsState = (BYTE)((tb->buttons[i].b.fsState & ~mask) | (state & mask));
    InvalidateRect(tb->hwnd, &tb->buttons[i].rect, FALSE);
    return 1;
}

static LRESULT get_state_one(toolbar *tb, int command, BYTE mask) {
    const int i = index_of_command(tb, command);
    if (i < 0) {
        return 0;
    }
    return tb->buttons[i].b.fsState & mask;
}

/* ---- The tooltip ------------------------------------------------------------------------- */

static void fill_tool(toolbar *tb, const tb_button *b, TOOLINFOW *ti) {
    unsigned char *p = (unsigned char *)ti;
    for (unsigned i = 0; i < sizeof *ti; ++i) {
        p[i] = 0;
    }
    ti->cbSize = sizeof *ti;
    ti->hwnd = tb->hwnd;
    ti->uId = (UINT_PTR)b->b.idCommand;
    ti->rect = b->rect;
    /* The text is asked for when the tip shows: TTN_GETDISPINFOW comes to
     * the toolbar, which passes it to its parent with the command as
     * idFrom. That is where MFC answers. */
    ti->lpszText = LPSTR_TEXTCALLBACKW;
}

static void tooltip_for_button(toolbar *tb, int index) {
    if (tb->tooltips == NULL || index < 0 || index >= tb->count || is_separator(&tb->buttons[index])) {
        return;
    }
    TOOLINFOW ti;
    fill_tool(tb, &tb->buttons[index], &ti);
    SendMessageW(tb->tooltips, TTM_ADDTOOLW, 0, (LPARAM)&ti);
}

static void tooltip_drop_button(toolbar *tb, int index) {
    if (tb->tooltips == NULL || index < 0 || index >= tb->count || is_separator(&tb->buttons[index])) {
        return;
    }
    TOOLINFOW ti;
    fill_tool(tb, &tb->buttons[index], &ti);
    SendMessageW(tb->tooltips, TTM_DELTOOLW, 0, (LPARAM)&ti);
}

/* The buttons moved: their tools follow. */
static void tooltip_rects(toolbar *tb) {
    if (tb->tooltips == NULL) {
        return;
    }
    for (int i = 0; i < tb->count; ++i) {
        if (is_separator(&tb->buttons[i])) {
            continue;
        }
        TOOLINFOW ti;
        fill_tool(tb, &tb->buttons[i], &ti);
        SendMessageW(tb->tooltips, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
    }
}

/* Passes a mouse message on to the tooltip as the MSG it expects. */
static void relay_to_tooltip(toolbar *tb, UINT msg, WPARAM w, LPARAM l) {
    if (tb->tooltips == NULL) {
        return;
    }
    MSG m;
    unsigned char *p = (unsigned char *)&m;
    for (unsigned i = 0; i < sizeof m; ++i) {
        p[i] = 0;
    }
    m.hwnd = tb->hwnd;
    m.message = msg;
    m.wParam = w;
    m.lParam = l;
    SendMessageW(tb->tooltips, TTM_RELAYEVENT, 0, (LPARAM)&m);
}

/* Windows XP makes a TBSTYLE_TOOLTIPS bar's tooltip when it is first needed:
 * the first mouse message, or TB_GETTOOLTIPS. Its first tool is the toolbar
 * window itself, with no text; the buttons' tools follow, and the parent
 * hears NM_TOOLTIPSCREATED. */
static void ensure_tooltips(toolbar *tb) {
    if (tb->tooltips_made || (GetWindowLongW(tb->hwnd, GWL_STYLE) & TBSTYLE_TOOLTIPS) == 0) {
        return;
    }
    tb->tooltips_made = 1;
    tb->tooltips = CreateWindowExW(0, TOOLTIPS_CLASSW, W(""), WS_POPUP | TTS_ALWAYSTIP, 0, 0, 0, 0, tb->hwnd, NULL,
                                   GetModuleHandleW(NULL), NULL);
    if (tb->tooltips == NULL) {
        return;
    }
    TOOLINFOW ti;
    zero(&ti, sizeof ti);
    ti.cbSize = sizeof ti;
    ti.uFlags = TTF_IDISHWND;
    ti.hwnd = tb->hwnd;
    ti.uId = (UINT_PTR)tb->hwnd;
    SendMessageW(tb->tooltips, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    for (int i = 0; i < tb->count; ++i) {
        tooltip_for_button(tb, i);
    }
    NMTOOLTIPSCREATED note;
    zero(&note, sizeof note);
    note.hwndToolTips = tb->tooltips;
    notify(tb, NM_TOOLTIPSCREATED, &note.hdr);
}

/* NM_LDOWN and NM_CLICK: the button under the pointer, or -1. */
static void notify_mouse(toolbar *tb, UINT code, int index, LPARAM l) {
    NMMOUSE note;
    zero(&note, sizeof note);
    note.dwItemSpec = index >= 0 ? (DWORD_PTR)tb->buttons[index].b.idCommand : (DWORD_PTR)-1;
    note.dwItemData = index >= 0 ? tb->buttons[index].b.dwData : 0;
    note.pt.x = (short)LOWORD(l);
    note.pt.y = (short)HIWORD(l);
    note.dwHitInfo = index >= 0 ? (LPARAM)index : -1;
    notify(tb, code, &note.hdr);
}

/* TBN_BEGINDRAG, TBN_ENDDRAG, TBN_DROPDOWN and TBN_DELETINGBUTTON: the
 * button by its command. */
static LRESULT notify_button(toolbar *tb, UINT code, int index) {
    NMTOOLBARW note;
    zero(&note, sizeof note);
    note.iItem = tb->buttons[index].b.idCommand;
    note.tbButton = tb->buttons[index].b;
    note.rcButton = tb->buttons[index].rect;
    return notify(tb, code, &note.hdr);
}

static WCHAR upper(WCHAR c) {
    return c >= 'a' && c <= 'z' ? (WCHAR)(c - 'a' + 'A') : c;
}

/* TB_MAPACCELERATORW: the parent may answer TBN_MAPACCELERATOR first; then
 * a letter after '&'; then the first letter of a text, where two buttons
 * sharing it make TBN_DUPACCELERATOR and the first one wins. */
static LRESULT map_accelerator(toolbar *tb, WCHAR key, int *command) {
    key = upper(key);
    NMCHAR asked;
    zero(&asked, sizeof asked);
    asked.ch = key;
    asked.dwItemPrev = (DWORD)-1;
    asked.dwItemNext = (DWORD)-1;
    if (notify(tb, TBN_MAPACCELERATOR, &asked.hdr) != 0) {
        if (command != 0) {
            *command = (int)asked.dwItemNext;
        }
        return TRUE;
    }
    for (int i = 0; i < tb->count; ++i) {
        const tb_button *b = &tb->buttons[i];
        const WCHAR *text = is_separator(b) || !visible(b) ? 0 : button_text(tb, b);
        for (int k = 0; text != 0 && text[k] != 0; ++k) {
            if (text[k] == '&' && text[k + 1] == '&') {
                ++k;
            } else if (text[k] == '&' && upper(text[k + 1]) == key) {
                if (command != 0) {
                    *command = b->b.idCommand;
                }
                return TRUE;
            }
        }
    }
    int first = -1;
    int matches = 0;
    for (int i = 0; i < tb->count; ++i) {
        const tb_button *b = &tb->buttons[i];
        const WCHAR *text = is_separator(b) || !visible(b) ? 0 : button_text(tb, b);
        if (text != 0 && upper(text[0]) == key) {
            if (first < 0) {
                first = i;
            }
            ++matches;
        }
    }
    if (matches > 1) {
        NMTBDUPACCELERATOR dup;
        zero(&dup, sizeof dup);
        dup.ch = key;
        dup.iButton = -1;
        if (notify(tb, TBN_DUPACCELERATOR, &dup.hdr) != 0 && dup.iButton >= 0 && dup.iButton < tb->count) {
            first = dup.iButton;
        }
    }
    if (first < 0) {
        return FALSE;
    }
    if (command != 0) {
        *command = tb->buttons[first].b.idCommand;
    }
    return TRUE;
}

/* ---- Window messages --------------------------------------------------------------------- */

static toolbar *create(HWND h) {
    toolbar *tb = (toolbar *)cc_alloc(sizeof *tb);
    if (tb == 0) {
        return 0;
    }
    tb->hwnd = h;
    tb->bitmap_cx = DEFAULT_BITMAP_CX;
    tb->bitmap_cy = DEFAULT_BITMAP_CY;
    tb->button_cx = DEFAULT_BUTTON_CX;
    tb->button_cy = DEFAULT_BUTTON_CY;
    tb->indent = DEFAULT_INDENT;
    tb->max_text_rows = 1;
    tb->hot = HOT_NONE;
    tb->pressed = -1;
    /* The buttons start 2 pixels down on a classic bar of version 5, at the
     * top on a flat one and on any of version 6; a bar keeps what it was
     * made with (fixtures/toolbar). */
    tb->top = cc_version6 || (GetWindowLongW(h, GWL_STYLE) & TBSTYLE_FLAT) != 0 ? 0 : TOP_MARGIN;
    SetWindowLongW(h, 0, (LONG)tb);
    return tb;
}

static void destroy(toolbar *tb) {
    SetWindowLongW(tb->hwnd, 0, 0);
    for (int i = 0; i < tb->strip_count; ++i) {
        drop_strip(&tb->strips[i]);
    }
    cc_free(tb->strips);
    for (int i = 0; i < tb->string_count; ++i) {
        cc_free(tb->strings[i]);
    }
    cc_free(tb->strings);
    cc_free(tb->buttons);
    cc_free(tb);
}

static LRESULT CALLBACK toolbar_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCCREATE) {
        if (create(h) == 0) {
            return FALSE;
        }
        return DefWindowProcW(h, msg, w, l);
    }
    toolbar *tb = tb_of(h);
    if (tb == 0) {
        return DefWindowProcW(h, msg, w, l);
    }
    switch (msg) {
    case WM_CREATE: {
        HWND parent = GetParent(h);
        if (parent != NULL) {
            SendMessageW(parent, WM_NOTIFYFORMAT, (WPARAM)h, NF_QUERY);
        }
        return 0;
    }
    case WM_NCDESTROY:
        destroy(tb);
        return DefWindowProcW(h, msg, w, l);
    case WM_PAINT:
        paint(tb);
        return 0;
    case WM_ERASEBKGND:
        /* A bar that is not transparent erases with its class brush, as
         * Windows XP's does: MFC sends this with a window DC to paint the
         * bar's borders, outside the client area WM_PAINT fills. */
        if ((GetWindowLongW(h, GWL_STYLE) & TBSTYLE_TRANSPARENT) != 0) {
            return 1;
        }
        return DefWindowProcW(h, msg, w, l);
    case WM_SETFONT:
        tb->font = (HFONT)w;
        return 0;
    case WM_GETFONT:
        return (LRESULT)tb->font;

    case TB_BUTTONSTRUCTSIZE:
        return 0;
    case TB_SETBITMAPSIZE:
        tb->bitmap_cx = (int)LOWORD(l);
        tb->bitmap_cy = (int)HIWORD(l);
        return 1;
    case TB_SETBUTTONSIZE:
        tb->button_cx = (int)LOWORD(l);
        tb->button_cy = (int)HIWORD(l);
        tb->button_size_set = 1;
        layout(tb);
        return 1;
    case TB_SETBUTTONWIDTH:
        tb->button_cx = (int)LOWORD(l);
        tb->button_size_set = 1;
        layout(tb);
        return 1;
    case TB_GETBUTTONSIZE:
        return MAKELONG(tb->button_cx, tb->button_cy);
    case TB_SETINDENT:
        tb->indent = (int)w;
        layout(tb);
        return 1;
    case TB_SETMAXTEXTROWS:
        tb->max_text_rows = (int)w;
        return 0;
    case TB_GETTEXTROWS:
        return tb->max_text_rows;
    case TB_SETEXTENDEDSTYLE:
        tb->ex_style = (DWORD)l;
        return (LRESULT)tb->ex_style;
    case TB_GETEXTENDEDSTYLE:
        return (LRESULT)tb->ex_style;

    case TB_ADDBITMAP: {
        const TBADDBITMAP *add = (const TBADDBITMAP *)l;
        if (add == 0) {
            return -1;
        }
        if (add->hInst == HINST_COMMCTRL) {
            /* The standard strips are comctl32's own images; not written. */
            return -1;
        }
        return add_bitmap(tb, add->hInst, add->nID, (int)w);
    }
    case TB_REPLACEBITMAP:
        return replace_bitmap(tb, (const TBREPLACEBITMAP *)l);
    case TB_ADDSTRINGW:
        return strings_add(tb, (const WCHAR *)l);
    case TB_ADDBUTTONSW:
    case TB_ADDBUTTONSA: {
        const int n = (int)w;
        const TBBUTTON *src = (const TBBUTTON *)l;
        if (src == 0 || n <= 0 || !ensure_room(tb, n)) {
            return 0;
        }
        const int first = tb->count;
        for (int i = 0; i < n; ++i) {
            tb_button *b = &tb->buttons[tb->count++];
            b->b = src[i];
            if ((b->b.fsStyle & TBSTYLE_SEP) != 0) {
                /* Windows XP keeps a separator's width in iBitmap, the
                 * default when it is 0, and gives it no string. MFC makes
                 * room for a combo box this way. */
                if (b->b.iBitmap == 0) {
                    b->b.iBitmap = SEPARATOR_CX;
                }
                b->b.iString = -1;
            }
            b->rect.left = b->rect.top = b->rect.right = b->rect.bottom = 0;
        }
        layout(tb);
        for (int i = 0; i < n; ++i) {
            tooltip_for_button(tb, first + i);
        }
        return 1;
    }
    case TB_INSERTBUTTONW:
    case TB_INSERTBUTTONA: {
        const int at = (int)w;
        const TBBUTTON *src = (const TBBUTTON *)l;
        if (src == 0 || at < 0 || at > tb->count || !ensure_room(tb, 1)) {
            return 0;
        }
        for (int k = tb->count; k > at; --k) {
            tb->buttons[k] = tb->buttons[k - 1];
        }
        tb->buttons[at].b = *src;
        if ((tb->buttons[at].b.fsStyle & TBSTYLE_SEP) != 0) {
            if (tb->buttons[at].b.iBitmap == 0) {
                tb->buttons[at].b.iBitmap = SEPARATOR_CX;
            }
            tb->buttons[at].b.iString = -1;
        }
        ++tb->count;
        layout(tb);
        tooltip_for_button(tb, at);
        return 1;
    }
    case TB_DELETEBUTTON: {
        const int at = (int)w;
        if (at < 0 || at >= tb->count) {
            return 0;
        }
        notify_button(tb, TBN_DELETINGBUTTON, at);
        tooltip_drop_button(tb, at);
        for (int k = at; k + 1 < tb->count; ++k) {
            tb->buttons[k] = tb->buttons[k + 1];
        }
        --tb->count;
        layout(tb);
        return 1;
    }
    case TB_BUTTONCOUNT:
        return tb->count;
    case TB_COMMANDTOINDEX:
        return index_of_command(tb, (int)w);
    case TB_GETBUTTON: {
        const int at = (int)w;
        TBBUTTON *out = (TBBUTTON *)l;
        if (out == 0 || at < 0 || at >= tb->count) {
            return 0;
        }
        *out = tb->buttons[at].b;
        return 1;
    }
    case TB_GETITEMRECT: {
        const int at = (int)w;
        RECT *out = (RECT *)l;
        if (out == 0 || at < 0 || at >= tb->count) {
            return 0;
        }
        *out = tb->buttons[at].rect;
        return 1;
    }
    case TB_GETRECT: {
        const int at = index_of_command(tb, (int)w);
        RECT *out = (RECT *)l;
        if (out == 0 || at < 0) {
            return 0;
        }
        *out = tb->buttons[at].rect;
        return 1;
    }
    case TB_GETMAXSIZE: {
        SIZE *out = (SIZE *)l;
        int cx, cy;
        content_size(tb, &cx, &cy);
        if (out != 0) {
            out->cx = cx;
            out->cy = cy;
        }
        return 1;
    }
    case TB_GETROWS:
        return 1;
    case TB_SETROWS:
        return 0;
    case TB_AUTOSIZE: {
        layout(tb);
        /* With CCS_NORESIZE the program places the bar, and Windows XP
         * leaves the window where and as big as it is. */
        if ((GetWindowLongW(h, GWL_STYLE) & CCS_NORESIZE) != 0) {
            return 0;
        }
        int cx, cy;
        content_size(tb, &cx, &cy);
        SetWindowPos(h, NULL, 0, 0, cx, cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case TB_SETPARENT: {
        HWND parent = (HWND)w;
        SetParent(h, parent);
        return 0;
    }
    case TB_GETTOOLTIPS:
        ensure_tooltips(tb);
        return (LRESULT)tb->tooltips;
    case TB_SETTOOLTIPS:
        tb->tooltips = (HWND)w;
        tb->tooltips_made = 1;
        for (int i = 0; i < tb->count; ++i) {
            tooltip_for_button(tb, i);
        }
        return 0;
    case TB_SETIMAGELIST:
        tb->imagelist = (HIMAGELIST)l;
        InvalidateRect(h, NULL, TRUE);
        return 0;
    case TB_GETIMAGELIST:
        return (LRESULT)tb->imagelist;
    case TB_SETHOTIMAGELIST:
        tb->hot_imagelist = (HIMAGELIST)l;
        return 0;
    case TB_GETHOTIMAGELIST:
        return (LRESULT)tb->hot_imagelist;
    case TB_SETDISABLEDIMAGELIST:
        tb->disabled_imagelist = (HIMAGELIST)l;
        return 0;
    case TB_GETDISABLEDIMAGELIST:
        return (LRESULT)tb->disabled_imagelist;
    case TB_SETSTYLE:
        SetWindowLongW(h, GWL_STYLE, (LONG)w);
        return 0;
    case TB_GETSTYLE:
        return (LRESULT)(DWORD)GetWindowLongW(h, GWL_STYLE);
    case TB_CHANGEBITMAP:
    case TB_GETBITMAP: {
        const int at = index_of_command(tb, (int)w);
        if (at < 0) {
            return -1;
        }
        if (msg == TB_CHANGEBITMAP) {
            tb->buttons[at].b.iBitmap = (int)l;
            InvalidateRect(h, &tb->buttons[at].rect, FALSE);
            UpdateWindow(h);
            return 1;
        }
        return tb->buttons[at].b.iBitmap;
    }
    case TB_GETBUTTONTEXTW: {
        const int at = index_of_command(tb, (int)w);
        if (at < 0) {
            return -1;
        }
        const WCHAR *text = button_text(tb, &tb->buttons[at]);
        if (text == 0) {
            return 0;
        }
        int n = 0;
        while (text[n] != 0) {
            ++n;
        }
        WCHAR *out = (WCHAR *)l;
        if (out != 0) {
            for (int i = 0; i <= n; ++i) {
                out[i] = text[i];
            }
        }
        return n;
    }
    case TB_MAPACCELERATORW:
        return map_accelerator(tb, (WCHAR)LOWORD(w), (int *)l);

    case TB_ENABLEBUTTON:
        return set_state_one(tb, (int)w, LOWORD(l) != 0 ? TBSTATE_ENABLED : 0, TBSTATE_ENABLED);
    case TB_CHECKBUTTON:
        return set_state_one(tb, (int)w, LOWORD(l) != 0 ? TBSTATE_CHECKED : 0, TBSTATE_CHECKED);
    case TB_PRESSBUTTON:
        return set_state_one(tb, (int)w, LOWORD(l) != 0 ? TBSTATE_PRESSED : 0, TBSTATE_PRESSED);
    case TB_HIDEBUTTON:
        return set_state_one(tb, (int)w, LOWORD(l) != 0 ? TBSTATE_HIDDEN : 0, TBSTATE_HIDDEN);
    case TB_INDETERMINATE:
        return set_state_one(tb, (int)w, LOWORD(l) != 0 ? TBSTATE_INDETERMINATE : 0, TBSTATE_INDETERMINATE);
    case TB_MARKBUTTON:
        return set_state_one(tb, (int)w, LOWORD(l) != 0 ? TBSTATE_MARKED : 0, TBSTATE_MARKED);
    case TB_SETSTATE: {
        const int i = index_of_command(tb, (int)w);
        if (i < 0) {
            return 0;
        }
        tb->buttons[i].b.fsState = (BYTE)LOWORD(l);
        InvalidateRect(h, &tb->buttons[i].rect, FALSE);
        return 1;
    }
    case TB_GETSTATE: {
        const int i = index_of_command(tb, (int)w);
        return i < 0 ? -1 : tb->buttons[i].b.fsState;
    }
    case TB_ISBUTTONENABLED:
        return get_state_one(tb, (int)w, TBSTATE_ENABLED);
    case TB_ISBUTTONCHECKED:
        return get_state_one(tb, (int)w, TBSTATE_CHECKED);
    case TB_ISBUTTONPRESSED:
        return get_state_one(tb, (int)w, TBSTATE_PRESSED);
    case TB_ISBUTTONHIDDEN:
        return get_state_one(tb, (int)w, TBSTATE_HIDDEN);
    case TB_ISBUTTONINDETERMINATE:
        return get_state_one(tb, (int)w, TBSTATE_INDETERMINATE);

    case WM_NOTIFY: {
        /* The tooltip's notifications (TTN_GETDISPINFOW, TTN_SHOW, TTN_POP)
         * come to the toolbar, which holds its tools; the parent answers
         * them, as Windows XP's toolbar passes them on. */
        const NMHDR *header = (const NMHDR *)l;
        HWND parent = GetParent(h);
        if (header != 0 && header->hwndFrom == tb->tooltips && parent != NULL) {
            return SendMessageW(parent, WM_NOTIFY, w, l);
        }
        return DefWindowProcW(h, msg, w, l);
    }
    case WM_LBUTTONDOWN: {
        /* Windows XP: a button is pressed and painted at once, then
         * TBN_BEGINDRAG and NM_LDOWN; a drop-down button sends TBN_DROPDOWN
         * pressed and comes back up before it paints. */
        ensure_tooltips(tb);
        relay_to_tooltip(tb, msg, w, l);
        const int at = button_at(tb, (short)LOWORD(l), (short)HIWORD(l));
        tb->pressed = -1;
        if (at >= 0 && (tb->buttons[at].b.fsState & TBSTATE_ENABLED) != 0) {
            tb->buttons[at].b.fsState |= TBSTATE_PRESSED;
            InvalidateRect(h, &tb->buttons[at].rect, FALSE);
            if ((tb->buttons[at].b.fsStyle & TBSTYLE_DROPDOWN) != 0) {
                notify_button(tb, TBN_DROPDOWN, at);
                tb->buttons[at].b.fsState &= (BYTE)~TBSTATE_PRESSED;
                UpdateWindow(h);
            } else {
                tb->pressed = at;
                SetCapture(h);
                UpdateWindow(h);
                notify_button(tb, TBN_BEGINDRAG, at);
            }
        }
        notify_mouse(tb, NM_LDOWN, at, l);
        return 0;
    }
    case WM_LBUTTONUP: {
        /* NM_RELEASEDCAPTURE and TBN_ENDDRAG for the pressed button, its
         * WM_COMMAND if the pointer is still on it, then NM_CLICK. */
        ensure_tooltips(tb);
        relay_to_tooltip(tb, msg, w, l);
        const int at = button_at(tb, (short)LOWORD(l), (short)HIWORD(l));
        const int was = tb->pressed;
        const int released = was >= 0 && was < tb->count;
        if (released) {
            tb->pressed = -1;
            ReleaseCapture();
            NMHDR released;
            notify(tb, NM_RELEASEDCAPTURE, &released);
            notify_button(tb, TBN_ENDDRAG, was);
            tb_button *b = &tb->buttons[was];
            b->b.fsState &= (BYTE)~TBSTATE_PRESSED;
            if (at == was && (b->b.fsStyle & TBSTYLE_CHECK) != 0) {
                b->b.fsState ^= TBSTATE_CHECKED;
            }
            InvalidateRect(h, &b->rect, FALSE);
            if (at == was) {
                HWND parent = GetParent(h);
                if (parent != NULL) {
                    SendMessageW(parent, WM_COMMAND, MAKELONG(b->b.idCommand, 0), (LPARAM)h);
                }
            }
        }
        notify_mouse(tb, NM_CLICK, at, l);
        if (released) {
            /* Windows XP paints a released button twice after NM_CLICK
             * (two NM_CUSTOMDRAW before the next message): once at once,
             * once from the queue. */
            UpdateWindow(h);
            if (was < tb->count) {
                InvalidateRect(h, &tb->buttons[was].rect, FALSE);
            }
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        ensure_tooltips(tb);
        const int at = button_at(tb, (short)LOWORD(l), (short)HIWORD(l));
        if (at != tb->hot) {
            const int old = tb->hot;
            tb->hot = at;
            if (old >= 0 && old < tb->count) {
                InvalidateRect(h, &tb->buttons[old].rect, FALSE);
            }
            if (at >= 0) {
                InvalidateRect(h, &tb->buttons[at].rect, FALSE);
            }
            /* Only a flat toolbar tracks a hot item; Windows XP's classic
             * one says nothing as the pointer crosses its buttons. */
            if ((GetWindowLongW(h, GWL_STYLE) & TBSTYLE_FLAT) != 0) {
                NMTBHOTITEM note;
                note.idOld = old >= 0 ? tb->buttons[old].b.idCommand : 0;
                note.idNew = at >= 0 ? tb->buttons[at].b.idCommand : 0;
                note.dwFlags = HICF_MOUSE | (old < 0 ? HICF_ENTERING : 0) | (at < 0 ? HICF_LEAVING : 0);
                notify(tb, TBN_HOTITEMCHANGE, &note.hdr);
            }
        }
        relay_to_tooltip(tb, msg, w, l);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (tb->pressed >= 0 && tb->pressed < tb->count) {
            tb->buttons[tb->pressed].b.fsState &= (BYTE)~TBSTATE_PRESSED;
            InvalidateRect(h, &tb->buttons[tb->pressed].rect, FALSE);
        }
        tb->pressed = -1;
        return 0;
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

BOOL cc_register_toolbar(HINSTANCE instance) {
    WNDCLASSEXW wc;
    wc.cbSize = sizeof wc;
    wc.style = CS_GLOBALCLASS | CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = toolbar_proc;
    wc.cbClsExtra = 0;
    wc.cbWndExtra = sizeof(void *);
    wc.hInstance = instance;
    wc.hIcon = NULL;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszMenuName = NULL;
    wc.lpszClassName = TOOLBARCLASSNAMEW;
    wc.hIconSm = NULL;
    return RegisterClassExW(&wc) != 0;
}

HWND WINAPI CreateToolbarEx(HWND hwnd, DWORD ws, UINT wID, int nBitmaps, HINSTANCE hBMInst, UINT_PTR wBMID,
                            const TBBUTTON *lpButtons, int iNumButtons, int dxButton, int dyButton,
                            int dxBitmap, int dyBitmap, UINT uStructSize) {
    HWND bar = CreateWindowExW(0, TOOLBARCLASSNAMEW, NULL, ws | WS_CHILD, 0, 0, 100, 30, hwnd,
                               (HMENU)(UINT_PTR)wID, cc_instance, NULL);
    if (bar == NULL) {
        return NULL;
    }
    SendMessageW(bar, TB_BUTTONSTRUCTSIZE, (WPARAM)uStructSize, 0);
    if (dxBitmap > 0 || dyBitmap > 0) {
        SendMessageW(bar, TB_SETBITMAPSIZE, 0, MAKELPARAM(dxBitmap, dyBitmap));
    }
    if (dxButton > 0 || dyButton > 0) {
        SendMessageW(bar, TB_SETBUTTONSIZE, 0, MAKELPARAM(dxButton, dyButton));
    }
    if (hBMInst != NULL || wBMID != 0) {
        TBADDBITMAP tbab;
        tbab.hInst = hBMInst;
        tbab.nID = wBMID;
        SendMessageW(bar, TB_ADDBITMAP, (WPARAM)nBitmaps, (LPARAM)&tbab);
    }
    if (lpButtons != NULL && iNumButtons > 0) {
        SendMessageW(bar, TB_ADDBUTTONSW, (WPARAM)iNumButtons, (LPARAM)lpButtons);
    }
    SendMessageW(bar, TB_AUTOSIZE, 0, 0);
    if ((ws & CCS_NORESIZE) == 0 && hwnd != NULL) {
        RECT pr, br;
        if (GetClientRect(hwnd, &pr) && GetWindowRect(bar, &br)) {
            SetWindowPos(bar, NULL, 0, 0, pr.right - pr.left, br.bottom - br.top,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    return bar;
}
