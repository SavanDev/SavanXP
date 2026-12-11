#pragma once

/*
 * What the copy engine (shell/file_copy.h) asks of the system
 * (docs/desktop/DESKTOP_ARCHITECTURE.md, "The shell's data and its I/O").
 *
 * The engine in system/shell/file_copy.c makes no system call. Every file it
 * reads, writes, lists, creates or removes goes through these functions, and
 * each subsystem links its own: the POSIX programs (Files, cp)
 * subsystems/posix/userland/file_copy_io_posix.c, the SUN desktop
 * system/desktop/file_copy_io_sun.c. They answer alike for the same files,
 * so a copy made from the desktop is the copy Files makes.
 *
 * A handle is a long, >= 0 while open. Errors are -errno.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The types are shell_io's (shell/shell_io.h): SHELL_IO_FILE, _DIRECTORY,
 * _OTHER. There are no symbolic links to follow or not. */
struct file_copy_io_info
{
    uint32_t type;
    uint32_t mode; /* permission bits (07777) */
    uint64_t size; /* bytes; 0 for a directory */
    uint64_t mtime; /* seconds since 1970 UTC; 0 when nothing recorded one */
};

/* Which file a path or handle is. Equal ids, the same file, while both are
 * open or both names stand. */
struct file_copy_io_id
{
    uint64_t volume;
    uint64_t node;
};

/* What is at `path`. 0, or -errno (-ENOENT when nothing is). */
long file_copy_io_query(const char *path, struct file_copy_io_info *out);
long file_copy_io_query_handle(long handle, struct file_copy_io_info *out);

/* Which file `path` or `handle` is. 0, or -errno. */
long file_copy_io_id(const char *path, struct file_copy_io_id *out);
long file_copy_io_id_of(long handle, struct file_copy_io_id *out);

/* `path` made absolute, without "." or ".." or doubled slashes, into `out`.
 * It must exist on POSIX (realpath); SUN takes absolute paths only. 0, or
 * -errno. */
long file_copy_io_resolve(const char *path, char *out, size_t capacity);

/* Lists a directory one name at a time, "." and ".." left out. */
struct file_copy_io_directory;
long file_copy_io_open_directory(const char *path, struct file_copy_io_directory **out);
/* 1 with a name in `name`, 0 past the last, -errno on a read error
 * (-ENAMETOOLONG for a name over `capacity`). */
long file_copy_io_next_entry(struct file_copy_io_directory *directory, char *name, size_t capacity);
void file_copy_io_close_directory(struct file_copy_io_directory *directory);

/* An existing regular file to read from its start. A handle, or -errno. */
long file_copy_io_open_read(const char *path);
/* An existing file or directory, only to ask about it (its revision, its
 * id, its volume) or sync it. A handle, or -errno. */
long file_copy_io_open_query(const char *path);
/* A new regular file with the permission bits `mode`, as open with
 * O_CREAT | O_EXCL does (-EEXIST when one is there). A handle, or -errno. */
long file_copy_io_create(const char *path, unsigned int mode);
/* An existing regular file to write in place from its start, not emptied.
 * A handle, or -errno. */
long file_copy_io_open_write(const char *path);
/* Empties a file open for writing. 0, or -errno. */
long file_copy_io_truncate(long handle);

/* What was read (0 at the end), or -errno. */
long file_copy_io_read(long handle, void *buffer, size_t size);
/* Back to the file's start. 0, or -errno. */
long file_copy_io_rewind(long handle);
/* What was written, or -errno. */
long file_copy_io_write(long handle, const void *data, size_t size);
/* A write only while the file's revision is `*revision`, which it updates
 * (-EBUSY when another write intervened). What was written, or -errno. */
long file_copy_io_write_if_unchanged(long handle, const void *data, size_t size, uint64_t *revision);
/* The current revision of an open file or directory. 0, or -errno. */
long file_copy_io_revision(long handle, uint64_t *out);
/* 1 when the volume holding the handle keeps each file's owner and bits, 0
 * when they are made up (FAT), -errno. */
long file_copy_io_records_owners(long handle);
/* Gives an open file the modification time `mtime` (seconds since 1970
 * UTC), as the copy's source had. 0, or -errno. */
long file_copy_io_set_time(long handle, uint64_t mtime);
/* The file's data on the disk. 0 for a directory (making one is already
 * durable). 0, or -errno. */
long file_copy_io_sync(long handle);
/* 0, or -errno when what was written may not have reached the disk. */
long file_copy_io_close(long handle);

/* A new directory with the bits `mode`. 0, or -errno (-EEXIST included). */
long file_copy_io_make_directory(const char *path, unsigned int mode);
/* Renames within a volume (-EXDEV across volumes). 0, or -errno. */
long file_copy_io_rename(const char *old_path, const char *new_path, int replace);
/* Removes `path` (a file, or an empty directory) only while its revision
 * and the optional `witness`'s still match `revisions` (-EBUSY otherwise).
 * Both paths absolute. 0, or -errno. */
long file_copy_io_delete_if_unchanged(const char *path, const char *witness, const uint64_t revisions[2]);

#ifdef __cplusplus
}
#endif
