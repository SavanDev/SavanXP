#pragma once

#include <stddef.h>
#include <stdint.h>

#include "kernel/credentials.hpp"

namespace device {

struct Device {
    const char* name;
    int (*read)(uint64_t user_buffer, size_t count);
    int (*write)(uint64_t user_buffer, size_t count);
    int (*ioctl)(uint64_t request, uint64_t argument, uint32_t granted_access);
    void (*close)();
    bool (*can_read)();
    void (*close_access)(uint32_t access) = nullptr;
    // Optional variants that see the descriptor's word of state
    // (object::IoObject::device_state, zero at open); when set they are used
    // instead of `ioctl` and `can_read`. For a device whose readiness depends
    // on what this descriptor has already seen (the clipboard's changes).
    int (*ioctl_state)(uint64_t& state, uint64_t request, uint64_t argument, uint32_t granted_access) = nullptr;
    bool (*can_read_state)(uint64_t state) = nullptr;
    // Some request reaches a disk (/dev/power syncs the volumes): its calls
    // wait while a read owns storage (process::handle_avoids_storage).
    bool reaches_storage = false;
    // Optional lifecycle for stateful opens. The close hook is called once
    // per successful open, including a failed handle installation, not per dup.
    int (*open_state)(Device& device, const cred::Credentials& who, uint64_t& state) = nullptr;
    void (*close_state)(uint64_t state) = nullptr;
    // Optional hardware inventory instance id of the backing PCI controller
    // so open handles take lifecycle::Holder::handle references (D5).
    uint32_t (*backing_pci_id)() = nullptr;
};

void initialize();
bool ready();
// `permissions` (07777 bits) go on the node, owned by the system. 0, the
// default, is 0666 for a writable node and 0444 for a read-only one: open to
// every process, as devices were before ownership existed. A device only the
// system may touch (the keyboard: USERS_AND_PERMISSIONS.md, "Devices") passes
// 0600.
bool register_node(const char* path, Device* device, bool writable, uint16_t permissions = 0);
int read(Device* device, uint64_t user_buffer, size_t count);
int write(Device* device, uint64_t user_buffer, size_t count);
int ioctl(Device* device, uint64_t& state, uint64_t request, uint64_t argument, uint32_t granted_access);
void close(Device* device, uint32_t access);
bool can_read(Device* device, uint64_t state);
void service_background();

} // namespace device
