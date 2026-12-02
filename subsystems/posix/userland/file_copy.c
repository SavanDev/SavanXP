#include "file_copy.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <savanxp/file_revision.h>
#include <savanxp/volume.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* See file_copy.h. The walk keeps one open directory per level and the two
 * paths it is at, `from` and `to`, which grow by "/<name>" for the entry being
 * worked on and shrink back to the level's own length when it is done. */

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

static int file_copy_record(struct file_copy *op)
{
    size_t from_size = strlen(op->from) + 1;
    size_t to_size = strlen(op->to) + 1;
    struct file_copy_entry *entry = malloc(sizeof(*entry) + from_size + to_size);
    if (!entry)
    {
        errno = ENOMEM;
        return -1;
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

static int file_copy_revision(int fd, uint64_t *revision)
{
    long result = savanxp_file_revision(fd);
    if (result < 0)
    {
        errno = (int)-result;
        return -1;
    }
    *revision = (uint64_t)result;
    return 0;
}

static long file_copy_remove(const char *from, const char *to, const uint64_t revisions[2])
{
    char *source = from[0] == '/' ? NULL : realpath(from, NULL);
    if (from[0] != '/' && !source) return -errno;
    char *copy = to && to[0] != '/' ? realpath(to, NULL) : NULL;
    long result = to && to[0] != '/' && !copy ? -errno :
        savanxp_delete_if_unchanged(source ? source : from, copy ? copy : to, revisions);
    free(source);
    free(copy);
    return result;
}

static void file_copy_close_files(struct file_copy *op, int remove_partial)
{
    if (op->in_fd >= 0)
    {
        close(op->in_fd);
        op->in_fd = -1;
    }
    if (op->out_fd >= 0)
    {
        if (remove_partial && op->created_output)
        {
            uint64_t revisions[2] = {op->revisions[1], 0};
            (void)file_copy_remove(op->to, NULL, revisions);
        }
        close(op->out_fd);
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
            closedir(op->levels[op->depth].directory);
            op->levels[op->depth].directory = 0;
        }
    }
}

/* Opens the directory at `from` as a new level. */
static int file_copy_push(struct file_copy *op)
{
    DIR *directory;

    if (op->depth >= FILE_COPY_MAX_DEPTH)
    {
        errno = ENAMETOOLONG;
        return -1;
    }
    directory = opendir(op->from);
    if (directory == 0)
    {
        return -1;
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
    closedir(op->levels[op->depth].directory);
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
 * fit, -2 on a directory read error. */
static int file_copy_next(struct file_copy *op)
{
    struct file_copy_level *level = &op->levels[op->depth - 1];
    struct dirent *entry;

    for (;;)
    {
        errno = 0;
        entry = readdir(level->directory);
        if (entry == 0)
        {
            return errno ? -2 : 0;
        }
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
        {
            break;
        }
    }
    if (file_copy_append(op->from, level->from_length, entry->d_name) != 0 ||
        file_copy_append(op->to, level->to_length, entry->d_name) != 0)
    {
        file_copy_trim(op);
        errno = ENAMETOOLONG;
        return -1;
    }
    return 1;
}

/* A failure on the entry at `from`: reported, then either skipped
 * (FILE_COPY_KEEP_GOING, below the root) or the end of the whole copy. */
static int file_copy_error(struct file_copy *op, const char *what, int allow_skip)
{
    int error = errno != 0 ? errno : EIO;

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

static int file_copy_fail(struct file_copy *op, const char *what)
{
    return file_copy_error(op, what, 1);
}

/* Never retry a failed cursor. With KEEP_GOING a nested failure still lets
 * the caller copy siblings. The recorded failure prevents source removal. */
static int file_copy_listing_error(struct file_copy *op)
{
    int result = file_copy_error(op, "read folder", op->depth > 1);
    if (result > 0) file_copy_pop(op);
    return result;
}

static int file_copy_same(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

/* Resolve the destination's parent first: the destination may not exist.
 * A filesystem alias can have a different spelling even after realpath. */
static int file_copy_check_target(const struct stat *source, const char *to, unsigned int flags)
{
    struct stat other;
    int exists = stat(to, &other) == 0;
    if (!exists && errno != ENOENT) return -errno;
    if (exists && file_copy_same(source, &other)) return -EINVAL;
    if (S_ISDIR(source->st_mode))
    {
        char parent[FILE_COPY_PATH_CAPACITY];
        file_copy_set_path(parent, to);
        size_t length = strlen(parent);
        while (length > 1 && parent[length - 1] == '/') parent[--length] = 0;
        char *slash = strrchr(parent, '/');
        if (slash) slash[slash == parent ? 1 : 0] = 0;
        char *resolved = realpath(slash ? parent : ".", NULL);
        if (!resolved) return -errno;
        int result = 0;
        for (;;)
        {
            if (stat(resolved, &other) != 0) { result = -errno; break; }
            if (file_copy_same(source, &other)) { result = -EINVAL; break; }
            if (strcmp(resolved, "/") == 0) break;
            slash = strrchr(resolved, '/');
            slash[slash == resolved ? 1 : 0] = 0;
        }
        free(resolved);
        if (result) return result;
    }
    return exists && !(flags & FILE_COPY_MERGE) ? -EEXIST : 0;
}

int file_copy_begin(struct file_copy *op, const char *from, const char *to, unsigned int flags)
{
    void (*report)(const char *, const char *, int, void *);
    void *user;
    struct stat info;
    int result;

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

    if (lstat(from, &info) != 0)
    {
        return -errno;
    }
    result = file_copy_check_target(&info, to, flags);
    if (result != 0) return result;

    file_copy_set_path(op->root_from, from);
    file_copy_set_path(op->root_to, to);
    file_copy_set_path(op->from, from);
    file_copy_set_path(op->to, to);
    file_copy_set_path(op->current, from);
    op->root_is_directory = S_ISDIR(info.st_mode);

    if ((flags & FILE_COPY_MOVE) != 0)
    {
        if (rename(from, to) == 0)
        {
            op->renamed = 1;
            op->total_items = 1;
            op->done_items = 1;
            op->state = FILE_COPY_DONE;
            return 0;
        }
        if (errno != EXDEV)
        {
            return -errno;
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
    struct stat info;
    int next;

    if (!op->root_started)
    {
        op->root_started = 1;
        op->total_items = 1;
        if (lstat(op->from, &info) == 0 && !S_ISDIR(info.st_mode))
        {
            op->total_bytes = (unsigned long long)info.st_size;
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
    next = file_copy_next(op);
    if (next == -2)
    {
        return file_copy_listing_error(op);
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
    if (lstat(op->from, &info) == 0)
    {
        if (S_ISDIR(info.st_mode))
        {
            if (file_copy_push(op) == 0)
            {
                return 1;
            }
        }
        else
        {
            op->total_bytes += (unsigned long long)info.st_size;
        }
    }
    file_copy_trim(op);
    return 1;
}

/* ---- copying ------------------------------------------------------------------ */

static int file_copy_make_directory(struct file_copy *op, const struct stat *info)
{
    struct stat existing;

    /* The owner must be able to fill it, whatever the source's mode. */
    if (mkdir(op->to, (mode_t)((info->st_mode & 0777) | 0700)) == 0)
    {
        return 0;
    }
    if ((op->flags & FILE_COPY_MERGE) != 0 && errno == EEXIST && stat(op->to, &existing) == 0 &&
        S_ISDIR(existing.st_mode))
    {
        return 0;
    }
    return -1;
}

unsigned int file_copy_mode(unsigned int source_mode, int source_records_owners,
                            const unsigned char *head, size_t head_length)
{
    unsigned int mode = source_mode & 0777;

    if (!source_records_owners && head_length >= 4 && memcmp(head, "\177ELF", 4) == 0)
        mode |= (mode & 0444) >> 2;
    return mode;
}

/* The mode to create the copy of the open source with, or -1 when the
 * source could not be read back to its start. */
static long file_copy_source_mode(int fd, const struct stat *info)
{
    unsigned char head[4];
    long flags = savanxp_volume_flags(fd);
    long count;

    /* Unknown is taken as recorded: the source's bits, as before. */
    if (flags < 0 || (flags & SAVANXP_VOLUME_RECORDS_OWNERS) != 0)
        return (long)file_copy_mode((unsigned int)info->st_mode, 1, 0, 0);
    count = read(fd, head, sizeof(head));
    /* The copy reads from the start: a source left past it would lose bytes. */
    if (count < 0 || lseek(fd, 0, SEEK_SET) != 0)
        return -1;
    return (long)file_copy_mode((unsigned int)info->st_mode, 0, head, (size_t)count);
}

static int file_copy_open_files(struct file_copy *op, const struct stat *info)
{
    struct stat input, output;
    int moving = (op->flags & FILE_COPY_MOVE) != 0;

    file_copy_set_path(op->current, op->from);
    op->created_output = 0;
    op->file_bytes = 0;
    op->in_fd = open(op->from, O_RDONLY);
    if (op->in_fd < 0 || fstat(op->in_fd, &input) != 0)
        return file_copy_fail(op, "open");
    if (moving && file_copy_revision(op->in_fd, &op->revisions[0]) != 0)
        return file_copy_fail(op, "read");

    op->source_size = input.st_size;
    long mode = file_copy_source_mode(op->in_fd, info);
    if (mode < 0)
        return file_copy_fail(op, "read");
    op->out_fd = open(op->to, O_WRONLY | O_CREAT | O_EXCL, (mode_t)mode);
    int created = op->out_fd >= 0;
    if (!created)
    {
        if (errno != EEXIST || !(op->flags & FILE_COPY_MERGE))
            return file_copy_fail(op, "create");
        op->out_fd = open(op->to, O_WRONLY);
        if (op->out_fd < 0 || fstat(op->out_fd, &output) != 0)
            return file_copy_fail(op, "open");
        if (file_copy_same(&input, &output))
        {
            errno = EINVAL;
            return file_copy_fail(op, "open");
        }
        if (S_ISREG(output.st_mode) && ftruncate(op->out_fd, 0) != 0)
            return file_copy_fail(op, "write");
    }
    if (created || moving)
    {
        if (file_copy_revision(op->out_fd, &op->revisions[1]) != 0 || fstat(op->out_fd, &output) != 0)
            return file_copy_fail(op, "open");
        if (output.st_size != 0)
        {
            errno = EBUSY;
            return file_copy_fail(op, "open");
        }
        op->created_output = created;
    }
    return 1;
}

/* One buffer of the open file; at its end, the file counts as done. */
static int file_copy_pump(struct file_copy *op)
{
    long count = read(op->in_fd, op->buffer, sizeof(op->buffer));
    long written = 0;

    if (count < 0)
    {
        return file_copy_fail(op, "read");
    }
    if (count == 0)
    {
        int closed;

        if (op->flags & FILE_COPY_MOVE)
        {
            if (op->file_bytes != op->source_size)
            {
                errno = EBUSY;
                return file_copy_fail(op, "read");
            }
            if (fsync(op->out_fd) != 0) return file_copy_fail(op, "write");
        }
        close(op->in_fd);
        op->in_fd = -1;
        closed = close(op->out_fd);
        op->out_fd = -1;
        if (closed != 0)
        {
            /* The data may not have reached the disk: the file is not a
             * copy. */
            return file_copy_fail(op, "write");
        }
        if ((op->flags & FILE_COPY_MOVE) && file_copy_record(op) != 0)
            return file_copy_fail(op, "record");
        op->done_items += 1;
        file_copy_trim(op);
        return 1;
    }
    while (written < count)
    {
        size_t remaining = (size_t)(count - written);
        long result;
        if (op->created_output || (op->flags & FILE_COPY_MOVE))
        {
            result = savanxp_write_if_unchanged(op->out_fd, op->buffer + written, remaining, &op->revisions[1]);
            if (result < 0) errno = (int)-result;
        }
        else
        {
            result = write(op->out_fd, op->buffer + written, remaining);
        }

        if (result <= 0)
        {
            if (result == 0)
            {
                errno = EIO;
            }
            return file_copy_fail(op, "write");
        }
        written += result;
    }
    op->file_bytes += (unsigned long long)count;
    op->done_bytes += (unsigned long long)count;
    return 1;
}

static int file_copy_enter(struct file_copy *op, const struct stat *info)
{
    file_copy_set_path(op->current, op->from);
    if (file_copy_make_directory(op, info) != 0)
    {
        return file_copy_fail(op, "create folder");
    }
    if (op->flags & FILE_COPY_MOVE)
    {
        op->created_output = 0;
        op->in_fd = open(op->from, O_RDONLY);
        op->out_fd = open(op->to, O_RDONLY);
        if (op->in_fd < 0 || op->out_fd < 0 ||
            file_copy_revision(op->in_fd, &op->revisions[0]) != 0 ||
            file_copy_revision(op->out_fd, &op->revisions[1]) != 0 || fsync(op->out_fd) != 0 ||
            file_copy_record(op) != 0)
            return file_copy_fail(op, "record");
        file_copy_close_files(op, 0);
    }
    op->done_items += 1;
    if (file_copy_push(op) != 0)
    {
        return file_copy_fail(op, "read folder");
    }
    return 1;
}

static int file_copy_copy_step(struct file_copy *op)
{
    struct stat info;
    int next;

    if (op->in_fd >= 0)
    {
        return file_copy_pump(op);
    }
    if (!op->root_started)
    {
        op->root_started = 1;
        if (lstat(op->from, &info) != 0)
        {
            return file_copy_fail(op, "open");
        }
        return S_ISDIR(info.st_mode) ? file_copy_enter(op, &info) : file_copy_open_files(op, &info);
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
    next = file_copy_next(op);
    if (next == -2)
    {
        return file_copy_listing_error(op);
    }
    if (next == 0)
    {
        file_copy_pop(op);
        return 1;
    }
    if (next < 0)
    {
        return file_copy_fail(op, "open");
    }
    if (lstat(op->from, &info) != 0)
    {
        return file_copy_fail(op, "open");
    }
    return S_ISDIR(info.st_mode) ? file_copy_enter(op, &info) : file_copy_open_files(op, &info);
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
        errno = (int)-result;
        return file_copy_fail(op, "remove");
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
    errno = 0;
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
    struct stat info;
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
        if (lstat(path, &info) != 0)
        {
            snprintf(out, capacity, "%s", candidate);
            return 0;
        }
    }
    return -1;
}
