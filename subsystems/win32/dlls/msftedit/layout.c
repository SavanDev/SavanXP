/*
 * layout.c -- The RichEdit control's lines: each character measured in its
 * own format's font, paragraphs broken into lines as wide as the formatting
 * rectangle (or EM_SETTARGETDEVICE's width) less their indents, and
 * positions both ways, as Windows XP's msftedit.dll answered
 * fixtures/richedit and fixtures/richformat.
 *
 * A line breaks after a run of spaces or a hyphen, the spaces staying at
 * its end however wide they are; a word wider than the line is broken
 * where it stops fitting. A line is as high as its highest ascent and its
 * deepest descent, the characters sharing one baseline; its paragraph's
 * line spacing stretches it, and the space before and after the paragraph
 * goes into its first and last lines' boxes. Tabs stop at the paragraph's
 * stops, then every half inch. A bullet is Symbol's, and its line holds
 * Symbol's ascent and descent too (see bullet_font).
 */
#include "msftedit_private.h"

/* The default format's line, which scrolling by lines and pages and the
 * caret of an empty control use. */
void rich_measure_font(rich *r) {
    rich_cf_measure(r, 0);
    r->line_height = r->cfs[0].ascent + r->cfs[0].descent;
    if (r->line_height <= 0) {
        r->line_height = 1;
    }
}

static int glyph_width(const rich *r, int cp, WCHAR c) {
    const char_format *f = rich_cf(r, cp);
    if (c < 256) {
        return f->widths[c];
    }
    HDC dc = GetDC(NULL);
    HGDIOBJ old = SelectObject(dc, f->font != NULL ? (HGDIOBJ)f->font : GetStockObject(SYSTEM_FONT));
    int w = 0;
    if (!GetCharWidthW(dc, c, c, &w)) {
        w = f->widths['?'];
    }
    SelectObject(dc, old);
    ReleaseDC(NULL, dc);
    return w;
}

/* The bullet of the paragraph whose first character is cp: Symbol's 0xB7
 * at that character's pixel size, kept for the last few sizes; without
 * Symbol, U+2022 in the character's own font. */
const bullet_font *rich_bullet(const rich *rc, int cp) {
    rich *r = (rich *)rc; /* the fonts are a cache */
    const int cf = r->cfi[cp > r->length ? r->length : cp];
    const char_format *f = rich_cf(r, cp);
    const int pixels = rich_twips_to_pixels((int)f->cf.yHeight);
    for (int i = 0; i < 4; ++i) {
        const bullet_font *b = &r->bullets[i];
        if (b->pixels == pixels && (b->font != NULL || b->cf == cf) && b->glyph != 0) {
            return b;
        }
    }
    if (r->bullets[3].font != NULL) {
        DeleteObject(r->bullets[3].font);
    }
    for (int i = 3; i > 0; --i) {
        r->bullets[i] = r->bullets[i - 1];
    }
    bullet_font *b = &r->bullets[0];
    LOGFONTW lf;
    unsigned char *z = (unsigned char *)&lf;
    for (unsigned i = 0; i < sizeof lf; ++i) {
        z[i] = 0;
    }
    static const WCHAR k_symbol[] = L"Symbol";
    for (int i = 0; k_symbol[i] != 0; ++i) {
        lf.lfFaceName[i] = k_symbol[i];
    }
    lf.lfHeight = -pixels;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = SYMBOL_CHARSET;
    b->pixels = pixels;
    b->cf = cf;
    b->font = CreateFontIndirectW(&lf);
    HDC dc = GetDC(NULL);
    HGDIOBJ old = SelectObject(dc, b->font != NULL ? (HGDIOBJ)b->font : GetStockObject(SYSTEM_FONT));
    WCHAR face[32];
    const int n = GetTextFaceW(dc, 32, face);
    int is_symbol = n == 6;
    for (int i = 0; is_symbol && i < 6; ++i) {
        is_symbol = face[i] == k_symbol[i];
    }
    if (!is_symbol) {
        SelectObject(dc, f->font != NULL ? (HGDIOBJ)f->font : GetStockObject(SYSTEM_FONT));
        if (b->font != NULL) {
            DeleteObject(b->font);
            b->font = NULL;
        }
    }
    b->glyph = is_symbol ? 0xb7 : 0x2022;
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    b->ascent = (int)tm.tmAscent;
    b->descent = (int)tm.tmDescent;
    if (!GetCharWidthW(dc, b->glyph, b->glyph, &b->width)) {
        b->width = (int)tm.tmAveCharWidth;
    }
    SelectObject(dc, old);
    ReleaseDC(NULL, dc);
    return b;
}

/* The next tab stop after x (from the paragraph's zero), in pixels. */
static int next_tab(const PARAFORMAT2 *pf, int x) {
    for (int i = 0; i < pf->cTabCount && i < MAX_TAB_STOPS; ++i) {
        const int stop = rich_twips_to_pixels((int)(pf->rgxTabs[i] & 0x00ffffff));
        if (stop > x) {
            return stop;
        }
    }
    return (x / TAB_WIDTH + 1) * TAB_WIDTH;
}

/* The advance of character cp drawn at x, from the paragraph's zero: a tab
 * goes to the next stop. */
int rich_char_width(const rich *r, int cp, int x, const PARAFORMAT2 *pf) {
    const WCHAR c = r->text[cp];
    if (c == '\t') {
        return next_tab(pf, x) - x;
    }
    if (c == 0x000b) {
        return 0; /* a soft line break (RTF's \line) */
    }
    return glyph_width(r, cp, c);
}

void rich_format_rect(const rich *r, RECT *out) {
    RECT client;
    GetClientRect(r->hwnd, &client);
    out->left = client.left + r->insets.left;
    out->top = client.top + r->insets.top;
    out->right = client.right - r->insets.right;
    out->bottom = client.bottom - r->insets.bottom;
    if (out->right < out->left) {
        out->right = out->left;
    }
    if (out->bottom < out->top) {
        out->bottom = out->top;
    }
}

/* Where the text starts on screen, left of the horizontal scroll. */
int rich_left(const rich *r) {
    RECT f;
    rich_format_rect(r, &f);
    return f.left + ((r->options & ECO_SELECTIONBAR) != 0 ? SELECTION_BAR : 0) - r->scroll_x;
}

static line_info *add_line(rich *r) {
    if (r->line_count == r->line_capacity) {
        const int capacity = r->line_capacity == 0 ? 32 : r->line_capacity * 2;
        line_info *grown = rich_alloc((u32)capacity * sizeof(line_info));
        if (grown == 0) {
            return 0;
        }
        for (int i = 0; i < r->line_count; ++i) {
            grown[i] = r->lines[i];
        }
        rich_free(r->lines);
        r->lines = grown;
        r->line_capacity = capacity;
    }
    line_info *l = &r->lines[r->line_count++];
    l->start = 0;
    l->length = 0;
    l->paragraph_end = 0;
    l->y = 0;
    l->height = 0;
    l->text_top = 0;
    l->ascent = 0;
    l->x = 0;
    l->width = 0;
    l->bullet = 0;
    return l;
}

/* The line's ascent and descent: its characters', the paragraph mark after
 * it included, or the mark's alone when it is empty. */
static void line_metrics(const rich *r, int start, int end, int *ascent, int *descent) {
    *ascent = 0;
    *descent = 0;
    for (int i = start; i <= end && i <= r->length; ++i) {
        const char_format *f = rich_cf(r, i);
        if (f->ascent > *ascent) {
            *ascent = f->ascent;
        }
        if (f->descent > *descent) {
            *descent = f->descent;
        }
    }
}

/* The text's width on a line, without the spaces at its end. */
static int ink_width(const rich *r, int start, int length, int x0, const PARAFORMAT2 *pf) {
    int end = start + length;
    while (end > start && (r->text[end - 1] == ' ' || r->text[end - 1] == '\t')) {
        --end;
    }
    int x = x0;
    for (int i = start; i < end; ++i) {
        x += rich_char_width(r, i, x, pf);
    }
    return x - x0;
}

/* Lays out the paragraph [p, q) (q its mark) from y, as lines no wider than
 * `wrap`. Returns the y after it. */
static int layout_paragraph(rich *r, int p, int q, int wrap, int y) {
    const PARAFORMAT2 *pf = &r->pfs[r->pfi[q]];
    const int start_indent = rich_twips_to_pixels((int)pf->dxStartIndent);
    const int right_indent = rich_twips_to_pixels((int)pf->dxRightIndent);
    const int offset = rich_twips_to_pixels((int)pf->dxOffset);
    const int before = rich_twips_to_pixels((int)pf->dySpaceBefore);
    const int after = rich_twips_to_pixels((int)pf->dySpaceAfter);
    const int bulleted = pf->wNumbering == PFN_BULLET;
    const int first_line = r->line_count;
    int pos = p;
    int first = 1;
    do {
        /* The first line starts at the start indent, the others at the
         * offset from it; a bullet's text starts where the others do. */
        const bullet_font *bullet = first && bulleted ? rich_bullet(r, p) : 0;
        int left = first && !bulleted ? start_indent : start_indent + offset;
        if (bullet != 0 && left < start_indent + bullet->width + bullet->pixels / 4) {
            /* The text starts after the bullet and a quarter of its size. */
            left = start_indent + bullet->width + bullet->pixels / 4;
        }
        if (left < 0) {
            left = 0;
        }
        int limit = r->no_wrap ? 0x7fffffff : wrap - right_indent;
        int x = left;
        int i = pos;
        int last_break = -1; /* where the next line would start */
        int x_at_break = left;
        int soft = 0; /* the line ends at a soft line break */
        while (i < q) {
            const WCHAR c = r->text[i];
            if (c == 0x000b) {
                ++i;
                soft = 1;
                break;
            }
            const int w = rich_char_width(r, i, x, pf);
            if (c == ' ' || c == '\t') {
                x += w;
                ++i;
                last_break = i;
                x_at_break = x;
                continue;
            }
            if (x + w > limit && i > pos) {
                break;
            }
            x += w;
            ++i;
            if (c == '-') {
                last_break = i;
                x_at_break = x;
            }
        }
        int end = i;
        int ends_paragraph = i >= q;
        if (!ends_paragraph && !soft && last_break > pos) {
            end = last_break;
            x = x_at_break;
            ends_paragraph = 0;
        }
        line_info *l = add_line(r);
        if (l == 0) {
            return y;
        }
        l->start = pos;
        l->length = end - pos;
        l->paragraph_end = ends_paragraph;
        l->width = x - left;
        l->bullet = first && bulleted;
        int ascent;
        int descent;
        line_metrics(r, pos, ends_paragraph ? q : end - 1, &ascent, &descent);
        if (bullet != 0) {
            ascent = bullet->ascent > ascent ? bullet->ascent : ascent;
            descent = bullet->descent > descent ? bullet->descent : descent;
        }
        int natural = ascent + descent;
        int height = natural;
        switch (pf->bLineSpacingRule) {
        case 1: height = natural * 3 / 2; break;
        case 2: height = natural * 2; break;
        case 3: {
            const int least = rich_twips_to_pixels((int)pf->dyLineSpacing);
            height = least > natural ? least : natural;
            break;
        }
        case 4: height = rich_twips_to_pixels((int)pf->dyLineSpacing); break;
        case 5: height = natural * (int)pf->dyLineSpacing / 20; break;
        default: break;
        }
        if (height < 1) {
            height = 1;
        }
        l->ascent = ascent;
        l->text_top = (first ? before : 0) + height - natural;
        l->height = height + (first ? before : 0);
        /* Where the text starts: centred or flush right within the line's
         * room, its trailing spaces left out. */
        /* Without wrapping, the window's width still places them. */
        const int room = wrap - right_indent - left;
        const int ink = ink_width(r, pos, end - pos, left, pf);
        l->x = left;
        if (pf->wAlignment == PFA_CENTER) {
            l->x = left + (room - ink) / 2;
        } else if (pf->wAlignment == PFA_RIGHT) {
            l->x = left + room - ink;
        }
        l->y = y;
        y += l->height;
        pos = end;
        first = 0;
    } while (pos < q);
    if (r->line_count > first_line) {
        r->lines[r->line_count - 1].height += after;
        y += after;
    }
    return y;
}

void rich_layout(rich *r) {
    rich_measure_font(r);
    RECT f;
    rich_format_rect(r, &f);
    int wrap = r->target_width > 0 ? r->target_width
                                   : f.right - f.left - ((r->options & ECO_SELECTIONBAR) != 0 ? SELECTION_BAR : 0);
    if (wrap < 1) {
        wrap = 1;
    }
    r->line_count = 0;
    int y = 0;
    int p = 0;
    for (;;) {
        const int q = rich_para_end(r, p);
        y = layout_paragraph(r, p, q, wrap, y);
        if (q >= r->length) {
            break;
        }
        p = q + 1;
    }
    r->content_height = y;
    r->content_width = 0;
    for (int i = 0; i < r->line_count; ++i) {
        const int right = r->lines[i].x + r->lines[i].width;
        if (right > r->content_width) {
            r->content_width = right;
        }
    }
}

/* The line that holds cp: a position where a line wraps belongs to the
 * line it starts. */
int rich_line_of(const rich *r, int cp) {
    if (cp < 0) {
        cp = 0;
    }
    int lo = 0;
    int hi = r->line_count - 1;
    while (lo < hi) {
        const int mid = (lo + hi + 1) / 2;
        if (r->lines[mid].start <= cp) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return lo;
}

/* The line whose box holds y (from the text's top): the first or the last
 * when outside. */
int rich_line_at_y(const rich *r, int y) {
    int lo = 0;
    int hi = r->line_count - 1;
    while (lo < hi) {
        const int mid = (lo + hi + 1) / 2;
        if (r->lines[mid].y <= y) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return lo;
}

static const PARAFORMAT2 *line_pf(const rich *r, const line_info *l) {
    return &r->pfs[r->pfi[rich_para_end(r, l->start)]];
}

/* The x of the boundary after `count` characters of line l, from the
 * formatting rectangle's text left. */
int rich_text_x(const rich *r, const line_info *l, int count) {
    const PARAFORMAT2 *pf = line_pf(r, l);
    int x = l->x;
    /* Tabs are measured from the paragraph's zero, so the advance is too. */
    for (int i = 0; i < count && i < l->length; ++i) {
        x += rich_char_width(r, l->start + i, x, pf);
    }
    return x;
}

void rich_pos_of(const rich *r, int cp, POINT *out) {
    if (cp < 0) {
        cp = 0;
    }
    if (cp > r->length) {
        cp = r->length;
    }
    RECT f;
    rich_format_rect(r, &f);
    const line_info *l = &r->lines[rich_line_of(r, cp)];
    out->x = rich_left(r) + rich_text_x(r, l, cp - l->start);
    out->y = f.top + l->y - r->scroll_y;
}

/* The character position nearest the point: the line under y (the first or
 * last when outside), then the boundary nearest x in it. */
int rich_char_at(const rich *r, int x, int y) {
    RECT f;
    rich_format_rect(r, &f);
    const int ly = y - f.top + r->scroll_y;
    const line_info *l = &r->lines[ly < 0 ? 0 : rich_line_at_y(r, ly)];
    const PARAFORMAT2 *pf = line_pf(r, l);
    const int xx = x - rich_left(r);
    int at = l->x;
    if (xx < at) {
        return l->start;
    }
    for (int i = 0; i < l->length; ++i) {
        const int w = rich_char_width(r, l->start + i, at, pf);
        if (xx < at + w / 2 + (w & 1)) {
            return l->start + i;
        }
        at += w;
    }
    return l->start + l->length;
}
