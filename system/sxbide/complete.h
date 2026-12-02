/* What Savan BASIC's editor offers at the caret
 * (docs/userland/SXBASIC_IDE.md#completion). It reads the project's files as
 * text, without compiling them, so it works on code that does not compile
 * yet; it knows no window and no global of the environment, so the host
 * tests drive it directly. */
#pragma once

#define IDE_COMPLETE_MAX 512
#define IDE_COMPLETE_POOL 16384

/* One file of the project: a form (.sbf) or a module (.bas). */
struct ide_source {
    const char *name; /* as the project names it; a module is named by it */
    const char *text;
    int is_form;
};

struct ide_completion {
    int start;  /* byte offset where the word being completed begins */
    int member; /* 1 after a '.': the members of what is before it */
    int count;
    const char *items[IDE_COMPLETE_MAX]; /* sorted, case does not matter, no repeats */
    char pool[IDE_COMPLETE_POOL];
    int pool_used;
};

/* Fills `out` for the caret at byte `caret` of sources[current]. After a
 * '.' they are the members of the name before it (a form and its controls,
 * a control, a module); elsewhere every name that place can see. Returns
 * the number of items: 0 inside a string, a comment, a number or a form's
 * block, and after a '.' whose name is not known. */
int ide_complete(const struct ide_source *sources, int count, int current, int caret, struct ide_completion *out);
