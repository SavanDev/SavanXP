#pragma once

#include "sys/types.h"

#include <time.h>

/* Filled from struct savanxp_stat64: type, permissions, size (64 bits),
 * owner, group and the modification time (0 when the file system recorded
 * none). atime and ctime repeat mtime; nothing keeps them apart. */
struct stat {
    unsigned long st_dev;
    unsigned long st_ino;
    unsigned int st_mode;
    off_t st_size;
    unsigned int st_uid;
    unsigned int st_gid;
    unsigned long st_nlink;
    unsigned long st_blksize;
    unsigned long st_blocks;
    time_t st_atime;
    time_t st_mtime;
    time_t st_ctime;
};

#define S_IFMT 0170000u
#define S_IFREG 0100000u
#define S_IFDIR 0040000u
#define S_IFLNK 0120000u
#define S_IFCHR 0020000u
#define S_IFIFO 0010000u
#define S_IFSOCK 0140000u

#define S_ISREG(mode) (((mode) & S_IFMT) == S_IFREG)
#define S_ISDIR(mode) (((mode) & S_IFMT) == S_IFDIR)
#define S_ISLNK(mode) (((mode) & S_IFMT) == S_IFLNK)
#define S_ISCHR(mode) (((mode) & S_IFMT) == S_IFCHR)
#define S_ISFIFO(mode) (((mode) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(mode) (((mode) & S_IFMT) == S_IFSOCK)

/* mode, less the umask, is what the directory gets
 * (docs/kernel/USERS_AND_PERMISSIONS.md). */
int mkdir(const char* path, mode_t mode);
int chmod(const char* path, mode_t mode);
int fchmod(int fd, mode_t mode);

/* futimens and utimensat. Only the modification time is stored: the access
 * time (times[0]) is accepted and not kept. UTIME_NOW takes the clock's,
 * UTIME_OMIT leaves it. utimensat takes AT_FDCWD (or an absolute path) and
 * AT_SYMLINK_NOFOLLOW, which changes nothing: there are no symbolic links. */
#ifndef AT_FDCWD
#define AT_FDCWD (-100)
#endif
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x100
#endif
#define UTIME_NOW ((1l << 30) - 1l)
#define UTIME_OMIT ((1l << 30) - 2l)
int futimens(int fd, const struct timespec times[2]);
int utimensat(int dirfd, const char* path, const struct timespec times[2], int flags);
int stat(const char* path, struct stat* info);
int fstat(int fd, struct stat* info);
int lstat(const char* path, struct stat* info);
