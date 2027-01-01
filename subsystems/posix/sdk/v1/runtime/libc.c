#include "savanxp/libc.h"
#include "savanxp/file_revision.h"
#include "savanxp/volume.h"

#include <stdarg.h>

#include "elevation/elevation_protocol.h"
#include "sxn/sxn.h"
#include "sxn/sxnelevate.h"

static long syscall3(unsigned long number, unsigned long a, unsigned long b, unsigned long c) {
    long result;
    asm volatile("int $0x80" : "=a"(result) : "a"(number), "D"(a), "S"(b), "d"(c) : "memory");
    return result;
}

static long syscall5(unsigned long number, unsigned long a, unsigned long b, unsigned long c, unsigned long d, unsigned long e) {
    register unsigned long r10 asm("r10") = d;
    register unsigned long r8 asm("r8") = e;
    long result;
    asm volatile(
        "int $0x80"
        : "=a"(result)
        : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8)
        : "memory");
    return result;
}

static long syscall2(unsigned long number, unsigned long a, unsigned long b) {
    return syscall3(number, a, b, 0);
}

static long syscall1(unsigned long number, unsigned long a) {
    return syscall3(number, a, 0, 0);
}

static long syscall0(unsigned long number) {
    return syscall3(number, 0, 0, 0);
}

long savanxp_read(int fd, void* buffer, size_t count) {
    return syscall3(SAVANXP_SYS_READ, (unsigned long)fd, (unsigned long)buffer, (unsigned long)count);
}

long savanxp_write(int fd, const void* buffer, size_t count) {
    return syscall3(SAVANXP_SYS_WRITE, (unsigned long)fd, (unsigned long)buffer, (unsigned long)count);
}

long savanxp_open(const char* path) {
    return savanxp_open_mode(path, SAVANXP_OPEN_READ);
}

long savanxp_open_mode(const char* path, unsigned long flags) {
    return syscall2(SAVANXP_SYS_OPEN, (unsigned long)path, flags);
}

long savanxp_open_create(const char* path, unsigned long flags, unsigned long permissions) {
    return syscall3(SAVANXP_SYS_OPEN, (unsigned long)path, flags | SAVANXP_OPEN_MODE, permissions);
}

long savanxp_close(int fd) {
    return syscall1(SAVANXP_SYS_CLOSE, (unsigned long)fd);
}

long savanxp_readdir(int fd, char* buffer, size_t count) {
    return syscall3(SAVANXP_SYS_READDIR, (unsigned long)fd, (unsigned long)buffer, (unsigned long)count);
}

long spawn(const char* path, const char* const* argv, int argc) {
    return syscall3(SAVANXP_SYS_SPAWN, (unsigned long)path, (unsigned long)argv, (unsigned long)argc);
}

long spawn_fd(const char* path, const char* const* argv, int argc, int stdin_fd, int stdout_fd) {
    long saved_stdin = savanxp_dup(0);
    long saved_stdout = savanxp_dup(1);
    long pid = -1;

    if (saved_stdin < 0 || saved_stdout < 0) {
        if (saved_stdin >= 0) {
            savanxp_close((int)saved_stdin);
        }
        if (saved_stdout >= 0) {
            savanxp_close((int)saved_stdout);
        }
        return -1;
    }

    if (savanxp_dup2(stdin_fd, 0) < 0 || savanxp_dup2(stdout_fd, 1) < 0) {
        (void)savanxp_dup2((int)saved_stdin, 0);
        (void)savanxp_dup2((int)saved_stdout, 1);
        savanxp_close((int)saved_stdin);
        savanxp_close((int)saved_stdout);
        return -1;
    }

    pid = spawn(path, argv, argc);
    (void)savanxp_dup2((int)saved_stdin, 0);
    (void)savanxp_dup2((int)saved_stdout, 1);
    savanxp_close((int)saved_stdin);
    savanxp_close((int)saved_stdout);
    return pid;
}

long spawn_fds(const char* path, const char* const* argv, int argc, int stdin_fd, int stdout_fd, int stderr_fd) {
    long saved_stderr = savanxp_dup(2);
    if (saved_stderr < 0) {
        return saved_stderr;
    }
    if (savanxp_dup2(stderr_fd, 2) < 0) {
        savanxp_close((int)saved_stderr);
        return -1;
    }

    long pid = spawn_fd(path, argv, argc, stdin_fd, stdout_fd);
    (void)savanxp_dup2((int)saved_stderr, 2);
    savanxp_close((int)saved_stderr);
    return pid;
}

long exec(const char* path, const char* const* argv, int argc) {
    return syscall3(SAVANXP_SYS_EXEC, (unsigned long)path, (unsigned long)argv, (unsigned long)argc);
}

/* The wire protocol lives once, in sxn/sxnelevate.h: every call it makes is
 * open to POSIX processes too. */
long elevate(const char* path, const char* const* argv, int argc, int* exit_status) {
    return sxn_elevate(path, argv, argc, exit_status);
}

long savanxp_pipe(int fds[2]) {
    return syscall1(SAVANXP_SYS_PIPE, (unsigned long)fds);
}

long savanxp_dup(int fd) {
    return syscall1(SAVANXP_SYS_DUP, (unsigned long)fd);
}

long savanxp_dup2(int oldfd, int newfd) {
    return syscall2(SAVANXP_SYS_DUP2, (unsigned long)oldfd, (unsigned long)newfd);
}

long seek(int fd, long offset, int whence) {
    return syscall3(SAVANXP_SYS_SEEK, (unsigned long)fd, (unsigned long)offset, (unsigned long)whence);
}

long savanxp_unlink(const char* path) {
    return syscall1(SAVANXP_SYS_UNLINK, (unsigned long)path);
}

long savanxp_mkdir(const char* path) {
    return syscall1(SAVANXP_SYS_MKDIR, (unsigned long)path);
}

long savanxp_mkdir_mode(const char* path, unsigned long permissions) {
    return syscall2(SAVANXP_SYS_MKDIR_MODE, (unsigned long)path, permissions);
}

long savanxp_get_identity(struct savanxp_identity* out) {
    return syscall1(SAVANXP_SYS_GET_IDENTITY, (unsigned long)out);
}

long savanxp_set_identity(unsigned long field, unsigned long value) {
    return syscall2(SAVANXP_SYS_SET_IDENTITY, field, value);
}

long savanxp_access(const char* path, unsigned long want) {
    return syscall2(SAVANXP_SYS_ACCESS, (unsigned long)path, want);
}

long savanxp_chmod(const char* path, unsigned long permissions) {
    return syscall2(SAVANXP_SYS_CHMOD, (unsigned long)path, permissions);
}

long savanxp_chown(const char* path, unsigned long uid, unsigned long gid) {
    return syscall3(SAVANXP_SYS_CHOWN, (unsigned long)path, uid, gid);
}

long savanxp_fchmod(int fd, unsigned long permissions) {
    return syscall2(SAVANXP_SYS_FCHMOD, (unsigned long)fd, permissions);
}

long savanxp_readlink(const char* path, char* buffer, unsigned long capacity) {
    return syscall3(SAVANXP_SYS_READLINK, (unsigned long)path, (unsigned long)buffer, capacity);
}

long savanxp_symlink(const char* target, const char* path) {
    return syscall2(SAVANXP_SYS_SYMLINK, (unsigned long)target, (unsigned long)path);
}

long savanxp_lstat64(const char* path, struct savanxp_stat64* info) {
    return syscall2(SAVANXP_SYS_LSTAT64, (unsigned long)path, (unsigned long)info);
}

long savanxp_futimes(int fd, unsigned long long mtime) {
    return syscall2(SAVANXP_SYS_FUTIMES, (unsigned long)fd, (unsigned long)mtime);
}

long savanxp_pread(int fd, void* buffer, unsigned long count, long long offset) {
    return syscall5(SAVANXP_SYS_PREAD, (unsigned long)fd, (unsigned long)buffer, count, (unsigned long)offset, 0);
}

long savanxp_pwrite(int fd, const void* buffer, unsigned long count, long long offset) {
    return syscall5(SAVANXP_SYS_PWRITE, (unsigned long)fd, (unsigned long)buffer, count, (unsigned long)offset, 0);
}

long savanxp_rmdir(const char* path) {
    return syscall1(SAVANXP_SYS_RMDIR, (unsigned long)path);
}

long savanxp_truncate(const char* path, unsigned long size) {
    return syscall2(SAVANXP_SYS_TRUNCATE, (unsigned long)path, size);
}

long savanxp_rename(const char* old_path, const char* new_path) {
    return syscall2(SAVANXP_SYS_RENAME, (unsigned long)old_path, (unsigned long)new_path);
}

long savanxp_rename_noreplace(const char* old_path, const char* new_path) {
    return syscall2(SAVANXP_SYS_RENAME_NOREPLACE, (unsigned long)old_path, (unsigned long)new_path);
}

long savanxp_fcntl(int fd, unsigned long command, unsigned long value) {
    return syscall3(SAVANXP_SYS_FCNTL, (unsigned long)fd, command, value);
}

long savanxp_ioctl(int fd, unsigned long request, unsigned long arg) {
    return syscall3(SAVANXP_SYS_IOCTL, (unsigned long)fd, request, arg);
}

long savanxp_poll(struct savanxp_pollfd* fds, unsigned long count, long timeout_ms) {
    return syscall3(SAVANXP_SYS_POLL, (unsigned long)fds, count, (unsigned long)timeout_ms);
}

long savanxp_socket(unsigned long domain, unsigned long type, unsigned long protocol) {
    return syscall3(SAVANXP_SYS_SOCKET, domain, type, protocol);
}

long savanxp_bind(int fd, const struct savanxp_sockaddr_in* address) {
    return syscall2(SAVANXP_SYS_BIND, (unsigned long)fd, (unsigned long)address);
}

long savanxp_sendto(int fd, const void* buffer, size_t count, const struct savanxp_sockaddr_in* address) {
    return syscall5(SAVANXP_SYS_SENDTO, (unsigned long)fd, (unsigned long)buffer, (unsigned long)count, (unsigned long)address, 0);
}

long savanxp_recvfrom(int fd, void* buffer, size_t count, struct savanxp_sockaddr_in* address, unsigned long timeout_ms) {
    return syscall5(SAVANXP_SYS_RECVFROM, (unsigned long)fd, (unsigned long)buffer, (unsigned long)count, (unsigned long)address, timeout_ms);
}

long savanxp_connect(int fd, const struct savanxp_sockaddr_in* address, unsigned long timeout_ms) {
    return syscall3(SAVANXP_SYS_CONNECT, (unsigned long)fd, (unsigned long)address, timeout_ms);
}

long savanxp_setsockopt(int fd, unsigned long option, unsigned long value) {
    return syscall3(SAVANXP_SYS_SETSOCKOPT, (unsigned long)fd, option, value);
}

long savanxp_waitpid(int pid, int* status) {
    return syscall2(SAVANXP_SYS_WAITPID, (unsigned long)pid, (unsigned long)status);
}

long savanxp_fork(void) {
    return syscall0(SAVANXP_SYS_FORK);
}

long savanxp_kill(int pid, int signal_number) {
    return syscall2(SAVANXP_SYS_KILL, (unsigned long)pid, (unsigned long)signal_number);
}

long event_create(unsigned long flags) {
    return syscall1(SAVANXP_SYS_EVENT_CREATE, flags);
}

long event_set(int handle) {
    return syscall1(SAVANXP_SYS_EVENT_SET, (unsigned long)handle);
}

long event_reset(int handle) {
    return syscall1(SAVANXP_SYS_EVENT_RESET, (unsigned long)handle);
}

long dir_watch_open(const char* path, unsigned long mask, unsigned long flags) {
    return syscall3(SAVANXP_SYS_DIR_WATCH_OPEN, (unsigned long)path, mask, flags);
}

long dir_watch_reset(int handle) {
    return syscall1(SAVANXP_SYS_DIR_WATCH_RESET, (unsigned long)handle);
}

long wait_one(int handle, long timeout_ms) {
    return syscall2(SAVANXP_SYS_WAIT_ONE, (unsigned long)handle, (unsigned long)timeout_ms);
}

long wait_many(const int* handles, unsigned long count, unsigned long flags, long timeout_ms) {
    return syscall5(
        SAVANXP_SYS_WAIT_MANY,
        (unsigned long)handles,
        count,
        flags,
        (unsigned long)timeout_ms,
        0);
}

long timer_create(unsigned long flags) {
    return syscall1(SAVANXP_SYS_TIMER_CREATE, flags);
}

long timer_set(int handle, unsigned long due_ms, unsigned long period_ms) {
    return syscall3(SAVANXP_SYS_TIMER_SET, (unsigned long)handle, due_ms, period_ms);
}

long timer_cancel(int handle) {
    return syscall1(SAVANXP_SYS_TIMER_CANCEL, (unsigned long)handle);
}

/* Ruta del interprete que el kernel copio al stack inicial, o NULL si la imagen
 * no declara PT_INTERP. La escribe crt0 antes de la primera llamada. */
const char* sx_interpreter_path = 0;

/* Direccion de la cabecera ELF de la imagen principal. El kernel la pasa en r8 y
 * crt0 la guarda antes de la primera llamada, igual que la ruta del interprete.
 *
 * Existe para que el cargador no tenga que buscar la base adivinando. Un recorrido
 * hacia atras desde una funcion propia hacia el supuesto origen de la imagen
 * tiene que leer cada pagina del camino, y un PT_LOAD puede dejar paginas sin
 * mapear entre dos segmentos: leerlas es un fallo de pagina, no un cero. */
unsigned long sx_image_base = 0;

const char* savanxp_interpreter_path(void) {
    return sx_interpreter_path;
}

/* El hook del interprete, definido por el programa que enlace el cargador de
 * librerias. Debil: los programas sin dependencias no lo definen y el
 * enlazador lo resuelve en 0. */
extern int sx_run_interpreter(void) __attribute__((weak));

/* Lo que crt0 llama antes de main.
 *
 * La comprobacion va en C a proposito. En ensamblador, preguntar si un simbolo
 * debil esta definido obliga a hacer `movq simbolo(%rip), %rax`, que LEE la
 * memoria en la direccion del simbolo; si no esta definido, esa direccion es
 * cero y el proceso muere en un fallo de pagina antes de llegar a main. El
 * enlazador le da a un simbolo debil indefinido una entrada en el GOT con valor
 * cero, y eso es lo que se consulta aca.
 *
 * Que este sea el unico lugar donde se decide si el interprete corre es lo que
 * hace que sea automatico: un programa no necesita acordarse de llamarlo, y no
 * puede olvidarse. */
/* Set by crt0 right before main. */
long sx_program_argc = 0;
char** sx_program_argv = 0;

const char* sx_program_path(void) {
    return (sx_program_argc > 0 && sx_program_argv != 0) ? sx_program_argv[0] : 0;
}

void sx_tls_init(void);

/* The loader's lines, POSIX side: they always reach the system log. Standard
 * error gets them as before; when it is a character device -- the console --
 * that write is already in the system log, and when it is a pipe or a file it
 * is not, so the line goes to the log as well (SXN_SYS_LOG, the call under
 * syslog). The raw fstat and not isatty: this runs before main and before
 * thread-local storage, so errno does not exist yet. Weak: the native runtime
 * (system/runtime/sxn_runtime.c) defines its own. */
__attribute__((weak)) void sx_loader_report(const char* text, unsigned long length) {
    struct savanxp_stat info = {0, 0};
    (void)savanxp_write(SAVANXP_STDERR_FILENO, text, length);
    if (savanxp_fstat(SAVANXP_STDERR_FILENO, &info) == 0 &&
        (info.st_mode & SAVANXP_S_IFMT) == SAVANXP_S_IFCHR) {
        return;
    }
    char line[SXN_LOG_TEXT_MAX];
    unsigned long used = 0;
    while (used < length && used + 1 < sizeof(line) && text[used] != '\n') {
        line[used] = text[used];
        used++;
    }
    line[used] = '\0';
    (void)sxn_log(line);
}

void sx_start_dynamic(void) {
    if (sx_run_interpreter != 0) {
        const int result = sx_run_interpreter();
        if (result < 0 && result > -100) {
            /* A program left unrelocated cannot say anything useful with printf
             * yet, and the symptom -- null pointers, sections that do not open --
             * says nothing of the cause. The failed step is numbered as in
             * ldso_load. Through the report hook rather than eprintf, so a
             * native program says it too: it has no POSIX write. */
            char line[] = "sx_start_dynamic: the interpreter failed (step 00)\n";
            unsigned long length = sizeof(line) - 1;
            const int step = -result;
            if (step < 10) {
                /* One digit: drop the first and close the line again. */
                line[length - 4] = (char)('0' + step);
                line[length - 3] = ')';
                line[length - 2] = '\n';
                length--;
            } else {
                line[length - 4] = (char)('0' + step / 10);
                line[length - 3] = (char)('0' + step % 10);
            }
            sx_loader_report(line, length);
        }
    }
    /* Thread-local storage after the loader: the executable's TLS image may
     * hold pointers the loader just relocated. */
    sx_tls_init();
}

long section_create(unsigned long size, unsigned long flags) {    return syscall2(SAVANXP_SYS_SECTION_CREATE, size, flags);
}

long section_open(int handle, unsigned long flags) {
    return syscall2(SAVANXP_SYS_SECTION_OPEN, (unsigned long)handle, flags);
}

/* Solo un rango del archivo. Un PT_LOAD es un tramo del archivo, no el archivo
 * entero, asi que mapearlo exige poder quedarse con la parte que corresponde. */
long section_open_range(int handle, unsigned long offset, unsigned long length, unsigned long flags) {
    return syscall5(
        SAVANXP_SYS_SECTION_OPEN_RANGE,
        (unsigned long)handle,
        offset,
        length,
        flags,
        0);
}

void* map_view(int handle, unsigned long flags) {
    return (void*)syscall2(SAVANXP_SYS_MAP_VIEW, (unsigned long)handle, flags);
}

/* Igual que map_view pero con la direccion elegida por el llamador. El
 * cargador la necesita para respetar el p_vaddr de cada PT_LOAD. base tiene que
 * venir alineada a pagina; base == 0 es lo mismo que map_view. */
void* map_view_at(int handle, unsigned long base, unsigned long flags) {
    return (void*)syscall3(SAVANXP_SYS_MAP_VIEW_AT, (unsigned long)handle, base, flags);
}

long unmap_view(void* base) {
    return syscall1(SAVANXP_SYS_UNMAP_VIEW, (unsigned long)base);
}

long protect_view(void* base, unsigned long flags) {
    return syscall2(SAVANXP_SYS_PROTECT_VIEW, (unsigned long)base, flags);
}

long pipe_send_handle(int pipe_fd, int handle) {
    return syscall2(SAVANXP_SYS_PIPE_SEND_HANDLE, (unsigned long)pipe_fd, (unsigned long)handle);
}

long pipe_receive_handle(int pipe_fd) {
    return syscall1(SAVANXP_SYS_PIPE_RECEIVE_HANDLE, (unsigned long)pipe_fd);
}

long semaphore_create(long initial_count, long max_count) {
    return syscall2(SAVANXP_SYS_SEMAPHORE_CREATE, (unsigned long)initial_count, (unsigned long)max_count);
}

long semaphore_release(int handle, unsigned long release_count) {
    return syscall2(SAVANXP_SYS_SEMAPHORE_RELEASE, (unsigned long)handle, release_count);
}

long yield(void) {
    return syscall0(SAVANXP_SYS_YIELD);
}

long sleep_ms(unsigned long milliseconds) {
    return syscall1(SAVANXP_SYS_SLEEP_MS, milliseconds);
}

unsigned long uptime_ms(void) {
    return (unsigned long)syscall0(SAVANXP_SYS_UPTIME_MS);
}

unsigned long long monotonic_ns(void) {
    return (unsigned long long)syscall0(SAVANXP_SYS_MONOTONIC_NS);
}

long clear_screen(void) {
    return syscall0(SAVANXP_SYS_CLEAR);
}

long proc_info(unsigned long index, struct savanxp_process_info* info) {
    return syscall2(SAVANXP_SYS_PROC_INFO, index, (unsigned long)info);
}

long system_info(struct savanxp_system_info* info) {
    return syscall1(SAVANXP_SYS_SYSTEM_INFO, (unsigned long)info);
}

/* The date in nanoseconds (savanxp/libc.h): the native call, which every
 * subsystem's processes may make. Weak like the other clock hooks, though
 * SUN's runtime has nothing different to say. */
__attribute__((weak)) unsigned long long sx_clock_epoch_ns(void) {
    return (unsigned long long)sxn_system_time_ns();
}

long realtime(struct savanxp_realtime* value) {
    return syscall1(SAVANXP_SYS_REALTIME, (unsigned long)value);
}

long set_realtime(const struct savanxp_realtime* value) {
    return syscall1(SAVANXP_SYS_SET_REALTIME, (unsigned long)value);
}

long savanxp_sync(void) {
    return syscall0(SAVANXP_SYS_SYNC);
}

long savanxp_write_if_unchanged(int fd, const void* data, size_t size, uint64_t* revision) {
    return sxn_write_if_unchanged(fd, data, size, revision);
}

long savanxp_file_revision(int fd) {
    return sxn_file_revision(fd);
}

long savanxp_delete_if_unchanged(const char* path, const char* witness, const uint64_t revisions[2]) {
    return sxn_delete_if_unchanged(path, witness, revisions);
}

long savanxp_volume_flags(int fd) {
    struct sxn_volume_info info;
    const long result = sxn_query_volume(fd, &info);
    return result < 0 ? result : (long)info.flags;
}

long savanxp_set_file_size(int fd, long length) {
    return sxn_set_file_size(fd, (uint64_t)length);
}

long savanxp_fsync(int fd) {
    return syscall1(SAVANXP_SYS_FSYNC, (unsigned long)fd);
}

long savanxp_getrandom(void* buffer, unsigned long length, unsigned flags) {
    return syscall3(SAVANXP_SYS_GETRANDOM, (unsigned long)buffer, length, (unsigned long)flags);
}

long random_status(struct savanxp_random_status* status) {
    return syscall1(SAVANXP_SYS_RANDOM_STATUS, (unsigned long)status);
}

long clock_status(struct savanxp_clock_status* status) {
    return syscall1(SAVANXP_SYS_CLOCK_STATUS, (unsigned long)status);
}

long timezone_get(struct savanxp_timezone* tz) {
    return syscall1(SAVANXP_SYS_TIMEZONE_GET, (unsigned long)tz);
}

long timezone_set(const struct savanxp_timezone* tz) {
    return syscall1(SAVANXP_SYS_TIMEZONE_SET, (unsigned long)tz);
}

long storage_snapshot(unsigned long index, struct savanxp_storage_device* device) {
    return syscall3(SAVANXP_SYS_STORAGE_SNAPSHOT, index, (unsigned long)device, sizeof(*device));
}

long device_snapshot(struct savanxp_device_info* devices, unsigned long count) {
    return syscall3(SAVANXP_SYS_DEVICE_SNAPSHOT, (unsigned long)devices, count, sizeof(*devices));
}

long fscheck(struct savanxp_fscheck_report* report) {
    return syscall1(SAVANXP_SYS_FSCHECK, (unsigned long)report);
}

/* El mouse crudo del kernel. Una app con ventana recibe el puntero del WM por
 * gfx_pointer_open/gfx_poll_pointer, ya en coordenadas de su superficie. */
long mouse_open(void) {
    return savanxp_open_mode("/dev/mouse0", SAVANXP_OPEN_READ);
}

int mouse_poll_event(int fd, struct savanxp_mouse_event* event) {
    struct savanxp_pollfd pollfd = {
        .fd = fd,
        .events = SAVANXP_POLLIN | SAVANXP_POLLHUP,
        .revents = 0,
    };
    if (fd < 0 || event == 0) {
        return -SAVANXP_EINVAL;
    }
    if (savanxp_poll(&pollfd, 1, 0) <= 0 || (pollfd.revents & SAVANXP_POLLIN) == 0) {
        return 0;
    }
    {
        const long result = savanxp_read(fd, event, sizeof(*event));
        if (result < 0) {
            return (int)result;
        }
        if (result != (long)sizeof(*event)) {
            return 0;
        }
    }
    return 1;
}

long audio_open(void) {
    /* READ|WRITE: /dev/audio0 es duplex (playback por write(), captura por
     * read()), con un dueno de sesion independiente para cada direccion en
     * audio_device.cpp. Antes solo pedia WRITE y read() volvia EBADF desde la
     * capa generica de fd, sin llegar siquiera al driver. */
    return savanxp_open_mode("/dev/audio0", SAVANXP_OPEN_READ | SAVANXP_OPEN_WRITE);
}

long audio_get_info(int fd, struct savanxp_audio_info* info) {
    return savanxp_ioctl(fd, AUDIO_IOC_GET_INFO, (unsigned long)info);
}

long audio_set_volume(int fd, int volume) {
    return savanxp_ioctl(fd, AUDIO_IOC_SET_VOLUME, (unsigned long)volume);
}

long audio_get_volume(int fd) {
    return savanxp_ioctl(fd, AUDIO_IOC_GET_VOLUME, 0);
}

long audio_set_muted(int fd, int muted) {
    return savanxp_ioctl(fd, AUDIO_IOC_SET_MUTED, (unsigned long)muted);
}

long audio_get_muted(int fd) {
    return savanxp_ioctl(fd, AUDIO_IOC_GET_MUTED, 0);
}

long audio_capture_get_state(int fd, struct savanxp_audio_capture_state* state) {
    long result;

    if (state == 0) {
        return -SAVANXP_EINVAL;
    }
    result = savanxp_ioctl(fd, AUDIO_IOC_CAPTURE_GET_STATE, (unsigned long)state);
    if (result < 0) {
        return result;
    }
    return state->volume <= 100u && state->muted <= 1u && state->active <= 1u ? 0 : -SAVANXP_EIO;
}

long audio_capture_set_volume(int fd, int volume) {
    if (volume < 0 || volume > 100) {
        return -SAVANXP_EINVAL;
    }
    return savanxp_ioctl(fd, AUDIO_IOC_CAPTURE_SET_VOLUME, (unsigned long)volume);
}

long audio_capture_set_muted(int fd, int muted) {
    if (muted < 0 || muted > 1) {
        return -SAVANXP_EINVAL;
    }
    return savanxp_ioctl(fd, AUDIO_IOC_CAPTURE_SET_MUTED, (unsigned long)muted);
}

/* Both go through init, which ends the session first, and fall back to
 * /dev/power where init does not serve (sxn_request_shutdown). */
int power_shutdown(void) {
    return (int)sxn_request_shutdown(SAVANXP_SHUTDOWN_POWER_OFF);
}

int power_reboot(void) {
    return (int)sxn_request_shutdown(SAVANXP_SHUTDOWN_REBOOT);
}

int clipboard_clear(void);

static long clipboard_open(unsigned int mode) {
    return savanxp_open_mode("/dev/clipboard", mode);
}

int clipboard_set_text(const char* text) {
    if (text == 0) {
        return -(int)SAVANXP_EINVAL;
    }
    int length = 0;
    while (text[length] != '\0') {
        length += 1;
    }
    /* Copiar la cadena vacia significa vaciar el portapapeles, pero no se puede
     * expresar con un write: write_handle corta en count == 0 antes de llegar
     * al device (kernel/process.cpp), asi que el pedido no llegaria nunca. El
     * ioctl dice lo mismo y ademas lo dice explicito. */
    if (length == 0) {
        return clipboard_clear();
    }

    long fd = clipboard_open(SAVANXP_OPEN_WRITE);
    if (fd < 0) {
        return (int)fd;
    }
    /* Un write reemplaza el contenido entero, asi que no hace falta limpiar
     * antes: es un valor, no un append. */
    long written = savanxp_write((int)fd, text, (unsigned long)length);
    savanxp_close((int)fd);
    if (written < 0) {
        return (int)written;
    }
    return written == length ? 0 : -(int)SAVANXP_EIO;
}

int clipboard_get_info(struct savanxp_clipboard_info* info) {
    if (info == 0) {
        return -(int)SAVANXP_EINVAL;
    }
    long fd = clipboard_open(SAVANXP_OPEN_READ);
    if (fd < 0) {
        return (int)fd;
    }
    long result = savanxp_ioctl((int)fd, CLIP_IOC_GET_INFO, (unsigned long)info);
    savanxp_close((int)fd);
    return (int)result;
}

int clipboard_get_text(char* buffer, int capacity) {
    if (buffer == 0 || capacity <= 0) {
        return -(int)SAVANXP_EINVAL;
    }
    buffer[0] = '\0';

    long fd = clipboard_open(SAVANXP_OPEN_READ);
    if (fd < 0) {
        return (int)fd;
    }

    /* El largo real se pide antes de leer para poder informar truncamiento: el
     * read solo devuelve lo que entro en el buffer y no distingue "eso era
     * todo" de "habia mas". */
    struct savanxp_clipboard_info info;
    long result = savanxp_ioctl((int)fd, CLIP_IOC_GET_INFO, (unsigned long)&info);
    if (result < 0) {
        savanxp_close((int)fd);
        return (int)result;
    }

    long copied = savanxp_read((int)fd, buffer, (unsigned long)(capacity - 1));
    savanxp_close((int)fd);
    if (copied < 0) {
        return (int)copied;
    }
    buffer[copied] = '\0';
    return (int)info.length;
}

int clipboard_clear(void) {
    long fd = clipboard_open(SAVANXP_OPEN_WRITE);
    if (fd < 0) {
        return (int)fd;
    }
    long result = savanxp_ioctl((int)fd, CLIP_IOC_CLEAR, 0);
    savanxp_close((int)fd);
    return (int)result;
}

static int clipboard_copy_name(char *field, const char *name) {
    int length = 0;
    while (name[length] != '\0') {
        if (length + 1 >= (int)SAVANXP_CLIPBOARD_NAME_CAPACITY) {
            return 0;
        }
        field[length] = name[length];
        length += 1;
    }
    field[length] = '\0';
    return length != 0;
}

/* The format calls, on the clipboard or on the drag's store: the same set of
 * formats behind two device nodes (docs/desktop/DRAG_AND_DROP.md). */
static int store_set_formats(const char* path, const struct clipboard_format* formats, int count) {
    if (formats == 0 || count <= 0 || count > (int)SAVANXP_CLIPBOARD_MAX_FORMATS) {
        return -(int)SAVANXP_EINVAL;
    }
    struct savanxp_clipboard_entry entries[SAVANXP_CLIPBOARD_MAX_FORMATS];
    memset(entries, 0, sizeof(entries));
    for (int index = 0; index < count; ++index) {
        if (formats[index].name == 0 || (formats[index].data == 0 && formats[index].length != 0) ||
            !clipboard_copy_name(entries[index].name, formats[index].name)) {
            return -(int)SAVANXP_EINVAL;
        }
        entries[index].data = (uint64_t)(uintptr_t)formats[index].data;
        entries[index].length = formats[index].length;
    }
    struct savanxp_clipboard_set request;
    memset(&request, 0, sizeof(request));
    request.entries = (uint64_t)(uintptr_t)entries;
    request.count = (uint32_t)count;

    long fd = savanxp_open_mode(path, SAVANXP_OPEN_WRITE);
    if (fd < 0) {
        return (int)fd;
    }
    long result = savanxp_ioctl((int)fd, CLIP_IOC_SET_FORMATS, (unsigned long)&request);
    savanxp_close((int)fd);
    return (int)result;
}

static int store_get_format(const char* path, const char* name, void* buffer, int capacity) {
    if (name == 0 || capacity < 0 || (buffer == 0 && capacity != 0)) {
        return -(int)SAVANXP_EINVAL;
    }
    struct savanxp_clipboard_get request;
    memset(&request, 0, sizeof(request));
    if (!clipboard_copy_name(request.name, name)) {
        return -(int)SAVANXP_EINVAL;
    }
    request.buffer = (uint64_t)(uintptr_t)buffer;
    request.capacity = (uint32_t)capacity;

    long fd = savanxp_open_mode(path, SAVANXP_OPEN_READ);
    if (fd < 0) {
        return (int)fd;
    }
    long result = savanxp_ioctl((int)fd, CLIP_IOC_GET_FORMAT, (unsigned long)&request);
    savanxp_close((int)fd);
    return result < 0 ? (int)result : (int)request.length;
}

static int store_enum_format(const char* path, int index, char* name, int name_capacity) {
    if (index < 0 || name == 0 || name_capacity <= 0) {
        return -(int)SAVANXP_EINVAL;
    }
    struct savanxp_clipboard_format_info request;
    memset(&request, 0, sizeof(request));
    request.index = (uint32_t)index;

    long fd = savanxp_open_mode(path, SAVANXP_OPEN_READ);
    if (fd < 0) {
        return (int)fd;
    }
    long result = savanxp_ioctl((int)fd, CLIP_IOC_ENUM_FORMAT, (unsigned long)&request);
    savanxp_close((int)fd);
    if (result < 0) {
        return (int)result;
    }
    int length = 0;
    while (request.name[length] != '\0' && length + 1 < name_capacity) {
        name[length] = request.name[length];
        length += 1;
    }
    name[length] = '\0';
    return (int)request.length;
}

int clipboard_set_formats(const struct clipboard_format* formats, int count) {
    return store_set_formats("/dev/clipboard", formats, count);
}

int clipboard_get_format(const char* name, void* buffer, int capacity) {
    return store_get_format("/dev/clipboard", name, buffer, capacity);
}

int clipboard_enum_format(int index, char* name, int name_capacity) {
    return store_enum_format("/dev/clipboard", index, name, name_capacity);
}

int dragdata_set_formats(const struct clipboard_format* formats, int count) {
    return store_set_formats("/dev/dragdata", formats, count);
}

int dragdata_get_format(const char* name, void* buffer, int capacity) {
    return store_get_format("/dev/dragdata", name, buffer, capacity);
}

int dragdata_enum_format(int index, char* name, int name_capacity) {
    return store_enum_format("/dev/dragdata", index, name, name_capacity);
}

long gpu_open(void) {
    return savanxp_open_mode("/dev/gpu0", SAVANXP_OPEN_READ | SAVANXP_OPEN_WRITE);
}

long gpu_get_info(int fd, struct savanxp_gpu_info* info) {
    return savanxp_ioctl(fd, GPU_IOC_GET_INFO, (unsigned long)info);
}

long gpu_acquire(int fd) {
    return savanxp_ioctl(fd, GPU_IOC_ACQUIRE, 0);
}

long gpu_release(int fd) {
    return savanxp_ioctl(fd, GPU_IOC_RELEASE, 0);
}

long gpu_set_mode(int fd, struct savanxp_gpu_mode* mode) {
    return savanxp_ioctl(fd, GPU_IOC_SET_MODE, (unsigned long)mode);
}

long input_set_layout(int fd, int layout) {
    return savanxp_ioctl(fd, INPUT_IOC_SET_LAYOUT, (unsigned long)layout);
}

long input_get_layout(int fd) {
    return savanxp_ioctl(fd, INPUT_IOC_GET_LAYOUT, 0);
}

long input_set_pointer_speed(int fd, int speed) {
    return savanxp_ioctl(fd, INPUT_IOC_SET_POINTER_SPEED, (unsigned long)speed);
}

long input_get_pointer_speed(int fd) {
    return savanxp_ioctl(fd, INPUT_IOC_GET_POINTER_SPEED, 0);
}

long gpu_import_section(int fd, struct savanxp_gpu_surface_import* import_request) {
    return savanxp_ioctl(fd, GPU_IOC_IMPORT_SECTION, (unsigned long)import_request);
}

long gpu_release_surface(int fd, uint32_t surface_id) {
    return savanxp_ioctl(fd, GPU_IOC_RELEASE_SURFACE, (unsigned long)surface_id);
}

long gpu_present_surface_region(int fd, const struct savanxp_gpu_surface_present* present_request) {
    return savanxp_ioctl(fd, GPU_IOC_PRESENT_SURFACE_REGION, (unsigned long)present_request);
}

long gpu_wait_idle(int fd) {
    return savanxp_ioctl(fd, GPU_IOC_WAIT_IDLE, 0);
}

long gpu_get_stats(int fd, struct savanxp_gpu_stats* stats) {
    return savanxp_ioctl(fd, GPU_IOC_GET_STATS, (unsigned long)stats);
}

long gpu_get_scanouts(int fd, struct savanxp_gpu_scanout_state* state) {
    return savanxp_ioctl(fd, GPU_IOC_GET_SCANOUTS, (unsigned long)state);
}

long gpu_refresh_scanouts(int fd) {
    return savanxp_ioctl(fd, GPU_IOC_REFRESH_SCANOUTS, 0);
}

long gpu_get_connector_properties(int fd, struct savanxp_gpu_connector_properties* properties) {
    return savanxp_ioctl(fd, GPU_IOC_GET_CONNECTOR_PROPERTIES, (unsigned long)properties);
}

long gpu_create_present_event(int fd) {
    return savanxp_ioctl(fd, GPU_IOC_CREATE_PRESENT_EVENT, 0);
}

long gpu_create_scanout_event(int fd) {
    return savanxp_ioctl(fd, GPU_IOC_CREATE_SCANOUT_EVENT, 0);
}

long gpu_set_cursor(int fd, const struct savanxp_gpu_cursor_image* image) {
    return savanxp_ioctl(fd, GPU_IOC_SET_CURSOR, (unsigned long)image);
}

long gpu_move_cursor(int fd, const struct savanxp_gpu_cursor_position* position) {
    return savanxp_ioctl(fd, GPU_IOC_MOVE_CURSOR, (unsigned long)position);
}

long gpu_get_present_timeline(int fd, struct savanxp_gpu_present_timeline* timeline) {
    return savanxp_ioctl(fd, GPU_IOC_GET_PRESENT_TIMELINE, (unsigned long)timeline);
}

long gpu_wait_present(int fd, struct savanxp_gpu_present_wait* wait_request) {
    return savanxp_ioctl(fd, GPU_IOC_WAIT_PRESENT, (unsigned long)wait_request);
}

long gpu_present_surface_batch(int fd, const struct savanxp_gpu_surface_present_batch* batch_request) {
    return savanxp_ioctl(fd, GPU_IOC_PRESENT_SURFACE_BATCH, (unsigned long)batch_request);
}

long gpu_present(int fd, const uint32_t* pixels) {
    return savanxp_ioctl(fd, GPU_IOC_PRESENT, (unsigned long)pixels);
}

long gpu_present_region(int fd, const uint32_t* pixels, uint32_t source_pitch, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    struct savanxp_gpu_present_region region = {
        .pixels = (uint64_t)(unsigned long)pixels,
        .source_pitch = source_pitch,
        .x = x,
        .y = y,
        .width = width,
        .height = height,
    };
    return savanxp_ioctl(fd, GPU_IOC_PRESENT_REGION, (unsigned long)&region);
}

long savanxp_getpid(void) {
    return syscall0(SAVANXP_SYS_GETPID);
}

long savanxp_stat(const char* path, struct savanxp_stat* info) {
    return syscall2(SAVANXP_SYS_STAT, (unsigned long)path, (unsigned long)info);
}

long savanxp_fstat(int fd, struct savanxp_stat* info) {
    return syscall2(SAVANXP_SYS_FSTAT, (unsigned long)fd, (unsigned long)info);
}

long savanxp_stat_ex(const char* path, struct savanxp_stat_ex* info) {
    return syscall2(SAVANXP_SYS_STAT_EX, (unsigned long)path, (unsigned long)info);
}

long savanxp_fstat_ex(int fd, struct savanxp_stat_ex* info) {
    return syscall2(SAVANXP_SYS_FSTAT_EX, (unsigned long)fd, (unsigned long)info);
}

long savanxp_stat64(const char* path, struct savanxp_stat64* info) {
    return syscall2(SAVANXP_SYS_STAT64, (unsigned long)path, (unsigned long)info);
}

long savanxp_fstat64(int fd, struct savanxp_stat64* info) {
    return syscall2(SAVANXP_SYS_FSTAT64, (unsigned long)fd, (unsigned long)info);
}

long savanxp_chdir(const char* path) {
    return syscall1(SAVANXP_SYS_CHDIR, (unsigned long)path);
}

long savanxp_getcwd(char* buffer, size_t count) {
    return syscall2(SAVANXP_SYS_GETCWD, (unsigned long)buffer, (unsigned long)count);
}

/* The POSIX ending of the process. Weak: the native runtime
 * (system/runtime/sxn_runtime.c) defines it with SXN_SYS_EXIT, since a native
 * process has no POSIX calls (savanxp/libc.h). */
__attribute__((weak, noreturn)) void sx_process_exit(int code) {
    syscall1(SAVANXP_SYS_EXIT, (unsigned long)code);
    for (;;) {
        asm volatile("hlt");
    }
}

/* atexit(): C asks for at least 32; exit() calls them newest first, once
 * each. _exit, abort, a failed assert and __stack_chk_fail end the process
 * without them, through sx_process_exit. */
#define SX_ATEXIT_MAX 32
static void (*g_atexit_handlers[SX_ATEXIT_MAX])(void);
static int g_atexit_count;

int atexit(void (*handler)(void)) {
    if (handler == 0 || g_atexit_count >= SX_ATEXIT_MAX) {
        return -1;
    }
    g_atexit_handlers[g_atexit_count++] = handler;
    return 0;
}

/* crt0 when main returns, and exit() itself. */
void exit(int code) {
    while (g_atexit_count > 0) {
        void (*handler)(void) = g_atexit_handlers[--g_atexit_count];
        handler();
    }
    sx_process_exit(code);
}

int result_is_error(long result) {
    return result < 0;
}

int result_error_code(long result) {
    return result < 0 ? (int)(-result) : 0;
}

const char* error_string(int error_code) {
    switch (error_code) {
        case 0:
            return "ok";
        case SAVANXP_EIO:
            return "io error";
        case SAVANXP_ENOEXEC:
            return "not an executable image";
        case SAVANXP_EACCES:
            return "permission denied";
        case SAVANXP_EAGAIN:
            return "try again";
        case SAVANXP_EINVAL:
            return "invalid argument";
        case SAVANXP_EBADF:
            return "bad file descriptor";
        case SAVANXP_ENOENT:
            return "no such file or directory";
        case SAVANXP_ENOMEM:
            return "out of memory";
        case SAVANXP_EBUSY:
            return "resource busy";
        case SAVANXP_EEXIST:
            return "already exists";
        case SAVANXP_ENODEV:
            return "no such device";
        case SAVANXP_ENOTDIR:
            return "not a directory";
        case SAVANXP_EISDIR:
            return "is a directory";
        case SAVANXP_ENOSPC:
            return "no space left";
        case SAVANXP_ENOTTY:
            return "not a tty";
        case SAVANXP_EPIPE:
            return "broken pipe";
        case SAVANXP_ENOSYS:
            return "not implemented";
        case SAVANXP_ENOTEMPTY:
            return "directory not empty";
        case SAVANXP_ENAMETOOLONG:
            return "name too long";
        case SAVANXP_E2BIG:
            return "argument list too long";
        case SAVANXP_EXDEV:
            return "not on the same volume";
        case SAVANXP_EROFS:
            return "read-only volume";
        case SAVANXP_ECHILD:
            return "no child process";
        case SAVANXP_ECANCELED:
            return "canceled";
        case SAVANXP_ECONNRESET:
            return "connection reset by peer";
        case SAVANXP_ECONNREFUSED:
            return "connection refused";
        case SAVANXP_ETIMEDOUT:
            return "timed out";
        default:
            return "unknown error";
    }
}

const char* result_error_string(long result) {
    return error_string(result_error_code(result));
}

const char* process_state_string(unsigned long state) {
    switch (state) {
        case SAVANXP_PROC_UNUSED:
            return "unused";
        case SAVANXP_PROC_READY:
            return "ready";
        case SAVANXP_PROC_RUNNING:
            return "running";
        case SAVANXP_PROC_BLOCKED_READ:
            return "blocked_read";
        case SAVANXP_PROC_BLOCKED_WRITE:
            return "blocked_write";
        case SAVANXP_PROC_BLOCKED_WAIT:
            return "blocked_wait";
        case SAVANXP_PROC_SLEEPING:
            return "sleeping";
        case SAVANXP_PROC_ZOMBIE:
            return "zombie";
        default:
            return "unknown";
    }
}

const char* net_status_string(unsigned long status) {
    switch (status) {
        case SAVANXP_NET_STATUS_UNKNOWN:
            return "unknown";
        case SAVANXP_NET_STATUS_IDLE:
            return "idle";
        case SAVANXP_NET_STATUS_READY:
            return "ready";
        case SAVANXP_NET_STATUS_NO_DEVICE:
            return "no device";
        case SAVANXP_NET_STATUS_BRING_UP_FAILED:
            return "bring-up failed";
        case SAVANXP_NET_STATUS_TX_FAILED:
            return "tx failed";
        case SAVANXP_NET_STATUS_TX_TIMEOUT:
            return "tx timeout";
        case SAVANXP_NET_STATUS_RX_INVALID:
            return "rx invalid";
        case SAVANXP_NET_STATUS_ARP_RESOLVING:
            return "arp resolving";
        case SAVANXP_NET_STATUS_ARP_RESOLVED:
            return "arp resolved";
        case SAVANXP_NET_STATUS_ARP_TIMEOUT:
            return "arp timeout";
        case SAVANXP_NET_STATUS_ICMP_SENT:
            return "icmp sent";
        case SAVANXP_NET_STATUS_ICMP_REPLY:
            return "icmp reply";
        case SAVANXP_NET_STATUS_ICMP_TIMEOUT:
            return "icmp timeout";
        case SAVANXP_NET_STATUS_TCP_SYN_SENT:
            return "tcp syn sent";
        case SAVANXP_NET_STATUS_TCP_ESTABLISHED:
            return "tcp established";
        case SAVANXP_NET_STATUS_TCP_FIN:
            return "tcp fin";
        case SAVANXP_NET_STATUS_TCP_TIMEOUT:
            return "tcp timeout";
        default:
            return "unknown";
    }
}

size_t strlen(const char* text) {
    size_t length = 0;
    while (text[length] != '\0') {
        ++length;
    }
    return length;
}

int strcmp(const char* left, const char* right) {
    size_t index = 0;
    while (left[index] != '\0' || right[index] != '\0') {
        if (left[index] != right[index]) {
            return left[index] < right[index] ? -1 : 1;
        }
        ++index;
    }
    return 0;
}

int strncmp(const char* left, const char* right, size_t count) {
    for (size_t index = 0; index < count; ++index) {
        if (left[index] != right[index]) {
            return left[index] < right[index] ? -1 : 1;
        }
        if (left[index] == '\0') {
            return 0;
        }
    }
    return 0;
}

char* strcpy(char* destination, const char* source) {
    size_t index = 0;
    while (source[index] != '\0') {
        destination[index] = source[index];
        ++index;
    }
    destination[index] = '\0';
    return destination;
}

// Userland tambien se compila con -mgeneral-regs-only (sin SSE), asi que la
// unidad mas ancha son 8 bytes. Las instrucciones de string mueven esos 8 bytes
// por iteracion sin overhead de lazo; un lazo en C sin optimizar cuesta media
// docena de instrucciones por byte. Importa mas de lo que parece: el blit por
// filas del compositor (sx_painter_blit en gfx2d.c) llama aca una vez por fila
// de cada rectangulo sucio de cada frame.
//
// Requisito: DF=0, que garantiza el crt0 con su cld al arrancar el proceso.
void* memcpy(void* destination, const void* source, size_t count) {
    void* cursor = destination;
    const void* origin = source;
    size_t words = count >> 3;
    size_t tail = count & 7u;

    __asm__ volatile("rep movsq" : "+D"(cursor), "+S"(origin), "+c"(words) : : "memory");
    __asm__ volatile("rep movsb" : "+D"(cursor), "+S"(origin), "+c"(tail) : : "memory");

    return destination;
}

void* memset(void* destination, int value, size_t count) {
    unsigned char byte = (unsigned char)value;
    /* Replica el byte en las 8 posiciones para que stosq escriba el mismo patron. */
    unsigned long long pattern = (unsigned long long)byte * 0x0101010101010101ULL;
    void* cursor = destination;
    size_t words = count >> 3;
    size_t tail = count & 7u;

    __asm__ volatile("rep stosq" : "+D"(cursor), "+c"(words) : "a"(pattern) : "memory");
    __asm__ volatile("rep stosb" : "+D"(cursor), "+c"(tail) : "a"(byte) : "memory");

    return destination;
}
