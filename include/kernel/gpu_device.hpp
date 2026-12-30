#pragma once

#include <stdint.h>

namespace device {
struct Device;
}

namespace gpu_device {

// Registers /dev/gpu0 with a backend-agnostic ioctl dispatcher: handles user
// marshalling and graphics session ownership, delegating hardware operations
// to the active backend via namespace display. Called on every boot whether or
// not virtio-gpu is present so the compositor can open /dev/gpu0 on any
// backend (virtio-gpu or plain framebuffer).
bool initialize();

// Returns true when `dev` is the registered /dev/gpu0 device node.
bool is_gpu_device(const device::Device* dev);

// Returns true for /dev/gpu0 ioctl requests that can run without the big
// kernel lock under display::'s Rank::gpu spinlock (SMP_ROADMAP.md, 5.7a).
bool ioctl_unlocked_eligible(uint64_t request);

} // namespace gpu_device
