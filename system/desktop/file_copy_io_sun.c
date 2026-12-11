#include "shell/file_copy_io.h"

#include "shell/shell_io.h"
#include "sxn/sxn.h"

#include <stdint.h>
#include <string.h>

/* The SUN side of the copy engine's I/O (shell/file_copy_io.h): what the
 * desktop links. It answers as file_copy_io_posix.c does for the same files,
 * so a paste on the desktop makes the copy a paste in Files makes. The
 * differences are SUN's: paths are absolute, and there is no umask, so a
 * copy gets exactly the bits the engine asks for. */

static uint32_t file_copy_io_type(uint32_t type)
{
    return type == SXN_FILE_TYPE_DIRECTORY ? SHELL_IO_DIRECTORY
           : type == SXN_FILE_TYPE_FILE    ? SHELL_IO_FILE
                                           : SHELL_IO_OTHER;
}

static void file_copy_io_fill(const struct sxn_file_info *raw, struct file_copy_io_info *out)
{
    out->type = file_copy_io_type(raw->type);
    out->mode = raw->mode & 07777u;
    out->size = out->type == SHELL_IO_DIRECTORY ? 0 : raw->size;
    out->mtime = raw->mtime;
}

long file_copy_io_query(const char *path, struct file_copy_io_info *out)
{
    struct sxn_file_info raw;
    long result = sxn_query_path(path, &raw);

    if (result < 0)
        return result;
    file_copy_io_fill(&raw, out);
    return 0;
}

long file_copy_io_query_handle(long handle, struct file_copy_io_info *out)
{
    struct sxn_file_info raw;
    long result = sxn_query_file(handle, &raw);

    if (result < 0)
        return result;
    file_copy_io_fill(&raw, out);
    return 0;
}

long file_copy_io_open_query(const char *path)
{
    struct sxn_file_info raw;
    long result = sxn_query_path(path, &raw);

    if (result < 0)
        return result;
    if (raw.type == SXN_FILE_TYPE_DIRECTORY)
        return sxn_open_directory(path);
    /* A device has no handle to ask: sxn_open_file refuses it (-EINVAL). */
    return sxn_open_file(path, 0);
}

long file_copy_io_id_of(long handle, struct file_copy_io_id *out)
{
    struct sxn_file_id raw;
    long result = sxn_query_file_id(handle, &raw);

    if (result < 0)
        return result;
    out->volume = 0;
    out->node = raw.node;
    return 0;
}

long file_copy_io_id(const char *path, struct file_copy_io_id *out)
{
    long handle = file_copy_io_open_query(path);
    long result;

    if (handle < 0)
        return handle;
    result = file_copy_io_id_of(handle, out);
    (void)sxn_close(handle);
    return result;
}

/* No symbolic links: resolving is only taking ".", ".." and doubled slashes
 * out of an absolute path, as the kernel normalizes one. */
long file_copy_io_resolve(const char *path, char *out, size_t capacity)
{
    size_t length = 1;
    const char *cursor = path;

    if (path == 0 || path[0] != '/' || capacity < 2)
        return -SAVANXP_EINVAL;
    out[0] = '/';
    out[1] = '\0';
    while (*cursor != '\0')
    {
        const char *start;
        size_t size;

        while (*cursor == '/')
            ++cursor;
        start = cursor;
        while (*cursor != '\0' && *cursor != '/')
            ++cursor;
        size = (size_t)(cursor - start);
        if (size == 0 || (size == 1 && start[0] == '.'))
            continue;
        if (size == 2 && start[0] == '.' && start[1] == '.')
        {
            while (length > 1 && out[length - 1] != '/')
                --length;
            if (length > 1)
                --length;
            out[length] = '\0';
            continue;
        }
        if (length + (length > 1 ? 1 : 0) + size >= capacity)
            return -SAVANXP_ENAMETOOLONG;
        if (length > 1)
            out[length++] = '/';
        memcpy(out + length, start, size);
        length += size;
        out[length] = '\0';
    }
    return 0;
}

/* The directory's handle, carried in the pointer: one more, so that handle 0
 * is not a null pointer. */
long file_copy_io_open_directory(const char *path, struct file_copy_io_directory **out)
{
    long handle = sxn_open_directory(path);

    if (handle < 0)
        return handle;
    *out = (struct file_copy_io_directory *)(uintptr_t)(handle + 1);
    return 0;
}

long file_copy_io_next_entry(struct file_copy_io_directory *directory, char *name, size_t capacity)
{
    struct sxn_directory_entry entry;
    long handle = (long)(uintptr_t)directory - 1;
    long result = sxn_read_directory(handle, &entry);
    size_t length;

    /* READ_DIRECTORY never lists "." or "..". */
    if (result <= 0)
        return result;
    entry.name[sizeof(entry.name) - 1] = '\0';
    length = strlen(entry.name);
    if (length >= capacity)
        return -SAVANXP_ENAMETOOLONG;
    memcpy(name, entry.name, length + 1);
    return 1;
}

void file_copy_io_close_directory(struct file_copy_io_directory *directory)
{
    if (directory != 0)
        (void)sxn_close((long)(uintptr_t)directory - 1);
}

long file_copy_io_open_read(const char *path)
{
    return sxn_open_file(path, SXN_FILE_READ);
}

long file_copy_io_records_owners(long handle)
{
    struct sxn_volume_info volume;
    long result = sxn_query_volume(handle, &volume);

    if (result < 0)
        return result;
    return (volume.flags & SXN_VOLUME_RECORDS_OWNERS) != 0 ? 1 : 0;
}

/* SUN makes a file 0600 (0700 runnable) and a directory 0700; the bits the
 * engine asks for are set after, where the volume keeps them. A volume that
 * keeps none (FAT) makes them up whatever is asked, as POSIX's open does. */
static long file_copy_io_set_mode(long handle, unsigned int mode)
{
    long records = file_copy_io_records_owners(handle);

    if (records <= 0)
        return records;
    return sxn_set_file_mode(handle, mode & 07777u);
}

long file_copy_io_create(const char *path, unsigned int mode)
{
    long handle = sxn_create_file(path, SXN_CREATE_NEW | ((mode & 0111u) != 0 ? SXN_CREATE_EXECUTABLE : 0u));
    long result;

    if (handle < 0)
        return handle;
    result = file_copy_io_set_mode(handle, mode);
    if (result < 0)
    {
        /* Not the file asked for: take back the empty one just made. */
        (void)sxn_close(handle);
        (void)sxn_delete_path(path);
        return result;
    }
    return handle;
}

long file_copy_io_open_write(const char *path)
{
    return sxn_open_file(path, SXN_FILE_WRITE);
}

long file_copy_io_truncate(long handle)
{
    return sxn_set_file_size(handle, 0);
}

long file_copy_io_read(long handle, void *buffer, size_t size)
{
    return sxn_read(handle, buffer, size);
}

long file_copy_io_rewind(long handle)
{
    long position = sxn_seek_file(handle, 0, SXN_SEEK_START);
    return position < 0 ? position : 0;
}

long file_copy_io_write(long handle, const void *data, size_t size)
{
    return sxn_write(handle, data, size);
}

long file_copy_io_write_if_unchanged(long handle, const void *data, size_t size, uint64_t *revision)
{
    return sxn_write_if_unchanged(handle, data, size, revision);
}

long file_copy_io_revision(long handle, uint64_t *out)
{
    long result = sxn_file_revision(handle);

    if (result < 0)
        return result;
    *out = (uint64_t)result;
    return 0;
}

long file_copy_io_set_time(long handle, uint64_t mtime)
{
    return sxn_set_file_time(handle, mtime);
}

long file_copy_io_sync(long handle)
{
    struct sxn_file_info raw;
    long result = sxn_query_file(handle, &raw);

    if (result < 0)
        return result;
    /* sxn_make_directory is durable when it returns. */
    if (raw.type == SXN_FILE_TYPE_DIRECTORY)
        return 0;
    return sxn_flush_file(handle);
}

long file_copy_io_close(long handle)
{
    return sxn_close(handle);
}

long file_copy_io_make_directory(const char *path, unsigned int mode)
{
    long result = sxn_make_directory(path);
    long handle;

    if (result < 0 || (mode & 07777u) == 0700u)
        return result;
    handle = sxn_open_directory(path);
    if (handle < 0)
        return handle;
    result = file_copy_io_set_mode(handle, mode);
    (void)sxn_close(handle);
    if (result < 0)
        (void)sxn_delete_directory(path);
    return result;
}

long file_copy_io_rename(const char *old_path, const char *new_path, int replace)
{
    return replace ? sxn_rename_path(old_path, new_path) : sxn_rename_noreplace(old_path, new_path);
}

long file_copy_io_delete_if_unchanged(const char *path, const char *witness, const uint64_t revisions[2])
{
    return sxn_delete_if_unchanged(path, witness, revisions);
}
