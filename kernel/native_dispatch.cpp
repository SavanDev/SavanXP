#include "kernel/process.hpp"
#include "kernel/pty.hpp"

#include <stddef.h>
#include <stdint.h>

#include "arch/cpu.hpp"
#include "abi/savanxp_native_abi.h"
#include "kernel/audio_device.hpp"
#include "kernel/block.hpp"
#include "kernel/console.hpp"
#include "kernel/device.hpp"
#include "kernel/pty.hpp"
#include "kernel/display.hpp"
#include "kernel/file_lock.hpp"
#include "kernel/gpu_device.hpp"
#include "kernel/heap.hpp"
#include "kernel/inventory.hpp"
#include "kernel/iud.hpp"
#include "kernel/lifecycle_selftest.hpp"
#include "kernel/klog.hpp"
#include "kernel/object.hpp"
#include "kernel/net.hpp"
#include "kernel/nic.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/random.hpp"
#include "kernel/random_crypto.hpp"
#include "kernel/rtc.hpp"
#include "kernel/string.hpp"
#include "kernel/storage.hpp"
#include "kernel/sx.hpp"
#include "kernel/timer.hpp"
#include "kernel/tty.hpp"
#include "kernel/ui.hpp"
#include "kernel/vfs.hpp"

namespace process {

namespace {

class NativeIoReference {
public:
    explicit NativeIoReference(object::IoObject* file) : object_(&file->header) { object::retain(object_); }
    ~NativeIoReference() { object::release(object_); }
private:
    object::Header* object_;
};

/* --- Handles and I/O for native processes ---------------------------------
 *
 * Built on the kernel's own cores (handle table, pipe chunking, device
 * dispatch), not on the POSIX translation: a native process reads a pipe the
 * way the kernel defines a pipe, and the POSIX layer's tty, file and socket
 * semantics stay where they belong. Blocking parks the process exactly as the
 * POSIX side does (blocked_read/blocked_write), so the existing wakeups --
 * a write making room, a reader appearing -- serve both. */

int native_close(Process& proc, uint64_t handle) {
    const sx_status status = sx::close_handle(proc, handle);
    return status != sx::kStatusOk ? sx::negative_error(status) : 0;
}

int native_duplicate(Process& proc, uint64_t handle) {
    uint32_t access = object::access_none;
    uint32_t flags = object::handle_none;
    object::Header* target = detail::lookup_handle_retained(proc, handle, object::access_query, &access, &flags);
    if (target == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    const int fd = detail::allocate_fd(proc, target, access, flags);
    object::release(target);
    return fd;
}

int native_read(Thread& self, uint64_t handle, uint64_t user_buffer, size_t count) {
    Process& proc = *self.process;
    object::IoObject* file = detail::fd_to_io_object(proc, handle, object::access_read);
    if (file == nullptr || (file->open_flags & open_read) == 0) {
        return sx::negative_error(SX_EBADF);
    }
    if (count == 0) {
        return 0;
    }
    if (!sx::validate_user_range(user_buffer, count, true)) {
        return sx::negative_error(SX_EINVAL);
    }
    if (file->kind == HandleKind::socket) {
        NativeIoReference held(file);
        return net::read_socket(file->socket, user_buffer, count, true);
    }
    if (file->kind == HandleKind::device) {
        if (pty::is_device(file->device)) return pty::transfer(self, handle, *file, user_buffer, count, false);
        return device::read(file->device, user_buffer, count);
    }
    if (file->kind == HandleKind::vnode) {
        return sx::io_result_value(sx::read_file(proc, *file, user_buffer,
            count < sx::kMaxIoCount ? count : sx::kMaxIoCount));
    }
    if (file->kind != HandleKind::pipe) {
        return sx::negative_error(SX_EBADF);
    }
    return detail::pipe_read_op(self, handle, file, user_buffer, count);
}

// SXN_SYS_READ_FILE_AT / WRITE_FILE_AT: a read or write at `position` that
// leaves the handle's offset alone (docs/kernel/KERNEL_NATIVE_API.md, slice
// 38). The handle needs the access the plain call needs; `append` says what
// a write does on a handle opened for append (sx::AppendHandle).
int native_transfer_at(Process& proc, uint64_t handle, uint64_t user_buffer, size_t count, uint64_t position,
                       bool write, sx::AppendHandle append) {
    object::IoObject* file =
        detail::fd_to_io_object(proc, handle, write ? object::access_write : object::access_read);
    if (file == nullptr || (file->open_flags & (write ? open_write : open_read)) == 0) {
        return sx::negative_error(SX_EBADF);
    }
    if (count != 0 && !sx::validate_user_range(user_buffer, count, !write)) {
        return sx::negative_error(SX_EINVAL);
    }
    const size_t capped = count < sx::kMaxIoCount ? count : sx::kMaxIoCount;
    const sx::IoResult result = write ? sx::write_file_at(proc, *file, position, user_buffer, capped, append)
                                      : sx::read_file_at(proc, *file, position, user_buffer, capped);
    return sx::io_result_value(result);
}

int native_write(Thread& self, uint64_t handle, uint64_t user_buffer, size_t count, bool may_block = true) {
    Process& proc = *self.process;
    object::IoObject* file = detail::fd_to_io_object(proc, handle, object::access_write);
    if (file == nullptr || (file->open_flags & open_write) == 0) {
        return sx::negative_error(SX_EBADF);
    }
    if (count == 0) {
        return 0;
    }
    if (!sx::validate_user_range(user_buffer, count, false)) {
        return sx::negative_error(SX_EINVAL);
    }
    if (file->kind == HandleKind::socket) {
        NativeIoReference held(file);
        return net::write_socket(file->socket, user_buffer, count, true);
    }
    if (file->kind == HandleKind::device) {
        if (pty::is_device(file->device)) return pty::transfer(self, handle, *file, user_buffer, count, true, may_block);
        return device::write(file->device, user_buffer, count);
    }
    if (file->kind == HandleKind::vnode) {
        return sx::io_result_value(sx::write_file(proc, *file, user_buffer,
            count < sx::kMaxIoCount ? count : sx::kMaxIoCount));
    }
    if (file->kind == HandleKind::tty) {
        // The text console a shell handed down as standard output: written
        // as the POSIX write does, and logged under the program, not the kernel.
        char scratch[detail::kPipeChunkSize] = {};
        size_t written = 0;
        klog::ScopedSource source(proc.pid, proc.credentials.uid, proc.name);
        while (written < count) {
            const size_t step = (count - written) < sizeof(scratch) ? (count - written) : sizeof(scratch);
            if (!sx::copy_from_user(scratch, user_buffer + written, step)) {
                return sx::negative_error(SX_EINVAL);
            }
            for (size_t index = 0; index < step; ++index) {
                tty::write_char(scratch[index]);
            }
            written += step;
        }
        return static_cast<int>(count);
    }
    if (file->kind != HandleKind::pipe || file->pipe == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    return detail::pipe_write_op(self, handle, file, user_buffer, count, may_block);
}

/* Native sockets use the network core directly, with no POSIX state. */
int native_socket_create(Process& proc, uint64_t type) {
    if (type != SXN_SOCKET_TCP && type != SXN_SOCKET_UDP) return -SX_EINVAL;
    net::Socket* socket = nullptr;
    int result = net::create_socket(SAVANXP_AF_INET,
        type == SXN_SOCKET_TCP ? SAVANXP_SOCK_STREAM : SAVANXP_SOCK_DGRAM, 0, socket, true);
    if (result < 0) return result;
    object::IoObject* file = detail::allocate_io_object();
    if (!file) { net::close_socket(socket); return -SX_ENOMEM; }
    file->kind = HandleKind::socket;
    file->open_flags = open_read | open_write | open_nonblock;
    file->socket = socket;
    file->header.destroy = detail::destroy_io_object;
    result = detail::allocate_fd(proc, &file->header,
        detail::object_access_for_open_flags(file->open_flags), object::handle_none);
    if (result < 0) { net::close_socket(socket); detail::discard_io_object(file); }
    return result;
}

int native_socket_call(Process& proc, uint64_t call, uint64_t handle, uint64_t arg) {
    const uint32_t access = call == SXN_SYS_SOCKET_RECVFROM ? object::access_read :
        (call == SXN_SYS_SOCKET_STATUS ? object::access_query : object::access_write);
    object::IoObject* file = detail::fd_to_io_object(proc, handle, access);
    if (!file || file->kind != HandleKind::socket) return -SX_EBADF;
    // Hold the socket across core operations and a concurrent sibling close.
    NativeIoReference held(file);
    int result = -SX_EINVAL;
    static_assert(sizeof(sxn_ipv4_endpoint) == sizeof(savanxp_sockaddr_in));
    static_assert(offsetof(sxn_ipv4_endpoint, port) == offsetof(savanxp_sockaddr_in, port));
    if (call == SXN_SYS_SOCKET_BIND) result = net::bind_socket(file->socket, arg);
    else if (call == SXN_SYS_SOCKET_CONNECT) result = net::connect_socket(file->socket, arg, 0, true);
    else if (call == SXN_SYS_SOCKET_STATUS) { net::poll(); result = net::socket_status(file->socket); }
    else {
        sxn_datagram request = {};
        if (sx::copy_from_user(&request, arg, sizeof(request))) {
            if (call == SXN_SYS_SOCKET_SENDTO)
                result = net::sendto_socket(file->socket, request.buffer, request.size, request.endpoint, true);
            else result = net::recvfrom_socket(file->socket, request.buffer, request.size, request.endpoint, 0, true);
        }
    }
    return result;
}

int native_wait_io(Thread& self, uint64_t user_entries, uint64_t count, int64_t timeout_ms) {
    if (!count || count > kMaxWaitHandles) return -SX_EINVAL;
    sxn_io_interest entries[kMaxWaitHandles] = {};
    object::Header* objects[kMaxWaitHandles] = {};
    uint32_t interests[kMaxWaitHandles] = {};
    if (!sx::copy_from_user(entries, user_entries, count * sizeof(entries[0]))) return -SX_EINVAL;
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].handle < 0) return -SX_EBADF;
        interests[i] = entries[i].interests;
        if (interests[i] & ~(SXN_IO_READ | SXN_IO_WRITE | SXN_IO_ERROR)) return -SX_EINVAL;
        uint32_t access = object::access_synchronize;
        if (interests[i] & SXN_IO_READ) access |= object::access_read;
        if (interests[i] & SXN_IO_WRITE) access |= object::access_write;
        objects[i] = detail::lookup_handle(*self.process, entries[i].handle, access);
        if (!objects[i]) return -SX_EBADF;
        if (!interests[i]) { if (!sx::is_waitable(objects[i])) return -SX_EINVAL; }
        else {
            object::IoObject* file = object::as_io(objects[i]);
            if (!file || ((interests[i] & SXN_IO_READ) && !(file->open_flags & open_read)) ||
                ((interests[i] & SXN_IO_WRITE) && !(file->open_flags & open_write))) return -SX_EINVAL;
        }
    }
    return detail::begin_object_wait(self, objects, count, false, timeout_ms, interests);
}

/* Open existing regular files only, never emptying them; query access never
 * grants read access, and append needs write access. */
int native_open_file(Process& proc, uint64_t user_path, uint32_t access) {
    vfs::PathBuffer path;
    if (path == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }
    if ((access & ~(SXN_FILE_READ | SXN_FILE_WRITE | SXN_FILE_APPEND)) != 0 ||
        (access & (SXN_FILE_WRITE | SXN_FILE_APPEND)) == SXN_FILE_APPEND) {
        return sx::negative_error(SX_EINVAL);
    }
    const sx_status copied = sx::copy_user_path_from(proc, user_path, path, path.capacity());
    if (copied != sx::kStatusOk) {
        return sx::negative_error(copied);
    }
    if (path[0] != '/') {
        return sx::negative_error(SX_EINVAL);
    }
    if ((access & SXN_FILE_WRITE) != 0) {
        // The type before the write open, which would give a memory node
        // storage of its own.
        vfs::Vnode* existing = nullptr;
        const int found = vfs::open(proc.credentials, path, 0, 0, existing);
        if (found != 0) return sx::negative_error(static_cast<sx_status>(found));
        if (existing->type == vfs::NodeType::directory) return sx::negative_error(SX_EISDIR);
        if (existing->type != vfs::NodeType::file || existing->backend == vfs::Backend::device)
            return sx::negative_error(SX_EINVAL);
    }
    object::IoObject* file = nullptr;
    const uint32_t flags = ((access & SXN_FILE_READ) ? SAVANXP_OPEN_READ : 0u) |
        ((access & SXN_FILE_WRITE) ? SAVANXP_OPEN_WRITE : 0u) |
        ((access & SXN_FILE_APPEND) ? SAVANXP_OPEN_APPEND : 0u);
    const sx_status status = sx::open_file(proc.credentials, path, flags, 0, sx::open_accept_file, file);
    if (status != sx::kStatusOk) return sx::negative_error(status);
    const int handle = detail::allocate_fd(proc, &file->header,
        detail::object_access_for_open_flags(file->open_flags), object::handle_none);
    if (handle < 0) detail::discard_io_object(file);
    return handle;
}

/* What a call changed is on the disk before it returns, as POSIX's fsync has
 * it: the volume's writes are queued in order and the thread parks until the
 * queue passes them. Draining it here would hold the kernel lock for as long
 * as the disk takes. 0, an error, or kBlockedResult when the thread parked. */
int sync_volume_of(Thread& self, const char* path) {
    const size_t mount = fs::owner_of(path);
    if (mount == fs::kInvalidMount) {
        return 0;
    }
    uint64_t ticket = 0;
    if (!fs::sync_deferred(mount) || !block::writeback_checkpoint(ticket)) {
        return sx::negative_error(SX_EIO);
    }
    const auto completion = block::writeback_completion(ticket);
    if (completion == block::WritebackCompletion::pending) {
        return detail::park_for_writeback(self, ticket);
    }
    return completion == block::WritebackCompletion::complete ? 0 : sx::negative_error(SX_EIO);
}

int native_write_file(Thread& self, uint64_t user_path, uint64_t user_bytes, size_t count) {
    Process& proc = *self.process;
    vfs::PathBuffer path;
    if (path == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }
    uint8_t bytes[SXN_WRITE_FILE_MAX];
    if (count > sizeof(bytes)) {
        return sx::negative_error(SX_EINVAL);
    }
    const sx_status copied = sx::copy_user_path_from(proc, user_path, path, path.capacity());
    if (copied != sx::kStatusOk) {
        return sx::negative_error(copied);
    }
    if (path[0] != '/' || (count && !sx::copy_from_user(bytes, user_bytes, count))) {
        return sx::negative_error(SX_EINVAL);
    }
    // Check type before a write open can mutate a device or directory.
    vfs::Vnode* node = nullptr;
    int found = vfs::open(proc.credentials, path, 0, 0, node);
    if (node && node->type == vfs::NodeType::directory) return sx::negative_error(SX_EISDIR);
    if (node && (node->type != vfs::NodeType::file || node->backend == vfs::Backend::device))
        return sx::negative_error(SX_EINVAL);
    if (!node && found != SX_ENOENT)
        return sx::negative_error(static_cast<sx_status>(found));
    found = vfs::open(proc.credentials, path, SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE, 0600, node);
    if (found != 0) return sx::negative_error(static_cast<sx_status>(found));
    if (count == 0) {
        const int emptied = vfs::truncate(proc.credentials, path, 0);
        if (emptied != 0) return sx::negative_error(static_cast<sx_status>(emptied));
    } else {
        const vfs::Transfer written = vfs::write(*node, 0, bytes, count, true);
        if (written.length != count) {
            return sx::negative_error(static_cast<sx_status>(written.error != 0 ? written.error : SX_EIO));
        }
    }
    return sync_volume_of(self, path);
}

// The absolute path at user_path into `path`, or why not.
sx_status native_absolute_path(Process& proc, uint64_t user_path, vfs::PathBuffer& path) {
    if (path == nullptr) {
        return SX_ENOMEM;
    }
    const sx_status copied = sx::copy_user_path_from(proc, user_path, path, path.capacity());
    if (copied != sx::kStatusOk) {
        return copied;
    }
    return path[0] == '/' ? sx::kStatusOk : SX_EINVAL;
}

void fill_file_info(const vfs::Vnode& node, sxn_file_info& info) {
    memset(&info, 0, sizeof(info));
    const vfs::Ownership owner = vfs::ownership_of(node);
    info.mode = owner.mode & vfs::kModePermissions;
    if (node.backend == vfs::Backend::volume && !node.writable) {
        info.mode &= ~0222u;
    }
    if (node.backend == vfs::Backend::device) {
        info.type = SXN_FILE_TYPE_DEVICE;
    } else if (node.type == vfs::NodeType::directory) {
        info.type = SXN_FILE_TYPE_DIRECTORY;
    } else if (node.type == vfs::NodeType::symlink) {
        info.type = SXN_FILE_TYPE_LINK;
        info.mode = 0777u;
        info.size = node.size;
    } else {
        info.type = SXN_FILE_TYPE_FILE;
        info.size = node.size;
    }
    info.uid = owner.uid;
    info.gid = owner.gid;
    info.mtime = node.mtime;
}

// Writes min(size, sizeof(T)) bytes of `value` to the caller.
template <typename T>
int copy_versioned_out(Process& proc, uint64_t user_out, size_t size, const T& value) {
    const size_t count = size < sizeof(value) ? size : sizeof(value);
    if (!sx::validate_user_range(user_out, count, true) ||
        !process::write_to_process_memory(proc, user_out, &value, count)) {
        return sx::negative_error(SX_EINVAL);
    }
    return 0;
}

int native_query_path(Process& proc, uint64_t user_path, uint64_t user_out, size_t size) {
    vfs::PathBuffer path;
    const sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    if (size < SXN_FILE_INFO_V1_SIZE) {
        return sx::negative_error(SX_EINVAL);
    }
    // A query open: reaching the node is the whole check, as for stat.
    vfs::Vnode* node = nullptr;
    const int found = vfs::open(proc.credentials, path, 0, 0, node);
    if (found != 0) {
        return sx::negative_error(static_cast<sx_status>(found));
    }
    sxn_file_info info;
    fill_file_info(*node, info);
    return copy_versioned_out(proc, user_out, size, info);
}

int native_query_link(Process& proc, uint64_t user_path, uint64_t user_out, size_t size) {
    vfs::PathBuffer path;
    const sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    if (size < SXN_FILE_INFO_V1_SIZE) {
        return sx::negative_error(SX_EINVAL);
    }
    const vfs::Vnode* node = nullptr;
    const int found = vfs::lookup_nofollow(proc.credentials, path, node);
    if (found != 0) {
        return sx::negative_error(static_cast<sx_status>(found));
    }
    sxn_file_info info;
    fill_file_info(*node, info);
    return copy_versioned_out(proc, user_out, size, info);
}

int native_read_link(Process& proc, uint64_t user_path, uint64_t user_buffer, size_t capacity) {
    vfs::PathBuffer path;
    const sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    // The same call and checks as POSIX's readlink.
    return process::readlink_path(proc, path, user_buffer, capacity);
}

int native_make_link(Process& proc, uint64_t user_target, uint64_t user_path) {
    vfs::PathBuffer target;
    vfs::PathBuffer path;
    if (target == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }
    sx_status status = sx::copy_user_path_from(proc, user_target, target, vfs::kMaxPathLength);
    if (status == sx::kStatusOk) {
        status = native_absolute_path(proc, user_path, path);
    }
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    return process::symlink_path(proc, target, path);
}

static_assert(SXN_DIR_WATCH_FILE_NAME == vfs::kChangeFileName &&
              SXN_DIR_WATCH_DIR_NAME == vfs::kChangeDirName &&
              SXN_DIR_WATCH_WRITE == vfs::kChangeWrite &&
              SXN_DIR_WATCH_SIZE == vfs::kChangeSize &&
              SXN_DIR_WATCH_ATTRIB == vfs::kChangeAttrib,
              "SXN_DIR_WATCH_* must match vfs::kChange*");

int native_open_directory(Process& proc, uint64_t user_path) {
    vfs::PathBuffer path;
    const sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    vfs::Vnode* node = nullptr;
    const int found = vfs::open(proc.credentials, path, 0, 0, node);
    if (found != 0) {
        return sx::negative_error(static_cast<sx_status>(found));
    }
    if (node->type != vfs::NodeType::directory || node->backend == vfs::Backend::device) {
        return sx::negative_error(SX_ENOTDIR);
    }
    object::IoObject* directory = nullptr;
    const sx_status opened = sx::open_file(proc.credentials, path, SAVANXP_OPEN_READ, 0,
        sx::open_accept_directory, directory);
    if (opened != sx::kStatusOk) {
        return sx::negative_error(opened);
    }
    const int handle = detail::allocate_fd(proc, &directory->header,
        detail::object_access_for_open_flags(directory->open_flags), object::handle_none);
    if (handle < 0) detail::discard_io_object(directory);
    return handle;
}

int native_read_directory(Process& proc, uint64_t handle, uint64_t user_out, size_t size) {
    object::IoObject* directory = detail::fd_to_io_object(proc, handle, object::access_read);
    if (directory == nullptr || directory->kind != HandleKind::vnode || directory->node == nullptr ||
        directory->node->type != vfs::NodeType::directory) {
        return sx::negative_error(SX_EBADF);
    }
    if (size < SXN_DIRECTORY_ENTRY_V1_SIZE) {
        return sx::negative_error(SX_EINVAL);
    }
    const vfs::Vnode* child = nullptr;
    const char* child_name = nullptr;
    const int listed = vfs::next_entry(directory->cursor, child, child_name);
    if (child == nullptr) {
        return -listed;
    }
    // On the heap: the entry carries a 256-byte name.
    sxn_directory_entry* entry = static_cast<sxn_directory_entry*>(heap::allocate(sizeof(sxn_directory_entry)));
    if (entry == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }
    fill_file_info(*child, entry->info);
    // A symbolic link is listed as what it leads to, as QUERY_PATH sees it,
    // so a listing's types stay file and directory; only one that leads
    // nowhere (dangling, a loop) is listed as SXN_FILE_TYPE_LINK.
    if (child->type == vfs::NodeType::symlink) {
        vfs::PathBuffer link_path;
        const vfs::Vnode* target = nullptr;
        if (link_path != nullptr && vfs::path_of(*directory->node, link_path, link_path.capacity())) {
            const size_t used = strlen(link_path);
            const size_t name_length = strlen(child_name);
            if (used + 1 + name_length < link_path.capacity()) {
                size_t at = used;
                if (at > 1) {
                    link_path[at++] = '/';
                }
                memcpy(link_path + at, child_name, name_length + 1);
                // As for stat: the caller must be able to reach the target.
                if (vfs::lookup(link_path, target) == 0 && target != nullptr &&
                    vfs::check_access(proc.credentials, link_path, 0) == 0) {
                    fill_file_info(*target, entry->info);
                }
            }
        }
    }
    memset(entry->name, 0, sizeof(entry->name));
    const size_t length = strlen(child_name);
    memcpy(entry->name, child_name, length < sizeof(entry->name) ? length : sizeof(entry->name) - 1);
    const int copied = copy_versioned_out(proc, user_out, size, *entry);
    heap::free(entry);
    return copied == 0 ? 1 : copied;
}

int native_create_file(Process& proc, uint64_t user_path, uint64_t disposition) {
    vfs::PathBuffer path;
    const sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    const uint32_t mode = (disposition & SXN_CREATE_EXECUTABLE) != 0 ? 0700 : 0600;
    const uint32_t read = (disposition & SXN_CREATE_READ) != 0 ? SAVANXP_OPEN_READ : 0u;
    disposition &= ~static_cast<uint64_t>(SXN_CREATE_EXECUTABLE | SXN_CREATE_READ);
    if (disposition != SXN_CREATE_NEW && disposition != SXN_CREATE_ALWAYS) {
        return sx::negative_error(SX_EINVAL);
    }
    // The type is checked before the write open, which would empty the node.
    vfs::Vnode* existing = nullptr;
    const int found = vfs::open(proc.credentials, path, 0, 0, existing);
    if (existing != nullptr) {
        if (existing->type == vfs::NodeType::directory) return sx::negative_error(SX_EISDIR);
        if (existing->type != vfs::NodeType::file || existing->backend == vfs::Backend::device)
            return sx::negative_error(SX_EINVAL);
        if (disposition == SXN_CREATE_NEW) return sx::negative_error(SX_EEXIST);
    } else if (found != SX_ENOENT) {
        return sx::negative_error(static_cast<sx_status>(found));
    }
    object::IoObject* file = nullptr;
    const sx_status opened = sx::open_file(proc.credentials, path,
        read | SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE | SAVANXP_OPEN_TRUNCATE, mode, sx::open_accept_file, file);
    if (opened != sx::kStatusOk) {
        return sx::negative_error(opened);
    }
    const int handle = detail::allocate_fd(proc, &file->header,
        detail::object_access_for_open_flags(file->open_flags), object::handle_none);
    if (handle < 0) detail::discard_io_object(file);
    return handle;
}

int native_flush_file(Thread& self, uint64_t handle) {
    Process& proc = *self.process;
    object::IoObject* file = detail::fd_to_io_object(proc, handle, object::access_write);
    if (file == nullptr || file->kind != HandleKind::vnode || file->node == nullptr ||
        file->node->type != vfs::NodeType::file || (file->open_flags & open_write) == 0) {
        return sx::negative_error(SX_EBADF);
    }
    vfs::PathBuffer path;
    if (path == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }
    // A file unlinked while open has no path and nothing left to flush.
    if (!vfs::path_of(*file->node, path, path.capacity())) {
        return 0;
    }
    return sync_volume_of(self, path);
}

// A regular file handle of the caller, with at least `access`; nullptr for
// any other handle.
object::IoObject* file_handle(Process& proc, uint64_t handle, uint32_t access) {
    object::IoObject* file = detail::fd_to_io_object(proc, handle, access);
    if (file == nullptr || file->kind != HandleKind::vnode || file->node == nullptr) {
        return nullptr;
    }
    return file;
}

// 64-bit: the position does not fit the int the other calls return.
int64_t native_seek_file(Process& proc, uint64_t handle, uint64_t offset, uint64_t origin) {
    object::IoObject* file = file_handle(proc, handle, object::access_query);
    if (file == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    sx::SeekOrigin from = sx::SeekOrigin::start;
    switch (origin) {
        case SXN_SEEK_START:
            break;
        case SXN_SEEK_CURRENT:
            from = sx::SeekOrigin::current;
            break;
        case SXN_SEEK_END:
            from = sx::SeekOrigin::end;
            break;
        default:
            return sx::negative_error(SX_EINVAL);
    }
    uint64_t position = 0;
    const sx_status status = sx::seek_file(*file, static_cast<int64_t>(offset), from, position);
    return status != sx::kStatusOk ? sx::negative_error(status) : static_cast<int64_t>(position);
}

uint64_t file_revision(const vfs::Vnode& node) {
    return (static_cast<uint64_t>(vfs::node_number(node)) << 32) | node.content_generation;
}

int native_write_if_unchanged(Thread& self, uint64_t handle, uint64_t buffer, size_t size, uint64_t user_revision) {
    auto* file = file_handle(*self.process, handle, object::access_write);
    if (!file || file->node->type != vfs::NodeType::file) return -SX_EBADF;
    uint64_t revision;
    if (!sx::validate_user_range(user_revision, sizeof(revision), true) ||
        !sx::copy_from_user(&revision, user_revision, sizeof(revision))) return -SX_EINVAL;
    if (file_revision(*file->node) != revision) return -SX_EBUSY;
    const int written = native_write(self, handle, buffer, size);
    if (written < 0) return written;
    revision = file_revision(*file->node);
    if (!process::write_to_process_memory(*self.process, user_revision, &revision, sizeof(revision))) return -SX_EINVAL;
    return written;
}

int native_delete_if_unchanged(Process& proc, uint64_t user_path, uint64_t user_witness, uint64_t user_revisions) {
    uint64_t revisions[2];
    if (!sx::copy_from_user(revisions, user_revisions, sizeof(revisions))) return -SX_EINVAL;
    vfs::PathBuffer path;
    sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) return sx::negative_error(status);
    vfs::Vnode* node = nullptr;
    int found = vfs::open(proc.credentials, path, 0, 0, node);
    if (found != 0) return -found;
    if (file_revision(*node) != revisions[0]) return -SX_EBUSY;
    if (user_witness) {
        vfs::PathBuffer witness;
        status = native_absolute_path(proc, user_witness, witness);
        if (status != sx::kStatusOk) return sx::negative_error(status);
        vfs::Vnode* copy = nullptr;
        found = vfs::open(proc.credentials, witness, 0, 0, copy);
        if (found != 0) return -found;
        if (copy == node || file_revision(*copy) != revisions[1]) return -SX_EBUSY;
    }
    // The checks and the normal permission-checked removal share the kernel lock.
    return node->type == vfs::NodeType::directory ? process::rmdir_path(proc, path)
                                                  : process::unlink_path(proc, path);
}

int native_set_file_size(Process& proc, uint64_t handle, uint64_t size) {
    object::IoObject* file = file_handle(proc, handle, object::access_write);
    if (file == nullptr || file->node->type != vfs::NodeType::file || (file->open_flags & open_write) == 0) {
        return sx::negative_error(SX_EBADF);
    }
    if (size > static_cast<uint64_t>(static_cast<size_t>(-1) >> 1)) {
        return sx::negative_error(SX_EINVAL);
    }
    vfs::PathBuffer path;
    if (path == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }
    // vfs::truncate works on a name; a file unlinked while open has none.
    if (!vfs::path_of(*file->node, path, path.capacity())) {
        return sx::negative_error(SX_EBADF);
    }
    const int truncated = vfs::truncate(proc.credentials, path, static_cast<size_t>(size));
    return truncated == 0 ? 0 : sx::negative_error(static_cast<sx_status>(truncated));
}

int native_query_file(Process& proc, uint64_t handle, uint64_t user_out, size_t size) {
    object::IoObject* file = file_handle(proc, handle, object::access_query);
    if (file == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    if (size < SXN_FILE_INFO_V1_SIZE) {
        return sx::negative_error(SX_EINVAL);
    }
    sxn_file_info info;
    fill_file_info(*file->node, info);
    return copy_versioned_out(proc, user_out, size, info);
}

int native_query_volume(Process& proc, uint64_t handle, uint64_t user_out, size_t size) {
    const object::IoObject* file = file_handle(proc, handle, object::access_query);
    if (file == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    if (size < SXN_VOLUME_INFO_V1_SIZE) {
        return sx::negative_error(SX_EINVAL);
    }
    sxn_volume_info info;
    memset(&info, 0, sizeof(info));
    if (vfs::records_owners(*file->node)) {
        info.flags |= SXN_VOLUME_RECORDS_OWNERS;
    }
    return copy_versioned_out(proc, user_out, size, info);
}

int native_set_file_mode(Process& proc, uint64_t handle, uint64_t mode) {
    if (file_handle(proc, handle, object::access_query) == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    if ((mode & ~static_cast<uint64_t>(vfs::kModePermissions)) != 0) {
        return sx::negative_error(SX_EINVAL);
    }
    // POSIX's fchmod underneath: the owner's check and the volume's store.
    return process::fchmod_fd(proc, handle, static_cast<uint16_t>(mode));
}

int native_set_file_time(Process& proc, uint64_t handle, uint64_t mtime) {
    if (file_handle(proc, handle, object::access_query) == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    // POSIX's futimens underneath: the owner's check and the volume's store.
    return process::set_mtime_fd(proc, handle, mtime);
}

int native_query_file_id(Process& proc, uint64_t handle, uint64_t user_out, size_t size) {
    const object::IoObject* file = file_handle(proc, handle, object::access_query);
    if (file == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    if (size < SXN_FILE_ID_V1_SIZE) {
        return sx::negative_error(SX_EINVAL);
    }
    sxn_file_id id;
    memset(&id, 0, sizeof(id));
    id.node = vfs::node_number(*file->node);
    return copy_versioned_out(proc, user_out, size, id);
}

// The open file behind a SUN lock call: a regular file, open for reading or
// writing (docs/kernel/FILE_LOCKS.md).
object::IoObject* lockable_file(Process& proc, uint64_t handle) {
    object::IoObject* file = detail::fd_to_io_object(proc, handle, object::access_query);
    if (file == nullptr || file->kind != HandleKind::vnode || file->node == nullptr ||
        file->node->type != vfs::NodeType::file || (file->open_flags & (open_read | open_write)) == 0) {
        return nullptr;
    }
    return file;
}

// The last byte of [offset, offset + length), or false for no length or a
// range past 2^64.
bool lock_range_last(uint64_t offset, uint64_t length, uint64_t& last) {
    if (length == 0 || length - 1 > ~0ULL - offset) {
        return false;
    }
    last = offset + (length - 1);
    return true;
}

int native_lock_file(Thread& self, uint64_t handle, uint64_t offset, uint64_t length, uint64_t flags) {
    if ((flags & ~static_cast<uint64_t>(SXN_LOCK_EXCLUSIVE | SXN_LOCK_FAIL_IMMEDIATELY)) != 0) {
        return sx::negative_error(SX_EINVAL);
    }
    object::IoObject* file = lockable_file(*self.process, handle);
    if (file == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    uint64_t last = 0;
    if (!lock_range_last(offset, length, last)) {
        return sx::negative_error(SX_EINVAL);
    }
    const file_lock::Kind kind =
        (flags & SXN_LOCK_EXCLUSIVE) != 0 ? file_lock::Kind::exclusive : file_lock::Kind::shared;
    return file_lock::open_file_lock(self, *file, kind, offset, last, (flags & SXN_LOCK_FAIL_IMMEDIATELY) == 0);
}

// SXN_SYS_RANDOM_BYTES: the generator's bytes, copied out 256 at a time so
// no request puts more than that on the kernel stack.
int64_t native_random_bytes(uint64_t buffer, uint64_t length, uint64_t flags) {
    uint8_t chunk[256];
    uint64_t done = 0;

    if (flags != 0 || length > random::kMaxRequest) {
        return sx::negative_error(SX_EINVAL);
    }
    if (length == 0) {
        return 0;
    }
    if (!sx::validate_user_range(buffer, length, true)) {
        return sx::negative_error(SX_EINVAL);
    }
    if (!random::seeded()) {
        return sx::negative_error(SX_EAGAIN);
    }
    while (done < length) {
        const size_t take = length - done < sizeof(chunk) ? static_cast<size_t>(length - done) : sizeof(chunk);
        if (!random::fill(chunk, take) || !sx::copy_to_user(buffer + done, chunk, take)) {
            random_crypto::wipe(chunk, sizeof(chunk));
            return sx::negative_error(SX_EINVAL);
        }
        done += take;
    }
    random_crypto::wipe(chunk, sizeof(chunk));
    return static_cast<int64_t>(length);
}

int64_t native_random_status(uint64_t out) {
    random::Status status = {};
    sxn_random_status value = {};

    random::status(status);
    value.seeded = status.seeded ? 1u : 0u;
    value.sources = status.sources;
    value.pool_bits = status.pool_bits;
    value.reseeds = status.reseeds;
    return sx::validate_user_range(out, sizeof(value), true) && sx::copy_to_user(out, &value, sizeof(value))
        ? 0
        : sx::negative_error(SX_EINVAL);
}

static_assert(static_cast<uint32_t>(random::kSourceVirtioRng) == SXN_RANDOM_SOURCE_VIRTIO_RNG &&
                  static_cast<uint32_t>(random::kSourceRdseed) == SXN_RANDOM_SOURCE_RDSEED &&
                  static_cast<uint32_t>(random::kSourceRdrand) == SXN_RANDOM_SOURCE_RDRAND &&
                  static_cast<uint32_t>(random::kSourceTiming) == SXN_RANDOM_SOURCE_TIMING,
    "the native ABI names the kernel's sources");
static_assert(random::kMaxRequest == SXN_RANDOM_MAX, "the native ABI states the kernel's limit");

int64_t native_clock_status(uint64_t out) {
    rtc::CivilStatus status = {};
    sxn_clock_status value = {};

    rtc::civil_status(status);
    value.valid = status.valid ? 1u : 0u;
    value.source = status.source;
    value.reason = status.reason;
    value.now = status.now;
    value.floor = rtc::kCivilFloor;
    return sx::validate_user_range(out, sizeof(value), true) && sx::copy_to_user(out, &value, sizeof(value))
        ? 0
        : sx::negative_error(SX_EINVAL);
}

static_assert(static_cast<uint32_t>(rtc::kCivilSourceNone) == SXN_CLOCK_SOURCE_NONE &&
                  static_cast<uint32_t>(rtc::kCivilSourceRtc) == SXN_CLOCK_SOURCE_RTC &&
                  static_cast<uint32_t>(rtc::kCivilSourceSet) == SXN_CLOCK_SOURCE_SET &&
                  static_cast<uint32_t>(rtc::kCivilOk) == SXN_CLOCK_OK &&
                  static_cast<uint32_t>(rtc::kCivilNoDate) == SXN_CLOCK_NO_DATE &&
                  static_cast<uint32_t>(rtc::kCivilBeforeFloor) == SXN_CLOCK_BEFORE_FLOOR &&
                  static_cast<uint32_t>(rtc::kCivilAfterCeiling) == SXN_CLOCK_AFTER_CEILING,
    "the native ABI names the kernel's clock states");

int native_unlock_file(Process& proc, uint64_t handle, uint64_t offset, uint64_t length) {
    object::IoObject* file = lockable_file(proc, handle);
    if (file == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    uint64_t last = 0;
    if (!lock_range_last(offset, length, last)) {
        return sx::negative_error(SX_EINVAL);
    }
    return file_lock::open_file_unlock(*file, offset, last);
}

int native_make_directory(Thread& self, uint64_t user_path) {
    Process& proc = *self.process;
    vfs::PathBuffer path;
    const sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    const int made = process::mkdir_path(proc, path, 0700);
    return made != 0 ? made : sync_volume_of(self, path);
}

int native_rename_path(Thread& self, uint64_t user_old, uint64_t user_new, bool replace) {
    Process& proc = *self.process;
    vfs::PathBuffer old_path;
    vfs::PathBuffer new_path;
    sx_status status = native_absolute_path(proc, user_old, old_path);
    if (status == sx::kStatusOk) status = native_absolute_path(proc, user_new, new_path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    const int renamed = process::rename_path(proc, old_path, new_path, replace);
    return renamed != 0 ? renamed : sync_volume_of(self, new_path);
}

int native_delete_path(Thread& self, uint64_t user_path) {
    Process& proc = *self.process;
    vfs::PathBuffer path;
    const sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    const int deleted = process::unlink_path(proc, path);
    return deleted != 0 ? deleted : sync_volume_of(self, path);
}

int native_delete_directory(Thread& self, uint64_t user_path) {
    Process& proc = *self.process;
    vfs::PathBuffer path;
    const sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    // The root is never removable; rmdir_path would call it busy.
    if (path[1] == '\0') {
        return sx::negative_error(SX_EINVAL);
    }
    const int removed = process::rmdir_path(proc, path);
    return removed != 0 ? removed : sync_volume_of(self, path);
}

static_assert(SXN_KEEP_ID == vfs::kKeepId, "SXN_SYS_SET_OWNER keeps an id as vfs::chown does");

int native_set_owner(Process& proc, uint64_t user_path, uint32_t uid, uint32_t gid) {
    vfs::PathBuffer path;
    const sx_status status = native_absolute_path(proc, user_path, path);
    if (status != sx::kStatusOk) {
        return sx::negative_error(status);
    }
    // Not synced, as POSIX's chown is not: the owner is recorded now and
    // reaches the disk with the volume's next sync. Its consumer gives a file
    // away and then renames it into place, which syncs once for both.
    return process::chown_path(proc, path, uid, gid);
}

/* Devices live under /dev; a native process names them without the
 * directory, so it cannot reach anything else through this call. */
int native_open_device(Process& proc, uint64_t user_name, uint32_t access) {
    char name[32] = {};
    char path[40] = "/dev/";
    size_t length = 0;

    if (!sx::copy_user_string(name, sizeof(name), user_name) || name[0] == '\0' ||
        (access & ~(SXN_DEVICE_READ | SXN_DEVICE_WRITE)) != 0 || access == 0) {
        return sx::negative_error(SX_EINVAL);
    }
    if (pty::is_slave_name(name)) {
        strcpy(path + 5, name);
    } else {
        for (length = 0; name[length] != '\0'; ++length) {
            const char c = name[length];
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
                return sx::negative_error(SX_EINVAL);
            }
            path[5 + length] = c;
        }
    }

    const uint32_t open_flags =
        ((access & SXN_DEVICE_READ) != 0 ? SAVANXP_OPEN_READ : 0u) |
        ((access & SXN_DEVICE_WRITE) != 0 ? SAVANXP_OPEN_WRITE : 0u);
    object::IoObject* file = nullptr;
    const sx_status opened = sx::open_file(proc.credentials, path, open_flags, 0, sx::open_accept_device, file);
    if (opened != sx::kStatusOk) return sx::negative_error(opened == SX_EISDIR ? SX_ENOENT : opened);
    if (file->kind != HandleKind::device) {
        detail::discard_io_object(file);
        return sx::negative_error(SX_ENOENT);
    }
    const int handle = detail::allocate_fd(
        proc, &file->header, detail::object_access_for_open_flags(file->open_flags), object::handle_none);
    if (handle < 0) {
        detail::discard_io_object(file);
    }
    return handle;
}

int native_device_control(Process& proc, uint64_t handle, uint64_t code, uint64_t argument) {
    uint32_t granted_access = object::access_none;
    object::Header* header = detail::lookup_handle_retained(proc, handle, object::access_query, &granted_access);
    object::IoObject* file = object::as_io(header);
    if (file == nullptr || file->kind != HandleKind::device || file->device == nullptr) {
        object::release(header);
        return sx::negative_error(SX_EBADF);
    }
    const int result = device::ioctl(file->device, file->device_state, code, argument, granted_access);
    object::release(header);
    return result;
}

/* --- Ports -------------------------------------------------------------- */

int native_port_create(Process& proc, uint64_t user_name) {
    char name[object::kPortNameCapacity] = {};

    if (!sx::copy_user_string(name, sizeof(name), user_name) || name[0] == '\0') {
        return sx::negative_error(SX_EINVAL);
    }
    // Checked before the name is looked up, so the answer does not tell a
    // user process whether the service is running.
    const bool system = cred::acts_as_system(proc.credentials);
    if (!system && object::port_name_is_reserved(name)) {
        return sx::negative_error(SX_EPERM);
    }
    if (object::find_port(name) != nullptr) {
        return sx::negative_error(SX_EEXIST);
    }
    if (!system && object::user_port_count() >= object::kMaxUserPortObjects) {
        return sx::negative_error(SX_ENOMEM);
    }
    object::PortObject* port = object::create_port(name);
    if (port == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }
    port->creator = proc.credentials;
    const int handle = detail::allocate_fd(
        proc, &port->header, object::access_query | object::access_synchronize, object::handle_none);
    if (handle < 0) {
        // Never referenced: free the slot and the name directly.
        object::Header* header = &port->header;
        object::retain(header);
        object::release(header);
    }
    return handle;
}

sxn_identity identity_of(const cred::Credentials& who) {
    sxn_identity out = {};
    out.uid = who.uid;
    out.euid = who.euid;
    out.gid = who.gid;
    return out;
}

/* `user_creator`, when not 0, receives who created the port (CONNECT_EX). */
int native_port_connect(Process& proc, uint64_t user_name, uint64_t user_handles, uint64_t user_creator) {
    char name[object::kPortNameCapacity] = {};

    if (!sx::copy_user_string(name, sizeof(name), user_name) || name[0] == '\0' ||
        !sx::validate_user_range(user_handles, sizeof(int32_t) * 2, true) ||
        (user_creator != 0 && !sx::validate_user_range(user_creator, sizeof(sxn_identity), true))) {
        return sx::negative_error(SX_EINVAL);
    }
    struct Output { uint64_t handles, creator; } output = {user_handles, user_creator};
    int32_t handles[2];
    return connect_port(proc, name, handles, nullptr,
        [](void* opaque, const int32_t* values, const cred::Credentials& who) {
            const auto& out = *static_cast<Output*>(opaque);
            const sxn_identity identity = identity_of(who);
            return sx::copy_to_user(out.handles, values, sizeof(int32_t) * 2) &&
                (!out.creator || sx::copy_to_user(out.creator, &identity, sizeof(identity)));
        }, &output);
}

// The handles of a WAIT_MANY: objects as WAIT_ONE takes them, or streams opened
// for reading (sx::is_wait_target); the wait is the same core as POSIX
// wait_many. Fills `handles` and returns the count, or -errno.
int native_wait_targets(Process& proc, uint64_t user_handles, uint64_t count, object::Header** handles) {
    if (count == 0 || count > kMaxWaitHandles) {
        return sx::negative_error(SX_EINVAL);
    }
    int32_t raw[kMaxWaitHandles] = {};
    if (!sx::copy_from_user(raw, user_handles, static_cast<size_t>(count) * sizeof(int32_t))) {
        return sx::negative_error(SX_EINVAL);
    }
    for (size_t index = 0; index < count; ++index) {
        if (raw[index] < 0) {
            return sx::negative_error(SX_EBADF);
        }
        handles[index] = detail::lookup_handle(proc, static_cast<uint64_t>(raw[index]), object::access_synchronize);
        if (handles[index] == nullptr) {
            return sx::negative_error(SX_EBADF);
        }
        if (!sx::is_wait_target(handles[index])) {
            return sx::negative_error(SX_EINVAL);
        }
    }
    return static_cast<int>(count);
}

// The non-blocking mode of a stream: shared by every handle to it, as POSIX
// O_NONBLOCK is.
int native_set_nonblocking(Process& proc, uint64_t handle, uint64_t on) {
    object::IoObject* file = detail::fd_to_io_object(proc, handle, object::access_query);
    if (file == nullptr || (file->kind != HandleKind::pipe && file->kind != HandleKind::device)) {
        return sx::negative_error(SX_EBADF);
    }
    if (on != 0) {
        __atomic_fetch_or(&file->open_flags, static_cast<uint32_t>(open_nonblock), __ATOMIC_RELEASE);
    } else {
        __atomic_fetch_and(&file->open_flags, ~static_cast<uint32_t>(open_nonblock), __ATOMIC_RELEASE);
    }
    return 0;
}

// Public facts about a process, as a task list shows them.
int native_process_query(uint64_t pid_value, uint64_t user_out) {
    sxn_process_query out = {};

    if (pid_value == 0 || pid_value > 0xffffffffull) {
        return sx::negative_error(SX_ENOENT);
    }
    if (!sx::validate_user_range(user_out, sizeof(out), true)) {
        return sx::negative_error(SX_EINVAL);
    }
    Process* target = process::find(static_cast<uint32_t>(pid_value));
    if (target == nullptr) {
        return sx::negative_error(SX_ENOENT);
    }
    out.pid = target->pid;
    out.parent_pid = target->parent_pid;
    out.state = SXN_PROCESS_RUNNING;
    out.exit_code = 0;
    if (target->life == Lifecycle::zombie) {
        out.state = SXN_PROCESS_ENDED;
        out.exit_code = target->exit_code;
    } else {
        // Killed while it ran on another core: TERMINATE returned before that
        // core could tear it down, but it will never run user code again. A
        // caller that just ended it must not see it running.
        int pending_code = 0;
        if (exit_pending(*target, pending_code)) {
            out.state = SXN_PROCESS_ENDED;
            out.exit_code = pending_code;
        }
    }
    out.handle_count = detail::open_handle_count(*target);
    static_assert(sizeof(out.name) <= sizeof(target->name), "process name capacity");
    memcpy(out.name, target->name, sizeof(out.name));
    out.name[sizeof(out.name) - 1u] = '\0';
    return sx::copy_to_user(user_out, &out, sizeof(out)) ? 0 : sx::negative_error(SX_EINVAL);
}

// Ends a child of the caller. Children only: having created the process is
// the right to end it (NT asks for a handle with terminate access; there are no
// process handles yet). terminate_process already ignores a zombie, so a child
// that ended on its own is not an error.
// Whether `target` descends from `proc`: walk up from the target. The chain
// ends at init (an orphan is re-parented there) and is never longer than the
// process table, which bounds the walk if a parent link ever loops.
bool descends_from(const Process& target, const Process& proc) {
    uint32_t ancestor = target.parent_pid;
    for (size_t depth = 0; ancestor != 0 && depth < process::kMaxProcesses; ++depth) {
        if (ancestor == proc.pid) {
            return true;
        }
        const Process* step = process::find(ancestor);
        if (step == nullptr) {
            return false;
        }
        ancestor = step->parent_pid;
    }
    return false;
}

int native_terminate(Process& proc, uint64_t pid_value, uint64_t status) {
    if (pid_value == 0 || pid_value > 0xffffffffull) {
        return sx::negative_error(SX_ENOENT);
    }
    Process* target = process::find(static_cast<uint32_t>(pid_value));
    if (target == nullptr) {
        return sx::negative_error(SX_ENOENT);
    }
    if (target->idle || target->pid == detail::init_pid()) {
        return sx::negative_error(SX_EACCES);
    }
    if (target == &proc) {
        return sx::negative_error(SX_EINVAL);
    }
    // POSIX kill's rule, the caller's real or effective uid against the
    // target's real one, plus the job-object rule TERMINATE always had.
    const bool same_owner = proc.credentials.uid == target->credentials.uid ||
        proc.credentials.euid == target->credentials.uid;
    if (!cred::acts_as_system(proc.credentials) && !same_owner && !descends_from(*target, proc)) {
        return sx::negative_error(SX_EPERM);
    }
    detail::terminate_process(*target, static_cast<int>(status));
    return 0;
}

// Toolhelp, one entry per call, over the snapshot POSIX's PROC_INFO uses.
int native_process_snapshot(uint64_t index, uint64_t user_out, uint64_t size) {
    savanxp_process_info info = {};

    if (size < SAVANXP_PROCESS_INFO_V1_SIZE) {
        return sx::negative_error(SX_EINVAL);
    }
    const size_t length = size < sizeof(info) ? static_cast<size_t>(size) : sizeof(info);
    if (!sx::validate_user_range(user_out, length, true)) {
        return sx::negative_error(SX_EINVAL);
    }
    if (!snapshot_process(static_cast<size_t>(index), info)) {
        return 0;
    }
    return sx::copy_to_user(user_out, &info, length) ? 1 : sx::negative_error(SX_EINVAL);
}

// The system log, oldest first: as many complete lines as fit, from the first
// one at or after `sequence` that the caller may read (docs/kernel/SYSTEM_LOG.md).
int native_log_read(const Process& caller, uint64_t sequence, uint64_t user_out, uint64_t count,
    uint64_t size)
{
    if (count == 0 || count > 0x10000u || size < SXN_LOG_RECORD_V1_SIZE || size > 0x10000u) {
        return sx::negative_error(SX_EINVAL);
    }
    const size_t length = size < sizeof(sxn_log_record) ? static_cast<size_t>(size) : sizeof(sxn_log_record);
    if (!sx::validate_user_range(user_out, static_cast<size_t>(count * size), true)) {
        return sx::negative_error(SX_EINVAL);
    }

    uint64_t copied = 0;
    sxn_log_record record = {};
    while (copied < count && klog::next(caller.credentials, sequence, record)) {
        if (!sx::copy_to_user(user_out + copied * size, &record, length)) {
            return sx::negative_error(SX_EINVAL);
        }
        sequence = record.sequence + 1;
        ++copied;
    }
    return static_cast<int>(copied);
}

int native_system_info(uint64_t user_out, uint64_t size) {
    savanxp_system_info info = {};

    if (size == 0) {
        return sx::negative_error(SX_EINVAL);
    }
    const size_t length = size < sizeof(info) ? static_cast<size_t>(size) : sizeof(info);
    if (!sx::validate_user_range(user_out, length, true) || !snapshot_system_info(info)) {
        return sx::negative_error(SX_EINVAL);
    }
    return sx::copy_to_user(user_out, &info, length) ? 0 : sx::negative_error(SX_EINVAL);
}

// One storage device per call, as the process snapshot does.
int native_storage_snapshot(uint64_t index, uint64_t user_out, uint64_t size) {
    sxn_storage_device device = {};

    if (size < SXN_STORAGE_DEVICE_V1_SIZE) {
        return sx::negative_error(SX_EINVAL);
    }
    const size_t length = size < sizeof(device) ? static_cast<size_t>(size) : sizeof(device);
    if (!sx::validate_user_range(user_out, length, true)) {
        return sx::negative_error(SX_EINVAL);
    }
    if (!storage::snapshot(static_cast<size_t>(index), device)) {
        return 0;
    }
    return sx::copy_to_user(user_out, &device, length) ? 1 : sx::negative_error(SX_EINVAL);
}

// The whole inventory in one call, under the kernel lock: every record of
// it carries the same generation, and nothing can come or go halfway.
struct DeviceCopy {
    uint64_t user_out;
    uint64_t capacity;
    uint64_t record_size;
    size_t length;
};

bool copy_device_record(const sxn_device_info& record, size_t index, void* context) {
    const DeviceCopy& copy = *static_cast<const DeviceCopy*>(context);
    if (index >= copy.capacity) {
        return true;
    }
    return sx::copy_to_user(copy.user_out + index * copy.record_size, &record, copy.length);
}

// v2 grew the record at its end: a v1 caller's size still cuts each record
// right before the holders.
static_assert(offsetof(sxn_device_info, handles) == SXN_DEVICE_INFO_V1_SIZE);

int native_device_snapshot(uint64_t user_out, uint64_t capacity, uint64_t size) {
    if (size < SXN_DEVICE_INFO_V1_SIZE || size > 0x10000u || capacity > 0x10000u) {
        return sx::negative_error(SX_EINVAL);
    }
    if (capacity != 0 && !sx::validate_user_range(user_out, static_cast<size_t>(capacity * size), true)) {
        return sx::negative_error(SX_EINVAL);
    }
    DeviceCopy copy = {user_out, capacity, size,
        size < sizeof(sxn_device_info) ? static_cast<size_t>(size) : sizeof(sxn_device_info)};
    inventory::Sink sink = {&copy_device_record, &copy, 0, 0, false};
    const size_t total = inventory::snapshot(sink);
    return sink.failed ? sx::negative_error(SX_EINVAL) : static_cast<int>(total);
}

// Raw sectors cross through here: user memory is never handed to a driver.
// One transfer at a time, under the kernel lock.
uint8_t g_storage_bounce[storage::kMaxTransferSectors * 512u];

int native_storage_io(const Process& caller, bool write, uint64_t id, uint64_t lba, uint64_t count,
    uint64_t user_buffer)
{
    if (!cred::acts_as_system(caller.credentials)) {
        return sx::negative_error(SX_EPERM);
    }
    if (count == 0 || count > storage::kMaxTransferSectors || id > 0xffffffffull) {
        return sx::negative_error(SX_EINVAL);
    }
    const size_t bytes = static_cast<size_t>(count) * 512u;
    if (!sx::validate_user_range(user_buffer, bytes, !write)) {
        return sx::negative_error(SX_EINVAL);
    }
    if (write) {
        if (!sx::copy_from_user(g_storage_bounce, user_buffer, bytes)) {
            return sx::negative_error(SX_EINVAL);
        }
        return storage::write(static_cast<uint32_t>(id), lba, static_cast<uint32_t>(count), g_storage_bounce);
    }
    const int status = storage::read(static_cast<uint32_t>(id), lba, static_cast<uint32_t>(count), g_storage_bounce);
    if (status != 0) {
        return status;
    }
    return sx::copy_to_user(user_buffer, g_storage_bounce, bytes) ? 0 : sx::negative_error(SX_EINVAL);
}

int native_storage_rescan(const Process& caller, uint64_t id) {
    if (!cred::acts_as_system(caller.credentials)) {
        return sx::negative_error(SX_EPERM);
    }
    if (id > 0xffffffffull) {
        return sx::negative_error(SX_ENODEV);
    }
    return storage::rescan(static_cast<uint32_t>(id));
}

int native_storage_mount(const Process& caller, uint64_t id, uint64_t user_path, uint64_t flags) {
    char path[64] = {};
    if (!cred::acts_as_system(caller.credentials)) {
        return sx::negative_error(SX_EPERM);
    }
    if ((flags & ~static_cast<uint64_t>(SXN_STORAGE_MOUNT_READ_ONLY)) != 0 || id > 0xffffffffull ||
        !sx::copy_user_string(path, sizeof(path), user_path)) {
        return sx::negative_error(SX_EINVAL);
    }
    // The person who asked owns what a format without owners holds (a FAT
    // stick): the real uid, which an elevated Disk Management still carries.
    const fs::Owner owner = {caller.credentials.uid, caller.credentials.gid};
    return storage::mount(static_cast<uint32_t>(id), path, owner, (flags & SXN_STORAGE_MOUNT_READ_ONLY) != 0);
}

int native_storage_unmount(const Process& caller, uint64_t user_path) {
    char path[64] = {};
    if (!cred::acts_as_system(caller.credentials)) {
        return sx::negative_error(SX_EPERM);
    }
    if (!sx::copy_user_string(path, sizeof(path), user_path)) {
        return sx::negative_error(SX_EINVAL);
    }
    return storage::unmount(path);
}

// --- IUD device surface (F2 of DRIVER_FRAMEWORK_ROADMAP.md) -----------------

iud::ClaimObject* lookup_claim(Process& caller, uint64_t handle) {
    object::Header* header = detail::lookup_handle(caller, handle, object::access_read | object::access_write);
    return iud::as_claim(header);
}

int native_device_claim(Process& caller, uint64_t user_req, uint64_t user_info) {
    if (!cred::acts_as_system(caller.credentials)) {
        return sx::negative_error(SX_EPERM);
    }
    sxn_device_claim_request req = {};
    if (!sx::copy_from_user(&req, user_req, sizeof(req))) {
        return sx::negative_error(SX_EINVAL);
    }
    if (user_info != 0 && !sx::validate_user_range(user_info, sizeof(sxn_device_claim_info), true)) {
        return sx::negative_error(SX_EINVAL);
    }
    iud::ClaimObject* claim = nullptr;
    sxn_device_claim_info info = {};
    const int status = iud::create_claim(req, claim, info);
    if (status < 0) {
        return status;
    }
    const int fd = detail::allocate_fd(caller, reinterpret_cast<object::Header*>(claim),
        object::access_read | object::access_write, object::handle_none);
    if (fd < 0) {
        object::Header* h = reinterpret_cast<object::Header*>(claim);
        h->destroy(h);
        return sx::negative_error(SX_ENOMEM);
    }
    if (user_info != 0 && !sx::copy_to_user(user_info, &info, sizeof(info))) {
        sx::close_handle(caller, fd);
        return sx::negative_error(SX_EINVAL);
    }
    return fd;
}

int native_device_config(Process& caller, uint64_t handle, uint64_t op, uint64_t offset, uint64_t arg) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    const uint32_t op32 = static_cast<uint32_t>(op);
    const bool is_read = op32 == SXN_DEVICE_CFG_READ8 || op32 == SXN_DEVICE_CFG_READ16 ||
        op32 == SXN_DEVICE_CFG_READ32 || op32 == SXN_DEVICE_CFG_GET_BUS_MASTER ||
        op32 == SXN_DEVICE_CFG_GET_BDF;
    uint64_t val = is_read ? 0 : arg;
    const int status = iud::config_op(*claim, op32, static_cast<uint32_t>(offset), val);
    if (status < 0) {
        return status;
    }
    if (is_read) {
        const uint32_t out32 = static_cast<uint32_t>(val);
        if (!sx::validate_user_range(arg, sizeof(out32), true) || !sx::copy_to_user(arg, &out32, sizeof(out32))) {
            return sx::negative_error(SX_EINVAL);
        }
    }
    return 0;
}

int native_device_bar_map(Process& caller, uint64_t handle, uint64_t bar_index, uint64_t user_out) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    if (!sx::validate_user_range(user_out, sizeof(sxn_device_bar_info), true)) {
        return sx::negative_error(SX_EINVAL);
    }
    bool is_io = false;
    uint64_t length = 0;
    object::SectionObject* mmio_section = nullptr;
    const int status = iud::bar_map(*claim, static_cast<uint32_t>(bar_index), is_io, length, mmio_section);
    if (status < 0) {
        return status;
    }
    int sec_fd = -1;
    if (mmio_section != nullptr) {
        sec_fd = detail::allocate_fd(caller, &mmio_section->header,
            object::access_read | object::access_write | object::access_query, object::handle_none);
        if (sec_fd < 0) {
            mmio_section->header.destroy(&mmio_section->header);
            return sx::negative_error(SX_ENOMEM);
        }
    }
    sxn_device_bar_info out = {};
    out.is_io = is_io ? 1u : 0u;
    out.section_handle = sec_fd;
    out.length = length;
    if (!sx::copy_to_user(user_out, &out, sizeof(out))) {
        if (sec_fd >= 0) {
            sx::close_handle(caller, sec_fd);
        }
        return sx::negative_error(SX_EINVAL);
    }
    return 0;
}

int native_device_port_io(Process& caller, uint64_t handle, uint64_t user_io) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    sxn_device_port_io io = {};
    if (!sx::copy_from_user(&io, user_io, sizeof(io))) {
        return sx::negative_error(SX_EINVAL);
    }
    const int status = iud::port_io(*claim, io);
    if (status < 0) {
        return status;
    }
    if (!sx::copy_to_user(user_io, &io, sizeof(io))) {
        return sx::negative_error(SX_EINVAL);
    }
    return 0;
}

int native_device_irq_create(Process& caller, uint64_t handle, uint64_t flags) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    object::EventObject* ev = nullptr;
    const int status = iud::irq_create(*claim, static_cast<uint32_t>(flags), ev);
    if (status < 0) {
        return status;
    }
    const int fd = detail::allocate_fd(caller, &ev->header,
        object::access_synchronize | object::access_read | object::access_modify, object::handle_none);
    if (fd < 0) {
        iud::irq_detach(*claim);
        return sx::negative_error(SX_ENOMEM);
    }
    return fd;
}

int native_device_irq_rearm(Process& caller, uint64_t handle) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    return iud::irq_rearm(*claim);
}

int native_device_dma_alloc(Process& caller, uint64_t handle, uint64_t user_req) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    sxn_device_dma_alloc req = {};
    if (!sx::copy_from_user(&req, user_req, sizeof(req))) {
        return sx::negative_error(SX_EINVAL);
    }
    object::SectionObject* sec = nullptr;
    const int status = iud::dma_alloc(*claim, req, sec);
    if (status < 0) {
        return status;
    }
    const int sec_fd = detail::allocate_fd(caller, &sec->header,
        object::access_read | object::access_write | object::access_query, object::handle_none);
    if (sec_fd < 0) {
        (void)iud::dma_free(*claim, req.slot_id);
        return sx::negative_error(SX_ENOMEM);
    }
    req.section_handle = sec_fd;
    if (!sx::copy_to_user(user_req, &req, sizeof(req))) {
        sx::close_handle(caller, sec_fd);
        (void)iud::dma_free(*claim, req.slot_id);
        return sx::negative_error(SX_EINVAL);
    }
    return 0;
}

int native_device_dma_free(Process& caller, uint64_t handle, uint64_t slot_id) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    return iud::dma_free(*claim, static_cast<uint32_t>(slot_id));
}

int native_device_nic_attach(Process& caller, uint64_t handle, uint64_t user_out) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    if (!sx::validate_user_range(user_out, sizeof(sxn_device_nic_attach), true)) {
        return sx::negative_error(SX_EINVAL);
    }
    object::SectionObject* ring_sec = nullptr;
    object::EventObject* tx_ev = nullptr;
    const int status = iud::nic_attach(*claim, ring_sec, tx_ev);
    if (status < 0) {
        return status;
    }
    const int ring_fd = detail::allocate_fd(caller, &ring_sec->header,
        object::access_read | object::access_write | object::access_query, object::handle_none);
    if (ring_fd < 0) {
        iud::nic_detach(*claim);
        return sx::negative_error(SX_ENOMEM);
    }
    const int ev_fd = detail::allocate_fd(caller, &tx_ev->header,
        object::access_synchronize | object::access_read | object::access_modify, object::handle_none);
    if (ev_fd < 0) {
        sx::close_handle(caller, ring_fd);
        iud::nic_detach(*claim);
        return sx::negative_error(SX_ENOMEM);
    }
    sxn_device_nic_attach out = {ring_fd, ev_fd};
    if (!sx::copy_to_user(user_out, &out, sizeof(out))) {
        sx::close_handle(caller, ev_fd);
        sx::close_handle(caller, ring_fd);
        iud::nic_detach(*claim);
        return sx::negative_error(SX_EINVAL);
    }
    return 0;
}

int native_device_nic_notify(Process& caller, uint64_t handle, uint64_t flags) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    return iud::nic_notify(*claim, static_cast<uint32_t>(flags));
}

int native_device_policy(const Process& caller, uint64_t op, uint64_t value) {
    if (op == SXN_DEVICE_POLICY_GET_CONFINEMENT) {
        return iud::require_confinement() ? 1 : 0;
    }
    if (op == SXN_DEVICE_POLICY_SET_CONFINEMENT) {
        if (!cred::acts_as_system(caller.credentials)) {
            return sx::negative_error(SX_EPERM);
        }
        iud::set_require_confinement(value != 0);
        return 0;
    }
    if (op == SXN_DEVICE_POLICY_GET_LIVE_CLAIMS) {
        return static_cast<int>(iud::active_claim_count());
    }
    if (op == SXN_DEVICE_POLICY_MARK_GAVE_UP) {
        if (!cred::acts_as_system(caller.credentials)) {
            return sx::negative_error(SX_EPERM);
        }
        return iud::mark_host_gave_up(static_cast<uint32_t>(value));
    }
    return sx::negative_error(SX_EINVAL);
}

int native_device_usb_op(Process& caller, uint64_t handle, uint64_t op_addr) {
    iud::ClaimObject* claim = lookup_claim(caller, handle);
    if (claim == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    sxn_device_usb_op req = {};
    if (!sx::copy_from_user(&req, op_addr, sizeof(req))) {
        return sx::negative_error(SX_EINVAL);
    }
    int rc = sx::negative_error(SX_EINVAL);
    if (req.op == SXN_DEVICE_USB_GET_INFO) {
        if (req.length < sizeof(sxn_device_usb_info)) {
            return sx::negative_error(SX_EINVAL);
        }
        sxn_device_usb_info info = {};
        rc = iud::usb_get_info(*claim, info);
        if (rc == 0) {
            if (!sx::copy_to_user(req.buffer, &info, sizeof(info))) {
                return sx::negative_error(SX_EINVAL);
            }
            req.actual = sizeof(info);
        }
    } else if (req.op == SXN_DEVICE_USB_CLEAR_HALT) {
        rc = iud::usb_clear_halt(*claim, req.endpoint);
    } else if (req.op == SXN_DEVICE_USB_CONTROL || req.op == SXN_DEVICE_USB_BULK ||
               req.op == SXN_DEVICE_USB_INTERRUPT) {
        if (req.length > 65536u) {
            return sx::negative_error(SX_EINVAL);
        }
        const bool is_in = (req.op == SXN_DEVICE_USB_CONTROL)
            ? ((req.request_type & 0x80u) != 0)
            : ((req.endpoint & 0x80u) != 0);
        uint8_t* kbuf = nullptr;
        if (req.length > 0) {
            kbuf = static_cast<uint8_t*>(heap::allocate(req.length));
            if (kbuf == nullptr) {
                return sx::negative_error(SX_ENOMEM);
            }
            if (!is_in && !sx::copy_from_user(kbuf, req.buffer, req.length)) {
                heap::free(kbuf);
                return sx::negative_error(SX_EINVAL);
            }
            if (is_in) {
                memset(kbuf, 0, req.length);
            }
        }
        uint32_t actual = 0;
        if (req.op == SXN_DEVICE_USB_CONTROL) {
            rc = iud::usb_control(*claim, req.request_type, req.request, req.value, req.index,
                kbuf, static_cast<uint16_t>(req.length), actual);
        } else if (req.op == SXN_DEVICE_USB_BULK) {
            rc = iud::usb_bulk(*claim, req.endpoint, kbuf, req.length, actual, req.timeout_ms);
        } else {
            rc = iud::usb_interrupt(*claim, req.endpoint, kbuf, req.length, actual, req.timeout_ms);
        }
        req.actual = actual;
        if (rc == 0 && is_in && actual > 0 && kbuf != nullptr) {
            if (!sx::copy_to_user(req.buffer, kbuf, actual)) {
                heap::free(kbuf);
                return sx::negative_error(SX_EINVAL);
            }
        }
        if (kbuf != nullptr) {
            heap::free(kbuf);
        }
    }
    if (rc == 0 && !sx::copy_to_user(op_addr, &req, sizeof(req))) {
        return sx::negative_error(SX_EINVAL);
    }
    return rc;
}

int native_device_events(uint64_t since_gen, uint64_t out_addr, uint64_t capacity, uint64_t status_addr) {
    if (capacity > 64u) {
        capacity = 64u;
    }
    sxn_device_event events[64] = {};
    uint64_t cur_gen = 0;
    bool overflow = false;
    const size_t total = inventory::read_events(since_gen, events, static_cast<size_t>(capacity), cur_gen, overflow);
    const size_t copy = total < capacity ? total : static_cast<size_t>(capacity);
    if (copy > 0 && out_addr != 0) {
        if (!sx::copy_to_user(out_addr, events, copy * sizeof(sxn_device_event))) {
            return sx::negative_error(SX_EINVAL);
        }
    }
    if (status_addr != 0) {
        sxn_device_events_status st = {};
        st.current_generation = cur_gen;
        st.count = static_cast<uint32_t>(total);
        st.overflow = overflow ? 1u : 0u;
        if (!sx::copy_to_user(status_addr, &st, sizeof(st))) {
            return sx::negative_error(SX_EINVAL);
        }
    }
    return static_cast<int>(copy);
}

int native_device_manage(const Process& caller, uint64_t instance_id, uint64_t op, uint64_t flags) {
    if (flags != 0) {
        return sx::negative_error(SX_EINVAL);
    }
    // RESCAN only services hotplug queues and bumps inventory generation; all
    // state-mutating operations (DISABLE/ENABLE/RESTART/EJECT) require system.
    if (op != SXN_DEVICE_CTL_RESCAN && !cred::acts_as_system(caller.credentials)) {
        return sx::negative_error(SX_EPERM);
    }
    return lifecycle::control_device(static_cast<uint32_t>(instance_id), static_cast<uint32_t>(op));
}

// Whether `handle` names an open entry of the caller's table.
bool handle_is_open(const Process& proc, int32_t handle) {
    if (handle < 0) {
        return false;
    }
    HandleEntry entry = {};
    return detail::lookup_handle_entry(const_cast<Process&>(proc), static_cast<uint64_t>(handle), entry);
}

// CreatePipe: both ends of a fresh pipe into the caller's table, the same
// pair a port connection makes.
int native_pipe_create(Process& proc, uint64_t user_handles) {
    object::IoObject* reader = nullptr;
    object::IoObject* writer = nullptr;

    if (!sx::validate_user_range(user_handles, sizeof(int32_t) * 2, true)) {
        return sx::negative_error(SX_EINVAL);
    }
    if (!detail::create_pipe_pair(reader, writer)) {
        return sx::negative_error(SX_ENOMEM);
    }
    const int read_handle = detail::allocate_fd(
        proc, &reader->header, detail::object_access_for_open_flags(open_read), object::handle_none);
    const int write_handle = read_handle < 0 ? read_handle : detail::allocate_fd(
        proc, &writer->header, detail::object_access_for_open_flags(open_write), object::handle_none);
    // The handle table took its own references; the creation ones go.
    object::Header* owned_reader = &reader->header;
    object::Header* owned_writer = &writer->header;
    object::release(owned_reader);
    object::release(owned_writer);

    const int32_t values[2] = {read_handle, write_handle};
    if (read_handle < 0 || write_handle < 0 || !sx::copy_to_user(user_handles, values, sizeof(values))) {
        if (read_handle >= 0) {
            (void)native_close(proc, static_cast<uint64_t>(read_handle));
        }
        if (write_handle >= 0) {
            (void)native_close(proc, static_cast<uint64_t>(write_handle));
        }
        return read_handle < 0 ? read_handle : (write_handle < 0 ? write_handle : sx::negative_error(SX_EINVAL));
    }
    return 0;
}

/* `extended`: user_connection is a sxn_port_connection_ex (ACCEPT_EX), which
 * also carries who the client was. */
int native_port_accept(Process& proc, uint64_t port_handle, uint64_t user_connection, bool extended) {
    object::PortObject* port = object::as_port(detail::lookup_handle(proc, port_handle, object::access_query));
    object::PortConnection connection = {};
    sxn_port_connection_ex out = {};
    const size_t out_size = extended ? sizeof(sxn_port_connection_ex) : sizeof(sxn_port_connection);

    if (port == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    if (!sx::validate_user_range(user_connection, out_size, true)) {
        return sx::negative_error(SX_EINVAL);
    }
    if (!object::port_dequeue(port, connection)) {
        return sx::negative_error(SX_EAGAIN);
    }
    const int read_handle = detail::allocate_fd(
        proc, connection.server_read, detail::object_access_for_open_flags(open_read), object::handle_none);
    const int write_handle = read_handle < 0 ? read_handle : detail::allocate_fd(
        proc, connection.server_write, detail::object_access_for_open_flags(open_write), object::handle_none);
    object::release(connection.server_read);
    object::release(connection.server_write);
    if (read_handle < 0 || write_handle < 0) {
        if (read_handle >= 0) {
            (void)native_close(proc, static_cast<uint64_t>(read_handle));
        }
        return read_handle < 0 ? read_handle : write_handle;
    }
    out.client_pid = connection.client_pid;
    out.read_handle = read_handle;
    out.write_handle = write_handle;
    out.client = identity_of(connection.client);
    if (!sx::copy_to_user(user_connection, &out, out_size)) {
        (void)native_close(proc, static_cast<uint64_t>(read_handle));
        (void)native_close(proc, static_cast<uint64_t>(write_handle));
        return sx::negative_error(SX_EINVAL);
    }
    return 0;
}

/* Handle passing over a pipe: holding the write end is the permission. Only
 * objects that are not streams travel -- a shared stream would drag its offset
 * and its reader/writer counts along. Ports do not travel either: a port holds
 * the pipes of its pending connections, so a port queued on one of them would
 * keep both alive forever, name included. Same queue as the POSIX side's. */
int native_pipe_send_handle(Process& proc, uint64_t pipe_handle, uint64_t handle) {
    object::Header* pipe_header = detail::lookup_handle_retained(proc, pipe_handle, object::access_write);
    object::IoObject* file = object::as_io(pipe_header);
    if (file == nullptr || file->kind != HandleKind::pipe || file->pipe == nullptr ||
        (file->open_flags & open_write) == 0) {
        object::release(pipe_header);
        return sx::negative_error(SX_EBADF);
    }
    uint32_t target_access = object::access_none;
    object::Header* target = detail::lookup_handle_retained(proc, handle, object::access_none, &target_access);
    if (target == nullptr) {
        object::release(pipe_header);
        return sx::negative_error(SX_EBADF);
    }
    if (target->type == object::Type::io || target->type == object::Type::port ||
        target->type == object::Type::dir_watch) {
        object::release(target);
        object::release(pipe_header);
        return sx::negative_error(SX_EINVAL);
    }
    const int result = detail::pipe_enqueue_handle(*file->pipe, target, target_access);
    object::release(target);
    object::release(pipe_header);
    return result;
}

int native_pipe_receive_handle(Process& proc, uint64_t pipe_handle) {
    object::Header* pipe_header = detail::lookup_handle_retained(proc, pipe_handle, object::access_read);
    object::IoObject* file = object::as_io(pipe_header);
    if (file == nullptr || file->kind != HandleKind::pipe || file->pipe == nullptr ||
        (file->open_flags & open_read) == 0) {
        object::release(pipe_header);
        return sx::negative_error(SX_EBADF);
    }
    object::Header* queued = nullptr;
    uint32_t queued_access = object::access_none;
    const int dequeued = detail::pipe_dequeue_handle(*file->pipe, queued, queued_access);
    if (dequeued < 0) {
        object::release(pipe_header);
        return dequeued;
    }
    const int handle = detail::allocate_fd(proc, queued, queued_access, object::handle_none);
    if (handle < 0) {
        (void)detail::pipe_enqueue_handle(*file->pipe, queued, queued_access);
    }
    object::release(queued);
    object::release(pipe_header);
    return handle;
}

} // namespace

int native_write_handle(Thread& self, uint64_t handle, uint64_t user_buffer, size_t count, bool may_block) {
    return native_write(self, handle, user_buffer, count, may_block);
}

int open_dir_watch(Process& proc, const char* path, uint32_t mask, uint32_t flags) {
    if (path == nullptr || path[0] == '\0' || mask == 0 ||
        (mask & ~SXN_DIR_WATCH_ALL) != 0 || (flags & ~SXN_DIR_WATCH_SUBTREE) != 0) {
        return sx::negative_error(SX_EINVAL);
    }
    vfs::Vnode* node = nullptr;
    const int found = vfs::open(proc.credentials, path, SAVANXP_OPEN_READ, 0, node);
    if (found != 0) {
        return sx::negative_error(static_cast<sx_status>(found));
    }
    if (node == nullptr) {
        return sx::negative_error(SX_ENOENT);
    }
    if (node->type != vfs::NodeType::directory) {
        return sx::negative_error(SX_ENOTDIR);
    }
    object::DirWatchObject* watch = object::create_dir_watch(
        *node, mask, (flags & SXN_DIR_WATCH_SUBTREE) != 0);
    if (watch == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }
    const int handle = detail::allocate_fd(
        proc, &watch->header,
        object::access_query | object::access_modify | object::access_synchronize,
        object::handle_none);
    if (handle < 0) {
        object::Header* header = &watch->header;
        object::retain(header);
        object::release(header);
    }
    return handle;
}

int reset_dir_watch(Process& proc, uint64_t handle) {
    object::Header* header = detail::lookup_handle_retained(proc, handle, object::access_modify);
    if (header == nullptr) {
        return sx::negative_error(SX_EBADF);
    }
    object::DirWatchObject* watch = object::as_dir_watch(header);
    if (watch == nullptr) {
        detail::release_object_with_bkl_if_last(header);
        return sx::negative_error(SX_EBADF);
    }
    const uint32_t observed = object::reset_dir_watch(watch);
    detail::release_object_with_bkl_if_last(header);
    return static_cast<int>(observed);
}

bool handle_is_open(const Process& proc, uint64_t handle) {
    HandleEntry entry = {};
    return detail::lookup_handle_entry(const_cast<Process&>(proc), handle, entry);
}

int native_read_handle(Thread& self, uint64_t handle, uint64_t user_buffer, size_t count) {
    return native_read(self, handle, user_buffer, count);
}

int native_transfer_at_handle(Process& proc, uint64_t handle, uint64_t user_buffer, size_t count,
                              uint64_t position, bool write, sx::AppendHandle append) {
    return native_transfer_at(proc, handle, user_buffer, count, position, write, append);
}

int set_file_size_handle(Process& proc, uint64_t handle, uint64_t size) {
    return native_set_file_size(proc, handle, size);
}

object::IoObject* io_object_of(Process& proc, uint64_t handle) {
    return detail::fd_to_io_object(proc, handle, 0);
}

int install_io_object(Process& proc, object::IoObject* file) {
    const int handle = detail::allocate_fd(proc, &file->header,
        detail::object_access_for_open_flags(file->open_flags), object::handle_none);
    if (handle < 0) {
        detail::discard_io_object(file);
    }
    return handle;
}

// El subsistema nativo declara su estado privado por proceso como cualquier
// otro (rebanada B). Hoy declara cero: un proceso nativo no tiene estado propio,
// y decirlo es lo que hace medible la afirmacion de que al kernel no le queda
// nada de POSIX.
void initialize_native_subsystem() {
    subsystem::register_process_state_size(subsystem::Id::native, 0);
    subsystem::register_storage_free(subsystem::Id::native, &native_call_avoids_storage);
}

/* What the desktop, its services and audio call in steady state, none of
 * which reaches the VFS, a filesystem or the block layer: waits, events,
 * pipes, ports, anonymous sections and views, threads, process/system/log/
 * identity/time/random queries, the display, sockets, and handle operations
 * on a handle that is no file (handle_avoids_storage). Closing a file parks
 * too: a sibling's read may be using the object the handle names. */
bool native_call_avoids_storage(Process& proc, const SavedContext& context) {
    switch (context.rax) {
        case SXN_SYS_INFO:
        case SXN_SYS_LOG:
        case SXN_SYS_EVENT_CREATE:
        case SXN_SYS_EVENT_SET:
        case SXN_SYS_EVENT_RESET:
        case SXN_SYS_DIR_WATCH_RESET:
        case SXN_SYS_WAIT_ONE:
        case SXN_SYS_WAIT_MANY:
        case SXN_SYS_WAIT_IO:
        case SXN_SYS_WAIT_ADDRESS:
        case SXN_SYS_WAKE_ADDRESS:
        case SXN_SYS_PIPE_CREATE:
        case SXN_SYS_PIPE_SEND_HANDLE:
        case SXN_SYS_PIPE_RECEIVE_HANDLE:
        case SXN_SYS_PORT_CREATE:
        case SXN_SYS_PORT_CONNECT:
        case SXN_SYS_PORT_CONNECT_EX:
        case SXN_SYS_PORT_ACCEPT:
        case SXN_SYS_PORT_ACCEPT_EX:
        case SXN_SYS_SECTION_CREATE:
        case SXN_SYS_MAP_VIEW:
        case SXN_SYS_MAP_VIEW_AT:
        case SXN_SYS_UNMAP_VIEW:
        case SXN_SYS_PROTECT_VIEW:
        case SXN_SYS_THREAD_CREATE:
        case SXN_SYS_THREAD_EXIT_CODE:
        case SXN_SYS_THREAD_ID:
        case SXN_SYS_PROCESS_QUERY:
        case SXN_SYS_PROCESS_SNAPSHOT:
        case SXN_SYS_SYSTEM_INFO:
        case SXN_SYS_LOG_READ:
        case SXN_SYS_QUERY_IDENTITY:
        case SXN_SYS_CLOCK:
        case SXN_SYS_CLOCK_STATUS:
        case SXN_SYS_TIMEZONE_GET:
        case SXN_SYS_SYSTEM_TIME:
        case SXN_SYS_SYSTEM_TIME_NS:
        case SXN_SYS_RANDOM_BYTES:
        case SXN_SYS_RANDOM_STATUS:
        case SXN_SYS_GFX_INFO:
        case SXN_SYS_GFX_ACQUIRE:
        case SXN_SYS_GFX_RELEASE:
        case SXN_SYS_GFX_PRESENT:
        case SXN_SYS_SOCKET_CREATE:
        case SXN_SYS_SOCKET_BIND:
        case SXN_SYS_SOCKET_CONNECT:
        case SXN_SYS_SOCKET_STATUS:
        case SXN_SYS_SOCKET_SENDTO:
        case SXN_SYS_SOCKET_RECVFROM:
        // A register of the thread, and a flag of a pipe or device handle.
        case SXN_SYS_SET_THREAD_BASE:
        case SXN_SYS_SET_NONBLOCKING:
            return true;
        case SXN_SYS_READ:
        case SXN_SYS_WRITE:
        case SXN_SYS_DEVICE_CONTROL:
        case SXN_SYS_DUPLICATE:
        case SXN_SYS_CLOSE:
            return handle_avoids_storage(proc, context.rdi);
        default:
            return false;
    }
}

/* The native calls any subsystem's processes may make: the object floor
 * (handles, events, sections, waits, pipes and devices, ports, the clock), as
 * a Win32 process calls ntdll, and threads with what they need (the segment
 * bases, wait on an address), which POSIX builds pthreads on. Not the process
 * lifecycle ones -- EXIT, SPAWN, WAITPID -- which a subsystem defines in its
 * own terms, nor INFO/LOG/GFX, which are a standalone native program's. */
bool native_call_open_to_all_subsystems(uint64_t number) {
    switch (number) {
        case SXN_SYS_LOG:
        case SXN_SYS_EVENT_CREATE:
        case SXN_SYS_EVENT_SET:
        case SXN_SYS_EVENT_RESET:
        case SXN_SYS_DIR_WATCH_OPEN:
        case SXN_SYS_DIR_WATCH_RESET:
        case SXN_SYS_WAIT_ONE:
        case SXN_SYS_WAIT_MANY:
        case SXN_SYS_SET_NONBLOCKING:
        case SXN_SYS_SECTION_CREATE:
        case SXN_SYS_SECTION_OPEN_RANGE:
        case SXN_SYS_MAP_VIEW:
        case SXN_SYS_MAP_VIEW_AT:
        case SXN_SYS_UNMAP_VIEW:
        case SXN_SYS_PROTECT_VIEW:
        case SXN_SYS_CLOSE:
        case SXN_SYS_DUPLICATE:
        case SXN_SYS_READ:
        case SXN_SYS_WRITE:
        case SXN_SYS_WRITE_IF_UNCHANGED:
        case SXN_SYS_FILE_REVISION:
        case SXN_SYS_DELETE_IF_UNCHANGED:
        case SXN_SYS_SET_FILE_SIZE:
        case SXN_SYS_QUERY_VOLUME:
        case SXN_SYS_OPEN_FILE:
        case SXN_SYS_OPEN_DIRECTORY:
        case SXN_SYS_READ_DIRECTORY:
        case SXN_SYS_OPEN_DEVICE:
        case SXN_SYS_DEVICE_CONTROL:
        case SXN_SYS_CLOCK:
        case SXN_SYS_SYSTEM_TIME:
        case SXN_SYS_SYSTEM_TIME_NS:
        case SXN_SYS_PORT_CREATE:
        case SXN_SYS_PORT_CONNECT:
        case SXN_SYS_PORT_ACCEPT:
        case SXN_SYS_PORT_CONNECT_EX:
        case SXN_SYS_PORT_ACCEPT_EX:
        case SXN_SYS_PIPE_SEND_HANDLE:
        case SXN_SYS_PIPE_RECEIVE_HANDLE:
        case SXN_SYS_PIPE_CREATE:
        case SXN_SYS_THREAD_CREATE:
        case SXN_SYS_THREAD_EXIT:
        case SXN_SYS_THREAD_EXIT_CODE:
        case SXN_SYS_THREAD_ID:
        case SXN_SYS_SET_THREAD_BASE:
        case SXN_SYS_WAIT_ADDRESS:
        case SXN_SYS_WAKE_ADDRESS:
            return true;
        default:
            return false;
    }
}

// For the calls that may have parked the thread on the writeback queue.
SavedContext* finish_native(SavedContext& context, int result) {
    if (result == kBlockedResult) {
        return choose_next_context(&context);
    }
    context.rax = static_cast<uint64_t>(result);
    return &context;
}

SavedContext* dispatch_native_syscall(SavedContext* context) {
    Thread* const self = sx::current_thread();
    if (self == nullptr) {
        return context;
    }
    Process* const caller = self->process;

    self->context = context;
    self->state = State::running;

    // Prueba observable de que el camino nativo esta vivo. Se emite una
    // sola vez (la primera syscall nativa de todo el sistema); confirma que un
    // proceso marcado nativo entra por ESTE dispatcher y no por el de posix.
    static bool announced = false;
    if (!announced) {
        announced = true;
        console::printf(
            "native: dispatcher active (pid=%u, syscall=%u)\n",
            static_cast<unsigned>(caller->pid),
            static_cast<unsigned>(context->rax)
        );
    }

    // The native subsystem's own calls (>= SXN_SYS_BASE); the contract lives
    // in include/abi/savanxp_native_abi.h. Other subsystems forward the
    // object calls here (native_call_open_to_all_subsystems); the lifecycle
    // ones exist only for native processes.
    //
    // Esta unidad solo usa la superficie nativa sx:: (current, memoria de
    // usuario, errores) mas display:: y console::. No accede a los internals
    // de process.cpp: es el patron que la rebanada POSIX va a seguir.
    switch (context->rax) {
        case SXN_SYS_INFO: {
            if (!sx::validate_user_range(context->rdi, sizeof(sxn_native_info), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }

            sxn_native_info info = {};
            info.abi_version = SXN_ABI_VERSION;
            info.subsystem_id = static_cast<uint32_t>(caller->subsystem_id);
            info.pid = caller->pid;
            if (!sx::copy_to_user(context->rdi, &info, sizeof(info))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }

            context->rax = 0;
            return context;
        }
        case SXN_SYS_LOG: {
            char message[256] = {};
            if (!sx::copy_user_string(message, sizeof(message), context->rdi)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }

            /* The prefix names the subsystem: the line of a POSIX process
             * through syslog must not read as a native program's. */
            const char* subsystem = "native";
            if (caller->subsystem_id == subsystem::Id::posix) {
                subsystem = "posix";
            } else if (caller->subsystem_id == subsystem::Id::linux) {
                subsystem = "linux";
            }
            klog::ScopedSource source(caller->pid, caller->credentials.uid, caller->name);
            console::printf("%s[%u]: %s\n", subsystem, static_cast<unsigned>(caller->pid), message);
            context->rax = 0;
            return context;
        }
        case SXN_SYS_EXIT:
            sx::exit_current(static_cast<int>(context->rdi));
            return nullptr;
        case SXN_SYS_SPAWN:
        case SXN_SYS_SPAWN_STDIO: {
            // Same register convention as the POSIX spawn: the child comes
            // from create_process_internal, and the EI_OSABI of its image,
            // not its parent's subsystem, decides which subsystem it runs in.
            vfs::PathBuffer path;
            if (path == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOMEM));
                return context;
            }
            vfs::PathBuffer resolved;
            if (resolved == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOMEM));
                return context;
            }
            auto* arguments = static_cast<SpawnArguments*>(heap::allocate(sizeof(SpawnArguments)));
            if (arguments == nullptr) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOMEM));
                return context;
            }
            if (!copy_spawn_arguments(*caller, *context, path, path.capacity(), *arguments) ||
                !resolve_path_from_root(path, resolved, resolved.capacity())) {
                heap::free(arguments);
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_E2BIG));
                return context;
            }

            ImageFailure failure = ImageFailure::none;
            Process* child = create_process_internal(resolved, arguments->argc, arguments->argv, caller, -1, -1, -1, failure);
            // SPAWN_STDIO stops at the stdio create_process_internal already
            // gave the child, like the POSIX spawn.
            if (child != nullptr && context->rax == SXN_SYS_SPAWN && !clone_handles_for_spawn(*child, *caller)) {
                failure = ImageFailure::no_handles;
                child = nullptr;
            }
            heap::free(arguments);
            context->rax = static_cast<uint64_t>(child != nullptr
                ? static_cast<int>(child->pid)
                : sx::negative_error(image_failure_errno(failure)));
            return context;
        }
        case SXN_SYS_SPAWN_EX: {
            // The request carries what SPAWN takes in registers plus the
            // handles. Its path and argv go through the same copy as SPAWN's,
            // fed from a context built out of the request.
            sxn_spawn_request request = {};
            if (!sx::validate_user_range(context->rdi, sizeof(request), false) ||
                !sx::copy_from_user(&request, context->rdi, sizeof(request))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }
            constexpr uint32_t known_flags =
                SXN_SPAWN_FLAG_IDENTITY | SXN_SPAWN_FLAG_SUBSYSTEM | SXN_SPAWN_FLAG_DIRECTORY;
            if ((request.flags & ~known_flags) != 0 || request.handle_count > SXN_SPAWN_MAX_HANDLES) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }
            // Where the child starts. It is found and checked before the
            // child exists, so a bad directory fails the spawn instead of
            // leaving a process behind.
            const bool with_directory = (request.flags & SXN_SPAWN_FLAG_DIRECTORY) != 0;
            vfs::PathBuffer start_directory;
            if (with_directory) {
                vfs::PathBuffer requested;
                if (start_directory == nullptr || requested == nullptr) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOMEM));
                    return context;
                }
                if (!sx::copy_user_string(requested, requested.capacity(), context->r10) || requested[0] != '/' ||
                    !resolve_path_from_root(requested, start_directory, start_directory.capacity())) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                    return context;
                }
                const vfs::Vnode* const node = vfs::resolve(start_directory);
                if (node == nullptr) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOENT));
                    return context;
                }
                if (node->type != vfs::NodeType::directory) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOTDIR));
                    return context;
                }
            }
            // Another identity for the child: the one way a token goes up
            // (docs/kernel/USERS_AND_PERMISSIONS.md#the-token), and only the
            // system may take it -- in practice, the elevation broker.
            cred::Credentials child_identity = caller->credentials;
            const bool with_identity = (request.flags & SXN_SPAWN_FLAG_IDENTITY) != 0;
            if (with_identity) {
                sxn_identity identity = {};
                if (!sx::validate_user_range(context->rsi, sizeof(identity), false) ||
                    !sx::copy_from_user(&identity, context->rsi, sizeof(identity))) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                    return context;
                }
                if (!cred::acts_as_system(caller->credentials)) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_EPERM));
                    return context;
                }
                child_identity = {identity.uid, identity.euid, identity.gid};
            }
            for (int index = 0; index < 3; ++index) {
                const int32_t handle = request.std_handles[index];
                if (handle < -1 || (handle >= 0 && !handle_is_open(*caller, handle))) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_EBADF));
                    return context;
                }
            }
            for (uint32_t index = 0; index < request.handle_count; ++index) {
                if (request.handles[index] < 0 || !handle_is_open(*caller, request.handles[index])) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_EBADF));
                    return context;
                }
            }

            // Another subsystem's ABI, today only Linux: the block names it
            // and carries the environment, copied here like argv.
            const bool with_subsystem = (request.flags & SXN_SPAWN_FLAG_SUBSYSTEM) != 0;
            sxn_spawn_subsystem foreign = {};
            if (with_subsystem &&
                (!sx::validate_user_range(context->rdx, sizeof(foreign), false) ||
                 !sx::copy_from_user(&foreign, context->rdx, sizeof(foreign)) ||
                 foreign.subsystem != SXN_SUBSYSTEM_LINUX)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }
            SpawnArguments* environment = nullptr;
            if (with_subsystem) {
                environment = static_cast<SpawnArguments*>(heap::allocate(sizeof(SpawnArguments)));
                if (environment == nullptr) {
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOMEM));
                    return context;
                }
                if (!copy_spawn_strings(*caller, foreign.envp, foreign.envc, *environment)) {
                    heap::free(environment);
                    context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                    return context;
                }
            }

            SavedContext spawn_context = *context;
            spawn_context.rdi = request.path;
            spawn_context.rsi = request.argv;
            spawn_context.rdx = static_cast<uint64_t>(static_cast<int64_t>(request.argc));
            vfs::PathBuffer path;
            vfs::PathBuffer resolved;
            auto* arguments = static_cast<SpawnArguments*>(heap::allocate(sizeof(SpawnArguments)));
            if (path == nullptr || resolved == nullptr || arguments == nullptr) {
                heap::free(arguments);
                heap::free(environment);
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOMEM));
                return context;
            }
            if (!copy_spawn_arguments(*caller, spawn_context, path, path.capacity(), *arguments)) {
                heap::free(arguments);
                heap::free(environment);
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_E2BIG));
                return context;
            }
            // A Linux path names a file in the guest tree; anything else is a
            // path from the root.
            const bool path_ok = with_subsystem
                ? linux_guest_path(path, resolved, resolved.capacity())
                : resolve_path_from_root(path, resolved, resolved.capacity());
            if (!path_ok) {
                heap::free(arguments);
                heap::free(environment);
                context->rax = static_cast<uint64_t>(sx::negative_error(with_subsystem ? SX_ENOENT : SX_E2BIG));
                return context;
            }

            ImageFailure failure = ImageFailure::none;
            LinuxLaunch launch = {};
            if (with_subsystem) {
                launch.execfn = path;
                launch.envp = environment->argv;
                launch.envc = environment->argc;
            }
            Process* child = create_process_internal(resolved, arguments->argc, arguments->argv, caller,
                request.std_handles[0], request.std_handles[1], request.std_handles[2], failure,
                with_identity ? &child_identity : nullptr, with_subsystem ? &launch : nullptr);
            if (child != nullptr && !add_spawn_handles(*child, *caller, request.handles, request.handle_count)) {
                failure = ImageFailure::no_handles;
                child = nullptr;
            }
            heap::free(arguments);
            heap::free(environment);
            // The child's subsystem keeps the directory, checking its own
            // rules (search permission, with the child's identity); a refusal
            // reaps the child and is the spawn's answer.
            if (child != nullptr && with_directory) {
                const int refused = set_spawn_directory(*child, start_directory);
                if (refused != 0) {
                    context->rax = static_cast<uint64_t>(refused);
                    return context;
                }
            }
            context->rax = static_cast<uint64_t>(child != nullptr
                ? static_cast<int>(child->pid)
                : sx::negative_error(image_failure_errno(failure)));
            return context;
        }
        case SXN_SYS_WAITPID: {
            const int result = waitpid_child(*self, static_cast<int64_t>(context->rdi), context->rsi);
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        // Sincronizacion y memoria compartida: los mismos nucleos publicados
        // que usa la traduccion POSIX (las banderas SXN_* coinciden en valor
        // con las del SDK; el contrato nativo es dueno de sus nombres).
        case SXN_SYS_EVENT_CREATE:
            context->rax = static_cast<uint64_t>(create_event_handle(*caller, static_cast<uint32_t>(context->rdi)));
            return context;
        case SXN_SYS_EVENT_SET:
            context->rax = static_cast<uint64_t>(set_event_handle(*caller, context->rdi));
            return context;
        case SXN_SYS_EVENT_RESET:
            context->rax = static_cast<uint64_t>(reset_event_handle(*caller, context->rdi));
            return context;
        case SXN_SYS_WAIT_ONE: {
            const int result = wait_on_handle(*self, context->rdi, static_cast<int64_t>(context->rsi));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SXN_SYS_SOCKET_CREATE:
            context->rax = native_socket_create(*caller, context->rdi);
            return context;
        case SXN_SYS_SOCKET_BIND:
        case SXN_SYS_SOCKET_CONNECT:
        case SXN_SYS_SOCKET_STATUS:
        case SXN_SYS_SOCKET_SENDTO:
        case SXN_SYS_SOCKET_RECVFROM:
            context->rax = native_socket_call(*caller, context->rax, context->rdi, context->rsi);
            return context;
        case SXN_SYS_WAIT_IO: {
            const int result = native_wait_io(*self, context->rdi, context->rsi, static_cast<int64_t>(context->rdx));
            if (result == kBlockedResult) return choose_next_context(context);
            context->rax = result;
            return context;
        }
        case SXN_SYS_WAIT_MANY: {
            object::Header* handles[kMaxWaitHandles] = {};
            const int checked = native_wait_targets(*caller, context->rdi, context->rsi, handles);
            if (checked < 0) {
                context->rax = static_cast<uint64_t>(checked);
                return context;
            }
            const int result = detail::begin_object_wait(*self, handles, static_cast<size_t>(checked), false,
                static_cast<int64_t>(context->rdx));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SXN_SYS_SECTION_CREATE:
            context->rax = static_cast<uint64_t>(create_section_handle(*caller, context->rdi, static_cast<uint32_t>(context->rsi)));
            return context;
        case SXN_SYS_SECTION_OPEN_RANGE:
            context->rax = static_cast<uint64_t>(open_range_section_handle(*caller, context->rdi, context->rsi,
                context->rdx, static_cast<uint32_t>(context->r10)));
            return context;
        case SXN_SYS_MAP_VIEW:
            context->rax = static_cast<uint64_t>(map_view_handle(*caller, context->rdi, static_cast<uint32_t>(context->rsi)));
            return context;
        case SXN_SYS_MAP_VIEW_AT:
            context->rax = static_cast<uint64_t>(map_view_base_handle(*caller, context->rdi, context->rsi,
                static_cast<uint32_t>(context->rdx)));
            return context;
        case SXN_SYS_UNMAP_VIEW:
            context->rax = static_cast<uint64_t>(unmap_view_address(*caller, context->rdi));
            return context;
        case SXN_SYS_PROTECT_VIEW:
            context->rax = static_cast<uint64_t>(protect_view_address(*caller, context->rdi,
                static_cast<uint32_t>(context->rsi)));
            return context;
        // Graficos: mismos internals (display::*) y misma sesion exclusiva por
        // pid que los ioctls GPU de posix (kernel/gpu_device.cpp). La sesion se
        // libera sola al morir el proceso (display::release_session_for en el
        // terminate).
        case SXN_SYS_GFX_INFO: {
            if (!sx::validate_user_range(context->rdi, sizeof(sxn_gfx_info), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }

            savanxp_gpu_info gpu_info = {};
            if (!display::get_info(gpu_info)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENODEV));
                return context;
            }

            sxn_gfx_info info = {};
            info.width = gpu_info.width;
            info.height = gpu_info.height;
            info.pitch = gpu_info.pitch;
            info.bpp = gpu_info.bpp;
            info.buffer_size = gpu_info.buffer_size;
            if (!sx::copy_to_user(context->rdi, &info, sizeof(info))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }

            context->rax = 0;
            return context;
        }
        case SXN_SYS_GFX_ACQUIRE: {
            context->rax = static_cast<uint64_t>(
                display::acquire_session(caller->pid) ? 0 : sx::negative_error(SX_EBUSY));
            return context;
        }
        case SXN_SYS_GFX_RELEASE: {
            if (!display::owns_session(caller->pid)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EBUSY));
                return context;
            }
            display::release_session_resources();
            display::release_session(caller->pid);
            context->rax = 0;
            return context;
        }
        case SXN_SYS_GFX_PRESENT: {
            if (!display::owns_session(caller->pid)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EBUSY));
                return context;
            }

            sxn_gfx_present region = {};
            if (!sx::validate_user_range(context->rdi, sizeof(region), false) ||
                !sx::copy_from_user(&region, context->rdi, sizeof(region))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }

            const savanxp_fb_info& fb = display::framebuffer_info();
            if (region.pixels == 0 || region.source_pitch == 0 || region.width == 0 ||
                region.height == 0 || region.x >= fb.width || region.y >= fb.height ||
                region.width > (fb.width - region.x) ||
                region.height > (fb.height - region.y)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }

            const uint64_t row_bytes = static_cast<uint64_t>(region.width) * sizeof(uint32_t);
            const uint64_t last_row = static_cast<uint64_t>(region.y + region.height - 1);
            const uint64_t touched_bytes = (last_row * region.source_pitch) +
                (static_cast<uint64_t>(region.x) * sizeof(uint32_t)) + row_bytes;
            if (!sx::validate_user_range(region.pixels, touched_bytes, false)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }

            // The backend reads the caller's pixels in place (SMAP window).
            arch::user_access_begin();
            const bool presented = display::present_region(
                reinterpret_cast<const void*>(region.pixels),
                region.source_pitch,
                region.x,
                region.y,
                region.width,
                region.height
            );
            arch::user_access_end();
            context->rax = static_cast<uint64_t>(presented ? 0 : sx::negative_error(SX_EIO));
            return context;
        }
        case SXN_SYS_CLOSE:
            context->rax = static_cast<uint64_t>(native_close(*caller, context->rdi));
            return context;
        case SXN_SYS_DUPLICATE:
            context->rax = static_cast<uint64_t>(native_duplicate(*caller, context->rdi));
            return context;
        case SXN_SYS_READ: {
            const int result = native_read(*self, context->rdi, context->rsi, static_cast<size_t>(context->rdx));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SXN_SYS_WRITE: {
            const int result = native_write(*self, context->rdi, context->rsi, static_cast<size_t>(context->rdx));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SXN_SYS_OPEN_FILE:
            context->rax = static_cast<uint64_t>(native_open_file(*caller, context->rdi, static_cast<uint32_t>(context->rsi)));
            return context;
        case SXN_SYS_WRITE_FILE:
            return finish_native(*context, native_write_file(*self, context->rdi, context->rsi, static_cast<size_t>(context->rdx)));
        case SXN_SYS_QUERY_PATH:
            context->rax = static_cast<uint64_t>(native_query_path(*caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx)));
            return context;
        case SXN_SYS_OPEN_DIRECTORY:
            context->rax = static_cast<uint64_t>(native_open_directory(*caller, context->rdi));
            return context;
        case SXN_SYS_READ_DIRECTORY:
            context->rax = static_cast<uint64_t>(native_read_directory(*caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx)));
            return context;
        case SXN_SYS_CREATE_FILE:
            context->rax = static_cast<uint64_t>(native_create_file(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_FLUSH_FILE:
            return finish_native(*context, native_flush_file(*self, context->rdi));
        case SXN_SYS_LOCK_FILE: {
            const int result = native_lock_file(*self, context->rdi, context->rsi, context->rdx, context->r10);
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SXN_SYS_UNLOCK_FILE:
            context->rax = static_cast<uint64_t>(native_unlock_file(*caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_RANDOM_BYTES:
            context->rax = static_cast<uint64_t>(native_random_bytes(context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_RANDOM_STATUS:
            context->rax = static_cast<uint64_t>(native_random_status(context->rdi));
            return context;
        case SXN_SYS_CLOCK_STATUS:
            context->rax = static_cast<uint64_t>(native_clock_status(context->rdi));
            return context;
        case SXN_SYS_TIMEZONE_GET: {
            static_assert(sizeof(sxn_timezone) == sizeof(savanxp_timezone), "timezone struct mismatch");
            if (!sx::validate_user_range(context->rdi, sizeof(sxn_timezone), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }
            savanxp_timezone tz = {};
            rtc::get_timezone(tz);
            context->rax = sx::copy_to_user(context->rdi, &tz, sizeof(tz))
                ? 0u
                : static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
            return context;
        }
        case SXN_SYS_TIMEZONE_SET: {
            if (!sx::validate_user_range(context->rdi, sizeof(sxn_timezone), false)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }
            savanxp_timezone tz = {};
            if (!sx::copy_from_user(&tz, context->rdi, sizeof(tz))) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }
            if (!cred::acts_as_system(caller->credentials)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EPERM));
                return context;
            }
            context->rax = static_cast<uint64_t>(rtc::set_timezone(tz));
            return context;
        }
        case SXN_SYS_SET_SYSTEM_TIME: {
            // The clock is every process's: setting it needs the system.
            if (!cred::acts_as_system(caller->credentials)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EPERM));
                return context;
            }
            context->rax = static_cast<uint64_t>(rtc::set_epoch_seconds(context->rdi));
            return context;
        }
        case SXN_SYS_MAKE_DIRECTORY:
            return finish_native(*context, native_make_directory(*self, context->rdi));
        case SXN_SYS_QUERY_IDENTITY: {
            const sxn_identity identity = {
                caller->credentials.uid, caller->credentials.euid, caller->credentials.gid, 0u};
            context->rax = sx::validate_user_range(context->rdi, sizeof(identity), true) &&
                    sx::copy_to_user(context->rdi, &identity, sizeof(identity))
                ? 0u
                : static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
            return context;
        }
        case SXN_SYS_RENAME_PATH:
        case SXN_SYS_RENAME_NOREPLACE:
            return finish_native(*context, native_rename_path(*self, context->rdi, context->rsi,
                                                             context->rax == SXN_SYS_RENAME_PATH));
        case SXN_SYS_DELETE_PATH:
            return finish_native(*context, native_delete_path(*self, context->rdi));
        case SXN_SYS_DELETE_DIRECTORY:
            return finish_native(*context, native_delete_directory(*self, context->rdi));
        case SXN_SYS_SET_OWNER:
            context->rax = static_cast<uint64_t>(native_set_owner(*caller, context->rdi,
                static_cast<uint32_t>(context->rsi), static_cast<uint32_t>(context->rdx)));
            return context;
        case SXN_SYS_SEEK_FILE:
            context->rax = static_cast<uint64_t>(native_seek_file(*caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_READ_FILE_AT:
        case SXN_SYS_WRITE_FILE_AT:
            context->rax = static_cast<uint64_t>(native_transfer_at(*caller, context->rdi, context->rsi,
                static_cast<size_t>(context->rdx), context->r10, context->rax == SXN_SYS_WRITE_FILE_AT,
                sx::AppendHandle::write_at_position));
            return context;
        case SXN_SYS_WRITE_IF_UNCHANGED:
            context->rax = native_write_if_unchanged(*self, context->rdi, context->rsi, context->rdx, context->r10);
            return context;
        case SXN_SYS_FILE_REVISION: {
            const auto* file = file_handle(*caller, context->rdi, object::access_query);
            context->rax = file ? file_revision(*file->node) : static_cast<uint64_t>(-SX_EBADF);
            return context;
        }
        case SXN_SYS_DELETE_IF_UNCHANGED:
            context->rax = native_delete_if_unchanged(*caller, context->rdi, context->rsi, context->rdx);
            return context;
        case SXN_SYS_SET_FILE_SIZE:
            context->rax = static_cast<uint64_t>(native_set_file_size(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_QUERY_FILE:
            context->rax = static_cast<uint64_t>(native_query_file(*caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx)));
            return context;
        case SXN_SYS_QUERY_VOLUME:
            context->rax = static_cast<uint64_t>(native_query_volume(*caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx)));
            return context;
        case SXN_SYS_SET_FILE_MODE:
            context->rax = static_cast<uint64_t>(native_set_file_mode(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_READ_LINK:
            context->rax = static_cast<uint64_t>(native_read_link(*caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx)));
            return context;
        case SXN_SYS_MAKE_LINK:
            context->rax = static_cast<uint64_t>(native_make_link(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_QUERY_LINK:
            context->rax = static_cast<uint64_t>(native_query_link(*caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx)));
            return context;
        case SXN_SYS_SET_FILE_TIME:
            context->rax = static_cast<uint64_t>(native_set_file_time(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_QUERY_FILE_ID:
            context->rax = static_cast<uint64_t>(native_query_file_id(*caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx)));
            return context;
        case SXN_SYS_OPEN_DEVICE:
            context->rax = static_cast<uint64_t>(native_open_device(*caller, context->rdi, static_cast<uint32_t>(context->rsi)));
            return context;
        case SXN_SYS_DEVICE_CONTROL:
            context->rax = static_cast<uint64_t>(native_device_control(*caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_CLOCK:
            context->rax = timer::monotonic_ns();
            return context;
        case SXN_SYS_SYSTEM_TIME:
            context->rax = rtc::epoch_seconds();
            return context;
        case SXN_SYS_SYSTEM_TIME_NS:
            context->rax = rtc::epoch_ns();
            return context;
        case SXN_SYS_PORT_CREATE:
            context->rax = static_cast<uint64_t>(native_port_create(*caller, context->rdi));
            return context;
        case SXN_SYS_PORT_CONNECT:
            context->rax = static_cast<uint64_t>(native_port_connect(*caller, context->rdi, context->rsi, 0));
            return context;
        case SXN_SYS_PORT_CONNECT_EX:
            if (context->rdx == 0) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }
            context->rax = static_cast<uint64_t>(native_port_connect(*caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_PORT_ACCEPT:
            context->rax = static_cast<uint64_t>(native_port_accept(*caller, context->rdi, context->rsi, false));
            return context;
        case SXN_SYS_PORT_ACCEPT_EX:
            context->rax = static_cast<uint64_t>(native_port_accept(*caller, context->rdi, context->rsi, true));
            return context;
        case SXN_SYS_PIPE_SEND_HANDLE:
            context->rax = static_cast<uint64_t>(native_pipe_send_handle(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_PIPE_RECEIVE_HANDLE:
            context->rax = static_cast<uint64_t>(native_pipe_receive_handle(*caller, context->rdi));
            return context;
        case SXN_SYS_TERMINATE:
            context->rax = static_cast<uint64_t>(native_terminate(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_THREAD_CREATE: {
            uint32_t tid = 0;
            const uint64_t tid_out = context->r10;
            if (tid_out != 0 && !sx::validate_user_range(tid_out, sizeof(tid), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }
            const int handle = create_thread(*caller, context->rdi, context->rsi, context->rdx, tid);
            if (handle >= 0 && tid_out != 0) {
                (void)sx::copy_to_user(tid_out, &tid, sizeof(tid));
            }
            context->rax = static_cast<uint64_t>(handle);
            return context;
        }
        case SXN_SYS_THREAD_EXIT:
            exit_current_thread(static_cast<int>(context->rdi));
        case SXN_SYS_THREAD_EXIT_CODE: {
            int exit_code = 0;
            if (!sx::validate_user_range(context->rsi, sizeof(int32_t), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return context;
            }
            const int result = thread_exit_code(*caller, context->rdi, exit_code);
            if (result == 0) {
                const int32_t value = exit_code;
                (void)sx::copy_to_user(context->rsi, &value, sizeof(value));
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SXN_SYS_THREAD_ID:
            context->rax = self->tid;
            return context;
        case SXN_SYS_SET_THREAD_BASE:
            context->rax = static_cast<uint64_t>(
                set_thread_base(*self, static_cast<uint32_t>(context->rdi), context->rsi));
            return context;
        case SXN_SYS_WAIT_ADDRESS: {
            const int result = wait_on_address(*self, context->rdi, context->rsi, context->rdx,
                static_cast<int64_t>(context->r10));
            if (result == kBlockedResult) {
                return choose_next_context(context);
            }
            context->rax = static_cast<uint64_t>(result);
            return context;
        }
        case SXN_SYS_WAKE_ADDRESS:
            context->rax = static_cast<uint64_t>(
                wake_address(*caller, context->rdi, static_cast<uint32_t>(context->rsi)));
            return context;
        case SXN_SYS_PIPE_CREATE:
            context->rax = static_cast<uint64_t>(native_pipe_create(*caller, context->rdi));
            return context;
        case SXN_SYS_SET_NONBLOCKING:
            context->rax = static_cast<uint64_t>(native_set_nonblocking(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_PROCESS_QUERY:
            context->rax = static_cast<uint64_t>(native_process_query(context->rdi, context->rsi));
            return context;
        case SXN_SYS_PROCESS_SNAPSHOT:
            context->rax = static_cast<uint64_t>(native_process_snapshot(context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_SYSTEM_INFO:
            context->rax = static_cast<uint64_t>(native_system_info(context->rdi, context->rsi));
            return context;
        case SXN_SYS_LOG_READ:
            context->rax = static_cast<uint64_t>(
                native_log_read(*caller, context->rdi, context->rsi, context->rdx, context->r10));
            return context;
        case SXN_SYS_STORAGE_SNAPSHOT:
            context->rax = static_cast<uint64_t>(
                native_storage_snapshot(context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_DEVICE_SNAPSHOT:
            context->rax = static_cast<uint64_t>(
                native_device_snapshot(context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_STORAGE_READ:
        case SXN_SYS_STORAGE_WRITE:
            context->rax = static_cast<uint64_t>(native_storage_io(*caller,
                context->rax == SXN_SYS_STORAGE_WRITE, context->rdi, context->rsi, context->rdx, context->r10));
            return context;
        case SXN_SYS_STORAGE_RESCAN:
            context->rax = static_cast<uint64_t>(native_storage_rescan(*caller, context->rdi));
            return context;
        case SXN_SYS_STORAGE_MOUNT:
            context->rax = static_cast<uint64_t>(
                native_storage_mount(*caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_STORAGE_UNMOUNT:
            context->rax = static_cast<uint64_t>(native_storage_unmount(*caller, context->rdi));
            return context;
        case SXN_SYS_DEVICE_CLAIM:
            context->rax = static_cast<uint64_t>(native_device_claim(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_DEVICE_CONFIG:
            context->rax = static_cast<uint64_t>(
                native_device_config(*caller, context->rdi, context->rsi, context->rdx, context->r10));
            return context;
        case SXN_SYS_DEVICE_BAR_MAP:
            context->rax = static_cast<uint64_t>(
                native_device_bar_map(*caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_DEVICE_PORT_IO:
            context->rax = static_cast<uint64_t>(native_device_port_io(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_DEVICE_IRQ_CREATE:
            context->rax = static_cast<uint64_t>(native_device_irq_create(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_DEVICE_IRQ_REARM:
            context->rax = static_cast<uint64_t>(native_device_irq_rearm(*caller, context->rdi));
            return context;
        case SXN_SYS_DEVICE_DMA_ALLOC:
            context->rax = static_cast<uint64_t>(native_device_dma_alloc(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_DEVICE_DMA_FREE:
            context->rax = static_cast<uint64_t>(native_device_dma_free(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_DEVICE_NIC_ATTACH:
            context->rax = static_cast<uint64_t>(native_device_nic_attach(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_DEVICE_NIC_NOTIFY:
            context->rax = static_cast<uint64_t>(native_device_nic_notify(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_DEVICE_POLICY:
            context->rax = static_cast<uint64_t>(native_device_policy(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_DEVICE_USB_OP:
            context->rax = static_cast<uint64_t>(native_device_usb_op(*caller, context->rdi, context->rsi));
            return context;
        case SXN_SYS_DEVICE_EVENTS:
            context->rax = static_cast<uint64_t>(
                native_device_events(context->rdi, context->rsi, context->rdx, context->r10));
            return context;
        case SXN_SYS_DEVICE_MANAGE:
            context->rax = static_cast<uint64_t>(
                native_device_manage(*caller, context->rdi, context->rsi, context->rdx));
            return context;
        case SXN_SYS_DIR_WATCH_OPEN: {
            vfs::PathBuffer path;
            const sx_status status = native_absolute_path(*caller, context->rdi, path);
            if (status != sx::kStatusOk) {
                context->rax = static_cast<uint64_t>(sx::negative_error(status));
                return context;
            }
            context->rax = static_cast<uint64_t>(
                process::open_dir_watch(*caller, path,
                                        static_cast<uint32_t>(context->rsi),
                                        static_cast<uint32_t>(context->rdx)));
            return context;
        }
        case SXN_SYS_DIR_WATCH_RESET:
            context->rax = static_cast<uint64_t>(process::reset_dir_watch(*caller, context->rdi));
            return context;
        default:
            break;
    }

    // Standalone native: a native process only speaks SXN. Any number outside
    // the contract (including the POSIX range) is ENOSYS without delegation.
    context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENOSYS));
    return context;
}

namespace detail {

namespace {

} // namespace

// BKL-free native file, wall-clock, GPU, audio and input syscalls
// (SMP_ROADMAP.md, slices 5.6a, 5.7a and 5.7b). File operations run under the
// non-spinning storage owner gate; wall-clock reads run under g_rtc_lock
// (Rank::rtc); /dev/gpu0 control and gfx info run under Rank::gpu; /dev/audio0
// runs under Rank::audio; /dev/input0|/dev/mouse0|/dev/keyboard|/dev/pointer
// run under Rank::input.
bool try_unlocked_native_file_syscall(Thread& caller, SavedContext* context, SavedContext*& out_context) {
    out_context = context;
    const uint64_t number = context->rax;
    Process& proc = *caller.process;
    if (proc.subsystem_id != subsystem::Id::native && !native_call_open_to_all_subsystems(number)) {
        return false;
    }

    switch (number) {
        case SXN_SYS_DEVICE_CONTROL: {
            uint32_t granted_access = object::access_none;
            object::Header* header = lookup_handle_retained(proc, context->rdi, object::access_query, &granted_access);
            object::IoObject* file = object::as_io(header);
            if (file == nullptr || file->kind != HandleKind::device) {
                release_object_with_bkl_if_last(header);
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
                release_object_with_bkl_if_last(header);
                return false;
            }
            const int result = device::ioctl(
                file->device, file->device_state, context->rsi, context->rdx, granted_access);
            release_object_with_bkl_if_last(header);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_SOCKET_CREATE: {
            if (nic::requires_kernel_lock()) {
                return false;
            }
            context->rax = static_cast<uint64_t>(native_socket_create(proc, context->rdi));
            return true;
        }
        case SXN_SYS_SOCKET_BIND:
        case SXN_SYS_SOCKET_CONNECT:
        case SXN_SYS_SOCKET_STATUS:
        case SXN_SYS_SOCKET_SENDTO:
        case SXN_SYS_SOCKET_RECVFROM: {
            if (nic::requires_kernel_lock()) {
                return false;
            }
            const uint32_t access = number == SXN_SYS_SOCKET_RECVFROM ? object::access_read :
                (number == SXN_SYS_SOCKET_STATUS ? object::access_query : object::access_write);
            object::Header* header = lookup_handle_retained(proc, context->rdi, access);
            object::IoObject* file = object::as_io(header);
            int result = -SX_EBADF;
            if (file != nullptr && file->kind == HandleKind::socket) {
                result = -SX_EINVAL;
                if (number == SXN_SYS_SOCKET_BIND) {
                    result = net::bind_socket(file->socket, context->rsi);
                } else if (number == SXN_SYS_SOCKET_CONNECT) {
                    result = net::connect_socket(file->socket, context->rsi, 0, true);
                } else if (number == SXN_SYS_SOCKET_STATUS) {
                    net::poll();
                    result = net::socket_status(file->socket);
                } else {
                    sxn_datagram request = {};
                    if (sx::copy_from_user(&request, context->rsi, sizeof(request))) {
                        if (number == SXN_SYS_SOCKET_SENDTO) {
                            result = net::sendto_socket(file->socket, request.buffer, request.size, request.endpoint, true);
                        } else {
                            result = net::recvfrom_socket(file->socket, request.buffer, request.size, request.endpoint, 0, true);
                        }
                    }
                }
            }
            release_object_with_bkl_if_last(header);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_GFX_INFO: {
            if (!sx::validate_user_range(context->rdi, sizeof(sxn_gfx_info), true)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
                return true;
            }
            savanxp_gpu_info gpu_info = {};
            if (!display::get_info(gpu_info)) {
                context->rax = static_cast<uint64_t>(sx::negative_error(SX_ENODEV));
                return true;
            }
            sxn_gfx_info info = {};
            info.width = gpu_info.width;
            info.height = gpu_info.height;
            info.pitch = gpu_info.pitch;
            info.bpp = gpu_info.bpp;
            info.buffer_size = gpu_info.buffer_size;
            context->rax = sx::copy_to_user(context->rdi, &info, sizeof(info))
                ? 0
                : static_cast<uint64_t>(sx::negative_error(SX_EINVAL));
            return true;
        }
        case SXN_SYS_SYSTEM_TIME:
            context->rax = rtc::epoch_seconds();
            return true;
        case SXN_SYS_SYSTEM_TIME_NS:
            context->rax = rtc::epoch_ns();
            return true;
        case SXN_SYS_READ:
        case SXN_SYS_WRITE: {
            const bool is_write = number == SXN_SYS_WRITE;
            const uint32_t access = is_write ? object::access_write : object::access_read;
            object::Header* probe_header = lookup_handle_retained(proc, context->rdi, access);
            object::IoObject* probe_file = object::as_io(probe_header);
            if (probe_file == nullptr) {
                release_object_with_bkl_if_last(probe_header);
                return false;
            }
            if (probe_file->kind == HandleKind::socket) {
                if (nic::requires_kernel_lock()) {
                    release_object_with_bkl_if_last(probe_header);
                    return false;
                }
                int result = 0;
                const uint32_t required_flag = is_write ? open_write : open_read;
                const size_t count = static_cast<size_t>(context->rdx);
                if ((probe_file->open_flags & required_flag) == 0) {
                    result = sx::negative_error(SX_EBADF);
                } else if (count == 0) {
                    result = 0;
                } else if (!sx::validate_user_range(context->rsi, count, !is_write)) {
                    result = sx::negative_error(SX_EINVAL);
                } else {
                    result = is_write
                        ? net::write_socket(probe_file->socket, context->rsi, count, true)
                        : net::read_socket(probe_file->socket, context->rsi, count, true);
                }
                release_object_with_bkl_if_last(probe_header);
                context->rax = static_cast<uint64_t>(result);
                return true;
            }
            if (probe_file->kind == HandleKind::device) {
                const bool unlocked_dev =
                    audio_device::is_audio_device(probe_file->device) ||
                    (!is_write && ui::is_unlocked_input_device(probe_file->device, /*is_read=*/true));
                if (!unlocked_dev) {
                    release_object_with_bkl_if_last(probe_header);
                    return false;
                }
                int result = 0;
                const uint32_t required_flag = is_write ? open_write : open_read;
                const size_t count = static_cast<size_t>(context->rdx);
                if ((probe_file->open_flags & required_flag) == 0) {
                    result = sx::negative_error(SX_EBADF);
                } else if (count == 0) {
                    result = 0;
                } else if (!sx::validate_user_range(context->rsi, count, !is_write)) {
                    result = sx::negative_error(SX_EINVAL);
                } else {
                    result = is_write
                        ? device::write(probe_file->device, context->rsi, count)
                        : device::read(probe_file->device, context->rsi, count);
                }
                release_object_with_bkl_if_last(probe_header);
                context->rax = static_cast<uint64_t>(result);
                return true;
            }
            const bool is_regular_file = probe_file->kind == HandleKind::vnode &&
                                         probe_file->node != nullptr &&
                                         probe_file->node->type == vfs::NodeType::file;
            release_object_with_bkl_if_last(probe_header);
            if (!is_regular_file) {
                return false;
            }
            if (!try_enter_unlocked_storage(caller, context, out_context, is_write)) {
                return true;
            }
            object::Header* header = lookup_handle_retained(proc, context->rdi, access);
            object::IoObject* file = object::as_io(header);
            if (file == nullptr || file->kind != HandleKind::vnode ||
                file->node == nullptr || file->node->type != vfs::NodeType::file) {
                leave_unlocked_storage();
                release_object_with_bkl_if_last(header);
                return false;
            }
            const size_t count = static_cast<size_t>(context->rdx);
            const size_t capped = count < sx::kMaxIoCount ? count : sx::kMaxIoCount;
            const int result = sx::io_result_value(is_write
                ? sx::write_file(proc, *file, context->rsi, capped)
                : sx::read_file(proc, *file, context->rsi, capped));
            leave_unlocked_storage();
            release_object_with_bkl_if_last(header);
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_READ_FILE_AT:
        case SXN_SYS_WRITE_FILE_AT: {
            const bool is_write = number == SXN_SYS_WRITE_FILE_AT;
            if (!try_enter_unlocked_storage(caller, context, out_context, is_write)) {
                return true;
            }
            const int result = native_transfer_at(proc, context->rdi, context->rsi,
                static_cast<size_t>(context->rdx), context->r10, is_write,
                sx::AppendHandle::write_at_position);
            leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_SEEK_FILE: {
            if (!try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            const int64_t result = native_seek_file(proc, context->rdi, context->rsi, context->rdx);
            leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_WRITE_FILE: {
            if (!try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            const int result = native_write_file(caller, context->rdi, context->rsi, static_cast<size_t>(context->rdx));
            leave_unlocked_storage();
            out_context = finish_native(*context, result);
            return true;
        }
        case SXN_SYS_WRITE_IF_UNCHANGED: {
            if (!try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            const uint64_t result = native_write_if_unchanged(caller, context->rdi, context->rsi, context->rdx, context->r10);
            leave_unlocked_storage();
            context->rax = result;
            return true;
        }
        case SXN_SYS_DELETE_IF_UNCHANGED: {
            if (!try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            const uint64_t result = native_delete_if_unchanged(proc, context->rdi, context->rsi, context->rdx);
            leave_unlocked_storage();
            context->rax = result;
            return true;
        }
        case SXN_SYS_FLUSH_FILE: {
            if (!try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            const int result = native_flush_file(caller, context->rdi);
            leave_unlocked_storage();
            out_context = finish_native(*context, result);
            return true;
        }
        case SXN_SYS_MAKE_DIRECTORY: {
            if (!try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            const int result = native_make_directory(caller, context->rdi);
            leave_unlocked_storage();
            out_context = finish_native(*context, result);
            return true;
        }
        case SXN_SYS_RENAME_PATH:
        case SXN_SYS_RENAME_NOREPLACE: {
            if (!try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            const int result = native_rename_path(caller, context->rdi, context->rsi, number == SXN_SYS_RENAME_PATH);
            leave_unlocked_storage();
            out_context = finish_native(*context, result);
            return true;
        }
        case SXN_SYS_DELETE_PATH: {
            if (!try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            const int result = native_delete_path(caller, context->rdi);
            leave_unlocked_storage();
            out_context = finish_native(*context, result);
            return true;
        }
        case SXN_SYS_DELETE_DIRECTORY: {
            if (!try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            const int result = native_delete_directory(caller, context->rdi);
            leave_unlocked_storage();
            out_context = finish_native(*context, result);
            return true;
        }
        case SXN_SYS_SET_FILE_SIZE: {
            if (!try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            const int result = native_set_file_size(proc, context->rdi, context->rsi);
            leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_QUERY_PATH: {
            if (!try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            const int result = native_query_path(proc, context->rdi, context->rsi, static_cast<size_t>(context->rdx));
            leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_QUERY_LINK: {
            if (!try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            const int result = native_query_link(proc, context->rdi, context->rsi, static_cast<size_t>(context->rdx));
            leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_QUERY_FILE: {
            if (!try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            const int result = native_query_file(proc, context->rdi, context->rsi, static_cast<size_t>(context->rdx));
            leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_FILE_REVISION: {
            if (!try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            const auto* file = file_handle(proc, context->rdi, object::access_query);
            const uint64_t result = file ? file_revision(*file->node) : static_cast<uint64_t>(-SX_EBADF);
            leave_unlocked_storage();
            context->rax = result;
            return true;
        }
        case SXN_SYS_READ_LINK: {
            if (!try_enter_unlocked_storage(caller, context, out_context, false)) {
                return true;
            }
            const int result = native_read_link(proc, context->rdi, context->rsi, static_cast<size_t>(context->rdx));
            leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        case SXN_SYS_MAKE_LINK: {
            if (!try_enter_unlocked_storage(caller, context, out_context, true)) {
                return true;
            }
            const int result = native_make_link(proc, context->rdi, context->rsi);
            leave_unlocked_storage();
            context->rax = static_cast<uint64_t>(result);
            return true;
        }
        default:
            return false;
    }
}

} // namespace detail

} // namespace process
