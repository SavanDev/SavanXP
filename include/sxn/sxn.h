#pragma once

/* SavanXP native userland surface (sxn): thin typed wrappers over the SXN
 * syscall numbers in abi/savanxp_native_abi.h, beside POSIX.
 *
 * This is the userland half of the native path: the same shape as the
 * kernel sx:: surface, one static-inline call per syscall, header-only so
 * no tool or link change is needed to use it (savanxp/syscall.h only lends
 * the shared errno space and the POSIX numbers the negative checks use).
 * Returns follow the kernel convention: 0 or a positive result on success,
 * a negative -errno on failure -- the savanxp_* raw layer style, not the
 * POSIX -1/errno one. Handles, pipe and device I/O and the clock are what a
 * platform service needs to run without POSIX (docs/desktop/
 * DESKTOP_ARCHITECTURE.md, phase 3).
 */

#include <stdint.h>

#include "abi/savanxp_native_abi.h"
#include "savanxp/syscall.h"

#ifdef SAVANXP_HOST_SXN_MOCK
/* Host tests can supply mock syscall dispatch without inline int $0x80. */
long sxn_trap(unsigned long number, unsigned long a, unsigned long b, unsigned long c);
long sxn_trap4(
    unsigned long number, unsigned long a, unsigned long b, unsigned long c, unsigned long d);
#else
static inline long sxn_trap(unsigned long number, unsigned long a, unsigned long b, unsigned long c) {
    long result;

    __asm__ volatile("int $0x80"
                     : "=a"(result)
                     : "a"(number), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "cc", "memory");
    return result;
}

/* The fourth argument travels in r10, as in the POSIX syscalls. */
static inline long sxn_trap4(
    unsigned long number, unsigned long a, unsigned long b, unsigned long c, unsigned long d) {
    long result;
    register unsigned long r10 __asm__("r10") = d;

    __asm__ volatile("int $0x80"
                     : "=a"(result)
                     : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10)
                     : "rcx", "r11", "cc", "memory");
    return result;
}
#endif

static inline long sxn_info(struct sxn_native_info* out) {
    return sxn_trap(SXN_SYS_INFO, (unsigned long)out, 0, 0);
}

static inline long sxn_log(const char* message) {
    return sxn_trap(SXN_SYS_LOG, (unsigned long)message, 0, 0);
}

static inline void sxn_exit(int code) __attribute__((noreturn));
static inline void sxn_exit(int code) {
    sxn_trap(SXN_SYS_EXIT, (unsigned long)(long)code, 0, 0);
    __builtin_unreachable();
}

static inline long sxn_spawn(const char* path, char* const* argv, int argc) {
    return sxn_trap(SXN_SYS_SPAWN, (unsigned long)path, (unsigned long)argv, (unsigned long)(long)argc);
}

static inline long sxn_waitpid(long pid, int* status) {
    return sxn_trap(SXN_SYS_WAITPID, (unsigned long)pid, (unsigned long)status, 0);
}

static inline long sxn_event_create(unsigned flags) {
    return sxn_trap(SXN_SYS_EVENT_CREATE, (unsigned long)flags, 0, 0);
}

static inline long sxn_event_set(long handle) {
    return sxn_trap(SXN_SYS_EVENT_SET, (unsigned long)handle, 0, 0);
}

static inline long sxn_event_reset(long handle) {
    return sxn_trap(SXN_SYS_EVENT_RESET, (unsigned long)handle, 0, 0);
}

static inline long sxn_dir_watch_open(const char* path, uint32_t mask, uint32_t flags) {
    return sxn_trap(SXN_SYS_DIR_WATCH_OPEN, (unsigned long)path, (unsigned long)mask, (unsigned long)flags);
}

static inline long sxn_dir_watch_reset(long handle) {
    return sxn_trap(SXN_SYS_DIR_WATCH_RESET, (unsigned long)handle, 0, 0);
}

static inline long sxn_wait_one(long handle, long timeout_ms) {
    return sxn_trap(SXN_SYS_WAIT_ONE, (unsigned long)handle, (unsigned long)timeout_ms, 0);
}

static inline long sxn_section_create(uint64_t size_bytes, unsigned flags) {
    return sxn_trap(SXN_SYS_SECTION_CREATE, (unsigned long)size_bytes, (unsigned long)flags, 0);
}

/* A section over a range of an open file (SXN_SYS_SECTION_OPEN_RANGE); length 0
 * is the rest of the file. Read-only: shared by every process that opens the
 * same range. */
static inline long sxn_section_open_range(long file, uint64_t offset, uint64_t length, unsigned flags) {
    return sxn_trap4(SXN_SYS_SECTION_OPEN_RANGE, (unsigned long)file, (unsigned long)offset,
                     (unsigned long)length, (unsigned long)flags);
}

static inline long sxn_map_view(long handle, unsigned flags) {
    return sxn_trap(SXN_SYS_MAP_VIEW, (unsigned long)handle, (unsigned long)flags, 0);
}

/* The view at a chosen, page-aligned base (SXN_SYS_MAP_VIEW_AT). */
static inline long sxn_map_view_at(long handle, uint64_t base_address, unsigned flags) {
    return sxn_trap(SXN_SYS_MAP_VIEW_AT, (unsigned long)handle, (unsigned long)base_address,
                    (unsigned long)flags);
}

static inline long sxn_unmap_view(uint64_t base_address) {
    return sxn_trap(SXN_SYS_UNMAP_VIEW, (unsigned long)base_address, 0, 0);
}

/* A new access for the whole view at base_address (SXN_SYS_PROTECT_VIEW). */
static inline long sxn_protect_view(uint64_t base_address, unsigned flags) {
    return sxn_trap(SXN_SYS_PROTECT_VIEW, (unsigned long)base_address, (unsigned long)flags, 0);
}

static inline long sxn_gfx_info(struct sxn_gfx_info* out) {
    return sxn_trap(SXN_SYS_GFX_INFO, (unsigned long)out, 0, 0);
}

static inline long sxn_close(long handle) {
    return sxn_trap(SXN_SYS_CLOSE, (unsigned long)handle, 0, 0);
}

static inline long sxn_duplicate(long handle) {
    return sxn_trap(SXN_SYS_DUPLICATE, (unsigned long)handle, 0, 0);
}

static inline long sxn_read(long handle, void* buffer, unsigned long count) {
    return sxn_trap(SXN_SYS_READ, (unsigned long)handle, (unsigned long)buffer, count);
}

static inline long sxn_write(long handle, const void* buffer, unsigned long count) {
    return sxn_trap(SXN_SYS_WRITE, (unsigned long)handle, (unsigned long)buffer, count);
}

/* Existing regular files only, never emptied: SXN_FILE_READ, SXN_FILE_WRITE
 * or both, and SXN_FILE_APPEND with SXN_FILE_WRITE to write every time at
 * the end. No desired access means query, never read. */
static inline long sxn_open_file(const char* path, unsigned access) {
    return sxn_trap(SXN_SYS_OPEN_FILE, (unsigned long)path, access, 0);
}

/* Save a small complete file and sync its volume. Existing files retain
 * ownership and permissions; new files are private to the caller. */
static inline long sxn_write_file(const char* path, const void* bytes, unsigned long count) {
    return sxn_trap(SXN_SYS_WRITE_FILE, (unsigned long)path, (unsigned long)bytes, count);
}

/* What is at an absolute path (GetFileAttributesEx). 0 or -errno. */
static inline long sxn_query_path(const char* path, struct sxn_file_info* out) {
    return sxn_trap(SXN_SYS_QUERY_PATH, (unsigned long)path, (unsigned long)out, sizeof(*out));
}

/* List a directory: open it, then read one entry per call until 0. */
static inline long sxn_open_directory(const char* path) {
    return sxn_trap(SXN_SYS_OPEN_DIRECTORY, (unsigned long)path, 0, 0);
}

static inline long sxn_read_directory(long handle, struct sxn_directory_entry* out) {
    return sxn_trap(SXN_SYS_READ_DIRECTORY, (unsigned long)handle, (unsigned long)out, sizeof(*out));
}

/* Open a file for writing from its start (SXN_CREATE_NEW or
 * SXN_CREATE_ALWAYS); write it with sxn_write, make it durable with
 * sxn_flush_file, close it with sxn_close. */
static inline long sxn_create_file(const char* path, unsigned disposition) {
    return sxn_trap(SXN_SYS_CREATE_FILE, (unsigned long)path, disposition, 0);
}

static inline long sxn_flush_file(long handle) {
    return sxn_trap(SXN_SYS_FLUSH_FILE, (unsigned long)handle, 0, 0);
}

/* Moves a file handle's position (SXN_SEEK_START, _CURRENT or _END); the
 * new position, or -errno. */
static inline long sxn_seek_file(long handle, int64_t offset, unsigned origin) {
    return sxn_trap(SXN_SYS_SEEK_FILE, (unsigned long)handle, (unsigned long)offset, origin);
}

/* Reads or writes `count` bytes at `position` from the start of an open
 * file, leaving its handle's position where it is (SXN_SYS_READ_FILE_AT,
 * SXN_SYS_WRITE_FILE_AT). The bytes moved, 0 at the end, or -errno: -ESPIPE
 * for a pipe, socket or device. */
static inline long sxn_read_at(long handle, void* buffer, unsigned long count, uint64_t position) {
    return sxn_trap4(SXN_SYS_READ_FILE_AT, (unsigned long)handle, (unsigned long)buffer, count,
                     (unsigned long)position);
}

static inline long sxn_write_at(long handle, const void* buffer, unsigned long count, uint64_t position) {
    return sxn_trap4(SXN_SYS_WRITE_FILE_AT, (unsigned long)handle, (unsigned long)buffer, count,
                     (unsigned long)position);
}

/* A live file or directory revision, or a negative error. */
static inline long sxn_file_revision(long handle) {
    return sxn_trap(SXN_SYS_FILE_REVISION, (unsigned long)handle, 0, 0);
}

static inline long sxn_delete_if_unchanged(const char* path, const char* witness, const uint64_t revisions[2]) {
    return sxn_trap(SXN_SYS_DELETE_IF_UNCHANGED, (unsigned long)path, (unsigned long)witness,
                    (unsigned long)revisions);
}

static inline long sxn_write_if_unchanged(long handle, const void* data, unsigned long size, uint64_t* revision) {
    return sxn_trap4(SXN_SYS_WRITE_IF_UNCHANGED, (unsigned long)handle, (unsigned long)data,
                     size, (unsigned long)revision);
}

/* Cuts or grows (with zeros) a file open for writing to `size` bytes. */
static inline long sxn_set_file_size(long handle, uint64_t size) {
    return sxn_trap(SXN_SYS_SET_FILE_SIZE, (unsigned long)handle, (unsigned long)size, 0);
}

/* What sxn_query_path says, for an open file. 0 or -errno. */
static inline long sxn_query_file(long handle, struct sxn_file_info* out) {
    return sxn_trap(SXN_SYS_QUERY_FILE, (unsigned long)handle, (unsigned long)out, sizeof(*out));
}

/* What the volume holding an open file keeps: SXN_VOLUME_RECORDS_OWNERS when
 * the file's owner and permission bits are its own rather than made up (FAT). */
static inline long sxn_query_volume(long handle, struct sxn_volume_info* out) {
    return sxn_trap(SXN_SYS_QUERY_VOLUME, (unsigned long)handle, (unsigned long)out, sizeof(*out));
}

/* fchmod: the permission bits of an open file or directory. Only its owner
 * may; -EINVAL on a volume that records no owners. Durable with the volume's
 * next sync (a flush, a rename). */
static inline long sxn_set_file_mode(long handle, unsigned mode) {
    return sxn_trap(SXN_SYS_SET_FILE_MODE, (unsigned long)handle, mode, 0);
}

/* SetFileTime: the last-write time of an open file or directory, seconds
 * since 1970 UTC. Only its owner or the system; -EROFS on a volume that
 * keeps none it can change. 0 or -errno. */
/* Symbolic links. sxn_read_link: the target of the link at an absolute
 * path, no terminator; its length or -errno. sxn_make_link: a new link at
 * `path` to `target`, kept as given. sxn_query_link: sxn_query_path without
 * following a link (SXN_FILE_TYPE_LINK). */
static inline long sxn_read_link(const char* path, char* buffer, unsigned long capacity) {
    return sxn_trap(SXN_SYS_READ_LINK, (unsigned long)path, (unsigned long)buffer, capacity);
}
static inline long sxn_make_link(const char* target, const char* path) {
    return sxn_trap(SXN_SYS_MAKE_LINK, (unsigned long)target, (unsigned long)path, 0);
}
static inline long sxn_query_link(const char* path, struct sxn_file_info* out) {
    return sxn_trap(SXN_SYS_QUERY_LINK, (unsigned long)path, (unsigned long)out, sizeof(*out));
}

static inline long sxn_set_file_time(long handle, uint64_t mtime) {
    return sxn_trap(SXN_SYS_SET_FILE_TIME, (unsigned long)handle, (unsigned long)mtime, 0);
}

/* Which node an open file or directory is: equal nodes, same file. */
static inline long sxn_query_file_id(long handle, struct sxn_file_id* out) {
    return sxn_trap(SXN_SYS_QUERY_FILE_ID, (unsigned long)handle, (unsigned long)out, sizeof(*out));
}

/* LockFileEx and UnlockFileEx: a byte range of the open file, shared or
 * SXN_LOCK_EXCLUSIVE, waiting unless SXN_LOCK_FAIL_IMMEDIATELY. Unlock names
 * exactly the range that was locked. */
static inline long sxn_lock_file(long handle, uint64_t offset, uint64_t length, unsigned flags) {
    return sxn_trap4(SXN_SYS_LOCK_FILE, (unsigned long)handle, offset, length, flags);
}

static inline long sxn_unlock_file(long handle, uint64_t offset, uint64_t length) {
    return sxn_trap(SXN_SYS_UNLOCK_FILE, (unsigned long)handle, offset, length);
}

/* Who this process is: the person (uid) and whom it acts as (euid). */
static inline long sxn_query_identity(struct sxn_identity* out) {
    return sxn_trap(SXN_SYS_QUERY_IDENTITY, (unsigned long)out, 0, 0);
}

/* Cryptographically secure random bytes (docs/kernel/RANDOM.md): the length
 * (at most SXN_RANDOM_MAX), -EAGAIN while the kernel generator is not seeded,
 * -EINVAL. BCryptGenRandom. */
static inline long sxn_random_bytes(void* buffer, unsigned long length) {
    return sxn_trap(SXN_SYS_RANDOM_BYTES, (unsigned long)buffer, length, 0);
}

/* Whether the generator is seeded, and from what. 0 or -EINVAL. */
static inline long sxn_random_status(struct sxn_random_status* out) {
    return sxn_trap(SXN_SYS_RANDOM_STATUS, (unsigned long)out, 0, 0);
}

/* Whether the date can be believed -- what certificate dates are checked
 * against -- where it came from, and why not. 0 or -EINVAL. */
static inline long sxn_clock_status(struct sxn_clock_status* out) {
    return sxn_trap(SXN_SYS_CLOCK_STATUS, (unsigned long)out, 0, 0);
}

/* Read or update the system POSIX TZ string and hardware RTC mode. */
static inline long sxn_timezone_get(struct sxn_timezone* out) {
    return sxn_trap(SXN_SYS_TIMEZONE_GET, (unsigned long)out, 0, 0);
}

static inline long sxn_timezone_set(const struct sxn_timezone* value) {
    return sxn_trap(SXN_SYS_TIMEZONE_SET, (unsigned long)value, 0, 0);
}

/* Set the date to `utc_seconds` since 1970 (SXN_SYS_SET_SYSTEM_TIME). */
static inline long sxn_set_system_time(uint64_t utc_seconds) {
    return sxn_trap(SXN_SYS_SET_SYSTEM_TIME, (unsigned long)utc_seconds, 0, 0);
}

/* A new directory, 0700, durable when it returns. */
static inline long sxn_make_directory(const char* path) {
    return sxn_trap(SXN_SYS_MAKE_DIRECTORY, (unsigned long)path, 0, 0);
}

/* Rename within a volume, replacing a file at `new_path`; durable when it
 * returns. Save to a temporary name, then rename it over the old file. */
static inline long sxn_rename_path(const char* old_path, const char* new_path) {
    return sxn_trap(SXN_SYS_RENAME_PATH, (unsigned long)old_path, (unsigned long)new_path, 0);
}

/* Rename within a volume with an atomic check that the destination is free. */
static inline long sxn_rename_noreplace(const char* old_path, const char* new_path) {
    return sxn_trap(SXN_SYS_RENAME_NOREPLACE, (unsigned long)old_path, (unsigned long)new_path, 0);
}

/* Delete a file (not a directory); durable when it returns. 0 or -errno. */
static inline long sxn_delete_path(const char* path) {
    return sxn_trap(SXN_SYS_DELETE_PATH, (unsigned long)path, 0, 0);
}

/* Delete an empty directory; durable when it returns. 0 or -errno. */
static inline long sxn_delete_directory(const char* path) {
    return sxn_trap(SXN_SYS_DELETE_DIRECTORY, (unsigned long)path, 0, 0);
}

/* Gives `path` to `uid`:`gid` (SXN_KEEP_ID keeps one). Durable with the
 * volume's next sync, as chown is: a rename or a flush after it. Only the
 * system may: -EPERM otherwise. */
static inline long sxn_set_owner(const char* path, uint32_t uid, uint32_t gid) {
    return sxn_trap(SXN_SYS_SET_OWNER, (unsigned long)path, (unsigned long)uid, (unsigned long)gid);
}

static inline long sxn_open_device(const char* name, unsigned access) {
    return sxn_trap(SXN_SYS_OPEN_DEVICE, (unsigned long)name, (unsigned long)access, 0);
}

static inline long sxn_device_control(long handle, unsigned long code, unsigned long argument) {
    return sxn_trap(SXN_SYS_DEVICE_CONTROL, (unsigned long)handle, code, argument);
}

static inline uint64_t sxn_clock_ns(void) {
    return (uint64_t)sxn_trap(SXN_SYS_CLOCK, 0, 0, 0);
}

/* Seconds since 1970-01-01 UTC, or 0 when the machine has no date
 * (SXN_SYS_SYSTEM_TIME). */
static inline uint64_t sxn_system_time(void) {
    return (uint64_t)sxn_trap(SXN_SYS_SYSTEM_TIME, 0, 0, 0);
}

/* The same date in nanoseconds since 1970-01-01 UTC, or 0 when the machine
 * has none (SXN_SYS_SYSTEM_TIME_NS). sxn_system_time() is this divided by
 * 10^9. */
static inline uint64_t sxn_system_time_ns(void) {
    return (uint64_t)sxn_trap(SXN_SYS_SYSTEM_TIME_NS, 0, 0, 0);
}

static inline long sxn_port_create(const char* name) {
    return sxn_trap(SXN_SYS_PORT_CREATE, (unsigned long)name, 0, 0);
}

/* handles[0]: write requests to the service; handles[1]: read its replies. */
static inline long sxn_port_connect(const char* name, int32_t handles[2]) {
    return sxn_trap(SXN_SYS_PORT_CONNECT, (unsigned long)name, (unsigned long)handles, 0);
}

static inline long sxn_port_accept(long port, struct sxn_port_connection* out) {
    return sxn_trap(SXN_SYS_PORT_ACCEPT, (unsigned long)port, (unsigned long)out, 0);
}

/* sxn_port_connect, and who created the port into *creator. */
static inline long sxn_port_connect_ex(const char* name, int32_t handles[2], struct sxn_identity* creator) {
    return sxn_trap(SXN_SYS_PORT_CONNECT_EX, (unsigned long)name, (unsigned long)handles, (unsigned long)creator);
}

/* sxn_port_accept, and who the client was when it connected. */
static inline long sxn_port_accept_ex(long port, struct sxn_port_connection_ex* out) {
    return sxn_trap(SXN_SYS_PORT_ACCEPT_EX, (unsigned long)port, (unsigned long)out, 0);
}

static inline long sxn_pipe_send_handle(long pipe_write, long handle) {
    return sxn_trap(SXN_SYS_PIPE_SEND_HANDLE, (unsigned long)pipe_write, (unsigned long)handle, 0);
}

static inline long sxn_pipe_receive_handle(long pipe_read) {
    return sxn_trap(SXN_SYS_PIPE_RECEIVE_HANDLE, (unsigned long)pipe_read, 0, 0);
}

/* Waits for any of `count` handles; returns the index of the one signaled. */
static inline long sxn_wait_many(const int32_t* handles, unsigned long count, long timeout_ms) {
    return sxn_trap(SXN_SYS_WAIT_MANY, (unsigned long)handles, count, (unsigned long)timeout_ms);
}

/* What the kernel knows about `pid`: parent, state, name. */
static inline long sxn_process_query(long pid, struct sxn_process_query* out) {
    return sxn_trap(SXN_SYS_PROCESS_QUERY, (unsigned long)pid, (unsigned long)out, 0);
}

/* Spawn whose child gets only stdio, not the caller's other handles. */
static inline long sxn_spawn_stdio(const char* path, char* const* argv, int argc) {
    return sxn_trap(SXN_SYS_SPAWN_STDIO, (unsigned long)path, (unsigned long)argv, (unsigned long)(long)argc);
}

/* Reads and writes on the stream stop blocking (1) or block again (0). */
static inline long sxn_set_nonblocking(long handle, int on) {
    return sxn_trap(SXN_SYS_SET_NONBLOCKING, (unsigned long)handle, (unsigned long)(on != 0), 0);
}

/* Ends a process: a descendant, one of the caller's own uid, or any when
 * the caller acts as the system (-EPERM otherwise; -EACCES for idle and
 * init). Its parent's waitpid reports `status`. */
static inline long sxn_terminate(long pid, int status) {
    return sxn_trap(SXN_SYS_TERMINATE, (unsigned long)pid, (unsigned long)(long)status, 0);
}

/* The index-th process of the table, counters included. 1 when filled, 0
 * past the last one. Walk from 0 until it returns 0. */
static inline long sxn_process_snapshot(unsigned long index, struct savanxp_process_info* out) {
    return sxn_trap(SXN_SYS_PROCESS_SNAPSHOT, index, (unsigned long)out, sizeof(*out));
}

/* The system log's complete lines, oldest first: up to `capacity` records
 * from the first one at or after `sequence` that this process may read
 * (the kernel's, the system's, and its own user's programs'). Returns how
 * many were written, 0 when there is nothing newer. Pass the last sequence
 * seen plus one to follow it. docs/kernel/SYSTEM_LOG.md. */
static inline long sxn_log_read(uint64_t sequence, struct sxn_log_record* out, unsigned long capacity) {
    return sxn_trap4(SXN_SYS_LOG_READ, (unsigned long)sequence, (unsigned long)out, capacity, sizeof(*out));
}

/* The machine and its live counters (free memory, cpu_ticks_total, cores). */
static inline long sxn_system_info(struct savanxp_system_info* out) {
    return sxn_trap(SXN_SYS_SYSTEM_INFO, (unsigned long)out, sizeof(*out), 0);
}

/* The index-th storage device: disks, partitions, the LiveCD volume, what is
 * on each and where it is mounted. 1 when filled, 0 past the last one. */
static inline long sxn_storage_snapshot(unsigned long index, struct sxn_storage_device* out) {
    return sxn_trap(SXN_SYS_STORAGE_SNAPSHOT, index, (unsigned long)out, sizeof(*out));
}

/* The hardware inventory, parents before children, in one consistent view
 * (docs/kernel/DEVICE_INVENTORY.md): how many instances there are, of which
 * at most `capacity` were written. More than `capacity` means it did not fit:
 * call again with room. 0 for capacity only counts. */
static inline long sxn_device_snapshot(struct sxn_device_info* out, unsigned long capacity) {
    return sxn_trap(SXN_SYS_DEVICE_SNAPSHOT, (unsigned long)out, capacity, sizeof(*out));
}

/* Isolated Userland Driver (IUD) device surface (F2 of DRIVER_FRAMEWORK_ROADMAP.md). */
static inline long sxn_device_claim(const struct sxn_device_claim_request* req,
                                    struct sxn_device_claim_info* out_info) {
    return sxn_trap(SXN_SYS_DEVICE_CLAIM, (unsigned long)req, (unsigned long)out_info, 0);
}

static inline long sxn_device_config(int handle, uint32_t op, uint32_t offset, unsigned long arg) {
    return sxn_trap4(SXN_SYS_DEVICE_CONFIG, (unsigned long)handle, op, offset, arg);
}

static inline long sxn_device_bar_map(int handle, uint32_t bar_index, struct sxn_device_bar_info* out) {
    return sxn_trap(SXN_SYS_DEVICE_BAR_MAP, (unsigned long)handle, bar_index, (unsigned long)out);
}

static inline long sxn_device_port_io(int handle, struct sxn_device_port_io* io) {
    return sxn_trap(SXN_SYS_DEVICE_PORT_IO, (unsigned long)handle, (unsigned long)io, 0);
}

static inline long sxn_device_irq_create(int handle, uint32_t flags) {
    return sxn_trap(SXN_SYS_DEVICE_IRQ_CREATE, (unsigned long)handle, flags, 0);
}

static inline long sxn_device_irq_rearm(int handle) {
    return sxn_trap(SXN_SYS_DEVICE_IRQ_REARM, (unsigned long)handle, 0, 0);
}

static inline long sxn_device_dma_alloc(int handle, struct sxn_device_dma_alloc* req) {
    return sxn_trap(SXN_SYS_DEVICE_DMA_ALLOC, (unsigned long)handle, (unsigned long)req, 0);
}

static inline long sxn_device_dma_free(int handle, uint32_t slot_id) {
    return sxn_trap(SXN_SYS_DEVICE_DMA_FREE, (unsigned long)handle, slot_id, 0);
}

static inline long sxn_device_nic_attach(int handle, struct sxn_device_nic_attach* out) {
    return sxn_trap(SXN_SYS_DEVICE_NIC_ATTACH, (unsigned long)handle, (unsigned long)out, 0);
}

static inline long sxn_device_nic_notify(int handle, uint32_t flags) {
    return sxn_trap(SXN_SYS_DEVICE_NIC_NOTIFY, (unsigned long)handle, flags, 0);
}

static inline long sxn_device_policy(uint32_t op, uint32_t value) {
    return sxn_trap(SXN_SYS_DEVICE_POLICY, op, value, 0);
}

static inline long sxn_device_usb_op(int handle, struct sxn_device_usb_op* op) {
    return sxn_trap(SXN_SYS_DEVICE_USB_OP, (unsigned long)handle, (unsigned long)op, 0);
}

static inline long sxn_device_events(uint64_t since_generation, struct sxn_device_event* out,
                                     uint32_t capacity, struct sxn_device_events_status* status) {
    return sxn_trap4(SXN_SYS_DEVICE_EVENTS, since_generation, (unsigned long)out, capacity, (unsigned long)status);
}

static inline long sxn_device_manage(uint32_t instance_id, uint32_t op, uint32_t flags) {
    return sxn_trap(SXN_SYS_DEVICE_MANAGE, instance_id, op, flags);
}

/* Raw sectors of a storage device, by its snapshot id; at most
 * SXN_STORAGE_MAX_TRANSFER per call. The system only. A write overlapping a
 * mounted volume is -EBUSY. */
static inline long sxn_storage_read(uint32_t id, uint64_t lba, uint32_t count, void* buffer) {
    return sxn_trap4(SXN_SYS_STORAGE_READ, id, (unsigned long)lba, count, (unsigned long)buffer);
}

static inline long sxn_storage_write(uint32_t id, uint64_t lba, uint32_t count, const void* buffer) {
    return sxn_trap4(SXN_SYS_STORAGE_WRITE, id, (unsigned long)lba, count, (unsigned long)buffer);
}

/* Reads a disk's partition table again. The system only; -EBUSY while the
 * disk or one of its partitions is mounted. */
static inline long sxn_storage_rescan(uint32_t disk_id) {
    return sxn_trap(SXN_SYS_STORAGE_RESCAN, disk_id, 0, 0);
}

/* Mounts a storage device at /mnt/<name>, and releases it. The system only.
 * Unmount is -EBUSY while a file of the volume is open. */
static inline long sxn_storage_mount(uint32_t id, const char* path) {
    return sxn_trap(SXN_SYS_STORAGE_MOUNT, id, (unsigned long)path, 0);
}

/* The same with SXN_STORAGE_MOUNT_* flags: READ_ONLY looks at a volume
 * without writing a byte to it. */
static inline long sxn_storage_mount_flags(uint32_t id, const char* path, uint32_t flags) {
    return sxn_trap(SXN_SYS_STORAGE_MOUNT, id, (unsigned long)path, flags);
}

static inline long sxn_storage_unmount(const char* path) {
    return sxn_trap(SXN_SYS_STORAGE_UNMOUNT, (unsigned long)path, 0, 0);
}

/* CreatePipe: handles[0] is the read end, handles[1] the write end. */
static inline long sxn_pipe_create(int32_t handles[2]) {
    return sxn_trap(SXN_SYS_PIPE_CREATE, (unsigned long)handles, 0, 0);
}

/* CreateProcess with chosen handles: the child gets request->std_handles as
 * 0, 1, 2 and request->handles as 3, 4, ... and nothing else. Returns the
 * pid. Start from sxn_spawn_request_init so unused fields are right. */
static inline long sxn_spawn_ex(const struct sxn_spawn_request* request) {
    return sxn_trap(SXN_SYS_SPAWN_EX, (unsigned long)request, 0, 0);
}

/* sxn_spawn_ex with the child running as `identity`; sets
 * SXN_SPAWN_FLAG_IDENTITY itself. Only the system may (-EPERM). */
static inline long sxn_spawn_ex_as(struct sxn_spawn_request* request, const struct sxn_identity* identity) {
    request->flags |= SXN_SPAWN_FLAG_IDENTITY;
    return sxn_trap(SXN_SYS_SPAWN_EX, (unsigned long)request, (unsigned long)identity, 0);
}

/* sxn_spawn_ex with the child starting in `directory`, an absolute path
 * (CreateProcess's lpCurrentDirectory); sets SXN_SPAWN_FLAG_DIRECTORY itself.
 * Only a child whose subsystem keeps a current directory (POSIX) sees it. */
static inline long sxn_spawn_ex_in(struct sxn_spawn_request* request, const char* directory) {
    request->flags |= SXN_SPAWN_FLAG_DIRECTORY;
    return sxn_trap4(SXN_SYS_SPAWN_EX, (unsigned long)request, 0, 0, (unsigned long)directory);
}

/* A request for `path` with `argc` arguments, the caller's own stdio and no
 * extra handles. */
/* Set by a process's first thread, created here or by pthread_create, and
 * never cleared: the runtime's locks (malloc, stdio) cost nothing until
 * then (subsystems/posix/sdk/v1/runtime/pthread.c). */
extern volatile int sx_threads_started;

/* CreateThread: a thread of this process starts at `entry` with `argument`,
 * on a stack the caller allocated (its top, the highest address). `entry`
 * must end with sxn_thread_exit, never return. Returns a handle that
 * sxn_wait_one/sxn_wait_many see signaled when the thread ends; *tid (if not
 * null) gets its id. Threads of one process run on several cores at once,
 * so the runtime's locks are turned on before the first one starts. */
static inline long sxn_thread_create(void (*entry)(void*), void* argument, void* stack_top, uint32_t* tid) {
    __atomic_store_n(&sx_threads_started, 1, __ATOMIC_SEQ_CST);
    return sxn_trap4(SXN_SYS_THREAD_CREATE, (unsigned long)entry, (unsigned long)argument,
                     (unsigned long)stack_top, (unsigned long)tid);
}

/* ExitThread. The last thread of the process ends the process with `code`. */
static inline void sxn_thread_exit(int code) __attribute__((noreturn));
static inline void sxn_thread_exit(int code) {
    sxn_trap(SXN_SYS_THREAD_EXIT, (unsigned long)(long)code, 0, 0);
    __builtin_unreachable();
}

/* GetCurrentThreadId: the pid for the main thread, the id sxn_thread_create
 * reported for the others. */
static inline uint32_t sxn_thread_current_id(void) {
    return (uint32_t)sxn_trap(SXN_SYS_THREAD_ID, 0, 0, 0);
}

/* GetExitCodeThread: 0 with *code set, -EAGAIN while the thread runs. */
static inline long sxn_thread_exit_code(long handle, int32_t* code) {
    return sxn_trap(SXN_SYS_THREAD_EXIT_CODE, (unsigned long)handle, (unsigned long)code, 0);
}

/* The calling thread's %fs (SXN_THREAD_BASE_FS) or %gs (SXN_THREAD_BASE_GS)
 * base: thread-local storage. A new thread starts with both at 0 and sets its
 * own. 0, or -EINVAL. */
static inline long sxn_set_thread_base(unsigned which, void* address) {
    return sxn_trap(SXN_SYS_SET_THREAD_BASE, (unsigned long)which, (unsigned long)address, 0);
}

/* WaitOnAddress: parks the calling thread while the `size`-byte word at
 * `address` (1, 2, 4 or 8, aligned) holds `expected`, until a
 * sxn_wake_address names it. 0 when woken (re-read the word: it may not have
 * changed), -EAGAIN when it already differs, -ETIMEDOUT after `timeout_ms`
 * (negative = no timeout), -EINVAL. */
static inline long sxn_wait_address(
    const volatile void* address, uint64_t expected, unsigned long size, long timeout_ms) {
    return sxn_trap4(SXN_SYS_WAIT_ADDRESS, (unsigned long)address, (unsigned long)expected, size,
                     (unsigned long)timeout_ms);
}

/* WakeByAddressSingle/All: releases up to `count` threads of this process
 * parked on `address` (SXN_WAKE_ALL for all), oldest first. How many. */
static inline long sxn_wake_address(const volatile void* address, unsigned count) {
    return sxn_trap(SXN_SYS_WAKE_ADDRESS, (unsigned long)address, (unsigned long)count, 0);
}

static inline void sxn_spawn_request_init(
    struct sxn_spawn_request* request, const char* path, char* const* argv, int argc) {
    request->path = (uint64_t)(unsigned long)path;
    request->argv = (uint64_t)(unsigned long)argv;
    request->argc = argc;
    request->std_handles[0] = -1;
    request->std_handles[1] = -1;
    request->std_handles[2] = -1;
    request->handles[0] = -1;
    request->handles[1] = -1;
    request->handles[2] = -1;
    request->handles[3] = -1;
    request->handle_count = 0;
    request->flags = 0;
}

/* sxn_spawn_ex for a program of another subsystem's ABI (a Linux program:
 * docs/userland/LINUX.md); sets SXN_SPAWN_FLAG_SUBSYSTEM itself. */
static inline long sxn_spawn_ex_subsystem(struct sxn_spawn_request* request,
                                          const struct sxn_spawn_subsystem* subsystem) {
    request->flags |= SXN_SPAWN_FLAG_SUBSYSTEM;
    return sxn_trap(SXN_SYS_SPAWN_EX, (unsigned long)request, 0, (unsigned long)subsystem);
}

/* Native sockets share close/duplicate/read/write with other SUN streams. */
static inline long sxn_socket_create(unsigned type) {
    return sxn_trap(SXN_SYS_SOCKET_CREATE, type, 0, 0);
}
static inline long sxn_socket_bind(long handle, const struct sxn_ipv4_endpoint* endpoint) {
    return sxn_trap(SXN_SYS_SOCKET_BIND, handle, (unsigned long)endpoint, 0);
}
static inline long sxn_socket_connect(long handle, const struct sxn_ipv4_endpoint* endpoint) {
    return sxn_trap(SXN_SYS_SOCKET_CONNECT, handle, (unsigned long)endpoint, 0);
}
static inline long sxn_socket_status(long handle) {
    return sxn_trap(SXN_SYS_SOCKET_STATUS, handle, 0, 0);
}
static inline long sxn_socket_sendto(long handle, const void* bytes, unsigned long size,
                                   const struct sxn_ipv4_endpoint* endpoint) {
    struct sxn_datagram request = {(uint64_t)(unsigned long)bytes, size, (uint64_t)(unsigned long)endpoint};
    return sxn_trap(SXN_SYS_SOCKET_SENDTO, handle, (unsigned long)&request, 0);
}
static inline long sxn_socket_recvfrom(long handle, void* bytes, unsigned long size,
                                     struct sxn_ipv4_endpoint* endpoint) {
    struct sxn_datagram request = {(uint64_t)(unsigned long)bytes, size, (uint64_t)(unsigned long)endpoint};
    return sxn_trap(SXN_SYS_SOCKET_RECVFROM, handle, (unsigned long)&request, 0);
}
static inline long sxn_wait_io(const struct sxn_io_interest* interests, unsigned long count, long timeout_ms) {
    return sxn_trap(SXN_SYS_WAIT_IO, (unsigned long)interests, count, (unsigned long)timeout_ms);
}

/* Power off or restart (docs/kernel/POWER.md#ending-the-session): `action` is
 * SAVANXP_SHUTDOWN_POWER_OFF or SAVANXP_SHUTDOWN_REBOOT. init is asked, and
 * this returns once it accepted: the session then ends as the user answers
 * each application, and the machine goes down unless one of them cancels.
 * 0, -EBUSY with another shutdown under way, -EINVAL for an unknown action.
 * Without init's port (the rescue system, a smoke run) it goes to /dev/power
 * directly, which does not return when it succeeds. ExitWindowsEx. */
static inline long sxn_request_shutdown(uint32_t action) {
    int32_t handles[2] = {-1, -1};
    struct savanxp_shutdown_request request;
    struct savanxp_shutdown_reply reply;
    long result;

    if (action != SAVANXP_SHUTDOWN_POWER_OFF && action != SAVANXP_SHUTDOWN_REBOOT) {
        return -SAVANXP_EINVAL;
    }
    result = sxn_port_connect(SAVANXP_SHUTDOWN_PORT_NAME, handles);
    if (result == -SAVANXP_ENOENT) {
        long device = sxn_open_device("power", SXN_DEVICE_WRITE);

        if (device < 0) {
            return device;
        }
        result = sxn_device_control(device,
            action == SAVANXP_SHUTDOWN_REBOOT ? POWER_IOC_REBOOT : POWER_IOC_SHUTDOWN, 0);
        (void)sxn_close(device);
        return result;
    }
    if (result < 0) {
        return result;
    }
    request.magic = SAVANXP_SHUTDOWN_MAGIC;
    request.action = action;
    request.reserved[0] = request.reserved[1] = 0;
    result = sxn_write(handles[0], &request, sizeof(request));
    if (result == (long)sizeof(request)) {
        result = sxn_read(handles[1], &reply, sizeof(reply));
        result = result == (long)sizeof(reply) ? (long)reply.status : -SAVANXP_EPIPE;
    } else if (result >= 0) {
        result = -SAVANXP_EPIPE;
    }
    (void)sxn_close(handles[0]);
    (void)sxn_close(handles[1]);
    return result;
}
