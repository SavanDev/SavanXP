// The neutral file path (VFS-A step 1, docs/roadmaps/open/VFS_ROADMAP.md):
// opening a node as an I/O object and moving bytes between an open file and a
// process. The native dispatcher and the POSIX translation both come here, so
// a third subsystem does not copy it a third time.

#include "kernel/sx.hpp"
#include "kernel/device.hpp"

#include <stddef.h>
#include <stdint.h>

#include "abi/savanxp_abi.h"
#include "kernel/block.hpp"
#include "kernel/credentials.hpp"
#include "kernel/file_lock.hpp"
#include "kernel/fs.hpp"
#include "kernel/heap.hpp"
#include "kernel/inventory.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/object.hpp"
#include "kernel/process.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/vfs.hpp"

namespace sx {

namespace {

// Largest piece of a write handed to a file in one vfs::write.
constexpr size_t kFileWriteChunk = 64u * 1024u;
// Largest piece of a read asked of a file in one vfs::read: one device
// command on SxFS (128 sectors), where a 256-byte piece was half a sector.
constexpr size_t kFileReadChunk = 64u * 1024u;

bool is_open_regular_file(const object::IoObject& file) {
    return file.kind == process::HandleKind::vnode && file.node != nullptr &&
           file.node->type == vfs::NodeType::file;
}

} // namespace

int io_result_value(const IoResult& result) {
    if (result.length != 0) {
        return static_cast<int>(result.length);
    }
    return result.status != kStatusOk ? negative_error(result.status) : 0;
}

sx_status open_file(const cred::Credentials& who, const char* path, uint32_t flags,
                    uint16_t create_permissions, uint32_t accept, object::IoObject*& out) {
    out = nullptr;
    vfs::Vnode* node = nullptr;
    const int opened = vfs::open(who, path, flags, create_permissions, node);
    if (opened != 0) {
        return static_cast<sx_status>(opened);
    }
    const bool is_device = node->backend == vfs::Backend::device;
    if (node->type == vfs::NodeType::directory) {
        if ((accept & open_accept_directory) == 0 || (flags & SAVANXP_OPEN_WRITE) != 0) {
            return SX_EISDIR;
        }
    } else if (is_device ? (accept & open_accept_device) == 0 : node->type != vfs::NodeType::file) {
        return SX_EINVAL;
    }

    object::IoObject* file = process::detail::allocate_io_object();
    if (file == nullptr) {
        return SX_ENOMEM;
    }
    file->kind = is_device ? process::HandleKind::device : process::HandleKind::vnode;
    file->open_flags =
        ((flags & SAVANXP_OPEN_READ) != 0 ? process::open_read : 0u) |
        ((flags & SAVANXP_OPEN_WRITE) != 0 ? process::open_write : 0u) |
        ((flags & SAVANXP_OPEN_NONBLOCK) != 0 ? process::open_nonblock : 0u) |
        ((flags & SAVANXP_OPEN_APPEND) != 0 && node->type == vfs::NodeType::file ? process::open_append : 0u);
    file->node = node;
    if (!is_device) {
        // The handle holds the node until destroy_io_object (or
        // discard_io_object, when it is never installed) releases it.
        vfs::retain(*node);
        if (node->type == vfs::NodeType::directory) {
            vfs::open_cursor(file->cursor, *node);
        }
        const size_t mount = vfs::mount_of_node(*node);
        fs::MountInfo minfo = {};
        if (mount != fs::kInvalidMount && fs::mount_info(mount, minfo)) {
            const uint32_t pci_id = block::device_pci_id(minfo.device_index);
            if (pci_id != 0 && inventory::pci_reference_by_id(pci_id, lifecycle::Holder::handle)) {
                file->held_pci_id = pci_id;
            }
        }
    }
    if (is_device) {
        auto* driver = static_cast<device::Device*>(node->data);
        if (driver != nullptr && driver->open_state != nullptr) {
            const int error = driver->open_state(*driver, who, file->device_state);
            if (error != 0) {
                process::detail::discard_io_object(file);
                return static_cast<sx_status>(error);
            }
            vfs::retain(*node);
        }
        if (driver != nullptr && driver->backing_pci_id != nullptr) {
            const uint32_t pci_id = driver->backing_pci_id();
            if (pci_id != 0 && inventory::pci_reference_by_id(pci_id, lifecycle::Holder::handle)) {
                file->held_pci_id = pci_id;
            }
        }
        file->device = driver;
    }
    file->header.destroy = process::detail::destroy_io_object;
    out = file;
    return kStatusOk;
}

namespace {

// A read from `position`, which moves on with the bytes read; the handle's
// offset is the caller's to keep or not.
IoResult read_from(process::Process& proc, object::IoObject& file, size_t& position, uint64_t user_buffer,
                   size_t count) {
    IoResult result = {kStatusOk, 0};
    if (!is_open_regular_file(file)) {
        result.status = SX_EBADF;
        return result;
    }
    // With the 256-byte stack scratch alone, SxFS read a 4 MB file as some
    // 8 000 one-sector device commands, each with the kernel lock held. The
    // heap buffer makes them runs of up to 128 sectors; the stack scratch
    // serves small reads, and any read when the heap cannot spare a buffer.
    uint8_t stack_scratch[process::detail::kPipeChunkSize];
    const size_t heap_size = count <= sizeof(stack_scratch) ? 0 :
        (count < kFileReadChunk ? count : kFileReadChunk);
    uint8_t* heap_scratch = heap_size != 0 ? static_cast<uint8_t*>(heap::allocate(heap_size)) : nullptr;
    uint8_t* scratch = heap_scratch != nullptr ? heap_scratch : stack_scratch;
    const size_t scratch_size = heap_scratch != nullptr ? heap_size : sizeof(stack_scratch);
    while (result.length < count) {
        const size_t remaining = count - result.length;
        const size_t step = remaining < scratch_size ? remaining : scratch_size;
        const vfs::Transfer transfer = vfs::read(*file.node, position, scratch, step);
        const size_t consumed = transfer.length;
        if (consumed == 0) {
            // The end of the file, or the failure the read returned.
            result.status = static_cast<sx_status>(transfer.error);
            break;
        }
        if (!process::write_to_process_memory(proc, user_buffer + result.length, scratch, consumed)) {
            result.status = SX_EINVAL;
            break;
        }
        position += consumed;
        result.length += consumed;
        if (consumed < step) {
            break;
        }
    }
    heap::free(heap_scratch);
    return result;
}

// A write at `position`, which moves on with the bytes written; with
// `at_end`, each chunk goes to the end of the file instead (append).
IoResult write_to(process::Process& proc, object::IoObject& file, size_t& position, bool at_end,
                  uint64_t user_buffer, size_t count) {
    IoResult result = {kStatusOk, 0};
    if (!is_open_regular_file(file)) {
        result.status = SX_EBADF;
        return result;
    }
    // The file sees one vfs::write per chunk, and on SxFS every write that
    // grows a file is a metadata commit: with a 256-byte stack scratch, a
    // 3 KB file was 12 commits. The heap buffer makes it one per
    // kFileWriteChunk; the stack scratch is the fallback when the heap
    // cannot spare one.
    uint8_t stack_scratch[process::detail::kPipeChunkSize];
    const size_t heap_size = count < kFileWriteChunk ? count : kFileWriteChunk;
    uint8_t* heap_scratch = heap_size != 0 ? static_cast<uint8_t*>(heap::allocate(heap_size)) : nullptr;
    uint8_t* scratch = heap_scratch != nullptr ? heap_scratch : stack_scratch;
    const size_t scratch_size = heap_scratch != nullptr ? heap_size : sizeof(stack_scratch);
    while (result.length < count) {
        const size_t remaining = count - result.length;
        const size_t step = remaining < scratch_size ? remaining : scratch_size;
        if (!process::read_from_process_memory(proc, scratch, user_buffer + result.length, step)) {
            result.status = SX_EINVAL;
            break;
        }
        if (at_end) {
            // Append is decided at each write, not at open: the end is
            // wherever the last writer, through any handle, left it. No other
            // storage call runs between two chunks of this call (the kernel
            // lock, and the doors while a read waits without it), so the
            // whole call lands in one piece (FILESYSTEMS.md, the file
            // contract).
            position = file.node->size;
        }
        const vfs::Transfer written = vfs::write(*file.node, position, scratch, step, false);
        const size_t produced = written.length;
        if (produced == 0) {
            result.status = written.error != 0 ? static_cast<sx_status>(written.error) : SX_EIO;
            break;
        }
        position += produced;
        result.length += produced;
        if (produced < step || written.error != 0) {
            // A short write; a failure after some bytes stays with them.
            result.status = static_cast<sx_status>(written.error);
            break;
        }
    }
    heap::free(heap_scratch);
    return result;
}

// Why a positioned read or write cannot run, or kStatusOk: a pipe, socket or
// device has no position (ESPIPE), a directory is EISDIR.
sx_status positioned_refusal(const object::IoObject& file, uint64_t position) {
    if (file.kind != process::HandleKind::vnode || file.node == nullptr) {
        return SX_ESPIPE;
    }
    if (file.node->type == vfs::NodeType::directory) {
        return SX_EISDIR;
    }
    return position > 0x7fffffffffffffffull ? SX_EINVAL : kStatusOk;
}

} // namespace

IoResult read_file(process::Process& proc, object::IoObject& file, uint64_t user_buffer, size_t count) {
    return read_from(proc, file, file.offset, user_buffer, count);
}

IoResult write_file(process::Process& proc, object::IoObject& file, uint64_t user_buffer, size_t count) {
    return write_to(proc, file, file.offset, (file.open_flags & process::open_append) != 0, user_buffer, count);
}

IoResult read_file_at(process::Process& proc, object::IoObject& file, uint64_t position,
                      uint64_t user_buffer, size_t count) {
    const sx_status refused = positioned_refusal(file, position);
    if (refused != kStatusOk) {
        return {refused, 0};
    }
    size_t at = static_cast<size_t>(position);
    return read_from(proc, file, at, user_buffer, count);
}

IoResult write_file_at(process::Process& proc, object::IoObject& file, uint64_t position,
                       uint64_t user_buffer, size_t count, AppendHandle append) {
    const sx_status refused = positioned_refusal(file, position);
    if (refused != kStatusOk) {
        return {refused, 0};
    }
    size_t at = static_cast<size_t>(position);
    const bool at_end =
        append == AppendHandle::write_at_end && (file.open_flags & process::open_append) != 0;
    return write_to(proc, file, at, at_end, user_buffer, count);
}

sx_status seek_file(object::IoObject& file, int64_t offset, SeekOrigin origin, uint64_t& position) {
    if (file.kind != process::HandleKind::vnode || file.node == nullptr) {
        return SX_EBADF;
    }
    if (file.node->type != vfs::NodeType::file) {
        return SX_EISDIR;
    }
    uint64_t base = 0;
    switch (origin) {
        case SeekOrigin::start:
            break;
        case SeekOrigin::current:
            base = file.offset;
            break;
        case SeekOrigin::end:
            base = file.node->size;
            break;
        default:
            return SX_EINVAL;
    }
    // Checked in unsigned arithmetic: base + offset must land in [0, INT64_MAX].
    constexpr uint64_t kMaxPosition = 0x7fffffffffffffffull;
    if (base > kMaxPosition) {
        return SX_EINVAL;
    }
    uint64_t target = 0;
    if (offset < 0) {
        const uint64_t back = static_cast<uint64_t>(-(offset + 1)) + 1u;
        if (back > base) {
            return SX_EINVAL;
        }
        target = base - back;
    } else {
        if (static_cast<uint64_t>(offset) > kMaxPosition - base) {
            return SX_EINVAL;
        }
        target = base + static_cast<uint64_t>(offset);
    }
    // A position the file's volume could never hold is refused, not kept to
    // be narrowed by the driver at the next write (SxFS v2 and FAT: 32 bits).
    if (target > vfs::max_file_size(*file.node)) {
        return SX_EINVAL;
    }
    file.offset = static_cast<size_t>(target);
    position = target;
    return kStatusOk;
}

sx_status close_handle(process::Process& proc, uint64_t handle) {
    if (handle >= process::kMaxFileHandles || proc.handles[handle].object == nullptr) {
        return SX_EBADF;
    }
    file_lock::handle_dropped(proc, proc.handles[handle].object);
    object::release(proc.handles[handle].object);
    proc.handles[handle].granted_access = object::access_none;
    proc.handles[handle].flags = object::handle_none;
    return kStatusOk;
}

} // namespace sx
