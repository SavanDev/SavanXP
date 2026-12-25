// Kernel bus-DMA implementation (include/kernel/dma.hpp).

#include "kernel/dma.hpp"

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/string.hpp"

namespace dma {

namespace {

unsigned to_iommu_access(unsigned access) {
    unsigned flags = 0;
    if ((access & kDeviceReads) != 0) {
        flags |= iommu::kDeviceReads;
    }
    if ((access & kDeviceWrites) != 0) {
        flags |= iommu::kDeviceWrites;
    }
    return flags;
}

} // namespace

bool Context::initialize(const pci::DeviceInfo& device, iommu::FaultHandler fault_handler,
    void* fault_context, bool use_iommu, uint64_t iova_base, uint64_t iova_limit) {
    if (active_) {
        return false;
    }
    device_ = device;
    domain_ = {};
    iova_.reset();
    active_allocations_ = 0;
    retained_ = false;

    if (use_iommu && iommu::translating()) {
        iommu::Domain created = {};
        if (iommu::create_domain(fault_handler, fault_context, created)) {
            if (iova_.initialize(iova_base, iova_limit) && iommu::attach(created, device_)) {
                domain_ = created;
            } else {
                iommu::destroy_domain(created);
                iova_.reset();
            }
        }
    }

    active_ = true;
    return true;
}

bool Context::allocate(uint64_t bytes, const Constraints& constraints, unsigned access, Buffer& out) {
    out = {};
    if (!active_ || bytes == 0 || !valid_constraints(constraints)) {
        return false;
    }
    if (access == 0 || (access & ~kBidirectional) != 0) {
        return false;
    }
    if (bytes > UINT64_MAX - (kPageSize - 1)) {
        return false;
    }
    const uint64_t page_count = (bytes + kPageSize - 1) / kPageSize;
    const uint64_t rounded_bytes = page_count * kPageSize;

    memory::PageAllocation pages = {};
    if (isolated()) {
        if (!memory::allocate_contiguous_pages(page_count, pages)) {
            return false;
        }
    } else {
        const uint64_t limit = allocation_limit(constraints);
        const uint64_t effective_align = constraints.alignment > kPageSize ? constraints.alignment : kPageSize;
        if (constraints.boundary != 0 && rounded_bytes > constraints.boundary) {
            return false;
        }
        if (effective_align <= kPageSize && constraints.boundary == 0) {
            const bool allocated = limit != 0
                ? memory::allocate_contiguous_pages_below(page_count, limit, pages)
                : memory::allocate_contiguous_pages(page_count, pages);
            if (!allocated) {
                return false;
            }
            if (!range_satisfies(pages.physical_address, bytes, constraints)) {
                (void)memory::free_allocation(pages);
                return false;
            }
        } else {
            // Over-allocate contiguous pages and trim leading/trailing pages to
            // satisfy alignment > 4 KiB and/or non-crossing boundary constraints.
            const uint64_t align_slack = (effective_align / kPageSize) - 1;
            const uint64_t boundary_slack = constraints.boundary != 0 ? page_count : 0;
            if (align_slack > UINT64_MAX - boundary_slack ||
                page_count > UINT64_MAX - (align_slack + boundary_slack)) {
                return false;
            }
            const uint64_t total_pages = page_count + align_slack + boundary_slack;
            memory::PageAllocation raw = {};
            const bool allocated = limit != 0
                ? memory::allocate_contiguous_pages_below(total_pages, limit, raw)
                : memory::allocate_contiguous_pages(total_pages, raw);
            if (!allocated) {
                return false;
            }
            const uint64_t raw_start = raw.physical_address;
            const uint64_t raw_end = raw_start + total_pages * kPageSize;
            uint64_t candidate = (raw_start + effective_align - 1) & ~(effective_align - 1);
            bool found = false;
            while (candidate >= raw_start && candidate <= raw_end - rounded_bytes) {
                if (range_satisfies(candidate, bytes, constraints)) {
                    found = true;
                    break;
                }
                if (constraints.boundary != 0) {
                    const uint64_t next_b = (candidate & ~(constraints.boundary - 1)) + constraints.boundary;
                    const uint64_t aligned_b = (next_b + effective_align - 1) & ~(effective_align - 1);
                    if (aligned_b <= candidate) {
                        break;
                    }
                    candidate = aligned_b;
                } else {
                    if (candidate > UINT64_MAX - effective_align) {
                        break;
                    }
                    candidate += effective_align;
                }
            }
            if (!found) {
                (void)memory::free_allocation(raw);
                return false;
            }
            const uint64_t lead_bytes = candidate - raw_start;
            const uint64_t lead_pages = lead_bytes / kPageSize;
            const uint64_t tail_pages = total_pages - lead_pages - page_count;
            if (lead_pages != 0) {
                (void)memory::free_pages(raw_start, lead_pages);
            }
            if (tail_pages != 0) {
                (void)memory::free_pages(candidate + rounded_bytes, tail_pages);
            }
            pages.physical_address = candidate;
            pages.virtual_address = static_cast<uint8_t*>(raw.virtual_address) + lead_bytes;
            pages.page_count = page_count;
        }
    }

    memset(pages.virtual_address, 0, static_cast<size_t>(rounded_bytes));

    uint64_t device_address = pages.physical_address;
    bool mapped = false;
    if (isolated()) {
        uint64_t iova = 0;
        if (!iova_.allocate(rounded_bytes, constraints, iova)) {
            (void)memory::free_allocation(pages);
            return false;
        }
        const unsigned iommu_flags = to_iommu_access(access);
        if (!iommu::map(domain_, iova, pages.physical_address, rounded_bytes, iommu_flags)) {
            (void)iova_.free(iova, rounded_bytes);
            (void)memory::free_allocation(pages);
            return false;
        }
        device_address = iova;
        mapped = true;
    }

    out.cpu_address = pages.virtual_address;
    out.device_address = device_address;
    out.physical_address = pages.physical_address;
    out.size = bytes;
    out.page_count = page_count;
    out.access = access;
    out.iommu_mapped = mapped;
    ++active_allocations_;
    return true;
}

void Context::free(Buffer& buffer, bool release_pages) {
    if (!buffer.valid()) {
        buffer = {};
        return;
    }
    const uint64_t rounded_bytes = buffer.page_count * kPageSize;
    if (buffer.iommu_mapped && domain_.valid()) {
        (void)iommu::unmap(domain_, buffer.device_address, rounded_bytes);
    }
    if (iova_.initialized() && buffer.device_address >= iova_.base() && buffer.device_address < iova_.limit()) {
        (void)iova_.free(buffer.device_address, rounded_bytes);
    }
    if (release_pages && buffer.physical_address != 0 && buffer.page_count != 0) {
        (void)memory::free_pages(buffer.physical_address, buffer.page_count);
    }
    if (active_allocations_ != 0) {
        --active_allocations_;
    }
    buffer = {};
}

bool Context::map_buffer(void* cpu_buffer, uint64_t length, const Constraints& constraints, unsigned access,
    Mapping& out) {
    out = {};
    if (!active_ || cpu_buffer == nullptr || length == 0 || !valid_constraints(constraints)) {
        return false;
    }

    // Allocate a constrained bounce buffer (automatically mapped into the
    // IOMMU domain when isolated) so stack, heap, BSS and high-RAM buffers
    // all satisfy hardware address, alignment and boundary constraints.
    Constraints bounce_constraints = constraints;
    bounce_constraints.max_segments = 1;
    // Allow build_segments to split the bounce buffer across boundary/max_segment_bytes
    // if the caller asked for multi-segment scatter-gather.
    if (constraints.max_segments > 1) {
        bounce_constraints.boundary = 0;
        bounce_constraints.max_segment_bytes = 0;
    }
    Buffer bounce = {};
    if (!allocate(length, bounce_constraints, access, bounce)) {
        return false;
    }
    const size_t count = build_segments(bounce.device_address, length, constraints,
        out.segments, Mapping::kMaxInlineSegments);
    if (count == 0) {
        free(bounce);
        return false;
    }

    out.segment_count = count;
    out.client_buffer = cpu_buffer;
    out.length = length;
    out.access = access;
    out.bounce = bounce;
    out.bounced = true;
    out.active = true;
    if ((access & kDeviceReads) != 0) {
        sync(out, SyncDirection::to_device);
    }
    return true;
}

void Context::unmap_buffer(Mapping& mapping) {
    if (!mapping.active) {
        mapping = {};
        return;
    }
    if ((mapping.access & kDeviceWrites) != 0) {
        sync(mapping, SyncDirection::from_device);
    }
    if (mapping.bounced) {
        free(mapping.bounce);
    }
    mapping = {};
}

void Context::sync(const Buffer& buffer, SyncDirection direction) const {
    if (!buffer.valid()) {
        return;
    }
    // x86_64 DMA is cache-coherent; order CPU stores/loads with MMIO doorbells
    // and descriptor reads below driver code.
    if (direction == SyncDirection::to_device) {
        arch::store_barrier();
    } else {
        arch::memory_barrier();
    }
}

void Context::sync(Mapping& mapping, SyncDirection direction) const {
    if (!mapping.active) {
        return;
    }
    if (direction == SyncDirection::to_device) {
        if (mapping.bounced && mapping.client_buffer != nullptr && mapping.bounce.cpu_address != nullptr) {
            memcpy(mapping.bounce.cpu_address, mapping.client_buffer, static_cast<size_t>(mapping.length));
        }
        arch::store_barrier();
    } else {
        arch::memory_barrier();
        if (mapping.bounced && mapping.client_buffer != nullptr && mapping.bounce.cpu_address != nullptr) {
            memcpy(mapping.client_buffer, mapping.bounce.cpu_address, static_cast<size_t>(mapping.length));
        }
    }
}

bool Context::unmap_for_fault_test(Buffer& buffer) {
    if (!active_ || !buffer.valid() || !buffer.iommu_mapped || !domain_.valid()) {
        return false;
    }
    const uint64_t rounded_bytes = buffer.page_count * kPageSize;
    if (!iommu::unmap(domain_, buffer.device_address, rounded_bytes)) {
        return false;
    }
    buffer.iommu_mapped = false;
    return true;
}

void Context::shutdown(bool quiescent) {
    if (!active_) {
        return;
    }
    if (!quiescent) {
        // Quiesce failed: block the device in the IOMMU if possible, but keep
        // allocations and domain state rather than freeing memory under live DMA.
        if (domain_.valid()) {
            iommu::block(device_);
        }
        retained_ = true;
        console::printf("dma: retaining %u active allocation(s) for %x:%x.%u (not quiescent)\n",
            static_cast<unsigned>(active_allocations_), static_cast<unsigned>(device_.bus),
            static_cast<unsigned>(device_.slot), static_cast<unsigned>(device_.function));
        return;
    }
    if (domain_.valid()) {
        iommu::destroy_domain(domain_);
    }
    iova_.reset();
    active_allocations_ = 0;
    active_ = false;
    retained_ = false;
}

} // namespace dma
