/*
 * undo.c -- The RichEdit control's undo and redo: every change is a
 * replacement at one position, kept as what it took out and what it put
 * in. Typing grows one record until something else happens, as on Windows
 * XP, where "ab cd" typed in one go is undone at once. Undoing selects what
 * comes back; redoing leaves the caret after what goes in again. Each side
 * keeps its characters' formats, so a change of formats is a replacement of
 * the text by itself, undone by selecting what it changed.
 */
#include "msftedit_private.h"

static void free_record(undo_record *u) {
    rich_free(u->removed);
    rich_free(u->removed_cf);
    rich_free(u->removed_pf);
    rich_free(u->inserted);
    rich_free(u->inserted_cf);
    rich_free(u->inserted_pf);
    u->removed = 0;
    u->removed_cf = 0;
    u->removed_pf = 0;
    u->inserted = 0;
    u->inserted_cf = 0;
    u->inserted_pf = 0;
}

void rich_undo_clear(undo_stack *s) {
    for (int i = 0; i < s->count; ++i) {
        free_record(&s->records[i]);
    }
    s->count = 0;
}

static WCHAR *copy_text(const WCHAR *text, int length) {
    WCHAR *out = rich_alloc((u32)(length + 1) * sizeof(WCHAR));
    if (out != 0) {
        for (int i = 0; i < length; ++i) {
            out[i] = text[i];
        }
        out[length] = 0;
    }
    return out;
}

static WORD *copy_indices(const WORD *from, int one, int length) {
    WORD *out = rich_alloc((u32)(length + 1) * sizeof(WORD));
    if (out != 0) {
        for (int i = 0; i < length; ++i) {
            out[i] = from != 0 ? from[i] : (WORD)one;
        }
    }
    return out;
}

/* Room for one more record, dropping the oldest past the limit. */
static undo_record *push(rich *r, undo_stack *s) {
    if (r->undo_limit <= 0) {
        return 0;
    }
    if (s->count >= r->undo_limit) {
        free_record(&s->records[0]);
        for (int i = 1; i < s->count; ++i) {
            s->records[i - 1] = s->records[i];
        }
        --s->count;
    }
    if (s->count == s->capacity) {
        const int capacity = s->capacity == 0 ? 16 : s->capacity * 2;
        undo_record *grown = rich_alloc((u32)capacity * sizeof(undo_record));
        if (grown == 0) {
            return 0;
        }
        for (int i = 0; i < s->count; ++i) {
            grown[i] = s->records[i];
        }
        rich_free(s->records);
        s->records = grown;
        s->capacity = capacity;
    }
    undo_record *u = &s->records[s->count++];
    u->removed = 0;
    u->removed_cf = 0;
    u->removed_pf = 0;
    u->inserted = 0;
    u->inserted_cf = 0;
    u->inserted_pf = 0;
    return u;
}

/* Records the replacement about to happen at cp: `removed_length`
 * characters of the text as it stands, formats and all, by `inserted` with
 * the formats given (`inserted_cf`, or `inserted_cf_one` for all of them;
 * `inserted_pf`, or the paragraph's at cp). */
void rich_undo_push_formats(rich *r, int kind, int cp, int removed_length, const WCHAR *inserted, int inserted_length,
                            const WORD *inserted_cf, int inserted_cf_one, const WORD *inserted_pf) {
    r->typing_open = 0;
    rich_undo_clear(&r->redo);
    undo_record *u = push(r, &r->undo);
    if (u == 0) {
        return;
    }
    u->kind = kind;
    u->group = r->undo_group;
    u->cp = cp;
    u->removed = copy_text(r->text + cp, removed_length);
    u->removed_cf = copy_indices(r->cfi + cp, 0, removed_length);
    u->removed_pf = copy_indices(r->pfi + cp, 0, removed_length);
    u->removed_length = removed_length;
    u->inserted = copy_text(inserted, inserted_length);
    u->inserted_cf = copy_indices(inserted_cf, inserted_cf_one, inserted_length);
    u->inserted_pf = copy_indices(inserted_pf, r->pfi[rich_para_end(r, cp)], inserted_length);
    u->inserted_length = inserted_length;
    u->end_pf = r->pfi[rich_para_end(r, cp + removed_length)];
    u->sel_anchor = cp;
    u->sel_caret = cp + removed_length;
}

/* A character typed at cp over `removed` (the selection it replaced). */
void rich_undo_typing(rich *r, int cp, const WCHAR *removed, int removed_length, WCHAR c, int cf) {
    (void)removed;
    if (r->typing_open && r->undo.count > 0 && removed_length == 0) {
        undo_record *top = &r->undo.records[r->undo.count - 1];
        if (top->kind == UNDO_TYPING && top->cp + top->inserted_length == cp) {
            const int n = top->inserted_length;
            WCHAR *grown = rich_alloc((u32)(n + 2) * sizeof(WCHAR));
            WORD *grown_cf = rich_alloc((u32)(n + 2) * sizeof(WORD));
            WORD *grown_pf = rich_alloc((u32)(n + 2) * sizeof(WORD));
            if (grown != 0 && grown_cf != 0 && grown_pf != 0) {
                for (int i = 0; i < n; ++i) {
                    grown[i] = top->inserted[i];
                    grown_cf[i] = top->inserted_cf != 0 ? top->inserted_cf[i] : 0;
                    grown_pf[i] = top->inserted_pf != 0 ? top->inserted_pf[i] : 0;
                }
                grown[n] = c;
                grown[n + 1] = 0;
                grown_cf[n] = (WORD)cf;
                grown_pf[n] = r->pfi[rich_para_end(r, cp)];
                rich_free(top->inserted);
                rich_free(top->inserted_cf);
                rich_free(top->inserted_pf);
                top->inserted = grown;
                top->inserted_cf = grown_cf;
                top->inserted_pf = grown_pf;
                ++top->inserted_length;
                rich_undo_clear(&r->redo);
                return;
            }
            rich_free(grown);
            rich_free(grown_cf);
            rich_free(grown_pf);
        }
    }
    rich_undo_push_formats(r, UNDO_TYPING, cp, removed_length, &c, 1, 0, cf, 0);
    r->typing_open = r->undo.count > 0;
}

/* Undoes (or redoes) the newest record. Returns 0 when there is none. */
static int undo_one(rich *r, int redo) {
    undo_stack *from = redo ? &r->redo : &r->undo;
    undo_stack *to = redo ? &r->undo : &r->redo;
    r->typing_open = 0;
    if (from->count == 0) {
        return 0;
    }
    undo_record u = from->records[--from->count];
    if (u.kind == UNDO_FORMAT) {
        /* Only formats changed, maybe the final paragraph mark's too: they
         * go back in place, and the selection they were made on with them. */
        const WORD *cf = redo ? u.inserted_cf : u.removed_cf;
        const WORD *pf = redo ? u.inserted_pf : u.removed_pf;
        for (int i = 0; i < u.removed_length && cf != 0 && pf != 0; ++i) {
            r->cfi[u.cp + i] = cf[i];
            r->pfi[u.cp + i] = pf[i];
        }
        r->anchor = u.sel_anchor;
        r->caret = u.sel_caret;
    } else if (redo) {
        rich_splice_formats(r, u.cp, u.removed_length, u.inserted, u.inserted_length, u.inserted_cf, 0, u.inserted_pf);
        r->anchor = r->caret = u.cp + u.inserted_length;
    } else {
        rich_splice_formats(r, u.cp, u.inserted_length, u.removed, u.removed_length, u.removed_cf, 0, u.removed_pf);
        r->pfi[rich_para_end(r, u.cp + u.removed_length)] = (WORD)u.end_pf;
        r->anchor = u.kind == UNDO_BACKSPACE ? u.cp + u.removed_length : u.cp;
        r->caret = u.cp + u.removed_length;
    }
    if (to->count == to->capacity) {
        const int capacity = to->capacity == 0 ? 16 : to->capacity * 2;
        undo_record *grown = rich_alloc((u32)capacity * sizeof(undo_record));
        if (grown == 0) {
            free_record(&u);
            return 1;
        }
        for (int i = 0; i < to->count; ++i) {
            grown[i] = to->records[i];
        }
        rich_free(to->records);
        to->records = grown;
        to->capacity = capacity;
    }
    to->records[to->count++] = u;
    return 1;
}

/* Undoes (or redoes) the newest action: one record, or every record of its
 * group. Returns 0 when there is none. */
int rich_undo(rich *r, int redo) {
    undo_stack *from = redo ? &r->redo : &r->undo;
    if (from->count == 0) {
        return 0;
    }
    const int group = from->records[from->count - 1].group;
    undo_one(r, redo);
    while (group != 0 && from->count > 0 && from->records[from->count - 1].group == group) {
        undo_one(r, redo);
    }
    return 1;
}
