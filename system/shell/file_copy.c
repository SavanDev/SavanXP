#include "shell/file_copy.h"

#include "shell/shell_io.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* See file_copy.h. The walk keeps one open directory per level and the two
 * paths it is at, `from` and `to`, which grow by "/<name>" for the entry being
 * worked on and shrink back to the level's own length when it is done.
 *
 * It makes no system call: everything goes through shell/file_copy_io.h, and
 * a failure travels as -errno from there to `op->error`. */

int file_copy_join(char *out, size_t capacity, const char *directory, const char *name)
{
    int written;

    if (out == 0 || capacity == 0 || directory == 0 || name == 0)
    {
        return -1;
    }
    written = strcmp(directory, "/") == 0 ? snprintf(out, capacity, "/%s", name)
                                          : snprintf(out, capacity, "%s/%s", directory, name);
    return written >= 0 && (size_t)written < capacity ? 0 : -1;
}

int file_copy_running(const struct file_copy *op)
{
    return op != 0 && (op->state == FILE_COPY_COUNTING || op->state == FILE_COPY_COPYING ||
                       op->state == FILE_COPY_REMOVING);
}

static void file_copy_set_path(char *field, const char *path)
{
    snprintf(field, FILE_COPY_PATH_CAPACITY, "%s", path);
}

/* Both paths back to the directory the walk is in (the root's parent when the
 * walk is at the root). */
static void file_copy_trim(struct file_copy *op)
{
    if (op->depth > 0)
    {
        op->from[op->levels[op->depth - 1].from_length] = '\0';
        op->to[op->levels[op->depth - 1].to_length] = '\0';
    }
}

/* Only cross-volume moves need this list. Keep both names, even when the
 * root arguments were spelled differently or ended in a slash. */
struct file_copy_entry {
    struct file_copy_entry *next;
    uint64_t revisions[2];
    size_t to_offset;
    char paths[];
};

static long file_copy_record(struct file_copy *op)
{
    size_t from_size = strlen(op->from) + 1;
    size_t to_size = strlen(op->to) + 1;
    struct file_copy_entry *entry = malloc(sizeof(*entry) + from_size + to_size);
    if (!entry)
    {
        return -ENOMEM;
    }
    memcpy(entry->revisions, op->revisions, sizeof(entry->revisions));
    entry->to_offset = from_size;
    memcpy(entry->paths, op->from, from_size);
    memcpy(entry->paths + from_size, op->to, to_size);
    entry->next = op->copied;
    op->copied = entry;
    return 0;
}

static void file_copy_forget(struct file_copy *op)
{
    while (op->copied)
    {
        struct file_copy_entry *next = op->copied->next;
        free(op->copied);
        op->copied = next;
    }
}

/* The removal names both paths absolutely, as they stand now. */
static long file_copy_remove(const char *from, const char *to, const uint64_t revisions[2])
{
    char source[FILE_COPY_PATH_CAPACITY];
    char copy[FILE_COPY_PATH_CAPACITY];
    long result = file_copy_io_resolve(from, source, sizeof(source));

    if (result < 0)
        return result;
    if (to != 0 && (result = file_copy_io_resolve(to, copy, sizeof(copy))) < 0)
        return result;
    return file_copy_io_delete_if_unchanged(source, to != 0 ? copy : 0, revisions);
}

static void file_copy_close_files(struct file_copy *op, int remove_partial)
{
    if (op->in_fd >= 0)
    {
        (void)file_copy_io_close(op->in_fd);
        op->in_fd = -1;
    }
    if (op->out_fd >= 0)
    {
        if (remove_partial && op->created_output)
        {
            uint64_t revisions[2] = {op->revisions[1], 0};
            (void)file_copy_remove(op->to, 0, revisions);
        }
        (void)file_copy_io_close(op->out_fd);
        op->out_fd = -1;
    }
}

static void file_copy_close_levels(struct file_copy *op)
{
    while (op->depth > 0)
    {
        op->depth -= 1;
        if (op->levels[op->depth].directory != 0)
        {
            file_copy_io_close_directory(op->levels[op->depth].directory);
            op->levels[op->depth].directory = 0;
        }
    }
}

/* Opens the directory at `from` as a new level. 0, or -errno. */
static long file_copy_push(struct file_copy *op)
{
    struct file_copy_io_directory *directory = 0;
    long result;

    if (op->depth >= FILE_COPY_MAX_DEPTH)
    {
        return -ENAMETOOLONG;
    }
    result = file_copy_io_open_directory(op->from, &directory);
    if (result < 0)
    {
        return result;
    }
    op->levels[op->depth].directory = directory;
    op->levels[op->depth].from_length = strlen(op->from);
    op->levels[op->depth].to_length = strlen(op->to);
    op->depth += 1;
    return 0;
}

static void file_copy_pop(struct file_copy *op)
{
    if (op->depth <= 0)
    {
        return;
    }
    op->depth -= 1;
    file_copy_io_close_directory(op->levels[op->depth].directory);
    op->levels[op->depth].directory = 0;
    file_copy_trim(op);
}

/* Appends "/<name>" to `path`, which is `length` long. */
static int file_copy_append(char *path, size_t length, const char *name)
{
    int written = length == 1 && path[0] == '/' ? snprintf(path + length, FILE_COPY_PATH_CAPACITY - length, "%s", name)
                                                : snprintf(path + length, FILE_COPY_PATH_CAPACITY - length, "/%s", name);
    return written >= 0 && (size_t)written < FILE_COPY_PATH_CAPACITY - length ? 0 : -1;
}

/* The next entry of the deepest level, with `from` and `to` extended to it.
 * 1 with an entry, 0 when the level is exhausted, -1 when the names do not
 * fit, -2 on a directory read error; `*error` says why for the last two. */
static int file_copy_next(struct file_copy *op, long *error)
{
    struct file_copy_level *level = &op->levels[op->depth - 1];
    char name[FILE_COPY_PATH_CAPACITY];
    long result = file_copy_io_next_entry(level->directory, name, sizeof(name));

    if (result == -ENAMETOOLONG)
    {
        *error = result;
        return -1;
    }
    if (result <= 0)
    {
        *error = result;
        return result == 0 ? 0 : -2;
    }
    if (file_copy_append(op->from, level->from_length, name) != 0 ||
        file_copy_append(op->to, level->to_length, name) != 0)
    {
        file_copy_trim(op);
        *error = -ENAMETOOLONG;
        return -1;
    }
    return 1;
}

/* A failure (-errno in `result`) on the entry at `from`: reported, then
 * either skipped (FILE_COPY_KEEP_GOING, below the root) or the end of the
 * whole copy. */
static int file_copy_error(struct file_copy *op, const char *what, long result, int allow_skip)
{
    int error = result < 0 ? (int)-result : EIO;

    if (op->report != 0)
    {
        op->report(op->from, what, error, op->user);
    }
    file_copy_close_files(op, 1);
    file_copy_set_path(op->failed_path, op->from);
    op->error = error;
    if (allow_skip && (op->flags & FILE_COPY_KEEP_GOING) != 0 && op->depth > 0 && op->state != FILE_COPY_REMOVING)
    {
        op->failures += 1;
        file_copy_trim(op);
        return 1;
    }
    file_copy_forget(op);
    file_copy_close_levels(op);
    op->state = FILE_COPY_FAILED;
    return -error;
}

static int file_copy_fail(struct file_copy *op, const char *what, long result)
{
    return file_copy_error(op, what, result, 1);
}

/* Never retry a failed cursor. With KEEP_GOING a nested failure still lets
 * the caller copy siblings. The recorded failure prevents source removal. */
static int file_copy_listing_error(struct file_copy *op, long result)
{
    int outcome = file_copy_error(op, "read folder", result, op->depth > 1);
    if (outcome > 0) file_copy_pop(op);
    return outcome;
}

static int file_copy_same(const struct file_copy_io_id *a, const struct file_copy_io_id *b)
{
    return a->volume == b->volume && a->node == b->node;
}

/* Resolve the destination's parent first: the destination may not exist.
 * A filesystem alias can have a different spelling even after resolving. */
static long file_copy_check_target(const struct file_copy_io_id *source, int source_is_directory,
                                   const char *to, unsigned int flags)
{
    struct file_copy_io_id other;
    long result = file_copy_io_id(to, &other);
    int exists = result == 0;

    if (!exists && result != -ENOENT) return result;
    if (exists && file_copy_same(source, &other)) return -EINVAL;
    if (source_is_directory)
    {
        char parent[FILE_COPY_PATH_CAPACITY];
        char resolved[FILE_COPY_PATH_CAPACITY];
        file_copy_set_path(parent, to);
        size_t length = strlen(parent);
        while (length > 1 && parent[length - 1] == '/') parent[--length] = 0;
        char *slash = strrchr(parent, '/');
        if (slash) slash[slash == parent ? 1 : 0] = 0;
        result = file_copy_io_resolve(slash ? parent : ".", resolved, sizeof(resolved));
        if (result < 0) return result;
        for (;;)
        {
            if ((result = file_copy_io_id(resolved, &other)) < 0) return result;
            if (file_copy_same(source, &other)) return -EINVAL;
            if (strcmp(resolved, "/") == 0) break;
            slash = strrchr(resolved, '/');
            slash[slash == resolved ? 1 : 0] = 0;
        }
    }
    return exists && !(flags & FILE_COPY_MERGE) ? -EEXIST : 0;
}

int file_copy_begin(struct file_copy *op, const char *from, const char *to, unsigned int flags)
{
    void (*report)(const char *, const char *, int, void *);
    void *user;
    struct file_copy_io_info info;
    struct file_copy_io_id source;
    long result;

    if (op == 0 || from == 0 || to == 0 || from[0] == '\0' || to[0] == '\0' ||
        strlen(from) >= FILE_COPY_PATH_CAPACITY || strlen(to) >= FILE_COPY_PATH_CAPACITY)
    {
        return -EINVAL;
    }
    report = op->report;
    user = op->user;
    memset(op, 0, sizeof(*op));
    op->report = report;
    op->user = user;
    op->flags = flags;
    op->in_fd = -1;
    op->out_fd = -1;

    if ((result = file_copy_io_query(from, &info)) < 0 || (result = file_copy_io_id(from, &source)) < 0)
    {
        return (int)result;
    }
    result = file_copy_check_target(&source, info.type == SHELL_IO_DIRECTORY, to, flags);
    if (result != 0) return (int)result;

    file_copy_set_path(op->root_from, from);
    file_copy_set_path(op->root_to, to);
    file_copy_set_path(op->from, from);
    file_copy_set_path(op->to, to);
    file_copy_set_path(op->current, from);
    op->root_is_directory = info.type == SHELL_IO_DIRECTORY;

    if ((flags & FILE_COPY_MOVE) != 0)
    {
        result = file_copy_io_rename(from, to, (flags & FILE_COPY_MERGE) != 0);
        if (result == 0)
        {
            op->renamed = 1;
            op->total_items = 1;
            op->done_items = 1;
            op->state = FILE_COPY_DONE;
            return 0;
        }
        if (result != -EXDEV)
        {
            return (int)result;
        }
    }
    op->state = (flags & FILE_COPY_NO_COUNT) != 0 ? FILE_COPY_COPYING : FILE_COPY_COUNTING;
    return 0;
}

/* ---- counting --------------------------------------------------------------- */

static void file_copy_start_copying(struct file_copy *op)
{
    file_copy_close_levels(op);
    file_copy_set_path(op->from, op->root_from);
    file_copy_set_path(op->to, op->root_to);
    op->root_started = 0;
    op->state = FILE_COPY_COPYING;
}

/* What cannot be read here is not counted; the copying walk meets it again
 * and reports it. */
static int file_copy_count_step(struct file_copy *op)
{
    struct file_copy_io_info info;
    long error = 0;
    int next;

    if (!op->root_started)
    {
        op->root_started = 1;
        op->total_items = 1;
        if (file_copy_io_query(op->from, &info) == 0 && info.type != SHELL_IO_DIRECTORY)
        {
            op->total_bytes = (unsigned long long)info.size;
        }
        if (!op->root_is_directory || file_copy_push(op) != 0)
        {
            file_copy_start_copying(op);
        }
        return 1;
    }
    if (op->depth == 0)
    {
        file_copy_start_copying(op);
        return 1;
    }
    next = file_copy_next(op, &error);
    if (next == -2)
    {
        return file_copy_listing_error(op, error);
    }
    if (next == 0)
    {
        file_copy_pop(op);
        if (op->depth == 0)
        {
            file_copy_start_copying(op);
        }
        return 1;
    }
    if (next < 0)
    {
        return 1;
    }
    op->total_items += 1;
    if (file_copy_io_query(op->from, &info) == 0)
    {
        if (info.type == SHELL_IO_DIRECTORY)
        {
            if (file_copy_push(op) == 0)
            {
                return 1;
            }
        }
        else
        {
            op->total_bytes += (unsigned long long)info.size;
        }
    }
    file_copy_trim(op);
    return 1;
}

/* ---- copying ------------------------------------------------------------------ */

static long file_copy_make_directory(struct file_copy *op, const struct file_copy_io_info *info)
{
    struct file_copy_io_info existing;
    /* The owner must be able to fill it, whatever the source's mode. */
    long result = file_copy_io_make_directory(op->to, (info->mode & 0777) | 0700);

    if (result == 0)
    {
        return 0;
    }
    if ((op->flags & FILE_COPY_MERGE) != 0 && result == -EEXIST && file_copy_io_query(op->to, &existing) == 0 &&
        existing.type == SHELL_IO_DIRECTORY)
    {
        return 0;
    }
    return result;
}

unsigned int file_copy_mode(unsigned int source_mode, int source_records_owners,
                            const unsigned char *head, size_t head_length)
{
    unsigned int mode = source_mode & 0777;

    if (!source_records_owners && head_length >= 4 && memcmp(head, "\177ELF", 4) == 0)
        mode |= (mode & 0444) >> 2;
    return mode;
}

/* The mode to create the copy of the open source with, or -errno when the
 * source could not be read back to its start. */
static long file_copy_source_mode(long handle, const struct file_copy_io_info *info)
{
    unsigned char head[4];
    long records = file_copy_io_records_owners(handle);
    long count;
    long rewound;

    /* Unknown is taken as recorded: the source's bits, as before. */
    if (records != 0)
        return (long)file_copy_mode(info->mode, 1, 0, 0);
    count = file_copy_io_read(handle, head, sizeof(head));
    if (count < 0)
        return count;
    /* The copy reads from the start: a source left past it would lose bytes. */
    rewound = file_copy_io_rewind(handle);
    if (rewound < 0)
        return rewound;
    return (long)file_copy_mode(info->mode, 0, head, (size_t)count);
}

static int file_copy_open_files(struct file_copy *op, const struct file_copy_io_info *info)
{
    struct file_copy_io_info input, output;
    int moving = (op->flags & FILE_COPY_MOVE) != 0;
    long result;
    long mode;
    long out;

    file_copy_set_path(op->current, op->from);
    op->created_output = 0;
    op->file_bytes = 0;
    result = file_copy_io_open_read(op->from);
    if (result < 0)
        return file_copy_fail(op, "open", result);
    op->in_fd = result;
    if ((result = file_copy_io_query_handle(op->in_fd, &input)) < 0)
        return file_copy_fail(op, "open", result);
    if (moving && (result = file_copy_io_revision(op->in_fd, &op->revisions[0])) < 0)
        return file_copy_fail(op, "read", result);

    op->source_size = input.size;
    op->source_mtime = input.mtime;
    mode = file_copy_source_mode(op->in_fd, info);
    if (mode < 0)
        return file_copy_fail(op, "read", mode);
    out = file_copy_io_create(op->to, (unsigned int)mode);
    int created = out >= 0;
    if (!created)
    {
        struct file_copy_io_id input_id, output_id;

        if (out != -EEXIST || !(op->flags & FILE_COPY_MERGE))
            return file_copy_fail(op, "create", out);
        out = file_copy_io_open_write(op->to);
        if (out < 0)
            return file_copy_fail(op, "open", out);
        op->out_fd = out;
        if ((result = file_copy_io_id_of(op->in_fd, &input_id)) < 0 ||
            (result = file_copy_io_id_of(op->out_fd, &output_id)) < 0)
            return file_copy_fail(op, "open", result);
        if (file_copy_same(&input_id, &output_id))
            return file_copy_fail(op, "open", -EINVAL);
        if ((result = file_copy_io_truncate(op->out_fd)) < 0)
            return file_copy_fail(op, "write", result);
    }
    op->out_fd = out;
    if (created || moving)
    {
        if ((result = file_copy_io_revision(op->out_fd, &op->revisions[1])) < 0 ||
            (result = file_copy_io_query_handle(op->out_fd, &output)) < 0)
            return file_copy_fail(op, "open", result);
        if (output.size != 0)
            return file_copy_fail(op, "open", -EBUSY);
        op->created_output = created;
    }
    return 1;
}

/* One buffer of the open file; at its end, the file counts as done. */
static int file_copy_pump(struct file_copy *op)
{
    long count = file_copy_io_read(op->in_fd, op->buffer, sizeof(op->buffer));
    long written = 0;
    long result;

    if (count < 0)
    {
        return file_copy_fail(op, "read", count);
    }
    if (count == 0)
    {
        /* The copy keeps the source's modification time, as a copy made by
         * the Windows shell does. Best effort: a volume that cannot take it
         * still gets the file. */
        if (op->source_mtime != 0)
            (void)file_copy_io_set_time(op->out_fd, op->source_mtime);
        if (op->flags & FILE_COPY_MOVE)
        {
            if (op->file_bytes != op->source_size)
                return file_copy_fail(op, "read", -EBUSY);
            if ((result = file_copy_io_sync(op->out_fd)) < 0)
                return file_copy_fail(op, "write", result);
        }
        (void)file_copy_io_close(op->in_fd);
        op->in_fd = -1;
        result = file_copy_io_close(op->out_fd);
        op->out_fd = -1;
        if (result < 0)
        {
            /* The data may not have reached the disk: the file is not a
             * copy. */
            return file_copy_fail(op, "write", result);
        }
        if ((op->flags & FILE_COPY_MOVE) && (result = file_copy_record(op)) < 0)
            return file_copy_fail(op, "record", result);
        op->done_items += 1;
        file_copy_trim(op);
        return 1;
    }
    while (written < count)
    {
        size_t remaining = (size_t)(count - written);
        if (op->created_output || (op->flags & FILE_COPY_MOVE))
            result = file_copy_io_write_if_unchanged(op->out_fd, op->buffer + written, remaining, &op->revisions[1]);
        else
            result = file_copy_io_write(op->out_fd, op->buffer + written, remaining);
        if (result <= 0)
        {
            return file_copy_fail(op, "write", result == 0 ? -EIO : result);
        }
        written += result;
    }
    op->file_bytes += (unsigned long long)count;
    op->done_bytes += (unsigned long long)count;
    return 1;
}

static int file_copy_enter(struct file_copy *op, const struct file_copy_io_info *info)
{
    long result;

    file_copy_set_path(op->current, op->from);
    if ((result = file_copy_make_directory(op, info)) != 0)
    {
        return file_copy_fail(op, "create folder", result);
    }
    if (op->flags & FILE_COPY_MOVE)
    {
        op->created_output = 0;
        result = file_copy_io_open_query(op->from);
        if (result >= 0)
        {
            op->in_fd = result;
            result = file_copy_io_open_query(op->to);
        }
        if (result >= 0)
        {
            op->out_fd = result;
            if ((result = file_copy_io_revision(op->in_fd, &op->revisions[0])) >= 0 &&
                (result = file_copy_io_revision(op->out_fd, &op->revisions[1])) >= 0 &&
                (result = file_copy_io_sync(op->out_fd)) >= 0)
                result = file_copy_record(op);
        }
        if (result < 0)
            return file_copy_fail(op, "record", result);
        file_copy_close_files(op, 0);
    }
    op->done_items += 1;
    if ((result = file_copy_push(op)) != 0)
    {
        return file_copy_fail(op, "read folder", result);
    }
    return 1;
}

static int file_copy_copy_step(struct file_copy *op)
{
    struct file_copy_io_info info;
    long error = 0;
    long result;
    int next;

    if (op->in_fd >= 0)
    {
        return file_copy_pump(op);
    }
    if (!op->root_started)
    {
        op->root_started = 1;
        if ((result = file_copy_io_query(op->from, &info)) < 0)
        {
            return file_copy_fail(op, "open", result);
        }
        return info.type == SHELL_IO_DIRECTORY ? file_copy_enter(op, &info) : file_copy_open_files(op, &info);
    }
    if (op->depth == 0)
    {
        if ((op->flags & FILE_COPY_MOVE) != 0)
        {
            if (op->failures)
            {
                file_copy_forget(op);
                op->state = FILE_COPY_FAILED;
                return -op->error;
            }
            op->state = FILE_COPY_REMOVING;
            return 1;
        }
        op->state = FILE_COPY_DONE;
        return 0;
    }
    next = file_copy_next(op, &error);
    if (next == -2)
    {
        return file_copy_listing_error(op, error);
    }
    if (next == 0)
    {
        file_copy_pop(op);
        return 1;
    }
    if (next < 0)
    {
        return file_copy_fail(op, "open", error);
    }
    if ((result = file_copy_io_query(op->from, &info)) < 0)
    {
        return file_copy_fail(op, "open", result);
    }
    return info.type == SHELL_IO_DIRECTORY ? file_copy_enter(op, &info) : file_copy_open_files(op, &info);
}

/* ---- removing a moved source -------------------------------------------------- */

/* The manifest is already in child-first order. A new child therefore
 * makes rmdir fail and a changed endpoint makes conditional deletion fail. */
static int file_copy_remove_step(struct file_copy *op)
{
    struct file_copy_entry *entry = op->copied;
    if (!entry)
    {
        op->state = FILE_COPY_DONE;
        return 0;
    }
    file_copy_set_path(op->from, entry->paths);
    long result = file_copy_remove(entry->paths, entry->paths + entry->to_offset, entry->revisions);
    if (result < 0)
    {
        return file_copy_fail(op, "remove", result);
    }
    op->copied = entry->next;
    free(entry);
    return 1;
}

int file_copy_step(struct file_copy *op)
{
    if (op == 0)
    {
        return -EINVAL;
    }
    switch (op->state)
    {
    case FILE_COPY_COUNTING:
        return file_copy_count_step(op);
    case FILE_COPY_COPYING:
        return file_copy_copy_step(op);
    case FILE_COPY_REMOVING:
        return file_copy_remove_step(op);
    case FILE_COPY_DONE:
        return 0;
    case FILE_COPY_FAILED:
        return -op->error;
    default:
        return -EINVAL;
    }
}

void file_copy_cancel(struct file_copy *op)
{
    if (!file_copy_running(op))
    {
        return;
    }
    file_copy_close_files(op, 1);
    file_copy_close_levels(op);
    file_copy_forget(op);
    op->state = FILE_COPY_CANCELLED;
}

int file_copy_free_name(const char *directory, const char *name, char *out, size_t capacity)
{
    char candidate[FILE_COPY_PATH_CAPACITY];
    char path[FILE_COPY_PATH_CAPACITY];
    struct file_copy_io_info info;
    int attempt;

    if (directory == 0 || name == 0 || out == 0 || name[0] == '\0')
    {
        return -1;
    }
    for (attempt = 0; attempt < 100; ++attempt)
    {
        int written = attempt == 0   ? snprintf(candidate, sizeof(candidate), "%s", name)
                      : attempt == 1 ? snprintf(candidate, sizeof(candidate), "Copy of %s", name)
                                     : snprintf(candidate, sizeof(candidate), "Copy (%d) of %s", attempt, name);

        if (written < 0 || (size_t)written >= sizeof(candidate) || (size_t)written >= capacity ||
            file_copy_join(path, sizeof(path), directory, candidate) != 0)
        {
            return -1;
        }
        if (file_copy_io_query(path, &info) != 0)
        {
            snprintf(out, capacity, "%s", candidate);
            return 0;
        }
    }
    return -1;
}
