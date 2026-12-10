/*
 * richstream.exe -- The WP7c fixture of the RichEdit control's streams
 * (WIN32_WORDPAD_ROADMAP.md, WP7): a RICHEDIT50W window from msftedit.dll,
 * Microsoft's on Windows XP (the system's own) and SSW's here, asked what
 * WordPad asks of it when it opens and saves a document.
 *
 * It streams text out as text, Unicode text and RTF, whole and by
 * selection; streams text in, in pieces, by selection, and with a callback
 * that fails; streams in RTF documents (fonts, colours, escapes, groups it
 * does not know, paragraphs, a bullet, a picture, an object, things that
 * are not RTF) and reads back the text, every character's format and every
 * paragraph's, and the RTF the control writes for them; and copies and
 * pastes formatted text. Each call of the stream's callback is written with
 * the size the control asked for or gave. The parent writes the control's
 * notifications as they come.
 *
 * With the argument "ole" it initializes OLE before anything else, as
 * WordPad does (WP9). With the argument "corpus" and file names after it, it reads each file
 * as RTF instead, shows what the control made of it, and writes it out and
 * reads and writes that again, which must give the same bytes.
 *
 * The font is Liberation Sans, whose widths are Windows XP's here at the
 * sizes used (WP6); Windows XP is given the face from the file next to the
 * program.
 */
#include <windows.h>
#include <richedit.h>

#include "../kernel/print.h"

#define W(s) ((const WCHAR *)L##s)

DECLSPEC_IMPORT HMODULE WINAPI LoadLibraryW(LPCWSTR name);
DECLSPEC_IMPORT HMODULE WINAPI GetModuleHandleW(LPCWSTR name);

#define CLIENT_WIDTH 400
#define CLIENT_HEIGHT 300
#define ID_RICH 100
#define OUT_CAPACITY 16384

static HINSTANCE g_instance;
static HWND g_main;
static HWND g_rich;
static HFONT g_font;
static int g_log; /* the parent writes notifications */

/* The compiler copies the format structures with memcpy; the fixture links
 * no C runtime, so it brings its own. */
void *memcpy(void *to, const void *from, unsigned int n) {
    unsigned char *t = to;
    const unsigned char *f = from;
    for (unsigned int i = 0; i < n; ++i) {
        t[i] = f[i];
    }
    return to;
}

/* ---- Output -------------------------------------------------------------------------------- */

static const char k_hex[] = "0123456789abcdef";

static void say_text(const WCHAR *text, int n) {
    char out[8];
    say("[");
    for (int i = 0; i < n; ++i) {
        const unsigned c = text[i];
        if (c == '\r') {
            say("\\r");
        } else if (c == '\n') {
            say("\\n");
        } else if (c == '\t') {
            say("\\t");
        } else if (c == '\\') {
            say("\\\\");
        } else if (c >= 0x20 && c < 0x7f) {
            out[0] = (char)c;
            out[1] = 0;
            say(out);
        } else {
            out[0] = '\\';
            out[1] = 'u';
            out[2] = k_hex[(c >> 12) & 15u];
            out[3] = k_hex[(c >> 8) & 15u];
            out[4] = k_hex[(c >> 4) & 15u];
            out[5] = k_hex[c & 15u];
            out[6] = 0;
            say(out);
        }
    }
    say("]");
}

/* Bytes as lines that start with "  | ": printable ASCII as it is, any
 * other byte as <hh>, and a new line after each LF. */
static void say_bytes(const unsigned char *bytes, int n) {
    char out[5];
    line("  |");
    say(" ");
    for (int i = 0; i < n; ++i) {
        const unsigned c = bytes[i];
        if (c >= 0x20 && c < 0x7f && c != '<') {
            out[0] = (char)c;
            out[1] = 0;
        } else {
            out[0] = '<';
            out[1] = k_hex[c >> 4];
            out[2] = k_hex[c & 15u];
            out[3] = '>';
            out[4] = 0;
        }
        say(out);
        if (c == '\n' && i + 1 < n) {
            line("  |");
            say(" ");
        }
    }
}

static int wlen(const WCHAR *s) {
    int n = 0;
    while (s[n] != 0) {
        ++n;
    }
    return n;
}

static int slen(const char *s) {
    int n = 0;
    while (s[n] != 0) {
        ++n;
    }
    return n;
}

static void fill(void *p, unsigned size) {
    unsigned char *b = p;
    for (unsigned i = 0; i < size; ++i) {
        b[i] = 0x5a;
    }
}

static void zero(void *p, unsigned size) {
    unsigned char *b = p;
    for (unsigned i = 0; i < size; ++i) {
        b[i] = 0;
    }
}

static void copy_face(WCHAR *to, const WCHAR *from) {
    int i = 0;
    for (; from[i] != 0 && i < 31; ++i) {
        to[i] = from[i];
    }
    to[i] = 0;
}

static LRESULT rich(UINT msg, WPARAM w, LPARAM l) {
    return SendMessageW(g_rich, msg, w, l);
}

static void pump(void) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

/* ---- What the parent hears ---------------------------------------------------------------- */

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_COMMAND:
        if (g_log && l != 0) {
            line("  command ");
            switch (HIWORD(w)) {
            case EN_CHANGE: say("EN_CHANGE"); break;
            case EN_UPDATE: say("EN_UPDATE"); break;
            case EN_MAXTEXT: say("EN_MAXTEXT"); break;
            case EN_VSCROLL: say("EN_VSCROLL"); break;
            case EN_HSCROLL: say("EN_HSCROLL"); break;
            case EN_SETFOCUS: say("EN_SETFOCUS"); break;
            case EN_KILLFOCUS: say("EN_KILLFOCUS"); break;
            default: say_hex(HIWORD(w)); break;
            }
        }
        return 0;
    case WM_NOTIFY:
        if (g_log) {
            const NMHDR *n = (const NMHDR *)l;
            line("  notify ");
            if (n->code == EN_SELCHANGE) {
                const SELCHANGE *s = (const SELCHANGE *)l;
                say("EN_SELCHANGE ");
                say_int(s->chrg.cpMin);
                say("-");
                say_int(s->chrg.cpMax);
                say(" type ");
                say_hex(s->seltyp);
            } else {
                say_hex(n->code);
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

/* ---- Formats ------------------------------------------------------------------------------- */

static void say_cf(const CHARFORMAT2W *cf) {
    say("mask ");
    say_hex(cf->dwMask);
    say(" effects ");
    say_hex(cf->dwEffects);
    say(" height ");
    say_int(cf->yHeight);
    say(" offset ");
    say_int(cf->yOffset);
    say(" color ");
    say_hex(cf->crTextColor);
    say(" charset ");
    say_int(cf->bCharSet);
    say(" pitch ");
    say_hex(cf->bPitchAndFamily);
    say(" face ");
    WCHAR face[33];
    int i = 0;
    for (; i < 32 && cf->szFaceName[i] != 0; ++i) {
        face[i] = cf->szFaceName[i];
    }
    say_text(face, i);
    say(" weight ");
    say_int(cf->wWeight);
    say(" back ");
    say_hex(cf->crBackColor);
    say(" lcid ");
    say_hex(cf->lcid);
    say(" utype ");
    say_int(cf->bUnderlineType);
}

static void say_pf(const PARAFORMAT2 *pf) {
    say("mask ");
    say_hex(pf->dwMask);
    say(" numbering ");
    say_int(pf->wNumbering);
    say(" effects ");
    say_hex(pf->wEffects);
    say(" start ");
    say_int(pf->dxStartIndent);
    say(" right ");
    say_int(pf->dxRightIndent);
    say(" offset ");
    say_int(pf->dxOffset);
    say(" align ");
    say_int(pf->wAlignment);
    say(" tabs ");
    say_int(pf->cTabCount);
    const int n = pf->cTabCount < 0 ? 0 : pf->cTabCount > MAX_TAB_STOPS ? MAX_TAB_STOPS : pf->cTabCount;
    for (int i = 0; i < n; ++i) {
        say(i == 0 ? " {" : ",");
        say_hex((unsigned long)pf->rgxTabs[i]);
    }
    say(n > 0 ? "}" : "");
    say(" before ");
    say_int(pf->dySpaceBefore);
    say(" after ");
    say_int(pf->dySpaceAfter);
    say(" spacing ");
    say_int(pf->dyLineSpacing);
    say(" rule ");
    say_int(pf->bLineSpacingRule);
    say(" style ");
    say_int(pf->sStyle);
    say(" numstart ");
    say_int(pf->wNumberingStart);
    say(" numstyle ");
    say_int(pf->wNumberingStyle);
    say(" numtab ");
    say_int(pf->wNumberingTab);
}

static void select_range(LONG a, LONG b) {
    CHARRANGE r = {a, b};
    rich(EM_EXSETSEL, 0, (LPARAM)&r);
}

static void show_sel(void) {
    CHARRANGE r = {-7, -7};
    rich(EM_EXGETSEL, 0, (LPARAM)&r);
    line("  sel ");
    say_int(r.cpMin);
    say("-");
    say_int(r.cpMax);
}

static void show_text(void) {
    WCHAR text[1024];
    const LRESULT got = rich(WM_GETTEXT, 1024, (LPARAM)text);
    line("  text ");
    say_int((long)got);
    say(" ");
    say_text(text, (int)got);
}

static void show_state(void) {
    line("  modify ");
    say_int((long)rich(EM_GETMODIFY, 0, 0));
    say(" canundo ");
    say_int((long)rich(EM_CANUNDO, 0, 0));
    say(" undoname ");
    say_int((long)rich(EM_GETUNDONAME, 0, 0));
    say(" canredo ");
    say_int((long)rich(EM_CANREDO, 0, 0));
}

static int same_cf(const CHARFORMAT2W *a, const CHARFORMAT2W *b) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    for (unsigned i = 0; i < sizeof *a; ++i) {
        if (x[i] != y[i]) {
            return 0;
        }
    }
    return 1;
}

/* Every character's format, as runs: each character selected alone, the
 * final paragraph mark included. The selection comes back as it was, and
 * nothing the control says on the way is written. */
static void show_runs(void) {
    const int saved_log = g_log;
    g_log = 0;
    CHARRANGE saved;
    rich(EM_EXGETSEL, 0, (LPARAM)&saved);
    const LONG length = (LONG)rich(WM_GETTEXTLENGTH, 0, 0);
    CHARFORMAT2W prev;
    fill(&prev, sizeof prev);
    LONG start = 0;
    for (LONG cp = 0; cp <= length + 1; ++cp) {
        CHARFORMAT2W cf;
        fill(&cf, sizeof cf);
        if (cp <= length) {
            select_range(cp, cp + 1);
            cf.cbSize = sizeof cf;
            rich(EM_GETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
        }
        if (cp > 0 && (cp > length || !same_cf(&cf, &prev))) {
            line("  run ");
            say_int(start);
            say("-");
            say_int(cp);
            say(" ");
            say_cf(&prev);
            start = cp;
        }
        prev = cf;
    }
    rich(EM_EXSETSEL, 0, (LPARAM)&saved);
    g_log = saved_log;
}

/* Every paragraph's format: the caret put in each paragraph in turn. */
static void show_paras(void) {
    const int saved_log = g_log;
    g_log = 0;
    CHARRANGE saved;
    rich(EM_EXGETSEL, 0, (LPARAM)&saved);
    WCHAR text[1024];
    const LONG length = (LONG)rich(WM_GETTEXT, 1024, (LPARAM)text);
    LONG p = 0;
    LONG crs = 0; /* WM_GETTEXT writes CR LF: count the LFs to map back */
    for (LONG i = 0; i <= length; ++i) {
        if (i == length || text[i] == '\r') {
            const LONG cp = p - crs;
            select_range(cp, cp);
            PARAFORMAT2 pf;
            fill(&pf, sizeof pf);
            pf.cbSize = sizeof pf;
            rich(EM_GETPARAFORMAT, 0, (LPARAM)&pf);
            line("  para ");
            say_int(cp);
            say(" ");
            say_pf(&pf);
            if (i < length && text[i + 1] == '\n') {
                ++i;
                ++crs;
            }
            p = i + 1;
        }
    }
    rich(EM_EXSETSEL, 0, (LPARAM)&saved);
    g_log = saved_log;
}

static CHARFORMAT2W cf_mask(DWORD mask, DWORD effects) {
    CHARFORMAT2W cf;
    zero(&cf, sizeof cf);
    cf.cbSize = sizeof cf;
    cf.dwMask = mask;
    cf.dwEffects = effects;
    return cf;
}

static PARAFORMAT2 pf_mask(DWORD mask) {
    PARAFORMAT2 pf;
    zero(&pf, sizeof pf);
    pf.cbSize = sizeof pf;
    pf.dwMask = mask;
    return pf;
}

static void set_text(const WCHAR *text) {
    line("settext ");
    say_text(text, wlen(text));
    rich(WM_SETTEXT, 0, (LPARAM)text);
}

/* Where `word` starts in `text`. */
static LONG pos_of(const WCHAR *text, const WCHAR *word) {
    const int n = wlen(word);
    for (LONG i = 0; text[i] != 0; ++i) {
        int k = 0;
        while (k < n && text[i + k] == word[k]) {
            ++k;
        }
        if (k == n) {
            return i;
        }
    }
    return -1;
}

/* Sets `cf` on `word` of `text`, the control's text. */
static void format_word(const WCHAR *text, const WCHAR *word, const CHARFORMAT2W *cf) {
    const LONG at = pos_of(text, word);
    select_range(at, at + wlen(word));
    rich(EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)cf);
}

/* Sets `pf` on the paragraph holding `word`. */
static void format_para(const WCHAR *text, const WCHAR *word, const PARAFORMAT2 *pf) {
    const LONG at = pos_of(text, word);
    select_range(at, at);
    rich(EM_SETPARAFORMAT, 0, (LPARAM)pf);
}

/* ---- Streams ------------------------------------------------------------------------------- */

typedef struct stream {
    const unsigned char *data;
    int length;
    int pos;
    int chunk;     /* the most bytes given in one call, 0 for as many as asked */
    int fail_call; /* the call that answers an error, 0 for none */
    int calls;
    unsigned char out[OUT_CAPACITY];
    int out_length;
} stream;

static stream g_stream;

static DWORD CALLBACK read_callback(DWORD_PTR cookie, LPBYTE buffer, LONG cb, LONG *done) {
    stream *s = (stream *)cookie;
    ++s->calls;
    line("  in cb ");
    say_int(cb);
    if (s->fail_call == s->calls) {
        *done = 0;
        say(" fails");
        return 7;
    }
    int n = s->length - s->pos;
    if (n > cb) {
        n = cb;
    }
    if (s->chunk > 0 && n > s->chunk) {
        n = s->chunk;
    }
    for (int i = 0; i < n; ++i) {
        buffer[i] = s->data[s->pos + i];
    }
    s->pos += n;
    *done = n;
    say(" gives ");
    say_int(n);
    return 0;
}

static DWORD CALLBACK write_callback(DWORD_PTR cookie, LPBYTE buffer, LONG cb, LONG *done) {
    stream *s = (stream *)cookie;
    ++s->calls;
    line("  out cb ");
    say_int(cb);
    if (s->fail_call == s->calls) {
        *done = 0;
        say(" fails");
        return 7;
    }
    for (LONG i = 0; i < cb && s->out_length < OUT_CAPACITY; ++i) {
        s->out[s->out_length++] = buffer[i];
    }
    *done = cb;
    return 0;
}

static void stream_in_bytes(const char *label, WPARAM flags, const unsigned char *data, int length, int chunk,
                            int fail_call) {
    line(label);
    say("flags ");
    say_hex(flags);
    say(" bytes ");
    say_int(length);
    stream *s = &g_stream;
    s->data = data;
    s->length = length;
    s->pos = 0;
    s->chunk = chunk;
    s->fail_call = fail_call;
    s->calls = 0;
    EDITSTREAM es;
    es.dwCookie = (DWORD_PTR)s;
    es.dwError = 0x5a5a5a5a;
    es.pfnCallback = read_callback;
    const LRESULT got = rich(EM_STREAMIN, flags, (LPARAM)&es);
    line("  returns ");
    say_int((long)got);
    say(" error ");
    say_hex(es.dwError);
}

static void stream_in(const char *label, WPARAM flags, const char *data) {
    stream_in_bytes(label, flags, (const unsigned char *)data, slen(data), 0, 0);
}

/* Streams out and writes what came; the bytes stay in g_stream. */
static void stream_out_failing(const char *label, WPARAM flags, int fail_call) {
    line(label);
    say("flags ");
    say_hex(flags);
    stream *s = &g_stream;
    s->out_length = 0;
    s->fail_call = fail_call;
    s->calls = 0;
    EDITSTREAM es;
    es.dwCookie = (DWORD_PTR)s;
    es.dwError = 0x5a5a5a5a;
    es.pfnCallback = write_callback;
    const LRESULT got = rich(EM_STREAMOUT, flags, (LPARAM)&es);
    line("  returns ");
    say_int((long)got);
    say(" error ");
    say_hex(es.dwError);
    say(" bytes ");
    say_int(s->out_length);
    say_bytes(s->out, s->out_length);
}

static void stream_out(const char *label, WPARAM flags) {
    stream_out_failing(label, flags, 0);
}

/* Everything about the control's document: its text, the selection, every
 * format, undo, and the RTF it writes. */
static void show_all(void) {
    show_text();
    show_sel();
    show_state();
    show_runs();
    show_paras();
    const int saved_log = g_log;
    g_log = 0;
    stream_out("  rtf ", SF_RTF);
    g_log = saved_log;
}

/* ---- Text out ------------------------------------------------------------------------------ */

static void text_out(void) {
    line("text out");
    set_text(W("Hello\rw\x00f6rld \x0101\x20ac\ttab\r\rend"));
    stream_out("out text ", SF_TEXT);
    stream_out("out unicode ", SF_TEXT | SF_UNICODE);
    select_range(2, 9);
    stream_out("out selection 2-9 ", SF_TEXT | SFF_SELECTION);
    select_range(0, -1);
    stream_out("out selection all ", SF_TEXT | SFF_SELECTION);
    select_range(23, 23);
    stream_out("out selection empty ", SF_TEXT | SFF_SELECTION);
    stream_out_failing("out text failing ", SF_TEXT, 1);
    set_text(W(""));
    stream_out("out empty text ", SF_TEXT);
    stream_out("out empty rtf ", SF_RTF);
}

/* ---- Text in ------------------------------------------------------------------------------- */

static void text_in(void) {
    line("text in");
    set_text(W("abc"));
    CHARFORMAT2W bold = cf_mask(CFM_BOLD, CFE_BOLD);
    select_range(0, 2);
    rich(EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&bold);
    rich(EM_SETMODIFY, 0, 0);
    stream_in("in text ", SF_TEXT, "one\r\ntwo\nthree\rfour");
    show_text();
    show_sel();
    show_state();
    show_runs();

    stream_in_bytes("in pieces ", SF_TEXT, (const unsigned char *)"ab\r\ncd\r\ne", 9, 3, 0);
    show_text();

    static const unsigned char k_unicode[] = {'h', 0, 'i', 0, '\r', 0, '\n', 0, 0xe9, 0, 0x01, 0x01};
    stream_in_bytes("in unicode ", SF_TEXT | SF_UNICODE, k_unicode, sizeof k_unicode, 0, 0);
    show_text();

    stream_in("in 1252 ", SF_TEXT, "caf\xe9 \x80 \x93q\x94");
    show_text();

    set_text(W("start end"));
    rich(EM_SETMODIFY, 0, 0);
    select_range(6, 9);
    stream_in("in selection ", SF_TEXT | SFF_SELECTION, "middle\r\nx");
    show_text();
    show_sel();
    show_state();
    line("undo");
    rich(EM_UNDO, 0, 0);
    show_text();
    show_sel();

    set_text(W("keep"));
    stream_in_bytes("in failing ", SF_TEXT, (const unsigned char *)"abcdef", 6, 2, 2);
    show_text();
    stream_in("in rtf as text ", SF_TEXT, "{\\rtf1 x}");
    show_text();
    stream_in("in nothing ", SF_TEXT, "");
    show_text();
    show_state();
}

/* ---- RTF out ------------------------------------------------------------------------------- */

static const WCHAR k_doc[] = L"Bold italic under red big face back strike sub\r"
                             L"Centered para\r"
                             L"Indented with\ttab\r"
                             L"Bullet item\r"
                             L"Special \\ { } \x00e9 \x20ac end";

static const WCHAR k_more[] = L"one all two lang hide three\r"
                              L"mixed\tpara\r"
                              L"rule one\r"
                              L"rule two\r"
                              L"rule three\r"
                              L"rule four\r"
                              L"rule five\r"
                              L"soft\x000b"
                              L"break";

/* Every effect at once, then none, and the line spacing rules. */
static void rtf_out_more(void) {
    set_text(k_more);
    const int saved_log = g_log;
    g_log = 0;
    CHARFORMAT2W cf = cf_mask(CFM_BOLD | CFM_ITALIC | CFM_UNDERLINE | CFM_STRIKEOUT | CFM_PROTECTED | CFM_COLOR |
                                  CFM_BACKCOLOR | CFM_SIZE | CFM_FACE | CFM_CHARSET | CFM_SUPERSCRIPT | CFM_LCID,
                              CFE_BOLD | CFE_ITALIC | CFE_UNDERLINE | CFE_STRIKEOUT | CFE_PROTECTED | CFE_SUPERSCRIPT);
    cf.crTextColor = RGB(0, 128, 0);
    cf.crBackColor = RGB(0, 0, 255);
    cf.yHeight = 300;
    cf.bPitchAndFamily = VARIABLE_PITCH | FF_ROMAN;
    copy_face(cf.szFaceName, W("Times New Roman"));
    cf.lcid = 0x0c0a;
    format_word(k_more, W("all"), &cf);
    cf = cf_mask(CFM_LCID, 0);
    cf.lcid = 0x0c0a;
    format_word(k_more, W("lang"), &cf);
    cf = cf_mask(CFM_HIDDEN, CFE_HIDDEN);
    format_word(k_more, W("hide"), &cf);
    PARAFORMAT2 mixed = pf_mask(PFM_ALIGNMENT | PFM_STARTINDENT | PFM_RIGHTINDENT | PFM_OFFSET | PFM_TABSTOPS |
                                PFM_SPACEBEFORE | PFM_SPACEAFTER | PFM_LINESPACING | PFM_NUMBERING);
    mixed.wAlignment = PFA_RIGHT;
    mixed.dxStartIndent = 360;
    mixed.dxRightIndent = 180;
    mixed.dxOffset = 270;
    mixed.cTabCount = 2;
    mixed.rgxTabs[0] = 720 | 0x01000000 | 0x10000000;
    mixed.rgxTabs[1] = 2160 | 0x03000000;
    mixed.dySpaceBefore = 60;
    mixed.dySpaceAfter = 90;
    mixed.bLineSpacingRule = 4;
    mixed.dyLineSpacing = 280;
    mixed.wNumbering = PFN_BULLET;
    format_para(k_more, W("mixed"), &mixed);
    static const BYTE k_rules[5] = {1, 2, 3, 4, 5};
    static const LONG k_spacing[5] = {0, 0, 300, 300, 40};
    static const WCHAR *const k_words[5] = {L"rule one", L"rule two", L"rule three", L"rule four", L"rule five"};
    for (int i = 0; i < 5; ++i) {
        PARAFORMAT2 pf = pf_mask(PFM_LINESPACING);
        pf.bLineSpacingRule = k_rules[i];
        pf.dyLineSpacing = k_spacing[i];
        format_para(k_more, (const WCHAR *)k_words[i], &pf);
    }
    g_log = saved_log;
    show_text();
    show_paras();
    stream_out("out effects ", SF_RTF);
    static char saved[OUT_CAPACITY];
    for (int i = 0; i < g_stream.out_length; ++i) {
        saved[i] = (char)g_stream.out[i];
    }
    saved[g_stream.out_length] = 0;
    stream_out("out effects text ", SF_TEXT);
    stream_out("out effects unicode ", SF_TEXT | SF_UNICODE);
    stream_in("in effects ", SF_RTF, saved);
    show_all();
}

static void rtf_out(void) {
    line("rtf out");
    set_text(W("Plain text\rSecond"));
    stream_out("out plain ", SF_RTF);

    set_text(k_doc);
    const int saved_log = g_log;
    g_log = 0;
    CHARFORMAT2W cf = cf_mask(CFM_BOLD, CFE_BOLD);
    format_word(k_doc, W("Bold"), &cf);
    cf = cf_mask(CFM_ITALIC, CFE_ITALIC);
    format_word(k_doc, W("italic"), &cf);
    cf = cf_mask(CFM_UNDERLINE, CFE_UNDERLINE);
    format_word(k_doc, W("under"), &cf);
    cf = cf_mask(CFM_COLOR, 0);
    cf.crTextColor = RGB(255, 0, 0);
    format_word(k_doc, W("red"), &cf);
    cf = cf_mask(CFM_SIZE, 0);
    cf.yHeight = 280;
    format_word(k_doc, W("big"), &cf);
    cf = cf_mask(CFM_FACE | CFM_CHARSET, 0);
    cf.bPitchAndFamily = FIXED_PITCH | FF_MODERN;
    copy_face(cf.szFaceName, W("Courier New"));
    format_word(k_doc, W("face"), &cf);
    cf = cf_mask(CFM_BACKCOLOR, 0);
    cf.crBackColor = RGB(255, 255, 0);
    format_word(k_doc, W("back"), &cf);
    cf = cf_mask(CFM_STRIKEOUT, CFE_STRIKEOUT);
    format_word(k_doc, W("strike"), &cf);
    cf = cf_mask(CFM_SUBSCRIPT, CFE_SUBSCRIPT);
    format_word(k_doc, W("sub"), &cf);

    PARAFORMAT2 pf = pf_mask(PFM_ALIGNMENT);
    pf.wAlignment = PFA_CENTER;
    format_para(k_doc, W("Centered"), &pf);
    pf = pf_mask(PFM_STARTINDENT | PFM_RIGHTINDENT | PFM_OFFSET | PFM_TABSTOPS | PFM_SPACEBEFORE | PFM_SPACEAFTER |
                 PFM_LINESPACING);
    pf.dxStartIndent = 720;
    pf.dxRightIndent = 360;
    pf.dxOffset = -360;
    pf.cTabCount = 2;
    pf.rgxTabs[0] = 1440;
    pf.rgxTabs[1] = 2880;
    pf.dySpaceBefore = 120;
    pf.dySpaceAfter = 240;
    pf.dyLineSpacing = 0;
    pf.bLineSpacingRule = 1;
    format_para(k_doc, W("Indented"), &pf);
    pf = pf_mask(PFM_NUMBERING | PFM_OFFSET);
    pf.wNumbering = PFN_BULLET;
    pf.dxOffset = 360;
    format_para(k_doc, W("Bullet"), &pf);
    g_log = saved_log;

    rich(EM_SETMODIFY, 0, 0);
    stream_out("out formatted ", SF_RTF);
    show_state();
    const LONG italic = pos_of(k_doc, W("italic"));
    select_range(italic, italic + 12);
    stream_out("out selection italic under ", SF_RTF | SFF_SELECTION);
    const LONG para = pos_of(k_doc, W("sub"));
    select_range(para, para + 8);
    stream_out("out selection across ", SF_RTF | SFF_SELECTION);
    select_range(0, -1);
    stream_out("out selection all ", SF_RTF | SFF_SELECTION);
    select_range(0, 0);
    stream_out("out no objects ", SF_RTFNOOBJS);
    stream_out("out plain rtf ", SF_RTF | SFF_PLAINRTF);
    rtf_out_more();
}

/* ---- RTF in -------------------------------------------------------------------------------- */

static const char k_minimal[] = "{\\rtf1 Hello\\par World}";

static const char k_wordpad[] =
    "{\\rtf1\\ansi\\ansicpg1252\\deff0\\deflang1033{\\fonttbl{\\f0\\fswiss\\fcharset0 Arial;}}\r\n"
    "{\\*\\generator Msftedit 5.41.15.1507;}\\viewkind4\\uc1\\pard\\f0\\fs20 Hello World\\par\r\n"
    "}\r\n";

static const char k_fonts[] =
    "{\\rtf1\\ansi\\deff0{\\fonttbl{\\f0\\fswiss\\fcharset0 Arial;}{\\f1\\fmodern\\fprq1\\fcharset0 Courier New;}"
    "{\\f2\\froman\\fprq2 Times New Roman;}}\r\n"
    "{\\colortbl ;\\red255\\green0\\blue0;\\red0\\green0\\blue255;}\r\n"
    "\\pard\\f0\\fs20 plain {\\b bold} {\\i italic \\ul under\\ulnone} \\cf1 red\\cf0  "
    "\\highlight2 back\\highlight0  \\strike gone\\strike0  \\f1\\fs28 mono\\f2\\fs20  times "
    "{\\super up} {\\sub down} \\plain after plain {\\b\\i both\\b0  italic}\\par\r\n"
    "\\uldb double\\ul0  {\\ulw words} {\\v hidden} end\\par\r\n"
    "}";

static const char k_escapes[] =
    "{\\rtf1\\ansi \\'e9 \\u257? \\uc2\\u8364\\'80\\'80 x\\uc1  \\\\ \\{ \\} a\\tab b \\~ \\- \\_ "
    "\\emdash \\endash \\bullet \\lquote \\rquote \\ldblquote \\rdblquote  \\line next\\par\r\n"
    "split\r\nword\\par\r\n"
    "}";

static const char k_groups[] =
    "{\\rtf1{\\info{\\title T}{\\author A}}{\\stylesheet{\\s0 Normal;}}{\\*\\unknown skip {nested} me}"
    "\\foo kept {\\*\\bar} text \\par}";

static const char k_paragraphs[] =
    "{\\rtf1\\ansi\\deff0{\\fonttbl{\\f0\\fswiss Arial;}{\\f1\\fnil\\fcharset2 Symbol;}}\r\n"
    "\\pard\\qc centered\\par\r\n"
    "\\pard\\qr right\\par\r\n"
    "\\pard\\qj justified\\par\r\n"
    "\\pard\\li720\\ri360\\fi-360\\tx1440\\tqr\\tx2880 indented\\tab x\\par\r\n"
    "\\pard\\sb120\\sa240\\sl360\\slmult1 spaced\\par\r\n"
    "\\pard{\\pntext\\f1\\'B7\\tab}{\\*\\pn\\pnlvlblt\\pnf1\\pnindent0{\\pntxtb\\'B7}}\\fi-360\\li360 bullet\\par\r\n"
    "\\pard\\sl-300\\slmult0 exact\\par\\pard\\sl300\\slmult0 least\\par\\pard\\sl0\\slmult0 zero\\par\r\n"
    "\\pard\\sl480\\slmult1 double\\par\r\n"
    "\\pard last}";

/* A 2 by 2 DIB, 24 bits: blue, green / red, white. */
#define DIB_HEX                                                                                                        \
    "28000000020000000200000001001800000000001000000000000000000000000000000000000000"                                 \
    "ff000000ff0000000000ffffffff0000"

static const char k_pict[] = "{\\rtf1 a{\\pict\\dibitmap0\\picw53\\pich53\\picwgoal600\\pichgoal300 " DIB_HEX
                             "}b\\par}";

static const char k_object[] =
    "{\\rtf1 x{\\object\\objemb{\\*\\objclass Unknown.Thing}\\objw600\\objh300{\\*\\objdata 01050000020000000000}"
    "{\\result {\\b result} text}}y\\par}";

static const char k_not_rtf[] = "plain {not} rtf";
static const char k_unbalanced[] = "{\\rtf1 open {\\b bold";
static const char k_deff[] = "{\\rtf1\\deff1{\\fonttbl{\\f0 Alpha;}{\\f1 Times New Roman;}} default font text}";

static void show_positions(int n) {
    line("  pos");
    for (int i = 0; i < n; ++i) {
        POINTL p = {-7, -7};
        rich(EM_POSFROMCHAR, (WPARAM)&p, (LPARAM)i);
        say(" ");
        say_int(p.x);
        say(",");
        say_int(p.y);
    }
}

static void rtf_document(const char *label, const char *data) {
    set_text(W("x"));
    rich(EM_SETMODIFY, 0, 0);
    stream_in(label, SF_RTF, data);
    show_all();
}

static void rtf_in(void) {
    line("rtf in");
    rtf_document("in minimal ", k_minimal);
    rtf_document("in wordpad ", k_wordpad);
    rtf_document("in fonts ", k_fonts);
    rtf_document("in escapes ", k_escapes);
    rtf_document("in groups ", k_groups);
    rtf_document("in paragraphs ", k_paragraphs);
    rtf_document("in pict ", k_pict);
    show_positions(4);
    rtf_document("in object ", k_object);
    rtf_document("in not rtf ", k_not_rtf);
    rtf_document("in unbalanced ", k_unbalanced);
    rtf_document("in deff ", k_deff);
    rtf_document("in empty ", "");

    set_text(W("x"));
    stream_in_bytes("in fonts in pieces ", SF_RTF, (const unsigned char *)k_fonts, slen(k_fonts), 7, 0);
    show_text();

    set_text(W("AB"));
    rich(EM_SETMODIFY, 0, 0);
    select_range(1, 1);
    stream_in("in selection ", SF_RTF | SFF_SELECTION, "{\\rtf1 {\\b x}\\par y\\par}");
    show_all();
    line("undo");
    rich(EM_UNDO, 0, 0);
    show_text();
    show_sel();

    set_text(W("AB"));
    select_range(1, 1);
    stream_in("in selection no par ", SF_RTF | SFF_SELECTION, "{\\rtf1 {\\i y}}");
    show_text();
    show_runs();

    /* WordPad's paste at the end, into an indented paragraph with tab
     * stops: a stream with no \\pard of its own (WP10). */
    set_text(W("A\rB"));
    PARAFORMAT2 pf;
    zero(&pf, sizeof pf);
    pf.cbSize = sizeof pf;
    pf.dwMask = PFM_STARTINDENT | PFM_TABSTOPS;
    pf.dxStartIndent = 1440;
    pf.cTabCount = 2;
    pf.rgxTabs[0] = 2880;
    pf.rgxTabs[1] = 3600;
    format_para(W("A\rB"), W("B"), &pf);
    select_range(2, 2);
    stream_in("in selection indented ", SF_RTF | SFF_SELECTION,
              "{\\rtf1\\ansi{\\fonttbl{\\f0\\fswiss\\fcharset0 Arial;}}\\f0\\fs20 T \\b n\\b0 .\\par}");
    show_text();
    show_paras();
    stream_out("out indented ", SF_RTF);
}

/* ---- The clipboard ------------------------------------------------------------------------- */

static void clipboard(void) {
    line("clipboard");
    rich(EM_SETEVENTMASK, 0, 0);
    stream_in("in fonts ", SF_RTF, k_fonts);
    rich(EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_SELCHANGE);
    select_range(6, 17);
    line("copy 6-17");
    rich(WM_COPY, 0, 0);
    const UINT rtf = RegisterClipboardFormatW(W("Rich Text Format"));
    if (OpenClipboard(g_main)) {
        line("  unicode ");
        say_yes(IsClipboardFormatAvailable(CF_UNICODETEXT));
        say(" rtf ");
        say_yes(IsClipboardFormatAvailable(rtf));
        HANDLE h = GetClipboardData(rtf);
        if (h != NULL) {
            const unsigned char *bytes = GlobalLock(h);
            int n = 0;
            const int size = (int)GlobalSize(h);
            while (n < size && bytes[n] != 0) {
                ++n;
            }
            line("  rtf bytes ");
            say_int(n);
            say_bytes(bytes, n);
            GlobalUnlock(h);
        }
        CloseClipboard();
    }
    select_range(-1, -1);
    line("paste at end");
    rich(WM_PASTE, 0, 0);
    show_text();
    show_sel();
    show_runs();
}

/* ---- The corpus ---------------------------------------------------------------------------- */

static HANDLE g_file;

static DWORD CALLBACK file_callback(DWORD_PTR cookie, LPBYTE buffer, LONG cb, LONG *done) {
    (void)cookie;
    DWORD got = 0;
    if (!ReadFile(g_file, buffer, (DWORD)cb, &got, NULL)) {
        *done = 0;
        return 1;
    }
    *done = (LONG)got;
    return 0;
}

static int same_bytes(const unsigned char *a, int n, const unsigned char *b, int m) {
    if (n != m) {
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

/* A document of the corpus: read from its file, shown, written, and read
 * and written again, which must give the same bytes. */
static void corpus_file(const WCHAR *name) {
    line("corpus ");
    say_text(name, wlen(name));
    set_text(W("x"));
    g_file = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (g_file == INVALID_HANDLE_VALUE) {
        say(" missing");
        return;
    }
    EDITSTREAM es;
    es.dwCookie = 0;
    es.dwError = 0x5a5a5a5a;
    es.pfnCallback = file_callback;
    const LRESULT got = rich(EM_STREAMIN, SF_RTF, (LPARAM)&es);
    CloseHandle(g_file);
    line("  returns ");
    say_int((long)got);
    say(" error ");
    say_hex(es.dwError);
    show_all();
    static char first[OUT_CAPACITY];
    const int first_length = g_stream.out_length;
    for (int i = 0; i < first_length; ++i) {
        first[i] = (char)g_stream.out[i];
    }
    first[first_length] = 0;
    const int saved_log = g_log;
    g_log = 0;
    set_text(W("x"));
    stream_in("  again ", SF_RTF, first);
    stream_out("  again ", SF_RTF);
    g_log = saved_log;
    line("  round trip ");
    say(same_bytes((const unsigned char *)first, first_length, g_stream.out, g_stream.out_length) ? "same" : "differs");
}

/* The words of the command line after "corpus": the files to read. */
static void corpus(void) {
    const WCHAR *c = GetCommandLineW();
    int after = 0;
    WCHAR name[64];
    while (*c != 0) {
        while (*c == ' ') {
            ++c;
        }
        int n = 0;
        while (*c != 0 && *c != ' ') {
            if (n < 63) {
                name[n++] = *c;
            }
            ++c;
        }
        name[n] = 0;
        if (n == 0) {
            break;
        }
        if (after) {
            corpus_file(name);
            pump();
        }
        if (n == 6 && name[0] == 'c' && name[1] == 'o' && name[2] == 'r' && name[3] == 'p' && name[4] == 'u' &&
            name[5] == 's') {
            after = 1;
        }
    }
}

static int has_corpus(void) {
    const WCHAR *c = GetCommandLineW();
    for (int i = 0; c[i] != 0; ++i) {
        if (c[i] == ' ' && c[i + 1] == 'c' && c[i + 2] == 'o' && c[i + 3] == 'r' && c[i + 4] == 'p' &&
            c[i + 5] == 'u' && c[i + 6] == 's' && (c[i + 7] == ' ' || c[i + 7] == 0)) {
            return 1;
        }
    }
    return 0;
}

/* ---- Setting up ---------------------------------------------------------------------------- */

static void add_liberation(void) {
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
}

static void make_main(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = g_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = W("RichStreamFixture");
    RegisterClassW(&wc);
    RECT frame = {0, 0, CLIENT_WIDTH, CLIENT_HEIGHT};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&frame, style, FALSE);
    g_main = CreateWindowExW(0, W("RichStreamFixture"), W("richstream"), style, 40, 40, frame.right - frame.left,
                             frame.bottom - frame.top, NULL, NULL, g_instance, NULL);
    LOGFONTW lf = {0};
    lf.lfHeight = -13;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = ANSI_CHARSET;
    copy_face(lf.lfFaceName, W("Liberation Sans"));
    g_font = CreateFontIndirectW(&lf);
}

/* With the argument "ole", OLE is initialized first, through ole32.dll
 * found at run time so that the image imports the same DLLs either way. */
static void initialize_ole(void) {
    const WCHAR *c = GetCommandLineW();
    for (int i = 0; c[i] != 0; ++i) {
        if (c[i] == ' ' && c[i + 1] == 'o' && c[i + 2] == 'l' && c[i + 3] == 'e' && (c[i + 4] == ' ' || c[i + 4] == 0)) {
            typedef LONG(WINAPI * initialize)(void *reserved);
            const initialize init = (initialize)GetProcAddress(LoadLibraryW(W("ole32.dll")), "OleInitialize");
            say("OleInitialize ");
            say_hex((unsigned long)(init != NULL ? init(NULL) : (LONG)0x8007007fL));
            say("\r\n");
            return;
        }
    }
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    initialize_ole();
    add_liberation();
    say("richstream.exe: msftedit.dll ");
    say(LoadLibraryW(W("msftedit.dll")) != NULL ? "loaded" : "missing");
    make_main();
    g_rich = CreateWindowExW(0, MSFTEDIT_CLASS, W(""),
                             WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_NOHIDESEL |
                                 ES_SAVESEL,
                             10, 10, 360, 280, g_main, (HMENU)ID_RICH, g_instance, NULL);
    say(" ");
    say(g_rich != NULL ? "made" : "failed");
    if (g_rich == NULL) {
        ExitProcess(1);
    }
    ShowWindow(g_main, SW_SHOWNORMAL);
    UpdateWindow(g_main);
    pump();
    rich(WM_SETFONT, (WPARAM)g_font, 0);
    pump();
    rich(EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_SELCHANGE);
    if (has_corpus()) {
        corpus();
        line("destroy");
        DestroyWindow(g_main);
        pump();
        say("\r\n");
        ExitProcess(0);
    }
    g_log = 1;

    text_out();
    pump();
    text_in();
    pump();
    rtf_out();
    pump();
    rtf_in();
    pump();
    clipboard();
    pump();

    g_log = 0;
    line("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
