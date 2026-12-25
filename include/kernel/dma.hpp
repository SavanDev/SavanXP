#pragma once

// Kernel bus-DMA contract (D4 of docs/roadmaps/open/DRIVERS_ROADMAP.md,
// shaped for SDF in docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md):
// coherent allocations, buffer mapping with scatter-gather segments and
// bounce-buffer fallback, CPU/device synchronization barriers, and optional
// per-device IOMMU domain isolation.
//
// Everything here runs under the kernel lock.

#include <stddef.h>
#include <stdint.h>

#include "kernel/dma_rules.hpp"
#include "kernel/iommu.hpp"
#include "kernel/pci.hpp"

namespace dma {

// A coherent DMA allocation owned by a dma::Context.
// Drivers program the hardware with `device_address` and access memory through
// `cpu_address`; they never need to know whether `device_address` is a
// physical address or an IOMMU device address.
struct Buffer {
    void* cpu_address = nullptr;
    uint64_t device_address = 0;
    uint64_t physical_address = 0;
    uint64_t size = 0;
    uint64_t page_count = 0;
    unsigned access = 0;
    bool iommu_mapped = false;

    bool valid() const { return cpu_address != nullptr && size != 0; }
};

// A mapped external CPU buffer represented as scatter-gather segments obeying
// the requested constraints. The current implementation always allocates and
// copies through an internal bounce buffer on map/unmap (zero-copy direct
// mapping is not yet implemented).
struct Mapping {
    static constexpr size_t kMaxInlineSegments = 8;

    Segment segments[kMaxInlineSegments] = {};
    size_t segment_count = 0;
    void* client_buffer = nullptr;
    uint64_t length = 0;
    unsigned access = 0;
    Buffer bounce = {};
    bool bounced = false;
    bool active = false;

    bool valid() const { return active && segment_count != 0; }
};

// Per-device DMA context. Optionally owns an IOMMU domain when translation is
// active; otherwise allocates constrained physical pages directly.
//
// Safety rule (D4): free buffers and destroy the domain only after the device
// has been proved quiescent. If quiesce failed, call shutdown(false) so the
// domain is blocked and buffers are retained rather than freed under live DMA.
class Context {
public:
    // Binds the context to `device`. When `use_iommu` is true and
    // iommu::translating() is active, creates a per-device IOMMU domain and
    // attaches `device` to it; falls back to direct physical DMA if domain
    // creation or attachment fails.
    bool initialize(const pci::DeviceInfo& device, iommu::FaultHandler fault_handler = nullptr,
        void* fault_context = nullptr, bool use_iommu = true,
        uint64_t iova_base = IovaSpace::kDefaultBase, uint64_t iova_limit = IovaSpace::kDefaultLimit);

    // Allocates coherent DMA memory obeying `constraints`. Zeroed on return.
    bool allocate(uint64_t bytes, const Constraints& constraints, unsigned access, Buffer& out);

    // Unmaps (when isolated) and optionally frees `buffer`'s physical pages.
    // Pass `release_pages == false` when ownership of the physical pages has
    // been transferred to a SectionObject so they are freed after user views
    // and TLB shootdowns finish.
    void free(Buffer& buffer, bool release_pages = true);

    // Maps an existing kernel buffer `[cpu_buffer, cpu_buffer + length)` for
    // DMA. If `access & kDeviceReads`, syncs CPU writes to the device (copying
    // into a bounce buffer when needed).
    bool map_buffer(void* cpu_buffer, uint64_t length, const Constraints& constraints, unsigned access,
        Mapping& out);

    // Unmaps `mapping`. If `mapping.access & kDeviceWrites`, syncs device
    // writes back to `client_buffer` before freeing any bounce buffer.
    void unmap_buffer(Mapping& mapping);

    // Orders CPU and device memory accesses below driver code.
    void sync(const Buffer& buffer, SyncDirection direction) const;
    void sync(Mapping& mapping, SyncDirection direction) const;

    // Test hook (for fault-injection smokes such as iommu-rtl8139-fault):
    // removes `buffer` from the IOMMU domain while keeping its physical pages
    // and IOVA reserved so the next device access faults cleanly.
    bool unmap_for_fault_test(Buffer& buffer);

    // Tears down the context.
    // - `quiescent == true`: destroys the IOMMU domain (moving the device to
    //   the blocked domain) and resets the context. Every Buffer and Mapping
    //   must already be freed.
    // - `quiescent == false`: quiesce failed; blocks the device in the IOMMU
    //   if possible and retains the domain/allocations rather than freeing
    //   memory the device may still write.
    void shutdown(bool quiescent);

    bool active() const { return active_; }
    bool isolated() const { return domain_.valid(); }
    bool retained() const { return retained_; }
    size_t active_allocations() const { return active_allocations_; }
    const pci::DeviceInfo& device() const { return device_; }

private:
    pci::DeviceInfo device_ = {};
    iommu::Domain domain_ = {};
    IovaSpace iova_ = {};
    size_t active_allocations_ = 0;
    bool active_ = false;
    bool retained_ = false;
};

} // namespace dma
