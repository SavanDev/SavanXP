/*
 * format.c -- The RichEdit control's character and paragraph formats
 * (WP7b), as Windows XP's msftedit.dll answered fixtures/richformat.
 *
 * Character formats live in a table, one entry per different format, and
 * every character (the final paragraph mark too) holds an index into it.
 * Entry 0 is the default format: characters that were never formatted point
 * at it, and SCF_DEFAULT changes it in place, so they change with it.
 * Paragraph formats live in a second table, and each paragraph mark holds
 * its paragraph's index. See docs/userland/WIN32.md, "RichEdit".
 */
#include "msftedit_private.h"

DECLSPEC_IMPORT LCID WINAPI GetUserDefaultLCID(void);

/* What EM_GETCHARFORMAT and EM_GETPARAFORMAT answer for a range where every
 * character or paragraph agrees, and the part of it the first versions of
 * the structures carry. */
#define CF2_MASK 0xfeffffffu
#define CF1_MASK 0xf800003fu
#define PF2_MASK 0xd0fffdffu
#define PF1_MASK 0x8001003fu
/* The dwMask bits that are effects: each copies its dwEffects bit. */
#define CF_EFFECTS 0x44037fffu
/* The wWeight from which a weight is bold. */
#define BOLD_WEIGHT 550
#define FACE_END 90 /* where CHARFORMATW's face ends */

static void copy_bytes(void *to, const void *from, u32 n) {
    unsigned char *t = to;
    const unsigned char *f = from;
    for (u32 i = 0; i < n; ++i) {
        t[i] = f[i];
    }
}

static void zero_bytes(void *p, u32 n) {
    unsigned char *b = p;
    for (u32 i = 0; i < n; ++i) {
        b[i] = 0;
    }
}

static int same_bytes(const void *a, const void *b, u32 n) {
    const unsigned char *x = a;
    const unsigned char *y = b;
    for (u32 i = 0; i < n; ++i) {
        if (x[i] != y[i]) {
            return 0;
        }
    }
    return 1;
}

static int same_face(const WCHAR *a, const WCHAR *b) {
    for (int i = 0; i < 32; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
        if (a[i] == 0) {
            return 1;
        }
    }
    return 1;
}

int rich_twips_to_pixels(int twips) {
    return MulDiv(twips, 96, 1440);
}

/* ---- The tables ------------------------------------------------------------------------- */

/* Windows XP's default before WM_SETFONT: the system font. */
static void default_char_format(CHARFORMAT2W *cf) {
    static const WCHAR k_system[] = L"System";
    zero_bytes(cf, sizeof *cf);
    cf->dwEffects = CFE_AUTOCOLOR | CFE_AUTOBACKCOLOR | CFE_BOLD;
    cf->yHeight = 195;
    cf->bPitchAndFamily = VARIABLE_PITCH | FF_SWISS;
    for (int i = 0; k_system[i] != 0; ++i) {
        cf->szFaceName[i] = k_system[i];
    }
    cf->wWeight = FW_BOLD;
    cf->lcid = GetUserDefaultLCID();
    cf->bUnderlineType = CFU_UNDERLINE;
}

static void default_para_format(PARAFORMAT2 *pf) {
    zero_bytes(pf, sizeof *pf);
    pf->wAlignment = PFA_LEFT;
    pf->sStyle = -1;
    pf->bOutlineLevel = 1;
}

void rich_default_pf(PARAFORMAT2 *pf) {
    default_para_format(pf);
}

int rich_formats_init(rich *r) {
    r->cf_capacity = 8;
    r->cfs = rich_alloc((u32)r->cf_capacity * sizeof(char_format));
    r->pf_capacity = 8;
    r->pfs = rich_alloc((u32)r->pf_capacity * sizeof(PARAFORMAT2));
    if (r->cfs == 0 || r->pfs == 0) {
        return 0;
    }
    default_char_format(&r->cfs[0].cf);
    r->cf_count = 1;
    default_para_format(&r->pfs[0]);
    r->pf_count = 1;
    r->insert_cf = -1;
    return 1;
}

void rich_formats_free(rich *r) {
    for (int i = 0; i < r->cf_count; ++i) {
        if (r->cfs[i].font != NULL) {
            DeleteObject(r->cfs[i].font);
        }
    }
    rich_free(r->cfs);
    rich_free(r->pfs);
    for (int i = 0; i < 4; ++i) {
        if (r->bullets[i].font != NULL) {
            DeleteObject(r->bullets[i].font);
        }
    }
}

/* Forgets a format's font, after the format changed. */
static void unmeasure(char_format *f) {
    if (f->font != NULL) {
        DeleteObject(f->font);
        f->font = NULL;
    }
    f->measured = 0;
}

/* The index of a format equal to cf, added if there is none. The default
 * entry is not shared: a character formatted to look like it stays apart. */
static int intern_cf(rich *r, const CHARFORMAT2W *cf) {
    for (int i = 1; i < r->cf_count; ++i) {
        if (same_bytes(&r->cfs[i].cf, cf, sizeof *cf)) {
            return i;
        }
    }
    if (r->cf_count == 0xffff) {
        return 0;
    }
    if (r->cf_count == r->cf_capacity) {
        const int capacity = r->cf_capacity * 2;
        char_format *grown = rich_alloc((u32)capacity * sizeof(char_format));
        if (grown == 0) {
            return 0;
        }
        copy_bytes(grown, r->cfs, (u32)r->cf_count * sizeof(char_format));
        rich_free(r->cfs);
        r->cfs = grown;
        r->cf_capacity = capacity;
    }
    char_format *f = &r->cfs[r->cf_count];
    zero_bytes(f, sizeof *f);
    copy_bytes(&f->cf, cf, sizeof *cf);
    return r->cf_count++;
}

static int intern_pf(rich *r, const PARAFORMAT2 *pf) {
    for (int i = 0; i < r->pf_count; ++i) {
        if (same_bytes(&r->pfs[i], pf, sizeof *pf)) {
            return i;
        }
    }
    if (r->pf_count == 0xffff) {
        return 0;
    }
    if (r->pf_count == r->pf_capacity) {
        const int capacity = r->pf_capacity * 2;
        PARAFORMAT2 *grown = rich_alloc((u32)capacity * sizeof(PARAFORMAT2));
        if (grown == 0) {
            return 0;
        }
        copy_bytes(grown, r->pfs, (u32)r->pf_count * sizeof(PARAFORMAT2));
        rich_free(r->pfs);
        r->pfs = grown;
        r->pf_capacity = capacity;
    }
    copy_bytes(&r->pfs[r->pf_count], pf, sizeof *pf);
    return r->pf_count++;
}

int rich_intern_cf(rich *r, const CHARFORMAT2W *cf) {
    return intern_cf(r, cf);
}

/* A paragraph format the RTF reader made: kept apart from equal ones the
 * control made, as on Windows XP, whose writer starts a new \pard where a
 * paragraph's format is another one even when it reads the same. The mark
 * is cbSize, which the table does not otherwise use. */
int rich_intern_rtf_pf(rich *r, const PARAFORMAT2 *pf) {
    PARAFORMAT2 marked;
    copy_bytes(&marked, pf, sizeof marked);
    marked.cbSize = 1;
    marked.dwMask = 0;
    return intern_pf(r, &marked);
}

/* ---- Fonts --------------------------------------------------------------------------------- */

void rich_cf_measure(const rich *rc, int index) {
    rich *r = (rich *)rc; /* the font is a cache of the format */
    char_format *f = &r->cfs[index];
    if (f->measured) {
        return;
    }
    LOGFONTW lf;
    zero_bytes(&lf, sizeof lf);
    lf.lfHeight = -rich_twips_to_pixels((int)f->cf.yHeight);
    lf.lfWeight = (LONG)f->cf.wWeight;
    lf.lfItalic = (f->cf.dwEffects & CFE_ITALIC) != 0;
    lf.lfUnderline = (f->cf.dwEffects & CFE_UNDERLINE) != 0;
    lf.lfStrikeOut = (f->cf.dwEffects & CFE_STRIKEOUT) != 0;
    lf.lfCharSet = f->cf.bCharSet;
    lf.lfPitchAndFamily = f->cf.bPitchAndFamily;
    for (int i = 0; i < 31 && f->cf.szFaceName[i] != 0; ++i) {
        lf.lfFaceName[i] = f->cf.szFaceName[i];
    }
    f->font = CreateFontIndirectW(&lf);
    HDC dc = GetDC(NULL);
    HGDIOBJ old = SelectObject(dc, f->font != NULL ? (HGDIOBJ)f->font : GetStockObject(SYSTEM_FONT));
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    f->ascent = (int)tm.tmAscent;
    f->descent = (int)tm.tmDescent;
    if (f->ascent + f->descent <= 0) {
        f->ascent = 1;
    }
    if (!GetCharWidthW(dc, 0, 255, f->widths)) {
        for (int i = 0; i < 256; ++i) {
            f->widths[i] = (int)tm.tmAveCharWidth;
        }
    }
    SelectObject(dc, old);
    ReleaseDC(NULL, dc);
    f->measured = 1;
}

char_format *rich_cf(const rich *r, int cp) {
    if (cp < 0) {
        cp = 0;
    }
    if (cp > r->length) {
        cp = r->length;
    }
    const int index = r->cfi[cp];
    rich_cf_measure(r, index);
    return &r->cfs[index];
}

/* WM_SETFONT: the default format becomes the font's, and so does all the
 * text. */
void rich_set_font_format(rich *r, HFONT font) {
    LOGFONTW lf;
    if (font == NULL || GetObjectW(font, sizeof lf, &lf) == 0) {
        return;
    }
    CHARFORMAT2W *cf = &r->cfs[0].cf;
    HDC dc = GetDC(NULL);
    HGDIOBJ old = SelectObject(dc, font);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(NULL, dc);
    int pixels = (int)lf.lfHeight;
    if (pixels < 0) {
        pixels = -pixels;
    } else if (pixels > 0) {
        pixels -= (int)tm.tmInternalLeading;
    } else {
        pixels = (int)(tm.tmHeight - tm.tmInternalLeading);
    }
    cf->yHeight = MulDiv(pixels, 1440, 96);
    cf->wWeight = (WORD)(lf.lfWeight == 0 ? FW_NORMAL : lf.lfWeight);
    DWORD effects = cf->dwEffects & ~(DWORD)(CFE_BOLD | CFE_ITALIC | CFE_UNDERLINE | CFE_STRIKEOUT);
    effects |= cf->wWeight >= BOLD_WEIGHT ? CFE_BOLD : 0;
    effects |= lf.lfItalic ? CFE_ITALIC : 0;
    effects |= lf.lfUnderline ? CFE_UNDERLINE : 0;
    effects |= lf.lfStrikeOut ? CFE_STRIKEOUT : 0;
    cf->dwEffects = effects;
    cf->bCharSet = lf.lfCharSet;
    cf->bPitchAndFamily = lf.lfPitchAndFamily;
    for (int i = 0; i < 32; ++i) {
        cf->szFaceName[i] = i < 31 ? lf.lfFaceName[i] : 0;
    }
    unmeasure(&r->cfs[0]);
    for (int i = 0; i <= r->length; ++i) {
        r->cfi[i] = 0;
    }
    r->insert_cf = -1;
}

/* The format text typed or put in now takes: a selection's first
 * character's; at a collapsed selection, the format set on it, or the
 * character's before it (the one after it at the start of a paragraph). */
int rich_insert_cf(const rich *r) {
    const int a = r->anchor < r->caret ? r->anchor : r->caret;
    const int b = r->anchor < r->caret ? r->caret : r->anchor;
    if (a != b) {
        return r->cfi[a > r->length ? r->length : a];
    }
    if (r->insert_cf >= 0) {
        return r->insert_cf;
    }
    const int cp = a > r->length ? r->length : a;
    if (cp > 0 && r->text[cp - 1] != '\r') {
        return r->cfi[cp - 1];
    }
    return r->cfi[cp];
}

/* ---- Character formats ------------------------------------------------------------------- */

/* An empty face name is the face GDI gives a font asked for with none:
 * Windows XP's control makes that font and keeps the name it is told, and
 * its family without the pitch (WordPad asks so, its default face's string
 * missing from its resources; fixtures/richformat, "empty face"). */
static void realized_face(CHARFORMAT2W *cf) {
    LOGFONTW lf;
    zero_bytes(&lf, sizeof lf);
    lf.lfHeight = -rich_twips_to_pixels((int)cf->yHeight);
    lf.lfCharSet = cf->bCharSet;
    lf.lfPitchAndFamily = cf->bPitchAndFamily;
    HFONT font = CreateFontIndirectW(&lf);
    HDC dc = GetDC(NULL);
    HGDIOBJ old = SelectObject(dc, font != NULL ? (HGDIOBJ)font : GetStockObject(SYSTEM_FONT));
    if (GetTextFaceW(dc, 32, cf->szFaceName) <= 0) {
        cf->szFaceName[0] = 0;
    }
    TEXTMETRICW tm;
    if (GetTextMetricsW(dc, &tm)) {
        cf->bPitchAndFamily = (BYTE)(tm.tmPitchAndFamily & 0xF0);
    }
    cf->szFaceName[31] = 0;
    SelectObject(dc, old);
    ReleaseDC(NULL, dc);
    if (font != NULL) {
        DeleteObject(font);
    }
}

/* cf with what `in` sets, as far as `mask` allows. */
static void apply_cf(CHARFORMAT2W *cf, const CHARFORMAT2W *in, DWORD mask) {
    cf->dwEffects = (cf->dwEffects & ~(mask & CF_EFFECTS)) | (in->dwEffects & mask & CF_EFFECTS);
    if (mask & CFM_SIZE) {
        cf->yHeight = in->yHeight;
    }
    if (mask & CFM_OFFSET) {
        cf->yOffset = in->yOffset;
    }
    if (mask & CFM_COLOR) {
        cf->crTextColor = in->crTextColor;
    }
    if (mask & CFM_CHARSET) {
        cf->bCharSet = in->bCharSet;
    }
    if (mask & CFM_FACE) {
        cf->bPitchAndFamily = in->bPitchAndFamily;
        for (int i = 0; i < 32; ++i) {
            cf->szFaceName[i] = in->szFaceName[i];
            if (in->szFaceName[i] == 0) {
                for (; i < 32; ++i) {
                    cf->szFaceName[i] = 0;
                }
                break;
            }
        }
        cf->szFaceName[31] = 0;
        if (cf->szFaceName[0] == 0) {
            realized_face(cf);
        }
    }
    if (mask & CFM_WEIGHT) {
        cf->wWeight = in->wWeight;
        if ((mask & CFM_BOLD) == 0) {
            cf->dwEffects = (cf->dwEffects & ~(DWORD)CFE_BOLD) | (in->wWeight >= BOLD_WEIGHT ? CFE_BOLD : 0);
        }
    } else if (mask & CFM_BOLD) {
        cf->wWeight = (in->dwEffects & CFE_BOLD) != 0 ? FW_BOLD : FW_NORMAL;
    }
    if (mask & CFM_SPACING) {
        cf->sSpacing = in->sSpacing;
    }
    if (mask & CFM_BACKCOLOR) {
        cf->crBackColor = in->crBackColor;
    }
    if (mask & CFM_LCID) {
        cf->lcid = in->lcid;
    }
    if (mask & CFM_STYLE) {
        cf->sStyle = in->sStyle;
    }
    if (mask & CFM_KERNING) {
        cf->wKerning = in->wKerning;
    }
    if (mask & CFM_UNDERLINETYPE) {
        cf->bUnderlineType = in->bUnderlineType;
    }
    if (mask & CFM_ANIMATION) {
        cf->bAnimation = in->bAnimation;
    }
    if (mask & CFM_REVAUTHOR) {
        cf->bRevAuthor = in->bRevAuthor;
    }
}

/* The mask bits on which a and b differ. */
static DWORD cf_differences(const CHARFORMAT2W *a, const CHARFORMAT2W *b) {
    DWORD d = (a->dwEffects ^ b->dwEffects) & CF_EFFECTS;
    d |= a->yHeight != b->yHeight ? CFM_SIZE : 0;
    d |= a->yOffset != b->yOffset ? CFM_OFFSET : 0;
    d |= a->crTextColor != b->crTextColor ? CFM_COLOR : 0;
    d |= a->bCharSet != b->bCharSet ? CFM_CHARSET : 0;
    d |= !same_face(a->szFaceName, b->szFaceName) || a->bPitchAndFamily != b->bPitchAndFamily ? CFM_FACE : 0;
    d |= a->wWeight != b->wWeight ? CFM_WEIGHT : 0;
    d |= a->sSpacing != b->sSpacing ? CFM_SPACING : 0;
    d |= a->crBackColor != b->crBackColor ? CFM_BACKCOLOR : 0;
    d |= a->lcid != b->lcid ? CFM_LCID : 0;
    d |= a->sStyle != b->sStyle ? CFM_STYLE : 0;
    d |= a->wKerning != b->wKerning ? CFM_KERNING : 0;
    d |= a->bUnderlineType != b->bUnderlineType ? CFM_UNDERLINETYPE : 0;
    d |= a->bAnimation != b->bAnimation ? CFM_ANIMATION : 0;
    d |= a->bRevAuthor != b->bRevAuthor ? CFM_REVAUTHOR : 0;
    return d;
}

/* Writes cf with `mask` into a structure of `size` bytes: all of a
 * CHARFORMAT2W, or of the first version as much as fits. */
static LRESULT write_cf(CHARFORMAT2W *out, const CHARFORMAT2W *cf, DWORD mask) {
    const UINT size = out->cbSize;
    if (size == sizeof(CHARFORMAT2W)) {
        copy_bytes(out, cf, sizeof *cf);
        out->cbSize = size;
        out->dwMask = mask;
        out->dwEffects &= ~(DWORD)CFE_HIDDEN; /* kept, and written as \v, but not read back */
        return (LRESULT)mask;
    }
    mask &= CF1_MASK;
    CHARFORMAT2W whole;
    copy_bytes(&whole, cf, sizeof whole);
    whole.cbSize = size;
    whole.dwMask = mask;
    whole.dwEffects &= CF1_MASK & CF_EFFECTS & ~(DWORD)CFE_HIDDEN; /* no CFE_AUTOBACKCOLOR in the first version */
    copy_bytes(out, &whole, size < sizeof(CHARFORMATW) ? size : FACE_END);
    return (LRESULT)mask;
}

/* The range a character format change through the selection covers:
 * [*a, *b), the final paragraph mark counted as a character. */
static void selection_range(const rich *r, int *a, int *b) {
    *a = r->anchor < r->caret ? r->anchor : r->caret;
    *b = r->anchor < r->caret ? r->caret : r->anchor;
    if (*b > r->length + 1) {
        *b = r->length + 1;
    }
}

LRESULT rich_get_char_format(rich *r, WPARAM which, CHARFORMAT2W *out) {
    if (out == 0 || out->cbSize == 0) {
        return 0;
    }
    if ((which & SCF_SELECTION) == 0) {
        return write_cf(out, &r->cfs[0].cf, CF2_MASK);
    }
    int a;
    int b;
    selection_range(r, &a, &b);
    if (a == b) {
        return write_cf(out, &r->cfs[rich_insert_cf(r)].cf, CF2_MASK);
    }
    /* The values are the last character's; the mask leaves out what the
     * characters disagree on. */
    const CHARFORMAT2W *last = &r->cfs[r->cfi[b - 1]].cf;
    DWORD differ = 0;
    int seen = r->cfi[b - 1];
    for (int i = a; i < b - 1; ++i) {
        if (r->cfi[i] != seen) {
            differ |= cf_differences(&r->cfs[r->cfi[i]].cf, last);
        }
    }
    return write_cf(out, last, CF2_MASK & ~differ);
}

/* Gives [a, b) the format `in` sets. */
static void format_range(rich *r, int a, int b, const CHARFORMAT2W *in, DWORD mask) {
    for (int i = a; i < b; ++i) {
        const int was = r->cfi[i];
        CHARFORMAT2W cf;
        copy_bytes(&cf, &r->cfs[was].cf, sizeof cf);
        apply_cf(&cf, in, mask);
        r->cfi[i] = (WORD)(same_bytes(&cf, &r->cfs[was].cf, sizeof cf) ? was : intern_cf(r, &cf));
    }
}

/* What a change of formats over [a, b) leaves for undo: the text with its
 * formats before and after. */
static void record_change(rich *r, int a, int b, const WORD *old_cf, const WORD *old_pf) {
    rich_undo_push_formats(r, UNDO_FORMAT, a, b - a, r->text + a, b - a, r->cfi + a, -1, r->pfi + a);
    if (r->undo.count > 0) {
        undo_record *u = &r->undo.records[r->undo.count - 1];
        if (u->removed_cf != 0 && u->removed_pf != 0) {
            for (int i = 0; i < b - a; ++i) {
                u->removed_cf[i] = old_cf[i];
                u->removed_pf[i] = old_pf[i];
            }
        }
        u->sel_anchor = r->anchor;
        u->sel_caret = r->caret;
    }
}

/* Saves [a, b)'s indices before a change; NULL when out of memory. */
static WORD *save_indices(const WORD *from, int a, int b) {
    WORD *saved = rich_alloc((u32)(b - a + 1) * sizeof(WORD));
    if (saved != 0) {
        for (int i = a; i < b; ++i) {
            saved[i - a] = from[i];
        }
    }
    return saved;
}

/* The range SCF_WORD covers at a collapsed selection: the run of one
 * class that holds the character after the caret, without its spaces. */
static void word_range(const rich *r, int cp, int *a, int *b) {
    if (cp >= r->length) {
        *a = *b = cp;
        return;
    }
    const int cls = rich_word_class(r, cp);
    int start = cp;
    while (start > 0 && rich_word_class(r, start - 1) == cls) {
        --start;
    }
    int end = cp + 1;
    while (end < r->length && rich_word_class(r, end) == cls) {
        ++end;
    }
    *a = start;
    *b = end;
}

/* Changes formats over [a, b) as one undoable action. */
static void change_range(rich *r, int a, int b, const CHARFORMAT2W *in, DWORD mask) {
    WORD *old_cf = save_indices(r->cfi, a, b);
    WORD *old_pf = save_indices(r->pfi, a, b);
    format_range(r, a, b, in, mask);
    if (old_cf != 0 && old_pf != 0) {
        record_change(r, a, b, old_cf, old_pf);
    }
    rich_free(old_cf);
    rich_free(old_pf);
    r->modified = 1;
}

/* Whether [a, b) holds anything but paragraph marks: a change confined to
 * them is not a change of the text (EN_CHANGE). */
static int has_text(const rich *r, int a, int b) {
    for (int i = a; i < b && i < r->length; ++i) {
        if (r->text[i] != '\r') {
            return 1;
        }
    }
    return 0;
}

LRESULT rich_set_char_format(rich *r, WPARAM which, const CHARFORMAT2W *in) {
    if (in == 0 || in->cbSize == 0) {
        return 0;
    }
    DWORD mask = in->dwMask;
    if (in->cbSize != sizeof(CHARFORMAT2W)) {
        mask &= CF1_MASK;
        if (in->cbSize < FACE_END) {
            mask &= ~(DWORD)CFM_FACE;
        }
    }
    CHARFORMAT2W whole;
    zero_bytes(&whole, sizeof whole);
    copy_bytes(&whole, in, in->cbSize < sizeof whole ? in->cbSize : sizeof whole);
    if (which == SCF_DEFAULT) {
        apply_cf(&r->cfs[0].cf, &whole, mask);
        unmeasure(&r->cfs[0]);
        return 1;
    }
    if ((which & SCF_ALL) != 0) {
        change_range(r, 0, r->length + 1, &whole, mask);
        r->insert_cf = -1;
        rich_formats_changed(r, FORMATS_CHANGED);
        return 1;
    }
    int a;
    int b;
    selection_range(r, &a, &b);
    if (a == b && (which & SCF_WORD) != 0) {
        word_range(r, a, &a, &b);
    }
    if (a == b) {
        CHARFORMAT2W cf;
        copy_bytes(&cf, &r->cfs[rich_insert_cf(r)].cf, sizeof cf);
        apply_cf(&cf, &whole, mask);
        r->insert_cf = intern_cf(r, &cf);
        rich_formats_changed(r, FORMATS_SELCHANGE);
        return 1;
    }
    change_range(r, a, b, &whole, mask);
    rich_formats_changed(r, FORMATS_SELCHANGE);
    rich_formats_changed(r, has_text(r, a, b) ? FORMATS_CHANGED : FORMATS_LAYOUT);
    return 1;
}

/* ---- Paragraph formats ------------------------------------------------------------------- */

/* The PFM_ bits that are effects, and their wEffects bit. */
static WORD pf_effect_bit(DWORD m) {
    if (m & 0x00ff0000u) {
        return (WORD)(m >> 16);
    }
    if (m == PFM_TABLE) {
        return 0x4000;
    }
    if (m == 0x10000000u) {
        return 0x1000;
    }
    return 0;
}

static DWORD pf_differences(const PARAFORMAT2 *a, const PARAFORMAT2 *b) {
    DWORD d = 0;
    d |= a->dxStartIndent != b->dxStartIndent ? PFM_STARTINDENT : 0;
    d |= a->dxRightIndent != b->dxRightIndent ? PFM_RIGHTINDENT : 0;
    d |= a->dxOffset != b->dxOffset ? PFM_OFFSET : 0;
    d |= a->wAlignment != b->wAlignment ? PFM_ALIGNMENT : 0;
    if (a->cTabCount != b->cTabCount) {
        d |= PFM_TABSTOPS;
    } else {
        for (int i = 0; i < a->cTabCount && i < MAX_TAB_STOPS; ++i) {
            d |= a->rgxTabs[i] != b->rgxTabs[i] ? PFM_TABSTOPS : 0;
        }
    }
    d |= a->wNumbering != b->wNumbering ? PFM_NUMBERING : 0;
    d |= a->dySpaceBefore != b->dySpaceBefore ? PFM_SPACEBEFORE : 0;
    d |= a->dySpaceAfter != b->dySpaceAfter ? PFM_SPACEAFTER : 0;
    d |= a->dyLineSpacing != b->dyLineSpacing || a->bLineSpacingRule != b->bLineSpacingRule ? PFM_LINESPACING : 0;
    d |= a->sStyle != b->sStyle ? PFM_STYLE : 0;
    d |= a->wBorderSpace != b->wBorderSpace || a->wBorderWidth != b->wBorderWidth || a->wBorders != b->wBorders
             ? PFM_BORDER
             : 0;
    d |= a->wShadingWeight != b->wShadingWeight || a->wShadingStyle != b->wShadingStyle ? PFM_SHADING : 0;
    d |= a->wNumberingStyle != b->wNumberingStyle ? PFM_NUMBERINGSTYLE : 0;
    d |= a->wNumberingTab != b->wNumberingTab ? PFM_NUMBERINGTAB : 0;
    d |= a->wNumberingStart != b->wNumberingStart ? PFM_NUMBERINGSTART : 0;
    for (DWORD m = 0x10000; m != 0; m <<= 1) {
        const WORD e = pf_effect_bit(m);
        if (e != 0 && ((a->wEffects ^ b->wEffects) & e) != 0) {
            d |= m;
        }
    }
    return d;
}

/* The paragraph marks of the paragraphs the selection touches: the one at
 * *first to the one at *last. */
static void selected_paragraphs(const rich *r, int *first, int *last) {
    int a = r->anchor < r->caret ? r->anchor : r->caret;
    int b = r->anchor < r->caret ? r->caret : r->anchor;
    if (a > r->length) {
        a = r->length;
    }
    if (b > a) {
        --b; /* the last selected character */
    }
    if (b > r->length) {
        b = r->length;
    }
    *first = rich_para_end(r, a);
    *last = rich_para_end(r, b);
}

LRESULT rich_get_para_format(rich *r, PARAFORMAT2 *out) {
    if (out == 0 || out->cbSize == 0) {
        return 0;
    }
    int first;
    int last;
    selected_paragraphs(r, &first, &last);
    const PARAFORMAT2 *pf = &r->pfs[r->pfi[first]];
    DWORD differ = 0;
    for (int i = first + 1; i <= last; ++i) {
        if (i == r->length || r->text[i] == '\r') {
            if (r->pfi[i] != r->pfi[first]) {
                differ |= pf_differences(&r->pfs[r->pfi[i]], pf);
            }
        }
    }
    const UINT size = out->cbSize;
    DWORD mask = PF2_MASK & ~differ;
    if (size == sizeof(PARAFORMAT2)) {
        copy_bytes(out, pf, sizeof *pf);
    } else {
        mask &= PF1_MASK;
        copy_bytes(out, pf, size < sizeof(PARAFORMAT) ? size : sizeof(PARAFORMAT));
    }
    out->cbSize = size;
    out->dwMask = mask;
    return (LRESULT)mask;
}

static void apply_pf(PARAFORMAT2 *pf, const PARAFORMAT2 *in, DWORD mask) {
    if (mask & PFM_STARTINDENT) {
        pf->dxStartIndent = in->dxStartIndent;
    } else if (mask & PFM_OFFSETINDENT) {
        pf->dxStartIndent += in->dxStartIndent;
        if (pf->dxStartIndent < 0) {
            pf->dxStartIndent = 0;
        }
    }
    if (mask & PFM_RIGHTINDENT) {
        pf->dxRightIndent = in->dxRightIndent;
    }
    if (mask & PFM_OFFSET) {
        pf->dxOffset = in->dxOffset;
    }
    if (mask & PFM_ALIGNMENT) {
        pf->wAlignment = in->wAlignment;
    }
    if (mask & PFM_TABSTOPS) {
        const int n = in->cTabCount > MAX_TAB_STOPS ? MAX_TAB_STOPS : in->cTabCount;
        pf->cTabCount = (SHORT)n;
        for (int i = 0; i < MAX_TAB_STOPS; ++i) {
            pf->rgxTabs[i] = i < n ? in->rgxTabs[i] : 0;
        }
    }
    if (mask & PFM_NUMBERING) {
        pf->wNumbering = in->wNumbering;
    }
    if (mask & PFM_SPACEBEFORE) {
        pf->dySpaceBefore = in->dySpaceBefore;
    }
    if (mask & PFM_SPACEAFTER) {
        pf->dySpaceAfter = in->dySpaceAfter;
    }
    if (mask & PFM_LINESPACING) {
        pf->dyLineSpacing = in->dyLineSpacing;
        pf->bLineSpacingRule = in->bLineSpacingRule;
    }
    if (mask & PFM_STYLE) {
        pf->sStyle = in->sStyle;
    }
    if (mask & PFM_BORDER) {
        pf->wBorderSpace = in->wBorderSpace;
        pf->wBorderWidth = in->wBorderWidth;
        pf->wBorders = in->wBorders;
    }
    if (mask & PFM_SHADING) {
        pf->wShadingWeight = in->wShadingWeight;
        pf->wShadingStyle = in->wShadingStyle;
    }
    if (mask & PFM_NUMBERINGSTYLE) {
        pf->wNumberingStyle = in->wNumberingStyle;
    }
    if (mask & PFM_NUMBERINGTAB) {
        pf->wNumberingTab = in->wNumberingTab;
    }
    if (mask & PFM_NUMBERINGSTART) {
        pf->wNumberingStart = in->wNumberingStart;
    }
    for (DWORD m = 0x10000; m != 0; m <<= 1) {
        const WORD e = pf_effect_bit(m);
        if (e != 0 && (mask & m) != 0) {
            pf->wEffects = (WORD)((pf->wEffects & ~e) | (in->wEffects & e));
        }
    }
}

LRESULT rich_set_para_format(rich *r, const PARAFORMAT2 *in) {
    if (in == 0 || in->cbSize == 0) {
        return 0;
    }
    PARAFORMAT2 whole;
    default_para_format(&whole);
    copy_bytes(&whole, in, in->cbSize < sizeof whole ? in->cbSize : sizeof whole);
    DWORD mask = in->dwMask;
    if (in->cbSize != sizeof(PARAFORMAT2)) {
        mask &= PF1_MASK;
    }
    if ((mask & PFM_TABSTOPS) != 0 && whole.cTabCount < 0) {
        return 0;
    }
    if ((mask & PFM_ALIGNMENT) != 0 && (whole.wAlignment < PFA_LEFT || whole.wAlignment > PFA_JUSTIFY)) {
        rich_formats_changed(r, FORMATS_EN_CHANGE);
        return 0;
    }
    int first;
    int last;
    selected_paragraphs(r, &first, &last);
    int start = first;
    while (start > 0 && r->text[start - 1] != '\r') {
        --start;
    }
    WORD *old_cf = save_indices(r->cfi, start, last + 1);
    WORD *old_pf = save_indices(r->pfi, start, last + 1);
    for (int i = first; i <= last; ++i) {
        if (i == r->length || r->text[i] == '\r') {
            PARAFORMAT2 pf;
            copy_bytes(&pf, &r->pfs[r->pfi[i]], sizeof pf);
            apply_pf(&pf, &whole, mask);
            r->pfi[i] = (WORD)intern_pf(r, &pf);
        }
    }
    if (old_cf != 0 && old_pf != 0) {
        record_change(r, start, last + 1, old_cf, old_pf);
    }
    rich_free(old_cf);
    rich_free(old_pf);
    r->modified = 1;
    rich_formats_changed(r, FORMATS_CHANGED);
    return 1;
}
