/*
 * richformat.exe -- The WP7b fixture of the RichEdit control's formats
 * (WIN32_WORDPAD_ROADMAP.md, WP7): a RICHEDIT50W window from msftedit.dll,
 * Microsoft's on Windows XP (the system's own) and SSW's here, asked what
 * WordPad asks of it about character and paragraph formats.
 *
 * It reads the default formats before and after WM_SETFONT, sets character
 * formats by range and reads every character's back, reads ranges whose
 * characters differ, follows the format text takes when it is typed or
 * replaced, sets and reads paragraph formats, undoes and redoes format
 * changes, and asks where characters land on screen with sizes, alignment,
 * indents, tab stops, bullets, spacing and the word-wrap modes. The parent
 * writes the control's notifications as they come.
 *
 * Every structure the control fills is first filled with 0x5a, so a field
 * it leaves alone shows. The font is Liberation Sans, regular and bold,
 * whose widths are Windows XP's here at the sizes used (WP6); Windows XP is
 * given the faces from the files next to the program.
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
            static const char k_hex[] = "0123456789abcdef";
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

static int wlen(const WCHAR *s) {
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
            } else if (n->code == EN_REQUESTRESIZE) {
                const REQRESIZE *r = (const REQRESIZE *)l;
                say("EN_REQUESTRESIZE ");
                say_int(r->rc.right - r->rc.left);
                say("x");
                say_int(r->rc.bottom - r->rc.top);
            } else {
                say_hex(n->code);
            }
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT marker = {0, 0, 4, 4};
        HBRUSH magenta = CreateSolidBrush(RGB(255, 0, 255));
        FillRect(dc, &marker, magenta);
        DeleteObject(magenta);
        EndPaint(h, &ps);
        return 0;
    }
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

/* ---- Formats in and out ------------------------------------------------------------------- */

static void say_cf(const CHARFORMAT2W *cf, int two) {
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
    if (!two) {
        return;
    }
    say(" weight ");
    say_int(cf->wWeight);
    say(" spacing ");
    say_int(cf->sSpacing);
    say(" back ");
    say_hex(cf->crBackColor);
    say(" lcid ");
    say_hex(cf->lcid);
    say(" reserved ");
    say_hex(cf->dwReserved);
    say(" style ");
    say_int(cf->sStyle);
    say(" kerning ");
    say_int(cf->wKerning);
    say(" utype ");
    say_int(cf->bUnderlineType);
    say(" anim ");
    say_int(cf->bAnimation);
    say(" rev ");
    say_int(cf->bRevAuthor);
    say(" res1 ");
    say_int(cf->bReserved1);
}

/* EM_GETCHARFORMAT with `which` (SCF_DEFAULT or SCF_SELECTION) into a
 * structure of `size` bytes. */
static void get_cf(const char *label, WPARAM which, UINT size) {
    CHARFORMAT2W cf;
    fill(&cf, sizeof cf);
    cf.cbSize = size;
    const LRESULT got = rich(EM_GETCHARFORMAT, which, (LPARAM)&cf);
    line(label);
    say("returns ");
    say_hex((unsigned long)got);
    say(" cb ");
    say_int((long)cf.cbSize);
    if (size == sizeof(CHARFORMAT2W) || size == sizeof(CHARFORMATW)) {
        say(" ");
        say_cf(&cf, size == sizeof(CHARFORMAT2W));
    } else {
        say(" mask ");
        say_hex(cf.dwMask);
    }
}

static void say_pf(const PARAFORMAT2 *pf, int two) {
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
    if (n < MAX_TAB_STOPS) {
        say(" next ");
        say_hex((unsigned long)pf->rgxTabs[n]);
    }
    if (!two) {
        return;
    }
    say(" before ");
    say_int(pf->dySpaceBefore);
    say(" after ");
    say_int(pf->dySpaceAfter);
    say(" spacing ");
    say_int(pf->dyLineSpacing);
    say(" style ");
    say_int(pf->sStyle);
    say(" rule ");
    say_int(pf->bLineSpacingRule);
    say(" outline ");
    say_int(pf->bOutlineLevel);
    say(" shading ");
    say_int(pf->wShadingWeight);
    say(",");
    say_int(pf->wShadingStyle);
    say(" numstart ");
    say_int(pf->wNumberingStart);
    say(" numstyle ");
    say_int(pf->wNumberingStyle);
    say(" numtab ");
    say_int(pf->wNumberingTab);
    say(" border ");
    say_int(pf->wBorderSpace);
    say(",");
    say_int(pf->wBorderWidth);
    say(",");
    say_int(pf->wBorders);
}

static void get_pf(const char *label, UINT size) {
    PARAFORMAT2 pf;
    fill(&pf, sizeof pf);
    pf.cbSize = size;
    const LRESULT got = rich(EM_GETPARAFORMAT, 0, (LPARAM)&pf);
    line(label);
    say("returns ");
    say_hex((unsigned long)got);
    say(" cb ");
    say_int((long)pf.cbSize);
    if (size == sizeof(PARAFORMAT2) || size == sizeof(PARAFORMAT)) {
        say(" ");
        say_pf(&pf, size == sizeof(PARAFORMAT2));
    } else {
        say(" mask ");
        say_hex(pf.dwMask);
    }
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
    say(" redoname ");
    say_int((long)rich(EM_GETREDONAME, 0, 0));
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
            say_cf(&prev, 1);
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
            say_pf(&pf, 1);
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

static void set_cf(const char *label, WPARAM which, const CHARFORMAT2W *cf) {
    line(label);
    const LRESULT got = rich(EM_SETCHARFORMAT, which, (LPARAM)cf);
    line("  returns ");
    say_hex((unsigned long)got);
}

static CHARFORMAT2W cf_mask(DWORD mask, DWORD effects) {
    CHARFORMAT2W cf;
    zero(&cf, sizeof cf);
    cf.cbSize = sizeof cf;
    cf.dwMask = mask;
    cf.dwEffects = effects;
    return cf;
}

/* Selects [a, b) and sets the format there. */
static void format_range(const char *label, LONG a, LONG b, const CHARFORMAT2W *cf) {
    select_range(a, b);
    line(label);
    say(" ");
    say_int(a);
    say("-");
    say_int(b);
    const LRESULT got = rich(EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)cf);
    say(" returns ");
    say_hex((unsigned long)got);
}

static void set_pf(const char *label, const PARAFORMAT2 *pf) {
    line(label);
    const LRESULT got = rich(EM_SETPARAFORMAT, 0, (LPARAM)pf);
    say(" returns ");
    say_hex((unsigned long)got);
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

static void type(const char *keys) {
    line("type ");
    for (const char *c = keys; *c != 0; ++c) {
        WCHAR one = (WCHAR)(unsigned char)*c;
        say_text(&one, 1);
        rich(WM_CHAR, (WPARAM)(unsigned char)*c, 1);
    }
}

static void caret_at(LONG cp) {
    line("caret ");
    say_int(cp);
    select_range(cp, cp);
}

static void replace(const WCHAR *text) {
    line("replacesel ");
    say_text(text, wlen(text));
    rich(EM_REPLACESEL, TRUE, (LPARAM)text);
}

/* Where each line starts and ends on screen: its first character, its last
 * boundary, and the y of the line under it. */
static void show_layout(void) {
    const LRESULT count = rich(EM_GETLINECOUNT, 0, 0);
    line("  lines ");
    say_int((long)count);
    for (LRESULT i = 0; i < count; ++i) {
        const LRESULT index = rich(EM_LINEINDEX, (WPARAM)i, 0);
        const LRESULT length = rich(EM_LINELENGTH, (WPARAM)index, 0);
        POINTL first = {-7, -7};
        POINTL last = {-7, -7};
        rich(EM_POSFROMCHAR, (WPARAM)&first, (LPARAM)index);
        rich(EM_POSFROMCHAR, (WPARAM)&last, (LPARAM)(index + length));
        line("   line ");
        say_int((long)i);
        say(" index ");
        say_int((long)index);
        say(" length ");
        say_int((long)length);
        say(" from ");
        say_int(first.x);
        say(",");
        say_int(first.y);
        say(" to ");
        say_int(last.x);
        say(",");
        say_int(last.y);
    }
}

/* The x of each of the given characters. */
static void show_xs(const LONG *cps, int n) {
    line("  x");
    for (int i = 0; i < n; ++i) {
        POINTL p = {-7, -7};
        rich(EM_POSFROMCHAR, (WPARAM)&p, cps[i]);
        say(" ");
        say_int(cps[i]);
        say(":");
        say_int(p.x);
        say(",");
        say_int(p.y);
    }
}

/* ---- The tests ---------------------------------------------------------------------------- */

static void defaults(void) {
    line("defaults before setfont");
    get_cf("  default cf2 ", SCF_DEFAULT, sizeof(CHARFORMAT2W));
    get_cf("  selection cf2 ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    get_cf("  default cf ", SCF_DEFAULT, sizeof(CHARFORMATW));
    get_cf("  default cb 0 ", SCF_DEFAULT, 0);
    get_cf("  default cb 60 ", SCF_DEFAULT, 60);
    get_pf("  pf2 ", sizeof(PARAFORMAT2));
    get_pf("  pf ", sizeof(PARAFORMAT));
    get_pf("  pf cb 0 ", 0);

    g_log = 1;
    line("setfont");
    rich(WM_SETFONT, (WPARAM)g_font, TRUE);
    get_cf("  default cf2 ", SCF_DEFAULT, sizeof(CHARFORMAT2W));
    get_cf("  selection cf2 ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    get_cf("  selection cf ", SCF_SELECTION, sizeof(CHARFORMATW));
    get_pf("  pf2 ", sizeof(PARAFORMAT2));
    show_state();
}

static void bad_calls(void) {
    line("bad calls");
    set_text(W("abc"));
    CHARFORMAT2W cf = cf_mask(CFM_BOLD, CFE_BOLD);
    cf.cbSize = 0;
    select_range(0, 2);
    set_cf("  setcf cb 0 ", SCF_SELECTION, &cf);
    cf.cbSize = 60;
    set_cf("  setcf cb 60 ", SCF_SELECTION, &cf);
    cf.cbSize = sizeof(CHARFORMATW);
    cf.dwMask = CFM_ITALIC;
    cf.dwEffects = CFE_ITALIC;
    set_cf("  setcf cf italic ", SCF_SELECTION, &cf);
    cf = cf_mask(0, 0);
    set_cf("  setcf mask 0 ", SCF_SELECTION, &cf);
    PARAFORMAT2 pf = pf_mask(PFM_ALIGNMENT);
    pf.wAlignment = 9;
    set_pf("  setpf align 9", &pf);
    pf.wAlignment = 0;
    set_pf("  setpf align 0", &pf);
    pf.cbSize = 0;
    pf.wAlignment = PFA_CENTER;
    set_pf("  setpf cb 0", &pf);
    pf = pf_mask(PFM_TABSTOPS);
    pf.cTabCount = 40;
    for (int i = 0; i < MAX_TAB_STOPS; ++i) {
        pf.rgxTabs[i] = 100 * (i + 1);
    }
    set_pf("  setpf 40 tabs", &pf);
    get_pf("  pf2 ", sizeof(PARAFORMAT2));
    pf.cTabCount = -1;
    set_pf("  setpf -1 tabs", &pf);
    get_pf("  pf2 ", sizeof(PARAFORMAT2));
    show_runs();
    show_state();
}

static void char_formats(void) {
    line("char formats");
    set_text(W("The quick brown fox\rjumps over the lazy dog\rlast"));
    show_state();
    CHARFORMAT2W cf = cf_mask(CFM_BOLD, CFE_BOLD);
    format_range("bold", 4, 9, &cf);
    show_sel();
    show_state();
    show_runs();
    select_range(2, 6);
    get_cf("  mixed 2-6 ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    select_range(4, 9);
    get_cf("  bold 4-9 ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    select_range(0, 49);
    get_cf("  all ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    get_cf("  default ", SCF_DEFAULT, sizeof(CHARFORMAT2W));
    for (LONG cp = 3; cp <= 10; ++cp) {
        select_range(cp, cp);
        line("  caret ");
        say_int(cp);
        CHARFORMAT2W got;
        fill(&got, sizeof got);
        got.cbSize = sizeof got;
        rich(EM_GETCHARFORMAT, SCF_SELECTION, (LPARAM)&got);
        say(" ");
        say_cf(&got, 1);
    }

    cf = cf_mask(CFM_ITALIC | CFM_BOLD, CFE_ITALIC);
    format_range("italic, not bold", 6, 15, &cf);
    cf = cf_mask(CFM_UNDERLINE | CFM_UNDERLINETYPE, CFE_UNDERLINE);
    cf.bUnderlineType = CFU_UNDERLINEDOUBLE;
    format_range("double underline", 10, 15, &cf);
    cf = cf_mask(CFM_STRIKEOUT | CFM_PROTECTED, CFE_STRIKEOUT);
    format_range("strikeout", 16, 19, &cf);
    cf = cf_mask(CFM_COLOR, 0);
    cf.crTextColor = RGB(255, 0, 0);
    format_range("red", 20, 25, &cf);
    cf = cf_mask(CFM_COLOR, CFE_AUTOCOLOR);
    cf.crTextColor = RGB(0, 0, 255);
    format_range("autocolor", 22, 23, &cf);
    cf = cf_mask(CFM_SIZE, 0);
    cf.yHeight = 360;
    format_range("size 360", 0, 3, &cf);
    cf = cf_mask(CFM_FACE | CFM_CHARSET, 0);
    copy_face(cf.szFaceName, W("Courier New"));
    cf.bCharSet = 0;
    cf.bPitchAndFamily = FF_MODERN | FIXED_PITCH;
    format_range("face", 26, 30, &cf);
    cf = cf_mask(CFM_WEIGHT, 0);
    cf.wWeight = 600;
    format_range("weight 600", 31, 35, &cf);
    cf = cf_mask(CFM_WEIGHT, 0);
    cf.wWeight = 500;
    format_range("weight 500", 36, 40, &cf);
    cf = cf_mask(CFM_OFFSET | CFM_SUPERSCRIPT, CFE_SUPERSCRIPT);
    cf.yOffset = 60;
    format_range("superscript", 44, 46, &cf);
    cf = cf_mask(CFM_BACKCOLOR, 0);
    cf.crBackColor = RGB(255, 255, 0);
    format_range("back", 46, 48, &cf);
    cf = cf_mask(CFM_SPACING | CFM_KERNING | CFM_LCID, 0);
    cf.sSpacing = 20;
    cf.wKerning = 24;
    cf.lcid = 0x0c0a;
    format_range("spacing", 41, 43, &cf);
    show_runs();
    show_state();

    select_range(0, 49);
    get_cf("  all ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    get_cf("  all cf ", SCF_SELECTION, sizeof(CHARFORMATW));

    cf = cf_mask(CFM_SIZE | CFM_COLOR, CFE_AUTOCOLOR);
    cf.yHeight = 240;
    set_cf("default size 240", SCF_DEFAULT, &cf);
    get_cf("  default ", SCF_DEFAULT, sizeof(CHARFORMAT2W));
    show_runs();
    cf = cf_mask(CFM_BOLD | CFM_ITALIC, 0);
    set_cf("all not bold, not italic", SCF_ALL, &cf);
    show_runs();
    show_state();
    cf = cf_mask(CFM_BOLD, CFE_BOLD);
    select_range(21, 21);
    set_cf("word bold at 21", SCF_SELECTION | SCF_WORD, &cf);
    show_sel();
    show_runs();
    select_range(19, 19);
    set_cf("word bold at 19", SCF_SELECTION | SCF_WORD, &cf);
    show_runs();
    show_state();
}

static void undoing(void) {
    line("undoing formats");
    set_text(W("one two three"));
    rich(EM_EMPTYUNDOBUFFER, 0, 0);
    rich(EM_SETMODIFY, FALSE, 0);
    CHARFORMAT2W cf = cf_mask(CFM_BOLD, CFE_BOLD);
    format_range("bold", 4, 7, &cf);
    show_state();
    cf = cf_mask(CFM_ITALIC, CFE_ITALIC);
    format_range("italic", 0, 13, &cf);
    show_state();
    PARAFORMAT2 pf = pf_mask(PFM_ALIGNMENT);
    pf.wAlignment = PFA_RIGHT;
    set_pf("right", &pf);
    show_state();
    show_runs();
    for (int i = 0; i < 4; ++i) {
        line("undo");
        say(" returns ");
        say_int((long)rich(EM_UNDO, 0, 0));
        show_sel();
        show_state();
        show_runs();
        show_paras();
    }
    for (int i = 0; i < 4; ++i) {
        line("redo");
        say(" returns ");
        say_int((long)rich(EM_REDO, 0, 0));
        show_sel();
        show_state();
    }
    show_runs();
    show_paras();

    line("delete formatted text and undo");
    select_range(2, 9);
    replace(W(""));
    show_runs();
    line("undo");
    say(" returns ");
    say_int((long)rich(EM_UNDO, 0, 0));
    show_text();
    show_runs();
    line("redo");
    say(" returns ");
    say_int((long)rich(EM_REDO, 0, 0));
    show_runs();
    line("undo");
    say(" returns ");
    say_int((long)rich(EM_UNDO, 0, 0));

    line("typing then format");
    caret_at(13);
    type("xy");
    cf = cf_mask(CFM_UNDERLINE, CFE_UNDERLINE);
    format_range("underline", 0, 3, &cf);
    type("z");
    show_state();
    show_text();
    line("undo");
    say(" returns ");
    say_int((long)rich(EM_UNDO, 0, 0));
    show_text();
    show_state();
    show_runs();
}

static void insertion(void) {
    line("insertion");
    set_text(W("abc def ghi"));
    CHARFORMAT2W cf = cf_mask(CFM_BOLD, CFE_BOLD);
    format_range("bold", 4, 7, &cf);
    cf = cf_mask(CFM_ITALIC, CFE_ITALIC);
    format_range("italic", 0, 1, &cf);
    caret_at(7);
    type("X");
    caret_at(4);
    type("Y");
    caret_at(0);
    type("Z");
    show_text();
    show_runs();
    select_range(5, 9);
    replace(W("Q"));
    show_runs();
    select_range(4, 6);
    replace(W("RS"));
    show_runs();
    select_range(3, 3);
    cf = cf_mask(CFM_UNDERLINE, CFE_UNDERLINE);
    set_cf("caret 3, underline", SCF_SELECTION, &cf);
    get_cf("  sel ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    show_runs();
    type("U");
    show_runs();
    show_state();
    select_range(2, 2);
    cf = cf_mask(CFM_STRIKEOUT, CFE_STRIKEOUT);
    set_cf("caret 2, strikeout", SCF_SELECTION, &cf);
    caret_at(8);
    caret_at(2);
    get_cf("  sel ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    type("V");
    show_runs();
    caret_at(9);
    type("\r");
    show_text();
    show_runs();
    line("select all, delete");
    select_range(0, -1);
    replace(W(""));
    get_cf("  sel ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    type("w");
    show_runs();
    set_text(W("new text"));
    show_runs();
    cf = cf_mask(CFM_BOLD, CFE_BOLD);
    format_range("bold all", 0, -1, &cf);
    set_text(W("again"));
    show_runs();
    set_text(W(""));
    get_cf("  sel ", SCF_SELECTION, sizeof(CHARFORMAT2W));
    type("e");
    show_runs();
}

static void para_formats(void) {
    line("para formats");
    set_text(W("one\rtwo two two two two two two two two two two two two two two two\rthree\rfour"));
    show_paras();
    caret_at(6);
    PARAFORMAT2 pf = pf_mask(PFM_ALIGNMENT);
    pf.wAlignment = PFA_CENTER;
    set_pf("center", &pf);
    show_state();
    show_paras();
    select_range(0, 80);
    get_pf("  all ", sizeof(PARAFORMAT2));
    get_pf("  all pf ", sizeof(PARAFORMAT));
    select_range(2, 6);
    get_pf("  1-2 ", sizeof(PARAFORMAT2));
    select_range(4, 10);
    get_pf("  2 ", sizeof(PARAFORMAT2));

    select_range(2, 6);
    pf = pf_mask(PFM_STARTINDENT | PFM_RIGHTINDENT | PFM_OFFSET);
    pf.dxStartIndent = 720;
    pf.dxRightIndent = 360;
    pf.dxOffset = 360;
    set_pf("indents on 1-2", &pf);
    show_paras();
    pf = pf_mask(PFM_OFFSETINDENT);
    pf.dxStartIndent = 360;
    set_pf("offset indent +360", &pf);
    show_paras();
    pf = pf_mask(PFM_OFFSETINDENT);
    pf.dxStartIndent = -2000;
    set_pf("offset indent -2000", &pf);
    show_paras();
    pf = pf_mask(PFM_OFFSET);
    pf.dxOffset = -500;
    set_pf("offset -500", &pf);
    show_paras();

    caret_at(80);
    pf = pf_mask(PFM_TABSTOPS);
    pf.cTabCount = 3;
    pf.rgxTabs[0] = 720;
    pf.rgxTabs[1] = 1440 | 0x01000000;
    pf.rgxTabs[2] = 2160;
    set_pf("tabs", &pf);
    pf = pf_mask(PFM_NUMBERING | PFM_SPACEBEFORE | PFM_SPACEAFTER | PFM_LINESPACING);
    pf.wNumbering = PFN_BULLET;
    pf.dySpaceBefore = 120;
    pf.dySpaceAfter = 240;
    pf.dyLineSpacing = 360;
    pf.bLineSpacingRule = 4;
    set_pf("bullet, spacing", &pf);
    pf = pf_mask(PFM_ALIGNMENT);
    pf.wAlignment = PFA_JUSTIFY;
    caret_at(70);
    set_pf("justify", &pf);
    show_paras();
    select_range(0, 80);
    get_pf("  all ", sizeof(PARAFORMAT2));

    line("split and join");
    caret_at(10);
    type("\r");
    show_text();
    show_paras();
    select_range(3, 4);
    replace(W(""));
    show_text();
    show_paras();
    caret_at(-1);
    type("\r");
    show_paras();
    set_text(W("reset"));
    show_paras();
}

static void layout_case(const char *label) {
    line(label);
    show_layout();
}

static void layout(void) {
    line("layout");
    static const WCHAR k_text[] = L"Plain line one\rA BIG word here\rcentered\rright side\r"
                                  L"indented paragraph that runs long enough to wrap onto a second line\r"
                                  L"a\tb\tc\td\rbullet item\rbold words in bold\rlast";
    set_text((const WCHAR *)k_text);
    layout_case("plain");
    static const LONG k_firsts[] = {0, 15, 31, 40, 51, 119, 127, 139, 157};
    show_xs(k_firsts, sizeof k_firsts / sizeof k_firsts[0]);

    CHARFORMAT2W cf = cf_mask(CFM_SIZE, 0);
    cf.yHeight = 360;
    format_range("size 360", 17, 20, &cf);
    cf.yHeight = 480;
    format_range("size 480", 21, 25, &cf);
    layout_case("sizes");
    static const LONG k_big[] = {15, 16, 17, 20, 21, 25, 26, 30};
    show_xs(k_big, sizeof k_big / sizeof k_big[0]);

    PARAFORMAT2 pf = pf_mask(PFM_ALIGNMENT);
    pf.wAlignment = PFA_CENTER;
    caret_at(33);
    set_pf("center", &pf);
    pf.wAlignment = PFA_RIGHT;
    caret_at(42);
    set_pf("right", &pf);
    pf = pf_mask(PFM_STARTINDENT | PFM_RIGHTINDENT | PFM_OFFSET);
    pf.dxStartIndent = 720;
    pf.dxRightIndent = 1440;
    pf.dxOffset = -360;
    caret_at(60);
    set_pf("indents", &pf);
    pf = pf_mask(PFM_TABSTOPS);
    pf.cTabCount = 2;
    pf.rgxTabs[0] = 300;
    pf.rgxTabs[1] = 1500;
    caret_at(121);
    set_pf("tabs", &pf);
    pf = pf_mask(PFM_NUMBERING | PFM_OFFSET);
    pf.wNumbering = PFN_BULLET;
    pf.dxOffset = 360;
    caret_at(130);
    set_pf("bullet", &pf);
    cf = cf_mask(CFM_BOLD, CFE_BOLD);
    format_range("bold", 139, 157, &cf);
    layout_case("formatted");
    static const LONG k_xs[] = {31, 39, 40, 50, 51, 60, 119, 120, 121, 122, 123, 124, 125, 127, 139, 144, 157};
    show_xs(k_xs, sizeof k_xs / sizeof k_xs[0]);

    pf = pf_mask(PFM_SPACEBEFORE | PFM_SPACEAFTER);
    pf.dySpaceBefore = 150;
    pf.dySpaceAfter = 300;
    caret_at(33);
    set_pf("space before and after", &pf);
    pf = pf_mask(PFM_LINESPACING);
    pf.dyLineSpacing = 0;
    pf.bLineSpacingRule = 2;
    caret_at(60);
    set_pf("double spacing", &pf);
    layout_case("spaced");

    pf = pf_mask(PFM_ALIGNMENT);
    pf.wAlignment = PFA_JUSTIFY;
    caret_at(60);
    set_pf("justify", &pf);
    layout_case("justified");
    static const LONG k_just[] = {51, 61, 70, 75, 80, 90, 100, 110, 118};
    show_xs(k_just, sizeof k_just / sizeof k_just[0]);

    line("wrap modes");
    line("  settargetdevice null 1 returns ");
    say_int((long)rich(EM_SETTARGETDEVICE, 0, 1));
    layout_case("no wrap");
    line("  settargetdevice null 0 returns ");
    say_int((long)rich(EM_SETTARGETDEVICE, 0, 0));
    layout_case("wrap to window");
    HDC dc = GetDC(NULL);
    line("  settargetdevice screen 2880 returns ");
    say_int((long)rich(EM_SETTARGETDEVICE, (WPARAM)dc, 2880));
    layout_case("wrap to 2880 twips");
    line("  settargetdevice screen 0 returns ");
    say_int((long)rich(EM_SETTARGETDEVICE, (WPARAM)dc, 0));
    layout_case("wrap to 0 twips");
    ReleaseDC(NULL, dc);
    rich(EM_SETTARGETDEVICE, 0, 0);
}

/* ---- Setting up ---------------------------------------------------------------------------- */

static void add_liberation(void) {
    static const char *const k_files[2] = {"LSANS", "LSANSB"};
    WCHAR path[300];
    DWORD n = GetModuleFileNameW(NULL, path, 260);
    while (n > 0 && path[n - 1] != '\\') {
        --n;
    }
    for (unsigned i = 0; i < 2; ++i) {
        DWORD k = n;
        for (const char *c = k_files[i]; *c != 0; ++c) {
            path[k++] = (WCHAR)*c;
        }
        for (const char *c = ".TTF"; *c != 0; ++c) {
            path[k++] = (WCHAR)*c;
        }
        path[k] = 0;
        AddFontResourceW(path);
    }
}

static void make_main(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = main_proc;
    wc.hInstance = g_instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = W("RichFormatFixture");
    RegisterClassW(&wc);
    RECT frame = {0, 0, CLIENT_WIDTH, CLIENT_HEIGHT};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&frame, style, FALSE);
    g_main = CreateWindowExW(0, W("RichFormatFixture"), W("richformat"), style, 40, 40, frame.right - frame.left,
                             frame.bottom - frame.top, NULL, NULL, g_instance, NULL);
    LOGFONTW lf = {0};
    lf.lfHeight = -13;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = ANSI_CHARSET;
    copy_face(lf.lfFaceName, W("Liberation Sans"));
    g_font = CreateFontIndirectW(&lf);
}

/* WordPad's default format names no face (its string for it is missing):
 * the control keeps the face a font asked for with none gets, whatever
 * that is on the system, Arial on Windows XP (WP9). */
static void empty_face(void) {
    line("empty face");
    set_text(W("x"));
    CHARFORMAT2W cf;
    fill(&cf, sizeof cf);
    cf.cbSize = 92; /* CHARFORMATW, as WordPad sends it */
    cf.dwMask = CFM_BOLD | CFM_ITALIC | CFM_UNDERLINE | CFM_STRIKEOUT | CFM_PROTECTED | CFM_SIZE | CFM_COLOR |
                CFM_FACE | CFM_OFFSET;
    cf.dwEffects = CFE_AUTOCOLOR;
    cf.yHeight = 200;
    cf.yOffset = 0;
    cf.crTextColor = 0;
    cf.bCharSet = 0;
    cf.bPitchAndFamily = 0;
    cf.szFaceName[0] = 0;
    line("  default ");
    say_int((long)rich(EM_SETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf));
    line("  selection ");
    say_int((long)rich(EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf));
    LOGFONTW lf;
    fill(&lf, sizeof lf);
    lf.lfHeight = -13;
    lf.lfWeight = 0;
    lf.lfItalic = lf.lfUnderline = lf.lfStrikeOut = 0;
    lf.lfCharSet = 0;
    lf.lfOutPrecision = lf.lfClipPrecision = lf.lfQuality = 0;
    lf.lfPitchAndFamily = 0;
    lf.lfFaceName[0] = 0;
    HFONT font = CreateFontIndirectW(&lf);
    HDC dc = GetDC(g_rich);
    HGDIOBJ old = SelectObject(dc, font);
    WCHAR realized[32];
    GetTextFaceW(dc, 32, realized);
    SelectObject(dc, old);
    ReleaseDC(g_rich, dc);
    DeleteObject(font);
    const WPARAM which[2] = {SCF_DEFAULT, SCF_SELECTION};
    for (int i = 0; i < 2; ++i) {
        CHARFORMAT2W got;
        fill(&got, sizeof got);
        got.cbSize = sizeof got;
        rich(EM_GETCHARFORMAT, which[i], (LPARAM)&got);
        line(i == 0 ? "  default face" : "  selection face");
        int same = 1;
        for (int k = 0; k < 32 && (realized[k] != 0 || got.szFaceName[k] != 0); ++k) {
            same = same && realized[k] == got.szFaceName[k];
        }
        say(same ? " is the nameless font's" : " is another");
        say(got.szFaceName[0] == 0 ? ", empty" : "");
        say(" charset ");
        say_int(got.bCharSet);
        /* The family the RTF names it with (WordPad's \\fswiss, WP10). */
        say(" family ");
        say_int(got.bPitchAndFamily);
    }
}

void start(void) {
    g_instance = GetModuleHandleW(NULL);
    add_liberation();
    say("richformat.exe: msftedit.dll ");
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
    rich(EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_SELCHANGE);

    defaults();
    pump();
    bad_calls();
    pump();
    char_formats();
    pump();
    undoing();
    pump();
    insertion();
    pump();
    para_formats();
    pump();
    g_log = 0;
    layout();
    pump();
    empty_face();
    pump();

    line("destroy");
    DestroyWindow(g_main);
    pump();
    say("\r\n");
    ExitProcess(0);
}
