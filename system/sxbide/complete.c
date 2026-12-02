/* What Savan BASIC's editor offers at the caret
 * (docs/userland/SXBASIC_IDE.md#completion). A light reading of the
 * project's text: the form blocks give the forms and their controls, and
 * the declaration lines (Dim, Const, Public, Private, Sub, Function, their
 * parameters, For) give the names. It does not compile, so a file that does
 * not compile yet still offers what it declares. */
#include "complete.h"

#include "core/sxbasic.h"
#include "core/sxb_internal.h"

#include <stdlib.h>
#include <string.h>

#define MAX_DECLS 1024
#define MAX_SOURCES 64
#define MAX_TOKENS 96
#define NO_LINE 0x7fffffff

enum { D_FORM, D_CONTROL, D_PROC, D_VAR };

struct decl {
    const char *name;
    int length;
    int source;
    int type;       /* D_* */
    int kind;       /* a D_CONTROL's SXB_CTL_* */
    int proc;       /* the D_PROC it is local to, -1 at the top of its file */
    int is_public;  /* seen from other files */
    int first_line; /* a D_PROC's lines, 1-based */
    int last_line;
};

struct token {
    const char *text;
    int length;
    char punct; /* 0 for a name, else the character */
};

static struct decl g_decls[MAX_DECLS];
static int g_decl_count;
static int g_code_first[MAX_SOURCES]; /* a form's first line after its block */

static int word_start(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static int word_char(char c)
{
    return word_start(c) || (c >= '0' && c <= '9');
}

static int is_word(const struct token *token, const char *word)
{
    return token->punct == 0 && sxb_name_equal(token->text, token->length, word);
}

static int is_keyword(const char *name, int length)
{
    for (int k = 0; k < SXB_KW_COUNT; k++) {
        if (sxb_name_equal(name, length, sxb_keyword_name(k))) return 1;
    }
    return 0;
}

static int add_decl(const struct token *name, int source, int type, int kind, int proc, int is_public)
{
    if (g_decl_count == MAX_DECLS || name->punct != 0 || is_keyword(name->text, name->length)) return -1;
    struct decl *d = &g_decls[g_decl_count];
    d->name = name->text;
    d->length = name->length;
    d->source = source;
    d->type = type;
    d->kind = kind;
    d->proc = proc;
    d->is_public = is_public;
    d->first_line = d->last_line = 0;
    return g_decl_count++;
}

/* One line as names and punctuation, without its strings and numbers, up to
 * a comment. */
static int tokenize(const char *line, int length, struct token *tokens, int max)
{
    int count = 0, i = 0;
    while (i < length && count < max) {
        char c = line[i];
        if (c == '\'') break;
        if (c == '"') {
            for (i++; i < length; i++) {
                if (line[i] != '"') continue;
                if (i + 1 < length && line[i + 1] == '"') {
                    i++;
                    continue;
                }
                i++;
                break;
            }
        } else if (word_start(c)) {
            int start = i;
            while (i < length && word_char(line[i])) i++;
            if (count == 0 && sxb_name_equal(line + start, i - start, "Rem")) break;
            tokens[count++] = (struct token){line + start, i - start, 0};
        } else if ((c >= '0' && c <= '9') || (c == '&' && i + 1 < length && (line[i + 1] == 'H' || line[i + 1] == 'h'))) {
            for (i++; i < length && (word_char(line[i]) || line[i] == '.'); i++) {
            }
        } else if (c == ' ' || c == '\t' || c == '\r') {
            i++;
        } else {
            tokens[count++] = (struct token){line + i, 1, c};
            i++;
        }
    }
    return count;
}

/* The names a list declares: the first name of each part between commas,
 * outside parentheses (Dim a As Integer = f(1, 2), b As String). */
static void declare_list(const struct token *t, int i, int n, int source, int proc, int is_public)
{
    int depth = 0, expect = 1;
    for (; i < n; i++) {
        if (t[i].punct == '(') {
            depth++;
        } else if (t[i].punct == ')') {
            depth--;
        } else if (t[i].punct == ',' && depth == 0) {
            expect = 1;
        } else if (t[i].punct == 0 && depth == 0 && expect) {
            add_decl(&t[i], source, D_VAR, -1, proc, proc < 0 && is_public);
            expect = 0;
        }
    }
}

static void scan_code_line(const struct ide_source *sources, int source, const struct token *t, int n, int line,
                           int *proc)
{
    int i = 0, visibility = -1; /* -1 unsaid, 0 Private, 1 Public */
    if (n == 0) return;
    if (is_word(&t[0], "Public")) {
        visibility = 1;
        i++;
    } else if (is_word(&t[0], "Private")) {
        visibility = 0;
        i++;
    }
    if (i >= n) return;
    if (is_word(&t[i], "Sub") || is_word(&t[i], "Function")) {
        if (i + 1 >= n || t[i + 1].punct != 0) return;
        /* A module's procedure is Public unless it says Private, a form's
         * the other way round (docs/userland/SXBASIC.md#declarations-and-scope). */
        int is_public = visibility >= 0 ? visibility : !sources[source].is_form;
        int d = add_decl(&t[i + 1], source, D_PROC, -1, -1, is_public);
        if (d < 0) return;
        g_decls[d].first_line = line;
        g_decls[d].last_line = NO_LINE;
        *proc = d;
        int j = i + 2, depth = 0, expect = 1;
        if (j >= n || t[j].punct != '(') return;
        for (; j < n; j++) {
            if (t[j].punct == '(') {
                depth++;
            } else if (t[j].punct == ')') {
                if (--depth == 0) break;
            } else if (t[j].punct == ',' && depth == 1) {
                expect = 1;
            } else if (t[j].punct == 0 && depth == 1 && expect && !is_word(&t[j], "ByRef") &&
                       !is_word(&t[j], "ByVal")) {
                add_decl(&t[j], source, D_VAR, -1, d, 0);
                expect = 0;
            }
        }
        return;
    }
    if (is_word(&t[i], "End") && i + 1 < n && (is_word(&t[i + 1], "Sub") || is_word(&t[i + 1], "Function"))) {
        if (*proc >= 0) g_decls[*proc].last_line = line;
        *proc = -1;
        return;
    }
    if (is_word(&t[i], "For")) {
        int j = i + 1;
        if (j < n && is_word(&t[j], "Each")) j++;
        if (j < n && *proc >= 0) add_decl(&t[j], source, D_VAR, -1, *proc, 0);
        return;
    }
    if (is_word(&t[i], "Dim") || is_word(&t[i], "Const")) {
        declare_list(t, i + 1, n, source, *proc, visibility == 1);
    } else if (visibility >= 0 && t[i].punct == 0) {
        declare_list(t, i, n, source, *proc, visibility == 1); /* Public Accepted As Boolean */
    }
}

static void scan_source(const struct ide_source *sources, int source)
{
    const char *text = sources[source].text ? sources[source].text : "";
    struct token t[MAX_TOKENS];
    int offset = 0, line = 0, depth = 0, proc = -1;
    int in_block = sources[source].is_form;
    g_code_first[source] = in_block ? NO_LINE : 1;
    while (text[offset] != '\0') {
        int end = offset;
        while (text[end] != '\0' && text[end] != '\n') end++;
        line++;
        int n = tokenize(text + offset, end - offset, t, MAX_TOKENS);
        if (!in_block) {
            scan_code_line(sources, source, t, n, line, &proc);
        } else if (n >= 1 && is_word(&t[0], "Begin")) {
            if (n >= 3 && t[1].punct == 0 && t[2].punct == 0) {
                int kind = sxb_find_control_kind(t[1].text, t[1].length);
                add_decl(&t[2], source, depth == 0 ? D_FORM : D_CONTROL, kind, -1, 1);
            }
            depth++;
        } else if (n == 1 && is_word(&t[0], "End") && depth > 0) {
            if (--depth == 0) {
                in_block = 0;
                g_code_first[source] = line + 1;
            }
        }
        offset = text[end] ? end + 1 : end;
    }
}

/* ---- the list --------------------------------------------------------------------- */

static void put(struct ide_completion *out, const char *name, int length)
{
    if (name == NULL || length <= 0 || out->count == IDE_COMPLETE_MAX ||
        out->pool_used + length + 1 > IDE_COMPLETE_POOL) {
        return;
    }
    for (int i = 0; i < out->count; i++) {
        if (sxb_name_equal(name, length, out->items[i])) return;
    }
    char *copy = out->pool + out->pool_used;
    memcpy(copy, name, (size_t)length);
    copy[length] = '\0';
    out->pool_used += length + 1;
    out->items[out->count++] = copy;
}

static void put_text(struct ide_completion *out, const char *name)
{
    if (name != NULL) put(out, name, (int)strlen(name));
}

static int compare_nocase(const void *a, const void *b)
{
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    for (;; x++, y++) {
        char cx = *x, cy = *y;
        if (cx >= 'A' && cx <= 'Z') cx = (char)(cx - 'A' + 'a');
        if (cy >= 'A' && cy <= 'Z') cy = (char)(cy - 'A' + 'a');
        if (cx != cy || cx == '\0') return (unsigned char)cx - (unsigned char)cy;
    }
}

/* A module's name: its file name without the directory and the `.bas`. */
static void module_name(const char *path, const char **name, int *length)
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    int n = (int)strlen(base);
    if (n > 4 && sxb_name_equal(base + n - 4, 4, ".bas")) n -= 4;
    *name = base;
    *length = n;
}

static int find_form(const char *name, int length)
{
    for (int i = 0; i < g_decl_count; i++) {
        if (g_decls[i].type == D_FORM && sxb_names_equal(g_decls[i].name, g_decls[i].length, name, length)) {
            return g_decls[i].source;
        }
    }
    return -1;
}

static int find_module(const struct ide_source *sources, int count, const char *name, int length)
{
    for (int i = 0; i < count; i++) {
        const char *module;
        int module_length;
        if (sources[i].is_form || sources[i].name == NULL) continue;
        module_name(sources[i].name, &module, &module_length);
        if (sxb_names_equal(module, module_length, name, length)) return i;
    }
    return -1;
}

static int find_control(int source, const char *name, int length)
{
    for (int i = 0; i < g_decl_count; i++) {
        if (g_decls[i].type == D_CONTROL && g_decls[i].source == source &&
            sxb_names_equal(g_decls[i].name, g_decls[i].length, name, length)) {
            return g_decls[i].kind;
        }
    }
    return -1;
}

/* What code can read, write or call on a control of `kind`. */
static void put_kind_members(struct ide_completion *out, int kind)
{
    for (int p = 0; p < SXB_P_COUNT; p++) {
        int access = sxb_property_access(p, kind);
        if (access == SXB_ACCESS_READ || access == SXB_ACCESS_WRITE) put_text(out, sxb_property_name(p));
    }
    for (int m = 0; m < SXB_M_COUNT; m++) {
        if (sxb_method_applies(m, kind)) put_text(out, sxb_method_name(m));
    }
}

/* The Public names at the top of a file and its Public procedures. */
static void put_public(struct ide_completion *out, int source)
{
    for (int i = 0; i < g_decl_count; i++) {
        const struct decl *d = &g_decls[i];
        if (d->source == source && d->is_public && d->proc < 0 && (d->type == D_VAR || d->type == D_PROC)) {
            put(out, d->name, d->length);
        }
    }
}

static void put_form_members(struct ide_completion *out, int source)
{
    for (int i = 0; i < g_decl_count; i++) {
        if (g_decls[i].type == D_CONTROL && g_decls[i].source == source) put(out, g_decls[i].name, g_decls[i].length);
    }
    put_kind_members(out, SXB_CTL_FORM);
    put_public(out, source);
}

/* A form, from `Me` or its name; -1 if the name is not one. */
static int resolve_form(const struct ide_source *sources, int current, const char *name, int length)
{
    if (sources[current].is_form && sxb_name_equal(name, length, "Me")) return current;
    return find_form(name, length);
}

/* The members of `outer.name.` (outer may be empty): a control's, a form's
 * or a module's. 0 when the name is none of them. */
static int put_members(struct ide_completion *out, const struct ide_source *sources, int count, int current,
                       const char *outer, int outer_length, const char *name, int length)
{
    if (outer_length > 0) {
        int form = resolve_form(sources, current, outer, outer_length);
        int kind = form >= 0 ? find_control(form, name, length) : -1;
        if (kind < 0) return 0;
        put_kind_members(out, kind);
        return 1;
    }
    if (sources[current].is_form) {
        int kind = find_control(current, name, length);
        if (kind >= 0) {
            put_kind_members(out, kind);
            return 1;
        }
    }
    int form = resolve_form(sources, current, name, length);
    if (form >= 0) {
        put_form_members(out, form);
        return 1;
    }
    int module = find_module(sources, count, name, length);
    if (module >= 0) {
        put_public(out, module);
        return 1;
    }
    return 0;
}

/* Every name the caret's place can see: the language's words, the forms and
 * modules, what the current file declares and, inside a procedure, its
 * parameters and locals, and the other modules' Public names. */
static void put_visible(struct ide_completion *out, const struct ide_source *sources, int count, int current,
                        int line)
{
    for (int k = 0; k < SXB_KW_COUNT; k++) {
        if (!sxb_name_equal("Rem", 3, sxb_keyword_name(k))) put_text(out, sxb_keyword_name(k));
    }
    for (int b = 0; sxb_builtin_name(b) != NULL; b++) put_text(out, sxb_builtin_name(b));
    int proc = -1;
    for (int i = 0; i < g_decl_count; i++) {
        const struct decl *d = &g_decls[i];
        if (d->type == D_PROC && d->source == current && d->first_line <= line && line <= d->last_line) proc = i;
    }
    for (int i = 0; i < g_decl_count; i++) {
        const struct decl *d = &g_decls[i];
        int visible = d->type == D_FORM || (d->source == current && d->proc < 0) || (proc >= 0 && d->proc == proc) ||
                      (d->source != current && !sources[d->source].is_form && d->is_public && d->proc < 0);
        if (visible) put(out, d->name, d->length);
    }
    for (int i = 0; i < count; i++) {
        const char *module;
        int module_length;
        if (sources[i].is_form || sources[i].name == NULL) continue;
        module_name(sources[i].name, &module, &module_length);
        put(out, module, module_length);
    }
}

int ide_complete(const struct ide_source *sources, int count, int current, int caret, struct ide_completion *out)
{
    out->start = caret;
    out->member = 0;
    out->count = 0;
    out->pool_used = 0;
    if (count > MAX_SOURCES) count = MAX_SOURCES;
    if (sources == NULL || current < 0 || current >= count || sources[current].text == NULL) return 0;
    const char *text = sources[current].text;
    int length = (int)strlen(text);
    if (caret < 0 || caret > length) return 0;

    int line_start = caret, line = 1;
    while (line_start > 0 && text[line_start - 1] != '\n') line_start--;
    for (int i = 0; i < line_start; i++) {
        if (text[i] == '\n') line++;
    }

    /* Nothing inside a string or a comment. */
    int in_string = 0;
    for (int i = line_start; i < caret; i++) {
        if (text[i] == '"') in_string = !in_string;
        if (text[i] == '\'' && !in_string) return 0;
    }
    if (in_string) return 0;
    struct token first;
    if (tokenize(text + line_start, caret - line_start, &first, 1) == 0) {
        int i = line_start;
        while (i < caret && (text[i] == ' ' || text[i] == '\t')) i++;
        if (caret - i >= 3 && sxb_name_equal(text + i, 3, "Rem") && (caret - i == 3 || !word_char(text[i + 3]))) {
            return 0;
        }
    }

    int start = caret;
    while (start > line_start && word_char(text[start - 1])) start--;
    if (start < caret && !word_start(text[start])) return 0; /* a number */
    out->start = start;

    g_decl_count = 0;
    for (int i = 0; i < count; i++) scan_source(sources, i);
    if (line < g_code_first[current]) return 0;

    if (start > line_start && text[start - 1] == '.') {
        int name_end = start - 1, name_start = name_end;
        while (name_start > line_start && word_char(text[name_start - 1])) name_start--;
        if (name_start == name_end || !word_start(text[name_start])) return 0;
        int outer_end = name_start, outer_start = name_start;
        if (outer_end > line_start && text[outer_end - 1] == '.') {
            outer_end--;
            outer_start = outer_end;
            while (outer_start > line_start && word_char(text[outer_start - 1])) outer_start--;
            if (outer_start == outer_end) return 0;
        }
        out->member = 1;
        if (!put_members(out, sources, count, current, text + outer_start, outer_end - outer_start,
                         text + name_start, name_end - name_start)) {
            return 0;
        }
    } else {
        put_visible(out, sources, count, current, line);
    }
    qsort(out->items, (size_t)out->count, sizeof(out->items[0]), compare_nocase);
    return out->count;
}
