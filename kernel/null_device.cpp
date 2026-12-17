#include "kernel/null_device.hpp"

#include <stddef.h>
#include <stdint.h>

#include "kernel/device.hpp"

/*
 * /dev/null, as on every Unix: a shell redirects what it does not want there
 * (`2>/dev/null`), and a program opens it to stand in for a missing input.
 * Nothing is copied from or to the caller, so it has no buffer to validate.
 */

namespace {

bool g_ready = false;
device::Device g_device = {};

int null_read(uint64_t, size_t) {
    return 0;
}

int null_write(uint64_t, size_t count) {
    // The count is the caller's: a short result would make it retry. Clamp to
    // what the return type carries, as a short write the caller must accept.
    return count > 0x7fffffffu ? 0x7fffffff : static_cast<int>(count);
}

bool null_can_read() {
    return true;
}

} // namespace

namespace null_device {

void initialize() {
    g_device.name = "null";
    g_device.read = null_read;
    g_device.write = null_write;
    g_device.can_read = null_can_read;
    g_ready = device::register_node("/dev/null", &g_device, true);
}

bool ready() {
    return g_ready;
}

} // namespace null_device
