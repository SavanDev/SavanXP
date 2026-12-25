#pragma once

// Pure rules for the kernel bus-DMA contract (D4 of
// docs/roadmaps/open/DRIVERS_ROADMAP.md, aligned with SDF's DMA surface in
// docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md): address constraints,
// scatter-gather segmentation, and per-domain device-address (IOVA) allocation.
// No kernel state or hardware access, so host tests compile it unchanged.

#include <stddef.h>
#include <stdint.h>

namespace dma {

constexpr uint64_t kPageSize = 4096;

// Direction of device access to a DMA buffer or mapping.
constexpr unsigned kDeviceReads = 1u << 0;
constexpr unsigned kDeviceWrites = 1u << 1;
constexpr unsigned kBidirectional = kDeviceReads | kDeviceWrites;

// Direction of a CPU/device synchronization barrier.
enum class SyncDirection : uint8_t {
    // CPU finished writing; make writes visible before the device reads.
    to_device = 0,
    // Device finished writing; make writes visible before the CPU reads.
    from_device = 1,
};

// Hardware addressing constraints for a DMA buffer or mapping.
struct Constraints {
    // Highest device address the hardware can reach (inclusive).
    // Example: UINT32_MAX for 32-bit DMA, UINT64_MAX for 64-bit DMA.
    uint64_t address_mask = UINT64_MAX;
    // Required starting alignment in bytes (power of two, >= 1).
    uint64_t alignment = 1;
    // Power-of-two boundary a single segment must not cross (0 = none).
    uint64_t boundary = 0;
    // Maximum bytes per scatter-gather segment (0 = unlimited).
    uint64_t max_segment_bytes = 0;
    // Maximum number of segments in a scatter-gather list (>= 1).
    uint32_t max_segments = 1;

    static constexpr Constraints dma32(uint64_t align = kPageSize, uint64_t bound = 0, uint32_t max_segs = 1) {
        return {0xffffffffull, align, bound, 0, max_segs};
    }

    static constexpr Constraints dma64(uint64_t align = kPageSize, uint64_t bound = 0, uint32_t max_segs = 1) {
        return {UINT64_MAX, align, bound, 0, max_segs};
    }
};

// One contiguous device-address segment in a scatter-gather list.
struct Segment {
    uint64_t device_address = 0;
    uint64_t length = 0;
};

// True when `value` is a non-zero power of two.
constexpr bool is_power_of_two(uint64_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

// True when `constraints` is self-consistent and usable.
bool valid_constraints(const Constraints& constraints);

// True when `[address, address + length)` satisfies address_mask, alignment,
// boundary and max_segment_bytes as a single contiguous segment.
bool range_satisfies(uint64_t address, uint64_t length, const Constraints& constraints);

// Exclusive upper bound for physical page allocation when no IOMMU translates
// device addresses. Returns 0 when `address_mask == UINT64_MAX` (unconstrained).
uint64_t allocation_limit(const Constraints& constraints);

// Splits the contiguous device-address range `[base_address, base_address + length)`
// into scatter-gather segments obeying `constraints`. Returns the number of
// segments written to `out` (up to `capacity`), or 0 when the range cannot be
// represented within `constraints` or `capacity`.
size_t build_segments(uint64_t base_address, uint64_t length, const Constraints& constraints,
    Segment* out, size_t capacity);

// Fixed-capacity allocator for page-aligned device addresses (IOVAs) inside
// one IOMMU domain. Keeps free spans sorted and coalesced so repeated
// allocate/free cycles do not fragment or leak addresses.
class IovaSpace {
public:
    static constexpr size_t kMaxSpans = 64;
    // Default 32-bit-friendly IOVA window [2 GiB, 4 GiB): outside low RAM on
    // QEMU boards, so a device left in an identity domain faults rather than
    // corrupting memory.
    static constexpr uint64_t kDefaultBase = 0x80000000ull;
    static constexpr uint64_t kDefaultLimit = 0x100000000ull;

    // Resets the allocator to a single free span `[base, limit)`. Both must be
    // page-aligned with `base < limit` and `base != 0` (address 0 is reserved).
    bool initialize(uint64_t base = kDefaultBase, uint64_t limit = kDefaultLimit);
    void reset();

    // Allocates `bytes` (rounded up to whole pages) obeying `constraints`.
    // Returns false and leaves `out_address` unchanged when no span fits.
    bool allocate(uint64_t bytes, const Constraints& constraints, uint64_t& out_address);

    // Returns `[address, address + round_up(bytes))` to the free pool and
    // coalesces with adjacent spans. False on invalid/overlapping range.
    bool free(uint64_t address, uint64_t bytes);

    bool initialized() const { return initialized_; }
    uint64_t base() const { return base_; }
    uint64_t limit() const { return limit_; }
    size_t free_span_count() const { return span_count_; }
    uint64_t free_bytes() const;
    uint64_t allocated_bytes() const;

private:
    struct Span {
        uint64_t start = 0;
        uint64_t length = 0;
    };

    bool initialized_ = false;
    uint64_t base_ = 0;
    uint64_t limit_ = 0;
    Span spans_[kMaxSpans] = {};
    size_t span_count_ = 0;
};

} // namespace dma
