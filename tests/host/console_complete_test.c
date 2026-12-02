/* The Command Prompt's Tab completion (system/console/complete.c) against a
 * made-up disk: which directories a word lists, which names it keeps, and the
 * line each Tab and Shift+Tab leaves. */
#include <stdio.h>
#include <string.h>

#include "complete.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

struct fake_entry {
    const char* dir;
    const char* name;
    int is_file;
};

static const struct fake_entry k_disk[] = {
    {"/bin", "ls", 1},
    {"/bin", "doomgeneric", 1},
    {"/bin", "docs", 0},
    {"/bin", "sh", 1},
    {"/system", "console.sxe", 1},
    {"/system", "calc.sxe", 1},
    {"/system", "sxbasic", 0},
    {"/rescue/bin", "ls", 1},
    {"/games", "doom", 0},
    {"/games", "celeste", 0},
    {"/games", "My Game", 0},
    {"/home/user", "notes.txt", 1},
    {"/home/user", "novel.txt", 1},
    {"/home/user", ".hidden", 1},
    {"/home/user", ".", 0},
    {"/home/user", "..", 0},
    {"/home/user/../shared", "readme", 1},
};

static const char k_builtins[][CON_COMPLETE_BUILTIN_NAME] = {"start", "help", "cd", "clear", "pwd"};
static struct con_completion g_completion;

/* Begins at `caret` (-1: the end) with the shell in `cwd`, lists the fake
 * disk, and returns the number of matches. */
static int begin(const char* line, int caret, const char* cwd) {
    const int dirs = con_complete_begin(&g_completion, line, caret < 0 ? (int)strlen(line) : caret, cwd,
        k_builtins, (int)(sizeof(k_builtins) / sizeof(k_builtins[0])));
    int dir = 0;
    size_t index = 0;

    for (dir = 0; dir < dirs; ++dir) {
        for (index = 0; index < sizeof(k_disk) / sizeof(k_disk[0]); ++index) {
            if (strcmp(k_disk[index].dir, g_completion.dirs[dir].path) == 0) {
                con_complete_add(&g_completion, dir, k_disk[index].name, k_disk[index].is_file);
            }
        }
    }
    return g_completion.count;
}

/* The line after one step, and the caret. */
static const char* step(int direction, int* caret) {
    static char out[CON_COMPLETE_LINE];
    int dummy = 0;

    if (!con_complete_step(&g_completion, direction, out, (int)sizeof(out), caret != 0 ? caret : &dummy)) {
        return "(none)";
    }
    return out;
}

int main(void) {
    int caret = 0;

    /* The first word names a program: builtins and the search path, .sxe
     * dropped, a directory left out, a name in two directories once. */
    CHECK(begin("c", -1, "/") == 4);
    CHECK(strcmp(step(1, &caret), "calc") == 0 && caret == 4);
    CHECK(strcmp(step(1, 0), "cd") == 0);
    CHECK(strcmp(step(1, 0), "clear") == 0);
    CHECK(strcmp(step(1, 0), "console") == 0);
    CHECK(strcmp(step(1, 0), "calc") == 0);
    CHECK(strcmp(step(-1, 0), "console") == 0);
    CHECK(begin("l", -1, "/") == 1 && strcmp(step(1, 0), "ls") == 0);
    CHECK(begin("do", -1, "/") == 1 && strcmp(step(1, 0), "doomgeneric") == 0);
    CHECK(g_completion.dir_count == 3 && strcmp(g_completion.dirs[0].path, "/bin") == 0);

    /* Shift+Tab first: the last match. */
    CHECK(begin("c", -1, "/") == 4 && strcmp(step(-1, 0), "console") == 0);

    /* After `start`, after `|` and after `;` a program again; an argument is a
     * file of the shell's directory. */
    CHECK(begin("start cal", -1, "/") == 1 && strcmp(step(1, 0), "start calc") == 0);
    CHECK(begin("ls | s", -1, "/") == 2 && strcmp(step(1, 0), "ls | sh") == 0);
    CHECK(begin("cd /; c", -1, "/") == 4);
    CHECK(begin("cat no", -1, "/home/user") == 2);
    CHECK(strcmp(step(1, &caret), "cat notes.txt") == 0 && caret == 13);
    CHECK(strcmp(step(1, 0), "cat novel.txt") == 0);
    CHECK(!g_completion.command && strcmp(g_completion.dirs[0].path, "/home/user") == 0);
    CHECK(begin("ls > n", -1, "/home/user") == 2);

    /* A path: its directory is listed, absolute or after the cwd. */
    CHECK(begin("cd /games/d", -1, "/") == 1 && strcmp(step(1, 0), "cd /games/doom") == 0);
    CHECK(begin("ls ../shared/", -1, "/home/user") == 1);
    CHECK(strcmp(g_completion.dirs[0].path, "/home/user/../shared") == 0);
    CHECK(strcmp(step(1, 0), "ls ../shared/readme") == 0);
    CHECK(begin("/games/c", -1, "/") == 1 && strcmp(step(1, 0), "/games/celeste") == 0);

    /* Hidden names only for a word that starts with a dot; never . or ..*/
    CHECK(begin("cat ", -1, "/home/user") == 2);
    CHECK(begin("cat .", -1, "/home/user") == 1 && strcmp(step(1, 0), "cat .hidden") == 0);

    /* A name with a space comes back quoted; a quoted word completes too. */
    CHECK(begin("cd /games/M", -1, "/") == 1 && strcmp(step(1, &caret), "cd \"/games/My Game\"") == 0);
    CHECK(caret == 19);
    CHECK(begin("cd \"/games/My", -1, "/") == 1 && strcmp(step(1, 0), "cd \"/games/My Game\"") == 0);

    /* The caret in the middle: the word under it is replaced whole and the
     * rest of the line stays. */
    CHECK(begin("cat no | sort", 6, "/home/user") == 2);
    CHECK(strcmp(step(1, &caret), "cat notes.txt | sort") == 0 && caret == 13);
    CHECK(begin("cat nox", 6, "/home/user") == 2 && strcmp(step(1, 0), "cat notes.txt") == 0);

    /* Nothing matches: the line is left alone. */
    CHECK(begin("cat zz", -1, "/home/user") == 0 && strcmp(step(1, 0), "(none)") == 0);

    if (failures != 0) {
        return 1;
    }
    puts("CONSOLE COMPLETE TEST PASS");
    return 0;
}
