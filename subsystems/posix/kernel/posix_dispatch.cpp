#include "kernel/process.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/block.hpp"
#include "kernel/usb.hpp"
#include "kernel/console.hpp"

// The POSIX layer speaks the POSIX surface. This is the ONLY place in the
// kernel image allowed to include it: kernel/ and include/kernel/ use the
// neutral contract instead, which is what keeps the two userland lanes
// independent of each other.
#include "savanxp/syscall.h"
#include "posix_process_state.hpp"

// POSIX per-process state lives here; register its size so the kernel
// reserves and frees it without knowing what is inside (isolation slice B).
// The wait hook is the other half (slice C): the kernel hands over any
// process parked with a deadline and POSIX decides whether it was a poll and
// whether it is ready now.
static void register_posix_process_state(void) {
    subsystem::register_process_state_size(subsystem::Id::posix, sizeof(posix::ProcessState));
    subsystem::register_process_state_hooks(subsystem::Id::posix, &posix::state_copied, &posix::state_released);
    // A native parent's SXN_SPAWN_FLAG_DIRECTORY: a POSIX child starts there,
    // checked as chdir would check it.
    subsystem::register_start_directory(subsystem::Id::posix, &process::chdir_path);
    subsystem::register_thread_state_size(subsystem::Id::posix, sizeof(posix::ThreadState));
    subsystem::register_wait_recheck(subsystem::Id::posix, &posix::recheck_parked_poll);
}

// The POSIX calls that may run while a read owns storage
// (subsystem::register_storage_free): sleeping, the clock, poll, events and
// waits, sockets, the process table, and reads, writes, ioctls and closes on
// a descriptor that is no file; the native calls it forwards, as the native
// layer says.
static bool posix_call_avoids_storage(process::Process& proc, const process::SavedContext& context) {
    switch (context.rax) {
        case SAVANXP_SYS_YIELD:
        case SAVANXP_SYS_UPTIME_MS:
        case SAVANXP_SYS_SLEEP_MS:
        case SAVANXP_SYS_GETPID:
        case SAVANXP_SYS_REALTIME:
        case SAVANXP_SYS_MONOTONIC_NS:
        case SAVANXP_SYS_POLL:
        case SAVANXP_SYS_EVENT_SET:
        case SAVANXP_SYS_EVENT_RESET:
        case SAVANXP_SYS_DIR_WATCH_RESET:
        case SAVANXP_SYS_WAIT_ONE:
        case SAVANXP_SYS_WAIT_MANY:
        case SAVANXP_SYS_TIMER_SET:
        case SAVANXP_SYS_TIMER_CANCEL:
        case SAVANXP_SYS_SEMAPHORE_RELEASE:
        case SAVANXP_SYS_SOCKET:
        case SAVANXP_SYS_BIND:
        case SAVANXP_SYS_CONNECT:
        case SAVANXP_SYS_SETSOCKOPT:
        case SAVANXP_SYS_SENDTO:
        case SAVANXP_SYS_RECVFROM:
        case SAVANXP_SYS_FORK:
        case SAVANXP_SYS_VFORK:
        // The process table, copied out.
        case SAVANXP_SYS_PROC_INFO:
            return true;
        case SAVANXP_SYS_READ:
        case SAVANXP_SYS_WRITE:
        case SAVANXP_SYS_IOCTL:
        case SAVANXP_SYS_CLOSE:
            return process::handle_avoids_storage(proc, context.rdi);
        default:
            return process::native_call_open_to_all_subsystems(context.rax) &&
                process::native_call_avoids_storage(proc, context);
    }
}

#include <stddef.h>
#include <stdint.h>

#include "kernel/audio_device.hpp"
#include "kernel/device.hpp"
#include "kernel/gpu_device.hpp"
#include "kernel/heap.hpp"
#include "kernel/inventory.hpp"
#include "kernel/net.hpp"
#include "kernel/nic.hpp"
#include "kernel/random.hpp"
#include "kernel/random_crypto.hpp"
#include "kernel/rtc.hpp"
#include "kernel/smp.hpp"
#include "kernel/storage.hpp"
#include "kernel/sx.hpp"
#include "kernel/fs.hpp"
#include "kernel/sxfs.hpp"
#include "kernel/sxfs3.hpp"
#include "sxfs3.h"
#include "kernel/timer.hpp"
#include "kernel/tty.hpp"
#include "kernel/ui.hpp"
#include "kernel/vmm.hpp"

namespace process {

namespace {

int path_argument(Process& caller, uint64_t user, char* path, char* resolved) {
    sx_status status = sx::copy_user_path_from(caller, user, path, vfs::kMaxPathLength);
    if (status == sx::kStatusOk) {
        status = resolve_process_path_status(caller, path, resolved, vfs::kMaxPathLength);
    }
    return status == sx::kStatusOk ? 0 : sx::negative_error(status);
}

} // namespace

// POSIX translation dispatcher: runs in its own unit against the published
// process:: boundary. Same numbers, structs, errors and blocking protocol as
// when it shared process.cpp's translation unit; only the call path moved
// (see docs/kernel/KERNEL_NATIVE_API.md).
//
// The registration is deliberately NOT in a static initializer: it has to
// happen before the first process is created, and static-init order across
// translation units is not something to rely on for a kernel image.
static bool posix_dispatch_unlocked(process::Thread& caller, process::SavedContext* context,
                                    process::SavedContext*& out_context) {
    out_context = context;
    Process& proc = *caller.process;
    switch (context->rax) {
        case SAVANXP_SYS_GETPID:
            context->rax = proc.pid;
            return true;
        case SAVANXP_SYS_UPTIME_MS:
            context->rax = current_uptime_ms();
            return true;
        case SAVANXP_SYS_MONOTONIC_NS:
            context->rax = timer::monotonic_ns();
            return true;
        case SAVANXP_SYS_EVENT_SET: {
            int result = 0;
            (void)detail::try_unlocked_event_set(proc, context->rdi, result);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_EVENT_RESET: {
            int result = 0;
            (void)detail::try_unlocked_event_reset(proc, context->rdi, result);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_SEMAPHORE_RELEASE: {
            int result = 0;
            (void)detail::try_unlocked_semaphore_release(
                proc, context->rdi, static_cast<uint32_t>(context->rsi), result);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_WAIT_ONE:
            return detail::try_unlocked_wait_one(
                caller, context->rdi, static_cast<int64_t>(context->rsi), context, out_context);
        case SAVANXP_SYS_WAIT_MANY:
            return detail::try_unlocked_wait_many(
                caller, context->rdi, static_cast<size_t>(context->rsi), context->rdx != 0,
                static_cast<int64_t>(context->r10), context, out_context);
        case SAVANXP_SYS_SECTION_CREATE: {
            int result = 0;
            (void)detail::try_unlocked_section_create(
                proc, context->rdi, static_cast<uint32_t>(context->rsi), result);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_MAP_VIEW: {
            int64_t result = 0;
            if (!detail::try_unlocked_map_view(
                    proc, context->rdi, 0, static_cast<uint32_t>(context->rsi), result)) {
                return false;
            }
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_MAP_VIEW_AT: {
            int64_t result = 0;
            if (!detail::try_unlocked_map_view(
                    proc, context->rdi, context->rsi, static_cast<uint32_t>(context->rdx), result)) {
                return false;
            }
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_UNMAP_VIEW: {
            int result = 0;
            if (!detail::try_unlocked_unmap_view(proc, context->rdi, result)) {
                return false;
            }
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_PROTECT_VIEW: {
            int result = 0;
            (void)detail::try_unlocked_protect_view(
                proc, context->rdi, static_cast<uint32_t>(context->rsi), result);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_IOCTL: {
            uint32_t granted_access = object::access_none;
            object::Header* header = detail::lookup_handle_retained(
                proc, context->rdi, object::access_query, &granted_access);
            object::IoObject* file = object::as_io(header);
            if (file == nullptr || file->kind != HandleKind::device) {
                detail::release_object_with_bkl_if_last(header);
                return false;
            }
            const bool unlocked_gpu =
                gpu_device::is_gpu_device(file->device) && gpu_device::ioctl_unlocked_eligible(context->rsi);
            const bool unlocked_audio = audio_device::is_audio_device(file->device);
            const bool unlocked_input = ui::is_unlocked_input_device(file->device, /*is_read=*/false);
            const bool unlocked_net =
                net::is_net_device(file->device) &&
                net::ioctl_unlocked_eligible(context->rsi) &&
                !nic::requires_kernel_lock();
            if (!unlocked_gpu && !unlocked_audio && !unlocked_input && !unlocked_net) {
                detail::release_object_with_bkl_if_last(header);
                return false;
            }
            const int result = device::ioctl(
                file->device, file->device_state, context->rsi, context->rdx, granted_access);
            detail::release_object_with_bkl_if_last(header);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_SOCKET: {
            if (nic::requires_kernel_lock()) {
                return false;
            }
            net::Socket* socket = nullptr;
            const int create_result = net::create_socket(
                static_cast<uint32_t>(context->rdi),
                static_cast<uint32_t>(context->rsi),
                static_cast<uint32_t>(context->rdx),
                socket);
            if (create_result < 0) {
                context->rax = static_cast<uint64_t>(create_result);
                return true;
            }
            object::IoObject* file = detail::allocate_io_object();
            if (file == nullptr) {
                net::close_socket(socket);
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return true;
            }
            file->kind = HandleKind::socket;
            file->open_flags = open_read | open_write;
            file->socket = socket;
            file->header.destroy = detail::destroy_io_object;
            const int fd = detail::allocate_fd(
                proc, &file->header, detail::object_access_for_open_flags(file->open_flags), object::handle_none);
            if (fd < 0) {
                net::close_socket(socket);
                detail::discard_io_object(file);
                context->rax = static_cast<uint64_t>(fd);
                return true;
            }
            context->rax = static_cast<uint64_t>(fd);
            return true;
        }
        case SAVANXP_SYS_BIND: {
            if (nic::requires_kernel_lock()) {
                return false;
            }
            object::Header* header = detail::lookup_handle_retained(proc, context->rdi, object::access_write);
            object::IoObject* file = object::as_io(header);
            const int result = (file != nullptr && file->kind == HandleKind::socket)
                ? net::bind_socket(file->socket, context->rsi)
                : sx::negative_error(SAVANXP_EBADF);
            detail::release_object_with_bkl_if_last(header);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_SETSOCKOPT: {
            if (nic::requires_kernel_lock()) {
                return false;
            }
            object::Header* header = detail::lookup_handle_retained(proc, context->rdi, object::access_write);
            object::IoObject* file = object::as_io(header);
            const int result = (file != nullptr && file->kind == HandleKind::socket)
                ? net::set_socket_option(file->socket, static_cast<uint32_t>(context->rsi), context->rdx)
                : sx::negative_error(SAVANXP_EBADF);
            detail::release_object_with_bkl_if_last(header);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_RECVFROM: {
            if (nic::requires_kernel_lock() || !net::ready()) {
                return false;
            }
            object::Header* header = detail::lookup_handle_retained(proc, context->rdi, object::access_read);
            object::IoObject* file = object::as_io(header);
            if (file == nullptr || file->kind != HandleKind::socket ||
                (file->open_flags & open_nonblock) == 0) {
                detail::release_object_with_bkl_if_last(header);
                return false;
            }
            const int result = net::recvfrom_socket(
                file->socket, context->rsi, static_cast<size_t>(context->rdx), context->r10,
                static_cast<uint32_t>(context->r8), true);
            detail::release_object_with_bkl_if_last(header);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_POLL: {
            constexpr size_t kUnlockedPollMaxEntries = 16;
            const uint64_t user_fds = context->rdi;
            const size_t count = static_cast<size_t>(context->rsi);
            const int32_t timeout_ms = static_cast<int32_t>(context->rdx);
            if (count > posix::POSIX_MAX_POLL_ENTRIES) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return true;
            }
            if (count == 0) {
                if (timeout_ms != 0) {
                    return false;
                }
                device::service_background();
                context->rax = 0;
                return true;
            }
            if (count > kUnlockedPollMaxEntries) {
                return false;
            }
            if (!vm::is_user_range_accessible(
                    proc.address_space, user_fds, count * sizeof(savanxp_pollfd), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return true;
            }
            savanxp_pollfd entries[kUnlockedPollMaxEntries] = {};
            if (!read_from_process_memory(proc, entries, user_fds, count * sizeof(savanxp_pollfd))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return true;
            }
            object::Header* retained[kUnlockedPollMaxEntries] = {};
            short events[kUnlockedPollMaxEntries] = {};
            short revents[kUnlockedPollMaxEntries] = {};
            bool fallback = false;
            bool has_socket = false;
            const bool net_unlocked = !nic::requires_kernel_lock();
            for (size_t i = 0; i < count; ++i) {
                events[i] = entries[i].events;
                if (entries[i].fd < 0) {
                    continue;
                }
                object::Header* header = detail::lookup_handle_retained(
                    proc, static_cast<uint64_t>(entries[i].fd), object::access_synchronize);
                retained[i] = header;
                const object::IoObject* io = object::as_io(header);
                if (io != nullptr) {
                    if (io->kind == HandleKind::socket && net_unlocked) {
                        has_socket = true;
                    } else if (io->kind != HandleKind::pipe && io->kind != HandleKind::vnode) {
                        fallback = true;
                        break;
                    }
                }
            }
            if (fallback) {
                for (size_t i = 0; i < count; ++i) {
                    detail::release_object_with_bkl_if_last(retained[i]);
                }
                return false;
            }
            device::service_background();
            if (has_socket) {
                net::poll();
            }
            const int ready = detail::evaluate_unlocked_poll_handles(events, revents, retained, count);
            for (size_t i = 0; i < count; ++i) {
                detail::release_object_with_bkl_if_last(retained[i]);
                entries[i].revents = revents[i];
            }
            if (ready == 0 && timeout_ms != 0) {
                return false;
            }
            const bool committed =
                write_to_process_memory(proc, user_fds, entries, count * sizeof(savanxp_pollfd)) != 0;
            context->rax = static_cast<uint64_t>(committed ? ready : sx::negative_error(SAVANXP_EINVAL));
            return true;
        }
        case SAVANXP_SYS_CLOSE: {
            int result = 0;
            if (!detail::try_unlocked_close(proc, context->rdi, result)) {
                return false;
            }
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_READ:
        case SAVANXP_SYS_WRITE: {
            const bool is_write = context->rax == SAVANXP_SYS_WRITE;
            if (is_write
                    ? detail::try_unlocked_pipe_write(
                          caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx), true, context, out_context)
                    : detail::try_unlocked_pipe_read(
                          caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx), context, out_context)) {
                return true;
            }
            const uint32_t access = is_write ? object::access_write : object::access_read;
            object::Header* probe_header = detail::lookup_handle_retained(proc, context->rdi, access);
            object::IoObject* probe_file = object::as_io(probe_header);
            if (probe_file == nullptr) {
                detail::release_object_with_bkl_if_last(probe_header);
                return false;
            }
            if (probe_file->kind == HandleKind::socket) {
                if (nic::requires_kernel_lock() || (probe_file->open_flags & open_nonblock) == 0) {
                    detail::release_object_with_bkl_if_last(probe_header);
                    return false;
                }
                int result = 0;
                const uint32_t required_flag = is_write ? open_write : open_read;
                const size_t count = static_cast<size_t>(context->rdx);
                if ((probe_file->open_flags & required_flag) == 0) {
                    result = sx::negative_error(SAVANXP_EBADF);
                } else if (count == 0) {
                    result = 0;
                } else if (!vm::is_user_range_accessible(proc.address_space, context->rsi, count, !is_write)) {
                    result = sx::negative_error(SAVANXP_EINVAL);
                } else {
                    result = is_write
                        ? net::write_socket(probe_file->socket, context->rsi, count, true)
                        : net::read_socket(probe_file->socket, context->rsi, count, true);
                }
                detail::release_object_with_bkl_if_last(probe_header);
                context->rax = static_cast<uint64_t>(result);
                return true;
            }
            if (probe_file->kind == HandleKind::device) {
                const bool unlocked_dev =
                    audio_device::is_audio_device(probe_file->device) ||
                    (!is_write && ui::is_unlocked_input_device(probe_file->device, /*is_read=*/true));
                if (!unlocked_dev) {
                    detail::release_object_with_bkl_if_last(probe_header);
                    return false;
                }
                int result = 0;
                const uint32_t required_flag = is_write ? open_write : open_read;
                const size_t count = static_cast<size_t>(context->rdx);
                if ((probe_file->open_flags & required_flag) == 0) {
                    result = sx::negative_error(SAVANXP_EBADF);
                } else if (count == 0) {
                    result = 0;
                } else if (!vm::is_user_range_accessible(proc.address_space, context->rsi, count, !is_write)) {
                    result = sx::negative_error(SAVANXP_EINVAL);
                } else {
                    result = is_write
                        ? device::write(probe_file->device, context->rsi, count)
                        : device::read(probe_file->device, context->rsi, count);
                }
                detail::release_object_with_bkl_if_last(probe_header);
                context->rax = static_cast<uint64_t>(result);
                return true;
            }
            const bool is_regular_file = probe_file->kind == HandleKind::vnode &&
                                         probe_file->node != nullptr &&
                                         probe_file->node->type == vfs::NodeType::file;
            detail::release_object_with_bkl_if_last(probe_header);
            if (!is_regular_file) {
                return false;
            }
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, is_write)) {
                return true;
            }
            object::Header* header = detail::lookup_handle_retained(proc, context->rdi, access);
            object::IoObject* file = object::as_io(header);
            if (file == nullptr || file->kind != HandleKind::vnode ||
                file->node == nullptr || file->node->type != vfs::NodeType::file) {
                detail::leave_unlocked_storage();
                detail::release_object_with_bkl_if_last(header);
                return false;
            }
            const size_t count = static_cast<size_t>(context->rdx);
            const size_t capped = count < sx::kMaxIoCount ? count : sx::kMaxIoCount;
            const int result = sx::io_result_value(is_write
                ? sx::write_file(proc, *file, context->rsi, capped)
                : sx::read_file(proc, *file, context->rsi, capped));
            detail::leave_unlocked_storage();
            detail::release_object_with_bkl_if_last(header);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_PREAD:
        case SAVANXP_SYS_PWRITE: {
            const bool is_write = context->rax == SAVANXP_SYS_PWRITE;
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, is_write)) {
                return true;
            }
            const int result = transfer_fd_at(proc, context->rdi, context->rsi,
                static_cast<size_t>(context->rdx), static_cast<int64_t>(context->r10), is_write);
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_SEEK: {
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            const int64_t result = seek_fd(proc, context->rdi, static_cast<int64_t>(context->rsi), context->rdx);
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_UNLINK: {
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            int result = sx::negative_error(SAVANXP_ENOMEM);
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (path != nullptr && resolved != nullptr) {
                const int bad_path = path_argument(proc, context->rdi, path, resolved);
                result = bad_path != 0 ? bad_path : unlink_path(proc, resolved);
            }
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_MKDIR:
        case SAVANXP_SYS_MKDIR_MODE: {
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            int result = sx::negative_error(SAVANXP_ENOMEM);
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (path != nullptr && resolved != nullptr) {
                const int bad_path = path_argument(proc, context->rdi, path, resolved);
                if (bad_path != 0) {
                    result = bad_path;
                } else {
                    const uint16_t mode = context->rax == SAVANXP_SYS_MKDIR_MODE
                        ? static_cast<uint16_t>(context->rsi & vfs::kModePermissions)
                        : vfs::kDefaultDirectoryPermissions;
                    result = mkdir_path(proc, resolved, mode);
                }
            }
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_RMDIR: {
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            int result = sx::negative_error(SAVANXP_ENOMEM);
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (path != nullptr && resolved != nullptr) {
                const int bad_path = path_argument(proc, context->rdi, path, resolved);
                result = bad_path != 0 ? bad_path : rmdir_path(proc, resolved);
            }
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_TRUNCATE: {
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            int result = sx::negative_error(SAVANXP_ENOMEM);
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (path != nullptr && resolved != nullptr) {
                const int bad_path = path_argument(proc, context->rdi, path, resolved);
                result = bad_path != 0 ? bad_path : truncate_path(proc, resolved, context->rsi);
            }
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_RENAME:
        case SAVANXP_SYS_RENAME_NOREPLACE: {
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            int result = sx::negative_error(SAVANXP_ENOMEM);
            vfs::PathBuffer old_path;
            vfs::PathBuffer new_path;
            vfs::PathBuffer resolved_old;
            vfs::PathBuffer resolved_new;
            if (old_path != nullptr && new_path != nullptr && resolved_old != nullptr && resolved_new != nullptr) {
                int bad_path = path_argument(proc, context->rdi, old_path, resolved_old);
                if (bad_path == 0) {
                    bad_path = path_argument(proc, context->rsi, new_path, resolved_new);
                }
                result = bad_path != 0
                    ? bad_path
                    : rename_path(proc, resolved_old, resolved_new, context->rax == SAVANXP_SYS_RENAME);
            }
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_STAT:
        case SAVANXP_SYS_STAT_EX:
        case SAVANXP_SYS_STAT64: {
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            int result = sx::negative_error(SAVANXP_ENOMEM);
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (path != nullptr && resolved != nullptr) {
                const int bad_path = path_argument(proc, context->rdi, path, resolved);
                if (bad_path != 0) {
                    result = bad_path;
                } else {
                    const StatLayout layout = context->rax == SAVANXP_SYS_STAT64 ? StatLayout::wide
                        : context->rax == SAVANXP_SYS_STAT_EX ? StatLayout::extended
                        : StatLayout::short_form;
                    result = stat_path(proc, resolved, context->rsi, layout);
                }
            }
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_LSTAT64:
        case SAVANXP_SYS_READLINK: {
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            int result = sx::negative_error(SAVANXP_ENOMEM);
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (path != nullptr && resolved != nullptr) {
                const int bad_path = path_argument(proc, context->rdi, path, resolved);
                if (bad_path != 0) {
                    result = bad_path;
                } else {
                    result = context->rax == SAVANXP_SYS_LSTAT64
                        ? lstat_path(proc, resolved, context->rsi, StatLayout::wide)
                        : readlink_path(proc, resolved, context->rsi, static_cast<size_t>(context->rdx));
                }
            }
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SAVANXP_SYS_ACCESS: {
            if (!detail::try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            int result = sx::negative_error(SAVANXP_ENOMEM);
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (path != nullptr && resolved != nullptr) {
                const int bad_path = path_argument(proc, context->rdi, path, resolved);
                result = bad_path != 0 ? bad_path : access_path(proc, resolved, static_cast<uint32_t>(context->rsi));
            }
            detail::leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        default:
            return false;
    }
}

void initialize_posix_subsystem() {
    register_posix_process_state();
    subsystem::register_storage_free(subsystem::Id::posix, &posix_call_avoids_storage);
    subsystem::register_unlocked_dispatcher(subsystem::Id::posix, &posix_dispatch_unlocked);
}

namespace {

// A path argument: copied from `user` and resolved against the caller's
// current directory. 0, or the negative error: ENAMETOOLONG for a path or a
// name past the VFS's limits, EINVAL for one that cannot be read.
// One piece of disk writeback for an idle core; true if it did something.
// On an SMP machine an application processor waits for the disk with the
// kernel lock released, so the other cores go on meanwhile (SMP_ROADMAP.md,
// slice 5.2). The BSP leaves the queue to them: it waits with interrupts off,
// and the BSP's tick is the system's clock, its sleepers' wakeups and the
// polled devices. A machine with one core steps under the lock as before.
bool idle_writeback_step() {
    if (smp::online_count() <= 1) {
        return block::writeback_step();
    }
    if (smp::this_cpu().index == 0) {
        return false;
    }
    uint64_t command = 0;
    switch (block::begin_writeback_step(command)) {
        case block::BackgroundStep::none:
            return false;
        case block::BackgroundStep::finished:
            return true;
        case block::BackgroundStep::in_flight:
            break;
    }
    smp::run_without_kernel_lock([](void*) { block::run_writeback_step(); }, nullptr);
    block::finish_writeback_step(command);
    return true;
}

} // namespace

SavedContext* dispatch_posix_syscall(SavedContext* context) {
    if (smp::this_cpu().current == nullptr) {
        return context;
    }

    // The calling thread blocks, sleeps and resumes; the process it belongs
    // to owns the handles, the address space and the POSIX state.
    Thread& self = *smp::this_cpu().current;
    Process& caller = *self.process;
    self.context = context;
    self.state = State::running;

    switch (context->rax) {
        case SAVANXP_SYS_READ: {
            const int result = read_handle(self, context->rdi, context->rsi, static_cast<size_t>(context->rdx));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SAVANXP_SYS_WRITE: {
            const int result = write_handle(self, context->rdi, context->rsi, static_cast<size_t>(context->rdx));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SAVANXP_SYS_OPEN: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            // Binaries built before modes existed leave rdx undefined, so the
            // mode counts only when the flag says it is there.
            const uint32_t flags = static_cast<uint32_t>(context->rsi);
            const uint16_t create_permissions = (flags & SAVANXP_OPEN_MODE) != 0
                ? static_cast<uint16_t>(context->rdx & vfs::kModePermissions)
                : vfs::kDefaultFilePermissions;
            context->rax = static_cast<uint64_t>(open_node(caller, resolved, flags, create_permissions));
            return context;
        }
        case SAVANXP_SYS_CLOSE:
            context->rax = static_cast<uint64_t>(close_fd(caller, context->rdi));
            return context;
        case SAVANXP_SYS_READDIR:
            context->rax = static_cast<uint64_t>(readdir_node(caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx)));
            return context;
        case SAVANXP_SYS_SPAWN:
        case SAVANXP_SYS_SPAWN_FD: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            auto* arguments = static_cast<SpawnArguments*>(heap::allocate(sizeof(SpawnArguments)));
            if (arguments == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            if (!copy_spawn_arguments(caller, *context, path, path.capacity(), *arguments) ||
                !resolve_process_path(caller, path, resolved, resolved.capacity())) {
                heap::free(arguments);
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_E2BIG));
                return context;
            }

            int stdin_fd = -1;
            int stdout_fd = -1;
            if (context->rax == SAVANXP_SYS_SPAWN_FD) {
                stdin_fd = static_cast<int>(context->r10);
                stdout_fd = static_cast<int>(context->r8);
            }

            ImageFailure failure = ImageFailure::none;
            Process* child = create_process_internal(resolved, arguments->argc, arguments->argv, &caller, stdin_fd, stdout_fd, -1, failure);
            heap::free(arguments);
            context->rax = static_cast<uint64_t>(child != nullptr
                ? static_cast<int>(child->pid)
                : sx::negative_error(image_failure_errno(failure)));
            return context;
        }
        case SAVANXP_SYS_EXEC: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            auto* arguments = static_cast<SpawnArguments*>(heap::allocate(sizeof(SpawnArguments)));
            if (arguments == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            if (!copy_spawn_arguments(caller, *context, path, path.capacity(), *arguments) ||
                !resolve_process_path(caller, path, resolved, resolved.capacity())) {
                heap::free(arguments);
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_E2BIG));
                return context;
            }

            ImageFailure failure = ImageFailure::none;
            const bool prepared = prepare_exec_image(self, resolved, arguments->argc, arguments->argv, failure);
            heap::free(arguments);
            if (!prepared && failure == ImageFailure::threads_running) {
                // Other threads are still stopping on other cores. Run the
                // same int $0x80 again once this core has turned around:
                // nothing was changed yet, and the arguments are still in
                // the registers.
                context->rip -= 2;
                self.state = State::ready;
                return choose_next_context(context);
            }
            if (!prepared) {
                context->rax = static_cast<uint64_t>(sx::negative_error(image_failure_errno(failure)));
                return context;
            }

            switch_to_thread(&self);
            return self.context;
        }
        case SAVANXP_SYS_WAITPID: {
            const int result = waitpid_child(self, static_cast<int64_t>(context->rdi), context->rsi);
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SAVANXP_SYS_EXIT:
            terminate_current(static_cast<int>(context->rdi));
            return nullptr;
        case SAVANXP_SYS_YIELD:
            // The idle process is a yield loop in user mode, which cannot halt
            // because hlt is privileged. When IT yields and nothing else is
            // ready for this core, the core has nothing to do: it halts here, on
            // the idle's behalf, until the next interrupt. Without this, idle
            // time is spent spinning through the syscall at full speed.
            //
            // The kernel lock is released while it sleeps, or the other cores
            // would wait for it. Its own tick wakes it, and that tick is what
            // checks whether something showed up in the queue for this core.
            //
            // Before halting, an idle core moves one bounded piece of the disk
            // writeback queue: that is where deferred writes reach the disk,
            // in time nobody else wanted. One piece per yield, so a process
            // that becomes runnable gets the core back within one step
            // (idle_writeback_step says which cores, and how). USB hot plug
            // runs here too: enumerating a device takes long waits that do
            // not belong in the timer tick.
            // Neither runs while a read owns storage, which is that read's:
            // the core halts instead. A batch of serial output goes first, and
            // does not need storage (console::serial_idle_step).
            if (caller.idle && !has_runnable_non_idle() && !console::serial_idle_step() &&
                (block::storage_busy() || (!idle_writeback_step() && !usb::service()))) {
                smp::wait_for_interrupt();
            }
            self.state = State::ready;
            context->rax = 0;
            return choose_next_context(context);
        case SAVANXP_SYS_UPTIME_MS:
            context->rax = current_uptime_ms();
            return context;
        case SAVANXP_SYS_MONOTONIC_NS:
            context->rax = timer::monotonic_ns();
            return context;
        case SAVANXP_SYS_CLEAR:
            tty::clear();
            context->rax = 0;
            return context;
        case SAVANXP_SYS_SLEEP_MS: {
            const int result = sleep_via_timer(self, context->rdi);
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SAVANXP_SYS_PIPE:
            context->rax = static_cast<uint64_t>(create_pipe(caller, context->rdi));
            return context;
        case SAVANXP_SYS_DUP:
            context->rax = static_cast<uint64_t>(duplicate_fd(caller, context->rdi));
            return context;
        case SAVANXP_SYS_DUP2:
            context->rax = static_cast<uint64_t>(duplicate_fd_to(caller, context->rdi, context->rsi));
            return context;
        case SAVANXP_SYS_PROC_INFO: {
            // The v1 struct: binaries built before kernel_ticks was appended
            // pass a buffer this size. POSIX has no reader of the v2 fields.
            if (!vm::is_user_range_accessible(caller.address_space, context->rsi, SAVANXP_PROCESS_INFO_V1_SIZE, true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }

            savanxp_process_info info = {};
            if (!snapshot_process(static_cast<size_t>(context->rdi), info)) {
                context->rax = 0;
                return context;
            }
            if (!write_to_process_memory(caller, context->rsi, &info, SAVANXP_PROCESS_INFO_V1_SIZE)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            context->rax = 1;
            return context;
        }
        case SAVANXP_SYS_PREAD:
        case SAVANXP_SYS_PWRITE:
            context->rax = static_cast<uint64_t>(transfer_fd_at(caller, context->rdi, context->rsi,
                static_cast<size_t>(context->rdx), static_cast<int64_t>(context->r10),
                context->rax == SAVANXP_SYS_PWRITE));
            return context;
        case SAVANXP_SYS_SEEK:
            context->rax = static_cast<uint64_t>(seek_fd(caller, context->rdi, static_cast<int64_t>(context->rsi), context->rdx));
            return context;
        case SAVANXP_SYS_UNLINK: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            context->rax = static_cast<uint64_t>(unlink_path(caller, resolved));
            return context;
        }
        case SAVANXP_SYS_MKDIR: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            context->rax = static_cast<uint64_t>(mkdir_path(caller, resolved, vfs::kDefaultDirectoryPermissions));
            return context;
        }
        case SAVANXP_SYS_RMDIR: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            context->rax = static_cast<uint64_t>(rmdir_path(caller, resolved));
            return context;
        }
        case SAVANXP_SYS_TRUNCATE: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            context->rax = static_cast<uint64_t>(truncate_path(caller, resolved, context->rsi));
            return context;
        }
        case SAVANXP_SYS_RENAME:
        case SAVANXP_SYS_RENAME_NOREPLACE: {
            vfs::PathBuffer old_path;
            if (old_path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer new_path;
            if (new_path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved_old;
            if (resolved_old == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved_new;
            if (resolved_new == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            int bad_path = path_argument(caller, context->rdi, old_path, resolved_old);
            if (bad_path == 0) {
                bad_path = path_argument(caller, context->rsi, new_path, resolved_new);
            }
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            const bool replace = context->rax == SAVANXP_SYS_RENAME;
            context->rax = static_cast<uint64_t>(rename_path(caller, resolved_old, resolved_new, replace));
            return context;
        }
        case SAVANXP_SYS_IOCTL:
            context->rax = static_cast<uint64_t>(ioctl_handle(caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SAVANXP_SYS_SOCKET:
            context->rax = static_cast<uint64_t>(create_socket_fd(caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SAVANXP_SYS_BIND:
            context->rax = static_cast<uint64_t>(bind_fd(caller, context->rdi, context->rsi));
            return context;
        case SAVANXP_SYS_SENDTO:
            context->rax = static_cast<uint64_t>(sendto_fd(caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx), context->r10));
            return context;
        case SAVANXP_SYS_RECVFROM:
            context->rax = static_cast<uint64_t>(recvfrom_fd(
                caller,
                context->rdi,
                context->rsi,
                static_cast<size_t>(context->rdx),
                context->r10,
                static_cast<uint32_t>(context->r8)));
            return context;
        case SAVANXP_SYS_SETSOCKOPT:
            context->rax = static_cast<uint64_t>(setsockopt_fd(caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SAVANXP_SYS_CONNECT:
            context->rax = static_cast<uint64_t>(connect_fd(caller, context->rdi, context->rsi, static_cast<uint32_t>(context->rdx)));
            return context;
        case SAVANXP_SYS_GETPID:
            context->rax = current_pid();
            return context;
        case SAVANXP_SYS_GET_IDENTITY: {
            const savanxp_identity identity = {
                caller.credentials.uid, caller.credentials.euid, caller.credentials.gid, 0};
            context->rax = write_to_process_memory(caller, context->rdi, &identity, sizeof(identity))
                ? 0u
                : static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
            return context;
        }
        case SAVANXP_SYS_SET_IDENTITY:
            context->rax = static_cast<uint64_t>(
                set_identity(caller, static_cast<uint32_t>(context->rdi), static_cast<uint32_t>(context->rsi)));
            return context;
        case SAVANXP_SYS_MKDIR_MODE: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            context->rax = static_cast<uint64_t>(mkdir_path(
                caller, resolved, static_cast<uint16_t>(context->rsi & vfs::kModePermissions)));
            return context;
        }
        case SAVANXP_SYS_CHMOD:
        case SAVANXP_SYS_CHOWN: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            context->rax = static_cast<uint64_t>(context->rax == SAVANXP_SYS_CHMOD
                ? chmod_path(caller, resolved, static_cast<uint16_t>(context->rsi & vfs::kModePermissions))
                : chown_path(caller, resolved, static_cast<uint32_t>(context->rsi), static_cast<uint32_t>(context->rdx)));
            return context;
        }
        case SAVANXP_SYS_FCHMOD:
            context->rax = static_cast<uint64_t>(
                fchmod_fd(caller, context->rdi, static_cast<uint16_t>(context->rsi & vfs::kModePermissions)));
            return context;
        case SAVANXP_SYS_FUTIMES:
            context->rax = static_cast<uint64_t>(set_mtime_fd(caller, context->rdi, context->rsi));
            return context;
        case SAVANXP_SYS_ACCESS: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            context->rax = static_cast<uint64_t>(access_path(caller, resolved, static_cast<uint32_t>(context->rsi)));
            return context;
        }
        case SAVANXP_SYS_STAT:
        case SAVANXP_SYS_STAT_EX:
        case SAVANXP_SYS_STAT64: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            const StatLayout layout = context->rax == SAVANXP_SYS_STAT64 ? StatLayout::wide
                : context->rax == SAVANXP_SYS_STAT_EX ? StatLayout::extended
                : StatLayout::short_form;
            context->rax = static_cast<uint64_t>(stat_path(caller, resolved, context->rsi, layout));
            return context;
        }
        case SAVANXP_SYS_LSTAT64:
        case SAVANXP_SYS_READLINK: {
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (path == nullptr || resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            context->rax = static_cast<uint64_t>(context->rax == SAVANXP_SYS_LSTAT64
                ? lstat_path(caller, resolved, context->rsi, StatLayout::wide)
                : readlink_path(caller, resolved, context->rsi, static_cast<size_t>(context->rdx)));
            return context;
        }
        case SAVANXP_SYS_SYMLINK: {
            // The target is kept as given: relative to the link, not the caller.
            vfs::PathBuffer target;
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (target == nullptr || path == nullptr || resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            sx_status copied = sx::copy_user_path_from(caller, context->rdi, target, vfs::kMaxPathLength);
            if (copied != sx::kStatusOk) {
                context->rax = static_cast<uint64_t>(sx::negative_error(copied));
                return context;
            }
            const int bad_path = path_argument(caller, context->rsi, path, resolved);
            context->rax = static_cast<uint64_t>(bad_path != 0 ? bad_path : symlink_path(caller, target, resolved));
            return context;
        }
        case SAVANXP_SYS_FSTAT:
        case SAVANXP_SYS_FSTAT_EX:
        case SAVANXP_SYS_FSTAT64: {
            const StatLayout layout = context->rax == SAVANXP_SYS_FSTAT64 ? StatLayout::wide
                : context->rax == SAVANXP_SYS_FSTAT_EX ? StatLayout::extended
                : StatLayout::short_form;
            context->rax = static_cast<uint64_t>(fstat_fd(caller, context->rdi, context->rsi, layout));
            return context;
        }
        case SAVANXP_SYS_CHDIR: {
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int bad_path = path_argument(caller, context->rdi, path, resolved);
            if (bad_path != 0) {
                context->rax = static_cast<uint64_t>(bad_path);
                return context;
            }
            context->rax = static_cast<uint64_t>(chdir_path(caller, resolved));
            return context;
        }
        case SAVANXP_SYS_GETCWD:
            context->rax = static_cast<uint64_t>(getcwd_path(caller, context->rdi, static_cast<size_t>(context->rsi)));
            return context;
        case SAVANXP_SYS_SYSTEM_INFO: {
            if (!vm::is_user_range_accessible(caller.address_space, context->rdi, sizeof(savanxp_system_info), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }

            savanxp_system_info info = {};
            if (!snapshot_system_info(info) ||
                !write_to_process_memory(caller, context->rdi, &info, sizeof(info))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }

            context->rax = 0;
            return context;
        }
        case SAVANXP_SYS_GETRANDOM: {
            // The kernel generator (docs/kernel/RANDOM.md), as SUN's
            // RANDOM_BYTES: copied out 256 bytes at a time, -EAGAIN while it
            // is not seeded. GRND_NONBLOCK (1) and GRND_RANDOM (2) change
            // nothing: there is one pool and it never blocks.
            const uint64_t buffer = context->rdi;
            const uint64_t length = context->rsi;
            uint8_t chunk[256];
            uint64_t done = 0;
            if ((context->rdx & ~3ull) != 0 || length > random::kMaxRequest ||
                (length != 0 && !vm::is_user_range_accessible(caller.address_space, buffer, length, true))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            if (length != 0 && !random::seeded()) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EAGAIN));
                return context;
            }
            while (done < length) {
                const size_t take = length - done < sizeof(chunk) ? static_cast<size_t>(length - done) : sizeof(chunk);
                if (!random::fill(chunk, take) || !write_to_process_memory(caller, buffer + done, chunk, take)) {
                    random_crypto::wipe(chunk, sizeof(chunk));
                    context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                    return context;
                }
                done += take;
            }
            random_crypto::wipe(chunk, sizeof(chunk));
            context->rax = length;
            return context;
        }
        case SAVANXP_SYS_RANDOM_STATUS: {
            random::Status status = {};
            savanxp_random_status value = {};
            random::status(status);
            value.seeded = status.seeded ? 1u : 0u;
            value.sources = status.sources;
            value.pool_bits = status.pool_bits;
            value.reseeds = status.reseeds;
            context->rax = vm::is_user_range_accessible(caller.address_space, context->rdi, sizeof(value), true) &&
                    write_to_process_memory(caller, context->rdi, &value, sizeof(value))
                ? 0
                : static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
            return context;
        }
        case SAVANXP_SYS_DEVICE_SNAPSHOT: {
            // SUN's DEVICE_SNAPSHOT for POSIX programs: the same records, all
            // of the inventory in one call.
            static_assert(sizeof(savanxp_device_info) == sizeof(sxn_device_info),
                "POSIX and SUN device records share one layout");
            static_assert(offsetof(savanxp_device_info, name) == offsetof(sxn_device_info, name),
                "POSIX and SUN device records share one layout");
            static_assert(offsetof(savanxp_device_info, resources) == offsetof(sxn_device_info, resources),
                "POSIX and SUN device records share one layout");
            static_assert(offsetof(savanxp_device_info, handles) == offsetof(sxn_device_info, handles) &&
                    offsetof(savanxp_device_info, handles) == SAVANXP_DEVICE_INFO_V1_SIZE,
                "POSIX and SUN device records share one layout; v2 begins where v1 ended");
            struct Copy {
                Process* caller;
                uint64_t user_out;
                uint64_t capacity;
                uint64_t record_size;
                size_t length;
            };
            const uint64_t capacity = context->rsi;
            const uint64_t size = context->rdx;
            if (size < SAVANXP_DEVICE_INFO_V1_SIZE || size > 0x10000u || capacity > 0x10000u ||
                (capacity != 0 &&
                    !vm::is_user_range_accessible(caller.address_space, context->rdi, capacity * size, true))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            Copy copy = {&caller, context->rdi, capacity, size,
                size < sizeof(sxn_device_info) ? static_cast<size_t>(size) : sizeof(sxn_device_info)};
            inventory::Sink sink = {
                [](const sxn_device_info& record, size_t index, void* raw) {
                    const Copy& target = *static_cast<const Copy*>(raw);
                    return index >= target.capacity ||
                        write_to_process_memory(*target.caller, target.user_out + index * target.record_size, &record,
                            target.length);
                },
                &copy, 0, 0, false};
            const size_t total = inventory::snapshot(sink);
            context->rax = sink.failed ? static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL))
                                       : static_cast<uint64_t>(total);
            return context;
        }
        case SAVANXP_SYS_STORAGE_SNAPSHOT: {
            // SUN's STORAGE_SNAPSHOT for POSIX programs: the same record,
            // one device per call, shorter than its V1 size refused.
            static_assert(sizeof(savanxp_storage_device) == sizeof(sxn_storage_device),
                "POSIX and SUN storage records share one layout");
            static_assert(offsetof(savanxp_storage_device, mount_point) == offsetof(sxn_storage_device, mount_point),
                "POSIX and SUN storage records share one layout");
            static_assert(offsetof(savanxp_storage_device, file_count) == offsetof(sxn_storage_device, file_count),
                "POSIX and SUN storage records share one layout");
            const uint64_t size = context->rdx;
            sxn_storage_device device = {};
            if (size < SAVANXP_STORAGE_DEVICE_V1_SIZE) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            const size_t length = size < sizeof(device) ? static_cast<size_t>(size) : sizeof(device);
            if (!vm::is_user_range_accessible(caller.address_space, context->rsi, length, true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            if (!storage::snapshot(static_cast<size_t>(context->rdi), device)) {
                context->rax = 0;
                return context;
            }
            context->rax = write_to_process_memory(caller, context->rsi, &device, length)
                ? 1
                : static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
            return context;
        }
        case SAVANXP_SYS_CLOCK_STATUS: {
            rtc::CivilStatus status = {};
            savanxp_clock_status value = {};
            rtc::civil_status(status);
            value.valid = status.valid ? 1u : 0u;
            value.source = status.source;
            value.reason = status.reason;
            value.now = status.now;
            value.floor = rtc::kCivilFloor;
            context->rax = vm::is_user_range_accessible(caller.address_space, context->rdi, sizeof(value), true) &&
                    write_to_process_memory(caller, context->rdi, &value, sizeof(value))
                ? 0
                : static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
            return context;
        }
        case SAVANXP_SYS_FSYNC:
        case SAVANXP_SYS_SYNC: {
            // fsync is the same barrier as sync, asked through a descriptor:
            // one volume's metadata and the writeback queue are shared by
            // every file on it, so "this file" and "everything so far" are
            // the same set of writes (docs/kernel/FILESYSTEMS.md).
            if (context->rax == SAVANXP_SYS_FSYNC) {
                const int target = fsync_target(caller, context->rdi);
                if (target != 0) { context->rax = static_cast<uint64_t>(target); return context; }
            }
            posix::ThreadState* owned = posix::thread_state(self);
            if (!owned) { context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOMEM)); return context; }
            uint64_t ticket;
            if (!fs::sync_all_deferred() || !block::writeback_checkpoint(ticket)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EIO)); return context;
            }
            const auto completion = block::writeback_completion(ticket);
            if (completion == block::WritebackCompletion::pending) {
                owned->sync_ticket = ticket; owned->sync_active = 1;
                self.wake_deadline_ms = 0; self.wait_reason = WaitReason::none; self.state = State::blocked_wait;
                return choose_next_context(context);
            }
            context->rax = completion == block::WritebackCompletion::complete ? 0 :
                static_cast<uint64_t>(sx::negative_error(SX_EIO));
            return context;
        }
        case SAVANXP_SYS_FSCHECK: {
            if (!vm::is_user_range_accessible(caller.address_space, context->rdi, sizeof(savanxp_fscheck_report), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }

            /* El informe se arma en el struct del kernel y recien ahi se copia al
             * proceso: el driver no debe conocer los tipos del SDK. */
            savanxp_fscheck_report out = {};
            // A v3 root answers from libsxfs3's check, in the same report:
            // block counts in sectors, hard links not counted as findings.
            const size_t root_mount = fs::find(fs::kRootMountPoint);
            fs::MountInfo root_info = {};
            if (root_mount != fs::kInvalidMount && fs::mount_info(root_mount, root_info) &&
                root_info.driver == &sxfs3::driver()) {
                sxfs3_check_report v3 = {};
                if (!sxfs3::check(root_info.volume, v3)) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EIO));
                    return context;
                }
                auto sectors = [](uint64_t blocks) {
                    const uint64_t value = blocks * (SXFS3_BLOCK_SIZE / 512u);
                    return static_cast<uint32_t>(value > 0xffffffffull ? 0xffffffffull : value);
                };
                auto saturate = [](uint64_t value) {
                    return static_cast<uint32_t>(value > 0xffffffffull ? 0xffffffffull : value);
                };
                out.total_sectors = sectors(v3.total_blocks);
                out.data_sectors = sectors(v3.total_blocks);
                out.sequence = static_cast<uint32_t>(v3.sequence);
                out.journal_valid = 1;
                out.ownership_recorded = 1;
                out.pending_deletions = static_cast<uint8_t>(v3.orphans > 255u ? 255u : v3.orphans);
                out.inodes_allocated = saturate(v3.inodes);
                out.files = saturate(v3.files);
                out.directories = saturate(v3.directories);
                out.data_used_sectors = sectors(v3.used_blocks);
                out.data_claimed_sectors = sectors(v3.claimed_blocks);
                out.leaked_blocks = saturate(v3.leaked);
                out.lost_blocks = saturate(v3.lost);
                out.double_claimed = saturate(v3.double_claimed);
                out.orphan_inodes = saturate(v3.unreachable);
                out.bad_dir_entries = saturate(v3.bad);
                out.unreadable_dirs = saturate(v3.unreadable_dirs);
                context->rax = write_to_process_memory(caller, context->rdi, &out, sizeof(out))
                    ? 0 : static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }

            sxfs::CheckReport report = {};
            if (!sxfs::check(sxfs::root(), report)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EIO));
                return context;
            }

            out.total_sectors = report.total_sectors;
            out.data_lba = report.data_lba;
            out.sequence = report.sequence;
            out.journal_pending = report.journal_pending;
            out.clean_shutdown = report.clean_shutdown;
            out.journal_valid = report.journal_valid;
            out.ownership_recorded = report.ownership_recorded;
            out.unowned_inodes = report.unowned_inodes;
            out.pending_deletions = static_cast<uint8_t>(report.pending_deletions > 255u ? 255u : report.pending_deletions);
            out.inodes_allocated = report.inodes_allocated;
            out.files = report.files;
            out.directories = report.directories;
            out.data_sectors = report.data_sectors;
            out.data_used_sectors = report.data_used_sectors;
            out.data_claimed_sectors = report.data_claimed_sectors;
            out.leaked_blocks = report.leaked_blocks;
            out.lost_blocks = report.lost_blocks;
            out.double_claimed = report.double_claimed_blocks;
            out.metadata_unmarked = report.metadata_unmarked;
            out.orphan_inodes = report.orphan_inodes;
            out.alias_inodes = report.alias_inodes;
            out.duplicate_names = report.duplicate_names;
            out.bad_dir_entries = report.bad_dir_entries;
            out.unreadable_dirs = report.unreadable_dirs;
            out.metadata_commits = report.metadata_commits;
            out.metadata_bytes_written = report.metadata_bytes_written;

            if (!write_to_process_memory(caller, context->rdi, &out, sizeof(out))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }

            context->rax = 0;
            return context;
        }
        case SAVANXP_SYS_REALTIME: {
            if (!vm::is_user_range_accessible(caller.address_space, context->rdi, sizeof(savanxp_realtime), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }

            savanxp_realtime value = {};
            if (!rtc::read_time(&value) ||
                !write_to_process_memory(caller, context->rdi, &value, sizeof(value))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EIO));
                return context;
            }

            context->rax = 0;
            return context;
        }
        case SAVANXP_SYS_SET_REALTIME: {
            savanxp_realtime value = {};

            if (!vm::is_user_range_accessible(caller.address_space, context->rdi, sizeof(value), false)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            if (!read_from_process_memory(caller, &value, context->rdi, sizeof(value))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            // The clock is every process's: setting it needs the system.
            if (!cred::acts_as_system(caller.credentials)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EPERM));
                return context;
            }
            // Fecha mala y chip atascado son fallos distintos: el llamador
            // tiene que saber si corrija el dato o reintente.
            if (!rtc::valid_time(value)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            if (!rtc::write_time(value)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EIO));
                return context;
            }

            context->rax = 0;
            return context;
        }
        case SAVANXP_SYS_TIMEZONE_GET: {
            if (!vm::is_user_range_accessible(caller.address_space, context->rdi, sizeof(savanxp_timezone), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            savanxp_timezone tz = {};
            rtc::get_timezone(tz);
            if (!write_to_process_memory(caller, context->rdi, &tz, sizeof(tz))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EIO));
                return context;
            }
            context->rax = 0;
            return context;
        }
        case SAVANXP_SYS_TIMEZONE_SET: {
            savanxp_timezone tz = {};
            if (!vm::is_user_range_accessible(caller.address_space, context->rdi, sizeof(tz), false) ||
                !read_from_process_memory(caller, &tz, context->rdi, sizeof(tz))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EINVAL));
                return context;
            }
            if (!cred::acts_as_system(caller.credentials)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_EPERM));
                return context;
            }
            context->rax = static_cast<uint64_t>(rtc::set_timezone(tz));
            return context;
        }
        case SAVANXP_SYS_FCNTL: {
            // F_SETLKW parks the thread until the range is granted.
            const int result = fcntl_fd(self, context->rdi, context->rsi, context->rdx);
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SAVANXP_SYS_POLL: {
            const int result = poll_fds(
                self,
                context->rdi,
                static_cast<size_t>(context->rsi),
                static_cast<int32_t>(context->rdx));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SAVANXP_SYS_FORK: {
            Process* child = fork_process(self, *context);
            context->rax = static_cast<uint64_t>(child != nullptr ? static_cast<int>(child->pid) : sx::negative_error(SAVANXP_ENOMEM));
            return context;
        }
        case SAVANXP_SYS_VFORK: {
            const int result = vfork_process(self, *context);
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SAVANXP_SYS_KILL:
            context->rax = static_cast<uint64_t>(kill_process(caller, static_cast<int>(context->rdi), static_cast<int>(context->rsi)));
            return context;
        case SAVANXP_SYS_EVENT_CREATE:
            context->rax = static_cast<uint64_t>(create_event_handle(caller, static_cast<uint32_t>(context->rdi)));
            return context;
        case SAVANXP_SYS_EVENT_SET:
            context->rax = static_cast<uint64_t>(set_event_handle(caller, context->rdi));
            return context;
        case SAVANXP_SYS_EVENT_RESET:
            context->rax = static_cast<uint64_t>(reset_event_handle(caller, context->rdi));
            return context;
        case SAVANXP_SYS_DIR_WATCH_OPEN: {
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            if (path == nullptr || resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOMEM));
                return context;
            }
            const int failed = path_argument(caller, context->rdi, path, resolved);
            if (failed != 0) {
                context->rax = static_cast<uint64_t>(failed);
                return context;
            }
            context->rax = static_cast<uint64_t>(process::open_dir_watch(
                caller, resolved, static_cast<uint32_t>(context->rsi), static_cast<uint32_t>(context->rdx)));
            return context;
        }
        case SAVANXP_SYS_DIR_WATCH_RESET:
            context->rax = static_cast<uint64_t>(process::reset_dir_watch(caller, context->rdi));
            return context;
        case SAVANXP_SYS_WAIT_ONE: {
            const int result = wait_on_handle(self, context->rdi, static_cast<int64_t>(context->rsi));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SAVANXP_SYS_WAIT_MANY: {
            const int result = wait_on_many_handles(
                self,
                context->rdi,
                static_cast<size_t>(context->rsi),
                (context->rdx & SAVANXP_WAIT_FLAG_ALL) != 0,
                static_cast<int64_t>(context->r10));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SAVANXP_SYS_TIMER_CREATE:
            context->rax = static_cast<uint64_t>(create_timer_handle(caller, static_cast<uint32_t>(context->rdi)));
            return context;
        case SAVANXP_SYS_TIMER_SET:
            context->rax = static_cast<uint64_t>(set_timer_handle(caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SAVANXP_SYS_TIMER_CANCEL:
            context->rax = static_cast<uint64_t>(cancel_timer_handle(caller, context->rdi));
            return context;
        case SAVANXP_SYS_SECTION_CREATE:
            context->rax = static_cast<uint64_t>(create_section_handle(caller, context->rdi, static_cast<uint32_t>(context->rsi)));
            return context;
        case SAVANXP_SYS_SECTION_OPEN:
            context->rax = static_cast<uint64_t>(open_section_handle(caller, context->rdi, static_cast<uint32_t>(context->rsi)));
            return context;
        case SAVANXP_SYS_SECTION_OPEN_RANGE:
            context->rax = static_cast<uint64_t>(open_range_section_handle(caller, context->rdi, context->rsi, context->rdx, static_cast<uint32_t>(context->r10)));
            return context;
        case SAVANXP_SYS_MAP_VIEW:
            context->rax = static_cast<uint64_t>(map_view_handle(caller, context->rdi, static_cast<uint32_t>(context->rsi)));
            return context;
        case SAVANXP_SYS_MAP_VIEW_AT:
            context->rax = static_cast<uint64_t>(map_view_base_handle(caller, context->rdi, context->rsi, static_cast<uint32_t>(context->rdx)));
            return context;
        case SAVANXP_SYS_UNMAP_VIEW:
            context->rax = static_cast<uint64_t>(unmap_view_address(caller, context->rdi));
            return context;
        case SAVANXP_SYS_PROTECT_VIEW:
            context->rax = static_cast<uint64_t>(protect_view_address(caller, context->rdi, static_cast<uint32_t>(context->rsi)));
            return context;
        case SAVANXP_SYS_PIPE_SEND_HANDLE:
            context->rax = static_cast<uint64_t>(pipe_send_handle(caller, context->rdi, context->rsi));
            return context;
        case SAVANXP_SYS_PIPE_RECEIVE_HANDLE:
            context->rax = static_cast<uint64_t>(pipe_receive_handle(caller, context->rdi));
            return context;
        case SAVANXP_SYS_SEMAPHORE_CREATE:
            context->rax = static_cast<uint64_t>(create_semaphore_handle(
                caller,
                static_cast<int32_t>(context->rdi),
                static_cast<int32_t>(context->rsi)));
            return context;
        case SAVANXP_SYS_SEMAPHORE_RELEASE:
            context->rax = static_cast<uint64_t>(release_semaphore_handle(
                caller,
                context->rdi,
                static_cast<uint32_t>(context->rsi)));
            return context;
        default:
            // The native object calls are the floor POSIX stands on: a POSIX
            // process reaches them as it is, e.g. to connect to a service's
            // port (docs/desktop/DESKTOP_ARCHITECTURE.md, phase 3).
            if (native_call_open_to_all_subsystems(context->rax)) {
                return dispatch_native_syscall(context);
            }
            context->rax = static_cast<uint64_t>(sx::negative_error(SAVANXP_ENOSYS));
            return context;
    }
}

} // namespace process
