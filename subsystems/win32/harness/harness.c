/*
 * harness.c -- win32-harness: run a PE32 executable on the Linux x86-64
 * build host through the same loader and DLLs as winhost.
 *
 *     win32-harness [--dlls DIR] [--registry FILE] [--clipboard FILE] [--time SECONDS]
 *                   [--input SCRIPT] program.exe [arguments...]
 *
 * The arguments follow the program in its command line. HKEY_CURRENT_USER
 * lives in FILE (in memory only without it), and so does the clipboard, so
 * that one run can read what another left; --time fixes the guest's clock
 * at that second, so a run that seeds from the time repeats.
 *
 * Windows are offscreen surfaces of a 1024x768 display. Their input comes from
 * SCRIPT, one action per line, given whenever the guest waits for input: a
 * guest that only polls sees none. Coordinates are the main window's client
 * coordinates, counted from its marker as on a screenshot (docs/userland/
 * WIN32.md, "Input scripts"); a popup over the point gets the pointer, keys
 * go to the newest dialog, or to the main window:
 *
 *     move X Y                 the pointer moves
 *     down|up left|right X Y   a button goes down or up there
 *     keydown VK [CHAR]        a key goes down (virtual key and the UTF-16
 *     keyup VK                 character it types, numbers in C syntax)
 *     wait MS                  nothing happens for MS milliseconds
 *     close                    the frame's close button
 *     window N                 from here on, the N-th dialog open (0: the
 *                              main window again)
 *     dump FILE [WxH]          the window's client area from its marker,
 *                              W x H or all of it, its popups over it, as a
 *                              binary PPM: what a screenshot shows
 *
 * With a script the guest's millisecond clock is virtual: it advances only
 * through waits, so timers fire at the same point of every run.
 *
 * DLLs are looked up next to the executable, then in DIR. The guest's
 * standard output and error are this process's. The guest's 32-bit exit
 * status goes to standard error as `win32: exit status 0x...`, and its low
 * byte is this process's exit status. A load that fails prints
 * `win32: <cause>` and ends the same way with the NT status Windows XP gives
 * that failure (0xc0000135 for a missing DLL, 0xc0000139 for a missing
 * function). It is also checked to have released every mapping and file it
 * took; if not, the harness exits with 124.
 *
 * See docs/userland/WIN32.md, "The host harness".
 */
#define _GNU_SOURCE
#include <asm/ldt.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include "loader.h"
#include "services.h"
#include "sxw_abi.h"
#include "shared/tzrule.h"

#define TRAMPOLINE 0x7ffe0000u
#define TRAMPOLINE_BACK32 0x00u
#define TRAMPOLINE_LANDING_RETURN 0x10u
#define TRAMPOLINE_SERVICE32 0x20u
#define TRAMPOLINE_LANDING_SERVICE 0x30u
#define TRAMPOLINE_SVC_RET32 0x40u
#define LINUX_CODE64 0x33u
/* A guest thread's TEB is LDT entry `index`, ring 3. */
#define TEB_SELECTOR(index) ((uint16_t)(((index) << 3) | 4 | 3))

/* A guest thread's gate state, shared with gate_x86_64.S: 64 bytes each,
 * found by the index in its TEB. */
typedef struct gate_state {
    uint64_t host_rsp;
    uint64_t host_fsbase;
    uint64_t guest_esp;
    uint32_t guest_regs[4];
    uint32_t result;
    uint32_t leave;
    uint16_t teb_selector;
    uint16_t reserved0[3];
    uint32_t index;
    uint32_t reserved1;
} gate_state;
_Static_assert(sizeof(gate_state) == 64, "gate_x86_64.S assumes 64-byte states");

gate_state sxw_gates[SXW_MAX_THREADS];
uint64_t sxw_svc_ret32;

uint32_t sxw_gate_enter(uint32_t entry, uint32_t guest_esp, gate_state *state);
void sxw_gate_return(void);
void sxw_gate_service(void);

static sxw_process g_process;
static const char *g_dll_dir;
static char g_exe_dir[4096];
static uint64_t g_live_bytes;
static int g_open_files;
static char g_tz[SXW_TZ_CAPACITY] = "UTC0";
static int g_rtc_is_utc = 1;
static int g_tz_explicit;
static int g_relocate;

/* ---- Platform ----------------------------------------------------------- */

static int platform_map(void *context, uint32_t base, uint32_t size) {
    (void)context;
    void *want = (void *)(uintptr_t)base;
    void *got = mmap(want, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == MAP_FAILED) {
        return 1;
    }
    if (got != want) {
        munmap(got, size);
        return 1;
    }
    g_live_bytes += size;
    return 0;
}

static int platform_protect(void *context, uint32_t base, uint32_t size, pe_protection protection) {
    (void)context;
    int flags = protection == PE_PROT_RX ? PROT_READ | PROT_EXEC
                : protection == PE_PROT_RW ? PROT_READ | PROT_WRITE
                                           : PROT_READ;
    return mprotect((void *)(uintptr_t)base, size, flags) == 0 ? 0 : 1;
}

static void platform_unmap(void *context, uint32_t base, uint32_t size) {
    (void)context;
    munmap((void *)(uintptr_t)base, size);
    g_live_bytes -= size;
}

typedef struct file_buffer {
    uint8_t *data;
    size_t size;
} file_buffer;

static int read_whole(const char *path, file_buffer *out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (1 << 28)) {
        close(fd);
        return 1;
    }
    out->size = (size_t)st.st_size;
    out->data = malloc(out->size);
    size_t done = 0;
    while (out->data != NULL && done < out->size) {
        ssize_t n = read(fd, out->data + done, out->size - done);
        if (n <= 0) {
            break;
        }
        done += (size_t)n;
    }
    close(fd);
    if (out->data == NULL || done != out->size) {
        free(out->data);
        return 1;
    }
    return 0;
}

static int platform_open(void *context, const char *name, const uint8_t **data, size_t *size,
                         void **handle, char *found_path, size_t capacity) {
    (void)context;
    file_buffer *file = calloc(1, sizeof(*file));
    if (file == NULL) {
        return 1;
    }
    int found;
    if (strchr(name, '/') != NULL) {
        found = read_whole(name, file) == 0;
        snprintf(found_path, capacity, "%s", name);
    } else {
        /* Next to the executable, then the DLL folder; names are installed
         * lower-case. */
        char lower[256];
        size_t n = strlen(name);
        if (n >= sizeof(lower)) {
            free(file);
            return 1;
        }
        for (size_t i = 0; i <= n; ++i) {
            lower[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] - 'A' + 'a' : name[i]);
        }
        char path[4096 + 256];
        snprintf(path, sizeof(path), "%s/%s", g_exe_dir, lower);
        found = read_whole(path, file) == 0;
        if (!found && g_dll_dir != NULL) {
            snprintf(path, sizeof(path), "%s/%s", g_dll_dir, lower);
            found = read_whole(path, file) == 0;
        }
        snprintf(found_path, capacity, "%s", path);
    }
    if (!found) {
        free(file);
        return 1;
    }
    *data = file->data;
    *size = file->size;
    *handle = file;
    ++g_open_files;
    return 0;
}

static void platform_close(void *context, void *handle) {
    (void)context;
    file_buffer *file = handle;
    free(file->data);
    free(file);
    --g_open_files;
}

/* ---- Services ------------------------------------------------------------ */

static long write_stream(void *context, int stream, const void *buffer, uint32_t length) {
    (void)context;
    return write(stream, buffer, length);
}

static const char *g_registry_path;
static sxw_registry g_registry;

static int host_timezone(void *context, char *tz_out, size_t capacity, int *rtc_is_utc_out) {
    (void)context;
    snprintf(tz_out, capacity, "%s", g_tz);
    if (rtc_is_utc_out != NULL) {
        *rtc_is_utc_out = g_rtc_is_utc;
    }
    return 0;
}

static uint64_t now_seconds(void *context) {
    (void)context;
    return (uint64_t)time(NULL);
}

static int save_registry_file(void *context, const char *text, size_t length) {
    (void)context;
    int fd = open(g_registry_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return 1;
    }
    size_t done = 0;
    while (done < length) {
        ssize_t n = write(fd, text + done, length - done);
        if (n <= 0) {
            close(fd);
            return 1;
        }
        done += (size_t)n;
    }
    return close(fd) == 0 ? 0 : 1;
}

/* ---- Files ----------------------------------------------------------------- */

static int fs_status(int error) {
    switch (error) {
    case ENOENT: return SXW_FS_NOT_FOUND;
    case EEXIST: return SXW_FS_EXISTS;
    case EACCES:
    case EPERM:
    case EROFS: return SXW_FS_DENIED;
    case ENOTDIR: return SXW_FS_NOT_DIRECTORY;
    case EISDIR: return SXW_FS_IS_DIRECTORY;
    case ENOTEMPTY: return SXW_FS_NOT_EMPTY;
    case EBUSY: return SXW_FS_BUSY;
    case ENOSPC: return SXW_FS_FULL;
    case EINVAL:
    case ENAMETOOLONG: return SXW_FS_INVALID;
    default: return SXW_FS_IO;
    }
}

static void host_info(const struct stat *st, const char *path, sxw_host_info *info) {
    info->type = S_ISDIR(st->st_mode) ? SXW_HOST_DIRECTORY : S_ISREG(st->st_mode) ? SXW_HOST_FILE : SXW_HOST_OTHER;
    /* Check mode write bits before access(W_OK) so running as root (CI containers)
     * still reports 0444 files as read-only, matching winhost.c. */
    info->writable = (st->st_mode & 0222) != 0 && (path == NULL || access(path, W_OK) == 0);
    info->size = S_ISREG(st->st_mode) ? (uint64_t)st->st_size : 0u;
    info->mtime = st->st_mtime < 0 ? 0u : (uint64_t)st->st_mtime;
}

static int fs_stat(void *context, const char *path, sxw_host_info *info) {
    (void)context;
    struct stat st;
    if (stat(path, &st) != 0) {
        return fs_status(errno);
    }
    host_info(&st, path, info);
    return SXW_FS_OK;
}

static int fs_open(void *context, const char *path, uint32_t mode, long *file) {
    (void)context;
    int flags = O_CLOEXEC;
    flags |= (mode & SXW_OPEN_READ) != 0 && (mode & SXW_OPEN_WRITE) != 0 ? O_RDWR
             : (mode & SXW_OPEN_WRITE) != 0                             ? O_WRONLY
                                                                         : O_RDONLY;
    if ((mode & SXW_OPEN_CREATE) != 0) {
        flags |= O_CREAT | ((mode & SXW_OPEN_NEW) != 0 ? O_EXCL : O_TRUNC);
        if ((flags & O_ACCMODE) == O_RDONLY) {
            flags = (flags & ~O_ACCMODE) | O_RDWR;
        }
    }
    const int fd = open(path, flags, 0644);
    if (fd < 0) {
        return fs_status(errno);
    }
    *file = fd;
    return SXW_FS_OK;
}

static int fs_read(void *context, long file, uint64_t position, void *buffer, uint32_t count, uint32_t *done) {
    (void)context;
    *done = 0;
    while (*done < count) {
        const ssize_t n = pread((int)file, (char *)buffer + *done, count - *done, (off_t)(position + *done));
        if (n < 0) {
            return fs_status(errno);
        }
        if (n == 0) {
            break;
        }
        *done += (uint32_t)n;
    }
    return SXW_FS_OK;
}

static int fs_write(void *context, long file, uint64_t position, const void *buffer, uint32_t count,
                    uint32_t *done) {
    (void)context;
    *done = 0;
    while (*done < count) {
        const ssize_t n = pwrite((int)file, (const char *)buffer + *done, count - *done, (off_t)(position + *done));
        if (n <= 0) {
            return n < 0 ? fs_status(errno) : SXW_FS_IO;
        }
        *done += (uint32_t)n;
    }
    return SXW_FS_OK;
}

static int fs_set_size(void *context, long file, uint64_t size) {
    (void)context;
    return ftruncate((int)file, (off_t)size) == 0 ? SXW_FS_OK : fs_status(errno);
}

static int fs_query(void *context, long file, sxw_host_info *info) {
    (void)context;
    struct stat st;
    if (fstat((int)file, &st) != 0) {
        return fs_status(errno);
    }
    host_info(&st, NULL, info);
    return SXW_FS_OK;
}

static int fs_flush(void *context, long file) {
    (void)context;
    return fsync((int)file) == 0 ? SXW_FS_OK : fs_status(errno);
}

static void fs_close(void *context, long file) {
    (void)context;
    close((int)file);
}

static int fs_make_directory(void *context, const char *path) {
    (void)context;
    return mkdir(path, 0755) == 0 ? SXW_FS_OK : fs_status(errno);
}

static int fs_remove_directory(void *context, const char *path) {
    (void)context;
    return rmdir(path) == 0 ? SXW_FS_OK : fs_status(errno == EEXIST ? ENOTEMPTY : errno);
}

static int fs_remove_file(void *context, const char *path) {
    (void)context;
    return unlink(path) == 0 ? SXW_FS_OK : fs_status(errno);
}

static int fs_rename(void *context, const char *old_path, const char *new_path) {
    (void)context;
    return rename(old_path, new_path) == 0 ? SXW_FS_OK : fs_status(errno);
}

typedef struct listing {
    DIR *dir;
    char path[SXW_HOST_PATH];
} listing;

static int fs_list_open(void *context, const char *path, long *list) {
    (void)context;
    listing *l = calloc(1, sizeof(*l));
    if (l == NULL) {
        return SXW_FS_IO;
    }
    l->dir = opendir(path);
    if (l->dir == NULL) {
        const int status = fs_status(errno);
        free(l);
        return status;
    }
    snprintf(l->path, sizeof(l->path), "%s", strcmp(path, "/") == 0 ? "" : path);
    *list = (long)(intptr_t)l;
    return SXW_FS_OK;
}

static int fs_list_next(void *context, long list, char *name, sxw_host_info *info) {
    (void)context;
    listing *l = (listing *)(intptr_t)list;
    for (;;) {
        const struct dirent *e = readdir(l->dir);
        if (e == NULL) {
            return 0;
        }
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 || strlen(e->d_name) > 255u) {
            continue;
        }
        char full[SXW_HOST_PATH + 256];
        snprintf(full, sizeof(full), "%s/%s", l->path, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) {
            continue;
        }
        host_info(&st, full, info);
        snprintf(name, 256, "%s", e->d_name);
        return 1;
    }
}

static void fs_list_close(void *context, long list) {
    (void)context;
    listing *l = (listing *)(intptr_t)list;
    closedir(l->dir);
    free(l);
}

static int fs_set_writable(void *context, const char *path, int writable) {
    (void)context;
    struct stat st;
    if (stat(path, &st) != 0) {
        return fs_status(errno);
    }
    if (S_ISDIR(st.st_mode)) {
        return SXW_FS_OK;
    }
    const mode_t mode = writable ? (st.st_mode | 0200) : (st.st_mode & ~(mode_t)0222);
    return chmod(path, mode) == 0 ? SXW_FS_OK : fs_status(errno);
}

static int fs_space(void *context, const char *path, uint64_t *avail, uint64_t *total, uint64_t *free_bytes) {
    (void)context;
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) {
        return fs_status(errno);
    }
    const uint64_t unit = sv.f_frsize != 0 ? (uint64_t)sv.f_frsize : (uint64_t)sv.f_bsize;
    *avail = (uint64_t)sv.f_bavail * unit;
    *total = (uint64_t)sv.f_blocks * unit;
    *free_bytes = (uint64_t)sv.f_bfree * unit;
    return SXW_FS_OK;
}

#define HARNESS_MAX_WATCHES 64
#define HARNESS_MAX_WDS 64
#define HARNESS_INOTIFY_MASK (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF)

typedef struct harness_watch_wd {
    int wd;
    char path[PATH_MAX];
} harness_watch_wd;

typedef struct harness_watch {
    int in_use;
    int fd;
    int subtree;
    int signaled;
    uint32_t filter;
    uint32_t wd_count;
    harness_watch_wd wds[HARNESS_MAX_WDS];
} harness_watch;

static harness_watch g_watches[HARNESS_MAX_WATCHES];

static void watch_add_wd(harness_watch *w, const char *dir) {
    if (w->wd_count >= HARNESS_MAX_WDS) {
        return;
    }
    for (uint32_t i = 0; i < w->wd_count; ++i) {
        if (strcmp(w->wds[i].path, dir) == 0) {
            return;
        }
    }
    const int wd = inotify_add_watch(w->fd, dir, HARNESS_INOTIFY_MASK);
    if (wd < 0) {
        return;
    }
    w->wds[w->wd_count].wd = wd;
    snprintf(w->wds[w->wd_count].path, sizeof(w->wds[w->wd_count].path), "%s", dir);
    ++w->wd_count;
}

static void watch_add_tree(harness_watch *w, const char *dir) {
    watch_add_wd(w, dir);
    if (!w->subtree || w->wd_count >= HARNESS_MAX_WDS) {
        return;
    }
    DIR *dp = opendir(dir);
    if (dp == NULL) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL && w->wd_count < HARNESS_MAX_WDS) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[PATH_MAX];
        const int n = snprintf(child, sizeof(child), "%s/%s", dir, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) {
            continue;
        }
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            watch_add_tree(w, child);
        }
    }
    closedir(dp);
}

static const char *watch_dir_for_wd(const harness_watch *w, int wd) {
    for (uint32_t i = 0; i < w->wd_count; ++i) {
        if (w->wds[i].wd == wd) {
            return w->wds[i].path;
        }
    }
    return NULL;
}

static int watch_event_matches(const harness_watch *w, uint32_t mask) {
    const uint32_t f = w->filter;
    const int is_dir = (mask & IN_ISDIR) != 0u;
    if ((mask & (IN_DELETE_SELF | IN_MOVE_SELF)) != 0u && (f & 0x00000003u) != 0u) {
        return 1;
    }
    if ((mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO)) != 0u) {
        if (!is_dir && (f & 0x00000001u) != 0u) {
            return 1;
        }
        if (is_dir && (f & 0x00000002u) != 0u) {
            return 1;
        }
    }
    if ((mask & IN_ATTRIB) != 0u && (f & (0x00000004u | 0x00000100u)) != 0u) {
        return 1;
    }
    if ((mask & (IN_MODIFY | IN_CLOSE_WRITE)) != 0u && (f & 0x00000008u) != 0u) {
        return 1;
    }
    if ((mask & (IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB)) != 0u && (f & 0x00000010u) != 0u) {
        return 1;
    }
    return 0;
}

static int fs_watch_open(void *context, const char *path, int subtree, uint32_t filter, long *watch) {
    (void)context;
    int slot = -1;
    for (int i = 0; i < HARNESS_MAX_WATCHES; ++i) {
        if (!g_watches[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return SXW_FS_FULL;
    }
    const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) {
        return fs_status(errno);
    }
    harness_watch *w = &g_watches[slot];
    memset(w, 0, sizeof(*w));
    w->in_use = 1;
    w->fd = fd;
    w->subtree = subtree != 0;
    w->filter = filter;
    watch_add_tree(w, path);
    if (w->wd_count == 0u) {
        close(fd);
        memset(w, 0, sizeof(*w));
        return SXW_FS_IO;
    }
    *watch = slot;
    return SXW_FS_OK;
}

static void watch_drain(harness_watch *w, int record) {
    _Alignas(struct inotify_event) char buf[4096];
    for (;;) {
        const ssize_t n = read(w->fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        if (!record) {
            continue;
        }
        ssize_t offset = 0;
        while (offset < n) {
            const struct inotify_event *ev = (const struct inotify_event *)(buf + offset);
            if (w->subtree && (ev->mask & (IN_CREATE | IN_ISDIR)) == (IN_CREATE | IN_ISDIR) && ev->len > 0) {
                const char *parent = watch_dir_for_wd(w, ev->wd);
                if (parent != NULL) {
                    char child[PATH_MAX];
                    const int len = snprintf(child, sizeof(child), "%s/%s", parent, ev->name);
                    if (len > 0 && (size_t)len < sizeof(child)) {
                        watch_add_tree(w, child);
                    }
                }
            }
            if (watch_event_matches(w, ev->mask)) {
                w->signaled = 1;
            }
            offset += (ssize_t)sizeof(*ev) + (ssize_t)ev->len;
        }
    }
}

static int fs_watch_poll(void *context, long watch) {
    (void)context;
    if (watch < 0 || watch >= HARNESS_MAX_WATCHES || !g_watches[watch].in_use) {
        return 0;
    }
    watch_drain(&g_watches[watch], 1);
    return g_watches[watch].signaled;
}

static int fs_watch_rearm(void *context, long watch) {
    (void)context;
    if (watch < 0 || watch >= HARNESS_MAX_WATCHES || !g_watches[watch].in_use) {
        return SXW_FS_INVALID;
    }
    watch_drain(&g_watches[watch], 0);
    g_watches[watch].signaled = 0;
    return SXW_FS_OK;
}

static void fs_watch_close(void *context, long watch) {
    (void)context;
    if (watch < 0 || watch >= HARNESS_MAX_WATCHES || !g_watches[watch].in_use) {
        return;
    }
    close(g_watches[watch].fd);
    memset(&g_watches[watch], 0, sizeof(g_watches[watch]));
}

static const sxw_file_platform g_file_platform = {
    .stat = fs_stat,
    .open = fs_open,
    .read = fs_read,
    .write = fs_write,
    .set_size = fs_set_size,
    .query = fs_query,
    .flush = fs_flush,
    .close = fs_close,
    .make_directory = fs_make_directory,
    .remove_directory = fs_remove_directory,
    .remove_file = fs_remove_file,
    .rename = fs_rename,
    .list_open = fs_list_open,
    .list_next = fs_list_next,
    .list_close = fs_list_close,
    .set_writable = fs_set_writable,
    .space = fs_space,
    .watch_open = fs_watch_open,
    .watch_poll = fs_watch_poll,
    .watch_rearm = fs_watch_rearm,
    .watch_close = fs_watch_close,
};

/* ---- The clipboard --------------------------------------------------------- */
/*
 * The device's model in memory (docs/desktop/CLIPBOARD.md): a set of named
 * formats replaced whole and a sequence that rises with each change. With
 * --clipboard it is read from FILE at the start and written back at every
 * change: a count, then each format as a name length, the name, a data
 * length and the data, little-endian 32-bit lengths.
 */

typedef struct clip_format {
    char name[SXW_CLIPBOARD_NAME];
    uint8_t *data;
    uint32_t length;
} clip_format;

static clip_format g_clip[SXW_CLIPBOARD_FORMATS];
static uint32_t g_clip_count;
static uint64_t g_clip_sequence;
static const char *g_clip_path;

static void clip_free(void) {
    for (uint32_t i = 0; i < g_clip_count; ++i) {
        free(g_clip[i].data);
    }
    g_clip_count = 0;
}

static void clip_save_to(const char *path) {
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        return;
    }
    fwrite(&g_clip_count, 4, 1, f);
    for (uint32_t i = 0; i < g_clip_count; ++i) {
        const uint32_t n = (uint32_t)strlen(g_clip[i].name);
        fwrite(&n, 4, 1, f);
        fwrite(g_clip[i].name, 1, n, f);
        fwrite(&g_clip[i].length, 4, 1, f);
        fwrite(g_clip[i].data, 1, g_clip[i].length, f);
    }
    fclose(f);
}

static void clip_save(void) {
    if (g_clip_path != NULL) {
        clip_save_to(g_clip_path);
    }
}

/* Replaces the set with what FILE holds; 0 when FILE cannot be read. */
static int clip_load_from(const char *path) {
    FILE *f = path != NULL ? fopen(path, "rb") : NULL;
    if (f == NULL) {
        return 0;
    }
    clip_free();
    uint32_t count = 0;
    if (fread(&count, 4, 1, f) == 1 && count <= SXW_CLIPBOARD_FORMATS) {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t n = 0;
            uint32_t length = 0;
            if (fread(&n, 4, 1, f) != 1 || n >= SXW_CLIPBOARD_NAME || fread(g_clip[i].name, 1, n, f) != n ||
                fread(&length, 4, 1, f) != 1 || length > SXW_CLIPBOARD_CAPACITY) {
                break;
            }
            g_clip[i].name[n] = 0;
            g_clip[i].data = malloc(length != 0 ? length : 1);
            if (g_clip[i].data == NULL || fread(g_clip[i].data, 1, length, f) != length) {
                free(g_clip[i].data);
                break;
            }
            g_clip[i].length = length;
            g_clip_count = i + 1;
        }
    }
    fclose(f);
    return 1;
}

static void clip_load(void) {
    if (clip_load_from(g_clip_path)) {
        /* What another run left counts as one change. */
        g_clip_sequence = g_clip_count != 0 ? 1 : 0;
    }
}

static int clip_set(void *context, const sxw_clip_format *formats, uint32_t count) {
    (void)context;
    clip_free();
    for (uint32_t i = 0; i < count; ++i) {
        snprintf(g_clip[i].name, sizeof(g_clip[i].name), "%s", formats[i].name);
        g_clip[i].data = malloc(formats[i].length != 0 ? formats[i].length : 1);
        if (g_clip[i].data == NULL) {
            clip_free();
            return -1;
        }
        if (formats[i].length != 0) {
            memcpy(g_clip[i].data, formats[i].data, formats[i].length);
        }
        g_clip[i].length = formats[i].length;
        g_clip_count = i + 1;
    }
    ++g_clip_sequence;
    clip_save();
    return 0;
}

static int clip_info(void *context, uint64_t *sequence, uint32_t *count) {
    (void)context;
    *sequence = g_clip_sequence;
    *count = g_clip_count;
    return 0;
}

static int clip_format_at(void *context, uint32_t index, char *name, uint32_t *length) {
    (void)context;
    if (index >= g_clip_count) {
        return -1;
    }
    memcpy(name, g_clip[index].name, SXW_CLIPBOARD_NAME);
    *length = g_clip[index].length;
    return 0;
}

static long clip_get(void *context, const char *name, void *buffer, uint32_t capacity, uint32_t *length) {
    (void)context;
    for (uint32_t i = 0; i < g_clip_count; ++i) {
        if (strcmp(g_clip[i].name, name) == 0) {
            const uint32_t n = capacity < g_clip[i].length ? capacity : g_clip[i].length;
            if (n != 0) {
                memcpy(buffer, g_clip[i].data, n);
            }
            *length = g_clip[i].length;
            return (long)n;
        }
    }
    return -1;
}

static const sxw_clipboard_platform g_clipboard_platform = {
    .set = clip_set,
    .info = clip_info,
    .format = clip_format_at,
    .get = clip_get,
};

/* ---- The drag's formats ---------------------------------------------------- */
/*
 * What the input script's "dragover" offers (docs/desktop/DRAG_AND_DROP.md):
 * a text/uri-list, read by the guest as winhost reads /dev/dragdata.
 */

static char g_drag_uris[1024];
static uint32_t g_drag_length;
static uint32_t g_drag_reply; /* the guest's last answer, an effect or 0 */
static int g_drag_over;       /* a drag is over a window */

static int drag_format_at(void *context, uint32_t index, char *name, uint32_t *length) {
    (void)context;
    if (index != 0 || g_drag_length == 0) {
        return -1;
    }
    memset(name, 0, SXW_CLIPBOARD_NAME);
    snprintf(name, SXW_CLIPBOARD_NAME, "%s", "text/uri-list");
    *length = g_drag_length;
    return 0;
}

static long drag_get(void *context, const char *name, void *buffer, uint32_t capacity, uint32_t *length) {
    (void)context;
    if (g_drag_length == 0 || strcmp(name, "text/uri-list") != 0) {
        return -1;
    }
    const uint32_t n = capacity < g_drag_length ? capacity : g_drag_length;
    if (n != 0) {
        memcpy(buffer, g_drag_uris, n);
    }
    *length = g_drag_length;
    return (long)n;
}

static const sxw_clipboard_platform g_dragdata_platform = {
    .format = drag_format_at,
    .get = drag_get,
};

static int drag_reply(void *context, uint32_t window, uint32_t effect) {
    (void)context;
    (void)window;
    if (!g_drag_over) {
        return -1;
    }
    g_drag_reply = effect;
    return 0;
}

/* ---- Windows and input --------------------------------------------------- */

#define DISPLAY_WIDTH 1024u
#define DISPLAY_HEIGHT 768u
#define MAX_WINDOWS 8u
/* How long a guest may keep waiting on timers after the script ended. */
#define AFTER_SCRIPT_MS 60000u

typedef struct offscreen {
    int used;
    uint32_t width;
    uint32_t height;
    uint32_t *pixels;
    uint32_t owner;
    uint32_t kind;
    int32_t x; /* a popup's place in its owner's client area */
    int32_t y;
    uint32_t order; /* when it was created */
} offscreen;

static offscreen g_windows[MAX_WINDOWS];
static uint32_t g_created;
static FILE *g_script;
static const char *g_script_path;
static unsigned g_script_line;
static uint32_t g_clock;      /* virtual milliseconds, with a script */
static uint32_t g_wait_left;  /* of the script's current wait */
static uint32_t g_after_script;
static uint32_t g_buttons;
static uint32_t g_target;     /* the script's "window N" */
static struct timespec g_started;

static uint32_t ticks(void *context) {
    (void)context;
    if (g_script_path != NULL) {
        return g_clock;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((now.tv_sec - g_started.tv_sec) * 1000 + (now.tv_nsec - g_started.tv_nsec) / 1000000);
}

static void display(void *context, uint32_t *width, uint32_t *height) {
    (void)context;
    *width = DISPLAY_WIDTH;
    *height = DISPLAY_HEIGHT;
}

static offscreen *window_of(uint32_t id) {
    return id >= 1u && id <= MAX_WINDOWS && g_windows[id - 1u].used ? &g_windows[id - 1u] : NULL;
}

static uint32_t window_create(void *context, const char *title, uint32_t *width, uint32_t *height, uint32_t owner,
                              uint32_t kind, int32_t x, int32_t y) {
    (void)context;
    (void)title;
    if (kind != SXW_WINDOW_MAIN && window_of(owner) == NULL) {
        return 0;
    }
    for (uint32_t i = 0; i < MAX_WINDOWS; ++i) {
        if (!g_windows[i].used) {
            uint32_t w = *width > DISPLAY_WIDTH ? DISPLAY_WIDTH : *width;
            uint32_t h = *height > DISPLAY_HEIGHT ? DISPLAY_HEIGHT : *height;
            g_windows[i].pixels = calloc((size_t)w * h, 4);
            if (g_windows[i].pixels == NULL) {
                return 0;
            }
            g_windows[i].used = 1;
            g_windows[i].width = *width = w;
            g_windows[i].height = *height = h;
            g_windows[i].owner = owner;
            /* A modeless dialog is a dialog to the input script. */
            g_windows[i].kind = kind == SXW_WINDOW_MODELESS ? SXW_WINDOW_OWNED : kind;
            g_windows[i].x = x;
            g_windows[i].y = y;
            g_windows[i].order = ++g_created;
            return i + 1u;
        }
    }
    return 0;
}

static void window_destroy(void *context, uint32_t id) {
    (void)context;
    offscreen *w = window_of(id);
    if (w != NULL) {
        free(w->pixels);
        memset(w, 0, sizeof(*w));
    }
}

static int window_title(void *context, uint32_t id, const char *title) {
    (void)context;
    (void)title;
    return window_of(id) != NULL ? 0 : 1;
}

static int window_icon(void *context, uint32_t id, const uint32_t *pixels) {
    (void)context;
    (void)pixels;
    return window_of(id) != NULL ? 0 : 1;
}

static int window_present(void *context, uint32_t id, const uint32_t *pixels, uint32_t stride, uint32_t width,
                          uint32_t height, const int32_t *rects, uint32_t count) {
    (void)context;
    (void)height;
    offscreen *w = window_of(id);
    if (w == NULL) {
        return 1;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const int32_t *r = &rects[4u * i];
        uint32_t right = (uint32_t)r[2] < w->width ? (uint32_t)r[2] : w->width;
        uint32_t bottom = (uint32_t)r[3] < w->height ? (uint32_t)r[3] : w->height;
        (void)width;
        for (uint32_t y = (uint32_t)r[1]; y < bottom; ++y) {
            for (uint32_t x = (uint32_t)r[0]; x < right; ++x) {
                w->pixels[y * w->width + x] = pixels[y * stride + x];
            }
        }
    }
    return 0;
}

/* The oldest open window of a kind, or with index > 0 the index-th one;
 * 0 when there is none. */
static uint32_t nth_window(uint32_t kind, uint32_t index) {
    uint32_t found[MAX_WINDOWS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < MAX_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].kind == kind) {
            found[n++] = i + 1u;
        }
    }
    for (uint32_t i = 1; i < n; ++i) {
        for (uint32_t j = i; j > 0 && g_windows[found[j] - 1u].order < g_windows[found[j - 1u] - 1u].order; --j) {
            const uint32_t t = found[j];
            found[j] = found[j - 1u];
            found[j - 1u] = t;
        }
    }
    const uint32_t at = index > 0 ? index - 1u : 0u;
    return at < n ? found[at] : 0u;
}

/* The window the script means: the main window, or with "window N" the
 * N-th dialog open. */
static uint32_t target_window(void) {
    return g_target == 0 ? nth_window(SXW_WINDOW_MAIN, 0) : nth_window(SXW_WINDOW_OWNED, g_target);
}

/* Where a window's client coordinates start on its pixels: at its marker,
 * as the drivers find it on a screenshot (a 4x4 square, magenta for the
 * main window and cyan for a dialog), or at its corner without one. */
static void marker_of(const offscreen *w, int32_t *mx, int32_t *my) {
    const uint32_t color = w->kind == SXW_WINDOW_MAIN ? 0xff00ffu : 0x00ffffu;
    *mx = 0;
    *my = 0;
    for (uint32_t y = 0; y + 4u <= w->height; ++y) {
        for (uint32_t x = 0; x + 4u <= w->width; ++x) {
            int square = 1;
            for (uint32_t i = 0; i < 16u && square; ++i) {
                square = w->pixels[(y + i / 4u) * w->width + x + i % 4u] == color;
            }
            if (square) {
                *mx = (int32_t)x;
                *my = (int32_t)y;
                return;
            }
        }
    }
}

/* Script coordinates to the window an event goes to, and its coordinates
 * there: a popup of the target window takes a pointer over it. */
static uint32_t route_pointer(int32_t x, int32_t y, int32_t *out_x, int32_t *out_y) {
    const uint32_t id = target_window();
    offscreen *w = window_of(id);
    int32_t mx;
    int32_t my;
    marker_of(w, &mx, &my);
    x += mx;
    y += my;
    uint32_t best = 0;
    for (uint32_t i = 0; i < MAX_WINDOWS; ++i) {
        const offscreen *p = &g_windows[i];
        if (p->used && p->kind == SXW_WINDOW_POPUP && p->owner == id && x >= p->x && y >= p->y &&
            x < p->x + (int32_t)p->width && y < p->y + (int32_t)p->height &&
            (best == 0 || p->order > g_windows[best - 1u].order)) {
            best = i + 1u;
        }
    }
    if (best != 0) {
        *out_x = x - g_windows[best - 1u].x;
        *out_y = y - g_windows[best - 1u].y;
        return best;
    }
    *out_x = x;
    *out_y = y;
    return id;
}

/* Keys go to the newest dialog, or to the main window. */
static uint32_t active_window(void) {
    uint32_t best = nth_window(SXW_WINDOW_MAIN, 0);
    for (uint32_t i = 0; i < MAX_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].kind == SXW_WINDOW_OWNED &&
            (best == 0 || g_windows[i].order > g_windows[best - 1u].order)) {
            best = i + 1u;
        }
    }
    return best;
}

/* The window's client area as a screenshot shows it: from its marker,
 * width x height (0 for the rest of the window), its popups over it. */
static void dump(const char *path, uint32_t width, uint32_t height) {
    const uint32_t id = target_window();
    offscreen *w = window_of(id);
    FILE *f = w != NULL ? fopen(path, "wb") : NULL;
    if (f == NULL) {
        fprintf(stderr, "win32: %s:%u: cannot dump the window to %s\n", g_script_path, g_script_line, path);
        exit(125);
    }
    int32_t mx;
    int32_t my;
    marker_of(w, &mx, &my);
    if (width == 0u || width > w->width - (uint32_t)mx) {
        width = w->width - (uint32_t)mx;
    }
    if (height == 0u || height > w->height - (uint32_t)my) {
        height = w->height - (uint32_t)my;
    }
    fprintf(f, "P6\n%u %u\n255\n", width, height);
    for (uint32_t y = (uint32_t)my; y < (uint32_t)my + height; ++y) {
        for (uint32_t x = (uint32_t)mx; x < (uint32_t)mx + width; ++x) {
            uint32_t p = w->pixels[y * w->width + x];
            uint32_t order = 0;
            for (uint32_t i = 0; i < MAX_WINDOWS; ++i) {
                const offscreen *o = &g_windows[i];
                const int32_t px = (int32_t)x - o->x;
                const int32_t py = (int32_t)y - o->y;
                if (o->used && o->kind == SXW_WINDOW_POPUP && o->owner == id && o->order > order && px >= 0 &&
                    py >= 0 && px < (int32_t)o->width && py < (int32_t)o->height) {
                    p = o->pixels[(uint32_t)py * o->width + (uint32_t)px];
                    order = o->order;
                }
            }
            const unsigned char rgb[3] = {(unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p};
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
}

static __attribute__((noreturn)) void script_error(const char *what) {
    fprintf(stderr, "win32: %s:%u: %s\n", g_script_path, g_script_line, what);
    exit(125);
}

static uint32_t button_bit(const char *name) {
    if (strcmp(name, "left") == 0) {
        return SXW_BUTTON_LEFT;
    }
    if (strcmp(name, "right") == 0) {
        return SXW_BUTTON_RIGHT;
    }
    if (strcmp(name, "middle") == 0) {
        return SXW_BUTTON_MIDDLE;
    }
    script_error("unknown button");
}

/* The next action of the script: 1 with an event, 0 after a wait (in
 * g_wait_left) or at its end (g_script closed). */
static int next_action(sxw_event *event) {
    char line[512];
    while (fgets(line, sizeof(line), g_script) != NULL) {
        ++g_script_line;
        char verb[32] = "";
        char word[400] = "";
        long x = 0;
        long y = 0;
        if (sscanf(line, "%31s", verb) != 1 || verb[0] == '#') {
            continue;
        }
        memset(event, 0, sizeof(*event));
        if (strcmp(verb, "window") == 0) {
            if (sscanf(line, "%*s %ld", &x) != 1 || x < 0 || x >= (long)MAX_WINDOWS) {
                script_error("window needs a number");
            }
            g_target = (uint32_t)x;
            continue;
        }
        event->window = target_window();
        const int keyed = strcmp(verb, "keydown") == 0 || strcmp(verb, "keyup") == 0;
        if (event->window == 0u && strcmp(verb, "wait") != 0 && !keyed) {
            script_error("there is no such window");
        }
        if (strcmp(verb, "move") == 0 && sscanf(line, "%*s %ld %ld", &x, &y) == 2) {
            event->kind = SXW_EVENT_POINTER;
        } else if ((strcmp(verb, "down") == 0 || strcmp(verb, "up") == 0) &&
                   sscanf(line, "%*s %31s %ld %ld", word, &x, &y) == 3) {
            const uint32_t bit = button_bit(word);
            g_buttons = verb[0] == 'd' ? g_buttons | bit : g_buttons & ~bit;
            event->kind = SXW_EVENT_POINTER;
        } else if (strcmp(verb, "keydown") == 0 || strcmp(verb, "keyup") == 0) {
            unsigned long vk = 0;
            unsigned long ch = 0;
            if (sscanf(line, "%*s %li %li", (long *)&vk, (long *)&ch) < 1 || vk == 0 || vk > 0xff) {
                script_error("a key needs a virtual key from 1 to 0xff");
            }
            event->kind = SXW_EVENT_KEY;
            event->window = active_window();
            event->a = (uint32_t)vk;
            event->b = verb[3] == 'd' ? 1u : 0u;
            event->c = event->b ? (uint32_t)ch : 0u;
        } else if (strcmp(verb, "dragover") == 0 && sscanf(line, "%*s %ld %ld", &x, &y) == 2) {
            /* A drag of the URIs that follow comes over the window, or moves
             * over it; the guest answers through SXW_SVC_DRAG_REPLY. */
            char copy[512];
            int at = 0;
            int token = 0;
            snprintf(copy, sizeof(copy), "%s", line);
            for (char *part = strtok(copy, " \t\r\n"); part != NULL; part = strtok(NULL, " \t\r\n")) {
                const int n = (int)strlen(part);
                if (++token > 3 && at + n + 2 <= (int)sizeof(g_drag_uris)) {
                    memcpy(g_drag_uris + at, part, (size_t)n);
                    at += n;
                    g_drag_uris[at++] = '\r';
                    g_drag_uris[at++] = '\n';
                }
            }
            g_drag_length = (uint32_t)at;
            event->kind = SXW_EVENT_DRAG;
            event->c = (g_drag_over ? SXW_DRAG_OVER : SXW_DRAG_ENTER) | (SXW_DRAG_EFFECT_COPY << 8);
            g_drag_over = 1;
        } else if (strcmp(verb, "drop") == 0 && sscanf(line, "%*s %ld %ld", &x, &y) == 2) {
            /* The button comes up: a drop when the guest took the drag. */
            if (!g_drag_over) {
                script_error("drop needs a dragover before it");
            }
            event->kind = SXW_EVENT_DRAG;
            event->c = g_drag_reply != 0 ? SXW_DRAG_DROP | (SXW_DRAG_EFFECT_COPY << 8) | (g_drag_reply << 16)
                                         : SXW_DRAG_LEAVE | (SXW_DRAG_EFFECT_COPY << 8);
            g_drag_over = 0;
            g_drag_reply = 0;
        } else if (strcmp(verb, "close") == 0) {
            event->kind = SXW_EVENT_CLOSE;
        } else if (strcmp(verb, "wait") == 0 && sscanf(line, "%*s %ld", &x) == 1 && x > 0) {
            g_wait_left = (uint32_t)x;
            return 0;
        } else if (strcmp(verb, "clipsave") == 0 && sscanf(line, "%*s %399s", word) == 1) {
            /* Another program reads the clipboard: the set goes to FILE. */
            clip_save_to(word);
            continue;
        } else if (strcmp(verb, "clipload") == 0 && sscanf(line, "%*s %399s", word) == 1) {
            /* Another program copies: FILE's set replaces the clipboard's. */
            if (!clip_load_from(word)) {
                script_error("clipload cannot read its file");
            }
            ++g_clip_sequence;
            clip_save();
            continue;
        } else if (strcmp(verb, "dump") == 0 && sscanf(line, "%*s %399s", word) == 1) {
            unsigned width = 0;
            unsigned height = 0;
            (void)sscanf(line, "%*s %*s %ux%u", &width, &height);
            dump(word, width, height);
            continue;
        } else {
            script_error("not an action");
        }
        if (event->kind == SXW_EVENT_POINTER || event->kind == SXW_EVENT_DRAG) {
            int32_t px;
            int32_t py;
            event->window = route_pointer((int32_t)x, (int32_t)y, &px, &py);
            event->a = (uint32_t)px;
            event->b = (uint32_t)py;
            if (event->kind == SXW_EVENT_POINTER) {
                event->c = g_buttons;
            }
        }
        event->time = g_clock;
        return 1;
    }
    fclose(g_script);
    g_script = NULL;
    return 0;
}

static int wait_event(void *context, uint32_t timeout, sxw_event *event) {
    (void)context;
    if (g_script_path == NULL) {
        if (timeout == SXW_INFINITE) {
            fprintf(stderr, "win32: the guest waits for input and there is no --input script\n");
            exit(125);
        }
        struct timespec pause = {(time_t)(timeout / 1000u), (long)(timeout % 1000u) * 1000000L};
        nanosleep(&pause, NULL);
        return 0;
    }
    if (timeout == 0u) {
        return 0;
    }
    for (;;) {
        if (g_wait_left != 0u) {
            const uint32_t step = timeout < g_wait_left ? timeout : g_wait_left;
            g_clock += step;
            g_wait_left -= step;
            return 0;
        }
        if (g_script == NULL) {
            if (timeout == SXW_INFINITE || g_after_script >= AFTER_SCRIPT_MS) {
                fprintf(stderr, "win32: the input script ended and the guest still waits\n");
                exit(125);
            }
            g_after_script += timeout;
            g_clock += timeout;
            return 0;
        }
        if (next_action(event)) {
            return 1;
        }
    }
}

static const sxw_window_platform g_window_platform = {
    .ticks = ticks,
    .display = display,
    .create = window_create,
    .destroy = window_destroy,
    .set_title = window_title,
    .set_icon = window_icon,
    .present = window_present,
    .wait_event = wait_event,
    .drag_reply = drag_reply,
};

static sxw_services g_services = {
    .process = &g_process,
    .write = write_stream,
    .now = now_seconds,
    .timezone = host_timezone,
    .registry = &g_registry,
    .windows = &g_window_platform,
    .files = &g_file_platform,
    .clipboard = &g_clipboard_platform,
    .dragdata = &g_dragdata_platform,
};

uint32_t sxw_host_service(gate_state *gate) {
    const uint32_t result = sxw_service(&g_services, gate->index, (uint32_t)gate->guest_esp);
    gate->leave = (uint32_t)sxw_should_leave(&g_services, gate->index);
    return result;
}

/* ---- Faults ------------------------------------------------------------- */

/* FS may still hold the TEB selector here, so no libc: raw system calls. */
static long raw_syscall3(long number, long a, long b, long c) {
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return result;
}

static void raw_hex(char *out, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        unsigned nibble = (unsigned)(value >> (28 - 4 * i)) & 0xfu;
        out[i] = (char)(nibble < 10 ? '0' + nibble : 'a' + nibble - 10);
    }
}

static void on_fault(int signal, siginfo_t *info, void *context) {
    (void)signal;
    ucontext_t *uc = context;
    char line[] = "win32: guest fault at eip 0x________, address 0x________\n";
    raw_hex(line + 28, (uint64_t)uc->uc_mcontext.gregs[REG_RIP]);
    raw_hex(line + 49, (uint64_t)(uintptr_t)info->si_addr);
    raw_syscall3(SYS_write, 2, (long)line, (long)sizeof(line) - 1);
    raw_syscall3(SYS_exit_group, 125, 0, 0);
}

/* ---- Set-up ------------------------------------------------------------- */

static void put32(uint8_t *p, uint32_t v) {
    memcpy(p, &v, 4);
}

static void put64(uint8_t *p, uint64_t v) {
    memcpy(p, &v, 8);
}

static int build_trampoline(void) {
    if (platform_map(NULL, TRAMPOLINE, 0x1000) != 0) {
        return 1;
    }
    g_live_bytes -= 0x1000; /* not the loader's */
    uint8_t *t = (uint8_t *)(uintptr_t)TRAMPOLINE;
    /* back32 and service32: jmp far 0x33:landing */
    const uint32_t far_jumps[2][2] = {{TRAMPOLINE_BACK32, TRAMPOLINE_LANDING_RETURN},
                                      {TRAMPOLINE_SERVICE32, TRAMPOLINE_LANDING_SERVICE}};
    for (int i = 0; i < 2; ++i) {
        uint8_t *p = t + far_jumps[i][0];
        p[0] = 0xea;
        put32(p + 1, TRAMPOLINE + far_jumps[i][1]);
        p[5] = LINUX_CODE64;
        p[6] = 0;
    }
    /* The landings: movabs r11, target; jmp r11 */
    const struct {
        uint32_t at;
        void (*target)(void);
    } landings[2] = {{TRAMPOLINE_LANDING_RETURN, sxw_gate_return},
                     {TRAMPOLINE_LANDING_SERVICE, sxw_gate_service}};
    for (int i = 0; i < 2; ++i) {
        uint8_t *p = t + landings[i].at;
        p[0] = 0x49;
        p[1] = 0xbb;
        put64(p + 2, (uint64_t)(uintptr_t)landings[i].target);
        p[10] = 0x41;
        p[11] = 0xff;
        p[12] = 0xe3;
    }
    /* svc_ret32: ret 8, the gate's two stdcall arguments */
    t[TRAMPOLINE_SVC_RET32 + 0] = 0xc2;
    t[TRAMPOLINE_SVC_RET32 + 1] = 0x08;
    t[TRAMPOLINE_SVC_RET32 + 2] = 0x00;
    sxw_svc_ret32 = TRAMPOLINE + TRAMPOLINE_SVC_RET32;
    return mprotect(t, 0x1000, PROT_READ | PROT_EXEC) == 0 ? 0 : 1;
}

static int set_teb_segment(uint32_t index, uint32_t teb) {
    struct user_desc d;
    memset(&d, 0, sizeof(d));
    d.entry_number = index;
    d.base_addr = teb;
    d.limit = SXW_TEB_SIZE - 1;
    d.seg_32bit = 1;
    d.contents = 0; /* data, expand-up */
    d.read_exec_only = 0;
    d.limit_in_pages = 0;
    d.seg_not_present = 0;
    d.useable = 1;
    return syscall(SYS_modify_ldt, 1, &d, sizeof(d)) == 0 ? 0 : 1;
}

/* ---- Threads ---------------------------------------------------------------- */

static void wait_word(void *context, volatile uint32_t *word, uint32_t expected, uint32_t timeout) {
    (void)context;
    struct timespec limit = {(time_t)(timeout / 1000u), (long)(timeout % 1000u) * 1000000L};
    syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, expected, timeout == SXW_INFINITE ? NULL : &limit, NULL, 0);
}

/* Per-thread wake eventfd, stored as fd + 1 (0 = uncreated). */
static int g_thread_wake_fd[SXW_MAX_THREADS];

static void wake_word(void *context, volatile uint32_t *word) {
    (void)context;
    syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

static int ensure_wake_fd(uint32_t index) {
    if (index >= SXW_MAX_THREADS) {
        return -1;
    }
    const int slot = __atomic_load_n(&g_thread_wake_fd[index], __ATOMIC_ACQUIRE);
    if (slot > 0) {
        return slot - 1;
    }
    const int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_thread_wake_fd[index], &expected, fd + 1, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        close(fd);
        return expected > 0 ? expected - 1 : -1;
    }
    return fd;
}

static void wake_thread(void *context, uint32_t index) {
    (void)context;
    if (index >= SXW_MAX_THREADS) {
        return;
    }
    const int slot = __atomic_load_n(&g_thread_wake_fd[index], __ATOMIC_ACQUIRE);
    if (slot > 0) {
        const uint64_t one = 1;
        const ssize_t ignored = write(slot - 1, &one, sizeof(one));
        (void)ignored;
    }
}

static void wait_watches(void *context, uint32_t index, const long *watches, uint32_t count,
                         volatile uint32_t *word, uint32_t expected, uint32_t timeout) {
    (void)context;
    const int efd = ensure_wake_fd(index);
    if (efd < 0) {
        wait_word(context, word, expected, timeout < 50u ? timeout : 50u);
        return;
    }
    uint64_t drain = 0;
    while (read(efd, &drain, sizeof(drain)) > 0) {
    }
    if (__atomic_load_n(word, __ATOMIC_ACQUIRE) != expected) {
        return;
    }
    struct pollfd pfds[1 + HARNESS_MAX_WATCHES];
    nfds_t n = 0;
    pfds[n].fd = efd;
    pfds[n].events = POLLIN;
    pfds[n].revents = 0;
    ++n;
    for (uint32_t i = 0; i < count && n < 1 + HARNESS_MAX_WATCHES; ++i) {
        const long w = watches[i];
        if (w >= 0 && w < HARNESS_MAX_WATCHES && g_watches[w].in_use) {
            pfds[n].fd = g_watches[w].fd;
            pfds[n].events = POLLIN;
            pfds[n].revents = 0;
            ++n;
        }
    }
    const int wait_ms = timeout == SXW_INFINITE ? -1 : (timeout > (uint32_t)INT_MAX ? INT_MAX : (int)timeout);
    (void)poll(pfds, n, wait_ms);
}

static uint32_t milliseconds(void *context) {
    (void)context;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u);
}

/* The process ends here, from whichever thread ended it. */
static __attribute__((noreturn)) void finish_process(void) {
    (void)sxw_services_flush_registry(&g_services);
    fprintf(stderr, "win32: exit status 0x%08x\n", g_services.exit_status);
    fflush(stderr);
    _exit((int)(g_services.exit_status & 0xffu));
}

/* A gate state for the calling host thread and the guest thread at index. */
static int prepare_gate(uint32_t index, uint32_t teb) {
    gate_state *g = &sxw_gates[index];
    g->index = index;
    g->teb_selector = TEB_SELECTOR(index);
    g->leave = 0;
    return syscall(SYS_arch_prctl, 0x1003 /* ARCH_GET_FS */, &g->host_fsbase) == 0 && set_teb_segment(index, teb) == 0
               ? 0
               : 1;
}

static void enter_guest(void *context, uint32_t index, uint32_t entry, uint32_t esp) {
    (void)context;
    if (prepare_gate(index, g_services.threads[index].teb) != 0) {
        fprintf(stderr, "win32: cannot set up the gate for a thread\n");
        _exit(126);
    }
    put32((uint8_t *)(uintptr_t)esp, TRAMPOLINE + TRAMPOLINE_BACK32);
    sxw_gate_enter(entry, esp, &sxw_gates[index]);
}

static void *host_thread(void *argument) {
    const uint32_t index = (uint32_t)(uintptr_t)argument;
    if (sxw_thread_main(&g_services, index, enter_guest, NULL)) {
        finish_process();
    }
    return NULL;
}

static int start_thread(void *context, uint32_t index) {
    (void)context;
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    const int failed = pthread_create(&thread, &attributes, host_thread, (void *)(uintptr_t)index);
    pthread_attr_destroy(&attributes);
    return failed != 0;
}

static const sxw_thread_platform g_thread_platform = {
    .start = start_thread,
    .wait_word = wait_word,
    .wake_word = wake_word,
    .wait_watches = wait_watches,
    .wake_thread = wake_thread,
    .milliseconds = milliseconds,
};

/* The folders the font services list (--fonts, up to four), by default the
 * faces /system/fonts holds on SavanXP, from the source tree. */
static const char *g_font_dirs[5];
static int g_font_dir_count;
static const char *const k_default_font_dirs[] = {SXW_HARNESS_FONT_DIRS, 0};

static void usage(void) {
    fprintf(stderr, "usage: win32-harness [--dlls DIR] [--registry FILE] [--clipboard FILE] [--time SECONDS] "
                    "[--input SCRIPT] [--fonts DIR]... [--tz SPEC] [--rtc utc|local] program.exe [arguments...]\n");
    exit(2);
}

/* The arguments as a command-line tail: each quoted when it holds a blank
 * or is empty, which is what a program splitting it gets back. */
static void join_arguments(char **arguments, int count, char *out, size_t capacity) {
    size_t n = 0;
    out[0] = 0;
    for (int i = 0; i < count; ++i) {
        int quote = arguments[i][0] == 0 || strpbrk(arguments[i], " \t") != NULL;
        size_t need = strlen(arguments[i]) + (quote ? 2u : 0u) + (i != 0 ? 1u : 0u);
        if (n + need + 1u > capacity) {
            break;
        }
        n += (size_t)snprintf(out + n, capacity - n, "%s%s%s%s", i != 0 ? " " : "", quote ? "\"" : "",
                              arguments[i], quote ? "\"" : "");
    }
}

/* The profile folder, for SHGetSpecialFolderPathW: the folder the
 * registry file is in, so that a test's documents stay in its scratch
 * folder. None without --registry. */
static char g_profile[PATH_MAX];

static void load_registry(void) {
    sxw_reg_init(&g_registry);
    if (g_registry_path == NULL) {
        return;
    }
    char folder[PATH_MAX];
    snprintf(folder, sizeof(folder), "%s", g_registry_path);
    char *slash = strrchr(folder, '/');
    if (slash != NULL) {
        *slash = 0;
    } else {
        snprintf(folder, sizeof(folder), ".");
    }
    if (realpath(folder[0] != 0 ? folder : "/", g_profile) != NULL) {
        g_services.profile = g_profile;
    }
    file_buffer file;
    if (read_whole(g_registry_path, &file) == 0) {
        if (sxw_reg_parse(&g_registry, (const char *)file.data, file.size) != 0) {
            fprintf(stderr, "win32: %s is not a registry file; starting empty\n", g_registry_path);
        }
        free(file.data);
    }
    g_services.save_registry = save_registry_file;
}

int main(int argc, char **argv) {
    const char *exe = NULL;
    static char tail[2048];
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--dlls") == 0 && i + 1 < argc) {
            g_dll_dir = argv[++i];
        } else if (strcmp(argv[i], "--registry") == 0 && i + 1 < argc) {
            g_registry_path = argv[++i];
        } else if (strcmp(argv[i], "--clipboard") == 0 && i + 1 < argc) {
            g_clip_path = argv[++i];
        } else if (strcmp(argv[i], "--relocate") == 0) {
            g_relocate = 1;
        } else if (strcmp(argv[i], "--time") == 0 && i + 1 < argc) {
            g_services.fixed_time = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            g_script_path = argv[++i];
        } else if (strcmp(argv[i], "--fonts") == 0 && i + 1 < argc && g_font_dir_count < 4) {
            g_font_dirs[g_font_dir_count++] = argv[++i];
        } else if (strcmp(argv[i], "--tz") == 0 && i + 1 < argc) {
            snprintf(g_tz, sizeof(g_tz), "%s", argv[++i]);
            g_tz_explicit = 1;
        } else if (strcmp(argv[i], "--rtc") == 0 && i + 1 < argc) {
            const char *mode = argv[++i];
            if (strcmp(mode, "utc") == 0) {
                g_rtc_is_utc = 1;
            } else if (strcmp(mode, "local") == 0) {
                g_rtc_is_utc = 0;
            } else {
                usage();
            }
        } else if (argv[i][0] != '-') {
            exe = argv[i];
            join_arguments(argv + i + 1, argc - i - 1, tail, sizeof(tail));
            break;
        } else {
            usage();
        }
    }
    clip_load();
    if (exe == NULL) {
        usage();
    }
    g_services.font_directories = g_font_dir_count > 0 ? g_font_dirs : k_default_font_dirs;
    if (!g_tz_explicit) {
        const char *env_tz = getenv("TZ");
        struct tzrule env_rule;
        if (env_tz != NULL && tzrule_parse(env_tz, &env_rule) == 0) {
            snprintf(g_tz, sizeof(g_tz), "%s", env_tz);
        }
    }
    load_registry();
    sxw_reg_set_rtc_mode(&g_registry, g_rtc_is_utc);
    clock_gettime(CLOCK_MONOTONIC, &g_started);
    if (g_script_path != NULL && (g_script = fopen(g_script_path, "r")) == NULL) {
        fprintf(stderr, "win32: cannot read %s\n", g_script_path);
        return 2;
    }
    const char *slash = strrchr(exe, '/');
    if (slash == NULL) {
        snprintf(g_exe_dir, sizeof(g_exe_dir), ".");
    } else {
        snprintf(g_exe_dir, sizeof(g_exe_dir), "%.*s", (int)(slash - exe), exe);
    }

    if (build_trampoline() != 0) {
        fprintf(stderr, "win32: cannot set up the gate\n");
        return 126;
    }

    sxw_platform platform = {
        .context = NULL,
        .guest_low = g_relocate ? 0x500000u : 0x10000u,
        .map = platform_map,
        .protect = platform_protect,
        .unmap = platform_unmap,
        .open_image = platform_open,
        .close_image = platform_close,
        .gate = TRAMPOLINE + TRAMPOLINE_SERVICE32,
    };
    if (sxw_load(&g_process, &platform, exe, tail) != 0) {
        fprintf(stderr, "win32: %s\n", g_process.diagnostic);
        if (g_live_bytes != 0 || g_open_files != 0) {
            fprintf(stderr, "win32: failed load left %llu bytes mapped and %d files open\n",
                    (unsigned long long)g_live_bytes, g_open_files);
            return 124;
        }
        fprintf(stderr, "win32: exit status 0x%08x\n", g_process.status);
        return (int)(g_process.status & 0xffu);
    }
    if (g_open_files != 0) {
        fprintf(stderr, "win32: %d files left open after the load\n", g_open_files);
        return 124;
    }
    if (prepare_gate(0, g_process.teb) != 0) {
        fprintf(stderr, "win32: modify_ldt failed\n");
        return 126;
    }

    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = on_fault;
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    sigaction(SIGILL, &action, NULL);
    sigaction(SIGFPE, &action, NULL);

    /* ntdll!SxwProcessStart(start block), returning to back32. */
    uint32_t esp = g_process.stack_top - 16u;
    put32((uint8_t *)(uintptr_t)esp, TRAMPOLINE + TRAMPOLINE_BACK32);
    put32((uint8_t *)(uintptr_t)(esp + 4u), g_process.start_block);
    g_services.thread_platform = &g_thread_platform;
    sxw_services_start(&g_services);
    uint32_t returned = sxw_gate_enter(g_process.start_entry, esp, &sxw_gates[0]);
    if (!g_services.exit_requested) {
        if (g_services.threads[0].leaving) {
            /* The first thread ended and others run on. */
            sxw_turn_give(&g_services);
            pthread_exit(NULL);
        }
        fprintf(stderr, "win32: SxwProcessStart returned 0x%08x without exiting\n", returned);
        return 125;
    }
    (void)sxw_services_flush_registry(&g_services);
    fprintf(stderr, "win32: exit status 0x%08x\n", g_services.exit_status);
    fflush(stderr);
    _exit((int)(g_services.exit_status & 0xffu));
}
