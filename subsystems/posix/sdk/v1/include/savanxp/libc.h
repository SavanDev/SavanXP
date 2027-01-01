#pragma once

#include <stddef.h>
#include <stdint.h>

#include "savanxp/syscall.h"
#include "sxgfx/pixels.h"
#include "savanxp/wm_protocol.h"
#include "savanxp/gfx2d.h"
#include "savanxp/audio.h"

long savanxp_read(int fd, void* buffer, size_t count);
long savanxp_write(int fd, const void* buffer, size_t count);
long savanxp_open(const char* path);
long savanxp_open_mode(const char* path, unsigned long flags);
/* OPEN that creates with `permissions` (07777 bits, umask already applied). */
long savanxp_open_create(const char* path, unsigned long flags, unsigned long permissions);
long savanxp_close(int fd);
long savanxp_readdir(int fd, char* buffer, size_t count);
long spawn(const char* path, const char* const* argv, int argc);
long spawn_fd(const char* path, const char* const* argv, int argc, int stdin_fd, int stdout_fd);
long spawn_fds(const char* path, const char* const* argv, int argc, int stdin_fd, int stdout_fd, int stderr_fd);
long exec(const char* path, const char* const* argv, int argc);
/* Runs `path` with the system's rights once the user says yes on the
 * elevation prompt (docs/kernel/USERS_AND_PERMISSIONS.md#elevation). The
 * program is the broker's child, run as the same person acting as the
 * system. Returns its pid, -SAVANXP_EACCES if the user said no, or -errno
 * (-SAVANXP_ENOENT with no broker or no session to ask in). With
 * `exit_status`, waits for it to end and stores its exit status there. A
 * caller that already acts as the system is not asked. */
long elevate(const char* path, const char* const* argv, int argc, int* exit_status);
long savanxp_pipe(int fds[2]);
long savanxp_dup(int fd);
long savanxp_dup2(int oldfd, int newfd);
long seek(int fd, long offset, int whence);
long savanxp_unlink(const char* path);
long savanxp_mkdir(const char* path);
long savanxp_mkdir_mode(const char* path, unsigned long permissions);
/* docs/kernel/USERS_AND_PERMISSIONS.md: whom the caller acts as, lowering it,
 * and access(2) by the real uid. */
long savanxp_get_identity(struct savanxp_identity* out);
long savanxp_set_identity(unsigned long field, unsigned long value);
long savanxp_access(const char* path, unsigned long want);
/* The caller's profile (docs/kernel/USERS_AND_PERMISSIONS.md): /users/<name>
 * for the person, by the real uid, so an elevated program finds the same one;
 * "/" for the system. getenv("HOME") says the same. */
const char* savanxp_profile_dir(void);
/* Where the caller keeps the settings file `name` (a bare file name): in its
 * profile's Settings folder, made if missing; the system's stay loose at the
 * root. A copy loose in the profile, from before the folder, is moved in.
 * For reading (for_write 0), when there is none and the root still has the
 * one from before profiles, that one, so an existing image keeps its
 * settings until the first save. 0 or -errno. */
#define SAVANXP_SETTINGS_DIR "Settings"
int savanxp_settings_path(const char* name, int for_write, char* out, size_t capacity);
long savanxp_chmod(const char* path, unsigned long permissions);
long savanxp_chown(const char* path, unsigned long uid, unsigned long gid);
long savanxp_fchmod(int fd, unsigned long permissions);
/* The modification time of an open file or directory, seconds since 1970
 * UTC (SAVANXP_SYS_FUTIMES). 0 or -errno. */
long savanxp_futimes(int fd, unsigned long long mtime);
/* A read or a write at `offset`, the descriptor's own offset untouched
 * (SAVANXP_SYS_PREAD, PWRITE). The bytes moved, or -errno. */
long savanxp_pread(int fd, void* buffer, unsigned long count, long long offset);
long savanxp_pwrite(int fd, const void* buffer, unsigned long count, long long offset);
/* Symbolic links: the target (no terminator; its length), a new link, and
 * stat of a link itself. 0 or a length, or -errno. */
long savanxp_readlink(const char* path, char* buffer, unsigned long capacity);
long savanxp_symlink(const char* target, const char* path);
long savanxp_rmdir(const char* path);
long savanxp_truncate(const char* path, unsigned long size);
long savanxp_rename(const char* old_path, const char* new_path);
long savanxp_rename_noreplace(const char* old_path, const char* new_path);
long savanxp_fcntl(int fd, unsigned long command, unsigned long value);
long savanxp_ioctl(int fd, unsigned long request, unsigned long arg);
long savanxp_poll(struct savanxp_pollfd* fds, unsigned long count, long timeout_ms);
long savanxp_socket(unsigned long domain, unsigned long type, unsigned long protocol);
long savanxp_bind(int fd, const struct savanxp_sockaddr_in* address);
long savanxp_sendto(int fd, const void* buffer, size_t count, const struct savanxp_sockaddr_in* address);
long savanxp_recvfrom(int fd, void* buffer, size_t count, struct savanxp_sockaddr_in* address, unsigned long timeout_ms);
long savanxp_connect(int fd, const struct savanxp_sockaddr_in* address, unsigned long timeout_ms);
long savanxp_setsockopt(int fd, unsigned long option, unsigned long value);
long savanxp_waitpid(int pid, int* status);
long savanxp_fork(void);
long savanxp_kill(int pid, int signal_number);
long event_create(unsigned long flags);
long event_set(int handle);
long event_reset(int handle);
long dir_watch_open(const char* path, unsigned long mask, unsigned long flags);
long dir_watch_reset(int handle);
long wait_one(int handle, long timeout_ms);
long wait_many(const int* handles, unsigned long count, unsigned long flags, long timeout_ms);
long timer_create(unsigned long flags);
long timer_set(int handle, unsigned long due_ms, unsigned long period_ms);
long timer_cancel(int handle);
const char* savanxp_interpreter_path(void);
/* Direccion de la cabecera ELF de la imagen principal. El kernel la pasa en r8
 * y crt0 la guarda antes de la primera llamada. Un cargador de librerias la
 * necesita: la base de la imagen no se puede adivinar recorriendo paginas,
 * porque un PT_LOAD puede dejar paginas sin mapear entre dos segmentos. */
extern unsigned long sx_image_base;
long section_create(unsigned long size, unsigned long flags);
long section_open(int handle, unsigned long flags);
long section_open_range(int handle, unsigned long offset, unsigned long length, unsigned long flags);
void* map_view(int handle, unsigned long flags);
void* map_view_at(int handle, unsigned long base, unsigned long flags);
long unmap_view(void* base);
/* A new access for the whole view at base, up to the one it was mapped with:
 * SAVANXP_SECTION_READ, _WRITE, _EXEC; never writable and executable. */
long protect_view(void* base, unsigned long flags);

/* The heap's page source (docs/userland/NATIVE_HEAP.md): where malloc gets
 * the arenas it grows by, and gives them back. The runtime's definitions are
 * weak and use the calls above; a runtime for another subsystem (a native
 * program, which has no POSIX calls) defines its own with the same contract.
 * map: `bytes` (a multiple of 4 KiB) of zeroed, private, read-write memory, or
 * 0. unmap: what one map returned, with the same `bytes`. */
void* sx_heap_pages_map(size_t bytes);
void sx_heap_pages_unmap(void* base, size_t bytes);
/* How exit() ends the process, the same way: weak and POSIX in the runtime,
 * SXN_SYS_EXIT in the native one. Never returns. */
void sx_process_exit(int code) __attribute__((noreturn));
/* Where the shared-library loader's lines go: one line, `length` bytes, line
 * break included. The loader calls no C library and no subsystem's calls of
 * its own to say why a library did not load, or which version stood in for
 * the one asked; the runtime does it in its terms, and the line always reaches
 * the system log. Weak and POSIX in the runtime (standard error, and the
 * system log when standard error is not the console), the system log in the
 * native one. */
void sx_loader_report(const char* text, unsigned long length);
/* What the C library's clocks, sleeps, randomness and identity stand on, the
 * same way: weak and POSIX in the runtime, the native calls in SUN's, so
 * time(), gettimeofday(), clock_gettime(), nanosleep(), getentropy(),
 * getrandom(), getpid() and getuid() mean the same in both subsystems.
 * epoch: seconds since 1970 UTC, 0 when the machine has no date. epoch_ns:
 * the same date in nanoseconds, from the kernel's one clock
 * (SXN_SYS_SYSTEM_TIME_NS, a native call in both runtimes), which time(),
 * gettimeofday() and CLOCK_REALTIME read. monotonic: nanoseconds since boot.
 * sleep: 0 or -1. entropy: the bytes written (at most 4096) or a negative
 * SAVANXP_E* code. pid: the process id. identity: 0 or a negative code. */
unsigned long long sx_clock_epoch_seconds(void);
unsigned long long sx_clock_epoch_ns(void);
unsigned long long sx_clock_monotonic_ns(void);
int sx_clock_sleep_ms(unsigned long milliseconds);
long sx_entropy_fill(void* buffer, unsigned long length);
long sx_process_id(void);
long sx_identity_query(struct savanxp_identity* out);
/* Deja una seccion, evento, semaforo o timer en la cola de handles del pipe;
 * `pipe_fd` es el extremo de escritura. -SAVANXP_EAGAIN con la cola llena. */
long pipe_send_handle(int pipe_fd, int handle);
/* Saca el siguiente handle de la cola como un fd nuevo; `pipe_fd` es el
 * extremo de lectura. Nunca bloquea: -SAVANXP_EAGAIN si no hay ninguno. */
long pipe_receive_handle(int pipe_fd);
long semaphore_create(long initial_count, long max_count);
long semaphore_release(int handle, unsigned long release_count);
long yield(void);
long sleep_ms(unsigned long milliseconds);
unsigned long uptime_ms(void);
/* Nanosegundos desde el boot. Devuelve 0 si el TSC no llego a calibrarse; el
 * llamador que mida intervalos tiene que tratar el 0 como "sin reloj". */
unsigned long long monotonic_ns(void);
long clear_screen(void);
long proc_info(unsigned long index, struct savanxp_process_info* info);
long system_info(struct savanxp_system_info* info);
long realtime(struct savanxp_realtime* value);
long set_realtime(const struct savanxp_realtime* value);
long savanxp_sync(void);
long savanxp_fsync(int fd);
long savanxp_set_file_size(int fd, long length);
/* The kernel's cryptographic generator (docs/kernel/RANDOM.md): bytes, or
 * -EAGAIN while it is not seeded; and its state. getrandom(2) and
 * getentropy(3) are the POSIX faces of the first. */
long savanxp_getrandom(void* buffer, unsigned long length, unsigned flags);
long random_status(struct savanxp_random_status* status);
/* Whether the date can be believed (docs/kernel/TIME.md). 0 or -EINVAL. */
long clock_status(struct savanxp_clock_status* status);
long timezone_get(struct savanxp_timezone* tz);
long timezone_set(const struct savanxp_timezone* tz);
/* The index-th storage device and where it is mounted
 * (docs/userland/DISK_MANAGEMENT.md): 1 when written, 0 past the last one. */
long storage_snapshot(unsigned long index, struct savanxp_storage_device* device);
/* The hardware inventory (docs/kernel/DEVICE_INVENTORY.md), parents first:
 * how many instances there are; at most `count` written. */
long device_snapshot(struct savanxp_device_info* devices, unsigned long count);
/* Informe de consistencia del volumen SxFS montado. Solo lectura: no repara y
 * no modifica nada. Negativo si el volumen no esta disponible. */
long fscheck(struct savanxp_fscheck_report* report);
long mouse_open(void);
int mouse_poll_event(int fd, struct savanxp_mouse_event* event);
/* A duplicate of the WM's event pipe, to read the pointer with
 * gfx_poll_pointer. Connects to the WM if the process has not yet; negative if
 * it cannot. Keyboard and pointer share the pipe: whatever one of the two poll
 * functions reads that is not its own is kept for the other. */
long gfx_pointer_open(void);
int gfx_poll_pointer(int fd, struct savanxp_gui_pointer_event* event);
long audio_open(void);
long audio_get_info(int fd, struct savanxp_audio_info* info);
/* Volumen maestro de /dev/audio0, 0..100 (100 = identidad). Silencio aparte:
 * mutear conserva el nivel. Los setters exigen el fd con escritura, igual que
 * input_set_layout; los getters devuelven el valor como retorno no-negativo.
 * Negativo = -errno en los cuatro. */
long audio_set_volume(int fd, int volume);
long audio_get_volume(int fd);
long audio_set_muted(int fd, int muted);
long audio_get_muted(int fd);
/* The input's gain (0..100), mute, live peaks and whether a capture runs:
 * the POSIX side of sxnaudio_capture_state, _volume and _muted
 * (AUDIO_IOC_CAPTURE_GET_STATE, _SET_VOLUME, _SET_MUTED). 0 or -errno. */
long audio_capture_get_state(int fd, struct savanxp_audio_capture_state* state);
long audio_capture_set_volume(int fd, int volume);
long audio_capture_set_muted(int fd, int muted);
long gpu_open(void);
long gpu_get_info(int fd, struct savanxp_gpu_info* info);
long gpu_acquire(int fd);
long gpu_release(int fd);
long gpu_set_mode(int fd, struct savanxp_gpu_mode* mode);
long input_set_layout(int fd, int layout);
long input_get_layout(int fd);
/* Pointer speed, SAVANXP_POINTER_SPEED_MIN..MAX (DEFAULT = one to one), on an
 * fd of /dev/pointer or /dev/mouse0. Setting needs the fd open for writing.
 * Negative = -errno. SUN: sxn_pointer_speed / sxn_set_pointer_speed. */
long input_set_pointer_speed(int fd, int speed);
long input_get_pointer_speed(int fd);
long gpu_import_section(int fd, struct savanxp_gpu_surface_import* import_request);
long gpu_release_surface(int fd, uint32_t surface_id);
long gpu_present_surface_region(int fd, const struct savanxp_gpu_surface_present* present_request);
long gpu_wait_idle(int fd);
long gpu_get_stats(int fd, struct savanxp_gpu_stats* stats);
long gpu_get_scanouts(int fd, struct savanxp_gpu_scanout_state* state);
long gpu_refresh_scanouts(int fd);
long gpu_get_connector_properties(int fd, struct savanxp_gpu_connector_properties* properties);
long gpu_create_present_event(int fd);
long gpu_create_scanout_event(int fd);
long gpu_set_cursor(int fd, const struct savanxp_gpu_cursor_image* image);
long gpu_move_cursor(int fd, const struct savanxp_gpu_cursor_position* position);
long gpu_get_present_timeline(int fd, struct savanxp_gpu_present_timeline* timeline);
long gpu_wait_present(int fd, struct savanxp_gpu_present_wait* wait_request);
long gpu_present_surface_batch(int fd, const struct savanxp_gpu_surface_present_batch* batch_request);
long gpu_present(int fd, const uint32_t* pixels);
long gpu_present_region(int fd, const uint32_t* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
long savanxp_getpid(void);
long savanxp_stat(const char* path, struct savanxp_stat* info);
long savanxp_fstat(int fd, struct savanxp_stat* info);
/* With ownership and mtime (struct savanxp_stat_ex). */
long savanxp_stat_ex(const char* path, struct savanxp_stat_ex* info);
long savanxp_fstat_ex(int fd, struct savanxp_stat_ex* info);
/* With a 64-bit size (struct savanxp_stat64); the two above answer -EOVERFLOW
 * for a file past 4 GiB - 1. */
long savanxp_stat64(const char* path, struct savanxp_stat64* info);
/* stat of a symbolic link itself (SAVANXP_SYS_LSTAT64). */
long savanxp_lstat64(const char* path, struct savanxp_stat64* info);
long savanxp_fstat64(int fd, struct savanxp_stat64* info);
long savanxp_chdir(const char* path);
long savanxp_getcwd(char* buffer, size_t count);
void exit(int code) __attribute__((noreturn));

struct savanxp_gfx_context {
    int fb_fd;
    /* The WM's event pipe (savanxp/wm_protocol.h): keyboard and pointer. It
     * can go to poll() to sleep until input arrives, but readable does NOT
     * guarantee a key: it may be a pointer event, and then gfx_poll_event
     * returns 0. Only a negative is an error. */
    int input_fd;
    struct savanxp_fb_info info;
    int submit_event_fd;
    /* Composed frames and the close request (the wake event). */
    int wake_event_fd;
    int mode;
    void* mapped_view;
    uint32_t* pixels;
    uint32_t* shared_pixels;
    uint32_t pixels_offset;
    struct savanxp_gpu_client_surface_header* header;
    struct savanxp_gpu_dirty_rect_batch* command_batches;
    uint32_t batch_capacity;
    uint32_t rect_capacity;
    uint32_t notified_width;
    uint32_t notified_height;
    /* Ventana de este contexto dentro del proceso: 0 es la principal, la que
     * abre gfx_open; 1..SAVANXP_WM_MAX_OWNED_WINDOWS son ventanas con dueno
     * abiertas con gfx_window_open. Los eventos del pipe compartido se reparten
     * por este id (docs/desktop/OWNED_WINDOWS.md). */
    uint32_t window_id;
};

/* Power off or restart: init ends the session first -- every application is
 * asked to close and may ask "save changes?" -- and returns as soon as it has
 * accepted. 0, -EBUSY with another shutdown under way. Where init does not
 * serve (the rescue system) /dev/power is used directly, which does not
 * return when it succeeds (docs/kernel/POWER.md#ending-the-session). */
int power_shutdown(void);
int power_reboot(void);

/* The system clipboard (`/dev/clipboard`, docs/desktop/CLIPBOARD.md).
 *
 * Each call opens and closes the device on purpose: copy and paste are
 * isolated gestures, and caching the fd would cost every app a permanent
 * descriptor for something used now and then.
 *
 * The text calls work on the SAVANXP_CLIPBOARD_TEXT format (UTF-8, LF).
 * `clipboard_set_text` replaces every format with that one. `clipboard_get_text`
 * returns the REAL length of the text, not the bytes copied, so a result >=
 * capacity means it was truncated; what was copied is always NUL-terminated. */
int clipboard_set_text(const char *text);
int clipboard_get_text(char *buffer, int capacity);
int clipboard_get_info(struct savanxp_clipboard_info *info);
int clipboard_clear(void);

/* Several formats of the same content at once, a file list that also offers
 * its paths as text for instance. They replace the whole clipboard, or fail
 * and leave it as it was. */
struct clipboard_format {
    const char *name; /* a media type, e.g. SAVANXP_CLIPBOARD_URI_LIST */
    const void *data;
    unsigned int length;
};
int clipboard_set_formats(const struct clipboard_format *formats, int count);
/* Copies up to `capacity` bytes of the format `name` and returns its full
 * length (no NUL is added: the data need not be text); -ENOENT when the
 * clipboard does not hold it. */
int clipboard_get_format(const char *name, void *buffer, int capacity);
/* The name of the format at `index` (0 first, in the order the writer gave
 * them) and its length; -ENOENT past the last one. */
int clipboard_enum_format(int index, char *name, int name_capacity);

/* The same three on `/dev/dragdata`, the store a drag carries its formats in
 * (docs/desktop/DRAG_AND_DROP.md): a source sets them before gfx_drag_start,
 * a target reads them on the drop. */
int dragdata_set_formats(const struct clipboard_format *formats, int count);
int dragdata_get_format(const char *name, void *buffer, int capacity);
int dragdata_enum_format(int index, char *name, int name_capacity);

/* argv[0] as the program was started (0 if unknown), kept by crt0. */
const char* sx_program_path(void);
long gfx_open(struct savanxp_gfx_context* context);
/* gfx_open for the shell: the hello asks for the shell role, which the WM
 * grants only to a process the session manager started. Fails with -EACCES
 * for anybody else. */
long gfx_open_shell(struct savanxp_gfx_context* context);
long gfx_close(struct savanxp_gfx_context* context);
long gfx_acquire(struct savanxp_gfx_context* context);
long gfx_release(struct savanxp_gfx_context* context);
long gfx_present(const struct savanxp_gfx_context* context, const uint32_t* pixels);
long gfx_present_region(const struct savanxp_gfx_context* context, const uint32_t* pixels, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
long gfx_present_rects(const struct savanxp_gfx_context* context, const uint32_t* pixels, const struct sx_rect* rects, size_t rect_count);
int gfx_poll_event(const struct savanxp_gfx_context* context, struct savanxp_input_event* event);
long gfx_apply_resize_event(struct savanxp_gfx_context* context, const struct savanxp_input_event* event);
/* 1 if the WM asked to close the window, or went away. Presenting after that
 * returns -SAVANXP_EPIPE. */
int gfx_should_close(const struct savanxp_gfx_context* context);
/* By default, a close request on the MAIN window (or the WM going away) ends
 * the process at its next poll or present, as DefWindowProc closes a window
 * nobody handles. A program that answers itself -- asks to save, stops its
 * audio first -- calls gfx_handle_close(1) and then watches gfx_should_close;
 * if it never exits, the shell offers to end it as not responding. */
void gfx_handle_close(int handled);
/* Turns down the close the WM asked for on the MAIN window `context`: its
 * user answered Cancel to "save changes?". The WM withdraws the request, so
 * gfx_should_close drops back to 0 and the window is not shown as not
 * responding; a session that was ending is not ended (a cancelled
 * shutdown). 0 or a negative error. */
long gfx_decline_close(const struct savanxp_gfx_context* context);
/* Which close request stands on the MAIN window: the WM counts them, so a
 * program that turned one close down knows the next one when it comes, even
 * if the request never read as dropped between the two. Meaningful only while
 * a close is requested. */
uint32_t gfx_close_request(const struct savanxp_gfx_context* context);
/* Starts a program; it opens its own window by connecting to the WM (protocol
 * v5). The caller does the spawn, the WM is not involved: the new process
 * gets only stdio and is reaped by the runtime once it exits. Returns the pid
 * or a negative error. `context` may be 0. */
long gfx_desktop_launch(const struct savanxp_gfx_context* context, const char* path);
/* `flags` is ignored and kept for source compatibility: a program declares
 * its own launch flags in its .sxe (SXE_TAG_LAUNCH_FLAGS) and sends them to
 * the WM itself. */
long gfx_desktop_launch_ex(const struct savanxp_gfx_context* context, const char* path, uint32_t flags);
/* Like gfx_desktop_launch_ex, passing the program one argument it receives as
 * argv[1] (e.g. the file to open). */
long gfx_desktop_launch_arg(
    const struct savanxp_gfx_context* context,
    const char* path,
    const char* argument,
    uint32_t flags);
/* Like gfx_desktop_launch_arg with up to 8 arguments, argv[1] onwards; an
 * empty or null one is left out. */
long gfx_desktop_launch_args(
    const struct savanxp_gfx_context* context,
    const char* path,
    const char* const* arguments,
    int count,
    uint32_t flags);
/* The shell channels (savanxp/wm_shell_protocol.h) of a process the WM gave the
 * shell role: the pipe its requests go on and the window list section. -1 for
 * any other process, or before it connected. */
int gfx_shell_request_fd(void);
int gfx_shell_window_list_fd(void);
/* The task list as it is now (wm/wm_shell_protocol.h), for a program with no
 * window: the POSIX side of sxnwm_task_list_snapshot. 0, -ENODEV with no WM,
 * or the WM's answer. */
struct savanxp_wm_window_list;
long gfx_task_list_snapshot(struct savanxp_wm_window_list* out);
long gfx_desktop_set_cursor_shape(const struct savanxp_gfx_context* context, uint32_t shape);
/* SetWindowText: a new window title; icon, accent and style stay as published
 * from the program's resources. Titles longer than
 * SAVANXP_WM_LONG_TITLE_CAPACITY - 1 are cut. The POSIX side of
 * sxnwm_set_title. 0, -EINVAL or -EIO. */
/* The POSIX side of sxnwm_settings_changed: a setting every window draws
 * with changed (SAVANXP_WM_SETTINGS_*), already saved; windowd tells every
 * process. From a main window. 0, -EINVAL or the WM's answer. */
long gfx_settings_changed(const struct savanxp_gfx_context* context, uint32_t changed);
/* The SAVANXP_WM_SETTINGS_* the WM announced since the last call, 0 for
 * none; reading clears them. sxgui_app reloads the interface faces and
 * repaints on SAVANXP_WM_SETTINGS_FONTS; a program with its own loop calls
 * it once a turn (the desktop does). */
uint32_t gfx_take_settings_changed(void);
/* Fullscreen at desktop resolution; restores window geometry when disabled. */
long gfx_set_fullscreen(const struct savanxp_gfx_context* context, int enabled);
/* Request relative pointer input while the main window is active. The WM
 * suspends the capture when the window loses focus. */
long gfx_set_pointer_capture(const struct savanxp_gfx_context* context, int enabled);
long gfx_query_pointer(const struct savanxp_gfx_context* context, struct savanxp_wm_desktop_pointer* out);
/* Drag and drop (docs/desktop/DRAG_AND_DROP.md), the POSIX side of
 * sxnwm_drag_start and sxnwm_drag_reply. gfx_drag_start starts a drag from
 * the main window, allowing SAVANXP_DRAG_EFFECT_* (set the formats with
 * dragdata_set_formats first; the WM ignores it unless the left button is
 * held on this process). gfx_poll_window_drag reads the next drag record of
 * a window: ENTER, OVER, LEAVE and DROP as a target, END as the source; 1
 * read, 0 none. gfx_drag_reply answers an ENTER or OVER with the effect the
 * window would take there, 0 for none. */
long gfx_drag_start(const struct savanxp_gfx_context* context, uint32_t effects);
int gfx_poll_window_drag(const struct savanxp_gfx_context* context, struct savanxp_wm_drag_event* event);
long gfx_drag_reply(const struct savanxp_gfx_context* context, uint32_t drag, uint32_t effect);
long gfx_set_title(const struct savanxp_gfx_context* context, const char* title);
/* Pide el tamano de area util que necesita el contenido de la ventana. Es una
 * sugerencia: el WM la recorta y solo la atiende mientras la ventana siga en
 * la geometria con la que se lanzo (ver savanxp/wm_protocol.h). El cambio
 * llega despues, como cualquier resize, por gfx_poll_event/RESIZED. */
long gfx_request_content_size(const struct savanxp_gfx_context* context, uint32_t width, uint32_t height);
/* Espera hasta timeout_ms a que el WM aplique un cambio de tamano y lo vuelca
 * en context->info. Devuelve 1 si llego, 0 si vencio el plazo. Sirve para que
 * una app no muestre un primer frame con el tamano viejo despues de pedir el
 * suyo; el evento RESIZED igual queda consumido, asi que no hace falta
 * volver a aplicarlo. */
long gfx_wait_content_size(struct savanxp_gfx_context* context, unsigned long timeout_ms);
/* Ventanas con dueno (docs/desktop/OWNED_WINDOWS.md). gfx_window_open le pide al WM una
 * ventana de `width` x `height` de area util, con `title`, cuyo dueno es la
 * ventana principal de `owner`; `window_id` la elige el llamador entre 1 y
 * SAVANXP_WM_MAX_OWNED_WINDOWS. Mientras exista, el WM la mantiene arriba de su
 * dueno y no le deja input al dueno. Devuelve 0 con `window` listo para
 * presentar, o negativo si el WM no la creo (un WM que no la soporta vence el
 * plazo con -SAVANXP_EAGAIN): el llamador cae a lo que hacia antes. */
long gfx_window_open(
    const struct savanxp_gfx_context* owner,
    struct savanxp_gfx_context* window,
    uint32_t window_id,
    uint32_t width,
    uint32_t height,
    const char* title);
/* A window with a role (savanxp_wm_window_role): a panel or a popup of the
 * shell. Same id space, events and closing as gfx_window_open. The WM refuses
 * it unless `owner` is the shell's main window. For a panel `height` is the
 * strip's thickness and the WM places it; for a popup `x`,`y` is where it goes
 * on screen. See docs/desktop/DESKTOP_ARCHITECTURE.md#window-roles. */
long gfx_window_open_role(
    const struct savanxp_gfx_context* owner,
    struct savanxp_gfx_context* window,
    uint32_t window_id,
    uint32_t role,
    uint32_t role_flags,
    int32_t x,
    int32_t y,
    uint32_t width,
    uint32_t height);
long gfx_window_close(const struct savanxp_gfx_context* owner, struct savanxp_gfx_context* window);
/* Changes the screen's resolution, from the program's main window. 0 once the
 * mode is on the screen; -EINVAL outside the session's limits, -EIO when the
 * adapter refuses it. Nothing is saved: docs/desktop/DISPLAY_PROPERTIES.md. */
long gfx_set_display_mode(const struct savanxp_gfx_context* context, uint32_t width, uint32_t height);
/* Puntero de la ventana de `context`, sea la principal o una con dueno. Comparte
 * el pipe y el reparto con gfx_poll_event/gfx_poll_pointer. */
int gfx_poll_window_pointer(const struct savanxp_gfx_context* context, struct savanxp_gui_pointer_event* event);
/* Read a captured motion record from the main window without blocking.
 * Returns 1 for an event, 0 while empty, or a negative error. */
int gfx_poll_window_motion(const struct savanxp_gfx_context* context, struct savanxp_gui_pointer_motion* event);
/* Pixel and text primitives are the platform's: sxgfx/pixels.h. */

int result_is_error(long result);
int result_error_code(long result);
const char* error_string(int error_code);
const char* result_error_string(long result);
const char* process_state_string(unsigned long state);
const char* net_status_string(unsigned long status);

size_t strlen(const char* text);
int strcmp(const char* left, const char* right);
int strncmp(const char* left, const char* right, size_t count);
char* strcpy(char* destination, const char* source);
void* memcpy(void* destination, const void* source, size_t count);
void* memset(void* destination, int value, size_t count);

/* Consola. El formateador es uno solo y vive en el runtime POSIX
 * (runtime/posix.c); estos helpers son la cara cruda, orientada a fd.
 *
 * OJO con puts_out: NO agrega salto de linea. Se llamaba `puts` y por eso no
 * se podia tener al mismo tiempo el `puts` estandar, que si lo agrega. */
void putchar_fd(int fd, char character);
void puts_fd(int fd, const char* text);
void puts_err(const char* text);
void puts_out(const char* text);
void printf_fd(int fd, const char* format, ...);
void eprintf(const char* format, ...);

/* Los estandar, con su firma y su semantica de siempre. */
int printf(const char* format, ...);
int puts(const char* text);
int putchar(int character);
