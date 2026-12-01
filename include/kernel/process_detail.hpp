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

Pipe* allocate_pipe();
bool create_pipe_pair(object::IoObject*& reader, object::IoObject*& writer);
int try_pipe_read(Process& proc, object::IoObject& file, uint64_t user_address, size_t count);
int pipe_write_chunk(Process& proc, Pipe& pipe, uint64_t user_address, size_t count, size_t progress);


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
