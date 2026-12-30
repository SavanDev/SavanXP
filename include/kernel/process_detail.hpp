#pragma once

#include <stddef.h>
#include <stdint.h>

#include "kernel/process.hpp"

// Kernel-internal sharing for the POSIX translation that lives in
// subsystems/posix/kernel/. This is NOT subsystem API: nothing outside the
// kernel image includes it, and the names here carry no stability contract.
// It exists so the translation can keep calling the lifecycle, wait and
// handle machinery that must stay next to the scheduler without dragging
// POSIX bodies back into kernel/process.cpp.

namespace process {
namespace detail {

// Pool geometry owned by kernel/process.cpp (pipe storage, kernel stacks).
constexpr size_t kMaxPipeCount = 64;
constexpr size_t kPipeCapacity = 8192;
constexpr size_t kPipeChunkSize = 256;
constexpr uint64_t kKernelStackPages = 8;

// Acquires/releases g_scheduler_lock (Rank::scheduler) with contention stats.
uint64_t lock_scheduler();
void unlock_scheduler(uint64_t start_tsc);

class ScopedSchedulerLock {
public:
    ScopedSchedulerLock() : start_(lock_scheduler()) {}
    ~ScopedSchedulerLock() { unlock_scheduler(start_); }
    ScopedSchedulerLock(const ScopedSchedulerLock&) = delete;
    ScopedSchedulerLock& operator=(const ScopedSchedulerLock&) = delete;

private:
    uint64_t start_;
};

uint64_t now_ms();
void proc_log(const char* format, ...);
void reset_time_slice(Thread& thread);
// init's pid, for the kill guard. Published as an accessor so the mutable
// slot counter state never leaves kernel/process.cpp.
uint32_t init_pid();

Process* allocate_process_slot(bool idle);
// A new thread of `proc`: a tid, a kernel stack and a clean FPU area, in
// State::ready with no context yet. nullptr when the table or the memory
// ran out.
Thread* allocate_thread(Process& proc);
// Frees the thread's kernel stack and timer and returns its slot.
void release_thread(Thread& thread);
void reset_process_slot(Process& proc);
void release_address_space(Process& proc);
void release_process_resources(Process& proc);
bool inherit_all_handles(Process& child, const Process& parent);

object::IoObject* allocate_io_object();
void discard_io_object(object::IoObject*& file_ptr);
void destroy_io_object(object::Header* header);
uint32_t object_access_for_open_flags(uint32_t open_flags);
int allocate_fd(Process& proc, object::Header* handle_object, uint32_t access, uint32_t flags);
int install_handle(Process& proc, int fd, object::Header* handle_object, uint32_t access, uint32_t flags);
object::IoObject* fd_to_io_object(Process& proc, uint64_t fd, uint32_t desired_access);
object::Header* lookup_handle(Process& proc, uint64_t fd, uint32_t desired_access);
// Thread-safe handle table operations guarded by the process's handle_lock
// (Rank::handle_table, slice 5.5).
object::Header* lookup_handle_retained(Process& proc, uint64_t fd, uint32_t desired_access,
                                       uint32_t* out_access = nullptr, uint32_t* out_flags = nullptr);
bool lookup_handle_entry(Process& proc, uint64_t fd, HandleEntry& out_entry);
sx_status close_handle_entry(Process& proc, uint64_t fd);
uint32_t open_handle_count(const Process& proc);

Pipe* allocate_pipe();
bool create_pipe_pair(object::IoObject*& reader, object::IoObject*& writer);
int try_pipe_read(Process& proc, object::IoObject& file, uint64_t user_address, size_t count);
int pipe_write_chunk(Process& proc, Pipe& pipe, uint64_t user_address, size_t count, size_t progress);
int pipe_read_op(Thread& self, uint64_t fd, object::IoObject* file, uint64_t user_address, size_t count);
int pipe_write_op(Thread& self, uint64_t fd, object::IoObject* file, uint64_t user_address, size_t count,
                  bool may_block);
int pipe_enqueue_handle(Pipe& pipe, object::Header* target, uint32_t access);
int pipe_dequeue_handle(Pipe& pipe, object::Header*& target, uint32_t& access);

// Unlocked syscall entry points (slice 5.5): return true when the unlocked
// dispatcher handled the call (setting out_context to the context to resume,
// which may be another thread's if the call blocked), or false to fall back to
// the BKL. A handled call may still take the BKL briefly for a subsystem
// recheck or to finish a stopping or user-resume path.
bool try_unlocked_pipe_read(Thread& self, uint64_t fd, uint64_t user_address, size_t count,
                            SavedContext* context, SavedContext*& out_context);
bool try_unlocked_pipe_write(Thread& self, uint64_t fd, uint64_t user_address, size_t count,
                             bool may_block, SavedContext* context, SavedContext*& out_context);
bool try_unlocked_event_set(Process& proc, uint64_t fd, int& result);
bool try_unlocked_event_reset(Process& proc, uint64_t fd, int& result);
bool try_unlocked_semaphore_release(Process& proc, uint64_t fd, uint32_t release_count, int& result);
bool try_unlocked_wait_one(Thread& self, uint64_t fd, int64_t timeout_ms,
                           SavedContext* context, SavedContext*& out_context);
bool try_unlocked_wait_many(Thread& self, uint64_t user_handles, size_t count, bool wait_all,
                            int64_t timeout_ms, SavedContext* context, SavedContext*& out_context);
bool try_unlocked_section_create(Process& proc, uint64_t size, uint32_t flags, int& result);
bool try_unlocked_map_view(Process& proc, uint64_t fd, uint64_t base, uint32_t flags, int64_t& result);
bool try_unlocked_unmap_view(Process& proc, uint64_t base_address, int& result);
bool try_unlocked_protect_view(Process& proc, uint64_t base_address, uint32_t flags, int& result);
bool try_unlocked_close(Process& proc, uint64_t fd, int& result);
// Non-spinning storage ownership gate for BKL-free file syscalls (slice 5.6a).
// try_enter_unlocked_storage() either acquires storage ownership (returning
// true, after draining deferred VFS releases and trimming if low) or parks the
// calling thread at the door (setting out_context and returning false).
bool try_enter_unlocked_storage(Thread& self, SavedContext* context, SavedContext*& out_context,
                                bool check_queue_room);
void leave_unlocked_storage();
// Drops a retained object reference without the BKL when it is not the last
// reference; briefly takes the BKL only if this is the final reference.
void release_object_with_bkl_if_last(object::Header*& object);
bool try_unlocked_native_file_syscall(Thread& caller, SavedContext* context, SavedContext*& out_context);
// Evaluates a pipe IoObject's readiness from its scheduler-locked summary
// (caller holds g_scheduler_lock).
short pipe_poll_revents_locked(const object::IoObject& file, short events);
// Evaluates a batch of retained pipe, vnode and waitable poll handles under
// g_scheduler_lock without taking the big kernel lock (SMP_ROADMAP.md, 5.7a).
// Returns the number of ready handles.
int evaluate_unlocked_poll_handles(const short* events, short* revents,
                                   object::Header* const* retained, size_t count);


int begin_object_wait(Thread& self, object::Header* const* handles, size_t count, bool wait_all, int64_t timeout_ms, const uint32_t* interests = nullptr);
// The POSIX translation uses these too (slice C): to complete a poll and to
// evaluate a descriptor.
int complete_blocked_wait(Thread& thread, int result);
// Parks `self` until the writeback queue passes `ticket`
// (block::writeback_checkpoint). Returns kBlockedResult.
int park_for_writeback(Thread& self, uint64_t ticket);
short poll_open_file(const object::IoObject* file, short events);
void wake_waiters_for_object(object::Header* handle_object);
void terminate_process(Process& proc, int exit_code);

// File locks (kernel/file_lock.cpp): parks `self` on `request` and returns
// kBlockedResult; and the parked thread with the lowest ticket above
// `ticket`, so a caller walks them in the order they parked. nullptr at the
// end.
int park_on_file_lock(Thread& self, const file_lock::Request& request);
Thread* file_lock_waiter_after(uint64_t ticket);

} // namespace detail
} // namespace process
