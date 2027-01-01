#pragma once

/*
 * The POSIX userland surface: system-call numbers, open flags, mode bits,
 * seek, fcntl, poll events, signals and socket options, plus everything the
 * SDK declares on top of them. The data contract shared with the kernel is
 * abi/savanxp_abi.h, which is included below.
 *
 * Nothing in kernel/ may include this file.
 */

#include "abi/savanxp_abi.h"

enum savanxp_syscall_number {
    SAVANXP_SYS_READ = 0,
    SAVANXP_SYS_WRITE = 1,
    SAVANXP_SYS_OPEN = 2,
    SAVANXP_SYS_CLOSE = 3,
    SAVANXP_SYS_READDIR = 4,
    SAVANXP_SYS_SPAWN = 5,
    SAVANXP_SYS_WAITPID = 6,
    SAVANXP_SYS_EXIT = 7,
    SAVANXP_SYS_UPTIME_MS = 9,
    SAVANXP_SYS_CLEAR = 10,
    SAVANXP_SYS_SLEEP_MS = 11,
    SAVANXP_SYS_PIPE = 12,
    SAVANXP_SYS_SPAWN_FD = 13,
    SAVANXP_SYS_DUP = 14,
    SAVANXP_SYS_DUP2 = 15,
    SAVANXP_SYS_PROC_INFO = 16,
    SAVANXP_SYS_SEEK = 17,
    SAVANXP_SYS_UNLINK = 18,
    SAVANXP_SYS_EXEC = 19,
    SAVANXP_SYS_MKDIR = 20,
    SAVANXP_SYS_RMDIR = 21,
    SAVANXP_SYS_TRUNCATE = 22,
    SAVANXP_SYS_RENAME = 23,
    SAVANXP_SYS_IOCTL = 24,
    SAVANXP_SYS_SOCKET = 25,
    SAVANXP_SYS_BIND = 26,
    SAVANXP_SYS_SENDTO = 27,
    SAVANXP_SYS_RECVFROM = 28,
    SAVANXP_SYS_CONNECT = 29,
    SAVANXP_SYS_GETPID = 30,
    SAVANXP_SYS_STAT = 31,
    SAVANXP_SYS_FSTAT = 32,
    SAVANXP_SYS_CHDIR = 33,
    SAVANXP_SYS_GETCWD = 34,
    SAVANXP_SYS_SYSTEM_INFO = 35,
    SAVANXP_SYS_SYNC = 36,
    SAVANXP_SYS_REALTIME = 37,
    SAVANXP_SYS_FCNTL = 38,
    SAVANXP_SYS_POLL = 39,
    SAVANXP_SYS_FORK = 40,
    SAVANXP_SYS_KILL = 41,
    SAVANXP_SYS_EVENT_CREATE = 42,
    SAVANXP_SYS_EVENT_SET = 43,
    SAVANXP_SYS_EVENT_RESET = 44,
    SAVANXP_SYS_WAIT_ONE = 45,
    SAVANXP_SYS_WAIT_MANY = 46,
    SAVANXP_SYS_TIMER_CREATE = 47,
    SAVANXP_SYS_TIMER_SET = 48,
    SAVANXP_SYS_TIMER_CANCEL = 49,
    SAVANXP_SYS_SECTION_CREATE = 50,
    SAVANXP_SYS_MAP_VIEW = 51,
    SAVANXP_SYS_UNMAP_VIEW = 52,
    SAVANXP_SYS_SEMAPHORE_CREATE = 53,
    SAVANXP_SYS_SEMAPHORE_RELEASE = 54,
    /* Reloj monotono en nanosegundos desde el boot, por TSC. A diferencia de
     * UPTIME_MS avanza con las interrupciones deshabilitadas y tiene
     * resolucion suficiente para medir un frame. */
    SAVANXP_SYS_MONOTONIC_NS = 55,
    /* Opciones de socket. El valor es un escalar y no un puntero porque las
     * unicas que el kernel entiende son los dos plazos, en milisegundos. */
    SAVANXP_SYS_SETSOCKOPT = 56,
    /* Paso de handles por pipe (estilo I_SENDFD): el extremo de escritura deja
     * una seccion, un evento, un semaforo o un timer en una cola chica del pipe,
     * y el de lectura lo recibe como un fd nuevo con el mismo acceso. No
     * viajan fds de archivos, pipes ni sockets. Recibir nunca bloquea: con la
     * cola vacia devuelve EAGAIN. Ver docs/desktop/OWNED_WINDOWS.md. */
    SAVANXP_SYS_PIPE_SEND_HANDLE = 57,
    SAVANXP_SYS_PIPE_RECEIVE_HANDLE = 58,
    /* Informe de consistencia del volumen SxFS: solo lectura, sin reparacion.
     * Ver struct savanxp_fscheck_report. */
    SAVANXP_SYS_FSCHECK = 59,
    SAVANXP_SYS_SECTION_OPEN = 60,
    SAVANXP_SYS_MAP_VIEW_AT = 61,
    SAVANXP_SYS_SECTION_OPEN_RANGE = 62,
    /* Set the CMOS real-time clock from a struct savanxp_realtime (UTC, same
     * layout as REALTIME; the valid flag is ignored on input). Years are
     * 2000..2099, the day must exist in its month. Returns 0, -EINVAL for a
     * bad date or address, -EIO if the chip never goes idle. */
    SAVANXP_SYS_SET_REALTIME = 63,
    /* Whom the caller acts as: a struct savanxp_identity
     * (docs/kernel/USERS_AND_PERMISSIONS.md, "The token"). */
    SAVANXP_SYS_GET_IDENTITY = 64,
    /* Lowers the caller's identity: (SAVANXP_IDENTITY_*, value). setuid with
     * euid 0 sets uid and euid; otherwise it may only set euid back to uid.
     * seteuid may set euid to uid; with euid 0, to anything, for good.
     * setgid with euid 0 sets gid; otherwise only to the gid it has. Nothing
     * raises: -EPERM. */
    SAVANXP_SYS_SET_IDENTITY = 65,
    /* MKDIR with the permission bits the directory gets (umask applied).
     * MKDIR alone gives 0755. */
    SAVANXP_SYS_MKDIR_MODE = 66,
    /* access(2): whether the caller's REAL uid may (path, SAVANXP_ACCESS_*
     * bits); 0, -EACCES or -ENOENT. */
    SAVANXP_SYS_ACCESS = 67,
    /* chmod(path, permissions): the owner or the system; -EPERM otherwise. */
    SAVANXP_SYS_CHMOD = 68,
    /* chown(path, uid, gid): the system only; 0xffffffff keeps that id. */
    SAVANXP_SYS_CHOWN = 69,
    /* fchmod(fd, permissions), same rule as CHMOD. */
    SAVANXP_SYS_FCHMOD = 70,
    /* STAT and FSTAT with ownership and mtime: struct savanxp_stat_ex. */
    SAVANXP_SYS_STAT_EX = 71,
    SAVANXP_SYS_FSTAT_EX = 72,
    /* fsync(fd): returns once everything written so far is on the medium,
     * which covers the file, its length and every name. -EBADF for a
     * descriptor that is not a file or a directory, -EIO if a write failed. */
    SAVANXP_SYS_FSYNC = 73,
    /* getrandom(buffer, length, flags): bytes from the kernel's cryptographic
     * generator, at most 4096 per call. -EAGAIN while it is not seeded,
     * whatever the flags: there is no weaker pool to fall back on. Flags:
     * GRND_NONBLOCK and GRND_RANDOM are accepted and change nothing. */
    SAVANXP_SYS_GETRANDOM = 74,
    /* RANDOM_STATUS(struct savanxp_random_status*): the generator's state. */
    SAVANXP_SYS_RANDOM_STATUS = 75,
    /* CLOCK_STATUS(struct savanxp_clock_status*): whether the date can be
     * believed, where it came from and why not (docs/kernel/TIME.md). */
    SAVANXP_SYS_CLOCK_STATUS = 76,
    /* STORAGE_SNAPSHOT(index, struct savanxp_storage_device*, size): the
     * index-th storage device, as SUN's SXN_SYS_STORAGE_SNAPSHOT. 1 when
     * written, 0 past the last, -EINVAL for a size below V1 or a bad pointer.
     * Any process may list them. */
    SAVANXP_SYS_STORAGE_SNAPSHOT = 77,
    /* DEVICE_SNAPSHOT(struct savanxp_device_info[], count, size): the hardware
     * inventory, as SUN's SXN_SYS_DEVICE_SNAPSHOT. Returns how many instances
     * there are (more than count when they did not fit), -EINVAL for a size
     * below V1 or a bad buffer. Any process may read it. */
    SAVANXP_SYS_DEVICE_SNAPSHOT = 78,
    /* PROTECT_VIEW(base, SAVANXP_SECTION_*): a new access for the whole view
     * at base, up to the one it was mapped with; as SUN's
     * SXN_SYS_PROTECT_VIEW. 0, -EINVAL, -EACCES. */
    SAVANXP_SYS_PROTECT_VIEW = 79,
    /* RENAME_NOREPLACE(old_path, new_path): fail with -EEXIST on a destination conflict. */
    SAVANXP_SYS_RENAME_NOREPLACE = 80,
    SAVANXP_SYS_TIMEZONE_GET = 81,
    SAVANXP_SYS_TIMEZONE_SET = 82,
    /* STAT_EX and FSTAT_EX with a 64-bit size: struct savanxp_stat64. The
     * older STAT and STAT_EX answer -EOVERFLOW for a file past 4 GiB - 1. */
    SAVANXP_SYS_STAT64 = 83,
    SAVANXP_SYS_FSTAT64 = 84,
    /* FUTIMES(fd, mtime): the modification time of an open file or
     * directory, seconds since 1970 UTC. Its owner or the system; as SUN's
     * SXN_SYS_SET_FILE_TIME. 0, -EBADF, -EPERM, -EROFS. */
    SAVANXP_SYS_FUTIMES = 85,
    /* Symbolic links (docs/kernel/FILESYSTEMS.md). READLINK(path, buffer,
     * capacity): the target, no terminator; its length, -EINVAL for a path
     * that is no link. SYMLINK(target, path): a link at path, owned by the
     * caller; -EEXIST, -EPERM on a format with none. LSTAT64(path, stat): as
     * STAT64, a link described as itself. */
    SAVANXP_SYS_READLINK = 86,
    SAVANXP_SYS_SYMLINK = 87,
    SAVANXP_SYS_LSTAT64 = 88,
    /* PREAD/PWRITE(fd, buffer, count, offset): read or write at offset,
     * leaving the descriptor's offset where it was; as SUN's
     * SXN_SYS_READ_FILE_AT and WRITE_FILE_AT. -ESPIPE on a pipe, socket or
     * device, -EINVAL for a negative offset. */
    SAVANXP_SYS_PREAD = 89,
    SAVANXP_SYS_PWRITE = 90,
    /* VFORK(): the child runs on the caller's address space, lent to it, and
     * the caller resumes with the child's pid once the child calls exec or
     * ends (docs/kernel/USER_ADDRESS_SPACE.md, "Lending the space").
     * -EAGAIN when the caller has other live threads; the runtime then
     * forks. Only callable from assembly that keeps nothing on the stack
     * across it: the child shares that stack (sx_vfork in posix.c). */
    SAVANXP_SYS_VFORK = 91,
    /* DIR_WATCH_OPEN(path, mask, flags): waitable directory-change handle
     * (SAVANXP_DIR_WATCH_*), manual-reset until DIR_WATCH_RESET(handle). */
    SAVANXP_SYS_DIR_WATCH_OPEN = 92,
    SAVANXP_SYS_DIR_WATCH_RESET = 93,
};
enum savanxp_identity_field {
    SAVANXP_IDENTITY_UID = 0,
    SAVANXP_IDENTITY_EUID = 1,
    SAVANXP_IDENTITY_GID = 2,
};
enum savanxp_access_bits {
    SAVANXP_ACCESS_EXECUTE = 1,
    SAVANXP_ACCESS_WRITE = 2,
    SAVANXP_ACCESS_READ = 4,
};
enum savanxp_mode_bits {
    SAVANXP_S_IFMT = 0170000u,
    SAVANXP_S_IFREG = 0100000u,
    SAVANXP_S_IFDIR = 0040000u,
    SAVANXP_S_IFLNK = 0120000u,
    SAVANXP_S_IFCHR = 0020000u,
    SAVANXP_S_IFIFO = 0010000u,
    SAVANXP_S_IFSOCK = 0140000u,
};
enum savanxp_seek_whence {
    SAVANXP_SEEK_SET = 0,
    SAVANXP_SEEK_CUR = 1,
    SAVANXP_SEEK_END = 2,
};
enum savanxp_fcntl_command {
    SAVANXP_F_GETFL = 1,
    SAVANXP_F_SETFL = 2,
    /* Record locks (docs/kernel/FILE_LOCKS.md): value = struct
     * savanxp_flock*. GETLK writes it back; SETLKW may block. */
    SAVANXP_F_GETLK = 5,
    SAVANXP_F_SETLK = 6,
    SAVANXP_F_SETLKW = 7,
};

/* l_type of struct savanxp_flock. */
enum savanxp_lock_type {
    SAVANXP_F_RDLCK = 0,
    SAVANXP_F_WRLCK = 1,
    SAVANXP_F_UNLCK = 2,
};

/* POSIX's struct flock, as the kernel reads it. l_whence is a
 * SAVANXP_SEEK_*: the range starts at l_start from there and runs l_len bytes,
 * to the end of the file and past it when l_len is 0, and backwards from
 * l_start when it is negative. */
struct savanxp_flock {
    int16_t l_type;
    int16_t l_whence;
    int32_t l_pid;
    int64_t l_start;
    int64_t l_len;
};
