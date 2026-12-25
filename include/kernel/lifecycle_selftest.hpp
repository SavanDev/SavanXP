#pragma once

// The start and stop self-test every driver written to
// docs/kernel/DRIVER_LIFECYCLE.md shares: a failure injected at each stage of
// its start, then starts and stops, each checked for pages, claims, state
// and interrupt handlers left behind.

#include <stddef.h>
#include <stdint.h>

namespace pci {
struct DeviceInfo;
}

namespace lifecycle {

// What a driver hands the self-test: its own start and stop, unchanged.
// Every call but find names the device, so a driver with several instances
// (virtio-input's tablet and keyboard) is tested one instance at a time.
struct Subject {
    // The name the boot option, the failure injection and the inventory use.
    const char* driver;
    // How many stages its start has, for failure injection.
    unsigned stages;
    // The nth device (from 0) it could take, without taking it; false past
    // the last. Every one found is tested.
    bool (*find)(size_t nth, pci::DeviceInfo& device);
    bool (*start)(const pci::DeviceInfo& device);
    // Beyond start, as far as a class core would take it (the link up, a
    // stream playing); nullptr when start is as far as it goes.
    bool (*bring_up)(const pci::DeviceInfo& device);
    bool (*stop)(const pci::DeviceInfo& device);
    // True when nothing of the driver's state for this device is left: its
    // record of what it acquired empty, no domain, not started.
    bool (*idle)(const pci::DeviceInfo& device);
    // The vector its interrupt is on while started, 0 when it polls;
    // nullptr when the driver never takes one.
    uint8_t (*vector)(const pci::DeviceInfo& device);
    // A device of this driver listed FAILED, everything it took kept: its
    // strongest reset, then the quiesce read back; quiet, everything given
    // back and a new start (true once started again). Still not quiet, it
    // keeps everything and stays FAILED (false). nullptr while the driver
    // has none (docs/kernel/DRIVER_LIFECYCLE.md#recover).
    bool (*recover)(const pci::DeviceInfo& device) = nullptr;
    // Surprise removal (D5): stop new work without flushing absent hardware.
    bool (*remove)(const pci::DeviceInfo& device) = nullptr;
};

// What came of a stop asked for from outside the driver.
enum class StopResult {
    stopped,
    // Refused: the device has holders (docs/kernel/DRIVER_LIFECYCLE.md#references).
    // The driver was not called; the device works as before.
    busy,
    // The driver's stop failed: the device did not quiesce, kept what it
    // took and is listed FAILED.
    failed,
};

// A stop as anything but the driver itself asks for it: refused, before the
// driver is called, while the inventory counts any holder of the device.
StopResult request_stop(const Subject& subject, const pci::DeviceInfo& device);

// Like request_stop(), but when only drainable holders (Holder::request and
// Holder::callback) remain, waits up to `timeout_ns` for them to drop without
// holding the kernel lock through the wait (calling `poll` if provided and
// yielding via smp::wait_for_interrupt() when locked). Refuses immediately
// if a handle or session still holds the device, or if drainable holders do
// not clear within `timeout_ns`.
StopResult request_stop_wait(const Subject& subject, const pci::DeviceInfo& device, uint64_t timeout_ns,
    void (*poll)(void*) = nullptr, void* poll_context = nullptr);

// What came of a recovery asked for from outside the driver.
enum class RecoverResult {
    // Started again.
    recovered,
    // Refused, the driver not called: the device has holders.
    busy,
    // Refused: the device is not FAILED with this driver holding it.
    not_failed,
    // Refused: the driver has no recover yet.
    unsupported,
    // The driver tried: still not quiet (kept everything, FAILED), or quiet
    // and given back but the new start failed.
    failed,
};

// A recovery as anything but the driver itself asks for it, through the
// same gate as request_stop(): refused while the device has holders, and
// only for a device its driver holds in the FAILED state.
RecoverResult request_recover(const Subject& subject, const pci::DeviceInfo& device);

// Surprise removal (D5): marks the device REMOVED in inventory and invokes
// subject.remove if provided (never attempts to flush absent hardware).
bool request_remove(const Subject& subject, const pci::DeviceInfo& device);

// D6 management actions: looks up a driver's lifecycle subject by name and
// executes validated rescan/disable/enable/restart/eject operations.
const Subject* find_subject(const char* driver);
int control_device(uint32_t instance_id, uint32_t op);

// Boot option `lifecycle-selftest=<driver>[,<driver>...]`, run right after
// the inventory, before any class core takes a device. Each named driver
// must have at least one device to test, and every one must pass; the log
// says `lifecycle: selftest passed`, or `lifecycle: selftest failed: ...`
// with the driver and the step. Every device is left free for its class
// core to take as usual.
void run_boot_selftest(const char* names, size_t length);

// The same boot option's second half, once every driver has started and
// every class core has taken its devices: each started device of the named
// drivers must have a holder, and a stop asked for must be refused with the
// device left as it was. Logs `lifecycle: held selftest passed` or
// `lifecycle: selftest failed: <driver>: ...`. Nothing when the option was
// not given.
void run_held_selftest();

} // namespace lifecycle
