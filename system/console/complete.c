/* Tab completion in the Command Prompt: see complete.h. */

#include "complete.h"

#include <string.h>

static int is_space(char value) {
    return value == ' ' || value == '\t';
}

/* What ends a word for sh: a space, a pipe, a redirection, `;`. */
static int is_break(char value) {
    return is_space(value) || value == '|' || value == '<' || value == '>' || value == ';';
}

/* The end of the word that starts at `index`, quotes kept together. */
static int word_end_from(const char* line, int index) {
    char quote = 0;

    while (line[index] != '\0') {
        const char value = line[index];
        if (quote != 0) {
            if (value == quote) {
                quote = 0;
            }
        } else if (value == '"' || value == '\'') {
            quote = value;
        } else if (is_break(value)) {
            break;
        }
        ++index;
    }
    return index;
}

static void copy_text(char* out, int capacity, const char* text) {
    int length = 0;

    while (text[length] != '\0' && length + 1 < capacity) {
        out[length] = text[length];
        ++length;
    }
    out[length] = '\0';
}

static void add_dir(struct con_completion* completion, const char* cwd, const char* head, int source) {
    struct con_complete_dir* dir = 0;
    int length = 0;

    if (completion->dir_count >= CON_COMPLETE_MAX_DIRS) {
        return;
    }
    dir = &completion->dirs[completion->dir_count];
    dir->source = source;
    dir->path[0] = '\0';
    if (head[0] != '/') {
        /* SUN resolves a path from the root: a relative one goes after the
         * shell's directory. */
        copy_text(dir->path, CON_COMPLETE_PATH, cwd[0] != '\0' ? cwd : "/");
        length = (int)strlen(dir->path);
        if (head[0] != '\0' && length > 0 && dir->path[length - 1] != '/' && length + 1 < CON_COMPLETE_PATH) {
            dir->path[length++] = '/';
            dir->path[length] = '\0';
        }
    }
    if (length + (int)strlen(head) >= CON_COMPLETE_PATH) {
        return;
    }
    copy_text(dir->path + length, CON_COMPLETE_PATH - length, head);
    length = (int)strlen(dir->path);
    if (length > 1 && dir->path[length - 1] == '/') {
        dir->path[length - 1] = '\0';
    }
    completion->dir_count += 1;
}

/* Keeps `name` in order and once. A full list keeps the first names. */
static void insert_name(struct con_completion* completion, const char* name, int length) {
    int low = 0;
    int high = completion->count;

    while (low < high) {
        const int middle = (low + high) / 2;
        const int order = strcmp(completion->names[middle], name);
        if (order == 0) {
            return;
        }
        if (order < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low >= CON_COMPLETE_MAX) {
        return;
    }
    if (completion->count == CON_COMPLETE_MAX) {
        completion->count -= 1;
    }
    memmove(completion->names[low + 1], completion->names[low],
        (unsigned long)(completion->count - low) * CON_COMPLETE_NAME);
    memcpy(completion->names[low], name, (unsigned long)length);
    completion->names[low][length] = '\0';
    completion->count += 1;
}

/* `name` is `length` bytes, not always ended there (foo.sxe offered as foo). */
static void offer(struct con_completion* completion, const char* name, int length) {
    const int prefix_length = (int)strlen(completion->prefix);
    char copy[CON_COMPLETE_NAME];

    if (length >= CON_COMPLETE_NAME || length < prefix_length ||
        strncmp(name, completion->prefix, (unsigned long)prefix_length) != 0) {
        return;
    }
    memcpy(copy, name, (unsigned long)length);
    copy[length] = '\0';
    insert_name(completion, copy, length);
}

int con_complete_begin(struct con_completion* completion, const char* line, int caret, const char* cwd,
    const char builtins[][CON_COMPLETE_BUILTIN_NAME], int builtin_count) {
    char typed[CON_COMPLETE_PATH];
    int typed_length = 0;
    int expect_command = 1;
    int index = 0;
    int slash = -1;
    int found = 0;

    memset(completion, 0, sizeof(*completion));
    completion->index = -1;
    copy_text(completion->line, CON_COMPLETE_LINE, line);
    line = completion->line;
    if (caret < 0) {
        caret = 0;
    }
    if (caret > (int)strlen(line)) {
        caret = (int)strlen(line);
    }

    /* Walk the words before the caret, as sh splits them, to know whether the
     * one under it names a program: the first of a command, or the one after
     * `start`. */
    completion->word_start = caret;
    completion->word_end = caret;
    while (index < caret) {
        const char value = line[index];
        if (is_space(value)) {
            ++index;
            continue;
        }
        if (value == '|' || value == ';') {
            expect_command = 1;
            ++index;
            continue;
        }
        if (value == '<' || value == '>') {
            expect_command = 0;
            ++index;
            continue;
        }
        {
            const int start = index;
            const int end = word_end_from(line, index);
            if (end >= caret) {
                completion->word_start = start;
                completion->word_end = end;
                found = 1;
                break;
            }
            if (!(expect_command && end - start == 5 && strncmp(line + start, "start", 5) == 0)) {
                expect_command = 0;
            }
            index = end;
        }
    }
    if (!found) {
        completion->word_end = word_end_from(line, caret);
    }
    completion->command = expect_command;

    /* The word as sh will read it, up to the caret: without its quotes. */
    for (index = completion->word_start; index < caret; ++index) {
        if (line[index] == '"' || line[index] == '\'') {
            continue;
        }
        if (typed_length + 1 >= CON_COMPLETE_PATH) {
            return 0;
        }
        if (line[index] == '/') {
            slash = typed_length;
        }
        typed[typed_length++] = line[index];
    }
    typed[typed_length] = '\0';
    if (typed_length - (slash + 1) >= CON_COMPLETE_NAME) {
        return 0;
    }
    copy_text(completion->prefix, CON_COMPLETE_NAME, typed + (slash + 1));
    typed[slash + 1] = '\0';
    copy_text(completion->head, CON_COMPLETE_PATH, typed);

    if (completion->head[0] != '\0') {
        add_dir(completion, cwd, completion->head, CON_COMPLETE_FILES);
    } else if (completion->command) {
        /* A bare program name: sh's own commands and its search path. */
        for (index = 0; index < builtin_count; ++index) {
            offer(completion, builtins[index], (int)strlen(builtins[index]));
        }
        add_dir(completion, cwd, "/bin", CON_COMPLETE_PROGRAMS);
        add_dir(completion, cwd, "/system", CON_COMPLETE_PROGRAMS);
        add_dir(completion, cwd, "/rescue/bin", CON_COMPLETE_PROGRAMS);
    } else {
        add_dir(completion, cwd, "", CON_COMPLETE_FILES);
    }
    return completion->dir_count;
}

void con_complete_add(struct con_completion* completion, int dir, const char* name, int is_file) {
    int length = (int)strlen(name);

    if (dir < 0 || dir >= completion->dir_count) {
        return;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return;
    }
    /* Hidden names only when the word asks for them. */
    if (name[0] == '.' && completion->prefix[0] != '.') {
        return;
    }
    if (completion->dirs[dir].source == CON_COMPLETE_PROGRAMS && !is_file) {
        return;
    }
    if (completion->dirs[dir].source == CON_COMPLETE_PROGRAMS && length > 4 &&
        strcmp(name + length - 4, ".sxe") == 0) {
        length -= 4;
    }
    offer(completion, name, length);
}

static int needs_quotes(const char* text) {
    for (; *text != '\0'; ++text) {
        if (is_break(*text)) {
            return 1;
        }
    }
    return 0;
}

static int append(char* out, int capacity, int length, const char* text, int count) {
    if (length < 0 || length + count >= capacity) {
        return -1;
    }
    memcpy(out + length, text, (unsigned long)count);
    return length + count;
}

int con_complete_step(struct con_completion* completion, int direction, char* out, int capacity, int* caret_out) {
    const char* name = 0;
    int quoted = 0;
    int length = 0;

    if (completion->count == 0) {
        return 0;
    }
    if (completion->index < 0) {
        completion->index = direction < 0 ? completion->count - 1 : 0;
    } else {
        completion->index = (completion->index + (direction < 0 ? completion->count - 1 : 1)) % completion->count;
    }
    name = completion->names[completion->index];
    quoted = needs_quotes(completion->head) || needs_quotes(name);

    length = append(out, capacity, 0, completion->line, completion->word_start);
    if (quoted) {
        length = append(out, capacity, length, "\"", 1);
    }
    length = append(out, capacity, length, completion->head, (int)strlen(completion->head));
    length = append(out, capacity, length, name, (int)strlen(name));
    if (quoted) {
        length = append(out, capacity, length, "\"", 1);
    }
    if (length < 0) {
        return 0;
    }
    *caret_out = length;
    length = append(out, capacity, length, completion->line + completion->word_end,
        (int)strlen(completion->line + completion->word_end));
    if (length < 0) {
        return 0;
    }
    out[length] = '\0';
    return 1;
}
