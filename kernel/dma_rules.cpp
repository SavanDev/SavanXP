// Pure bus-DMA rules and IOVA range allocator (include/kernel/dma_rules.hpp).

#include "kernel/dma_rules.hpp"

namespace dma {

namespace {

uint64_t align_up(uint64_t value, uint64_t alignment, bool& overflow) {
    const uint64_t mask = alignment - 1;
    if (value > UINT64_MAX - mask) {
        overflow = true;
        return 0;
    }
    overflow = false;
    return (value + mask) & ~mask;
}

bool round_up_pages(uint64_t bytes, uint64_t& rounded) {
    if (bytes == 0) {
        return false;
    }
    bool overflow = false;
    rounded = align_up(bytes, kPageSize, overflow);
    return !overflow && rounded != 0;
}

} // namespace

bool valid_constraints(const Constraints& constraints) {
    if (constraints.address_mask == 0) {
        return false;
    }
    if (!is_power_of_two(constraints.alignment)) {
        return false;
    }
    if (constraints.boundary != 0) {
        if (!is_power_of_two(constraints.boundary) || constraints.boundary < constraints.alignment) {
            return false;
        }
    }
    if (constraints.max_segments == 0) {
        return false;
    }
    return true;
}

bool range_satisfies(uint64_t address, uint64_t length, const Constraints& constraints) {
    if (!valid_constraints(constraints) || length == 0) {
        return false;
    }
    if ((address & (constraints.alignment - 1)) != 0) {
        return false;
    }
    if (address > UINT64_MAX - (length - 1)) {
        return false;
    }
    const uint64_t last = address + (length - 1);
    if (last > constraints.address_mask) {
        return false;
    }
    if (constraints.max_segment_bytes != 0 && length > constraints.max_segment_bytes) {
        return false;
    }
    if (constraints.boundary != 0) {
        const uint64_t boundary_mask = ~(constraints.boundary - 1);
        if ((address & boundary_mask) != (last & boundary_mask)) {
            return false;
        }
    }
    return true;
}

uint64_t allocation_limit(const Constraints& constraints) {
    if (constraints.address_mask == UINT64_MAX) {
        return 0;
    }
    return constraints.address_mask + 1;
}

size_t build_segments(uint64_t base_address, uint64_t length, const Constraints& constraints,
    Segment* out, size_t capacity) {
    if (!valid_constraints(constraints) || length == 0 || out == nullptr || capacity == 0) {
        return 0;
    }
    if ((base_address & (constraints.alignment - 1)) != 0) {
        return 0;
    }
    if (base_address > UINT64_MAX - (length - 1)) {
        return 0;
    }
    if (base_address + (length - 1) > constraints.address_mask) {
        return 0;
    }

    const size_t limit = capacity < constraints.max_segments ? capacity : static_cast<size_t>(constraints.max_segments);
    uint64_t current = base_address;
    uint64_t remaining = length;
    size_t count = 0;

    while (remaining != 0) {
        if (count >= limit) {
            return 0;
        }
        if ((current & (constraints.alignment - 1)) != 0) {
            return 0;
        }
        uint64_t chunk = remaining;
        if (constraints.max_segment_bytes != 0 && chunk > constraints.max_segment_bytes) {
            chunk = constraints.max_segment_bytes;
        }
        if (constraints.boundary != 0) {
            const uint64_t offset_in_boundary = current & (constraints.boundary - 1);
            const uint64_t until_boundary = constraints.boundary - offset_in_boundary;
            if (chunk > until_boundary) {
                chunk = until_boundary;
            }
        }
        if (chunk == 0) {
            return 0;
        }
        out[count++] = {current, chunk};
        current += chunk;
        remaining -= chunk;
    }
    return count;
}

bool IovaSpace::initialize(uint64_t base, uint64_t limit) {
    reset();
    if (base == 0 || base >= limit || (base & (kPageSize - 1)) != 0 || (limit & (kPageSize - 1)) != 0) {
        return false;
    }
    initialized_ = true;
    base_ = base;
    limit_ = limit;
    spans_[0] = {base, limit - base};
    span_count_ = 1;
    return true;
}

void IovaSpace::reset() {
    initialized_ = false;
    base_ = 0;
    limit_ = 0;
    span_count_ = 0;
    for (Span& span : spans_) {
        span = {};
    }
}

bool IovaSpace::allocate(uint64_t bytes, const Constraints& constraints, uint64_t& out_address) {
    uint64_t size = 0;
    if (!initialized_ || !valid_constraints(constraints) || !round_up_pages(bytes, size)) {
        return false;
    }
    const uint64_t effective_align = constraints.alignment > kPageSize ? constraints.alignment : kPageSize;
    if (constraints.boundary != 0 && size > constraints.boundary) {
        return false;
    }

    for (size_t index = 0; index < span_count_; ++index) {
        const uint64_t span_start = spans_[index].start;
        const uint64_t span_end = span_start + spans_[index].length;

        bool overflow = false;
        uint64_t candidate = align_up(span_start, effective_align, overflow);
        if (overflow || candidate >= span_end) {
            continue;
        }

        // Advance past a boundary crossing if the candidate would straddle one.
        if (constraints.boundary != 0) {
            const uint64_t boundary_mask = ~(constraints.boundary - 1);
            if (candidate <= UINT64_MAX - (size - 1)) {
                const uint64_t last = candidate + (size - 1);
                if ((candidate & boundary_mask) != (last & boundary_mask)) {
                    candidate = align_up(candidate + 1, constraints.boundary, overflow);
                    if (overflow) {
                        continue;
                    }
                    candidate = align_up(candidate, effective_align, overflow);
                    if (overflow || candidate >= span_end) {
                        continue;
                    }
                }
            }
        }

        if (candidate > span_end || span_end - candidate < size) {
            continue;
        }
        if (candidate + (size - 1) > constraints.address_mask) {
            continue;
        }

        const uint64_t prefix = candidate - span_start;
        const uint64_t suffix = span_end - (candidate + size);

        if (prefix == 0 && suffix == 0) {
            // Remove the span completely.
            for (size_t shift = index + 1; shift < span_count_; ++shift) {
                spans_[shift - 1] = spans_[shift];
            }
            spans_[--span_count_] = {};
        } else if (prefix == 0) {
            spans_[index] = {candidate + size, suffix};
        } else if (suffix == 0) {
            spans_[index] = {span_start, prefix};
        } else {
            if (span_count_ >= kMaxSpans) {
                return false;
            }
            for (size_t shift = span_count_; shift > index + 1; --shift) {
                spans_[shift] = spans_[shift - 1];
            }
            spans_[index] = {span_start, prefix};
            spans_[index + 1] = {candidate + size, suffix};
            ++span_count_;
        }

        out_address = candidate;
        return true;
    }

    return false;
}

bool IovaSpace::free(uint64_t address, uint64_t bytes) {
    uint64_t size = 0;
    if (!initialized_ || !round_up_pages(bytes, size)) {
        return false;
    }
    if ((address & (kPageSize - 1)) != 0 || address < base_ || address > limit_ || limit_ - address < size) {
        return false;
    }
    const uint64_t end = address + size;

    // Find insertion point in sorted free spans and reject overlaps.
    size_t insert = 0;
    while (insert < span_count_ && spans_[insert].start < address) {
        const uint64_t prev_end = spans_[insert].start + spans_[insert].length;
        if (prev_end > address) {
            return false;
        }
        ++insert;
    }
    if (insert < span_count_ && end > spans_[insert].start) {
        return false;
    }

    const bool merge_prev = insert > 0 && (spans_[insert - 1].start + spans_[insert - 1].length == address);
    const bool merge_next = insert < span_count_ && (end == spans_[insert].start);

    if (merge_prev && merge_next) {
        spans_[insert - 1].length += size + spans_[insert].length;
        for (size_t shift = insert + 1; shift < span_count_; ++shift) {
            spans_[shift - 1] = spans_[shift];
        }
        spans_[--span_count_] = {};
        return true;
    }
    if (merge_prev) {
        spans_[insert - 1].length += size;
        return true;
    }
    if (merge_next) {
        spans_[insert].start = address;
        spans_[insert].length += size;
        return true;
    }

    if (span_count_ >= kMaxSpans) {
        return false;
    }
    for (size_t shift = span_count_; shift > insert; --shift) {
        spans_[shift] = spans_[shift - 1];
    }
    spans_[insert] = {address, size};
    ++span_count_;
    return true;
}

uint64_t IovaSpace::free_bytes() const {
    uint64_t total = 0;
    for (size_t index = 0; index < span_count_; ++index) {
        total += spans_[index].length;
    }
    return total;
}

uint64_t IovaSpace::allocated_bytes() const {
    if (!initialized_) {
        return 0;
    }
    return (limit_ - base_) - free_bytes();
}

} // namespace dma
