#pragma once

#include <stddef.h>
#include <stdint.h>

#include "kernel/credentials.hpp"
#include "kernel/file_lock.hpp"
#include "kernel/object.hpp"
#include "kernel/subsystem.hpp"
#include "kernel/vfs.hpp"
#include "kernel/vmm.hpp"
#include "abi/savanxp_abi.h"

namespace device {
struct Device;
}

namespace net {
struct Socket;
}

namespace elf { struct InterpreterSource; enum class LoadFailure : uint8_t; }

namespace sx {
enum class AppendHandle; // kernel/sx.hpp
}

namespace process {

constexpr size_t kMaxProcesses = 64;
// Threads in the whole system. One per process today; the table is sized for
// the multithreaded processes of docs/roadmaps/done/THREADS_ROADMAP.md, phase 1.
constexpr size_t kMaxThreads = 256;
constexpr size_t kMaxFileHandles = 64;
constexpr size_t kMaxWaitHandles = 16;
constexpr size_t kProcessNameLength = 32;
// A path a system call takes from user space: as long as the VFS's.
constexpr size_t kProcessPathLength = vfs::kMaxPathLength;

// A thread's scheduling state. zombie: the thread ended and its slot (and
// kernel stack) is not released yet.
enum class State : uint8_t {
    unused = 0,
    ready = 1,
    running = 2,
    blocked_read = 3,
    blocked_write = 4,
    blocked_wait = 5,
    sleeping = 6,
    zombie = 7,
};

struct SavedContext {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rsi;
    uint64_t rdi;
    uint64_t rbp;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
};

enum class HandleKind : uint8_t {
    none = 0,
    tty = 1,
    vnode = 2,
    pipe = 3,
    device = 4,
    socket = 5,
};

enum OpenFlags : uint32_t {
    open_read = 1u << 0,
    open_write = 1u << 1,
    open_nonblock = 1u << 2,
    // Every write to a regular file goes to its end at that moment
    // (SAVANXP_OPEN_APPEND, O_APPEND); shared by every handle to the object.
    open_append = 1u << 3,
};


// Handles in transit through the pipe (SAVANXP_SYS_PIPE_SEND_HANDLE). A queue
// apart from the byte stream: the pipe only holds them, and sender and receiver
// agree on the order through their own records. Each entry holds a reference to
// its object, so it does not die in transit. Eight: the WM welcome queues up to
// five (savanxp/wm_protocol.h).
constexpr size_t kPipeHandleQueueCapacity = 8;

struct Pipe {
    bool in_use;
    uint32_t reader_refs;
    uint32_t writer_refs;
    size_t read_pos;
    size_t write_pos;
    size_t size;
    uint8_t* buffer;
    object::Header* handles[kPipeHandleQueueCapacity];
    uint32_t handle_access[kPipeHandleQueueCapacity];
    uint32_t handle_head;
    uint32_t handle_count;
    // Readiness summary mirrored under g_scheduler_lock whenever size or
    // reader/writer refs change, so WAIT_ONE/WAIT_MANY/WAIT_IO/poll check pipe
    // readiness atomically under g_scheduler_lock without taking pipe.lock.
    size_t sched_size;
    uint32_t sched_reader_refs;
    uint32_t sched_writer_refs;
};


enum class WaitReason : uint8_t {
    none = 0,
    child = 1,
    object = 2,
    // SXN_SYS_WAIT_ADDRESS: parked on (process, wait_address).
    address = 3,
    // A file lock another owner holds (kernel/file_lock.cpp): lock_request
    // says which, and whoever frees the range grants it.
    file_lock = 4,
    // Parked at the system call door while a read owned storage; the call
    // starts again from the beginning when it ends.
    storage = 5,
    // A native call whose change is made and waits for the writeback queue to
    // carry it to the disk; wait_ticket is the frontier it waits for.
    writeback = 6,
    pty_read,
    pty_write,
    linux_child,
    // Parked at the system call door while the writeback queue was past its
    // park mark (block::storage_callers_should_wait); the call starts again
    // from the beginning once the queue has room.
    queue_room,
    // Lent its address space to the child in waiting_for_pid (vfork) and
    // waits for it back: the child's execve or end returns it
    // (docs/kernel/USER_ADDRESS_SPACE.md, "Lending the space").
    vfork,
};

struct HandleEntry {
    object::Header* object;
    uint32_t granted_access;
    uint32_t flags;
};

// A process is the container: an address space, a handle table, an identity
// and a lifecycle. What runs is a Thread (docs/roadmaps/done/THREADS_ROADMAP.md).
enum class Lifecycle : uint8_t {
    unused = 0,
    alive = 1,
    zombie = 2,
};

struct Process {
    uint32_t pid;
    uint32_t parent_pid;
    Lifecycle life;
    bool idle;
    bool orphaned;  // reparented to init; reaps itself when it dies
    subsystem::Id subsystem_id;  // posix(0) by default, via the memset in allocate_process_slot
    // Asked to end while one of its threads ran on another core. That core's
    // page tables and kernel stack are in use, so the process cannot be torn
    // down yet: every thread that runs stops at its next entry to the kernel,
    // and the last one to stop finishes it. exit_code holds the code from
    // the moment this is set; the first request wins.
    bool exit_requested;
    uint8_t exit_signal;
    uint8_t stop_signal;
    uint16_t child_event; // Unconsumed stop or continue status.
    int exit_code;
        // Thread slots the process owns, ended ones not yet released included.
    // Live threads are counted by walking the table (live_thread_count).
    uint32_t thread_count;
    // Timer ticks that found one of this process's threads running. The
    // cheapest possible CPU accounting -- one increment per tick, on a path
    // that already exists -- and enough for a percentage: the task manager
    // compares it against timer::ticks() between two samples. The idle counts
    // like any other process, which is exactly what makes total system usage
    // computable.
    uint64_t cpu_ticks;
    // The share of cpu_ticks that found the process in ring 0.
    uint64_t kernel_ticks;
    char name[kProcessNameLength];
    // Private state of the subsystem this process belongs to (isolation
    // slice B). The kernel reserves and frees these bytes according to what
    // the subsystem declares in subsystem::register_process_state_size, and
    // does NOT interpret them: the POSIX current directory lives there, not
    // here. With no subsystem holding state, this is nullptr and costs no
    // memory.
    uint8_t* subsystem_state;
    size_t subsystem_state_bytes;
    // The subsystem whose layout those bytes have: an exec changes
    // subsystem_id before the state is checked, and the old owner's
    // released hook must be the one that runs.
    subsystem::Id subsystem_state_owner;
    // Whom it acts as (kernel/credentials.hpp). Zero, which is the system, for
    // init and anything spawned from it until something lowers it.
    cred::Credentials credentials;
    vm::VmSpace address_space;
    // The process whose address space this one runs on, lent by vfork until
    // this one's execve or end gives it back; 0 when the space is its own.
    uint32_t vfork_lender;
    HandleEntry handles[kMaxFileHandles];
};

// One execution context: what the scheduler picks, what blocks in a syscall
// and what a waker completes. Every live process has at least one.
struct Thread {
    uint32_t tid;
    State state;
    Process* process;
    // What handles to this thread name. The thread holds a reference from its
    // allocation to its release; the object is signaled when it ends.
    object::ThreadObject* object;
    WaitReason wait_reason;
    uint8_t wait_handle_count;
    uint8_t wait_all;
    uint16_t wait_reserved;
    uint32_t waiting_for_pid;
    // With waiting_for_pid == kWaitAnyPid: only children in this process
    // group (subsystem::process_group), or any child when 0.
    uint32_t waiting_for_group;
    uint8_t child_wait_events;
    uint64_t wait_status_address;
    // The word an address wait parks on, and the order it parked in: a wake
    // releases the oldest waiters first.
    uint64_t wait_address;
    uint64_t wait_ticket;
    // The range a file-lock wait asks for, valid while wait_reason is
    // file_lock.
    file_lock::Request lock_request;
    object::Header* waited_objects[kMaxWaitHandles];
    uint32_t wait_io_interests[kMaxWaitHandles];
    uint64_t blocked_io_fd;
    // Retained pipe IoObject while in blocked_read/blocked_write (slice 5.5),
    // so pipe wakers never read proc.handles[] or contend on handle_lock.
    object::IoObject* blocked_io;
    uint64_t blocked_read_buffer;
    uint64_t blocked_read_capacity;
    uint64_t blocked_write_buffer;
    uint64_t blocked_write_length;
    uint64_t blocked_write_progress;
    // Deadline in milliseconds of the monotonic clock (process::now_ms()),
    // 0 = no deadline. These are NOT ticks: see the comment on now_ms().
    uint64_t wake_deadline_ms;
    uint32_t time_slice;
    // The core that ran it last (an index from cpu_index()). It only decides
    // anything when `context` was left in ring 0 -- preempted while asleep
    // inside a syscall --: that context resumes on this core and no other.
    uint32_t cpu;
    object::TimerObject* sleep_timer;
    uint64_t kernel_stack_base;
    uint64_t kernel_stack_size;
    SavedContext* context;
    // User FS and GS bases (SXN_SYS_SET_THREAD_BASE). While the thread runs
    // the MSRs are the live copy; switch_to_thread saves them here when it
    // switches away, the way it saves the FPU. 0 at creation and after exec.
    uint64_t fs_base;
    uint64_t gs_base;
    // User DS, ES, FS, GS selectors, saved and restored with the bases
    // (before them: loading a selector resets its base). 0 at creation and
    // after exec. 32-bit code needs them: docs/kernel/ARCH.md#segments.
    uint16_t selectors[4];
    // Private state of the process's subsystem for this thread
    // (subsystem::register_thread_state_size), allocated on first use by
    // thread_subsystem_state and freed with the thread. nullptr until then.
    uint8_t* subsystem_state;
    size_t subsystem_state_bytes;
    // An exec of a sibling asked this thread to end while it ran on another
    // core (end_other_threads). It ends at its next entry to the kernel, as
    // exit_requested ends a whole process.
    bool end_requested;
    // True while some core is executing on this thread's kernel stack (from
    // switch_to_thread until savanxp_kernel_leave switches %rsp away). Prevents
    // another core from picking or freeing a thread whose stack is still live.
    bool on_cpu;
    // FPU/SSE state (FXSAVE format, 512 bytes aligned to 16). The scheduler
    // saves and restores it on a real switch; it is seeded with a clean state
    // when the thread is allocated. alignas(16) aligns the whole struct.
    alignas(16) uint8_t fpu_state[512];
};


void initialize();
bool ready();
// Called by savanxp_kernel_leave() once %rsp has left the outgoing thread's
// kernel stack, releasing `on_cpu` on that thread so another core may run it.
void finish_context_switch();
// Reports scheduler, handle-table and pipe/io-object lock contention for the
// current smp-stats window.
void report_scheduler_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);
void report_object_and_handle_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);
Process* current();
Thread* current_thread();
uint32_t current_pid();
// The process's first live thread, or its ended one while it is a zombie.
// nullptr only for a slot with no thread at all.
Thread* primary_thread(const Process& proc);
Process* find(uint32_t pid);
void visit_processes(void (*visitor)(Process&, void*), void* data);
void set_process_stopped(Process& proc, uint8_t signal);
[[noreturn]] void terminate_current_by_signal(uint8_t signal);
bool copy_from_user(void* destination, uint64_t user_address, size_t count);
bool copy_to_user(uint64_t user_address, const void* source, size_t count);
bool validate_user_range(uint64_t user_address, size_t count, bool require_write);
SavedContext* dispatch_posix_syscall(SavedContext* context);
SavedContext* dispatch_native_syscall(SavedContext* context);
/* True for the native calls other subsystems may forward to the native
 * dispatcher (the object floor, not the lifecycle calls). */
bool native_call_open_to_all_subsystems(uint64_t number);
// The native calls that may run while a read owns storage
// (subsystem::register_storage_free); POSIX asks it for the ones it forwards.
bool native_call_avoids_storage(Process& proc, const SavedContext& context);
// Each subsystem declares its private per-process state and its dispatchers.
// The kernel allocates and frees the state without interpreting it (isolation
// slice B). Linux's lives in subsystems/linux/kernel/.
void initialize_posix_subsystem();
void initialize_native_subsystem();
void initialize_linux_subsystem();
// Frontera de traduccion POSIX: el dispatcher compila en su propia unidad
// (subsystems/posix/kernel/posix_dispatch.cpp) contra estas declaraciones.
// Los cuerpos POSIX-only viven en subsystems/posix/kernel/
// posix_translation.cpp; kernel/process.cpp conserva el ciclo de vida, el
// scheduler y los nucleos compartidos con el dispatcher nativo (spawn,
// waitpid, eventos, secciones, espera simple). El detalle que la traduccion
// necesita del kernel vive en kernel/process_detail.hpp, no aca.
inline constexpr int kBlockedResult = -0x70000000;
inline constexpr uint32_t kWaitAnyPid = 0xffffffffu;
inline constexpr int kMaxSpawnArguments = 128;
inline constexpr size_t kSpawnArgumentBytes = 8192;
enum class ImageFailure : uint8_t {
    none = 0,
    not_found,
    not_a_file,
    // The caller's credentials do not allow executing it (no x bit for them,
    // or a directory on the way they cannot search).
    permission_denied,
    read_failed,
    bad_image,
    no_staging_memory,
    no_address_space,
    no_load_memory,
    no_process_slot,
    no_handles,
    // exec: other threads of the process still run on other cores. They were
    // asked to stop; the caller retries the call (not an error it reports).
    threads_running,
};
struct SpawnArguments {
    const char* argv[kMaxSpawnArguments + 1];
    char storage[kSpawnArgumentBytes];
    int argc;
};
uint64_t current_uptime_ms();
void clear_wait_state(Thread& thread);
void switch_to_thread(Thread* target);
// Resolucion NEUTRAL de ruta: absoluta, o relativa a la raiz. No hay cwd en el
// kernel; la resolucion contra el directorio actual es de POSIX y vive en
// subsystems/posix/kernel/posix_translation.cpp.
bool resolve_path_from_root(const char* input, char* output, size_t capacity);
// Estado privado del subsistema (isolation slice B). ensure es idempotente y
// conserva los bytes si el tamano no cambio, para que un exec de POSIX a POSIX
// no tire el cwd.
void ensure_subsystem_state(Process& proc);
void free_subsystem_state(Process& proc);
// The calling subsystem's per-thread state, allocated (zeroed) on first use
// and reallocated if the process's subsystem changed size since. nullptr when
// the subsystem keeps none or the heap is out of memory.
uint8_t* thread_subsystem_state(Thread& thread);
void free_thread_subsystem_state(Thread& thread);
void copy_subsystem_state(Process& child, const Process& parent);
bool read_from_process_memory(const Process& proc, void* destination, uint64_t user_address, size_t count, bool require_write = false);
bool write_to_process_memory(Process& proc, uint64_t user_address, const void* source, size_t count);
bool copy_user_string(const Process& proc, uint64_t user_address, char* buffer, size_t capacity);
void write_int_to_process_memory(Process& proc, uint64_t user_address, int value);
sx_status image_failure_errno(ImageFailure failure);
struct LinuxLaunch;
bool prepare_exec_image(Thread& self, const char* path, int argc, const char* const* argv, ImageFailure& failure,
                        const LinuxLaunch* linux_launch = nullptr);
// A Linux program to start (SSLX, docs/userland/LINUX.md): the guest path it
// was asked for, which becomes AT_EXECFN, and its environment.
struct LinuxLaunch {
    const char* execfn;
    const char* const* envp;
    int envc;
};
// The child's 0, 1 and 2 are the parent's stdin_fd, stdout_fd and stderr_fd,
// each one the parent's own 0, 1 or 2 when it is negative. Its identity is
// the parent's, or `identity` when given (the native SPAWN_EX identity flag,
// already checked by the caller). With `linux_launch`, the image must be a Linux
// executable and the child is a Linux process; otherwise EI_OSABI decides
// between native and POSIX.
Process* create_process_internal(const char* path, int argc, const char* const* argv, Process* parent, int stdin_fd, int stdout_fd, int stderr_fd, ImageFailure& failure, const cred::Credentials* identity = nullptr, const LinuxLaunch* linux_launch = nullptr);
// Gives a spawned child the parent's handles[i] as handle 3 + i (native
// SPAWN_EX). Reaps the child and reports false when one is not a handle, like
// clone_handles_for_spawn.
bool add_spawn_handles(Process& child, const Process& parent, const int32_t* handles, uint32_t count);
// Gives a spawned child its start directory through its subsystem
// (subsystem::set_start_directory; native SPAWN_EX with
// SXN_SPAWN_FLAG_DIRECTORY). 0, or -errno with the child reaped, like
// add_spawn_handles.
int set_spawn_directory(Process& child, const char* directory);
// Clones the caller's handle table into a spawned child (native spawn only;
// the POSIX spawn takes stdio). Reaps the child and reports false when the
// clone fails, so the caller just sees the error.
bool clone_handles_for_spawn(Process& child, const Process& parent);
Process* child_of(uint32_t parent_pid, uint32_t pid);
bool has_child(uint32_t parent_pid);
Process* find_zombie_child(uint32_t parent_pid, uint32_t waited_pid);
void reap_process(Process& proc);
bool has_runnable_non_idle();
SavedContext* choose_next_context(SavedContext* current_context);
int fcntl_fd(Thread& self, uint64_t fd, uint64_t command, uint64_t value);
int poll_fds(Thread& self, uint64_t user_fds, size_t count, int timeout_ms);
Process* fork_process(Thread& parent, const SavedContext& parent_context, Thread** child_main = nullptr);
// vfork: a child on the caller's own address space, lent to it, with the
// caller parked until the child's execve or end gives the space back; the
// caller then resumes with the child's pid. Returns kBlockedResult when the
// child exists and the caller is parked (the caller then picks the next
// context), -SX_EAGAIN when the caller's process has other live threads and
// its space cannot be lent, -SX_ENOMEM when no child could be made.
// *child_main is the child's thread, for the subsystem to seed.
int vfork_process(Thread& parent, const SavedContext& parent_context, Thread** child_main = nullptr);
int kill_process(Process& sender, int pid, int signal_number);
int duplicate_fd(Process& proc, uint64_t oldfd);
int duplicate_fd_to(Process& proc, uint64_t oldfd, uint64_t newfd);
int close_fd(Process& proc, uint64_t fd);
// The caller's credentials decide (vfs:: permission checks). A file it
// creates gets `create_permissions` (07777 bits).
int open_node(Process& proc, const char* path, uint32_t flags, uint16_t create_permissions);
int create_socket_fd(Process& proc, uint64_t domain, uint64_t type, uint64_t protocol);
int bind_fd(Process& proc, uint64_t fd, uint64_t user_address);
int setsockopt_fd(Process& proc, uint64_t fd, uint64_t option, uint64_t value);
int connect_fd(Process& proc, uint64_t fd, uint64_t user_address, uint32_t timeout_ms);
int sendto_fd(Process& proc, uint64_t fd, uint64_t user_buffer, size_t count, uint64_t user_address);
int recvfrom_fd(Process& proc, uint64_t fd, uint64_t user_buffer, size_t count, uint64_t user_address, uint32_t timeout_ms);
// The new position, 64 bits wide, or a negative errno.
int64_t seek_fd(Process& proc, uint64_t fd, int64_t offset, uint64_t whence);
// pread/pwrite: at `offset`, the descriptor's offset untouched.
int transfer_fd_at(Process& proc, uint64_t fd, uint64_t user_buffer, size_t count, int64_t offset, bool write);
int unlink_path(Process& proc, const char* path);
int mkdir_path(Process& proc, const char* path, uint16_t permissions);
int rmdir_path(Process& proc, const char* path);
int truncate_path(Process& proc, const char* path, uint64_t size);
int rename_path(Process& proc, const char* old_path, const char* new_path, bool replace = true);
// access(2), with the real uid. 0 or a negative errno.
int access_path(Process& proc, const char* path, uint32_t want);
// SAVANXP_SYS_SET_IDENTITY: lowers the caller's credentials. 0 or -EPERM.
int set_identity(Process& proc, uint32_t field, uint32_t value);
int chmod_path(Process& proc, const char* path, uint16_t permissions);
int chown_path(Process& proc, const char* path, uint32_t uid, uint32_t gid);
int fchmod_fd(Process& proc, uint64_t fd, uint16_t permissions);
// A new modification time on an open file or directory (futimens, SUN's
// SXN_SYS_SET_FILE_TIME): its owner or the system. 0 or -errno.
int set_mtime_fd(Process& proc, uint64_t fd, uint64_t mtime);
// Whether `fd` is something fsync applies to (a file or a directory of the
// tree): 0 or -EBADF.
int fsync_target(Process& proc, uint64_t fd);
// Which struct a stat call writes: the 8-byte savanxp_stat (STAT), a
// savanxp_stat_ex (STAT_EX) or a savanxp_stat64 (STAT64). The first two carry
// a 32-bit size and fail with -EOVERFLOW for a file past it.
enum class StatLayout : uint8_t { short_form, extended, wide };
int stat_path(Process& proc, const char* path, uint64_t user_stat_address, StatLayout layout);
// lstat: the same, a symbolic link described as itself rather than followed.
int lstat_path(Process& proc, const char* path, uint64_t user_stat_address, StatLayout layout);
// readlink(2) into the caller's buffer: the length copied, or -errno.
int readlink_path(Process& proc, const char* path, uint64_t user_buffer, size_t capacity);
// symlink(2): a link at `path` (resolved) to `target` (kept as given).
int symlink_path(Process& proc, const char* target, const char* path);
int fstat_fd(Process& proc, uint64_t fd, uint64_t user_stat_address, StatLayout layout);
int chdir_path(Process& proc, const char* path);
int getcwd_path(Process& proc, uint64_t user_buffer, size_t capacity);
// POSIX-only path resolution: relative to the process's current directory,
// which lives in the POSIX subsystem's private per-process state.
bool resolve_process_path(const Process& proc, const char* input, char* output, size_t capacity);
// The same, saying why it failed: SX_ENAMETOOLONG for a result past the VFS's
// limits, SX_EINVAL otherwise.
sx_status resolve_process_path_status(const Process& proc, const char* input, char* output, size_t capacity);
int readdir_node(Process& proc, uint64_t fd, uint64_t user_buffer, size_t capacity);
int ioctl_handle(Process& proc, uint64_t fd, uint64_t request, uint64_t argument);
int read_handle(Thread& self, uint64_t fd, uint64_t user_buffer, size_t count);
int write_handle(Thread& self, uint64_t fd, uint64_t user_buffer, size_t count);
// Two unidirectional pipe handles, write then read, or a negative error.
// Kernel buffers only; callers translate their own user layouts.
// An optional publisher can validate/copy a caller's result before enqueue;
// failure rolls back the connection and both handles, without a pending peer.
int connect_port(Process& proc, const char* name, int32_t handles[2], cred::Credentials* creator = nullptr,
    bool (*publish)(void*, const int32_t*, const cred::Credentials&) = nullptr, void* context = nullptr);
int create_pipe(Process& proc, uint64_t user_fd_array);
int pipe_send_handle(Process& proc, uint64_t pipe_fd, uint64_t handle_fd);
int pipe_receive_handle(Process& proc, uint64_t pipe_fd);
int create_event_handle(Process& proc, uint32_t flags);
int set_event_handle(Process& proc, uint64_t fd);
int reset_event_handle(Process& proc, uint64_t fd);
int create_timer_handle(Process& proc, uint32_t flags);
int set_timer_handle(Process& proc, uint64_t fd, uint64_t due_ms, uint64_t period_ms);
int cancel_timer_handle(Process& proc, uint64_t fd);
int create_semaphore_handle(Process& proc, int32_t initial_count, int32_t max_count);
int release_semaphore_handle(Process& proc, uint64_t fd, uint32_t release_count);
int create_section_handle(Process& proc, uint64_t size, uint32_t flags);
int open_range_section_handle(Process& proc, uint64_t fd, uint64_t offset, uint64_t length, uint32_t flags);
int open_section_handle(Process& proc, uint64_t fd, uint32_t flags);
int64_t map_view_base_handle(Process& proc, uint64_t fd, uint64_t base, uint32_t flags);
int64_t map_view_handle(Process& proc, uint64_t fd, uint32_t flags);
int unmap_view_address(Process& proc, uint64_t base_address);
int protect_view_address(Process& proc, uint64_t base_address, uint32_t flags);
int wait_on_handle(Thread& self, uint64_t fd, int64_t timeout_ms);
int wait_on_many_handles(Thread& self, uint64_t user_handles, size_t count, bool wait_all, int64_t timeout_ms);
// Shared child-wait core behind both WAITPID paths (see kernel/process.cpp).
int waitpid_child(Thread& self, int64_t waited_pid, uint64_t status_address, bool nohang = false, bool linux_status = false, uint8_t events = 0, uint32_t group = 0);
int sleep_via_timer(Thread& self, uint64_t milliseconds);
bool copy_spawn_arguments(const Process& proc, const SavedContext& context, char* path, size_t path_capacity, SpawnArguments& arguments);
// `count` strings from the user array at `user_array` into `strings`, which
// must be empty. False when the array or a string cannot be read, or they do
// not fit; nothing is truncated.
bool copy_spawn_strings(const Process& proc, uint64_t user_array, int count, SpawnArguments& strings);
// The native write on handle `handle`, published for the Linux layer: the
// byte count, a negative error, or kBlockedResult when the thread parked on a
// pipe (the waker completes the call, as for SXN_SYS_WRITE). Without
// `may_block` it never parks: a full pipe gives what fit, or -EAGAIN, as for a
// non-blocking handle.
int native_write_handle(Thread& self, uint64_t handle, uint64_t user_buffer, size_t count,
                        bool may_block = true);
// Whether `proc` has a handle numbered `handle`, of any kind and access.
bool handle_is_open(const Process& proc, uint64_t handle);
// The native read on handle `handle`, published for the Linux layer like the
// write: the byte count, a negative error, or kBlockedResult when the thread
// parked on a pipe (the waker completes the call, as for SXN_SYS_READ).
int native_read_handle(Thread& self, uint64_t handle, uint64_t user_buffer, size_t count);
// SXN_SYS_READ_FILE_AT / WRITE_FILE_AT on a handle, for the subsystems that
// translate onto them (Linux pread64, pwrite64), with what a write does on a
// handle opened for append.
int native_transfer_at_handle(Process& proc, uint64_t handle, uint64_t user_buffer, size_t count,
                              uint64_t position, bool write, sx::AppendHandle append);
// The native SXN_SYS_SET_FILE_SIZE on handle `handle`, published for the Linux
// layer's ftruncate: 0 or a negative error.
int set_file_size_handle(Process& proc, uint64_t handle, uint64_t size);
// The I/O object behind handle `handle` of `proc` (a file, pipe, device or
// socket), whatever its access; nullptr for none or another kind of object.
object::IoObject* io_object_of(Process& proc, uint64_t handle);
// Puts a new I/O object, as sx::open_file builds one, in `proc`'s handle
// table with the access its open flags give: the handle, or a negative error
// after discarding the object.
int install_io_object(Process& proc, object::IoObject* file);
// SSLX's guest tree: `guest`, an absolute path a Linux program names, as the
// path of the file under /system/linux. `..` never climbs above the guest
// root. False for a relative or too long path.
bool linux_interpreter_source(void* credentials, const char* guest,
                              elf::InterpreterSource& source, elf::LoadFailure& failure);
bool linux_guest_path(const char* guest, char* host, size_t capacity);
Process* create_user_process(const char* path, int argc, const char* const* argv, uint32_t parent_pid);
[[noreturn]] void start_init(const char* path);
// Entrada al scheduler de un AP, con el lock del kernel tomado y su timer ya
// corriendo. Arranca por su idle o por lo que haya listo.
[[noreturn]] void run_secondary_core();
void terminate_current(int exit_code);
// Native thread calls (docs/roadmaps/done/THREADS_ROADMAP.md, phase 1). create_thread
// starts a thread of `proc` at `entry` with `argument` in rdi and its stack at
// `stack_top`, and returns a handle to it (synchronize + query) or -errno;
// *tid gets its id. exit_current_thread ends the calling thread; the last
// live thread ends the process with that code. thread_exit_code reads the
// code of an ended thread: 0, -EAGAIN while it runs, -EBADF for anything
// that is not a thread handle.
int create_thread(Process& proc, uint64_t entry, uint64_t argument, uint64_t stack_top, uint32_t& tid);
[[noreturn]] void exit_current_thread(int exit_code);
int thread_exit_code(Process& proc, uint64_t handle, int& exit_code);
// Sets the user FS (which = SXN_THREAD_BASE_FS) or GS base of the calling
// thread to `address`, a user-space address or 0. 0, or -EINVAL.
int set_thread_base(Thread& self, uint32_t which, uint64_t address);
// The current FS and GS bases of `thread`, read from the MSRs when it is the
// one running here. fork copies them from the parent thread this way.
void thread_bases(const Thread& thread, uint64_t& fs_base, uint64_t& gs_base);
// The thread's data selectors: the live registers while it runs here.
void thread_selectors(const Thread& thread, uint16_t (&selectors)[4]);
// Wait on an address (THREADS_ROADMAP phase 4). wait_on_address parks the
// calling thread while the `size`-byte word at `address` (1, 2, 4 or 8,
// aligned to its size) still holds `expected`: 0 once woken, -EAGAIN when the
// word already differs, -ETIMEDOUT, or -EINVAL. wake_address releases up to
// `count` threads of `proc` parked on `address`, oldest first, and returns
// how many.
int wait_on_address(Thread& self, uint64_t address, uint64_t expected, uint64_t size, int64_t timeout_ms);
int wake_address(Process& proc, uint64_t address, uint32_t count);
// exec's rule: the image is replaced under the calling thread and every other
// thread of the process ends. Siblings that are stopped end here; one that
// runs on another core, or sleeps inside a syscall, is asked to end and
// kicked. True when none is left; false when the caller must retry.
bool end_other_threads(Thread& self);
// The thread running here must stop: its process is ending, or an exec asked
// it to. A syscall that sleeps in ring 0 (smp::wait_for_interrupt) checks it
// after every wake and gives up with -EINTR, so a kill or an exec does not
// wait for its timeout.
bool current_thread_must_stop();
// Threads of `proc` that have not ended.
uint32_t live_thread_count(const Process& proc);
// Asked to end while one of its threads ran on another core (exit_requested):
// it will never run user code again. True with the code it will end with.
bool exit_pending(const Process& proc, int& exit_code);
void terminate_current_from_exception(uint8_t vector);
// Serves a #PF of the current process inside the stack's reserved range: maps
// the missing page and returns true so the instruction is retried. Outside the
// range -- in the guard page, for one -- it returns false and the fault goes
// on, which ends the process.
bool grow_user_stack(uint64_t fault_address);
// A not-present #PF of the current process inside one of its anonymous
// regions (vm::fault_in_region): maps the page, zeroed, when the region allows
// the access the error code describes, and returns true so the instruction is
// retried. False otherwise, and the fault ends the process.
bool fault_in_user_region(uint64_t fault_address, uint64_t error_code);
SavedContext* handle_syscall(SavedContext* context);
// Whether the object behind `handle` can be read, written or controlled while
// a read owns storage: a pipe, a socket, a terminal, a waitable object, or a
// device that never reaches a disk. A file or a free slot cannot. For the
// subsystems' subsystem::register_storage_free predicates.
bool handle_avoids_storage(Process& proc, uint64_t handle);
// Directory change notification handles (shared by SUN and POSIX).
int open_dir_watch(Process& proc, const char* path, uint32_t mask, uint32_t flags);
int reset_dir_watch(Process& proc, uint64_t handle);
// An invalid opcode from ring 3: a `syscall` instruction for a subsystem with
// a trap dispatcher, dispatched like handle_syscall; anything else ends the
// process with status 128 + 6.
SavedContext* handle_invalid_opcode(SavedContext* context);
SavedContext* handle_timer_tick(SavedContext* context);
// El IPI de replanificar (smp::kick): tomar un proceso recien despertado si
// este core estaba ocioso, o terminar al actual si lo mataron desde otro core.
SavedContext* handle_reschedule_ipi(SavedContext* context);
void notify_tty_line_ready();
bool snapshot_process(size_t index, savanxp_process_info& info);
void set_boot_system_info(const savanxp_system_info& info);
bool snapshot_system_info(savanxp_system_info& info);
int export_handle(object::Header* handle_object, uint32_t access, uint32_t flags);
void notify_object_signal(object::Header* handle_object);
// A device became readable for some descriptor (device::can_read changed):
// parked poll and object waits look again now instead of at the next tick.
void notify_device_readable();

} // namespace process
