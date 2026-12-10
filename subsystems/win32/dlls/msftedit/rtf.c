/*
 * rtf.c -- The RichEdit control's RTF (WP7c): the reader EM_STREAMIN and a
 * paste use, and the writer EM_STREAMOUT and a copy use, each as Windows
 * XP's msftedit.dll answered fixtures/richstream.
 *
 * The reader takes the text, the character formats (fonts from the font
 * table, sizes, colours from the colour table, the effects WordPad sets)
 * and the paragraph formats (alignment, indents, tab stops, spacing, a
 * bullet), and skips every group it does not know. A picture is dropped
 * and an object shows its \result, as Windows XP's control does when no
 * callback gives it a storage for them (WP9 measured it). The writer writes what the reader
 * reads back: the fonts and colours the range uses, in the order it uses
 * them, then each paragraph and each run with what changes from the one
 * before, in Windows XP's order. See docs/userland/WIN32.md, "Streams and
 * RTF".
 */
#include "msftedit_private.h"

DECLSPEC_IMPORT LCID WINAPI GetUserDefaultLCID(void);

/* What a stream that is not RTF, or is empty, leaves in dwError, and what a
 * document cut short leaves: HRESULT_FROM_WIN32(ERROR_HANDLE_EOF). */
#define RTF_ERROR_NOT_RTF ((DWORD)-16)
#define RTF_ERROR_EOF 0x80070026u
#define RTF_READ_SIZE 4092
#define ANSI_CODE_PAGE 1252
#define MAX_DEPTH 128
#define FACE_SIZE 32
/* What \plain and a document's font table make the size: 12 points. */
#define PLAIN_HEIGHT 240
/* The version Windows XP's control writes in \generator. */
static const char k_generator[] = "{\\*\\generator Msftedit 5.41.15.1515;}";

static void zero_bytes(void *p, u32 n) {
    unsigned char *b = p;
    for (u32 i = 0; i < n; ++i) {
        b[i] = 0;
    }
}

static void copy_bytes(void *to, const void *from, u32 n) {
    unsigned char *t = to;
    const unsigned char *f = from;
    for (u32 i = 0; i < n; ++i) {
        t[i] = f[i];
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

static int same_word(const char *a, const char *b) {
    while (*a != 0 && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

/* A byte of Windows-1252 as a character, and back ('?' and *ok = 0 when
 * the character has no byte). */
static WCHAR from_ansi(unsigned char c) {
    WCHAR w = c;
    if (c >= 0x80) {
        MultiByteToWideChar(ANSI_CODE_PAGE, 0, (const char *)&c, 1, &w, 1);
    }
    return w;
}

static unsigned char to_ansi(WCHAR c, int *ok) {
    if (c < 0x80) {
        *ok = 1;
        return (unsigned char)c;
    }
    char b = '?';
    BOOL used = FALSE;
    const int n = WideCharToMultiByte(ANSI_CODE_PAGE, 0, &c, 1, &b, 1, NULL, &used);
    *ok = n == 1 && !used && from_ansi((unsigned char)b) == c;
    return (unsigned char)b;
}

/* The code page of a font's character set, 0 when it has none. */
static int charset_code_page(int charset) {
    static const short k_pages[][2] = {{ANSI_CHARSET, 1252}, {238, 1250}, {204, 1251}, {161, 1253}, {162, 1254},
                                       {177, 1255},          {178, 1256}, {186, 1257}, {163, 1258}, {222, 874},
                                       {128, 932},           {134, 936},  {129, 949},  {136, 950}};
    for (unsigned i = 0; i < sizeof k_pages / sizeof k_pages[0]; ++i) {
        if (k_pages[i][0] == charset) {
            return k_pages[i][1];
        }
    }
    return 0;
}

/* What a document read whole leaves the control writing in its header:
 * the code page \ansicpg gave, or else its default font's, and \deflang. */
void rich_rtf_take_document(rich *r, const rtf_text *t) {
    r->doc_codepage = t->codepage != 0 ? t->codepage : charset_code_page(t->deff_charset);
    r->doc_deflang = t->deflang;
}

void rich_reset_document(rich *r) {
    r->doc_codepage = ANSI_CODE_PAGE;
    r->doc_deflang = (int)(GetUserDefaultLCID() & 0xffff);
}

/* ---- The reader ---------------------------------------------------------------------------- */

enum { DEST_TEXT, DEST_SKIP, DEST_FONTTBL, DEST_COLORTBL, DEST_PN, DEST_OBJECT };

typedef struct rtf_font {
    int number;
    WCHAR face[FACE_SIZE];
    int face_length;
    int charset; /* -1: none given, DEFAULT_CHARSET */
    int family;
    int pitch;
} rtf_font;

typedef struct rtf_state {
    CHARFORMAT2W cf;
    PARAFORMAT2 pf;
    int li; /* \li and \fi as the RTF has them */
    int fi;
    int sl;
    int slmult;
    int tab_kind;
    int tab_leader;
    int dest;
    int uc;
    int pn_owner; /* DEST_PN: the depth whose paragraph the \pn group sets */
} rtf_state;

typedef struct reader {
    rich *r;
    EDITSTREAM *es;
    BYTE buffer[RTF_READ_SIZE];
    int pos;
    int count;
    int ended;     /* the stream gave nothing more, or failed */
    int peeked;    /* a byte put back, or -1 */
    rtf_text *out;
    rtf_state stack[MAX_DEPTH];
    int depth;      /* groups open; stack[depth] is the current state */
    int extra;      /* groups open past MAX_DEPTH */
    int done;       /* the document's group closed */
    int ignorable;  /* \* came: the next word names a destination to skip */
    int skip_chars; /* \u's fallback still to skip */
    rtf_font *fonts;
    int font_count;
    int font_capacity;
    COLORREF colors[256];
    int color_auto[256];
    int color_count;
    int color_red, color_green, color_blue, color_seen;
    int deff;
    int last_cf_index;
    CHARFORMAT2W last_cf;
    int last_pf_index;
    PARAFORMAT2 last_pf;
} reader;

static int next_byte(reader *d) {
    if (d->peeked >= 0) {
        const int c = d->peeked;
        d->peeked = -1;
        return c;
    }
    if (d->pos < d->count) {
        return d->buffer[d->pos++];
    }
    if (d->ended) {
        return -1;
    }
    LONG got = 0;
    const DWORD error = d->es->pfnCallback(d->es->dwCookie, d->buffer, RTF_READ_SIZE, &got);
    if (error != 0) {
        d->es->dwError = error;
        d->ended = 1;
        return -1;
    }
    if (got <= 0) {
        d->ended = 1;
        return -1;
    }
    d->count = got > RTF_READ_SIZE ? RTF_READ_SIZE : (int)got;
    d->pos = 0;
    return d->buffer[d->pos++];
}

static rtf_state *state(reader *d) {
    return &d->stack[d->depth];
}

static int grow_text(rtf_text *t, int more) {
    if (t->length + more <= t->capacity) {
        return 1;
    }
    int capacity = t->capacity == 0 ? 256 : t->capacity;
    while (capacity < t->length + more) {
        capacity *= 2;
    }
    WCHAR *text = rich_alloc((u32)(capacity + 1) * sizeof(WCHAR));
    WORD *cf = rich_alloc((u32)(capacity + 1) * sizeof(WORD));
    WORD *pf = rich_alloc((u32)(capacity + 1) * sizeof(WORD));
    if (text == 0 || cf == 0 || pf == 0) {
        rich_free(text);
        rich_free(cf);
        rich_free(pf);
        return 0;
    }
    for (int i = 0; i < t->length; ++i) {
        text[i] = t->text[i];
        cf[i] = t->cf[i];
        pf[i] = t->pf[i];
    }
    rich_free(t->text);
    rich_free(t->cf);
    rich_free(t->pf);
    t->text = text;
    t->cf = cf;
    t->pf = pf;
    t->capacity = capacity;
    return 1;
}

void rich_rtf_free(rtf_text *t) {
    rich_free(t->text);
    rich_free(t->cf);
    rich_free(t->pf);
    zero_bytes(t, sizeof *t);
}

/* The current state's formats as table indices, the last ones kept. */
static int current_cf(reader *d) {
    const CHARFORMAT2W *cf = &state(d)->cf;
    if (d->last_cf_index < 0 || !same_bytes(cf, &d->last_cf, sizeof *cf)) {
        d->last_cf_index = rich_intern_cf(d->r, cf);
        copy_bytes(&d->last_cf, cf, sizeof *cf);
    }
    return d->last_cf_index;
}

/* The paragraph format with its line spacing worked out from \sl and
 * \slmult, as the reader's own (rich_intern_rtf_pf). */
static int current_pf(reader *d) {
    const rtf_state *s = state(d);
    PARAFORMAT2 pf;
    copy_bytes(&pf, &s->pf, sizeof pf);
    pf.dxStartIndent = s->li + s->fi;
    pf.dxOffset = -s->fi;
    if (s->sl == 0) {
        pf.bLineSpacingRule = 0;
        pf.dyLineSpacing = 0;
    } else if (s->slmult) {
        pf.bLineSpacingRule = 5;
        pf.dyLineSpacing = s->sl / 12;
    } else if (s->sl > 0) {
        pf.bLineSpacingRule = 3;
        pf.dyLineSpacing = s->sl;
    } else {
        pf.bLineSpacingRule = 4;
        pf.dyLineSpacing = -s->sl;
    }
    if (d->last_pf_index < 0 || !same_bytes(&pf, &d->last_pf, sizeof pf)) {
        d->last_pf_index = rich_intern_rtf_pf(d->r, &pf);
        copy_bytes(&d->last_pf, &pf, sizeof pf);
    }
    return d->last_pf_index;
}

static void put_char(reader *d, WCHAR c) {
    if (state(d)->dest != DEST_TEXT) {
        return;
    }
    rtf_text *t = d->out;
    if (!grow_text(t, 1)) {
        return;
    }
    t->text[t->length] = c;
    t->cf[t->length] = (WORD)current_cf(d);
    t->pf[t->length] = c == '\r' ? (WORD)current_pf(d) : 0;
    ++t->length;
}

static rtf_font *find_font(reader *d, int number) {
    for (int i = 0; i < d->font_count; ++i) {
        if (d->fonts[i].number == number) {
            return &d->fonts[i];
        }
    }
    return 0;
}

static rtf_font *add_font(reader *d, int number) {
    rtf_font *f = find_font(d, number);
    if (f == 0) {
        if (d->font_count == d->font_capacity) {
            const int capacity = d->font_capacity == 0 ? 8 : d->font_capacity * 2;
            rtf_font *grown = rich_alloc((u32)capacity * sizeof(rtf_font));
            if (grown == 0) {
                return 0;
            }
            copy_bytes(grown, d->fonts, (u32)d->font_count * sizeof(rtf_font));
            rich_free(d->fonts);
            d->fonts = grown;
            d->font_capacity = capacity;
        }
        f = &d->fonts[d->font_count++];
    }
    zero_bytes(f, sizeof *f);
    f->number = number;
    f->charset = -1;
    return f;
}

/* The font table entry being read: the last one begun. */
static rtf_font *open_font(reader *d) {
    return d->font_count > 0 ? &d->fonts[d->font_count - 1] : 0;
}

static void use_font(reader *d, CHARFORMAT2W *cf, int number) {
    const rtf_font *f = find_font(d, number);
    if (f == 0) {
        return;
    }
    for (int i = 0; i < FACE_SIZE; ++i) {
        cf->szFaceName[i] = i < f->face_length ? f->face[i] : 0;
    }
    cf->bCharSet = (BYTE)(f->charset < 0 ? DEFAULT_CHARSET : f->charset);
    cf->bPitchAndFamily = (BYTE)(f->family | f->pitch);
}

/* \plain: the document's default font at 12 points, and no effects. */
static void plain(reader *d, CHARFORMAT2W *cf) {
    cf->dwEffects = CFE_AUTOCOLOR | CFE_AUTOBACKCOLOR;
    cf->wWeight = FW_NORMAL;
    cf->yHeight = PLAIN_HEIGHT;
    cf->yOffset = 0;
    cf->crTextColor = 0;
    cf->crBackColor = 0;
    cf->bUnderlineType = CFU_UNDERLINE;
    use_font(d, cf, d->deff);
}

static void push(reader *d) {
    if (d->depth + 1 >= MAX_DEPTH) {
        ++d->extra;
        return;
    }
    copy_bytes(&d->stack[d->depth + 1], &d->stack[d->depth], sizeof(rtf_state));
    ++d->depth;
}

static void pop(reader *d) {
    if (d->extra > 0) {
        --d->extra;
        return;
    }
    const int was = state(d)->dest;
    --d->depth;
    d->skip_chars = 0;
    if (d->depth <= 0) {
        d->depth = 0;
        d->done = 1;
        return;
    }
    if (was == DEST_FONTTBL && state(d)->dest != DEST_FONTTBL) {
        /* With a font table, text starts in its default font at 12 points. */
        plain(d, &state(d)->cf);
    }
    if (was == DEST_COLORTBL && d->color_seen && d->color_count < 256) {
        d->colors[d->color_count] = RGB(d->color_red, d->color_green, d->color_blue);
        d->color_auto[d->color_count++] = 0;
        d->color_seen = 0;
    }
}

static void color_entry_end(reader *d) {
    if (d->color_count < 256) {
        d->colors[d->color_count] = RGB(d->color_red, d->color_green, d->color_blue);
        d->color_auto[d->color_count++] = !d->color_seen;
    }
    d->color_red = d->color_green = d->color_blue = 0;
    d->color_seen = 0;
}

/* A character of text: a byte in the current font's code page, or one \u
 * gave. Symbol fonts keep their byte as the character. */
static void text_byte(reader *d, unsigned char c) {
    rtf_state *s = state(d);
    if (d->skip_chars > 0) {
        --d->skip_chars;
        return;
    }
    if (s->dest == DEST_FONTTBL) {
        rtf_font *f = open_font(d);
        if (f == 0) {
            return;
        }
        if (c == ';') {
            f->face[f->face_length] = 0;
            return;
        }
        if (f->face_length < FACE_SIZE - 1) {
            f->face[f->face_length++] = from_ansi(c);
        }
        return;
    }
    if (s->dest == DEST_COLORTBL) {
        if (c == ';') {
            color_entry_end(d);
        }
        return;
    }
    put_char(d, s->cf.bCharSet == SYMBOL_CHARSET ? (WCHAR)c : from_ansi(c));
}

static void para_mark(reader *d) {
    put_char(d, '\r');
}

static void add_tab(reader *d, int position) {
    rtf_state *s = state(d);
    if (s->pf.cTabCount < MAX_TAB_STOPS) {
        s->pf.rgxTabs[s->pf.cTabCount++] = (LONG)((position & 0x00ffffff) | (s->tab_kind << 24) | (s->tab_leader << 28));
    }
    s->tab_kind = 0;
    s->tab_leader = 0;
}

static void reset_para(reader *d) {
    rtf_state *s = state(d);
    rich_default_pf(&s->pf);
    s->li = 0;
    s->fi = 0;
    s->sl = 0;
    s->slmult = 0;
    s->tab_kind = 0;
    s->tab_leader = 0;
}

static void set_effect(CHARFORMAT2W *cf, DWORD effect, int on) {
    cf->dwEffects = on ? cf->dwEffects | effect : cf->dwEffects & ~effect;
}

static void set_underline(CHARFORMAT2W *cf, int type) {
    set_effect(cf, CFE_UNDERLINE, type != 0);
    cf->bUnderlineType = (BYTE)(type != 0 ? type : CFU_UNDERLINE);
}

/* The destinations whose text is not the document's. */
static int is_skipped_destination(const char *w) {
    static const char *const k_skip[] = {
        "stylesheet", "info",     "pict",      "pntext",    "pntxta",    "pntxtb",   "header",  "headerl",
        "headerr",    "headerf",  "footer",    "footerl",   "footerr",   "footerf",  "footnote", "annotation",
        "xe",         "tc",       "fldinst",   "listtext",  "listtable", "listoverridetable", "rsidtbl",
        "template",   "comment",  "doccomm",   "nonshppict", "shp",      "shpinst",  "themedata", "latentstyles",
        "datastore",  "objdata",  "objclass",  "objname",   "generator", "revtbl",   "filetbl",  "atnid",
        "colorschememapping", "xmlnstbl", "bkmkstart", "bkmkend", "pgdsctbl", "mmathPr", "userprops", 0};
    for (int i = 0; k_skip[i] != 0; ++i) {
        if (same_word(w, k_skip[i])) {
            return 1;
        }
    }
    return 0;
}

static void control_word(reader *d, const char *w, int has_param, int param) {
    rtf_state *s = state(d);
    CHARFORMAT2W *cf = &s->cf;
    PARAFORMAT2 *pf = &s->pf;
    const int on = !has_param || param != 0;
    const int ignorable = d->ignorable;
    d->ignorable = 0;
    if (same_word(w, "bin")) {
        /* Binary data, in any destination: its bytes are not RTF. */
        for (int i = 0; i < param && next_byte(d) >= 0; ++i) {
        }
        return;
    }
    if (s->dest == DEST_SKIP) {
        return;
    }

    /* Destinations. */
    if (same_word(w, "fonttbl")) {
        s->dest = DEST_FONTTBL;
        return;
    }
    if (same_word(w, "colortbl")) {
        s->dest = DEST_COLORTBL;
        d->color_count = 0;
        d->color_seen = 0;
        d->color_red = d->color_green = d->color_blue = 0;
        return;
    }
    if (same_word(w, "pn")) {
        s->pn_owner = d->depth - 1 >= 0 ? d->depth - 1 : 0;
        s->dest = DEST_PN;
        return;
    }
    if (same_word(w, "object")) {
        s->dest = DEST_OBJECT;
        rich_object_found(d->r);
        return;
    }
    if (same_word(w, "result")) {
        if (s->dest == DEST_OBJECT || s->dest == DEST_TEXT) {
            s->dest = DEST_TEXT;
        }
        return;
    }
    if (same_word(w, "pict") && !ignorable) {
        /* Windows XP's control asks for a storage to keep the picture in,
         * and drops it when there is none (rich_object_found). */
        s->dest = DEST_SKIP;
        rich_object_found(d->r);
        return;
    }
    if (ignorable || is_skipped_destination(w)) {
        s->dest = DEST_SKIP;
        return;
    }

    if (s->dest == DEST_FONTTBL) {
        rtf_font *f = open_font(d);
        if (same_word(w, "f")) {
            add_font(d, param);
        } else if (f == 0) {
            return;
        } else if (same_word(w, "fnil")) {
            f->family = FF_DONTCARE;
        } else if (same_word(w, "froman")) {
            f->family = FF_ROMAN;
        } else if (same_word(w, "fswiss")) {
            f->family = FF_SWISS;
        } else if (same_word(w, "fmodern")) {
            f->family = FF_MODERN;
        } else if (same_word(w, "fscript")) {
            f->family = FF_SCRIPT;
        } else if (same_word(w, "fdecor")) {
            f->family = FF_DECORATIVE;
        } else if (same_word(w, "fprq")) {
            f->pitch = param & 3;
        } else if (same_word(w, "fcharset")) {
            f->charset = param & 0xff;
        }
        return;
    }
    if (s->dest == DEST_COLORTBL) {
        if (same_word(w, "red")) {
            d->color_red = param & 0xff;
            d->color_seen = 1;
        } else if (same_word(w, "green")) {
            d->color_green = param & 0xff;
            d->color_seen = 1;
        } else if (same_word(w, "blue")) {
            d->color_blue = param & 0xff;
            d->color_seen = 1;
        }
        return;
    }
    if (s->dest == DEST_PN) {
        PARAFORMAT2 *owner = &d->stack[s->pn_owner].pf;
        if (same_word(w, "pnlvlblt")) {
            owner->wNumbering = PFN_BULLET;
            owner->wNumberingStart = 1;
        }
        return;
    }

    /* The document. */
    if (same_word(w, "ansicpg")) {
        d->out->codepage = param;
    } else if (same_word(w, "deff")) {
        d->deff = param;
    } else if (same_word(w, "deflang")) {
        d->out->deflang = param;
    } else if (same_word(w, "uc")) {
        s->uc = param < 0 ? 0 : param;
    } else if (same_word(w, "u")) {
        put_char(d, (WCHAR)(param & 0xffff));
        d->skip_chars = s->uc;

        /* Characters. */
    } else if (same_word(w, "par") || same_word(w, "page")) {
        para_mark(d);
    } else if (same_word(w, "line")) {
        put_char(d, 0x000b);
    } else if (same_word(w, "tab")) {
        put_char(d, '\t');
    } else if (same_word(w, "emdash")) {
        put_char(d, 0x2014);
    } else if (same_word(w, "endash")) {
        put_char(d, 0x2013);
    } else if (same_word(w, "bullet")) {
        put_char(d, 0x2022);
    } else if (same_word(w, "lquote")) {
        put_char(d, 0x2018);
    } else if (same_word(w, "rquote")) {
        put_char(d, 0x2019);
    } else if (same_word(w, "ldblquote")) {
        put_char(d, 0x201c);
    } else if (same_word(w, "rdblquote")) {
        put_char(d, 0x201d);

        /* Character formats. */
    } else if (same_word(w, "plain")) {
        plain(d, cf);
    } else if (same_word(w, "b")) {
        set_effect(cf, CFE_BOLD, on);
        cf->wWeight = on ? FW_BOLD : FW_NORMAL;
    } else if (same_word(w, "i")) {
        set_effect(cf, CFE_ITALIC, on);
    } else if (same_word(w, "ul")) {
        set_underline(cf, on ? CFU_UNDERLINE : 0);
    } else if (same_word(w, "ulnone")) {
        set_underline(cf, 0);
    } else if (same_word(w, "ulw")) {
        set_underline(cf, on ? CFU_UNDERLINEWORD : 0);
    } else if (same_word(w, "uldb")) {
        set_underline(cf, on ? CFU_UNDERLINEDOUBLE : 0);
    } else if (same_word(w, "uld")) {
        set_underline(cf, on ? CFU_UNDERLINEDOTTED : 0);
    } else if (same_word(w, "strike")) {
        set_effect(cf, CFE_STRIKEOUT, on);
    } else if (same_word(w, "protect")) {
        set_effect(cf, CFE_PROTECTED, on);
    } else if (same_word(w, "v")) {
        set_effect(cf, CFE_HIDDEN, on);
    } else if (same_word(w, "super")) {
        cf->dwEffects = (cf->dwEffects & ~(DWORD)(CFE_SUBSCRIPT | CFE_SUPERSCRIPT)) | (on ? CFE_SUPERSCRIPT : 0);
    } else if (same_word(w, "sub")) {
        cf->dwEffects = (cf->dwEffects & ~(DWORD)(CFE_SUBSCRIPT | CFE_SUPERSCRIPT)) | (on ? CFE_SUBSCRIPT : 0);
    } else if (same_word(w, "nosupersub")) {
        cf->dwEffects &= ~(DWORD)(CFE_SUBSCRIPT | CFE_SUPERSCRIPT);
    } else if (same_word(w, "f")) {
        use_font(d, cf, param);
    } else if (same_word(w, "fs")) {
        if (param >= 0) {
            cf->yHeight = param * 10;
        }
    } else if (same_word(w, "cf")) {
        if (param <= 0 || param >= d->color_count || d->color_auto[param]) {
            cf->dwEffects |= CFE_AUTOCOLOR;
            cf->crTextColor = 0;
        } else {
            cf->dwEffects &= ~(DWORD)CFE_AUTOCOLOR;
            cf->crTextColor = d->colors[param];
        }
    } else if (same_word(w, "highlight") || same_word(w, "cb")) {
        if (param <= 0 || param >= d->color_count || d->color_auto[param]) {
            cf->dwEffects |= CFE_AUTOBACKCOLOR;
            cf->crBackColor = 0;
        } else {
            cf->dwEffects &= ~(DWORD)CFE_AUTOBACKCOLOR;
            cf->crBackColor = d->colors[param];
        }
    } else if (same_word(w, "lang")) {
        cf->lcid = (LCID)(param & 0xffff);

        /* Paragraph formats. */
    } else if (same_word(w, "pard")) {
        reset_para(d);
    } else if (same_word(w, "ql")) {
        pf->wAlignment = PFA_LEFT;
    } else if (same_word(w, "qc")) {
        pf->wAlignment = PFA_CENTER;
    } else if (same_word(w, "qr")) {
        pf->wAlignment = PFA_RIGHT;
    } else if (same_word(w, "qj")) {
        pf->wAlignment = PFA_JUSTIFY;
    } else if (same_word(w, "li")) {
        s->li = param;
    } else if (same_word(w, "fi")) {
        s->fi = param;
    } else if (same_word(w, "ri")) {
        pf->dxRightIndent = param;
    } else if (same_word(w, "sb")) {
        pf->dySpaceBefore = param;
    } else if (same_word(w, "sa")) {
        pf->dySpaceAfter = param;
    } else if (same_word(w, "sl")) {
        s->sl = param;
    } else if (same_word(w, "slmult")) {
        s->slmult = param != 0;
    } else if (same_word(w, "tqc")) {
        s->tab_kind = 1;
    } else if (same_word(w, "tqr")) {
        s->tab_kind = 2;
    } else if (same_word(w, "tqdec")) {
        s->tab_kind = 3;
    } else if (same_word(w, "tldot")) {
        s->tab_leader = 1;
    } else if (same_word(w, "tlhyph")) {
        s->tab_leader = 2;
    } else if (same_word(w, "tlul")) {
        s->tab_leader = 3;
    } else if (same_word(w, "tlth")) {
        s->tab_leader = 4;
    } else if (same_word(w, "tleq")) {
        s->tab_leader = 5;
    } else if (same_word(w, "tx")) {
        add_tab(d, param);
    }
}

static void control_symbol(reader *d, int c) {
    d->ignorable = c == '*';
    switch (c) {
    case '\\':
    case '{':
    case '}':
        text_byte(d, (unsigned char)c);
        break;
    case '~':
        if (d->skip_chars > 0) {
            --d->skip_chars;
        } else {
            put_char(d, 0x00a0);
        }
        break;
    case '-':
        if (d->skip_chars > 0) {
            --d->skip_chars;
        } else {
            put_char(d, 0x00ad);
        }
        break;
    case '_':
        if (d->skip_chars > 0) {
            --d->skip_chars;
        } else {
            put_char(d, 0x2011);
        }
        break;
    case '\r':
    case '\n':
        para_mark(d);
        break;
    case '\'': {
        int value = 0;
        for (int i = 0; i < 2; ++i) {
            const int h = next_byte(d);
            const int v = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
            if (v < 0) {
                if (h >= 0) {
                    d->peeked = h;
                }
                break;
            }
            value = value * 16 + v;
        }
        text_byte(d, (unsigned char)value);
        break;
    }
    default:
        break;
    }
}

static int is_letter(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* Reads one control word or symbol after its backslash. */
static void control(reader *d) {
    int c = next_byte(d);
    if (c < 0) {
        return;
    }
    if (!is_letter(c)) {
        control_symbol(d, c);
        return;
    }
    char word[32];
    int n = 0;
    while (is_letter(c)) {
        if (n < 31) {
            word[n++] = (char)c;
        }
        c = next_byte(d);
    }
    word[n] = 0;
    int has_param = 0;
    int negative = 0;
    long param = 0;
    if (c == '-') {
        negative = 1;
        c = next_byte(d);
    }
    while (c >= '0' && c <= '9') {
        has_param = 1;
        if (param < 100000000) {
            param = param * 10 + (c - '0');
        }
        c = next_byte(d);
    }
    if (negative) {
        param = -param;
    }
    if (c != ' ' && c >= 0) {
        d->peeked = c;
    }
    control_word(d, word, has_param, (int)param);
}

/* Whether the stream starts as RTF does: "{\rtf". */
static int starts_as_rtf(reader *d) {
    static const char k_start[] = "{\\rtf";
    for (int i = 0; k_start[i] != 0; ++i) {
        const int c = next_byte(d);
        if (c != (unsigned char)k_start[i]) {
            return 0;
        }
    }
    return 1;
}

/* Reads an RTF stream. Read into the selection, its paragraphs start with
 * the format of the paragraph it goes into, less the tab stops, until a
 * \pard (fixtures/richstream, "in selection indented"). */
int rich_rtf_read(rich *r, EDITSTREAM *es, rtf_text *out, int into_selection) {
    zero_bytes(out, sizeof *out);
    out->end_cf = -1;
    out->end_pf = -1;
    reader *d = rich_alloc(sizeof(reader));
    if (d == 0) {
        return 0;
    }
    d->r = r;
    d->es = es;
    d->peeked = -1;
    d->out = out;
    d->last_cf_index = -1;
    d->last_pf_index = -1;
    if (!starts_as_rtf(d)) {
        rich_free(d);
        if (es->dwError == 0) {
            es->dwError = RTF_ERROR_NOT_RTF;
        }
        return 0;
    }
    out->is_rtf = 1;
    d->depth = 1;
    rtf_state *s = state(d);
    copy_bytes(&s->cf, &r->cfs[0].cf, sizeof s->cf);
    s->uc = 1;
    s->dest = DEST_TEXT;
    reset_para(d);
    if (into_selection) {
        const int at = r->anchor < r->caret ? r->anchor : r->caret;
        copy_bytes(&s->pf, &r->pfs[r->pfi[rich_para_end(r, at)]], sizeof s->pf);
        s->pf.cTabCount = 0;
        s->fi = -s->pf.dxOffset;
        s->li = s->pf.dxStartIndent - s->fi;
    }
    /* "{\rtf" is read: its parameter and delimiter follow. */
    int c = next_byte(d);
    while (c >= '0' && c <= '9') {
        c = next_byte(d);
    }
    if (c != ' ' && c >= 0) {
        d->peeked = c;
    }
    while (!d->done) {
        const int c = next_byte(d);
        if (c < 0) {
            if (es->dwError == 0) {
                es->dwError = RTF_ERROR_EOF;
            }
            break;
        }
        if (c == '{') {
            push(d);
            d->skip_chars = 0;
        } else if (c == '}') {
            if (d->depth == 1 && d->extra == 0) {
                d->done = 1;
                break;
            }
            pop(d);
        } else if (c == '\\') {
            control(d);
        } else if (c == '\r' || c == '\n') {
            /* Line breaks in the file are not text. */
        } else {
            d->ignorable = 0;
            text_byte(d, (unsigned char)c);
        }
    }
    out->end_cf = current_cf(d);
    out->end_pf = current_pf(d);
    const rtf_font *deff = find_font(d, d->deff);
    out->deff_charset = deff != 0 ? deff->charset : -1;
    rich_free(d->fonts);
    rich_free(d);
    return 1;
}

/* ---- The writer ---------------------------------------------------------------------------- */

typedef struct writer {
    BYTE *data;
    int length;
    int capacity;
    int failed;
    int need_space; /* a control word was written: text needs a space first */
} writer;

static void put_bytes(writer *o, const char *s, int n) {
    if (o->failed) {
        return;
    }
    if (o->length + n > o->capacity) {
        int capacity = o->capacity == 0 ? 1024 : o->capacity;
        while (capacity < o->length + n) {
            capacity *= 2;
        }
        BYTE *grown = rich_alloc((u32)capacity);
        if (grown == 0) {
            o->failed = 1;
            return;
        }
        copy_bytes(grown, o->data, (u32)o->length);
        rich_free(o->data);
        o->data = grown;
        o->capacity = capacity;
    }
    copy_bytes(o->data + o->length, s, (u32)n);
    o->length += n;
}

static int slen(const char *s) {
    int n = 0;
    while (s[n] != 0) {
        ++n;
    }
    return n;
}

/* Bytes that need no delimiter before them and end any word. */
static void raw(writer *o, const char *s) {
    put_bytes(o, s, slen(s));
    o->need_space = 0;
}

static void number(writer *o, long value) {
    char digits[16];
    int n = 15;
    unsigned long magnitude = value < 0 ? 0ul - (unsigned long)value : (unsigned long)value;
    digits[n] = 0;
    do {
        digits[--n] = (char)('0' + magnitude % 10u);
        magnitude /= 10u;
    } while (magnitude != 0u);
    if (value < 0) {
        digits[--n] = '-';
    }
    put_bytes(o, digits + n, 15 - n);
}

/* A control word, with its parameter unless `param` is NO_PARAM. */
#define NO_PARAM (-0x7fffffffL - 1)
static void word(writer *o, const char *w, long param) {
    put_bytes(o, w, slen(w));
    if (param != NO_PARAM) {
        number(o, param);
    }
    o->need_space = 1;
}

static void literal(writer *o, char c) {
    if (o->need_space) {
        put_bytes(o, " ", 1);
        o->need_space = 0;
    }
    put_bytes(o, &c, 1);
}

static void hex_byte(writer *o, unsigned c) {
    static const char k_hex[] = "0123456789abcdef";
    char s[4] = {'\\', '\'', k_hex[(c >> 4) & 15u], k_hex[c & 15u]};
    put_bytes(o, s, 4);
    o->need_space = 0;
}

/* The fonts and colours a range uses, in the order it uses them. */
typedef struct font_key {
    const WCHAR *face;
    BYTE charset;
    BYTE pitch;
} font_key;

typedef struct tables {
    font_key fonts[256];
    int font_count;
    COLORREF colors[256];
    int color_count;
    int symbol; /* the bullets' font, or -1 */
} tables;

static int same_face(const WCHAR *a, const WCHAR *b) {
    for (int i = 0; i < FACE_SIZE; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
        if (a[i] == 0) {
            return 1;
        }
    }
    return 1;
}

static int font_index(tables *t, const WCHAR *face, BYTE charset, BYTE pitch, int add) {
    for (int i = 0; i < t->font_count; ++i) {
        if (t->fonts[i].charset == charset && t->fonts[i].pitch == pitch && same_face(t->fonts[i].face, face)) {
            return i;
        }
    }
    if (!add || t->font_count == 256) {
        return 0;
    }
    t->fonts[t->font_count].face = face;
    t->fonts[t->font_count].charset = charset;
    t->fonts[t->font_count].pitch = pitch;
    return t->font_count++;
}

static int color_index(tables *t, COLORREF c, int add) {
    for (int i = 0; i < t->color_count; ++i) {
        if (t->colors[i] == c) {
            return i + 1;
        }
    }
    if (!add || t->color_count == 255) {
        return 0;
    }
    t->colors[t->color_count++] = c;
    return t->color_count;
}

static const WCHAR k_symbol_face[] = L"Symbol";

/* What the output says now, so a run writes what changes. */
typedef struct out_state {
    int color;
    int back;
    int lang;
    int underline; /* 0, or the underline type */
    int script;    /* 0, 1 super, 2 sub */
    int bold;
    int italic;
    int strike;
    int protect;
    int hidden;
    int font;
    int size;      /* in twips: two sizes \fs writes alike still differ */
} out_state;

static void run_state(const rich *r, tables *t, const CHARFORMAT2W *cf, out_state *s) {
    (void)r;
    const DWORD e = cf->dwEffects;
    s->color = (e & CFE_AUTOCOLOR) != 0 ? 0 : color_index(t, cf->crTextColor, 0);
    s->back = (e & CFE_AUTOBACKCOLOR) != 0 ? 0 : color_index(t, cf->crBackColor, 0);
    s->lang = (int)(cf->lcid & 0xffff);
    s->underline = (e & CFE_UNDERLINE) != 0 ? (cf->bUnderlineType != 0 ? cf->bUnderlineType : CFU_UNDERLINE) : 0;
    s->script = (e & CFE_SUPERSCRIPT) != 0 ? 1 : (e & CFE_SUBSCRIPT) != 0 ? 2 : 0;
    s->bold = (e & CFE_BOLD) != 0;
    s->italic = (e & CFE_ITALIC) != 0;
    s->strike = (e & CFE_STRIKEOUT) != 0;
    s->protect = (e & CFE_PROTECTED) != 0;
    s->hidden = (e & CFE_HIDDEN) != 0;
    s->font = font_index(t, cf->szFaceName, cf->bCharSet, cf->bPitchAndFamily, 0);
    s->size = (int)cf->yHeight;
}

static const char *underline_word(int type) {
    switch (type) {
    case 0: return "\\ulnone";
    case CFU_UNDERLINEWORD: return "\\ulw";
    case CFU_UNDERLINEDOUBLE: return "\\uldb";
    case CFU_UNDERLINEDOTTED: return "\\uld";
    case 5: return "\\uldash";
    case 6: return "\\uldashd";
    case 7: return "\\uldashdd";
    case 8: return "\\ulwave";
    case 9: return "\\ulth";
    default: return "\\ul";
    }
}

static void toggle(writer *o, int was, int now, const char *on) {
    if (was != now) {
        word(o, on, now ? NO_PARAM : 0);
    }
}

/* Writes what changes from `was` to `now`, in Windows XP's order. */
static void write_run_changes(writer *o, const out_state *was, const out_state *now) {
    if (was->color != now->color) {
        word(o, "\\cf", now->color);
    }
    if (was->back != now->back) {
        word(o, "\\highlight", now->back);
    }
    if (was->lang != now->lang) {
        word(o, "\\lang", now->lang);
    }
    if (was->underline != now->underline) {
        word(o, underline_word(now->underline), NO_PARAM);
    }
    if (was->script != now->script) {
        word(o, now->script == 1 ? "\\super" : now->script == 2 ? "\\sub" : "\\nosupersub", NO_PARAM);
    }
    toggle(o, was->bold, now->bold, "\\b");
    toggle(o, was->italic, now->italic, "\\i");
    toggle(o, was->strike, now->strike, "\\strike");
    toggle(o, was->protect, now->protect, "\\protect");
    toggle(o, was->hidden, now->hidden, "\\v");
    if (was->font != now->font) {
        word(o, "\\f", now->font);
    }
    /* Windows XP compares the twips: 195 after 200 writes \fs20 again
     * (fixtures/richstream, "out indented"). */
    if (was->size != now->size) {
        word(o, "\\fs", (now->size + 5) / 10);
    }
}

/* A bulleted paragraph's bullet as text, for readers without \pn. */
static void write_pntext(writer *o, int symbol) {
    raw(o, "{\\pntext\\f");
    number(o, symbol);
    raw(o, "\\'B7\\tab}");
}

static void write_para(writer *o, const PARAFORMAT2 *pf, int symbol) {
    raw(o, "\\pard");
    o->need_space = 1;
    if (pf->wNumbering == PFN_BULLET) {
        write_pntext(o, symbol);
        raw(o, "{\\*\\pn\\pnlvlblt\\pnf");
        number(o, symbol);
        raw(o, "\\pnindent0{\\pntxtb\\'B7}}");
    }
    if (pf->dxOffset != 0) {
        word(o, "\\fi", -pf->dxOffset);
    }
    if (pf->dxStartIndent + pf->dxOffset != 0) {
        word(o, "\\li", pf->dxStartIndent + pf->dxOffset);
    }
    if (pf->dxRightIndent != 0) {
        word(o, "\\ri", pf->dxRightIndent);
    }
    if (pf->dySpaceBefore != 0) {
        word(o, "\\sb", pf->dySpaceBefore);
    }
    if (pf->dySpaceAfter != 0) {
        word(o, "\\sa", pf->dySpaceAfter);
    }
    switch (pf->bLineSpacingRule) {
    case 1:
    case 2:
        word(o, "\\sl", 0);
        word(o, "\\slmult", 0);
        break;
    case 3:
        word(o, "\\sl", pf->dyLineSpacing);
        word(o, "\\slmult", 0);
        break;
    case 4:
        word(o, "\\sl", -pf->dyLineSpacing);
        word(o, "\\slmult", 0);
        break;
    case 5:
        word(o, "\\sl", pf->dyLineSpacing * 12);
        word(o, "\\slmult", 1);
        break;
    default: break;
    }
    /* The alignment comes after the spacing, as Windows XP writes it. */
    switch (pf->wAlignment) {
    case PFA_CENTER: word(o, "\\qc", NO_PARAM); break;
    case PFA_RIGHT: word(o, "\\qr", NO_PARAM); break;
    case PFA_JUSTIFY: word(o, "\\qj", NO_PARAM); break;
    default: break;
    }
    for (int i = 0; i < pf->cTabCount && i < MAX_TAB_STOPS; ++i) {
        const DWORD tab = (DWORD)pf->rgxTabs[i];
        static const char *const k_kind[4] = {0, "\\tqc", "\\tqr", "\\tqdec"};
        static const char *const k_leader[6] = {0, "\\tldot", "\\tlhyph", "\\tlul", "\\tlth", "\\tleq"};
        const unsigned kind = (tab >> 24) & 15u;
        const unsigned leader = (tab >> 28) & 15u;
        if (kind > 0 && kind < 4) {
            word(o, k_kind[kind], NO_PARAM);
        }
        if (leader > 0 && leader < 6) {
            word(o, k_leader[leader], NO_PARAM);
        }
        word(o, "\\tx", (long)(tab & 0x00ffffffu));
    }
}

/* One character of text in its run's font. */
static void write_char(writer *o, WCHAR c, BYTE charset) {
    static const struct {
        WCHAR c;
        const char *word;
    } k_named[] = {{'\t', "\\tab"},       {0x000b, "\\line"},      {0x2014, "\\emdash"},    {0x2013, "\\endash"},
                   {0x2022, "\\bullet"},  {0x2018, "\\lquote"},    {0x2019, "\\rquote"},    {0x201c, "\\ldblquote"},
                   {0x201d, "\\rdblquote"}};
    for (unsigned i = 0; i < sizeof k_named / sizeof k_named[0]; ++i) {
        if (k_named[i].c == c) {
            word(o, k_named[i].word, NO_PARAM);
            return;
        }
    }
    switch (c) {
    case '\\': raw(o, "\\\\"); return;
    case '{': raw(o, "\\{"); return;
    case '}': raw(o, "\\}"); return;
    case 0x00a0: raw(o, "\\~"); return;
    case 0x00ad: raw(o, "\\-"); return;
    case 0x2011: raw(o, "\\_"); return;
    default: break;
    }
    if (c >= 0x20 && c < 0x80) {
        literal(o, (char)c);
        return;
    }
    if (c < 0x20) {
        hex_byte(o, c);
        return;
    }
    if (charset == SYMBOL_CHARSET && c < 0x100) {
        hex_byte(o, c);
        return;
    }
    int ok = 0;
    const unsigned char b = to_ansi(c, &ok);
    if (ok) {
        hex_byte(o, b);
        return;
    }
    raw(o, "\\u");
    number(o, c > 0x7fff ? (long)c - 0x10000 : (long)c);
    raw(o, "?");
}

static int is_mark(const rich *r, int cp) {
    return cp >= r->length || r->text[cp] == '\r';
}

int rich_rtf_write(rich *r, int a, int b, BYTE **out, int *out_length) {
    *out = 0;
    *out_length = 0;
    if (b > r->length + 1) {
        b = r->length + 1;
    }
    if (a > b) {
        a = b;
    }
    tables *t = rich_alloc(sizeof(tables));
    if (t == 0) {
        return 0;
    }
    t->symbol = -1;
    int has_mark = 0;
    int bullets = 0;
    for (int i = a; i < b; ++i) {
        const CHARFORMAT2W *cf = &r->cfs[r->cfi[i]].cf;
        font_index(t, cf->szFaceName, cf->bCharSet, cf->bPitchAndFamily, 1);
        has_mark |= is_mark(r, i);
    }
    for (int i = a; i < b; ++i) {
        const CHARFORMAT2W *cf = &r->cfs[r->cfi[i]].cf;
        if ((cf->dwEffects & CFE_AUTOCOLOR) == 0) {
            color_index(t, cf->crTextColor, 1);
        }
        if ((cf->dwEffects & CFE_AUTOBACKCOLOR) == 0) {
            color_index(t, cf->crBackColor, 1);
        }
    }
    for (int p = a; p < b;) {
        const int mark = rich_para_end(r, p);
        bullets |= r->pfs[r->pfi[mark]].wNumbering == PFN_BULLET;
        if (mark >= r->length) {
            break;
        }
        p = mark + 1;
    }
    if (bullets) {
        t->symbol = font_index(t, k_symbol_face, SYMBOL_CHARSET, 0, 1);
    }

    writer o;
    zero_bytes(&o, sizeof o);
    raw(&o, "{\\rtf1\\ansi");
    if (r->doc_codepage != 0) {
        raw(&o, "\\ansicpg");
        number(&o, r->doc_codepage);
    }
    raw(&o, "\\deff0");
    if (r->doc_deflang != 0) {
        raw(&o, "\\deflang");
        number(&o, r->doc_deflang);
    }
    raw(&o, "{\\fonttbl");
    for (int i = 0; i < t->font_count; ++i) {
        static const char *const k_family[6] = {"\\fnil", "\\froman", "\\fswiss", "\\fmodern", "\\fscript", "\\fdecor"};
        const font_key *f = &t->fonts[i];
        raw(&o, "{\\f");
        number(&o, i);
        const int family = (f->pitch >> 4) & 15;
        raw(&o, family < 6 ? k_family[family] : "\\fnil");
        if ((f->pitch & 3) != 0) {
            raw(&o, "\\fprq");
            number(&o, f->pitch & 3);
        }
        if (f->charset != DEFAULT_CHARSET) {
            raw(&o, "\\fcharset");
            number(&o, f->charset);
        }
        raw(&o, " ");
        for (int k = 0; k < FACE_SIZE && f->face[k] != 0; ++k) {
            int ok = 0;
            const char c = (char)to_ansi(f->face[k], &ok);
            put_bytes(&o, &c, 1);
        }
        raw(&o, ";}");
    }
    raw(&o, "}\r\n");
    if (t->color_count > 0) {
        raw(&o, "{\\colortbl ;");
        for (int i = 0; i < t->color_count; ++i) {
            raw(&o, "\\red");
            number(&o, GetRValue(t->colors[i]));
            raw(&o, "\\green");
            number(&o, GetGValue(t->colors[i]));
            raw(&o, "\\blue");
            number(&o, GetBValue(t->colors[i]));
            raw(&o, ";");
        }
        raw(&o, "}\r\n");
    }
    if (has_mark) {
        raw(&o, k_generator);
        raw(&o, "\\viewkind4");
    }
    raw(&o, "\\uc1");

    out_state now;
    zero_bytes(&now, sizeof now);
    now.lang = r->doc_deflang;
    now.font = -1;
    now.size = -1;
    int para = -1;
    for (int i = a; i < b; ++i) {
        if (i == a || is_mark(r, i - 1)) {
            const int p = r->pfi[rich_para_end(r, i)];
            if (i == a || p != para) {
                write_para(&o, &r->pfs[p], t->symbol);
            } else if (r->pfs[p].wNumbering == PFN_BULLET) {
                write_pntext(&o, t->symbol);
            }
            para = p;
        }
        const CHARFORMAT2W *cf = &r->cfs[r->cfi[i]].cf;
        out_state run;
        run_state(r, t, cf, &run);
        write_run_changes(&o, &now, &run);
        copy_bytes(&now, &run, sizeof now);
        if (is_mark(r, i)) {
            raw(&o, "\\par\r\n");
        } else {
            write_char(&o, r->text[i], cf->bCharSet);
        }
    }
    raw(&o, "}\r\n");
    put_bytes(&o, "", 1);
    rich_free(t);
    if (o.failed) {
        rich_free(o.data);
        return 0;
    }
    *out = o.data;
    *out_length = o.length;
    return 1;
}
