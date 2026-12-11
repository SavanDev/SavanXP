#include "shell/file_copy_io.h"

#include "shell/shell_io.h"
#include <savanxp/libc.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <savanxp/file_revision.h>
#include <savanxp/volume.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The POSIX side of the copy engine's I/O (shell/file_copy_io.h): what Files
 * and cp link. file_copy_io_sun.c answers alike for the same files. */

static void file_copy_io_fill(const struct stat *raw, struct file_copy_io_info *out)
{
    out->type = S_ISDIR(raw->st_mode) ? SHELL_IO_DIRECTORY : S_ISREG(raw->st_mode) ? SHELL_IO_FILE : SHELL_IO_OTHER;
    out->mode = (uint32_t)(raw->st_mode & 07777);
    out->size = out->type == SHELL_IO_DIRECTORY ? 0 : (uint64_t)raw->st_size;
    out->mtime = (uint64_t)raw->st_mtime;
}

long file_copy_io_query(const char *path, struct file_copy_io_info *out)
{
    struct stat raw;

    if (lstat(path, &raw) != 0)
        return -errno;
    file_copy_io_fill(&raw, out);
    return 0;
}

long file_copy_io_query_handle(long handle, struct file_copy_io_info *out)
{
    struct stat raw;

    if (fstat((int)handle, &raw) != 0)
        return -errno;
    file_copy_io_fill(&raw, out);
    return 0;
}

long file_copy_io_id(const char *path, struct file_copy_io_id *out)
{
    struct stat raw;

    if (stat(path, &raw) != 0)
        return -errno;
    out->volume = (uint64_t)raw.st_dev;
    out->node = (uint64_t)raw.st_ino;
    return 0;
}

long file_copy_io_id_of(long handle, struct file_copy_io_id *out)
{
    struct stat raw;

    if (fstat((int)handle, &raw) != 0)
        return -errno;
    out->volume = (uint64_t)raw.st_dev;
    out->node = (uint64_t)raw.st_ino;
    return 0;
}

long file_copy_io_resolve(const char *path, char *out, size_t capacity)
{
    char *resolved = realpath(path, NULL);
    int written;

    if (resolved == NULL)
        return -errno;
    written = snprintf(out, capacity, "%s", resolved);
    free(resolved);
    return written >= 0 && (size_t)written < capacity ? 0 : -ENAMETOOLONG;
}

long file_copy_io_open_directory(const char *path, struct file_copy_io_directory **out)
{
    DIR *directory = opendir(path);

    if (directory == NULL)
        return -errno;
    *out = (struct file_copy_io_directory *)directory;
    return 0;
}

long file_copy_io_next_entry(struct file_copy_io_directory *directory, char *name, size_t capacity)
{
    struct dirent *entry;

    for (;;)
    {
        errno = 0;
        entry = readdir((DIR *)directory);
        if (entry == NULL)
            return errno ? -errno : 0;
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            break;
    }
    if (strlen(entry->d_name) >= capacity)
        return -ENAMETOOLONG;
    snprintf(name, capacity, "%s", entry->d_name);
    return 1;
}

void file_copy_io_close_directory(struct file_copy_io_directory *directory)
{
    if (directory != NULL)
        closedir((DIR *)directory);
}

static long file_copy_io_open(const char *path, int flags, mode_t mode)
{
    int fd = open(path, flags, mode);
    return fd < 0 ? -errno : fd;
}

long file_copy_io_open_read(const char *path)
{
    return file_copy_io_open(path, O_RDONLY, 0);
}

long file_copy_io_open_query(const char *path)
{
    return file_copy_io_open(path, O_RDONLY, 0);
}

long file_copy_io_create(const char *path, unsigned int mode)
{
    return file_copy_io_open(path, O_WRONLY | O_CREAT | O_EXCL, (mode_t)mode);
}

long file_copy_io_open_write(const char *path)
{
    return file_copy_io_open(path, O_WRONLY, 0);
}

long file_copy_io_truncate(long handle)
{
    return ftruncate((int)handle, 0) == 0 ? 0 : -errno;
}

long file_copy_io_read(long handle, void *buffer, size_t size)
{
    long count = read((int)handle, buffer, size);
    return count < 0 ? -errno : count;
}

long file_copy_io_rewind(long handle)
{
    return lseek((int)handle, 0, SEEK_SET) == 0 ? 0 : -errno;
}

long file_copy_io_write(long handle, const void *data, size_t size)
{
    long count = write((int)handle, data, size);
    return count < 0 ? -errno : count;
}

long file_copy_io_write_if_unchanged(long handle, const void *data, size_t size, uint64_t *revision)
{
    return savanxp_write_if_unchanged((int)handle, data, size, revision);
}

long file_copy_io_revision(long handle, uint64_t *out)
{
    long result = savanxp_file_revision((int)handle);

    if (result < 0)
        return result;
    *out = (uint64_t)result;
    return 0;
}

long file_copy_io_records_owners(long handle)
{
    long flags = savanxp_volume_flags((int)handle);

    if (flags < 0)
        return flags;
    return (flags & SAVANXP_VOLUME_RECORDS_OWNERS) != 0 ? 1 : 0;
}

long file_copy_io_set_time(long handle, uint64_t mtime)
{
    struct timespec times[2];

    times[0].tv_sec = (time_t)mtime;
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_sec = (time_t)mtime;
    times[1].tv_nsec = 0;
    return futimens((int)handle, times) == 0 ? 0 : -errno;
}

long file_copy_io_sync(long handle)
{
    return fsync((int)handle) == 0 ? 0 : -errno;
}

long file_copy_io_close(long handle)
{
    return close((int)handle) == 0 ? 0 : -errno;
}

long file_copy_io_make_directory(const char *path, unsigned int mode)
{
    return mkdir(path, (mode_t)mode) == 0 ? 0 : -errno;
}

long file_copy_io_rename(const char *old_path, const char *new_path, int replace)
{
    if (!replace)
        return savanxp_rename_noreplace(old_path, new_path);
    return rename(old_path, new_path) == 0 ? 0 : -errno;
}

long file_copy_io_delete_if_unchanged(const char *path, const char *witness, const uint64_t revisions[2])
{
    return savanxp_delete_if_unchanged(path, witness, revisions);
}
