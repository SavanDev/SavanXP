// Host tests for the pure bus-DMA rules and IOVA allocator
// (include/kernel/dma_rules.hpp, D4 of docs/roadmaps/open/DRIVERS_ROADMAP.md).

#include <cstdio>
#include <cstdlib>

#include "kernel/dma_rules.hpp"

namespace {

int g_checks = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "dma-test: FAIL %s\n", what);
        std::exit(1);
    }
}

void test_constraints() {
    check(dma::valid_constraints(dma::Constraints::dma32()), "dma32 default is valid");
    check(dma::valid_constraints(dma::Constraints::dma64()), "dma64 default is valid");

    dma::Constraints bad = dma::Constraints::dma32();
    bad.address_mask = 0;
    check(!dma::valid_constraints(bad), "zero address mask refused");

    bad = dma::Constraints::dma32();
    bad.alignment = 0;
    check(!dma::valid_constraints(bad), "zero alignment refused");

    bad.alignment = 300;
    check(!dma::valid_constraints(bad), "non-power-of-two alignment refused");

    bad = dma::Constraints::dma32(4096, 2048);
    check(!dma::valid_constraints(bad), "boundary smaller than alignment refused");

    bad = dma::Constraints::dma32(4096, 6000);
    check(!dma::valid_constraints(bad), "non-power-of-two boundary refused");

    bad = dma::Constraints::dma32();
    bad.max_segments = 0;
    check(!dma::valid_constraints(bad), "zero max_segments refused");

    check(dma::allocation_limit(dma::Constraints::dma32()) == 0x100000000ull, "dma32 allocation limit is 4 GiB");
    check(dma::allocation_limit(dma::Constraints::dma64()) == 0, "dma64 allocation limit is unconstrained (0)");
}

void test_range_satisfies() {
    const dma::Constraints c32 = dma::Constraints::dma32(4096, 65536);
    check(dma::range_satisfies(0x10000, 4096, c32), "aligned range within boundary passes");
    check(dma::range_satisfies(0x1f000, 4096, c32), "range ending right at boundary passes");
    check(!dma::range_satisfies(0x1f000, 8192, c32), "range crossing 64 KiB boundary refused");
    check(!dma::range_satisfies(0x10004, 4096, c32), "unaligned range refused");
    check(!dma::range_satisfies(0xfffff000ull, 8192, c32), "range crossing 4 GiB mask refused");
    check(dma::range_satisfies(0xfffff000ull, 4096, c32), "last page under 4 GiB passes");
    check(!dma::range_satisfies(0x10000, 0, c32), "zero-length range refused");
    check(!dma::range_satisfies(UINT64_MAX - 16, 64, dma::Constraints::dma64(1)), "uint64 wrap refused");

    dma::Constraints capped = dma::Constraints::dma64(1);
    capped.max_segment_bytes = 4096;
    check(dma::range_satisfies(0x1000, 4096, capped), "exact max_segment_bytes passes");
    check(!dma::range_satisfies(0x1000, 4097, capped), "exceeding max_segment_bytes refused");
}

void test_build_segments() {
    dma::Constraints c = dma::Constraints::dma32(1, 65536, 4);
    c.max_segment_bytes = 32768;

    dma::Segment segs[4] = {};
    // 0x1c000 .. 0x2c000 (64 KiB): crosses 64 KiB boundary at 0x20000 (16 KiB),
    // then 32 KiB (0x20000..0x28000), then 16 KiB (0x28000..0x2c000) = 3 segments.
    const size_t n = dma::build_segments(0x1c000, 65536, c, segs, 4);
    check(n == 3, "splits at boundary and max_segment_bytes");
    check(segs[0].device_address == 0x1c000 && segs[0].length == 16384, "segment 0 ends at 64 KiB boundary");
    check(segs[1].device_address == 0x20000 && segs[1].length == 32768, "segment 1 capped at max_segment_bytes");
    check(segs[2].device_address == 0x28000 && segs[2].length == 16384, "segment 2 holds tail");

    // Too few segments allowed: fails cleanly.
    c.max_segments = 2;
    check(dma::build_segments(0x1c000, 65536, c, segs, 4) == 0, "refused when max_segments too small");

    // Output capacity too small: fails cleanly.
    c.max_segments = 4;
    check(dma::build_segments(0x1c000, 65536, c, segs, 2) == 0, "refused when output capacity too small");

    // Exceeds address_mask: fails cleanly.
    check(dma::build_segments(0xffffc000ull, 32768, c, segs, 4) == 0, "refused past address_mask");

    // Non-multiple max_segment_bytes would misalign segment 1: refused.
    dma::Constraints aligned = dma::Constraints::dma32(4096, 0, 4);
    aligned.max_segment_bytes = 6144;
    check(dma::build_segments(0x10000, 12288, aligned, segs, 4) == 0,
        "refused when segment 1 violates alignment");
}

void test_iova_space() {
    dma::IovaSpace space;
    check(!space.initialize(0, 0x10000), "base 0 refused");
    check(!space.initialize(0x1000, 0x1000), "empty range refused");
    check(!space.initialize(0x1001, 0x10000), "unaligned base refused");
    check(space.initialize(0x80000000ull, 0x80100000ull), "1 MiB IOVA space initialized");
    check(space.free_bytes() == 0x100000ull && space.allocated_bytes() == 0, "full space free initially");

    const dma::Constraints c32 = dma::Constraints::dma32();
    uint64_t a = 0, b = 0, c = 0;
    check(space.allocate(12000, c32, a), "allocate 12 KiB (rounds to 3 pages)");
    check(a == 0x80000000ull, "first allocation at base");
    check(space.allocate(4096, c32, b), "allocate 4 KiB");
    check(b == 0x80003000ull, "second allocation immediately follows");
    check(space.allocate(4096, c32, c), "allocate third 4 KiB");
    check(c == 0x80004000ull, "third allocation follows second");
    check(space.allocated_bytes() == 5 * dma::kPageSize, "5 pages accounted");

    // Free middle, then first, then third: must coalesce back to 1 span.
    check(space.free(b, 4096), "free middle");
    check(space.free_span_count() == 2, "hole creates a second span");
    check(!space.free(b, 4096), "double free refused");
    check(space.free(a, 12000), "free first coalesces with middle");
    check(space.free_span_count() == 2, "first+middle merged");
    check(space.free(c, 4096), "free third coalesces everything");
    check(space.free_span_count() == 1 && space.allocated_bytes() == 0, "all spans coalesced back to 1");

    // Alignment and boundary constraints.
    const dma::Constraints aligned64k = dma::Constraints::dma32(65536, 65536);
    uint64_t d = 0, e = 0;
    check(space.allocate(4096, c32, d) && d == 0x80000000ull, "take first page");
    check(space.allocate(8192, aligned64k, e), "allocate 64 KiB-aligned range");
    check((e & 65535ull) == 0 && e == 0x80010000ull, "skipped to next 64 KiB boundary");
    check(space.free(d, 4096) && space.free(e, 8192), "free both");
    check(space.free_span_count() == 1 && space.allocated_bytes() == 0, "coalesced cleanly");

    // Address mask below space base must fail.
    dma::Constraints low_mask = dma::Constraints::dma32();
    low_mask.address_mask = 0x7fffffffu;
    uint64_t nope = 0x1234;
    check(!space.allocate(4096, low_mask, nope) && nope == 0x1234, "address mask below IOVA base refused");
}

} // namespace

int main() {
    test_constraints();
    test_range_satisfies();
    test_build_segments();
    test_iova_space();
    std::printf("dma-test: %d checks passed\n", g_checks);
    return 0;
}
