/*
 * msftedit_private.h -- What the parts of msftedit.dll share: the state of
 * one RICHEDIT50W control, its text (text.c), its lines (layout.c) and its
 * undo (undo.c). Nothing here is exported.
 *
 * The text is kept as Windows XP's RichEdit keeps it: paragraphs end in a
 * single CR, and the document ends in one more paragraph mark that is not
 * part of the text but can be selected (a selection of everything runs to
 * length + 1). See docs/userland/WIN32.md, "RichEdit".
 */
#ifndef SAVANXP_WIN32_MSFTEDIT_PRIVATE_H
#define SAVANXP_WIN32_MSFTEDIT_PRIVATE_H

#include <windows.h>
#include <richedit.h>
#include <richole.h>

typedef unsigned int u32;

__declspec(dllimport) void *WINAPI SxwHeapAllocate(u32 size, u32 zero);
__declspec(dllimport) int WINAPI SxwHeapFree(void *pointer);

/* The default limit, and the one a limit of 0 sets (EM_EXLIMITTEXT). */
#define DEFAULT_LIMIT 32767
#define ZERO_LIMIT 65536
#define DEFAULT_UNDO_LIMIT 100
/* The selection bar's width (ES_SELECTIONBAR), and the formatting
 * rectangle's default inset on the left and right. */
#define SELECTION_BAR 8
#define DEFAULT_INSET 1

/* What the selection bar moves the text right by: SELECTION_BAR, unless
 * EM_SETRECT placed the rectangle. */
#define RICH_SELECTION_BAR(r) (((r)->options & ECO_SELECTIONBAR) != 0 && !(r)->rect_set ? SELECTION_BAR : 0)
/* A tab stop every half inch at 96 dpi. */
#define TAB_WIDTH 48

/* What an undo record undid, as EM_GETUNDONAME names it. */
enum undo_kind { UNDO_UNKNOWN = 0, UNDO_TYPING = 1, UNDO_DELETE = 2, UNDO_DRAGDROP = 3, UNDO_CUT = 4, UNDO_PASTE = 5 };
/* A deletion by Backspace: EM_GETUNDONAME calls it a deletion, and undoing it
 * leaves the caret after what comes back instead of selecting it. */
#define UNDO_BACKSPACE (0x100 | UNDO_DELETE)
#define UNDO_NAME(kind) ((kind) & 0xff)

/* A change of formats only: undone, it selects what it changed. */
#define UNDO_FORMAT (0x200 | UNDO_UNKNOWN)

/* One replacement: at cp, `removed` was taken out and `inserted` put in,
 * each with its characters' formats and paragraph formats. A change of
 * formats (UNDO_FORMAT) has the same text on both sides, and undoing it puts
 * the old indices back in place. `end_pf` is the paragraph
 * format of the paragraph mark after `removed` before the change, which a
 * deletion of paragraph marks overwrites (see rich_splice_formats). */
typedef struct undo_record {
    int kind;
    int group; /* records of one action (a drag that moves text) share it */
    int cp;
    WCHAR *removed;
    WORD *removed_cf;
    WORD *removed_pf;
    int removed_length;
    WCHAR *inserted;
    WORD *inserted_cf;
    WORD *inserted_pf;
    int inserted_length;
    int end_pf;
    int sel_anchor; /* UNDO_FORMAT: the selection it was made on */
    int sel_caret;
} undo_record;

typedef struct undo_stack {
    undo_record *records;
    int count;
    int capacity;
} undo_stack;

/* A line on screen: `length` characters from `start`, trailing spaces
 * included and a paragraph's CR not; `paragraph_end` when a CR or the
 * document's end follows. `y` is the top of its box and `height` the box,
 * the paragraph's spacing included; the text sits `text_top` below `y`
 * with its baseline `ascent` below that. `x` is where its text starts,
 * from the formatting rectangle's left, after indents and alignment. */
typedef struct line_info {
    int start;
    int length;
    int paragraph_end;
    int y;
    int height;
    int text_top;
    int ascent;
    int x;
    int width;
    int bullet; /* the first line of a bulleted paragraph */
} line_info;

/* A bullet: Symbol's 0xB7 at the pixel size of its paragraph's first
 * character, as Windows XP's control draws it; where there is no Symbol,
 * U+2022 in that character's own font, so that the line does not depend on
 * which face would stand in for it. */
typedef struct bullet_font {
    int pixels;
    int cf;        /* the format whose font draws it, without Symbol */
    HFONT font;    /* Symbol, or NULL without it */
    WCHAR glyph;
    int ascent;
    int descent;
    int width;
} bullet_font;

/* A character format and, made the first time it is measured or drawn, its
 * font and widths. */
typedef struct char_format {
    CHARFORMAT2W cf; /* cbSize and dwMask are not used */
    HFONT font;
    int measured;
    int ascent;
    int descent;
    int widths[256];
} char_format;

typedef struct rich {
    HWND hwnd;
    DWORD style;
    int multiline;
    int wants_vscroll; /* WS_VSCROLL was asked for; it is shown only when needed */

    WCHAR *text;
    WORD *cfi; /* each character's format, the final paragraph mark's last */
    WORD *pfi; /* on each paragraph mark, its paragraph's format */
    int length;
    int capacity;

    char_format *cfs; /* [0] is the default format (SCF_DEFAULT) */
    int cf_count;
    int cf_capacity;
    PARAFORMAT2 *pfs; /* [0] is the default paragraph format */
    int pf_count;
    int pf_capacity;
    int insert_cf; /* the collapsed selection's own format, -1 for none */
    int target_width; /* EM_SETTARGETDEVICE's line width in pixels, 0 for the window's */
    bullet_font bullets[4]; /* the sizes bullets were last drawn at */
    int limit;
    int modified;

    int anchor; /* the selection runs from anchor to caret */
    int caret;
    int hidden_selection;

    DWORD event_mask;
    DWORD options;
    DWORD edit_style;
    DWORD lang_options;
    IRichEditOleCallback *ole_callback; /* EM_SETOLECALLBACK's, with a reference */
    struct rich_ole *ole;               /* EM_GETOLEINTERFACE's, made the first time */

    HFONT font;      /* WM_SETFONT's, as WM_GETFONT would answer */
    int line_height; /* the default format's line, for scrolling by lines */

    /* The formatting rectangle: insets from the client area's edges, so it
     * follows the client area as a scroll bar comes and goes. */
    RECT insets;
    /* EM_SETRECT gave the rectangle (not NULL): the selection bar is then
     * inside it and moves no text, as on Windows XP. */
    int rect_set;
    /* WS_EX_CLIENTEDGE at creation: the default rectangle starts a pixel
     * lower, and EM_SETRECT's grows by a pixel left, up and right. */
    int client_edge;
    int no_wrap;
    line_info *lines;
    int line_count;
    int line_capacity;
    int content_height;
    int content_width;
    int scroll_y;
    int scroll_x;
    int vbar_shown;
    int in_bar_change; /* the bar is coming or going: WM_SIZE is ours */

    undo_stack undo;
    undo_stack redo;
    int undo_limit;
    int typing_open; /* the last undo record is typing that can grow */
    int undo_group;  /* the group new records join, 0 for none */
    int undo_groups;
    int redo_name; /* EM_GETREDONAME with nothing to redo: the last undone */

    int focused;
    int dragging;
    int down_x;
    int down_y;
    int caret_made;
    int caret_shown;
    DWORD own_clipboard; /* the clipboard's sequence number after our copy */
    int clipboard_length;

    /* What the RTF header says (rtf.c): the code page and the default
     * language, each 0 when a document read in did not give it. */
    int doc_codepage;
    int doc_deflang;
} rich;

/* What the RTF reader read: the text in the control's form, each
 * character's format, each paragraph mark's paragraph format, and the
 * formats where the document ended. */
typedef struct rtf_text {
    WCHAR *text;
    WORD *cf;
    WORD *pf;
    int length;
    int capacity;
    int end_cf;
    int end_pf;
    int is_rtf; /* it started as RTF */
    int codepage;     /* \ansicpg, 0 for none */
    int deflang;      /* \deflang, 0 for none */
    int deff_charset; /* the default font's \fcharset, -1 for none */
} rtf_text;

/* text.c */
void *rich_alloc(u32 size);
void rich_free(void *p);
int rich_reserve(rich *r, int length);
int rich_count_crs(const WCHAR *text, int length);
int rich_convert_in(const WCHAR *in, int n, WCHAR *out, int multiline);
WCHAR *rich_import(const WCHAR *in, int n, int multiline, int *out_length);
int rich_crlf_copy(const WCHAR *text, int length, WCHAR *out, int capacity);
int rich_count_breaks(const WCHAR *text, int length);
int rich_word_class(const rich *r, int cp);
int rich_find_word_break(const rich *r, int code, int cp);
void rich_splice_formats(rich *r, int cp, int remove, const WCHAR *insert, int insert_length, const WORD *cf,
                         int cf_one, const WORD *pf);
int rich_para_end(const rich *r, int cp);
LONG rich_find(const rich *r, DWORD flags, LONG min, LONG max, const WCHAR *what, CHARRANGE *found);

/* msftedit.c: what a change of formats asks of the window. */
enum {
    FORMATS_LAYOUT,    /* lay out and paint again */
    FORMATS_CHANGED,   /* that, and EN_CHANGE */
    FORMATS_SELCHANGE, /* EN_SELCHANGE, though the selection stays */
    FORMATS_EN_CHANGE  /* EN_CHANGE alone */
};
void rich_formats_changed(rich *r, int what);

/* ole.c: IRichEditOle and what the control asks of EM_SETOLECALLBACK's
 * callback (docs/userland/WIN32.md, "OLE"). */
LRESULT rich_ole_interface(rich *r, void **out);
LRESULT rich_set_ole_callback(rich *r, IRichEditOleCallback *callback);
void rich_ole_detach(rich *r);
void rich_callback_copy(rich *r, int min, int max);
int rich_callback_accept(rich *r, UINT format, int really);
int rich_callback_context_menu(rich *r, WORD seltype, int x, int y);
void rich_object_found(rich *r);

/* format.c */
int rich_formats_init(rich *r);
void rich_formats_free(rich *r);
char_format *rich_cf(const rich *r, int cp);
void rich_cf_measure(const rich *r, int index);
int rich_insert_cf(const rich *r);
void rich_set_font_format(rich *r, HFONT font);
LRESULT rich_get_char_format(rich *r, WPARAM which, CHARFORMAT2W *out);
LRESULT rich_set_char_format(rich *r, WPARAM which, const CHARFORMAT2W *in);
LRESULT rich_get_para_format(rich *r, PARAFORMAT2 *out);
LRESULT rich_set_para_format(rich *r, const PARAFORMAT2 *in);
int rich_twips_to_pixels(int twips);
int rich_intern_cf(rich *r, const CHARFORMAT2W *cf);
int rich_intern_rtf_pf(rich *r, const PARAFORMAT2 *pf);
void rich_default_pf(PARAFORMAT2 *pf);

/* rtf.c */
void rich_reset_document(rich *r);
int rich_rtf_read(rich *r, EDITSTREAM *es, rtf_text *out, int into_selection);
void rich_rtf_take_document(rich *r, const rtf_text *t);
void rich_rtf_free(rtf_text *t);
int rich_rtf_write(rich *r, int a, int b, BYTE **out, int *out_length);

/* layout.c */
void rich_measure_font(rich *r);
void rich_layout(rich *r);
int rich_char_width(const rich *r, int cp, int x, const PARAFORMAT2 *pf);
int rich_line_at_y(const rich *r, int y);
const bullet_font *rich_bullet(const rich *r, int cp);
void rich_format_rect(const rich *r, RECT *out);
int rich_line_of(const rich *r, int cp);
void rich_pos_of(const rich *r, int cp, POINT *out);
int rich_char_at(const rich *r, int x, int y);
int rich_text_x(const rich *r, const line_info *l, int count);
int rich_left(const rich *r);

/* undo.c */
void rich_undo_clear(undo_stack *s);
void rich_undo_push_formats(rich *r, int kind, int cp, int removed_length, const WCHAR *inserted, int inserted_length,
                            const WORD *inserted_cf, int inserted_cf_one, const WORD *inserted_pf);
void rich_undo_typing(rich *r, int cp, const WCHAR *removed, int removed_length, WCHAR c, int cf);
int rich_undo(rich *r, int redo);

#endif
