/*
 * msftedit.c -- SSW's RichEdit control (WIN32_WORDPAD_ROADMAP.md, WP7):
 * msftedit.dll with the RICHEDIT50W class WordPad's document is made of,
 * written here instead of running Microsoft's RichEdit 4.1 (the plan's
 * "RichEdit is written here").
 *
 * WP7a is the text: its messages, lines broken with gdi32's widths,
 * painting, the caret, selections by keyboard and pointer, scrolling, undo
 * and redo, the EN_ notifications EM_SETEVENTMASK asks for, and copy and
 * paste of text through user32's clipboard. Every answer, and the order of
 * the notifications, is what Windows XP's msftedit.dll gave
 * fixtures/richedit (docs/userland/WIN32.md, "RichEdit"). WP7b adds the
 * formats (format.c): characters drawn in their own fonts and colours, and
 * paragraphs with their alignment, indents, tab stops, bullets and spacing,
 * as Windows XP's control answered fixtures/richformat. WP7c adds the
 * streams, EM_STREAMIN and EM_STREAMOUT in text, Unicode text and RTF
 * (rtf.c), and RTF on the clipboard, as Windows XP's control answered
 * fixtures/richstream. WP7d adds finding text (EM_FINDTEXT and its kin),
 * the IRichEditOle EM_GETOLEINTERFACE hands out and the calls the control
 * makes of EM_SETOLECALLBACK's callback (ole.c), as Windows XP's control
 * answered fixtures/richfind.
 */
#include "msftedit_private.h"

typedef struct sxw_guid {
    DWORD data1;
    WORD data2;
    WORD data3;
    BYTE data4[8];
} sxw_guid;

const sxw_guid IID_IRichEditOle = {0x00020d00, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
const sxw_guid IID_IRichEditOleCallback = {0x00020d03, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
const sxw_guid IID_ITextServices = {0x8d33f740, 0xcf58, 0x11ce, {0xa8, 0x9d, 0x00, 0xaa, 0x00, 0x6c, 0xad, 0xc5}};
const sxw_guid IID_ITextHost = {0xc5bdd8d0, 0xd26e, 0x11ce, {0xa8, 0x9e, 0x00, 0xaa, 0x00, 0x6c, 0xad, 0xc5}};
const sxw_guid IID_ITextHost2 = {0x13e670f5, 0x1a5a, 0x11cf, {0xab, 0xeb, 0x00, 0xaa, 0x00, 0xb6, 0x5e, 0xa1}};

/* The style bits EM_SETOPTIONS keeps in step with the options. */
#define OPTION_STYLES                                                                                                 \
    (ECO_AUTOVSCROLL | ECO_AUTOHSCROLL | ECO_NOHIDESEL | ECO_READONLY | ECO_WANTRETURN | ECO_SAVESEL |               \
     ECO_SELECTIONBAR | 0x00400000)
#define TEXT_MODE (TM_RICHTEXT | TM_MULTILEVELUNDO | TM_MULTICODEPAGE)
#define DEFAULT_LANG_OPTIONS 0x82 /* IMF_AUTOFONT | IMF_DUALFONT */
#define MK_SHIFT 0x0004
#define MK_CONTROL 0x0008
#define WHEEL_DELTA 120
#define WM_MOUSEWHEEL 0x020a
#define WM_UNDO 0x0304
#define WM_CLEAR 0x0303
/* SM_CXDRAG: how far the pointer goes before a press on the selection drags it. */
#define DRAG_DISTANCE 4
enum { DRAG_NONE, DRAG_SELECTING, DRAG_PENDING, DRAG_MOVING };

static rich *rich_of(HWND h) {
    return (rich *)GetWindowLongW(h, 0);
}

static int sel_min(const rich *r) {
    return r->anchor < r->caret ? r->anchor : r->caret;
}

static int sel_max(const rich *r) {
    return r->anchor < r->caret ? r->caret : r->anchor;
}

/* The selection's end within the text: the final paragraph mark selected
 * adds nothing to copy or replace. */
static int sel_text_max(const rich *r) {
    const int m = sel_max(r);
    return m > r->length ? r->length : m;
}

static int is_read_only(const rich *r) {
    return (r->style & ES_READONLY) != 0;
}

static int view_height(const rich *r) {
    RECT f;
    rich_format_rect(r, &f);
    return f.bottom - f.top;
}

static int max_scroll(const rich *r) {
    const int m = r->content_height - view_height(r);
    return m > 0 ? m : 0;
}

/* ---- Notifications ----------------------------------------------------------------------- */

static void command(rich *r, WORD code) {
    DWORD needed = 0;
    switch (code) {
    case EN_CHANGE: needed = ENM_CHANGE; break;
    case EN_VSCROLL:
    case EN_HSCROLL: needed = ENM_SCROLL; break;
    default: break; /* EN_UPDATE, EN_SETFOCUS, EN_KILLFOCUS and EN_MAXTEXT go out always */
    }
    if (needed != 0 && (r->event_mask & needed) == 0) {
        return;
    }
    HWND parent = GetParent(r->hwnd);
    if (parent != NULL) {
        SendMessageW(parent, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(r->hwnd), code), (LPARAM)r->hwnd);
    }
}

static WORD selection_type(const rich *r) {
    const int n = sel_text_max(r) - sel_min(r);
    const int count = sel_max(r) - sel_min(r);
    if (count <= 0) {
        return SEL_EMPTY;
    }
    return (WORD)(n > 1 || count > 1 ? SEL_TEXT | SEL_MULTICHAR : SEL_TEXT);
}

static void selchange(rich *r) {
    if ((r->event_mask & ENM_SELCHANGE) == 0) {
        return;
    }
    HWND parent = GetParent(r->hwnd);
    if (parent == NULL) {
        return;
    }
    SELCHANGE s;
    s.nmhdr.hwndFrom = r->hwnd;
    s.nmhdr.idFrom = (UINT_PTR)GetDlgCtrlID(r->hwnd);
    s.nmhdr.code = EN_SELCHANGE;
    s.chrg.cpMin = sel_min(r);
    s.chrg.cpMax = sel_max(r);
    s.seltyp = selection_type(r);
    SendMessageW(parent, WM_NOTIFY, (WPARAM)s.nmhdr.idFrom, (LPARAM)&s);
}

/* ---- Drawing helpers --------------------------------------------------------------------- */

static void invalidate_all(rich *r) {
    InvalidateRect(r->hwnd, NULL, FALSE);
}

/* The lines that hold [a, b), on screen. */
static void invalidate_range(rich *r, int a, int b) {
    if (a > b) {
        const int t = a;
        a = b;
        b = t;
    }
    RECT f;
    rich_format_rect(r, &f);
    RECT client;
    GetClientRect(r->hwnd, &client);
    const int first = rich_line_of(r, a);
    const int last = rich_line_of(r, b);
    RECT area = {client.left, f.top + r->lines[first].y - r->scroll_y, client.right,
                 f.top + r->lines[last].y + r->lines[last].height - r->scroll_y};
    InvalidateRect(r->hwnd, &area, FALSE);
}

/* The caret is shown while the selection is empty. user32 counts hides, so
 * the control shows and hides it only when that changes. */
static void place_caret(rich *r) {
    if (!r->focused || !r->caret_made) {
        return;
    }
    if (sel_min(r) != sel_max(r)) {
        if (r->caret_shown) {
            HideCaret(r->hwnd);
            r->caret_shown = 0;
        }
        return;
    }
    POINT p;
    rich_pos_of(r, r->caret, &p);
    SetCaretPos(p.x, p.y + r->lines[rich_line_of(r, r->caret)].text_top);
    if (!r->caret_shown) {
        ShowCaret(r->hwnd);
        r->caret_shown = 1;
    }
}

/* ---- Layout, the scroll bar and scrolling ---------------------------------------------- */

static void update_bar(rich *r) {
    if (!r->vbar_shown) {
        return;
    }
    SCROLLINFO si;
    si.cbSize = sizeof si;
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = r->content_height;
    si.nPage = (UINT)view_height(r);
    si.nPos = r->scroll_y;
    si.nTrackPos = 0;
    SetScrollInfo(r->hwnd, SB_VERT, &si, TRUE);
}

/* Lays the text out again, showing or hiding the vertical scroll bar the
 * window asked for as the text needs it. With `update`, a bar that comes
 * or goes is painted at once (WM_SETTEXT and editing do; EM_SETOPTIONS does
 * not). */
static void relayout(rich *r, int update) {
    rich_layout(r);
    if (r->wants_vscroll && r->multiline) {
        const int needed = r->content_height > view_height(r);
        if (needed != r->vbar_shown) {
            r->vbar_shown = needed;
            r->in_bar_change = 1;
            if (needed) {
                const DWORD style = (DWORD)GetWindowLongW(r->hwnd, GWL_STYLE);
                if ((style & WS_VSCROLL) != 0) {
                    SetWindowLongW(r->hwnd, GWL_STYLE, (LONG)(style & ~(DWORD)WS_VSCROLL));
                }
                update_bar(r);
                ShowScrollBar(r->hwnd, SB_VERT, TRUE);
            } else {
                r->scroll_y = 0;
                SCROLLINFO si;
                si.cbSize = sizeof si;
                si.fMask = SIF_POS;
                si.nPos = 0;
                SetScrollInfo(r->hwnd, SB_VERT, &si, FALSE);
                ShowScrollBar(r->hwnd, SB_VERT, FALSE);
            }
            r->in_bar_change = 0;
            r->style = (DWORD)GetWindowLongW(r->hwnd, GWL_STYLE);
            rich_layout(r);
            invalidate_all(r);
            if (update) {
                UpdateWindow(r->hwnd);
            }
        }
    }
    if (r->scroll_y > max_scroll(r)) {
        r->scroll_y = max_scroll(r);
    }
    update_bar(r);
    place_caret(r);
}

/* Scrolls the view to y. EN_VSCROLL goes out when `notify`, and the view is
 * painted before the call returns, as Windows XP's control does. Returns
 * whether it moved. */
static int scroll_within(rich *r, int y, int notify, int limit) {
    if (y > limit) {
        y = limit;
    }
    if (y < 0) {
        y = 0;
    }
    if (y == r->scroll_y) {
        return 0;
    }
    r->scroll_y = y;
    update_bar(r);
    invalidate_all(r);
    place_caret(r);
    if (notify) {
        command(r, EN_VSCROLL);
    }
    UpdateWindow(r->hwnd);
    return 1;
}

static int scroll_to(rich *r, int y, int notify) {
    return scroll_within(r, y, notify, max_scroll(r));
}

static int first_visible(const rich *r) {
    return rich_line_at_y(r, r->scroll_y);
}

/* Brings the caret's line into view. Returns whether it scrolled. */
static int scroll_caret(rich *r) {
    if (!r->multiline) {
        return 0;
    }
    const line_info *l = &r->lines[rich_line_of(r, r->caret)];
    if (l->y < r->scroll_y) {
        return scroll_to(r, l->y, 1);
    }
    if (l->y + l->height > r->scroll_y + view_height(r)) {
        return scroll_to(r, l->y + l->height - view_height(r), 1);
    }
    return 0;
}

/* ---- The selection ----------------------------------------------------------------------- */

/* A selection a program asks for (EM_EXSETSEL, EM_SETSEL): a negative start
 * puts the caret at the end; a negative end runs to the final paragraph
 * mark, which a collapsed selection cannot sit after. */
static void normalize(const rich *r, LONG *min, LONG *max) {
    const LONG end = r->length;
    if (*min < 0) {
        *min = *max = end;
        return;
    }
    if (*max < 0 || *max > end + 1) {
        *max = end + 1;
    }
    if (*min > end + 1) {
        *min = end + 1;
    }
    if (*min == *max && *min > end) {
        *min = *max = end;
    }
}

/* Paints [a, b), in either order, at once; nothing when it is empty. */
static void paint_span(rich *r, int a, int b) {
    if (a != b) {
        invalidate_range(r, a, b);
        UpdateWindow(r->hwnd);
    }
}

/* Selects as a program or the user does, painting the highlight as Windows
 * XP's control does: a selection that comes or goes whole is painted at
 * once, and one that changes is painted where its anchor moved and then
 * where its caret moved, each at once. The view follows the caret, and the
 * parent hears EN_SELCHANGE. */
static void select(rich *r, int anchor, int caret) {
    if (anchor == r->anchor && caret == r->caret) {
        return;
    }
    r->typing_open = 0;
    r->insert_cf = -1;
    const int old_anchor = r->anchor;
    const int old_caret = r->caret;
    r->anchor = anchor;
    r->caret = caret;
    /* A hidden selection (EM_HIDESELECTION) is not drawn, so moving it
     * paints nothing, as MFC's Replace All relies on. */
    const int paint = !r->hidden_selection;
    if (paint && old_anchor != old_caret && anchor != caret) {
        paint_span(r, old_anchor, anchor);
        paint_span(r, old_caret, caret);
    } else if (paint) {
        paint_span(r, old_anchor, old_caret);
    }
    scroll_caret(r);
    if (paint && old_anchor == old_caret) {
        paint_span(r, anchor, caret);
    }
    place_caret(r);
    selchange(r);
}

/* Selects as the user does, by keyboard or pointer: what changes is painted
 * once, where a program's selection is painted twice. */
static void user_select_view(rich *r, int anchor, int caret, int follow) {
    if (anchor == r->anchor && caret == r->caret) {
        return;
    }
    r->typing_open = 0;
    r->insert_cf = -1;
    const int painted = r->anchor != r->caret || anchor != caret;
    if (r->anchor != r->caret) {
        invalidate_range(r, r->anchor, r->caret);
    }
    r->anchor = anchor;
    r->caret = caret;
    if (follow) {
        scroll_caret(r);
    }
    if (anchor != caret) {
        invalidate_range(r, anchor, caret);
    }
    if (painted) {
        UpdateWindow(r->hwnd);
    }
    place_caret(r);
    selchange(r);
}

static void user_select(rich *r, int anchor, int caret) {
    user_select_view(r, anchor, caret, 1);
}

/* ---- Changing the text ------------------------------------------------------------------- */

/* Replaces the selection with text already in the control's form, leaving
 * the caret after it: each character in its format from `cfs` and each
 * paragraph mark in its paragraph format from `pfs`, or, without them, in
 * the format typed text would take and the paragraph's. kind < 0 records
 * no undo and forgets what there was. */
static void replace_selection_formats(rich *r, const WCHAR *text, int n, int kind, int force_selchange,
                                      const WORD *cfs, const WORD *pfs) {
    const int min = sel_min(r);
    const int max = sel_text_max(r);
    const int cf = rich_insert_cf(r);
    if (kind >= 0) {
        if (kind == UNDO_TYPING && n == 1 && cfs == 0) {
            rich_undo_typing(r, min, r->text + min, max - min, text[0], cf);
        } else {
            rich_undo_push_formats(r, kind, min, max - min, text, n, cfs, cf, pfs);
        }
    } else {
        r->typing_open = 0;
        rich_undo_clear(&r->undo);
        rich_undo_clear(&r->redo);
    }
    rich_splice_formats(r, min, max - min, text, n, cfs, cf, pfs);
    r->insert_cf = -1;
    r->modified = 1;
    const int old_anchor = r->anchor;
    const int old_caret = r->caret;
    r->anchor = r->caret = min + n;
    /* A bar that comes or goes is painted at once, and the changed text again
     * at the next WM_PAINT, as Windows XP paints an edit (WM_SETTEXT paints
     * only once). */
    invalidate_all(r);
    relayout(r, 1);
    invalidate_all(r);
    if ((r->style & ES_AUTOVSCROLL) != 0) {
        scroll_caret(r);
    }
    place_caret(r);
    if (force_selchange || old_anchor != r->anchor || old_caret != r->caret) {
        selchange(r);
    }
    command(r, EN_CHANGE);
}

static void replace_selection(rich *r, const WCHAR *text, int n, int kind, int force_selchange) {
    replace_selection_formats(r, text, n, kind, force_selchange, 0, 0);
}

/* Replaces all the text, as a stream read whole does: each character in its
 * format from `cfs` (or `cf_one`), each paragraph mark in its paragraph
 * format from `pfs` (or the first paragraph's), and the final paragraph
 * mark in end_cf and end_pf where they are not negative. Undo is
 * forgotten, the caret goes to the start, and the text is modified. */
static void replace_document(rich *r, const WCHAR *text, int n, const WORD *cfs, int cf_one, const WORD *pfs,
                             int end_cf, int end_pf) {
    if (n > r->limit) {
        r->limit = n;
    }
    rich_undo_clear(&r->undo);
    rich_undo_clear(&r->redo);
    r->typing_open = 0;
    rich_splice_formats(r, 0, r->length, text, n, cfs, cf_one, pfs);
    if (end_cf >= 0) {
        r->cfi[r->length] = (WORD)end_cf;
    }
    if (end_pf >= 0) {
        r->pfi[r->length] = (WORD)end_pf;
    }
    r->insert_cf = -1;
    r->modified = 1;
    r->scroll_y = 0;
    const int moved = r->anchor != 0 || r->caret != 0;
    r->anchor = r->caret = 0;
    invalidate_all(r);
    relayout(r, 1);
    place_caret(r);
    if (moved) {
        selchange(r);
    }
    command(r, EN_CHANGE);
}

static void set_text(rich *r, const WCHAR *in) {
    int n = 0;
    WCHAR *text = rich_import(in, -1, r->multiline, &n);
    if (text == 0) {
        return;
    }
    if (n == 0 && r->length == 0) {
        rich_free(text);
        return;
    }
    if (n > r->limit) {
        r->limit = n;
    }
    rich_undo_clear(&r->undo);
    rich_undo_clear(&r->redo);
    r->typing_open = 0;
    rich_splice_formats(r, 0, r->length, text, n, 0, 0, 0);
    rich_free(text);
    /* New text is in the default formats, its paragraphs too. */
    for (int i = 0; i <= r->length; ++i) {
        r->cfi[i] = 0;
        r->pfi[i] = 0;
    }
    r->insert_cf = -1;
    r->modified = 0;
    r->scroll_y = 0;
    rich_reset_document(r);
    const int moved = r->anchor != 0 || r->caret != 0;
    r->anchor = r->caret = 0;
    invalidate_all(r);
    relayout(r, 1);
    place_caret(r);
    if (moved) {
        selchange(r);
    }
    command(r, EN_CHANGE);
}

/* What a change of formats (format.c) asks of the window. */
void rich_formats_changed(rich *r, int what) {
    switch (what) {
    case FORMATS_SELCHANGE:
        selchange(r);
        break;
    case FORMATS_EN_CHANGE:
        command(r, EN_CHANGE);
        break;
    default:
        invalidate_all(r);
        relayout(r, 0);
        invalidate_all(r);
        if (what == FORMATS_CHANGED) {
            command(r, EN_CHANGE);
        }
        break;
    }
}

/* ---- Streams ------------------------------------------------------------------------------- */

#define TEXT_READ_SIZE 4094
#define ANSI_CODE_PAGE 1252

/* A stream over bytes in memory, for the clipboard's RTF. */
typedef struct memory_stream {
    const BYTE *data;
    int length;
    int pos;
} memory_stream;

static DWORD CALLBACK read_memory(DWORD_PTR cookie, LPBYTE buffer, LONG cb, LONG *done) {
    memory_stream *m = (memory_stream *)cookie;
    int n = m->length - m->pos;
    if (n > cb) {
        n = (int)cb;
    }
    for (int i = 0; i < n; ++i) {
        buffer[i] = m->data[m->pos + i];
    }
    m->pos += n;
    *done = n;
    return 0;
}

static int is_rtf_format(WPARAM format) {
    const WPARAM kind = format & 0x0f;
    return kind == SF_RTF || kind == SF_RTFNOOBJS;
}

/* EM_STREAMIN with text: everything the callback gives, asked for in
 * pieces of 4094 bytes until it gives none, in Windows-1252 or UTF-16. Read
 * whole, it replaces the text in the format of its first character; by
 * selection, it replaces the selection as one undoable action. Returns the
 * bytes read. */
static LRESULT stream_in_text(rich *r, WPARAM format, EDITSTREAM *es) {
    BYTE *data = 0;
    int length = 0;
    int capacity = 0;
    for (;;) {
        if (length + TEXT_READ_SIZE > capacity) {
            const int grown_capacity = capacity == 0 ? 2 * TEXT_READ_SIZE : capacity * 2;
            BYTE *grown = rich_alloc((u32)grown_capacity);
            if (grown == 0) {
                break;
            }
            for (int i = 0; i < length; ++i) {
                grown[i] = data[i];
            }
            rich_free(data);
            data = grown;
            capacity = grown_capacity;
        }
        LONG got = 0;
        const DWORD error = es->pfnCallback(es->dwCookie, data + length, TEXT_READ_SIZE, &got);
        if (error != 0) {
            es->dwError = error;
            break;
        }
        if (got <= 0) {
            break;
        }
        length += got > TEXT_READ_SIZE ? TEXT_READ_SIZE : (int)got;
    }
    int count = 0;
    WCHAR *wide = 0;
    if ((format & SF_UNICODE) != 0) {
        count = length / 2;
        wide = rich_alloc((u32)(count + 1) * sizeof(WCHAR));
        for (int i = 0; wide != 0 && i < count; ++i) {
            wide[i] = (WCHAR)(data[2 * i] | (data[2 * i + 1] << 8));
        }
    } else {
        wide = rich_alloc((u32)(length + 1) * sizeof(WCHAR));
        if (wide != 0 && length > 0) {
            count = MultiByteToWideChar(ANSI_CODE_PAGE, 0, (const char *)data, length, wide, length);
        }
    }
    rich_free(data);
    if (wide == 0) {
        return 0;
    }
    int n = 0;
    WCHAR *text = rich_import(wide, count, r->multiline, &n);
    rich_free(wide);
    if (text == 0) {
        return 0;
    }
    if ((format & SFF_SELECTION) != 0) {
        replace_selection(r, text, n, UNDO_UNKNOWN, 0);
    } else {
        const int cf = r->cfi[0];
        replace_document(r, text, n, 0, cf, 0, cf, -1);
        rich_reset_document(r);
    }
    rich_free(text);
    return length;
}

/* EM_STREAMIN with RTF. A stream that is not RTF reads nothing: read whole,
 * it leaves the control empty. Read whole, a document whose last paragraph
 * ends in \par gives that mark to the final one; a document of one
 * paragraph gives the final mark the formats it ended in; and the others
 * leave it as it was. Returns the characters put in. */
static LRESULT stream_in_rtf(rich *r, WPARAM format, EDITSTREAM *es, int kind) {
    rtf_text t;
    const int selection = (format & SFF_SELECTION) != 0;
    rich_rtf_read(r, es, &t, selection);
    if (!t.is_rtf) {
        if (!selection) {
            replace_document(r, 0, 0, 0, 0, 0, -1, -1);
            rich_reset_document(r);
        }
        rich_rtf_free(&t);
        return 0;
    }
    int n = t.length;
    if (selection) {
        replace_selection_formats(r, t.text, n, kind, kind == UNDO_PASTE, t.cf, t.pf);
    } else {
        int end_cf = -1;
        int end_pf = -1;
        if (n > 0 && t.text[n - 1] == '\r') {
            --n;
            end_cf = t.cf[n];
            end_pf = t.pf[n];
        } else if (rich_count_crs(t.text, n) == 0) {
            end_cf = t.end_cf;
            end_pf = t.end_pf;
        }
        replace_document(r, t.text, n, t.cf, 0, t.pf, end_cf, end_pf);
        rich_rtf_take_document(r, &t);
    }
    rich_rtf_free(&t);
    return n;
}

static LRESULT stream_in(rich *r, WPARAM format, EDITSTREAM *es) {
    if (es == 0 || es->pfnCallback == 0) {
        return 0;
    }
    es->dwError = 0;
    if (is_rtf_format(format)) {
        return stream_in_rtf(r, format, es, UNDO_UNKNOWN);
    }
    return stream_in_text(r, format, es);
}

/* EM_STREAMOUT: the text (CR LF for each paragraph mark, the final one
 * and hidden text left out) in Windows-1252 or UTF-16, or the RTF of the text and its
 * final mark; all of it, or the selection. The callback gets it in one
 * piece; nothing is written for no bytes. Returns the bytes it took. */
static LRESULT stream_out(rich *r, WPARAM format, EDITSTREAM *es) {
    if (es == 0 || es->pfnCallback == 0) {
        return 0;
    }
    es->dwError = 0;
    int a = 0;
    int b = r->length + 1;
    if ((format & SFF_SELECTION) != 0) {
        a = sel_min(r);
        b = sel_max(r);
    }
    BYTE *data = 0;
    int length = 0;
    if (is_rtf_format(format)) {
        if (!rich_rtf_write(r, a, b, &data, &length)) {
            return 0;
        }
    } else {
        if (b > r->length) {
            b = r->length;
        }
        const int count = a < b ? b - a + rich_count_breaks(r->text + a, b - a) : 0;
        WCHAR *wide = rich_alloc((u32)(count + 1) * sizeof(WCHAR));
        if (wide == 0) {
            return 0;
        }
        /* Hidden text (\v) stays out of the text, as on Windows XP. */
        int k = 0;
        for (int i = a; i < b; ++i) {
            if ((r->cfs[r->cfi[i]].cf.dwEffects & CFE_HIDDEN) != 0) {
                continue;
            }
            if (r->text[i] == '\r' || r->text[i] == 0x000b) {
                wide[k++] = '\r';
                wide[k++] = '\n';
            } else {
                wide[k++] = r->text[i];
            }
        }
        const int kept = k;
        if ((format & SF_UNICODE) != 0) {
            length = kept * 2;
            data = rich_alloc((u32)length + 1);
            for (int i = 0; data != 0 && i < kept; ++i) {
                data[2 * i] = (BYTE)wide[i];
                data[2 * i + 1] = (BYTE)(wide[i] >> 8);
            }
        } else {
            data = rich_alloc((u32)count + 1);
            length = data != 0 && kept > 0
                         ? WideCharToMultiByte(ANSI_CODE_PAGE, 0, wide, kept, (char *)data, kept, NULL, NULL)
                         : 0;
        }
        rich_free(wide);
        if (data == 0) {
            return 0;
        }
    }
    LONG done = 0;
    if (length > 0) {
        const DWORD error = es->pfnCallback(es->dwCookie, data, length, &done);
        if (error != 0) {
            es->dwError = error;
            done = 0;
        }
    }
    rich_free(data);
    return done;
}

/* ---- The clipboard ----------------------------------------------------------------------- */

static UINT rtf_format(void) {
    static UINT format;
    if (format == 0) {
        format = RegisterClipboardFormatW(L"Rich Text Format");
    }
    return format;
}

/* Copies the selection as text with CR LF and as RTF, as Windows XP's
 * control does where OLE is not initialized. */
static void copy_selection(rich *r) {
    r->own_clipboard = 0;
    const int min = sel_min(r);
    const int max = sel_text_max(r);
    if (max <= min) {
        return;
    }
    rich_callback_copy(r, min, sel_max(r));
    const int n = max - min + rich_count_breaks(r->text + min, max - min);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)(n + 1) * sizeof(WCHAR));
    if (h == NULL) {
        return;
    }
    WCHAR *p = (WCHAR *)GlobalLock(h);
    rich_crlf_copy(r->text + min, max - min, p, n + 1);
    GlobalUnlock(h);
    BYTE *rtf = 0;
    int rtf_length = 0;
    HGLOBAL h_rtf = NULL;
    if (rich_rtf_write(r, min, sel_max(r), &rtf, &rtf_length)) {
        h_rtf = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)rtf_length);
        BYTE *q = h_rtf != NULL ? (BYTE *)GlobalLock(h_rtf) : 0;
        for (int i = 0; q != 0 && i < rtf_length; ++i) {
            q[i] = rtf[i];
        }
        if (h_rtf != NULL) {
            GlobalUnlock(h_rtf);
        }
        rich_free(rtf);
    }
    if (!OpenClipboard(r->hwnd)) {
        GlobalFree(h);
        if (h_rtf != NULL) {
            GlobalFree(h_rtf);
        }
        return;
    }
    EmptyClipboard();
    SetClipboardData(CF_UNICODETEXT, h);
    if (h_rtf != NULL) {
        SetClipboardData(rtf_format(), h_rtf);
    }
    CloseClipboard();
    r->own_clipboard = GetClipboardSequenceNumber();
    r->clipboard_length = n;
}

static int can_paste(UINT format) {
    if (format == 0) {
        return IsClipboardFormatAvailable(rtf_format()) || IsClipboardFormatAvailable(CF_UNICODETEXT) ||
               IsClipboardFormatAvailable(CF_TEXT);
    }
    return (format == CF_UNICODETEXT || format == CF_TEXT || format == CF_OEMTEXT || format == rtf_format()) &&
           IsClipboardFormatAvailable(format);
}

/* Pastes the clipboard's RTF over the selection, as one undoable action,
 * closing the clipboard; returns 0, the clipboard still open, when it has
 * none that reads. */
static int paste_rtf(rich *r) {
    HANDLE h = GetClipboardData(rtf_format());
    if (h == NULL) {
        return 0;
    }
    memory_stream m;
    m.data = (const BYTE *)GlobalLock(h);
    m.length = (int)GlobalSize(h);
    m.pos = 0;
    if (m.data == 0) {
        return 0;
    }
    EDITSTREAM es;
    es.dwCookie = (DWORD_PTR)&m;
    es.dwError = 0;
    es.pfnCallback = read_memory;
    rtf_text t;
    rich_rtf_read(r, &es, &t, 1);
    GlobalUnlock(h);
    if (!t.is_rtf) {
        rich_rtf_free(&t);
        return 0;
    }
    CloseClipboard();
    int n = t.length;
    const int room = r->limit - (r->length - (sel_text_max(r) - sel_min(r)));
    if (n > room) {
        n = room > 0 ? room : 0;
        command(r, EN_MAXTEXT);
    }
    if (n > 0) {
        replace_selection_formats(r, t.text, n, UNDO_PASTE, 1, t.cf, t.pf);
    }
    rich_rtf_free(&t);
    return 1;
}

/* Pastes the clipboard over the selection: its RTF, or else its text,
 * whose last paragraph mark is dropped, as Windows XP's control drops it;
 * with a `format` (EM_PASTESPECIAL), that one only. An OLE callback is
 * asked first, and a paste it does not accept does not happen. What the
 * limit leaves no room for is not pasted, with EN_MAXTEXT. */
static void paste(rich *r, UINT format) {
    if (is_read_only(r) || !rich_callback_accept(r, format, 1)) {
        return;
    }
    const int as_text = format == CF_UNICODETEXT || format == CF_TEXT || format == CF_OEMTEXT;
    if (format != 0 && !as_text && format != rtf_format()) {
        return;
    }
    if (!OpenClipboard(r->hwnd)) {
        return;
    }
    if (!as_text && IsClipboardFormatAvailable(rtf_format()) && paste_rtf(r)) {
        return; /* paste_rtf closed the clipboard */
    }
    if (format != 0 && !as_text) {
        CloseClipboard();
        return;
    }
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h == NULL) {
        CloseClipboard();
        return;
    }
    const WCHAR *data = (const WCHAR *)GlobalLock(h);
    int n = 0;
    WCHAR *text = data != 0 ? rich_import(data, -1, r->multiline, &n) : 0;
    GlobalUnlock(h);
    CloseClipboard();
    if (text == 0) {
        return;
    }
    if (n > 0 && text[n - 1] == '\r') {
        --n;
    }
    const int room = r->limit - (r->length - (sel_text_max(r) - sel_min(r)));
    if (n > room) {
        n = room > 0 ? room : 0;
        command(r, EN_MAXTEXT);
        if (n == 0) {
            rich_free(text);
            return;
        }
    }
    replace_selection(r, text, n, UNDO_PASTE, 1);
    rich_free(text);
}

/* ---- Text out ---------------------------------------------------------------------------- */

static int text_length_ex(const rich *r, const GETTEXTLENGTHEX *g) {
    if (g == 0) {
        return (int)0x80070057;
    }
    const DWORD flags = g->flags;
    if ((flags & GTL_NUMCHARS) != 0 && (flags & GTL_NUMBYTES) != 0) {
        return (int)0x80070057; /* E_INVALIDARG */
    }
    const int length = (flags & GTL_USECRLF) != 0 ? r->length + rich_count_breaks(r->text, r->length) : r->length;
    if ((flags & GTL_NUMCHARS) != 0) {
        return length;
    }
    if ((flags & GTL_NUMBYTES) != 0) {
        if ((flags & GTL_PRECISE) == 0 || g->codepage == 1200) {
            return length * 2;
        }
        WCHAR *wide = rich_alloc((u32)(length + 1) * sizeof(WCHAR));
        if (wide == 0) {
            return length * 2;
        }
        if ((flags & GTL_USECRLF) != 0) {
            rich_crlf_copy(r->text, r->length, wide, length + 1);
        } else {
            for (int i = 0; i < length; ++i) {
                wide[i] = r->text[i];
            }
        }
        const int bytes = length == 0 ? 0 : WideCharToMultiByte(g->codepage, 0, wide, length, NULL, 0, NULL, NULL);
        rich_free(wide);
        return bytes;
    }
    if (flags == 0 || (flags & GTL_PRECISE) != 0) {
        return length;
    }
    return length * 2;
}

/* EM_GETTEXTEX: the text or the selection, in UTF-16 or a code page, into
 * cb bytes with a terminator. */
static int get_text_ex(const rich *r, const GETTEXTEX *g, void *out) {
    if (g == 0 || out == 0 || g->cb == 0) {
        return 0;
    }
    int a = 0;
    int b = r->length;
    if ((g->flags & GT_SELECTION) != 0) {
        a = sel_min(r);
        b = sel_text_max(r);
    }
    const int crlf = (g->flags & GT_USECRLF) != 0;
    if (g->codepage == 1200) {
        const int capacity = (int)(g->cb / sizeof(WCHAR));
        if (capacity == 0) {
            return 0;
        }
        WCHAR *w = out;
        if (crlf) {
            return rich_crlf_copy(r->text + a, b - a, w, capacity);
        }
        int k = 0;
        for (int i = a; i < b && k < capacity - 1; ++i) {
            w[k++] = r->text[i];
        }
        w[k] = 0;
        return k;
    }
    const int length = b - a + (crlf ? rich_count_breaks(r->text + a, b - a) : 0);
    WCHAR *wide = rich_alloc((u32)(length + 1) * sizeof(WCHAR));
    if (wide == 0) {
        return 0;
    }
    if (crlf) {
        rich_crlf_copy(r->text + a, b - a, wide, length + 1);
    } else {
        for (int i = 0; i < length; ++i) {
            wide[i] = r->text[a + i];
        }
    }
    int bytes = length == 0 ? 0
                            : WideCharToMultiByte(g->codepage, 0, wide, length, out, (int)g->cb - 1, g->lpDefaultChar,
                                                  g->lpUsedDefChar);
    rich_free(wide);
    ((char *)out)[bytes] = 0;
    return bytes;
}

static int get_line(const rich *r, int index, WCHAR *out) {
    if (index < 0 || index >= r->line_count || out == 0) {
        return 0;
    }
    const int size = *(const WORD *)out;
    const line_info *l = &r->lines[index];
    int k = 0;
    for (int i = 0; i < l->length && k < size; ++i) {
        out[k++] = r->text[l->start + i];
    }
    if (l->paragraph_end && k < size) {
        out[k++] = '\r';
    }
    return k;
}

static int line_index(const rich *r, int index) {
    if (index == -1) {
        return r->lines[rich_line_of(r, sel_min(r))].start;
    }
    if (index < 0 || index >= r->line_count) {
        return -1;
    }
    return r->lines[index].start;
}

static int line_length(const rich *r, int cp) {
    if (cp >= 0 || sel_min(r) == sel_max(r)) {
        return r->lines[rich_line_of(r, cp >= 0 ? cp : sel_min(r))].length;
    }
    const line_info *first = &r->lines[rich_line_of(r, sel_min(r))];
    const int end = sel_max(r) > r->length ? r->length : sel_max(r);
    const line_info *last = &r->lines[rich_line_of(r, end)];
    const int after = last->start + last->length - end;
    return sel_min(r) - first->start + (after > 0 ? after : 0);
}

/* ---- Painting ---------------------------------------------------------------------------- */

/* Draws characters [a, b) of line l, all in one format and on one side of
 * the selection, with the text's left at `left` and the line's box at
 * `top`: the background first when the selection or a back colour asks for
 * one, then the text without its tabs, on the line's baseline. */
static void draw_piece(rich *r, HDC dc, const line_info *l, int a, int b, int left, int top, int selected) {
    const char_format *f = rich_cf(r, l->start + a);
    const int x0 = left + rich_text_x(r, l, a);
    const int x1 = left + rich_text_x(r, l, b);
    const int text_top = top + l->text_top;
    int bottom = text_top + l->ascent;
    for (int i = l->start; i <= l->start + l->length && i <= r->length; ++i) {
        const int d = rich_cf(r, i)->descent;
        if (text_top + l->ascent + d > bottom) {
            bottom = text_top + l->ascent + d;
        }
    }
    if (selected || (f->cf.dwEffects & CFE_AUTOBACKCOLOR) == 0) {
        RECT box = {x0, text_top, x1, bottom};
        HBRUSH brush = selected ? GetSysColorBrush(COLOR_HIGHLIGHT) : CreateSolidBrush(f->cf.crBackColor);
        FillRect(dc, &box, brush);
        if (!selected) {
            DeleteObject(brush);
        }
    }
    COLORREF color = (f->cf.dwEffects & CFE_AUTOCOLOR) != 0 ? GetSysColor(COLOR_WINDOWTEXT) : f->cf.crTextColor;
    if (selected) {
        color = GetSysColor(COLOR_HIGHLIGHTTEXT);
    }
    SetTextColor(dc, color);
    SelectObject(dc, f->font != NULL ? (HGDIOBJ)f->font : GetStockObject(SYSTEM_FONT));
    const int baseline = text_top + l->ascent - rich_twips_to_pixels((int)f->cf.yOffset);
    int i = a;
    while (i < b) {
        int j = i;
        while (j < b && r->text[l->start + j] != '\t' && r->text[l->start + j] != 0x000b) {
            ++j;
        }
        if (j > i) {
            ExtTextOutW(dc, left + rich_text_x(r, l, i), baseline - f->ascent, 0, NULL, r->text + l->start + i,
                        (UINT)(j - i), NULL);
        }
        i = j < b ? j + 1 : j;
    }
}

/* Draws line l: its bullet, then its characters in pieces of one format
 * and one side of the selection. */
static void draw_line(rich *r, HDC dc, const line_info *l, int left, int top, int s0, int s1) {
    if (l->bullet) {
        const PARAFORMAT2 *pf = &r->pfs[r->pfi[rich_para_end(r, l->start)]];
        const bullet_font *b = rich_bullet(r, l->start);
        const char_format *f = rich_cf(r, l->start);
        HFONT font = b->font != NULL ? b->font : f->font;
        SelectObject(dc, font != NULL ? (HGDIOBJ)font : GetStockObject(SYSTEM_FONT));
        SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
        ExtTextOutW(dc, left + rich_twips_to_pixels((int)pf->dxStartIndent), top + l->text_top + l->ascent - b->ascent,
                    0, NULL, &b->glyph, 1, NULL);
    }
    int i = 0;
    while (i < l->length) {
        const int cp = l->start + i;
        const int selected = cp >= s0 && cp < s1;
        int j = i + 1;
        while (j < l->length && r->cfi[l->start + j] == r->cfi[cp] &&
               (l->start + j >= s0 && l->start + j < s1) == selected) {
            ++j;
        }
        draw_piece(r, dc, l, i, j, left, top, selected);
        i = j;
    }
}

static void paint(rich *r) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(r->hwnd, &ps);
    command(r, EN_UPDATE);
    RECT client;
    GetClientRect(r->hwnd, &client);
    FillRect(dc, &client, GetSysColorBrush(COLOR_WINDOW));
    RECT f;
    rich_format_rect(r, &f);
    HGDIOBJ old = SelectObject(dc, GetStockObject(SYSTEM_FONT));
    SetBkMode(dc, TRANSPARENT);
    const int show_selection =
        !r->hidden_selection && (r->focused || (r->options & ECO_NOHIDESEL) != 0) && sel_min(r) != sel_max(r);
    const int s0 = show_selection ? sel_min(r) : 0;
    const int s1 = show_selection ? sel_max(r) : 0;
    const int left = rich_left(r);
    for (int i = 0; i < r->line_count; ++i) {
        const line_info *l = &r->lines[i];
        const int top = f.top + l->y - r->scroll_y;
        if (top + l->height <= ps.rcPaint.top || top >= ps.rcPaint.bottom) {
            continue;
        }
        draw_line(r, dc, l, left, top, s0, s1);
        /* A selected paragraph mark shows as a highlighted space after its
         * line. */
        const int mark = l->start + l->length;
        if (show_selection && l->paragraph_end && mark >= s0 && mark < s1) {
            const char_format *cf = rich_cf(r, mark);
            const int x = left + rich_text_x(r, l, l->length);
            RECT box = {x, top + l->text_top, x + cf->widths[' '], top + l->text_top + l->ascent + cf->descent};
            FillRect(dc, &box, GetSysColorBrush(COLOR_HIGHLIGHT));
        }
    }
    SelectObject(dc, old);
    EndPaint(r->hwnd, &ps);
}

/* ---- Keyboard and pointer --------------------------------------------------------------- */

static int key_down(int vk) {
    return (GetKeyState(vk) & 0x8000) != 0;
}

/* Moves the caret, extending the selection with Shift. */
static void move_to(rich *r, int cp, int extend) {
    if (cp < 0) {
        cp = 0;
    }
    if (cp > r->length) {
        cp = r->length;
    }
    user_select(r, extend ? r->anchor : cp, cp);
}

static int line_x_target(rich *r, int cp) {
    POINT p;
    rich_pos_of(r, cp, &p);
    return p.x;
}

/* The position nearest x on line `index`: a wrapped line's last position is
 * before its last character, since its end is the next line's start. */
static int cp_in_line(rich *r, int index, int x) {
    RECT f;
    rich_format_rect(r, &f);
    const line_info *l = &r->lines[index];
    const int cp = rich_char_at(r, x, f.top + l->y - r->scroll_y);
    if (!l->paragraph_end && l->length > 0 && cp >= l->start + l->length) {
        return l->start + l->length - 1;
    }
    return cp;
}

/* Deletes [a, b) by key: Backspace (`backward`) or Delete. */
static void delete_range(rich *r, int a, int b, int backward) {
    if (b > r->length) {
        b = r->length;
    }
    if (a >= b) {
        return;
    }
    r->anchor = a;
    r->caret = b;
    replace_selection(r, 0, 0, backward ? UNDO_BACKSPACE : UNDO_DELETE, 1);
}

static void handle_key(rich *r, int vk) {
    const int shift = key_down(VK_SHIFT);
    const int control = key_down(VK_CONTROL);
    const int line = rich_line_of(r, r->caret);
    switch (vk) {
    case VK_LEFT:
        if (!shift && sel_min(r) != sel_max(r)) {
            move_to(r, sel_min(r), 0);
        } else {
            move_to(r, control ? rich_find_word_break(r, WB_MOVEWORDLEFT, r->caret) : r->caret - 1, shift);
        }
        break;
    case VK_RIGHT:
        if (!shift && sel_min(r) != sel_max(r)) {
            move_to(r, sel_text_max(r), 0);
        } else {
            move_to(r, control ? rich_find_word_break(r, WB_MOVEWORDRIGHT, r->caret) : r->caret + 1, shift);
        }
        break;
    case VK_UP:
    case VK_DOWN: {
        const int target = vk == VK_UP ? line - 1 : line + 1;
        if (target < 0 || target >= r->line_count) {
            move_to(r, vk == VK_UP ? (control ? 0 : r->caret) : (control ? r->length : r->caret), shift);
            break;
        }
        move_to(r, cp_in_line(r, target, line_x_target(r, r->caret)), shift);
        break;
    }
    case VK_HOME:
        move_to(r, control ? 0 : r->lines[line].start, shift);
        break;
    case VK_END: {
        const line_info *l = &r->lines[line];
        int end = l->start + l->length;
        if (!l->paragraph_end && end > l->start && line + 1 < r->line_count) {
            end = r->lines[line + 1].start; /* after the trailing spaces of a wrapped line */
        } else if (l->paragraph_end && shift && !control) {
            ++end; /* Shift+End selects the paragraph mark too */
        }
        if (control) {
            end = r->length;
        }
        if (shift) {
            user_select(r, r->anchor, end);
        } else {
            move_to(r, end, 0);
        }
        break;
    }
    case VK_PRIOR:
    case VK_NEXT: {
        int page = view_height(r) - r->line_height;
        if (page < r->line_height) {
            page = r->line_height;
        }
        const int x = line_x_target(r, r->caret);
        const int before = r->scroll_y;
        int limit = r->content_height - r->line_height;
        if (limit < max_scroll(r)) {
            limit = max_scroll(r);
        }
        scroll_within(r, before + (vk == VK_PRIOR ? -page : page), 1, limit);
        int moved = (r->scroll_y - before) / r->line_height;
        if (moved == 0) {
            moved = vk == VK_PRIOR ? -r->line_count : r->line_count;
        }
        int target = line + moved;
        target = target < 0 ? 0 : target >= r->line_count ? r->line_count - 1 : target;
        move_to(r, cp_in_line(r, target, x), shift);
        break;
    }
    case VK_BACK:
        if (is_read_only(r)) {
            break;
        }
        if (sel_min(r) != sel_max(r)) {
            invalidate_range(r, r->anchor, r->caret);
            UpdateWindow(r->hwnd);
            replace_selection(r, 0, 0, UNDO_DELETE, 1);
        } else if (r->caret > 0) {
            delete_range(r, control ? rich_find_word_break(r, WB_MOVEWORDLEFT, r->caret) : r->caret - 1, r->caret, 1);
        }
        break;
    case VK_DELETE:
        if (is_read_only(r)) {
            break;
        }
        if (shift && !control) {
            SendMessageW(r->hwnd, WM_CUT, 0, 0);
        } else if (sel_min(r) != sel_max(r)) {
            invalidate_range(r, r->anchor, r->caret);
            UpdateWindow(r->hwnd);
            replace_selection(r, 0, 0, UNDO_DELETE, 1);
        } else {
            delete_range(r, r->caret, control ? rich_find_word_break(r, WB_MOVEWORDRIGHT, r->caret) : r->caret + 1,
                         0);
        }
        break;
    case VK_INSERT:
        if (control) {
            SendMessageW(r->hwnd, WM_COPY, 0, 0);
        } else if (shift) {
            SendMessageW(r->hwnd, WM_PASTE, 0, 0);
        }
        break;
    case VK_RETURN:
        if (r->multiline && !is_read_only(r)) {
            if (r->length - (sel_text_max(r) - sel_min(r)) + 1 > r->limit) {
                command(r, EN_MAXTEXT);
                break;
            }
            const WCHAR cr = '\r';
            replace_selection(r, &cr, 1, UNDO_TYPING, 0);
        }
        break;
    default:
        if (control && !shift) {
            switch (vk) {
            case 'A': user_select_view(r, 0, r->length + 1, 0); break;
            case 'C': SendMessageW(r->hwnd, WM_COPY, 0, 0); break;
            case 'V': SendMessageW(r->hwnd, WM_PASTE, 0, 0); break;
            case 'X': SendMessageW(r->hwnd, WM_CUT, 0, 0); break;
            case 'Z': SendMessageW(r->hwnd, EM_UNDO, 0, 0); break;
            case 'Y': SendMessageW(r->hwnd, EM_REDO, 0, 0); break;
            default: break;
            }
        }
        break;
    }
}

static void type_char(rich *r, WCHAR c) {
    if (c < 0x20 && c != '\t') {
        return;
    }
    if (c == 0x7f || is_read_only(r)) {
        return;
    }
    if (key_down(VK_CONTROL) && !key_down(VK_MENU)) {
        return;
    }
    if (r->length - (sel_text_max(r) - sel_min(r)) + 1 > r->limit) {
        command(r, EN_MAXTEXT);
        return;
    }
    replace_selection(r, &c, 1, UNDO_TYPING, 0);
}

/* The word around cp, as a double click selects it: the word and the spaces
 * after it. */
static void select_word(rich *r, int cp) {
    const int start = rich_find_word_break(r, WB_MOVEWORDLEFT, cp + 1 > r->length ? r->length : cp + 1);
    int end = rich_find_word_break(r, WB_MOVEWORDRIGHT, start);
    if (end > r->length) {
        end = r->length;
    }
    user_select(r, start, end);
}

/* Where a drag selecting text has its end: past the end of a line that ends
 * a paragraph, after the paragraph mark. */
static int drag_point(rich *r, int x, int y) {
    const int cp = rich_char_at(r, x, y);
    const line_info *l = &r->lines[rich_line_of(r, cp)];
    if (l->paragraph_end && cp == l->start + l->length && cp < r->length &&
        x >= rich_left(r) + rich_text_x(r, l, l->length)) {
        return cp + 1;
    }
    return cp;
}

static void mouse_down(rich *r, int x, int y, WPARAM keys) {
    if (GetFocus() != r->hwnd) {
        SetFocus(r->hwnd);
    }
    const int cp = rich_char_at(r, x, y);
    SetCapture(r->hwnd);
    r->down_x = x;
    r->down_y = y;
    if ((keys & MK_SHIFT) == 0 && sel_min(r) != sel_max(r) && cp >= sel_min(r) && cp < sel_text_max(r) &&
        (r->options & ECO_READONLY) == 0 && (r->style & ES_NOOLEDRAGDROP) == 0) {
        r->dragging = DRAG_PENDING;
        return;
    }
    user_select(r, (keys & MK_SHIFT) != 0 ? r->anchor : cp, cp);
    r->dragging = DRAG_SELECTING;
}

/* Moves the selection to `to`, as Windows XP's control moves text dropped
 * inside itself: one undo, the moved text selected where it lands. */
static void move_selection(rich *r, int to) {
    const int a = sel_min(r);
    const int b = sel_text_max(r);
    if (to >= a && to <= b) {
        return;
    }
    const int n = b - a;
    WCHAR *moved = rich_alloc((u32)(n + 1) * sizeof(WCHAR));
    WORD *moved_cf = rich_alloc((u32)(n + 1) * sizeof(WORD));
    WORD *moved_pf = rich_alloc((u32)(n + 1) * sizeof(WORD));
    if (moved == 0 || moved_cf == 0 || moved_pf == 0) {
        rich_free(moved);
        rich_free(moved_cf);
        rich_free(moved_pf);
        return;
    }
    for (int i = 0; i < n; ++i) {
        moved[i] = r->text[a + i];
        moved_cf[i] = r->cfi[a + i];
        moved_pf[i] = r->pfi[a + i];
    }
    r->undo_group = ++r->undo_groups;
    int start;
    if (to > b) {
        rich_undo_push_formats(r, UNDO_DRAGDROP, to, 0, moved, n, moved_cf, 0, moved_pf);
        rich_splice_formats(r, to, 0, moved, n, moved_cf, 0, moved_pf);
        rich_undo_push_formats(r, UNDO_DRAGDROP, a, n, 0, 0, 0, 0, 0);
        rich_splice_formats(r, a, n, 0, 0, 0, 0, 0);
        start = to - n;
    } else {
        rich_undo_push_formats(r, UNDO_DRAGDROP, a, n, 0, 0, 0, 0, 0);
        rich_splice_formats(r, a, n, 0, 0, 0, 0, 0);
        rich_undo_push_formats(r, UNDO_DRAGDROP, to, 0, moved, n, moved_cf, 0, moved_pf);
        rich_splice_formats(r, to, 0, moved, n, moved_cf, 0, moved_pf);
        start = to;
    }
    r->undo_group = 0;
    rich_free(moved);
    rich_free(moved_cf);
    rich_free(moved_pf);
    r->modified = 1;
    invalidate_all(r);
    relayout(r, 1);
    select(r, start, start + n);
    command(r, EN_CHANGE);
}

static void mouse_move(rich *r, int x, int y) {
    if (r->dragging == DRAG_PENDING) {
        const int dx = x - r->down_x;
        const int dy = y - r->down_y;
        if (dx > DRAG_DISTANCE || dx < -DRAG_DISTANCE || dy > DRAG_DISTANCE || dy < -DRAG_DISTANCE) {
            r->dragging = DRAG_MOVING;
        }
        return;
    }
    if (r->dragging != DRAG_SELECTING) {
        return;
    }
    RECT f;
    rich_format_rect(r, &f);
    if (y < f.top) {
        scroll_to(r, r->scroll_y - r->line_height, 1);
    } else if (y >= f.bottom) {
        scroll_to(r, r->scroll_y + r->line_height, 1);
    }
    user_select(r, r->anchor, drag_point(r, x, y));
}

static void mouse_up(rich *r, int x, int y) {
    const int dragging = r->dragging;
    r->dragging = 0;
    if (GetCapture() == r->hwnd) {
        ReleaseCapture();
    }
    if (dragging == DRAG_MOVING) {
        move_selection(r, rich_char_at(r, x, y));
    } else if (dragging == DRAG_PENDING) {
        const int cp = rich_char_at(r, x, y);
        user_select(r, cp, cp);
    }
}

/* ---- The window -------------------------------------------------------------------------- */

static rich *create(HWND h, const CREATESTRUCTW *cs) {
    rich *r = rich_alloc(sizeof(rich));
    if (r == 0) {
        return 0;
    }
    r->hwnd = h;
    r->style = cs->style;
    r->multiline = (cs->style & ES_MULTILINE) != 0;
    r->wants_vscroll = (cs->style & WS_VSCROLL) != 0;
    r->limit = DEFAULT_LIMIT;
    r->undo_limit = DEFAULT_UNDO_LIMIT;
    r->lang_options = DEFAULT_LANG_OPTIONS;
    r->options = cs->style & OPTION_STYLES;
    r->client_edge = (cs->dwExStyle & WS_EX_CLIENTEDGE) != 0;
    r->insets.left = DEFAULT_INSET;
    r->insets.top = r->client_edge;
    r->insets.right = DEFAULT_INSET;
    r->no_wrap = !r->multiline;
    if (!rich_formats_init(r) || !rich_reserve(r, 0)) {
        rich_formats_free(r);
        rich_free(r);
        return 0;
    }
    /* The scroll bars come when the text needs them. */
    r->style &= ~(DWORD)(WS_VSCROLL | WS_HSCROLL);
    SetWindowLongW(h, GWL_STYLE, (LONG)r->style);
    SetWindowLongW(h, 0, (LONG)r);
    rich_measure_font(r);
    rich_reset_document(r);
    return r;
}

static void destroy(rich *r) {
    SetWindowLongW(r->hwnd, 0, 0);
    rich_ole_detach(r);
    rich_undo_clear(&r->undo);
    rich_undo_clear(&r->redo);
    rich_free(r->undo.records);
    rich_free(r->redo.records);
    rich_free(r->lines);
    rich_free(r->text);
    rich_free(r->cfi);
    rich_free(r->pfi);
    rich_formats_free(r);
    rich_free(r);
}

static void set_font(rich *r, HFONT font, int redraw) {
    r->font = font;
    rich_set_font_format(r, font);
    rich_measure_font(r);
    invalidate_all(r);
    relayout(r, 0);
    (void)redraw;
}

/* EM_SETOPTIONS, and EM_SETREADONLY as `style_only`: the first writes the
 * window's style back from what it was made with, scroll bar included,
 * without recalculating the frame; the second changes only its own bit. */
static LRESULT set_options(rich *r, WPARAM op, LPARAM value, int style_only) {
    const DWORD before = r->options;
    switch (op) {
    case ECOOP_SET: r->options = (DWORD)value; break;
    case ECOOP_OR: r->options |= (DWORD)value; break;
    case ECOOP_AND: r->options &= (DWORD)value; break;
    case ECOOP_XOR: r->options ^= (DWORD)value; break;
    default: return 0;
    }
    r->style = (DWORD)GetWindowLongW(r->hwnd, GWL_STYLE);
    r->style = (r->style & ~(DWORD)OPTION_STYLES) | (r->options & OPTION_STYLES);
    if (r->wants_vscroll && !style_only) {
        r->style |= WS_VSCROLL;
    }
    SetWindowLongW(r->hwnd, GWL_STYLE, (LONG)r->style);
    if (((before ^ r->options) & ECO_SELECTIONBAR) != 0) {
        relayout(r, 0);
        invalidate_all(r);
    }
    return (LRESULT)r->options;
}

/* EM_SETRECT and EM_SETRECTNP. As Windows XP measured: NULL brings back
 * the default rectangle; a rectangle given replaces it, a pixel larger left,
 * up and right in a window with a client edge, and kept inside the client
 * area (the bottom as given). */
static void set_rect(rich *r, const RECT *rc, int redraw) {
    if (rc == NULL) {
        r->insets.left = DEFAULT_INSET;
        r->insets.top = r->client_edge;
        r->insets.right = DEFAULT_INSET;
        r->insets.bottom = 0;
        r->rect_set = 0;
    } else {
        RECT client;
        GetClientRect(r->hwnd, &client);
        r->insets.left = rc->left - client.left - r->client_edge;
        r->insets.top = rc->top - client.top - r->client_edge;
        r->insets.right = client.right - rc->right - r->client_edge;
        r->insets.bottom = client.bottom - rc->bottom;
        LONG *edges[4] = {&r->insets.left, &r->insets.top, &r->insets.right, &r->insets.bottom};
        for (int i = 0; i < 4; ++i) {
            if (*edges[i] < 0) {
                *edges[i] = 0;
            }
        }
        r->rect_set = 1;
    }
    if (redraw) {
        invalidate_all(r);
        relayout(r, 1);
    }
}

static LRESULT scroll_lines(rich *r, int code) {
    const int before = first_visible(r);
    const int page = view_height(r) - r->line_height;
    int y = r->scroll_y;
    switch (code) {
    case SB_LINEUP: y = before > 0 ? r->lines[before - 1].y : 0; break;
    case SB_LINEDOWN: y = before + 1 < r->line_count ? r->lines[before + 1].y : r->content_height; break;
    case SB_PAGEUP: y -= page > r->line_height ? page : r->line_height; break;
    case SB_PAGEDOWN: y += page > r->line_height ? page : r->line_height; break;
    default: return 0;
    }
    scroll_to(r, y, 1);
    return MAKELONG((WORD)(SHORT)(first_visible(r) - before), TRUE);
}

static LRESULT vscroll(rich *r, int code, int pos) {
    switch (code) {
    case SB_TOP: scroll_to(r, 0, 1); break;
    case SB_BOTTOM: scroll_to(r, max_scroll(r), 1); break;
    case SB_THUMBPOSITION:
    case SB_THUMBTRACK: scroll_to(r, pos, 0); break;
    case SB_LINEUP:
    case SB_LINEDOWN:
    case SB_PAGEUP:
    case SB_PAGEDOWN: scroll_lines(r, code); break;
    default: break;
    }
    return 0;
}

LRESULT WINAPI RichEditWndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCCREATE) {
        if (create(h, (const CREATESTRUCTW *)l) == 0) {
            return FALSE;
        }
        return DefWindowProcW(h, msg, w, l);
    }
    rich *r = rich_of(h);
    if (r == 0) {
        return DefWindowProcW(h, msg, w, l);
    }
    switch (msg) {
    case WM_CREATE: {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)l;
        relayout(r, 0);
        if (cs->lpszName != NULL && cs->lpszName[0] != 0) {
            set_text(r, cs->lpszName);
        }
        return 0;
    }
    case WM_DESTROY:
        if (r->own_clipboard != 0 && GetClipboardSequenceNumber() == r->own_clipboard) {
            HWND parent = GetParent(h);
            if (parent != NULL) {
                ENSAVECLIPBOARD e;
                e.nmhdr.hwndFrom = h;
                e.nmhdr.idFrom = (UINT_PTR)GetDlgCtrlID(h);
                e.nmhdr.code = EN_SAVECLIPBOARD;
                e.cObjectCount = 0;
                e.cch = r->clipboard_length;
                SendMessageW(parent, WM_NOTIFY, (WPARAM)e.nmhdr.idFrom, (LPARAM)&e);
            }
        }
        return DefWindowProcW(h, msg, w, l);
    case WM_NCDESTROY:
        destroy(r);
        return DefWindowProcW(h, msg, w, l);
    case WM_SIZE:
        if (!r->in_bar_change) {
            /* EM_SETOPTIONS may have put WS_VSCROLL back without a frame
             * change; a new size shows or hides the bar as the text needs. */
            if (r->wants_vscroll) {
                r->vbar_shown = (GetWindowLongW(h, GWL_STYLE) & WS_VSCROLL) != 0;
            }
            relayout(r, 0);
            invalidate_all(r);
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint(r);
        return 0;
    case WM_SETFOCUS:
        r->focused = 1;
        CreateCaret(h, NULL, 1, r->line_height);
        r->caret_made = 1;
        r->caret_shown = 0; /* a new caret starts hidden */
        place_caret(r);
        if ((r->options & ECO_NOHIDESEL) == 0 && sel_min(r) != sel_max(r)) {
            invalidate_range(r, r->anchor, r->caret);
        }
        command(r, EN_SETFOCUS);
        return 0;
    case WM_KILLFOCUS:
        r->focused = 0;
        if (r->caret_made) {
            DestroyCaret();
            r->caret_made = 0;
        }
        if ((r->options & ECO_NOHIDESEL) == 0 && sel_min(r) != sel_max(r)) {
            invalidate_range(r, r->anchor, r->caret);
        }
        command(r, EN_KILLFOCUS);
        return 0;
    case WM_GETDLGCODE:
        return r->multiline ? DLGC_WANTCHARS | DLGC_WANTALLKEYS | DLGC_WANTTAB | DLGC_WANTARROWS
                            : DLGC_WANTCHARS | DLGC_HASSETSEL | DLGC_WANTTAB | DLGC_WANTARROWS;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT) {
            SetCursor(LoadCursorW(NULL, IDC_IBEAM));
            return TRUE;
        }
        return DefWindowProcW(h, msg, w, l);
    case WM_SETFONT:
        set_font(r, (HFONT)w, l != 0);
        return 0;
    case WM_GETFONT:
        return 0;

    case WM_SETTEXT:
        set_text(r, (LPCWSTR)l);
        return 1;
    case WM_GETTEXTLENGTH:
        return r->length + rich_count_breaks(r->text, r->length);
    case WM_GETTEXT:
        if (l == 0 || w == 0) {
            return 0;
        }
        return rich_crlf_copy(r->text, r->length, (WCHAR *)l, (int)w);
    case EM_GETTEXTLENGTHEX:
        return text_length_ex(r, (const GETTEXTLENGTHEX *)w);
    case EM_GETTEXTEX:
        return get_text_ex(r, (const GETTEXTEX *)w, (void *)l);
    case EM_SETTEXTEX: {
        const SETTEXTEX *s = (const SETTEXTEX *)w;
        if (s != 0 && (s->flags & ST_SELECTION) != 0) {
            int n = 0;
            WCHAR *text = rich_import((LPCWSTR)l, -1, r->multiline, &n);
            if (text != 0) {
                replace_selection(r, text, n, (s->flags & ST_KEEPUNDO) != 0 ? UNDO_UNKNOWN : -1, 0);
                rich_free(text);
            }
            return n;
        }
        set_text(r, l != 0 ? (LPCWSTR)l : (LPCWSTR)L"");
        return 1;
    }
    case EM_GETTEXTRANGE: {
        TEXTRANGEW *t = (TEXTRANGEW *)l;
        if (t == 0 || t->lpstrText == 0) {
            return 0;
        }
        LONG a = t->chrg.cpMin;
        LONG b = t->chrg.cpMax;
        if (b < 0 || b > r->length) {
            b = r->length;
        }
        if (a < 0 || a >= b) {
            return 0;
        }
        for (LONG i = a; i < b; ++i) {
            t->lpstrText[i - a] = r->text[i];
        }
        t->lpstrText[b - a] = 0;
        return b - a;
    }
    case EM_GETSELTEXT: {
        WCHAR *out = (WCHAR *)l;
        if (out == 0) {
            return 0;
        }
        const int a = sel_min(r);
        const int b = sel_text_max(r);
        for (int i = a; i < b; ++i) {
            out[i - a] = r->text[i];
        }
        out[b > a ? b - a : 0] = 0;
        return b > a ? b - a : 0;
    }
    case EM_REPLACESEL: {
        int n = 0;
        WCHAR *text = rich_import((LPCWSTR)l, -1, r->multiline, &n);
        if (text == 0) {
            return 0;
        }
        replace_selection(r, text, n, w != 0 ? UNDO_UNKNOWN : -1, 0);
        rich_free(text);
        return n;
    }

    case EM_GETSEL:
        if (w != 0) {
            *(DWORD *)w = (DWORD)sel_min(r);
        }
        if (l != 0) {
            *(DWORD *)l = (DWORD)sel_max(r);
        }
        return MAKELONG(sel_min(r) > 0xffff ? 0xffff : sel_min(r), sel_max(r) > 0xffff ? 0xffff : sel_max(r));
    case EM_EXGETSEL: {
        CHARRANGE *c = (CHARRANGE *)l;
        if (c != 0) {
            c->cpMin = sel_min(r);
            c->cpMax = sel_max(r);
        }
        return 0;
    }
    case EM_SETSEL:
    case EM_EXSETSEL: {
        LONG a;
        LONG b;
        if (msg == EM_SETSEL) {
            a = (LONG)w;
            b = (LONG)l;
        } else {
            const CHARRANGE *c = (const CHARRANGE *)l;
            if (c == 0) {
                return sel_max(r);
            }
            a = c->cpMin;
            b = c->cpMax;
        }
        /* A range given backwards keeps its anchor at the higher end. */
        const int backwards = a >= 0 && b >= 0 && a > b;
        LONG lo = backwards ? b : a;
        LONG hi = backwards ? a : b;
        normalize(r, &lo, &hi);
        if (backwards && lo != hi) {
            select(r, (int)hi, (int)lo);
        } else {
            select(r, (int)lo, (int)hi);
        }
        return sel_max(r);
    }
    case EM_SELECTIONTYPE:
        return selection_type(r);
    case EM_HIDESELECTION:
        r->hidden_selection = w != 0;
        if (sel_min(r) != sel_max(r)) {
            invalidate_range(r, r->anchor, r->caret);
            UpdateWindow(h);
        }
        return 0;

    case EM_GETLINECOUNT:
        return r->line_count;
    case EM_LINEINDEX:
        return line_index(r, (int)w);
    case EM_LINELENGTH:
        return line_length(r, (int)w);
    case EM_GETLINE:
        return get_line(r, (int)w, (WCHAR *)l);
    case EM_LINEFROMCHAR:
        return rich_line_of(r, (int)w < 0 ? sel_min(r) : (int)w);
    case EM_EXLINEFROMCHAR:
        return rich_line_of(r, (int)l < 0 ? sel_min(r) : (int)l);
    case EM_GETFIRSTVISIBLELINE:
        return first_visible(r);
    case EM_POSFROMCHAR: {
        POINTL *p = (POINTL *)w;
        if (p != 0) {
            POINT q;
            rich_pos_of(r, (int)l, &q);
            p->x = q.x;
            p->y = q.y;
        }
        return 0;
    }
    case EM_CHARFROMPOS: {
        const POINTL *p = (const POINTL *)l;
        return p != 0 ? rich_char_at(r, p->x, p->y) : 0;
    }
    case EM_FINDWORDBREAK:
        return rich_find_word_break(r, (int)w, (int)l);

    case EM_GETRECT:
        if (l != 0) {
            rich_format_rect(r, (RECT *)l);
        }
        return 0;
    case EM_SETRECT:
    case EM_SETRECTNP:
        set_rect(r, (const RECT *)l, msg == EM_SETRECT);
        return 0;
    case EM_SETTARGETDEVICE:
        /* A width of 1 without a device stops wrapping; a width on a device
         * wraps there, in twips; 0 wraps at the window. */
        if (r->multiline) {
            r->no_wrap = w == 0 && l == 1;
            r->target_width = w != 0 && l > 0 ? MulDiv((int)l, GetDeviceCaps((HDC)w, LOGPIXELSX), 1440) : 0;
            relayout(r, 0);
            invalidate_all(r);
        }
        return 1;
    case EM_STREAMIN:
        return stream_in(r, w, (EDITSTREAM *)l);
    case EM_STREAMOUT:
        return stream_out(r, w, (EDITSTREAM *)l);
    case EM_GETCHARFORMAT:
        return rich_get_char_format(r, w, (CHARFORMAT2W *)l);
    case EM_SETCHARFORMAT:
        return rich_set_char_format(r, w, (const CHARFORMAT2W *)l);
    case EM_GETPARAFORMAT:
        return rich_get_para_format(r, (PARAFORMAT2 *)l);
    case EM_SETPARAFORMAT:
        return rich_set_para_format(r, (const PARAFORMAT2 *)l);

    case EM_LINESCROLL: {
        if (!r->multiline) {
            return 0;
        }
        const int target = first_visible(r) + (int)l;
        scroll_to(r, (target < 0 ? 0 : target) * r->line_height, 1);
        return 1;
    }
    case EM_SCROLL:
        return r->multiline ? scroll_lines(r, (int)w) : 0;
    case EM_SCROLLCARET:
        scroll_caret(r);
        return 0;
    case EM_GETSCROLLPOS: {
        POINT *p = (POINT *)l;
        if (p != 0) {
            p->x = r->scroll_x;
            p->y = r->scroll_y;
        }
        return 1;
    }
    case EM_SETSCROLLPOS: {
        const POINT *p = (const POINT *)l;
        if (p != 0) {
            scroll_to(r, p->y, 1);
        }
        return 1;
    }
    case WM_VSCROLL:
        return vscroll(r, LOWORD(w), (SHORT)HIWORD(w));
    case WM_MOUSEWHEEL: {
        const int delta = (SHORT)HIWORD(w);
        scroll_to(r, r->scroll_y - delta / WHEEL_DELTA * 3 * r->line_height, 1);
        return 0;
    }

    case EM_GETLIMITTEXT:
        return r->limit;
    case EM_LIMITTEXT:
        r->limit = w == 0 ? ZERO_LIMIT : (int)w;
        return 0;
    case EM_EXLIMITTEXT:
        r->limit = l == 0 ? ZERO_LIMIT : (int)l;
        return 0;
    case EM_GETMODIFY:
        return r->modified ? -1 : 0;
    case EM_SETMODIFY:
        r->modified = w != 0;
        return 0;
    case EM_CANUNDO:
        return r->undo.count > 0;
    case EM_CANREDO:
        return r->redo.count > 0;
    case WM_UNDO:
    case EM_UNDO:
    case EM_REDO: {
        const int old_anchor = r->anchor;
        const int old_caret = r->caret;
        if (!rich_undo(r, msg == EM_REDO)) {
            return 0;
        }
        if (r->redo.count > 0) {
            r->redo_name = UNDO_NAME(r->redo.records[r->redo.count - 1].kind);
        }
        r->modified = 1;
        invalidate_all(r);
        relayout(r, 1);
        scroll_caret(r);
        place_caret(r);
        if (old_anchor != r->anchor || old_caret != r->caret) {
            selchange(r);
        }
        command(r, EN_CHANGE);
        return 1;
    }
    case EM_GETUNDONAME:
        return r->undo.count > 0 ? UNDO_NAME(r->undo.records[r->undo.count - 1].kind) : 0;
    case EM_GETREDONAME:
        /* Windows XP keeps naming the last action undone after there is
         * nothing left to redo. */
        return r->redo.count > 0 ? UNDO_NAME(r->redo.records[r->redo.count - 1].kind) : r->redo_name;
    case EM_EMPTYUNDOBUFFER:
        rich_undo_clear(&r->undo);
        rich_undo_clear(&r->redo);
        r->typing_open = 0;
        return 0;
    case EM_SETUNDOLIMIT:
        r->undo_limit = (int)w;
        if (r->undo_limit <= 0) {
            rich_undo_clear(&r->undo);
            rich_undo_clear(&r->redo);
        }
        return r->undo_limit;
    case EM_STOPGROUPTYPING:
        r->typing_open = 0;
        return 0;

    case WM_COPY:
        copy_selection(r);
        return 0;
    case WM_CUT:
        if (is_read_only(r) || sel_text_max(r) <= sel_min(r)) {
            return 0;
        }
        copy_selection(r);
        invalidate_range(r, r->anchor, r->caret);
        UpdateWindow(h);
        replace_selection(r, 0, 0, UNDO_CUT, 0);
        return 0;
    case WM_CLEAR:
        if (!is_read_only(r) && sel_text_max(r) > sel_min(r)) {
            replace_selection(r, 0, 0, UNDO_DELETE, 0);
        }
        return 0;
    case WM_PASTE:
        paste(r, 0);
        return 0;
    case EM_PASTESPECIAL:
        paste(r, (UINT)w);
        return 0;
    case EM_CANPASTE: {
        const int accepted = rich_callback_accept(r, (UINT)w, 0);
        return accepted && can_paste((UINT)w);
    }

    case EM_GETEVENTMASK:
        return (LRESULT)r->event_mask;
    case EM_SETEVENTMASK: {
        const DWORD before = r->event_mask;
        r->event_mask = (DWORD)l;
        return (LRESULT)before;
    }
    case EM_GETOPTIONS:
        return (LRESULT)r->options;
    case EM_SETOPTIONS:
        return set_options(r, w, l, 0);
    case EM_SETREADONLY:
        set_options(r, w != 0 ? ECOOP_OR : ECOOP_AND, w != 0 ? ECO_READONLY : ~(LPARAM)ECO_READONLY, 1);
        return 1;
    case EM_GETTEXTMODE:
        return TEXT_MODE;
    case EM_SETTEXTMODE:
        return 0;
    case EM_GETEDITSTYLE:
        return (LRESULT)r->edit_style;
    case EM_SETEDITSTYLE:
        r->edit_style = (r->edit_style & ~(DWORD)l) | ((DWORD)w & (DWORD)l);
        return (LRESULT)r->edit_style;
    case EM_GETLANGOPTIONS:
        return (LRESULT)r->lang_options;
    case EM_SETLANGOPTIONS:
        r->lang_options = (DWORD)l;
        return 1;
    case EM_GETWORDWRAPMODE:
    case EM_GETAUTOURLDETECT:
        return 0;
    case EM_SETWORDWRAPMODE:
    case EM_AUTOURLDETECT:
        return 0;
    case EM_GETZOOM:
        if (w != 0) {
            *(DWORD *)w = 0;
        }
        if (l != 0) {
            *(DWORD *)l = 0;
        }
        return 1;
    case EM_SETZOOM:
        return 1;
    case EM_SETOLECALLBACK:
        return rich_set_ole_callback(r, (IRichEditOleCallback *)l);
    case EM_GETOLEINTERFACE:
        return rich_ole_interface(r, (void **)l);

    /* The strings are UTF-16 in all four, as in any RICHEDIT50W window. */
    case EM_FINDTEXT:
    case EM_FINDTEXTW: {
        const FINDTEXTW *ft = (const FINDTEXTW *)l;
        CHARRANGE found;
        return ft == 0 ? -1 : rich_find(r, (DWORD)w, ft->chrg.cpMin, ft->chrg.cpMax, ft->lpstrText, &found);
    }
    case EM_FINDTEXTEX:
    case EM_FINDTEXTEXW: {
        FINDTEXTEXW *ft = (FINDTEXTEXW *)l;
        return ft == 0 ? -1 : rich_find(r, (DWORD)w, ft->chrg.cpMin, ft->chrg.cpMax, ft->lpstrText, &ft->chrgText);
    }

    case WM_RBUTTONDOWN:
        if (!r->focused) {
            SetFocus(h);
        }
        return 0;
    case WM_CONTEXTMENU:
        if (rich_callback_context_menu(r, selection_type(r), (SHORT)LOWORD(l), (SHORT)HIWORD(l))) {
            return 0;
        }
        return DefWindowProcW(h, msg, w, l);

    case WM_KEYDOWN:
        handle_key(r, (int)w);
        return 0;
    case WM_CHAR:
        type_char(r, (WCHAR)w);
        return 0;
    case WM_LBUTTONDOWN:
        mouse_down(r, (SHORT)LOWORD(l), (SHORT)HIWORD(l), w);
        return 0;
    case WM_LBUTTONDBLCLK:
        select_word(r, rich_char_at(r, (SHORT)LOWORD(l), (SHORT)HIWORD(l)));
        return 0;
    case WM_MOUSEMOVE:
        mouse_move(r, (SHORT)LOWORD(l), (SHORT)HIWORD(l));
        return 0;
    case WM_LBUTTONUP:
        mouse_up(r, (SHORT)LOWORD(l), (SHORT)HIWORD(l));
        return 0;
    case WM_CAPTURECHANGED:
        r->dragging = 0;
        return 0;
    default:
        return DefWindowProcW(h, msg, w, l);
    }
}

/* ---- The DLL ----------------------------------------------------------------------------- */

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        WNDCLASSEXW wc;
        wc.cbSize = sizeof wc;
        wc.style = CS_GLOBALCLASS | CS_PARENTDC | CS_DBLCLKS;
        wc.lpfnWndProc = RichEditWndProc;
        wc.cbClsExtra = 0;
        wc.cbWndExtra = sizeof(void *);
        wc.hInstance = instance;
        wc.hIcon = NULL;
        wc.hCursor = NULL;
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszMenuName = NULL;
        wc.lpszClassName = MSFTEDIT_CLASS;
        wc.hIconSm = NULL;
        if (RegisterClassExW(&wc) == 0) {
            return FALSE;
        }
    }
    return TRUE;
}
