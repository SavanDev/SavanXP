#include "kernel/pty.hpp"

#include "abi/savanxp_abi.h"
#include "kernel/device.hpp"
#include "kernel/object.hpp"
#include "kernel/process.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/vfs.hpp"

namespace {

constexpr unsigned kPairs = 16;
constexpr unsigned kBuffer = 8192;
constexpr uint64_t kMaster = 1u << 8;
static_assert(kPairs <= 100 && sizeof(savanxp_pty_size) == 8);

// Under the kernel lock, like the device and VFS operations that call us.
struct Queue { unsigned head, size; uint8_t bytes[kBuffer]; };
struct Pair {
    vfs::Vnode* published;
    uint32_t slave_opens;
    bool master_open;
    bool locked;
    savanxp_pty_size size;
    bool slave_seen;
    Queue to_master, to_slave;
};
Pair g_pairs[kPairs] = {};
device::Device g_slaves[kPairs] = {};

int open_master(device::Device&, const cred::Credentials& who, uint64_t& state) {
    for (unsigned i = 0; i < kPairs; ++i) {
        Pair& pair = g_pairs[i];
        if (pair.master_open || pair.slave_opens != 0) continue;
        char path[sizeof("/dev/pts/99")] = "/dev/pts/";
        if (i >= 10) {
            path[9] = static_cast<char>('0' + i / 10);
            path[10] = static_cast<char>('0' + i % 10);
        } else {
            path[9] = static_cast<char>('0' + i);
        }
        if (vfs::open(cred::system(), path, 0, 0) != nullptr) continue;
        auto* const node = vfs::install_external_file(path, vfs::Backend::device, &g_slaves[i], 0, true);
        if (node == nullptr) return SX_ENOMEM;
        // There is no tty group policy yet. Do not grant group or other access.
        vfs::set_ownership(*node, who.euid, who.gid, vfs::kModeFile | 0600);
        pair.published = node;
        pair.master_open = true;
        pair.locked = true;
        pair.size = {};
        pair.slave_seen = false;
        pair.to_master.head = pair.to_master.size = pair.to_slave.head = pair.to_slave.size = 0;
        state = kMaster | i;
        return 0;
    }
    return SX_ENOSPC;
}

int open_slave(device::Device& driver, const cred::Credentials&, uint64_t& state) {
    const auto index = static_cast<unsigned>(&driver - g_slaves);
    Pair& pair = g_pairs[index];
    if (!pair.master_open || pair.locked) return SX_EIO;
    ++pair.slave_opens;
    pair.slave_seen = true;
    state = index;
    return 0;
}

void close_endpoint(uint64_t state) {
    Pair& pair = g_pairs[state & ~kMaster];
    if ((state & kMaster) != 0) {
        pair.master_open = false;
        if (pair.published != nullptr) {
            vfs::unpublish_device(*pair.published);
            pair.published = nullptr;
        }
    } else {
        if (--pair.slave_opens == 0) pair.to_slave.size = pair.to_slave.head = 0;
    }
}

int endpoint_control(uint64_t& state, uint64_t request, uint64_t argument, uint32_t) {
    const bool master = (state & kMaster) != 0;
    const auto index = static_cast<uint32_t>(state & ~kMaster);
    Pair& pair = g_pairs[index];
    switch (request) {
        case PTY_IOC_GET_NUMBER:
            if (!master) return -SX_ENOTTY;
            return sx::copy_to_user(argument, &index, sizeof(index)) ? 0 : -SX_EINVAL;
        case PTY_IOC_SET_LOCK: {
            if (!master) return -SX_ENOTTY;
            int32_t requested = 0;
            if (!sx::copy_from_user(&requested, argument, sizeof(requested))) return -SX_EINVAL;
            pair.locked = requested != 0;
            return 0;
        }
        case PTY_IOC_GET_SIZE:
            return sx::copy_to_user(argument, &pair.size, sizeof(pair.size)) ? 0 : -SX_EINVAL;
        case PTY_IOC_SET_SIZE: {
            savanxp_pty_size size = {};
            if (!sx::copy_from_user(&size, argument, sizeof(size))) return -SX_EINVAL;
            pair.size = size;
            return 0;
        }
        default:
            return -SX_ENOTTY;
    }
}

device::Device g_master = {
    .name = "ptmx",
    .read = nullptr,
    .write = nullptr,
    .ioctl = nullptr,
    .close = nullptr,
    .can_read = nullptr,
    .ioctl_state = endpoint_control,
    .open_state = open_master,
    .close_state = close_endpoint,
};

} // namespace

namespace pty {

void initialize() {
    for (auto& slave : g_slaves) {
        slave = g_master;
        slave.name = "pts";
        slave.open_state = open_slave;
    }
    if (vfs::ensure_directory("/dev/pts") != nullptr)
        (void)device::register_node("/dev/ptmx", &g_master, true);
}

bool is_device(const device::Device* driver) {
    if (driver == &g_master) return true;
    for (const auto& slave : g_slaves)
        if (driver == &slave) return true;
    return false;
}

bool readable(uint64_t state) {
    const Pair& pair = g_pairs[state & ~kMaster];
    if (state & kMaster) return pair.to_master.size || (!pair.slave_opens && pair.slave_seen);
    return pair.to_slave.size || !pair.master_open;
}
bool writable(uint64_t state) {
    const Pair& pair = g_pairs[state & ~kMaster];
    return state & kMaster ? pair.slave_opens && pair.to_slave.size < kBuffer :
        pair.master_open && pair.to_master.size < kBuffer;
}
bool hungup(uint64_t state) {
    const Pair& pair = g_pairs[state & ~kMaster];
    return state & kMaster ? !pair.slave_opens && pair.slave_seen : !pair.master_open;
}

static int transfer_bytes(process::Process& proc, const object::IoObject& file,
                          uint64_t buffer, size_t count, bool write) {
    if (!count) return 0;
    const bool master = (file.device_state & kMaster) != 0;
    Pair& pair = g_pairs[file.device_state & ~kMaster];
    Queue& q = write ? (master ? pair.to_slave : pair.to_master) : (master ? pair.to_master : pair.to_slave);
    if (write && (master ? !pair.slave_opens : !pair.master_open)) return -SX_EIO;
    unsigned available = write ? kBuffer - q.size : q.size;
    if (!available) {
        if (!write && hungup(file.device_state)) return master ? -SX_EIO : 0;
        return -SX_EAGAIN;
    }
    unsigned copied = 0;
    if (available > count) available = count;
    const unsigned first = write ? (q.head + q.size) % kBuffer : q.head;
    while (copied < available) {
        const unsigned index = (first + copied) % kBuffer;
        unsigned chunk = kBuffer - index;
        if (chunk > available - copied) chunk = available - copied;
        bool ok = write ? process::read_from_process_memory(proc, q.bytes + index, buffer + copied, chunk) :
            process::write_to_process_memory(proc, buffer + copied, q.bytes + index, chunk);
        if (!ok) break;
        copied += chunk;
    }
    if (write) q.size += copied;
    else { q.size -= copied; q.head = (q.head + copied) % kBuffer; }
    return copied ? static_cast<int>(copied) : -SX_EINVAL;
}

int transfer(process::Thread& self, uint64_t fd, object::IoObject& file,
             uint64_t buffer, size_t count, bool write, bool may_block) {
    const int result = transfer_bytes(*self.process, file, buffer, count, write);
    if (result != -SX_EAGAIN || !may_block || (file.open_flags & process::open_nonblock)) return result;
    process::clear_wait_state(self);
    self.wait_reason = write ? process::WaitReason::pty_write : process::WaitReason::pty_read;
    self.wait_ticket = fd;
    // Pin the exact open description while parked; a concurrent close/reopen
    // of the descriptor must not redirect an in-flight read into another PTY.
    self.wait_handle_count = 1;
    self.wait_reserved = 1;
    self.waited_objects[0] = &file.header;
    object::retain(&file.header);
    self.blocked_read_buffer = buffer;
    self.blocked_read_capacity = count;
    self.state = process::State::blocked_wait;
    return process::kBlockedResult;
}

void recheck(process::Thread& thread) {
    const auto fd = thread.wait_ticket;
    const bool write = thread.wait_reason == process::WaitReason::pty_write;
    const auto access = write ? object::access_write : object::access_read;
    auto* file = process::detail::fd_to_io_object(*thread.process, fd, access);
    const int result = file && &file->header == thread.waited_objects[0] &&
        file->kind == process::HandleKind::device && is_device(file->device) ?
        transfer_bytes(*thread.process, *file, thread.blocked_read_buffer, thread.blocked_read_capacity, write) : -SX_EBADF;
    if (result == -SX_EAGAIN) return;
    thread.blocked_read_buffer = thread.blocked_read_capacity = 0;
    process::detail::complete_blocked_wait(thread, result);
}

bool is_slave_name(const char* name) {
    if (strncmp(name, "pts/", 4) != 0) return false;
    name += 4;
    if (name[0] < '0' || name[0] > '9') return false;
    unsigned index = static_cast<unsigned>(name[0] - '0');
    if (name[1] != '\0') {
        if (index == 0 || name[1] < '0' || name[1] > '9' || name[2] != '\0') return false;
        index = 10 * index + static_cast<unsigned>(name[1] - '0');
    }
    return index < kPairs;
}

} // namespace pty
