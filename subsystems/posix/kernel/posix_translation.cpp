#include "kernel/process.hpp"

#include <stdarg.h>
#include <stdint.h>

#include "arch/cpu.hpp"
#include "kernel/audio_device.hpp"
#include "kernel/block.hpp"
#include "kernel/console.hpp"
#include "kernel/device.hpp"
#include "kernel/pty.hpp"
#include "kernel/display.hpp"
#include "kernel/elf.hpp"
#include "kernel/file_lock.hpp"
#include "kernel/input.hpp"
#include "kernel/klog.hpp"
#include "kernel/net.hpp"
#include "kernel/panic.hpp"
#include "kernel/pci.hpp"
#include "kernel/pcspeaker.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/rtc.hpp"
#include "kernel/smp.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/sxfs.hpp"
#include "kernel/timer.hpp"
#include "kernel/tty.hpp"
#include "kernel/ui.hpp"
// POSIX translation speaking the POSIX surface, like its dispatcher. The
// kernel proper never includes this header.
#include "savanxp/syscall.h"

#include "posix_process_state.hpp"
#include "posix_signals.hpp"

namespace {

// The scheduler's shorthand, same as in kernel/process.cpp: translation code
// says "this core" without repeating the namespace on every line.
smp::Cpu& this_cpu() {
    return smp::this_cpu();
}

// Numero de senal -> bit de POSIX. Antes vivia en el kernel (signal_flag_for),
// junto a un estado que nadie leia; con la rebanada D se vino aqui con el
// vocabulario al que pertenece (posix_signals.hpp).
uint32_t posix_signal_flag_for(int signal_number) {
    switch (signal_number) {
        case SAVANXP_SIGINT:
            return posix_signal_sigint;
        case SAVANXP_SIGKILL:
            return posix_signal_sigkill;
        case SAVANXP_SIGPIPE:
            return posix_signal_sigpipe;
        case SAVANXP_SIGTERM:
            return posix_signal_sigterm;
        case SAVANXP_SIGCHLD:
            return posix_signal_sigchld;
        default:
            return posix_signal_none;
    }
}

uint32_t exported_open_flags(const object::IoObject& file) {
    uint32_t flags = 0;
    if ((file.open_flags & process::open_read) != 0) {
        flags |= SAVANXP_OPEN_READ;
    }
    if ((file.open_flags & process::open_write) != 0) {
        flags |= SAVANXP_OPEN_WRITE;
    }
    if ((file.open_flags & process::open_nonblock) != 0) {
        flags |= SAVANXP_OPEN_NONBLOCK;
    }
    if ((file.open_flags & process::open_append) != 0) {
        flags |= SAVANXP_OPEN_APPEND;
    }
    return flags;
}

// The vnode's recorded permissions with its kind's type bits (a device is a
// character device to POSIX, whatever the VFS stores). A volume mounted
// read-only drops the write bits, as before ownership existed.
void fill_stat_for_vnode(const vfs::Vnode& node, savanxp_stat64& stat) {
    memset(&stat, 0, sizeof(stat));
    const vfs::Ownership owner = vfs::ownership_of(node);
    uint32_t permissions = owner.mode & vfs::kModePermissions;
    if (node.backend == vfs::Backend::volume && !node.writable) {
        permissions &= ~0222u;
    }
    if (node.backend == vfs::Backend::device) {
        stat.st_mode = SAVANXP_S_IFCHR | permissions;
    } else if (node.type == vfs::NodeType::directory) {
        stat.st_mode = SAVANXP_S_IFDIR | permissions;
    } else if (node.type == vfs::NodeType::symlink) {
        // Only lstat sees a link: its size is the target's length.
        stat.st_mode = SAVANXP_S_IFLNK | 0777u;
        stat.st_size = static_cast<uint64_t>(node.size);
    } else {
        stat.st_mode = SAVANXP_S_IFREG | permissions;
        stat.st_size = static_cast<uint64_t>(node.size);
    }
    stat.node_number = vfs::node_number(node);
    stat.st_uid = owner.uid;
    stat.st_gid = owner.gid;
    stat.st_mtime = node.mtime;
    stat.st_nlink = 1;
}

void fill_stat_for_io_object(const object::IoObject& file, savanxp_stat64& stat) {
    memset(&stat, 0, sizeof(stat));
    stat.st_nlink = 1;
    switch (file.kind) {
        case process::HandleKind::tty:
        case process::HandleKind::device:
            if (file.node != nullptr) {
                fill_stat_for_vnode(*file.node, stat);
            } else {
                stat.st_mode = SAVANXP_S_IFCHR | 0666u;
            }
            return;
        case process::HandleKind::pipe:
            stat.st_mode = SAVANXP_S_IFIFO | 0666u;
            return;
        case process::HandleKind::socket:
            stat.st_mode = SAVANXP_S_IFSOCK | 0666u;
            return;
        case process::HandleKind::vnode:
            if (file.node != nullptr) {
                fill_stat_for_vnode(*file.node, stat);
            }
            return;
        default:
            return;
    }
}

// The structs STAT and STAT_EX have always written, from the wide one. False
// when the size does not fit their 32 bits: they answer -EOVERFLOW then.
bool narrow_stat(const savanxp_stat64& stat, savanxp_stat_ex& out) {
    if (stat.st_size > 0xffffffffull) {
        return false;
    }
    memset(&out, 0, sizeof(out));
    out.st_mode = stat.st_mode;
    out.st_size = static_cast<uint32_t>(stat.st_size);
    out.st_uid = stat.st_uid;
    out.st_gid = stat.st_gid;
    out.st_mtime = stat.st_mtime;
    out.st_nlink = stat.st_nlink;
    out.node_number = stat.node_number;
    return true;
}


} // namespace

namespace process {

namespace {

constexpr int64_t kMaxOffset = 0x7fffffffffffffffLL;

// The bytes a struct flock names: l_start from l_whence, then l_len bytes,
// to the end and past it for 0, backwards for a negative length. False for a
// range that starts before byte 0 or does not fit in an off_t.
bool flock_range(const object::IoObject& file, const savanxp_flock& lock, uint64_t& first, uint64_t& last) {
    int64_t base = 0;
    switch (lock.l_whence) {
        case SAVANXP_SEEK_SET: base = 0; break;
        case SAVANXP_SEEK_CUR: base = static_cast<int64_t>(file.offset); break;
        case SAVANXP_SEEK_END: base = static_cast<int64_t>(file.node->size); break;
        default: return false;
    }
    if (lock.l_start > 0 && base > kMaxOffset - lock.l_start) {
        return false;
    }
    const int64_t start = base + lock.l_start;
    if (start < 0) {
        return false;
    }
    if (lock.l_len == 0) {
        first = static_cast<uint64_t>(start);
        last = file_lock::kToEnd;
        return true;
    }
    if (lock.l_len > 0) {
        if (lock.l_len - 1 > kMaxOffset - start) {
            return false;
        }
        first = static_cast<uint64_t>(start);
        last = static_cast<uint64_t>(start + lock.l_len - 1);
        return true;
    }
    if (lock.l_len < -start) {
        return false;
    }
    first = static_cast<uint64_t>(start + lock.l_len);
    last = static_cast<uint64_t>(start - 1);
    return true;
}

// F_GETLK, F_SETLK and F_SETLKW (docs/kernel/FILE_LOCKS.md). A read lock
// needs a descriptor open for reading and a write lock one open for writing,
// as POSIX says; only a file has locks.
int fcntl_lock(process::Thread& self, uint64_t fd, uint64_t command, uint64_t user_lock) {
    process::Process& proc = *self.process;
    savanxp_flock lock = {};
    if (!process::copy_from_user(&lock, user_lock, sizeof(lock))) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    file_lock::Kind kind = file_lock::Kind::unlock;
    uint32_t access = object::access_query;
    switch (lock.l_type) {
        case SAVANXP_F_RDLCK: kind = file_lock::Kind::shared; access = object::access_read; break;
        case SAVANXP_F_WRLCK: kind = file_lock::Kind::exclusive; access = object::access_write; break;
        case SAVANXP_F_UNLCK:
            if (command == SAVANXP_F_GETLK) {
                return sx::negative_error(SAVANXP_EINVAL);
            }
            break;
        default: return sx::negative_error(SAVANXP_EINVAL);
    }
    if (command == SAVANXP_F_GETLK) {
        access = object::access_query;
    }
    if (detail::fd_to_io_object(proc, fd, object::access_query) == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    object::IoObject* file = detail::fd_to_io_object(proc, fd, access);
    if (file == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    if (file->kind != process::HandleKind::vnode || file->node == nullptr) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    uint64_t first = 0;
    uint64_t last = 0;
    if (!flock_range(*file, lock, first, last)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    if (command == SAVANXP_F_GETLK) {
        file_lock::Holder holder = {};
        if (!file_lock::posix_query(proc, *file->node, kind, first, last, holder)) {
            lock.l_type = SAVANXP_F_UNLCK;
        } else {
            lock.l_type = holder.kind == file_lock::Kind::exclusive ? SAVANXP_F_WRLCK : SAVANXP_F_RDLCK;
            lock.l_whence = SAVANXP_SEEK_SET;
            lock.l_start = static_cast<int64_t>(holder.first);
            lock.l_len = holder.last == file_lock::kToEnd ? 0 : static_cast<int64_t>(holder.last - holder.first + 1);
            lock.l_pid = static_cast<int32_t>(holder.pid);
        }
        return process::copy_to_user(user_lock, &lock, sizeof(lock)) ? 0 : sx::negative_error(SAVANXP_EINVAL);
    }
    return file_lock::posix_set(self, *file->node, kind, first, last, command == SAVANXP_F_SETLKW);
}

} // namespace

int fcntl_fd(process::Thread& self, uint64_t fd, uint64_t command, uint64_t value) {
    process::Process& proc = *self.process;
    if (command == SAVANXP_F_GETLK || command == SAVANXP_F_SETLK || command == SAVANXP_F_SETLKW) {
        return fcntl_lock(self, fd, command, value);
    }
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_query);
    if (file == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }

    switch (command) {
        case SAVANXP_F_GETFL:
            return static_cast<int>(exported_open_flags(*file));
        case SAVANXP_F_SETFL:
            file->open_flags &= ~process::open_nonblock;
            if ((value & SAVANXP_OPEN_NONBLOCK) != 0) {
                file->open_flags |= process::open_nonblock;
            }
            // O_APPEND changes on a regular file only, as it opens with it.
            if (file->kind == process::HandleKind::vnode && file->node != nullptr &&
                file->node->type == vfs::NodeType::file) {
                file->open_flags &= ~process::open_append;
                if ((value & SAVANXP_OPEN_APPEND) != 0) {
                    file->open_flags |= process::open_append;
                }
            }
            return 0;
        default:
            return sx::negative_error(SAVANXP_EINVAL);
    }
}

int poll_fds(process::Thread& self, uint64_t user_fds, size_t count, int timeout_ms) {
    process::Process& proc = *self.process;
    posix::ThreadState* const state = posix::thread_state(self);
    if (state == nullptr) {
        return sx::negative_error(SAVANXP_ENOMEM);
    }
    if (count > posix::POSIX_MAX_POLL_ENTRIES) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    if (count != 0 && !vm::is_user_range_accessible(proc.address_space, user_fds, count * sizeof(savanxp_pollfd), true)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    clear_wait_state(self);
    state->poll_user_fds = user_fds;
    state->poll_count = static_cast<uint32_t>(count);
    state->poll_active = 0;
    if (count != 0 &&
        !read_from_process_memory(proc, state->poll_entries, user_fds, count * sizeof(savanxp_pollfd))) {
        state->poll_user_fds = 0;
        state->poll_count = 0;
        return sx::negative_error(SAVANXP_EINVAL);
    }

    // Primera pasada en el contexto del que llama, con interrupciones
    // habilitadas: es la que atiende el caso comun de "ya hay algo" sin pagar un
    // cambio de proceso, y la unica que corre cuando el timeout es 0.
    device::service_background();
    input::poll();
    net::poll();

    const int ready = posix::evaluate_poll_entries(*state, proc);
    if (ready != 0 || timeout_ms == 0) {
        const bool committed = posix::commit_poll_entries(*state, proc);
        state->poll_user_fds = 0;
        state->poll_count = 0;
        if (!committed) {
            return sx::negative_error(SAVANXP_EINVAL);
        }
        return ready;
    }

    // It parks. The kernel only knows a thread is stopped with a deadline:
    // that what it waits for is a poll is POSIX's business (slice C).
    state->poll_active = 1;
    self.wake_deadline_ms = timeout_ms > 0 ? (detail::now_ms() + static_cast<uint64_t>(timeout_ms)) : 0;
    self.state = process::State::blocked_wait;
    return process::kBlockedResult;
}

/*
 * Re-evaluating a parked thread (isolation slice C).
 *
 * This used to live in the kernel: the tick looked for WaitReason::poll and
 * re-evaluated the descriptors. Now the kernel only hands over the parked
 * thread (subsystem::recheck_parked_thread) and POSIX decides whether it was
 * a poll, whether something is ready, or whether its deadline passed.
 *
 * The request lives in a COPY IN THE KERNEL (posix::ThreadState::poll_entries),
 * not behind a pointer to user memory: the per-tick re-evaluation cannot
 * switch CR3 a thousand times a second for every parked thread. User memory
 * is touched once, on completion, to return the revents.
 */

int kill_process(process::Process& sender, int pid, int signal_number) {
    const uint32_t flag = posix_signal_flag_for(signal_number);
    if (flag == posix_signal_none) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    if (pid == 0) {
        pid = static_cast<int>(sender.pid);
    }
    if (pid < 0) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    process::Process* target = process::find(static_cast<uint32_t>(pid));
    if (target == nullptr) {
        return sx::negative_error(SAVANXP_ENOENT);
    }
    if (target->idle || target->pid == detail::init_pid()) {
        return sx::negative_error(SAVANXP_EACCES);
    }
    // Another person's process, or the system's, is not the caller's to
    // end (docs/kernel/USERS_AND_PERMISSIONS.md#what-requires-elevation):
    // POSIX's rule, the caller's real or effective uid against the target's
    // real one.
    if (!cred::acts_as_system(sender.credentials) &&
        sender.credentials.uid != target->credentials.uid &&
        sender.credentials.euid != target->credentials.uid) {
        return sx::negative_error(SAVANXP_EPERM);
    }

    // No hay entrega de senales a userland (posix_signals.hpp): SIGCHLD es un
    // no-op que devuelve exito, y el resto termina el proceso con 128+n.
    if (signal_number == SAVANXP_SIGCHLD) {
        return 0;
    }
    if (target == process::current()) {
        process::terminate_current(128 + signal_number);
        return 0;
    }

    detail::terminate_process(*target, 128 + signal_number);
    return 0;
}

int duplicate_fd(process::Process& proc, uint64_t oldfd) {
    object::Header* handle_object = detail::lookup_handle(proc, oldfd, object::access_query);
    if (handle_object == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    process::HandleEntry& source = proc.handles[oldfd];
    return detail::allocate_fd(proc, handle_object, source.granted_access, source.flags);
}

int duplicate_fd_to(process::Process& proc, uint64_t oldfd, uint64_t newfd) {
    object::Header* handle_object = detail::lookup_handle(proc, oldfd, object::access_query);
    if (handle_object == nullptr || newfd >= process::kMaxFileHandles) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    if (oldfd == newfd) {
        return static_cast<int>(newfd);
    }
    process::HandleEntry& source = proc.handles[oldfd];
    return detail::install_handle(proc, static_cast<int>(newfd), handle_object, source.granted_access, source.flags);
}

int close_fd(process::Process& proc, uint64_t fd) {
    const sx_status status = sx::close_handle(proc, fd);
    return status != sx::kStatusOk ? sx::negative_error(status) : 0;
}

int open_node(process::Process& proc, const char* path, uint32_t flags, uint16_t create_permissions) {
    // POSIX has no open without an access mode (libc turns O_RDONLY into
    // SAVANXP_OPEN_READ). To the VFS no mode is a query open that checks only
    // reachability, so it must never become a read handle here.
    if ((flags & (SAVANXP_OPEN_READ | SAVANXP_OPEN_WRITE)) == 0) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    object::IoObject* file = nullptr;
    const sx_status status = sx::open_file(proc.credentials, path, flags, create_permissions,
        sx::open_accept_directory | sx::open_accept_device, file);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    const int fd = detail::allocate_fd(proc, &file->header, detail::object_access_for_open_flags(file->open_flags), object::handle_none);
    if (fd < 0) {
        detail::discard_io_object(file);
    }
    return fd;
}

int create_socket_fd(process::Process& proc, uint64_t domain, uint64_t type, uint64_t protocol) {
    net::Socket* socket = nullptr;
    const int create_result = net::create_socket(static_cast<uint32_t>(domain), static_cast<uint32_t>(type), static_cast<uint32_t>(protocol), socket);
    if (create_result < 0 || socket == nullptr) {
        return create_result < 0 ? create_result : sx::negative_error(SAVANXP_ENOMEM);
    }

    object::IoObject* file = detail::allocate_io_object();
    if (file == nullptr) {
        net::close_socket(socket);
        return sx::negative_error(SAVANXP_ENOMEM);
    }

    file->kind = process::HandleKind::socket;
    file->open_flags = process::open_read | process::open_write;
    file->socket = socket;
    file->header.destroy = detail::destroy_io_object;
    const int fd = detail::allocate_fd(proc, &file->header, detail::object_access_for_open_flags(file->open_flags), object::handle_none);
    if (fd < 0) {
        net::close_socket(socket);
        detail::discard_io_object(file);
    }
    return fd;
}

namespace {

// A socket call that may sleep in ring 0 (connect, send, UDP receive) keeps a
// pointer to the socket across the sleep. A sibling thread may close the
// handle meanwhile; holding a reference to the handle's object for the length
// of the call keeps the socket alive until the call is done with it.
class HeldObject {
public:
    explicit HeldObject(object::IoObject* file) : header_(file != nullptr ? &file->header : nullptr) {
        if (header_ != nullptr) {
            object::retain(header_);
        }
    }
    ~HeldObject() {
        if (header_ != nullptr) {
            object::release(header_);
        }
    }
    HeldObject(const HeldObject&) = delete;
    HeldObject& operator=(const HeldObject&) = delete;

private:
    object::Header* header_;
};

} // namespace

int bind_fd(process::Process& proc, uint64_t fd, uint64_t user_address) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_write);
    if (file == nullptr || file->kind != process::HandleKind::socket || file->socket == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    return net::bind_socket(file->socket, user_address);
}

int setsockopt_fd(process::Process& proc, uint64_t fd, uint64_t option, uint64_t value) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_write);
    if (file == nullptr || file->kind != process::HandleKind::socket || file->socket == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    return net::set_socket_option(file->socket, static_cast<uint32_t>(option), value);
}

int connect_fd(process::Process& proc, uint64_t fd, uint64_t user_address, uint32_t timeout_ms) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_write);
    if (file == nullptr || file->kind != process::HandleKind::socket || file->socket == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    const HeldObject held(file);
    return net::connect_socket(file->socket, user_address, timeout_ms);
}

int sendto_fd(process::Process& proc, uint64_t fd, uint64_t user_buffer, size_t count, uint64_t user_address) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_write);
    if (file == nullptr || file->kind != process::HandleKind::socket || file->socket == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    const HeldObject held(file);
    return net::sendto_socket(file->socket, user_buffer, count, user_address, (file->open_flags & process::open_nonblock) != 0);
}

int recvfrom_fd(process::Process& proc, uint64_t fd, uint64_t user_buffer, size_t count, uint64_t user_address, uint32_t timeout_ms) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_read);
    if (file == nullptr || file->kind != process::HandleKind::socket || file->socket == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    const HeldObject held(file);
    return net::recvfrom_socket(
        file->socket,
        user_buffer,
        count,
        user_address,
        timeout_ms,
        (file->open_flags & process::open_nonblock) != 0);
}

int transfer_fd_at(process::Process& proc, uint64_t fd, uint64_t user_buffer, size_t count, int64_t offset,
                   bool write) {
    object::IoObject* file =
        detail::fd_to_io_object(proc, fd, write ? object::access_write : object::access_read);
    if (file == nullptr || (file->open_flags & (write ? process::open_write : process::open_read)) == 0) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    if (offset < 0) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    if (count != 0 && !vm::is_user_range_accessible(proc.address_space, user_buffer, count, !write)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    const size_t capped = count < sx::kMaxIoCount ? count : sx::kMaxIoCount;
    const uint64_t position = static_cast<uint64_t>(offset);
    return sx::io_result_value(write ? sx::write_file_at(proc, *file, position, user_buffer, capped,
                                                         sx::AppendHandle::write_at_position)
                                     : sx::read_file_at(proc, *file, position, user_buffer, capped));
}

int64_t seek_fd(process::Process& proc, uint64_t fd, int64_t offset, uint64_t whence) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_query);
    if (file == nullptr || file->kind != process::HandleKind::vnode || file->node == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    sx::SeekOrigin origin = sx::SeekOrigin::start;
    switch (whence) {
        case SAVANXP_SEEK_SET:
            break;
        case SAVANXP_SEEK_CUR:
            origin = sx::SeekOrigin::current;
            break;
        case SAVANXP_SEEK_END:
            origin = sx::SeekOrigin::end;
            break;
        default:
            return sx::negative_error(SAVANXP_EINVAL);
    }
    uint64_t position = 0;
    const sx_status status = sx::seek_file(*file, offset, origin, position);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    return static_cast<int64_t>(position);
}

// The path operations below take their failure from what the VFS call
// returns (VFS-A), never from vfs::last_error().
int path_error(int error) {
    return error == 0 ? 0 : sx::negative_error(static_cast<savanxp_error_code>(error));
}

int unlink_path(process::Process& proc, const char* path) {
    // The name itself: a symbolic link goes, not what it leads to.
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup_nofollow(path, node);
    if (found != 0) {
        return path_error(found);
    }
    if (node->type == vfs::NodeType::directory) {
        return sx::negative_error(SAVANXP_EISDIR);
    }
    // A file that is open loses its name and stays readable through its
    // handles until the last one closes (vfs::unlink).
    return path_error(vfs::unlink(proc.credentials, path));
}

int mkdir_path(process::Process& proc, const char* path, uint16_t permissions) {
    if (path == nullptr || *path == '\0') {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    // A directory already there is EEXIST: a program asked for a new one
    // (POSIX mkdir, SUN's CreateDirectory).
    vfs::Vnode* created = nullptr;
    return path_error(vfs::mkdir(proc.credentials, path, permissions, created));
}

int rmdir_path(process::Process& proc, const char* path) {
    // A symbolic link, even to a directory, is ENOTDIR.
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup_nofollow(path, node);
    if (found != 0) {
        return path_error(found);
    }
    if (node->type != vfs::NodeType::directory) {
        return sx::negative_error(SAVANXP_ENOTDIR);
    }
    if (vfs::is_held(*node)) {
        return sx::negative_error(SAVANXP_EBUSY);
    }
    return path_error(vfs::rmdir(proc.credentials, path));
}

int truncate_path(process::Process& proc, const char* path, uint64_t size) {
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup(path, node);
    if (found != 0) {
        return path_error(found);
    }
    if (node->type != vfs::NodeType::file) {
        return sx::negative_error(SAVANXP_EISDIR);
    }
    return path_error(vfs::truncate(proc.credentials, path, static_cast<size_t>(size)));
}

int rename_path(process::Process& proc, const char* old_path, const char* new_path, bool replace) {
    // A symbolic link moves itself, dangling or not.
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup_nofollow(old_path, node);
    if (found != 0) {
        return path_error(found);
    }
    // A held directory (an open handle, some process's current directory)
    // can be renamed: holders keep the vnode, and its path follows the move.
    return path_error(vfs::rename(proc.credentials, old_path, new_path, replace));
}

namespace {

// STAT writes the short struct, STAT_EX the extended one, STAT64 the wide one.
int write_stat(process::Process& proc, uint64_t user_stat_address, const savanxp_stat64& stat,
               process::StatLayout layout) {
    savanxp_stat_ex extended = {};
    savanxp_stat short_form = {};
    const void* source = &stat;
    size_t size = sizeof(stat);
    if (layout != process::StatLayout::wide) {
        if (!narrow_stat(stat, extended)) {
            return sx::negative_error(SAVANXP_EOVERFLOW);
        }
        short_form = {extended.st_mode, extended.st_size};
        source = layout == process::StatLayout::extended ? static_cast<const void*>(&extended)
                                                          : static_cast<const void*>(&short_form);
        size = layout == process::StatLayout::extended ? sizeof(extended) : sizeof(short_form);
    }
    if (!vm::is_user_range_accessible(proc.address_space, user_stat_address, size, true)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    return write_to_process_memory(proc, user_stat_address, source, size)
        ? 0
        : sx::negative_error(SAVANXP_EINVAL);
}

} // namespace

int stat_path(process::Process& proc, const char* path, uint64_t user_stat_address, StatLayout layout) {
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup(path, node);
    if (found != 0) {
        return path_error(found);
    }
    // stat needs no permission on the file, only to reach it.
    const int reachable = vfs::check_access(proc.credentials, path, 0);
    if (reachable != 0) {
        return path_error(reachable);
    }

    savanxp_stat64 stat = {};
    fill_stat_for_vnode(*node, stat);
    return write_stat(proc, user_stat_address, stat, layout);
}

int lstat_path(process::Process& proc, const char* path, uint64_t user_stat_address, StatLayout layout) {
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup_nofollow(proc.credentials, path, node);
    if (found != 0) {
        return path_error(found);
    }
    savanxp_stat64 stat = {};
    fill_stat_for_vnode(*node, stat);
    return write_stat(proc, user_stat_address, stat, layout);
}

int readlink_path(process::Process& proc, const char* path, uint64_t user_buffer, size_t capacity) {
    if (capacity == 0) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    if (capacity > vfs::kMaxPathLength) {
        capacity = vfs::kMaxPathLength;
    }
    if (!vm::is_user_range_accessible(proc.address_space, user_buffer, capacity, true)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    vfs::PathBuffer target;
    if (target == nullptr) {
        return sx::negative_error(SAVANXP_ENOMEM);
    }
    size_t length = 0;
    const int read = vfs::readlink(proc.credentials, path, target, capacity, length);
    if (read != 0) {
        return path_error(read);
    }
    if (!write_to_process_memory(proc, user_buffer, target, length)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    return static_cast<int>(length);
}

int symlink_path(process::Process& proc, const char* target, const char* path) {
    vfs::Vnode* created = nullptr;
    return path_error(vfs::symlink(proc.credentials, target, path, created));
}

int fstat_fd(process::Process& proc, uint64_t fd, uint64_t user_stat_address, StatLayout layout) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_query);
    if (file == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }

    savanxp_stat64 stat = {};
    fill_stat_for_io_object(*file, stat);
    return write_stat(proc, user_stat_address, stat, layout);
}

int chdir_path(process::Process& proc, const char* path) {
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup(path, node);
    if (found != 0) {
        return path_error(found);
    }
    if (node->type != vfs::NodeType::directory) {
        return sx::negative_error(SAVANXP_ENOTDIR);
    }
    const int searchable = vfs::check_access(proc.credentials, path, vfs::kAccessExecute);
    if (searchable != 0) {
        return path_error(searchable);
    }
    posix::ProcessState* const owned = posix::state(proc);
    if (owned == nullptr) {
        // With no state there is nowhere to keep the directory: staying at
        // "/" is the answer that invents nothing.
        return sx::negative_error(SAVANXP_ENOMEM);
    }
    // The new directory is held before the old one is let go: chdir to where
    // the process already is must not drop the last reference in between.
    vfs::Vnode* const directory = const_cast<vfs::Vnode*>(node);
    vfs::retain(*directory);
    if (owned->cwd != nullptr) {
        vfs::release(*owned->cwd);
    }
    owned->cwd = directory;
    return 0;
}

// Lowering only (USERS_AND_PERMISSIONS.md, "POSIX, as a consequence"). Acting
// as the system, setuid becomes the user for good and seteuid takes any euid;
// otherwise the only move is back to the real uid (dropping elevation).
int set_identity(process::Process& proc, uint32_t field, uint32_t value) {
    cred::Credentials& who = proc.credentials;
    const bool system = cred::acts_as_system(who);
    switch (field) {
        case SAVANXP_IDENTITY_UID:
            if (system) {
                who.uid = value;
                who.euid = value;
                return 0;
            }
            if (value == who.uid) {
                who.euid = value;
                return 0;
            }
            return sx::negative_error(SAVANXP_EPERM);
        case SAVANXP_IDENTITY_EUID:
            if (system || value == who.uid) {
                who.euid = value;
                return 0;
            }
            return sx::negative_error(SAVANXP_EPERM);
        case SAVANXP_IDENTITY_GID:
            if (system || value == who.gid) {
                who.gid = value;
                return 0;
            }
            return sx::negative_error(SAVANXP_EPERM);
        default:
            return sx::negative_error(SAVANXP_EINVAL);
    }
}

int chmod_path(process::Process& proc, const char* path, uint16_t permissions) {
    return path_error(vfs::chmod(proc.credentials, path, permissions));
}

int chown_path(process::Process& proc, const char* path, uint32_t uid, uint32_t gid) {
    return path_error(vfs::chown(proc.credentials, path, uid, gid));
}

int fchmod_fd(process::Process& proc, uint64_t fd, uint16_t permissions) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_query);
    if (file == nullptr || file->node == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    return path_error(vfs::chmod_node(proc.credentials, *file->node, permissions));
}

int set_mtime_fd(process::Process& proc, uint64_t fd, uint64_t mtime) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_query);
    if (file == nullptr || file->node == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    return path_error(vfs::set_mtime(proc.credentials, *file->node, mtime));
}

int fsync_target(process::Process& proc, uint64_t fd) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_query);
    if (file == nullptr || file->node == nullptr ||
        (file->node->type != vfs::NodeType::file && file->node->type != vfs::NodeType::directory)) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    return 0;
}

int access_path(process::Process& proc, const char* path, uint32_t want) {
    if ((want & ~(vfs::kAccessRead | vfs::kAccessWrite | vfs::kAccessExecute)) != 0) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    return path_error(vfs::check_access(cred::as_real(proc.credentials), path, want));
}

int getcwd_path(process::Process& proc, uint64_t user_buffer, size_t capacity) {
    vfs::PathBuffer cwd;
    if (cwd == nullptr) {
        return sx::negative_error(SAVANXP_ENOMEM);
    }
    if (!posix::current_directory(proc, cwd, cwd.capacity())) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    const size_t length = strlen(cwd) + 1;
    if (capacity < length || !vm::is_user_range_accessible(proc.address_space, user_buffer, capacity, true)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    return write_to_process_memory(proc, user_buffer, cwd, length)
        ? static_cast<int>(length - 1)
        : sx::negative_error(SAVANXP_EINVAL);
}

// POSIX resolution: relative to the process's current directory. The
// kernel's (resolve_path_from_root) is the one used when there is no current
// directory to ask.
sx_status resolve_process_path_status(const process::Process& proc, const char* input, char* output,
                                      size_t capacity) {
    vfs::PathBuffer cwd;
    if (cwd == nullptr) {
        return SX_ENOMEM;
    }
    if (!posix::current_directory(proc, cwd, cwd.capacity())) {
        return SX_EINVAL;
    }
    const int normalized = vfs::normalize(cwd, input, output, capacity);
    return normalized == 0 ? sx::kStatusOk : static_cast<sx_status>(normalized);
}

bool resolve_process_path(const process::Process& proc, const char* input, char* output, size_t capacity) {
    return resolve_process_path_status(proc, input, output, capacity) == sx::kStatusOk;
}

int readdir_node(process::Process& proc, uint64_t fd, uint64_t user_buffer, size_t capacity) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_read);
    if (file == nullptr || file->kind != process::HandleKind::vnode || file->node == nullptr ||
        file->node->type != vfs::NodeType::directory || capacity == 0) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    if (!vm::is_user_range_accessible(proc.address_space, user_buffer, capacity, true)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    // A name is all this call gives: the entry is not published to list it
    // (VFS-C slice 7).
    vfs::DirEntry entry = {};
    const int listed = vfs::read_entry(file->cursor, entry);
    if (entry.name == nullptr) {
        if (listed != 0) return -listed;
        char zero = '\0';
        (void)write_to_process_memory(proc, user_buffer, &zero, 1);
        return 0;
    }
    const char* child_name = entry.name;

    const size_t length = strlen(child_name);
    const size_t to_copy = length < (capacity - 1) ? length : (capacity - 1);
    if (!write_to_process_memory(proc, user_buffer, child_name, to_copy)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    char zero = '\0';
    (void)write_to_process_memory(proc, user_buffer + to_copy, &zero, 1);
    return static_cast<int>(to_copy);
}

int ioctl_handle(process::Process& proc, uint64_t fd, uint64_t request, uint64_t argument) {
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_query);
    if (file == nullptr || file->kind != process::HandleKind::device || file->device == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    return device::ioctl(file->device, file->device_state, request, argument, proc.handles[fd].granted_access);
}

int read_handle(process::Thread& self, uint64_t fd, uint64_t user_buffer, size_t count) {
    process::Process& proc = *self.process;
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_read);
    if (file == nullptr || count == 0) {
        return file == nullptr ? sx::negative_error(SAVANXP_EBADF) : 0;
    }
    if ((file->open_flags & process::open_read) == 0) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    if (!vm::is_user_range_accessible(proc.address_space, user_buffer, count, true)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    switch (file->kind) {
        case process::HandleKind::tty:
            if (tty::main().line_ready) {
                const size_t to_copy = tty::main().pending_length < count ? tty::main().pending_length : count;
                if (!write_to_process_memory(proc, user_buffer, tty::main().pending_line, to_copy)) {
                    return sx::negative_error(SAVANXP_EINVAL);
                }
                memset(tty::main().pending_line, 0, sizeof(tty::main().pending_line));
                tty::main().pending_length = 0;
                tty::main().line_ready = false;
                return static_cast<int>(to_copy);
            }
            if ((file->open_flags & process::open_nonblock) != 0) {
                return sx::negative_error(SAVANXP_EAGAIN);
            }
            self.blocked_io_fd = fd;
            self.blocked_read_buffer = user_buffer;
            self.blocked_read_capacity = count;
            self.state = process::State::blocked_read;
            return process::kBlockedResult;
        case process::HandleKind::vnode:
            return sx::io_result_value(sx::read_file(proc, *file, user_buffer,
                count < sx::kMaxIoCount ? count : sx::kMaxIoCount));
        case process::HandleKind::pipe: {
            int result = detail::try_pipe_read(proc, *file, user_buffer, count);
            if (result == process::kBlockedResult && (file->open_flags & process::open_nonblock) != 0) {
                return sx::negative_error(SAVANXP_EAGAIN);
            }
            if (result == process::kBlockedResult) {
                self.blocked_io_fd = fd;
                self.blocked_read_buffer = user_buffer;
                self.blocked_read_capacity = count;
                self.state = process::State::blocked_read;
            }
            return result;
        }
        case process::HandleKind::device:
            if (pty::is_device(file->device)) return pty::transfer(self, fd, *file, user_buffer, count, false);
            return device::read(file->device, user_buffer, count);
        case process::HandleKind::socket: {
            // Siempre se intenta sin bloquear y, si no hay nada, se estaciona el
            // proceso: el camino bloqueante de net:: gira con hlt en el contexto
            // del que llama, que es el mismo defecto que tenia poll() -- el
            // proceso nunca sale de running y se le carga cada tick de la
            // espera. Ver docs/userland/SYSTEM_MONITORING.md.
            const int result = net::read_socket(file->socket, user_buffer, count, true);
            if (result != sx::negative_error(SAVANXP_EAGAIN)) {
                return result;
            }
            if ((file->open_flags & process::open_nonblock) != 0) {
                return result;
            }
            const uint32_t timeout_ms = net::socket_recv_timeout_ms(file->socket);
            self.blocked_io_fd = fd;
            self.blocked_read_buffer = user_buffer;
            self.blocked_read_capacity = count;
            // wake_deadline_ms 0 = sin vencimiento, igual que en poll y en la espera
            // por objetos; asi SO_RCVTIMEO en 0 (esperar para siempre, que es
            // lo que manda POSIX) no necesita un caso aparte.
            self.wake_deadline_ms = timeout_ms != 0 ? (detail::now_ms() + static_cast<uint64_t>(timeout_ms)) : 0;
            self.state = process::State::blocked_read;
            return process::kBlockedResult;
        }
        default:
            return sx::negative_error(SAVANXP_EBADF);
    }
}

int write_handle(process::Thread& self, uint64_t fd, uint64_t user_buffer, size_t count) {
    process::Process& proc = *self.process;
    object::IoObject* file = detail::fd_to_io_object(proc, fd, object::access_write);
    if (file == nullptr || count == 0) {
        return file == nullptr ? sx::negative_error(SAVANXP_EBADF) : 0;
    }
    if ((file->open_flags & process::open_write) == 0) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    if (!vm::is_user_range_accessible(proc.address_space, user_buffer, count, false)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    switch (file->kind) {
        case process::HandleKind::tty: {
            char scratch[detail::kPipeChunkSize] = {};
            size_t written = 0;
            // What a program prints on the text console is its own in the
            // system log, not the kernel's.
            klog::ScopedSource source(proc.pid, proc.credentials.uid, proc.name);
            while (written < count) {
                const size_t step = (count - written) < sizeof(scratch) ? (count - written) : sizeof(scratch);
                if (!read_from_process_memory(proc, scratch, user_buffer + written, step)) {
                    return sx::negative_error(SAVANXP_EINVAL);
                }
                for (size_t index = 0; index < step; ++index) {
                    tty::write_char(scratch[index]);
                }
                written += step;
            }
            return static_cast<int>(count);
        }
        case process::HandleKind::vnode:
            return sx::io_result_value(sx::write_file(proc, *file, user_buffer,
                count < sx::kMaxIoCount ? count : sx::kMaxIoCount));
        case process::HandleKind::pipe: {
            const bool nonblocking = (file->open_flags & process::open_nonblock) != 0;
            /* No-bloqueante y el registro no entra entero: EAGAIN sin escribir
             * nada. Escribir la parte que cabe desincronizaria al lector, que
             * lee registros de tamano fijo, asi que para lo que entra en el pipe
             * la escritura es atomica (semantica POSIX hasta PIPE_BUF). */
            if (nonblocking && file->pipe != nullptr && count <= detail::kPipeCapacity &&
                file->pipe->reader_refs != 0 &&
                (detail::kPipeCapacity - file->pipe->size) < count) {
                return sx::negative_error(SAVANXP_EAGAIN);
            }
            const int step = detail::pipe_write_chunk(proc, *file->pipe, user_buffer, count, 0);
            if (step == process::kBlockedResult && nonblocking) {
                return sx::negative_error(SAVANXP_EAGAIN);
            }
            if (step == process::kBlockedResult) {
                self.blocked_io_fd = fd;
                self.blocked_write_buffer = user_buffer;
                self.blocked_write_length = count;
                self.blocked_write_progress = 0;
                self.state = process::State::blocked_write;
                return process::kBlockedResult;
            }
            if (step < 0) {
                return step;
            }

            if (static_cast<size_t>(step) == count) {
                return step;
            }
            /* Un fd no-bloqueante nunca debe quedar en blocked_write: se informa
             * lo escrito y el llamador decide. (Con el chequeo atomico de arriba
             * esto solo alcanza a writes mas grandes que el pipe entero.) */
            if (nonblocking) {
                return step;
            }

            self.blocked_io_fd = fd;
            self.blocked_write_buffer = user_buffer;
            self.blocked_write_length = count;
            self.blocked_write_progress = static_cast<uint64_t>(step);
            self.state = process::State::blocked_write;
            return process::kBlockedResult;
        }
        case process::HandleKind::device:
            if (pty::is_device(file->device)) return pty::transfer(self, fd, *file, user_buffer, count, true);
            return device::write(file->device, user_buffer, count);
        case process::HandleKind::socket: {
            const HeldObject held(file);
            return net::write_socket(file->socket, user_buffer, count, (file->open_flags & process::open_nonblock) != 0);
        }
        default:
            return sx::negative_error(SAVANXP_EBADF);
    }
}

int create_pipe(process::Process& proc, uint64_t user_fd_array) {
    if (!vm::is_user_range_accessible(proc.address_space, user_fd_array, sizeof(int) * 2, true)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    process::Pipe* pipe = detail::allocate_pipe();
    if (pipe == nullptr) {
        return sx::negative_error(SAVANXP_ENOMEM);
    }

    object::IoObject* reader = detail::allocate_io_object();
    object::IoObject* writer = detail::allocate_io_object();
    if (reader == nullptr || writer == nullptr) {
        detail::discard_io_object(reader);
        detail::discard_io_object(writer);
        return sx::negative_error(SAVANXP_ENOMEM);
    }

    reader->kind = process::HandleKind::pipe;
    reader->open_flags = process::open_read;
    reader->pipe = pipe;
    writer->kind = process::HandleKind::pipe;
    writer->open_flags = process::open_write;
    writer->pipe = pipe;
    reader->header.destroy = detail::destroy_io_object;
    writer->header.destroy = detail::destroy_io_object;
    pipe->reader_refs = 1;
    pipe->writer_refs = 1;

    const int read_fd = detail::allocate_fd(proc, &reader->header, detail::object_access_for_open_flags(reader->open_flags), object::handle_none);
    if (read_fd < 0) {
        detail::discard_io_object(reader);
        detail::discard_io_object(writer);
        memset(pipe, 0, sizeof(*pipe));
        return read_fd;
    }
    reader = nullptr;
    const int write_fd = detail::allocate_fd(proc, &writer->header, detail::object_access_for_open_flags(writer->open_flags), object::handle_none);
    if (write_fd < 0) {
        (void)close_fd(proc, read_fd);
        detail::discard_io_object(writer);
        return write_fd;
    }
    writer = nullptr;

    const int values[2] = {read_fd, write_fd};
    if (!write_to_process_memory(proc, user_fd_array, values, sizeof(values))) {
        (void)close_fd(proc, read_fd);
        (void)close_fd(proc, write_fd);
        return sx::negative_error(SAVANXP_EINVAL);
    }
    return 0;
}

/*
 * Paso de handles por pipe, al estilo de I_SENDFD de System V: quien tiene el
 * extremo de ESCRITURA le deja un handle a quien tenga el de LECTURA. El permiso
 * es tener el canal -- no hace falta un handle al proceso destino ni una regla de
 * quien puede meterle objetos a quien.
 *
 * Solo viajan objetos que no son IoObjects (secciones, eventos, semaforos,
 * timers): un IoObject compartido arrastraria su offset y, si fuera otro pipe, la
 * cuenta de lectores y escritores. El receptor recibe exactamente el acceso que
 * tenia el emisor, nunca mas.
 */
int pipe_send_handle(process::Process& proc, uint64_t pipe_fd, uint64_t handle_fd) {
    object::IoObject* file = detail::fd_to_io_object(proc, pipe_fd, object::access_write);
    if (file == nullptr || file->kind != process::HandleKind::pipe || file->pipe == nullptr ||
        (file->open_flags & process::open_write) == 0) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    object::Header* handle_object = detail::lookup_handle(proc, handle_fd, object::access_none);
    if (handle_object == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    // Streams and ports do not travel (see native_pipe_send_handle).
    if (handle_object->type == object::Type::io || handle_object->type == object::Type::port) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    process::Pipe& pipe = *file->pipe;
    if (pipe.reader_refs == 0) {
        return sx::negative_error(SAVANXP_EPIPE);
    }
    if (pipe.handle_count >= process::kPipeHandleQueueCapacity) {
        return sx::negative_error(SAVANXP_EAGAIN);
    }

    const uint32_t tail = (pipe.handle_head + pipe.handle_count) % process::kPipeHandleQueueCapacity;
    object::retain(handle_object);
    pipe.handles[tail] = handle_object;
    pipe.handle_access[tail] = proc.handles[handle_fd].granted_access;
    pipe.handle_count += 1u;
    return 0;
}

// Nunca bloquea: el protocolo que usa el pipe anuncia el handle con sus propios
// registros, asi que una cola vacia es un error del que llama, no una espera.
int pipe_receive_handle(process::Process& proc, uint64_t pipe_fd) {
    object::IoObject* file = detail::fd_to_io_object(proc, pipe_fd, object::access_read);
    if (file == nullptr || file->kind != process::HandleKind::pipe || file->pipe == nullptr ||
        (file->open_flags & process::open_read) == 0) {
        return sx::negative_error(SAVANXP_EBADF);
    }

    process::Pipe& pipe = *file->pipe;
    if (pipe.handle_count == 0) {
        return sx::negative_error(SAVANXP_EAGAIN);
    }

    object::Header* handle_object = pipe.handles[pipe.handle_head];
    const int fd = detail::allocate_fd(proc, handle_object, pipe.handle_access[pipe.handle_head], object::handle_none);
    if (fd < 0) {
        // Sin lugar en la tabla el handle se queda en la cola: el receptor puede
        // cerrar algo y reintentar.
        return fd;
    }
    // allocate_fd tomo su propia referencia; la de la cola se suelta.
    object::release(pipe.handles[pipe.handle_head]);
    pipe.handle_access[pipe.handle_head] = object::access_none;
    pipe.handle_head = (pipe.handle_head + 1u) % process::kPipeHandleQueueCapacity;
    pipe.handle_count -= 1u;
    return fd;
}

int create_timer_handle(process::Process& proc, uint32_t flags) {
    object::TimerObject* timer_object = sx::create_timer((flags & SAVANXP_TIMER_MANUAL_RESET) != 0);
    if (timer_object == nullptr) {
        return sx::negative_error(SAVANXP_ENOMEM);
    }

    const uint32_t access = object::access_query | object::access_modify | object::access_synchronize;
    const int handle = detail::allocate_fd(proc, &timer_object->header, access, object::handle_none);
    if (handle < 0) {
        object::Header* header = &timer_object->header;
        object::release(header);
        return handle;
    }
    return handle;
}

int set_timer_handle(process::Process& proc, uint64_t fd, uint64_t due_ms, uint64_t period_ms) {
    object::Header* handle_object = detail::lookup_handle(proc, fd, object::access_modify);
    object::TimerObject* timer_object = object::as_timer(handle_object);
    if (timer_object == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }

    const uint64_t now = detail::now_ms();
    sx::set_timer(timer_object, now + due_ms, period_ms);
    if (due_ms == 0) {
        sx::poll_timers(now, detail::wake_waiters_for_object);
    }
    return 0;
}

int cancel_timer_handle(process::Process& proc, uint64_t fd) {
    object::Header* handle_object = detail::lookup_handle(proc, fd, object::access_modify);
    object::TimerObject* timer_object = object::as_timer(handle_object);
    if (timer_object == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }

    sx::cancel_timer(timer_object);
    return 0;
}

int create_semaphore_handle(process::Process& proc, int32_t initial_count, int32_t max_count) {
    if (max_count <= 0 || initial_count < 0 || initial_count > max_count) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    object::SemaphoreObject* semaphore_object = sx::create_semaphore(initial_count, max_count);
    if (semaphore_object == nullptr) {
        return sx::negative_error(SAVANXP_ENOMEM);
    }

    const uint32_t access = object::access_query | object::access_modify | object::access_synchronize;
    const int handle = detail::allocate_fd(proc, &semaphore_object->header, access, object::handle_none);
    if (handle < 0) {
        object::Header* header = &semaphore_object->header;
        object::release(header);
        return handle;
    }
    return handle;
}

int release_semaphore_handle(process::Process& proc, uint64_t fd, uint32_t release_count) {
    object::Header* handle_object = detail::lookup_handle(proc, fd, object::access_modify);
    object::SemaphoreObject* semaphore_object = object::as_semaphore(handle_object);
    if (semaphore_object == nullptr) {
        return sx::negative_error(SAVANXP_EBADF);
    }
    if (release_count == 0 || release_count > 0x7fffffffu) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    int32_t previous_count = 0;
    if (!sx::release_semaphore(semaphore_object, static_cast<int32_t>(release_count), &previous_count)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    detail::wake_waiters_for_object(handle_object);
    return previous_count;
}

int wait_on_many_handles(process::Thread& self, uint64_t user_handles, size_t count, bool wait_all, int64_t timeout_ms) {
    process::Process& proc = *self.process;
    if (count == 0 || count > process::kMaxWaitHandles) {
        return sx::negative_error(SAVANXP_EINVAL);
    }
    if (!vm::is_user_range_accessible(proc.address_space, user_handles, count * sizeof(int32_t), false)) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    int32_t raw_handles[process::kMaxWaitHandles] = {};
    if (!read_from_process_memory(proc, raw_handles, user_handles, count * sizeof(int32_t))) {
        return sx::negative_error(SAVANXP_EINVAL);
    }

    object::Header* handles[process::kMaxWaitHandles] = {};
    for (size_t index = 0; index < count; ++index) {
        if (raw_handles[index] < 0) {
            return sx::negative_error(SAVANXP_EBADF);
        }
        handles[index] = detail::lookup_handle(proc, static_cast<uint64_t>(raw_handles[index]), object::access_synchronize);
        if (handles[index] == nullptr) {
            return sx::negative_error(SAVANXP_EBADF);
        }
        if (!sx::is_wait_target(handles[index])) {
            return sx::negative_error(SAVANXP_EINVAL);
        }
    }

    return detail::begin_object_wait(self, handles, count, wait_all, timeout_ms);
}

} // namespace process

// --- poll() (rebanada C de aislamiento) --------------------------------------
//
// El pedido de poll es estado de POSIX y la reevaluacion tambien: el kernel
// solo entrega cualquier proceso estacionado (subsystem::recheck_parked_process)
// y aqui se decide si era un poll y si ya hay algo o se vencio el plazo.

namespace posix {

// Devuelve los revents al arreglo del proceso. Es el unico momento en que el
// camino de poll toca memoria de usuario de un proceso que no esta corriendo.
bool commit_poll_entries(ThreadState& state, process::Process& proc) {
    if (state.poll_count == 0) {
        return true;
    }
    return write_to_process_memory(
        proc, state.poll_user_fds, state.poll_entries, state.poll_count * sizeof(savanxp_pollfd)) != 0;
}

// Recorre la copia en kernel del pedido y deja los revents ahi mismo. No toca
// memoria de usuario ni el estado del proceso: sirve igual para el que esta
// llamando a poll que para uno ya parado, que es de donde lo llama el tick.
int evaluate_poll_entries(ThreadState& state, process::Process& proc) {
    int ready = 0;

    for (size_t index = 0; index < state.poll_count; ++index) {
        savanxp_pollfd& entry = state.poll_entries[index];

        entry.revents = 0;
        if (entry.fd < 0) {
            continue;
        }

        object::IoObject* file = process::detail::fd_to_io_object(proc, static_cast<uint64_t>(entry.fd), object::access_synchronize);
        if (file != nullptr) {
            entry.revents = process::detail::poll_open_file(file, entry.events);
        } else if ((entry.events & SAVANXP_POLLIN) != 0) {
            // Waitable kernel objects (events, timers) are not IoObjects but
            // can still be polled: report POLLIN when the object is signaled.
            object::Header* waitable =
                process::detail::lookup_handle(proc, static_cast<uint64_t>(entry.fd), object::access_synchronize);
            if (waitable != nullptr && object::can_satisfy_wait(waitable)) {
                entry.revents = static_cast<short>(SAVANXP_POLLIN);
            }
        }
        if (entry.revents != 0) {
            ++ready;
        }
    }
    return ready;
}

// The hook the kernel calls on the tick and on every wakeup by event.
// `honour_deadline` tells the two entries apart: the tick also has to expire
// deadlines, an event only looks for data.
void recheck_parked_poll(process::Thread& thread, uint64_t now_ms, bool honour_deadline) {
    process::Process& proc = *thread.process;
    ThreadState* const owned = posix::existing_thread_state(thread);
    if (owned == nullptr) {
        return;
    }
    if (owned->sync_active) {
        const auto completion = block::writeback_completion(owned->sync_ticket);
        if (completion == block::WritebackCompletion::pending) return;
        owned->sync_active = 0;
        process::detail::complete_blocked_wait(thread,completion == block::WritebackCompletion::complete ?
            0 : sx::negative_error(SAVANXP_EIO));
        return;
    }
    if (!owned->poll_active) return;

    const int ready = posix::evaluate_poll_entries(*owned, proc);
    const bool expired = honour_deadline && thread.wake_deadline_ms != 0 && thread.wake_deadline_ms <= now_ms;
    if (ready == 0 && !expired) {
        return;
    }

    // El commit puede fallar solo si el proceso dejo de tener mapeado su propio
    // arreglo, que estando parado no puede pasar; si pasara, se lo despierta con
    // el error en vez de dejarlo esperando para siempre.
    const bool committed = posix::commit_poll_entries(*owned, proc);
    owned->poll_user_fds = 0;
    owned->poll_count = 0;
    owned->poll_active = 0;
    process::detail::complete_blocked_wait(thread, committed ? ready : sx::negative_error(SAVANXP_EINVAL));
}

} // namespace posix


namespace posix {

bool current_directory(const process::Process& proc, char* out, size_t capacity) {
    const ProcessState* const owned = state(proc);
    if (owned == nullptr || owned->cwd == nullptr) {
        if (capacity < 2) {
            return false;
        }
        out[0] = '/';
        out[1] = '\0';
        return true;
    }
    return vfs::path_of(*owned->cwd, out, capacity);
}

void state_copied(process::Process& proc) {
    ProcessState* const owned = state(proc);
    if (owned != nullptr && owned->cwd != nullptr) {
        vfs::retain(*owned->cwd);
    }
}

void state_released(process::Process& proc) {
    ProcessState* const owned = state(proc);
    if (owned != nullptr && owned->cwd != nullptr) {
        vfs::release(*owned->cwd);
        owned->cwd = nullptr;
    }
}

} // namespace posix
