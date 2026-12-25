#pragma once

// Kernel glue for io::Queue (D4 of docs/roadmaps/open/DRIVERS_ROADMAP.md):
// - Binds an io::Queue to a PCI device's lifecycle::References in the
//   hardware inventory.
// - Waits for an in-flight request by sleeping on the ring-0 syscall stack via
//   smp::wait_for_interrupt(), releasing the kernel lock between interrupts
//   and re-acquiring it on each tick/IRQ to run `poll`.
// - Boot selftest `dma-io-selftest` exercising bus-DMA, request races and
//   draining stop in QEMU.

#include <stdint.h>

#include "kernel/io_request.hpp"
#include "kernel/pci.hpp"

namespace io {

// Hooks that take/drop lifecycle::Holder::request and Holder::callback on
// `device` in the hardware inventory. `device` must outlive the Queue.
DeviceHooks pci_device_hooks(const pci::DeviceInfo& device);

// Waits for `request` to reach State::completed without holding the kernel
// lock through the wait: calls `poll(poll_context)` if provided, expires
// timeouts on `queue`, and yields via smp::wait_for_interrupt() when running
// under the kernel lock (or arch::cpu_relax() during early boot).
// If `timeout_ns != 0` elapses before completion, completes `request` with
// Status::timed_out. Returns `request.status`.
Status wait_for_request(Queue& queue, Request& request, uint64_t timeout_ns,
    void (*poll)(void*) = nullptr, void* poll_context = nullptr);

// Boot option `dma-io-selftest`: exercises dma::Context (constraints, bounce
// mapping, IOMMU isolation when translating, retained buffers on failed
// quiesce), io::Queue (Holder::request/callback, late completion, cancel,
// timeout, removal) and lifecycle::request_stop_wait. Logs
// `dma-io: selftest passed` or `dma-io: selftest failed: ...`.
void run_boot_selftest();

} // namespace io
