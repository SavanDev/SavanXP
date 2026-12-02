/* Tab completion in the Command Prompt (docs/desktop/CONSOLE.md, "Tab").
 *
 * Pure logic, so the host test can drive it without a disk: the console asks
 * which directories to list, feeds their entries back, and asks for the line
 * with the next match in place of the word being typed. */

#ifndef SAVANXP_CONSOLE_COMPLETE_H
#define SAVANXP_CONSOLE_COMPLETE_H

#define CON_COMPLETE_LINE 1024
#define CON_COMPLETE_PATH 512
#define CON_COMPLETE_NAME 128
#define CON_COMPLETE_MAX 256
#define CON_COMPLETE_MAX_DIRS 4
#define CON_COMPLETE_MAX_BUILTINS 16
#define CON_COMPLETE_BUILTIN_NAME 16

/* Where a directory came from: the program search path lists programs, so
 * <name>.sxe is offered as <name>, the way sh finds it. */
enum con_complete_source {
    CON_COMPLETE_FILES = 0,
    CON_COMPLETE_PROGRAMS = 1,
};

struct con_complete_dir {
    char path[CON_COMPLETE_PATH];
    int source;
};

struct con_completion {
    /* The line the matches complete, and the word in it: bytes [word_start,
     * word_end), quotes included. */
    char line[CON_COMPLETE_LINE];
    int word_start;
    int word_end;
    /* The word's directory part as typed ("/games/", "../", ""), and the
     * prefix a name must start with. */
    char head[CON_COMPLETE_PATH];
    char prefix[CON_COMPLETE_NAME];
    int command;

    struct con_complete_dir dirs[CON_COMPLETE_MAX_DIRS];
    int dir_count;

    /* The matches, sorted and without repeats; index -1 before the first. */
    char names[CON_COMPLETE_MAX][CON_COMPLETE_NAME];
    int count;
    int index;
};

/* Reads the word under the caret (a byte offset into the UTF-8 `line`) and
 * decides what to list: the directories go to `dirs`, the builtins that match
 * are already among the names. `cwd` is the shell's directory. Returns the
 * number of directories to list. */
int con_complete_begin(struct con_completion* completion, const char* line, int caret, const char* cwd,
    const char builtins[][CON_COMPLETE_BUILTIN_NAME], int builtin_count);

/* One entry of dirs[dir]; `is_file` 0 for a directory or a device. Kept when
 * it starts with the prefix; on the search path, only a file is a program. */
void con_complete_add(struct con_completion* completion, int dir, const char* name, int is_file);

/* Steps to the next match (+1) or the previous one (-1), wrapping around, and
 * writes the line with it into `out`, the caret after it into `caret_out`.
 * 0 when there is no match. */
int con_complete_step(struct con_completion* completion, int direction, char* out, int capacity, int* caret_out);

#endif
