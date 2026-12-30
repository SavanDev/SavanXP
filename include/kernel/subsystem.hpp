#pragma once

#include <stddef.h>
#include <stdint.h>

namespace process {
struct SavedContext;
struct Process;
struct Thread;
}

namespace subsystem {

enum class Id : uint8_t {
    posix = 0,   // the default: matches the zeroed slot of allocate_process_slot
    native = 1,  // the native API, SUN
    linux = 2,   // SSLX, Linux binaries (docs/roadmaps/done/LINUX_SUBSYSTEM_ROADMAP.md)
    count
};

using Dispatcher = process::SavedContext* (*)(process::SavedContext*);

void reset();
bool register_dispatcher(Id id, Dispatcher fn);
Dispatcher dispatcher_for(Id id);
process::SavedContext* dispatch(Id id, process::SavedContext* context);

// The `syscall` instruction, for a subsystem whose ABI uses it.
//
// EFER.SCE is clear on every processor, so `syscall` raises #UD. When the
// faulting process's subsystem registered a trap dispatcher and the bytes at
// RIP are `0f 05`, the kernel completes the instruction as the processor
// would (RIP past it, RCX the new RIP, R11 the flags) and calls this
// dispatcher instead of ending the process. The software interrupt keeps
// going to the ordinary dispatcher above. A subsystem without one, which is
// every subsystem but Linux, sees `syscall` end the process as an invalid
// opcode, status 128 + 6.
void register_trap_dispatcher(Id id, Dispatcher fn);
Dispatcher trap_dispatcher_for(Id id);

// Per-process private state, declared by the subsystem that owns it.
//
// The kernel allocates and frees the bytes and never looks inside: a
// subsystem registers how much its per-process state needs, and that is all
// the kernel knows about it. POSIX keeps its current directory there, which
// is why the kernel no longer has a cwd field (docs/kernel/KERNEL_NATIVE_API.md,
// isolation slice B). A subsystem with no state registers 0 and pays
// nothing.
void register_process_state_size(Id id, size_t bytes);
size_t process_state_size(Id id);

// The lifecycle of that state, for a subsystem whose state holds references
// (POSIX's current directory holds its vnode). `copied` runs on a child right
// after the parent's bytes were copied into it (fork, spawn); `released` runs
// right before the bytes are freed (exit, an exec into another subsystem, a
// creation that failed). nullptr: the state is plain bytes.
using StateHook = void (*)(process::Process& proc);
void register_process_state_hooks(Id id, StateHook copied, StateHook released);
void process_state_copied(Id id, process::Process& proc);
void process_state_released(Id id, process::Process& proc);

// Where a new process starts, for a subsystem that keeps a current directory
// in its state: a native spawn with SXN_SPAWN_FLAG_DIRECTORY hands the child's
// subsystem an absolute, normalized path to a directory the kernel already
// found (CreateProcess's lpCurrentDirectory). The hook checks what its own
// rules ask (POSIX: search permission) and returns 0 or -errno. A subsystem
// with no hook has no current directory to set, and the directory is ignored.
using StartDirectory = int (*)(process::Process& proc, const char* path);
void register_start_directory(Id id, StartDirectory hook);
int set_start_directory(Id id, process::Process& proc, const char* path);

// Per-thread private state, the same way: a subsystem declares how much each
// of its threads needs and the kernel allocates it on first use
// (process::thread_subsystem_state) and frees it with the thread. POSIX keeps
// a thread's poll() request there, so two threads may poll at once.
void register_thread_state_size(Id id, size_t bytes);
size_t thread_state_size(Id id);

// Re-evaluation hook for processes parked with a deadline.
//
// The kernel's neutral concept is "this process is parked and something may
// have changed"; what it is waiting for belongs to the layer that parked it.
// poll() is the reason this exists (isolation slice C): the kernel used to
// walk the process table looking for POSIX poll waiters and re-evaluate their
// descriptors on every tick and every wakeup. Now the owning subsystem gets
// the parked process and decides. A subsystem with nothing parked registers
// nothing and the hook is a single null check.
using WaitRecheck = void (*)(process::Thread& thread, uint64_t now_ms, bool honour_deadline);

void register_wait_recheck(Id id, WaitRecheck fn);
void recheck_parked_thread(process::Thread& thread, uint64_t now_ms, bool honour_deadline);

// Optional user events. The BSP services deadlines under the scheduler lock;
// the current CPU prepares its own live user-mode context before returning.
using ThreadTick = void (*)(process::Thread&, uint64_t now_ms);
using UserResume = void (*)(process::Thread&, process::SavedContext&);
void register_user_events(Id id, ThreadTick tick, UserResume resume);
void tick_thread(process::Thread& thread, uint64_t now_ms);
void prepare_user_resume(process::Thread& thread, process::SavedContext& context);
bool has_user_resume(Id id);
// A child of `parent` ended (`exited`), stopped or continued.
using ChildEvent = void (*)(process::Process& parent, process::Process& child, bool exited);
void register_child_events(Id id, ChildEvent fn);
void notify_child_event(process::Process& parent, process::Process& child, bool exited);
// The process group a subsystem keeps for `proc`, for a wait that selects
// children by group; 0 when the subsystem keeps none.
using ProcessGroup = uint32_t (*)(const process::Process& proc);
void register_process_groups(Id id, ProcessGroup fn);
uint32_t process_group(const process::Process& proc);

// The calls that may run while a read waits for its disk without the kernel
// lock (block::waiting_unlocked()). Every other call is parked at the door,
// before it has done anything, and starts again once the read is over: one
// that might reach storage code must not run while that code is halfway
// through on another core. A subsystem says which of its calls never do: the
// ones the desktop and audio make while somebody copies a file (sleeping,
// waiting, pipes, devices). Unregistered, every call parks
// (docs/kernel/BLOCK_WRITEBACK.md, "Reads outside the kernel lock").
using StorageFree = bool (*)(process::Process& proc, const process::SavedContext& context);

void register_storage_free(Id id, StorageFree fn);
bool runs_without_storage(Id id, process::Process& proc, const process::SavedContext& context);

// System calls converted to run without the big kernel lock (SMP_ROADMAP.md,
// phase 5). Returns true if the unlocked dispatcher handled the call (setting
// out_context to the context to resume, which may be another thread's if the
// call blocked); false falls back to the big kernel lock. A handled call may
// still take the big kernel lock briefly for a subsystem recheck or to finish
// a stopping or user-resume path.
using UnlockedDispatcher = bool (*)(process::Thread& caller, process::SavedContext* context,
                                    process::SavedContext*& out_context);
void register_unlocked_dispatcher(Id id, UnlockedDispatcher fn);
bool dispatch_unlocked(Id id, process::Thread& caller, process::SavedContext* context,
                       process::SavedContext*& out_context);

} // namespace subsystem
