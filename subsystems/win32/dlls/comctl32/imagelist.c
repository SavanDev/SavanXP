/*
 * imagelist.c -- the image lists comctl32 builds for toolbars and their
 * buttons (WIN32_WORDPAD_ROADMAP.md, WP8b), as Windows XP's comctl32.dll
 * version 5 answered and drew them, measured by fixtures/commctrl.
 *
 * An image is a device bitmap of the list's size plus, when the list was
 * made with ILC_MASK, a monochrome mask: white where the image shows, black
 * where the destination is kept. Drawing keeps the classic order, mask with
 * SRCAND then image with SRCPAINT, so what lands is what XP drew.
 */
#include "comctl32_private.h"

typedef struct il_entry {
    HBITMAP image;
    HBITMAP mask; /* NULL when the list has no mask */
} il_entry;

struct HIMAGELIST__ {
    int cx;
    int cy;
    UINT flags;
    int grow;
    int count;
    int capacity;
    il_entry *entries;
    COLORREF bk;
    int overlay[4];
};

static HDC screen_dc(void) {
    return GetDC(NULL);
}

/* Copies the cx x cy piece at (sx, sy) of source into a new bitmap of the
 * display's depth. */
static HBITMAP copy_piece(HDC screen, HBITMAP source, int sx, int sy, int cx, int cy) {
    HDC src = CreateCompatibleDC(screen);
    HDC dst = CreateCompatibleDC(screen);
    HGDIOBJ old_src = SelectObject(src, source);
    HBITMAP out = CreateCompatibleBitmap(screen, cx, cy);
    HGDIOBJ old_dst = SelectObject(dst, out);
    BitBlt(dst, 0, 0, cx, cy, src, sx, sy, SRCCOPY);
    SelectObject(dst, old_dst);
    SelectObject(src, old_src);
    DeleteDC(dst);
    DeleteDC(src);
    return out;
}

/* A monochrome mask from the image's pixels, in the convention SRCAND
 * expects: white (1) keeps the destination where the pixel is
 * `transparent`, black (0) clears it so the image can be ORed in. Rows are
 * top-down and padded to a WORD, as CreateBitmap reads them. With
 * `blacken`, the transparent pixels of the image itself turn black, as
 * ImageList_AddMasked leaves them, so SRCPAINT adds nothing there. */
static HBITMAP make_mask(HDC screen, HBITMAP image, int cx, int cy, COLORREF transparent, int blacken) {
    const int stride = ((cx + 15) / 16) * 2;
    unsigned char *bits = (unsigned char *)cc_alloc((unsigned)stride * (unsigned)cy);
    if (bits == 0) {
        return NULL;
    }
    HDC src = CreateCompatibleDC(screen);
    HGDIOBJ old = SelectObject(src, image);
    for (int y = 0; y < cy; ++y) {
        unsigned char *row = bits + (unsigned)y * (unsigned)stride;
        for (int x = 0; x < cx; ++x) {
            const COLORREF c = GetPixel(src, x, y) & 0xffffffu;
            if (c == (transparent & 0xffffffu)) {
                row[x / 8] |= (unsigned char)(0x80u >> (x % 8));
                if (blacken) {
                    SetPixel(src, x, y, 0);
                }
            }
        }
    }
    SelectObject(src, old);
    DeleteDC(src);
    HBITMAP mask = CreateBitmap(cx, cy, 1, 1, bits);
    cc_free(bits);
    return mask;
}

static int entry_count(const HIMAGELIST list) {
    return list != 0 ? list->count : 0;
}

static int ensure_room(HIMAGELIST list, int extra) {
    if (list->count + extra <= list->capacity) {
        return 1;
    }
    int capacity = list->capacity;
    while (capacity < list->count + extra) {
        capacity += list->grow > 0 ? list->grow : 4;
    }
    il_entry *grown = (il_entry *)cc_alloc((unsigned)capacity * sizeof *grown);
    if (grown == 0) {
        return 0;
    }
    for (int i = 0; i < list->count; ++i) {
        grown[i] = list->entries[i];
    }
    cc_free(list->entries);
    list->entries = grown;
    list->capacity = capacity;
    return 1;
}

static void free_entry(il_entry *e) {
    if (e->image != NULL) {
        DeleteObject(e->image);
    }
    if (e->mask != NULL) {
        DeleteObject(e->mask);
    }
    e->image = NULL;
    e->mask = NULL;
}

HIMAGELIST WINAPI ImageList_Create(int cx, int cy, UINT flags, int cInitial, int cGrow) {
    if (cx <= 0 || cy <= 0) {
        return NULL;
    }
    HIMAGELIST list = (HIMAGELIST)cc_alloc(sizeof *list);
    if (list == 0) {
        return NULL;
    }
    list->cx = cx;
    list->cy = cy;
    list->flags = flags;
    list->grow = cGrow;
    list->bk = 0xffffffffu; /* CLR_NONE */
    for (int i = 0; i < 4; ++i) {
        list->overlay[i] = -1;
    }
    if (cInitial > 0) {
        list->entries = (il_entry *)cc_alloc((unsigned)cInitial * sizeof *list->entries);
        if (list->entries == 0) {
            cc_free(list);
            return NULL;
        }
        for (int i = 0; i < cInitial; ++i) {
            list->entries[i].image = NULL;
            list->entries[i].mask = NULL;
        }
        list->capacity = cInitial;
    }
    return list;
}

BOOL WINAPI ImageList_Destroy(HIMAGELIST himl) {
    if (himl == 0) {
        return FALSE;
    }
    for (int i = 0; i < himl->count; ++i) {
        free_entry(&himl->entries[i]);
    }
    cc_free(himl->entries);
    cc_free(himl);
    return TRUE;
}

int WINAPI ImageList_GetImageCount(HIMAGELIST himl) {
    return entry_count(himl);
}

DWORD WINAPI ImageList_GetFlags(HIMAGELIST himl) {
    return himl != 0 ? himl->flags : 0;
}

/* Adds every cx-wide piece of the strip, as Windows XP does. */
int WINAPI ImageList_Add(HIMAGELIST himl, HBITMAP hbmImage, HBITMAP hbmMask) {
    if (himl == 0 || hbmImage == NULL) {
        return -1;
    }
    BITMAP bm;
    if (GetObjectW(hbmImage, sizeof bm, &bm) == 0) {
        return -1;
    }
    const int pieces = bm.bmWidth / himl->cx;
    if (pieces <= 0) {
        return -1;
    }
    if (!ensure_room(himl, pieces)) {
        return -1;
    }
    HDC screen = screen_dc();
    const int first = himl->count;
    for (int p = 0; p < pieces; ++p) {
        il_entry *e = &himl->entries[himl->count];
        e->image = copy_piece(screen, hbmImage, p * himl->cx, 0, himl->cx, himl->cy);
        e->mask = NULL;
        if (hbmMask != NULL) {
            e->mask = copy_piece(screen, hbmMask, p * himl->cx, 0, himl->cx, himl->cy);
        } else if ((himl->flags & ILC_MASK) != 0) {
            e->mask = make_mask(screen, e->image, himl->cx, himl->cy, himl->bk, 0);
        }
        ++himl->count;
    }
    ReleaseDC(NULL, screen);
    return first;
}

int WINAPI ImageList_AddMasked(HIMAGELIST himl, HBITMAP hbmImage, COLORREF crMask) {
    if (himl == 0 || hbmImage == NULL) {
        return -1;
    }
    BITMAP bm;
    if (GetObjectW(hbmImage, sizeof bm, &bm) == 0) {
        return -1;
    }
    const int pieces = bm.bmWidth / himl->cx;
    if (pieces <= 0) {
        return -1;
    }
    if (!ensure_room(himl, pieces)) {
        return -1;
    }
    HDC screen = screen_dc();
    const int first = himl->count;
    for (int p = 0; p < pieces; ++p) {
        il_entry *e = &himl->entries[himl->count];
        e->image = copy_piece(screen, hbmImage, p * himl->cx, 0, himl->cx, himl->cy);
        e->mask = make_mask(screen, e->image, himl->cx, himl->cy, crMask, 1);
        ++himl->count;
    }
    ReleaseDC(NULL, screen);
    return first;
}

BOOL WINAPI ImageList_Replace(HIMAGELIST himl, int i, HBITMAP hbmImage, HBITMAP hbmMask) {
    if (himl == 0 || i < 0 || i >= himl->count || hbmImage == NULL) {
        return FALSE;
    }
    HDC screen = screen_dc();
    il_entry *e = &himl->entries[i];
    free_entry(e);
    e->image = copy_piece(screen, hbmImage, 0, 0, himl->cx, himl->cy);
    e->mask = hbmMask != NULL ? copy_piece(screen, hbmMask, 0, 0, himl->cx, himl->cy) : NULL;
    ReleaseDC(NULL, screen);
    return TRUE;
}

int WINAPI ImageList_ReplaceIcon(HIMAGELIST himl, int i, HICON hicon) {
    (void)himl;
    (void)i;
    (void)hicon;
    /* Drawing an icon into a bitmap needs DrawIcon, which SSW has not. */
    return -1;
}

BOOL WINAPI ImageList_Remove(HIMAGELIST himl, int i) {
    if (himl == 0) {
        return FALSE;
    }
    if (i == -1) {
        for (int k = 0; k < himl->count; ++k) {
            free_entry(&himl->entries[k]);
        }
        himl->count = 0;
        return TRUE;
    }
    if (i < 0 || i >= himl->count) {
        return FALSE;
    }
    free_entry(&himl->entries[i]);
    for (int k = i; k + 1 < himl->count; ++k) {
        himl->entries[k] = himl->entries[k + 1];
    }
    --himl->count;
    return TRUE;
}

COLORREF WINAPI ImageList_SetBkColor(HIMAGELIST himl, COLORREF clrBk) {
    if (himl == 0) {
        return 0xffffffffu;
    }
    const COLORREF old = himl->bk;
    himl->bk = clrBk;
    return old;
}

COLORREF WINAPI ImageList_GetBkColor(HIMAGELIST himl) {
    return himl != 0 ? himl->bk : 0xffffffffu;
}

static BOOL draw_entry(HIMAGELIST himl, int i, HDC hdc, int x, int y, COLORREF rgbBk, COLORREF rgbFg, UINT fStyle) {
    if (himl == 0 || hdc == 0 || i < 0 || i >= himl->count) {
        return FALSE;
    }
    const il_entry *e = &himl->entries[i];
    HDC src = CreateCompatibleDC(hdc);
    if ((fStyle & ILD_MASK) != 0) {
        HGDIOBJ old = SelectObject(src, e->mask != NULL ? e->mask : e->image);
        BitBlt(hdc, x, y, himl->cx, himl->cy, src, 0, 0, SRCCOPY);
        SelectObject(src, old);
    } else if (e->mask != NULL &&
               ((fStyle & ILD_TRANSPARENT) != 0 || (rgbBk == 0xffffffffu ? himl->bk : rgbBk) == 0xffffffffu)) {
        /* ILD_TRANSPARENT, or a normal draw whose background is CLR_NONE:
         * Windows draws both through the mask. */
        HGDIOBJ old = SelectObject(src, e->mask);
        BitBlt(hdc, x, y, himl->cx, himl->cy, src, 0, 0, SRCAND);
        SelectObject(src, e->image);
        BitBlt(hdc, x, y, himl->cx, himl->cy, src, 0, 0, SRCPAINT);
        SelectObject(src, old);
    } else {
        const COLORREF back = rgbBk == 0xffffffffu ? himl->bk : rgbBk;
        if (back != 0xffffffffu) {
            RECT r = {x, y, x + himl->cx, y + himl->cy};
            HBRUSH b = CreateSolidBrush(back);
            FillRect(hdc, &r, b);
            DeleteObject(b);
        }
        HGDIOBJ old = SelectObject(src, e->image);
        BitBlt(hdc, x, y, himl->cx, himl->cy, src, 0, 0, SRCCOPY);
        SelectObject(src, old);
    }
    DeleteDC(src);
    (void)rgbFg;
    return TRUE;
}

BOOL WINAPI ImageList_Draw(HIMAGELIST himl, int i, HDC hdc, int x, int y, UINT fStyle) {
    return draw_entry(himl, i, hdc, x, y, 0xffffffffu, 0, fStyle);
}

BOOL WINAPI ImageList_DrawEx(HIMAGELIST himl, int i, HDC hdc, int x, int y, int dx, int dy, COLORREF rgbBk,
                             COLORREF rgbFg, UINT fStyle) {
    (void)dx;
    (void)dy;
    return draw_entry(himl, i, hdc, x, y, rgbBk, rgbFg, fStyle);
}

BOOL WINAPI ImageList_GetIconSize(HIMAGELIST himl, int *cx, int *cy) {
    if (himl == 0) {
        return FALSE;
    }
    if (cx != 0) {
        *cx = himl->cx;
    }
    if (cy != 0) {
        *cy = himl->cy;
    }
    return TRUE;
}

BOOL WINAPI ImageList_SetIconSize(HIMAGELIST himl, int cx, int cy) {
    if (himl == 0 || cx <= 0 || cy <= 0) {
        return FALSE;
    }
    /* Windows XP's version 5 rebuilds the list's bitmaps for the new size
     * and the images do not survive: its list is empty afterwards. */
    if (cx != himl->cx || cy != himl->cy) {
        for (int i = 0; i < himl->count; ++i) {
            free_entry(&himl->entries[i]);
        }
        himl->count = 0;
    }
    himl->cx = cx;
    himl->cy = cy;
    return TRUE;
}

BOOL WINAPI ImageList_GetImageInfo(HIMAGELIST himl, int i, IMAGEINFO *pImageInfo) {
    if (himl == 0 || pImageInfo == 0 || i < 0 || i >= himl->count) {
        return FALSE;
    }
    pImageInfo->hbmImage = himl->entries[i].image;
    pImageInfo->hbmMask = himl->entries[i].mask;
    pImageInfo->Unused1 = 0;
    pImageInfo->Unused2 = 0;
    /* The rect of the image inside the list's strip, as Windows XP answers:
     * the i-th image starts i widths in. */
    pImageInfo->rcImage.left = i * himl->cx;
    pImageInfo->rcImage.top = 0;
    pImageInfo->rcImage.right = (i + 1) * himl->cx;
    pImageInfo->rcImage.bottom = himl->cy;
    return TRUE;
}

HIMAGELIST WINAPI ImageList_Duplicate(HIMAGELIST himl) {
    if (himl == 0) {
        return NULL;
    }
    HIMAGELIST copy = ImageList_Create(himl->cx, himl->cy, himl->flags, himl->count, himl->grow);
    if (copy == 0) {
        return NULL;
    }
    HDC screen = screen_dc();
    for (int i = 0; i < himl->count; ++i) {
        const il_entry *from = &himl->entries[i];
        il_entry *to = &copy->entries[i];
        to->image = copy_piece(screen, from->image, 0, 0, himl->cx, himl->cy);
        to->mask = from->mask != NULL ? copy_piece(screen, from->mask, 0, 0, himl->cx, himl->cy) : NULL;
        ++copy->count;
    }
    ReleaseDC(NULL, screen);
    copy->bk = himl->bk;
    return copy;
}

BOOL WINAPI ImageList_SetOverlayImage(HIMAGELIST himl, int iImage, int iOverlay) {
    if (himl == 0 || iOverlay < 1 || iOverlay > 4) {
        return FALSE;
    }
    himl->overlay[iOverlay - 1] = iImage;
    return TRUE;
}
