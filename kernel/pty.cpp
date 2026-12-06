#include "kernel/pty.hpp"

#include "abi/savanxp_abi.h"
#include "kernel/device.hpp"
#include "kernel/object.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/vfs.hpp"

namespace {

constexpr unsigned kPairs = 16;
constexpr uint64_t kMaster = 1u << 8;
static_assert(kPairs <= 100 && sizeof(savanxp_pty_size) == 8);

// Under the kernel lock, like the device and VFS operations that call us.
struct Pair {
    vfs::Vnode* published;
    uint32_t slave_opens;
    bool master_open;
    bool locked;
    savanxp_pty_size size;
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
        pair = {node, 0, true, true, {}};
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
        --pair.slave_opens;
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
