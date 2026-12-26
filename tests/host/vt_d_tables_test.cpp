/*
 * vt_d_tables_test.cpp -- VT-d second-level page tables (3-level 39-bit and
 * 4-level 48-bit), root/context/IRTE entries, remappable interrupt encodings,
 * queued invalidation descriptors, and fault record decoding.
 *
 * Host test for phase M5 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md.
 */

#include <stdint.h>
#include <cstdio>
#include <cstring>

#include "kernel/vt_d_tables.hpp"

namespace {

int g_failures = 0;

void fail(const char* expression, int line) {
    std::fprintf(stderr, "vt_d_tables_test:%d: FAILED: %s\n", line, expression);
    ++g_failures;
}

#define CHECK(expr) do { if (!(expr)) fail(#expr, __LINE__); } while (0)

constexpr size_t kMaxTables = 256;
constexpr uint64_t kFakeBase = 0x100000;
constexpr uint64_t kMiB = 1ull << 20;
constexpr uint64_t kGiB = 1ull << 30;

struct FakeMemory {
    alignas(4096) uint64_t pages[kMaxTables][512];
    bool in_use[kMaxTables];
    size_t live;
    size_t limit;
};

uint64_t fake_allocate(void* context) {
    auto* mem = static_cast<FakeMemory*>(context);
    if (mem->live >= mem->limit) {
        return 0;
    }
    for (size_t i = 0; i < kMaxTables; ++i) {
        if (!mem->in_use[i]) {
            mem->in_use[i] = true;
            std::memset(mem->pages[i], 0, sizeof(mem->pages[i]));
            ++mem->live;
            return kFakeBase + i * 4096ull;
        }
    }
    return 0;
}

uint64_t* fake_access(uint64_t physical, void* context) {
    auto* mem = static_cast<FakeMemory*>(context);
    if (physical < kFakeBase || (physical & 4095ull) != 0) {
        return nullptr;
    }
    const size_t idx = static_cast<size_t>((physical - kFakeBase) / 4096ull);
    if (idx >= kMaxTables || !mem->in_use[idx]) {
        return nullptr;
    }
    return mem->pages[idx];
}

void fake_release(uint64_t physical, void* context) {
    auto* mem = static_cast<FakeMemory*>(context);
    if (physical < kFakeBase || (physical & 4095ull) != 0) {
        return;
    }
    const size_t idx = static_cast<size_t>((physical - kFakeBase) / 4096ull);
    if (idx < kMaxTables && mem->in_use[idx]) {
        mem->in_use[idx] = false;
        --mem->live;
    }
}

struct TestDomain {
    FakeMemory memory{};
    vt_d::TableMemory source{&fake_allocate, &fake_access, &fake_release, &memory};
    uint64_t root = 0;

    explicit TestDomain(size_t limit = kMaxTables) {
        memory.limit = limit;
        root = fake_allocate(&memory);
    }

    bool maps_identity(unsigned levels, uint64_t address) {
        uint64_t phys = 0;
        return vt_d::translate(source, root, levels, address, phys) && phys == address;
    }

    uint64_t lookup(unsigned levels, uint64_t address, uint64_t access) {
        uint64_t phys = 0;
        return vt_d::translate(source, root, levels, address, phys, access) ? phys : ~0ull;
    }
};

void test_identity(unsigned levels) {
    TestDomain d;
    CHECK(vt_d::map_identity(d.source, d.root, levels, 0x1000, 0x9f000, true));
    CHECK(vt_d::map_identity(d.source, d.root, levels, 0x100000, 0x3fe00000, true));
    CHECK(vt_d::map_identity(d.source, d.root, levels, 0x3ff00000, 0x40100000, true));

    CHECK(!d.maps_identity(levels, 0));
    CHECK(d.maps_identity(levels, 0x1000));
    CHECK(d.maps_identity(levels, 0x9efff));
    CHECK(!d.maps_identity(levels, 0x9f000));
    CHECK(d.maps_identity(levels, 0x100000));
    CHECK(d.maps_identity(levels, 0x200000));
    CHECK(d.maps_identity(levels, 0x201234));
    CHECK(d.maps_identity(levels, 0x3fdfffff));
    CHECK(!d.maps_identity(levels, 0x3fe00000));
    CHECK(d.maps_identity(levels, 0x3ff00000));
    CHECK(d.maps_identity(levels, 0x400fffff));
    CHECK(!d.maps_identity(levels, 0x40100000));
    CHECK(!d.maps_identity(levels, 64 * kGiB));

    // Re-mapping inside an already-mapped 2 MiB leaf allocates nothing.
    const size_t before = d.memory.live;
    CHECK(vt_d::map_identity(d.source, d.root, levels, 0x200000, 0x201000, true));
    CHECK(d.memory.live == before);

    vt_d::free_tables(d.source, d.root, levels);
    CHECK(d.memory.live == 0);
}

void test_map_unmap(unsigned levels) {
    TestDomain d;
    constexpr uint64_t kRx = 0xc0000000ull;
    constexpr uint64_t kTx = 0xc0010000ull;
    CHECK(vt_d::map_pages(d.source, d.root, levels, kRx, 0x7654000, 3 * 4096, vt_d::kWrite));
    CHECK(vt_d::map_pages(d.source, d.root, levels, kTx, 0x1234000, 4096, vt_d::kRead));

    CHECK(d.lookup(levels, kRx + 0x123, vt_d::kWrite) == 0x7654123);
    CHECK(d.lookup(levels, kRx + 0x123, vt_d::kRead) == ~0ull);
    CHECK(d.lookup(levels, kTx + 0x45, vt_d::kRead) == 0x1234045);
    CHECK(d.lookup(levels, kTx + 0x45, vt_d::kWrite) == ~0ull);

    // Overlap refused.
    CHECK(!vt_d::map_pages(d.source, d.root, levels, kTx - 4096, 0x9000000, 2 * 4096, vt_d::kRead | vt_d::kWrite));
    CHECK(d.lookup(levels, kTx - 4096, vt_d::kRead) == ~0ull);

    // Out-of-bounds refused for 39-bit vs 48-bit.
    const uint64_t limit = vt_d::address_limit(levels);
    CHECK(!vt_d::map_pages(d.source, d.root, levels, limit - 4096, 0x5000, 2 * 4096, vt_d::kRead));
    CHECK(vt_d::map_pages(d.source, d.root, levels, limit - 4096, 0x5000, 4096, vt_d::kRead));
    CHECK(d.lookup(levels, limit - 4096, vt_d::kRead) == 0x5000);

    CHECK(vt_d::unmap_pages(d.source, d.root, levels, kRx + 4096, 2 * 4096) == 2);
    CHECK(d.lookup(levels, kRx, vt_d::kWrite) == 0x7654000);
    CHECK(d.lookup(levels, kRx + 4096, vt_d::kWrite) == ~0ull);
    CHECK(vt_d::unmap_pages(d.source, d.root, levels, kRx + 4096, 2 * 4096) == 0);

    // 2 MiB superpage collision: map_pages/unmap_pages must not corrupt a 2 MiB leaf.
    CHECK(vt_d::map_identity(d.source, d.root, levels, 0x400000, 0x600000, true));
    CHECK(d.lookup(levels, 0x400000, vt_d::kRead | vt_d::kWrite) == 0x400000);
    CHECK(!vt_d::map_pages(d.source, d.root, levels, 0x401000, 0x9000000, 4096, vt_d::kRead));
    CHECK(vt_d::unmap_pages(d.source, d.root, levels, 0x401000, 4096) == 0);
    CHECK(d.lookup(levels, 0x401000, vt_d::kRead | vt_d::kWrite) == 0x401000);

    vt_d::free_tables(d.source, d.root, levels);
    CHECK(d.memory.live == 0);
}

void test_oom_rollback() {
    // 4-level needs root + 3 intermediate tables = 4 tables to map one leaf,
    // and crossing a 2 MiB boundary needs 5 tables. Limit to 4 so the second
    // PT allocation fails and rolls back the first two pages.
    TestDomain d(4);
    CHECK(!vt_d::map_pages(d.source, d.root, vt_d::kLevels48,
        2 * kMiB - 2 * 4096, 0x100000, 4 * 4096, vt_d::kRead | vt_d::kWrite));
    CHECK(d.lookup(vt_d::kLevels48, 2 * kMiB - 2 * 4096, vt_d::kRead) == ~0ull);
    d.memory.limit = kMaxTables;
    CHECK(vt_d::map_pages(d.source, d.root, vt_d::kLevels48,
        2 * kMiB - 2 * 4096, 0x100000, 4 * 4096, vt_d::kRead | vt_d::kWrite));
    vt_d::free_tables(d.source, d.root, vt_d::kLevels48);
    CHECK(d.memory.live == 0);
}

void test_structures_and_encodings() {
    uint64_t re[2] = {};
    vt_d::root_entry(0x12345000, re);
    CHECK(re[0] == 0x12345001ull && re[1] == 0);

    uint64_t ce39[2] = {};
    vt_d::context_entry(0x23456000, 3, vt_d::kLevels39, ce39);
    CHECK(ce39[0] == 0x23456001ull);
    CHECK((ce39[1] & 7ull) == 1ull);
    CHECK(((ce39[1] >> 8) & 0xffffull) == 3ull);

    uint64_t ce48[2] = {};
    vt_d::context_entry(0x23456000, 7, vt_d::kLevels48, ce48);
    CHECK((ce48[1] & 7ull) == 2ull);
    CHECK(((ce48[1] >> 8) & 0xffffull) == 7ull);

    uint64_t irte[2] = {};
    vt_d::irte_entry(0x31, 0x02, 0x0028, true, irte);
    CHECK((irte[0] & 1ull) == 1ull);
    CHECK((irte[0] & (1ull << 4)) != 0);
    CHECK(((irte[0] >> 16) & 0xffull) == 0x31u);
    CHECK(((irte[0] >> 40) & 0xffull) == 0x02u);
    CHECK((irte[1] & 0xffffull) == 0x0028u);
    CHECK(((irte[1] >> 18) & 3ull) == 1u);

    // Remappable MSI address for handle 5: 0xfee00000 | (5 << 5) | (1 << 4)
    CHECK(vt_d::remappable_msi_address(5) == (0xfee00000u | (5u << 5) | (1u << 4)));
    CHECK(vt_d::remappable_msi_data() == 0);
    // Remappable I/O APIC high for handle 5: (5 << 17) | (1 << 16)
    CHECK(vt_d::remappable_ioapic_high(5) == ((5u << 17) | (1u << 16)));
    CHECK(vt_d::remappable_ioapic_low_extra(5) == 0);
    CHECK(vt_d::remappable_ioapic_low_extra(0x8001) == (1u << 11));

    // Queued invalidation descriptors.
    CHECK((vt_d::qi_context_global().low & 0x3full) == (0x01ull | (1ull << 4)));
    CHECK((vt_d::qi_iotlb_domain(3).low & 0xffff00ffull) ==
        (0x02ull | (2ull << 4) | (1ull << 6) | (1ull << 7) | (3ull << 16)));
    CHECK((vt_d::qi_iec_index(9).low >> 32) == 9ull);
    const vt_d::QiDescriptor w = vt_d::qi_wait(0x45678000, 0x12345678u);
    CHECK((w.low & 0x7full) == (0x05ull | (1ull << 5) | (1ull << 6)));
    CHECK((w.low >> 32) == 0x12345678ull);
    CHECK(w.high == 0x45678000ull);

    // Fault record decoding: write fault (T=0) at 0x1000000000, reason 0x05, SID 0x0020.
    const uint64_t high_w = (1ull << 63) | (0x05ull << 32) | 0x0020ull;
    const vt_d::FaultRecord fw = vt_d::decode_fault(0x1000000000ull, high_w);
    CHECK(fw.valid && fw.write && !fw.is_interrupt);
    CHECK(fw.reason == 0x05 && fw.source_id == 0x0020 && fw.address == 0x1000000000ull);

    // Interrupt fault (reason 0x26, T=1 read).
    const uint64_t high_ir = (1ull << 63) | (1ull << 62) | (0x26ull << 32) | 0x0028ull;
    const vt_d::FaultRecord fir = vt_d::decode_fault(0, high_ir);
    CHECK(fir.valid && !fir.write && fir.is_interrupt && fir.source_id == 0x0028);
}

void test_unit_negotiation() {
    constexpr uint64_t kSagaw39 = 1ull << 9;
    constexpr uint64_t kSagaw48 = 1ull << 10;
    constexpr uint64_t kSllps2m = 1ull << 34;
    constexpr uint64_t kQi = 1ull << 1;
    constexpr uint32_t kWin16k = 16 * 1024;
    constexpr uint32_t kWin4k = 4096;

    vt_d::NegotiatedConfig cfg = {};
    size_t failed = 99;

    // Empty unit list rejected.
    CHECK(vt_d::negotiate_units(nullptr, 0, 64, 2, kWin16k, cfg) == vt_d::NegotiateStatus::no_units);

    // Single full-featured unit with high CAP.FRO (0x3ff * 16 = 0x3ff0, inside 16 KiB).
    const vt_d::UnitCaps high_fro = {0, (0x3ffull << 24) | kSagaw39 | kSagaw48 | kSllps2m | 2u, kQi};
    CHECK(vt_d::negotiate_units(&high_fro, 1, 64, 2, kWin16k, cfg) == vt_d::NegotiateStatus::ok);
    CHECK(cfg.levels == vt_d::kLevels48 && cfg.max_domains == 64 && cfg.allow_2m);
    // Same high CAP.FRO must fail against a 4 KiB window.
    CHECK(vt_d::negotiate_units(&high_fro, 1, 64, 2, kWin4k, cfg, &failed) == vt_d::NegotiateStatus::bad_fro);
    CHECK(failed == 0);

    // Heterogeneous pair: unit 0 supports 39+48+2M (ND=2 -> 256 domains),
    // unit 1 supports only 39-bit, no 2M, ND=0 (16 domains -> 15 usable slots).
    const vt_d::UnitCaps hetero[2] = {
        {0, (0x10ull << 24) | kSagaw39 | kSagaw48 | kSllps2m | 2u, kQi},
        {0, (0x20ull << 24) | kSagaw39 | 0u, kQi},
    };
    CHECK(vt_d::negotiate_units(hetero, 2, 64, 2, kWin16k, cfg) == vt_d::NegotiateStatus::ok);
    CHECK(cfg.levels == vt_d::kLevels39 && cfg.max_domains == 15 && !cfg.allow_2m);

    // Disjoint SAGAW (unit 0 only 48-bit, unit 1 only 39-bit) must fail.
    const vt_d::UnitCaps disjoint[2] = {
        {0, kSagaw48 | 2u, kQi},
        {0, kSagaw39 | 2u, kQi},
    };
    CHECK(vt_d::negotiate_units(disjoint, 2, 64, 2, kWin16k, cfg) == vt_d::NegotiateStatus::no_common_sagaw);

    // Non-zero PCI segment on unit 1 must fail and identify unit 1.
    const vt_d::UnitCaps bad_seg[2] = {
        {0, kSagaw48 | 2u, kQi},
        {1, kSagaw48 | 2u, kQi},
    };
    CHECK(vt_d::negotiate_units(bad_seg, 2, 64, 2, kWin16k, cfg, &failed) == vt_d::NegotiateStatus::bad_segment);
    CHECK(failed == 1);

    // Missing queued invalidation on unit 1 must fail.
    const vt_d::UnitCaps no_qi[2] = {
        {0, kSagaw48 | 2u, kQi},
        {0, kSagaw48 | 2u, 0u},
    };
    CHECK(vt_d::negotiate_units(no_qi, 2, 64, 2, kWin16k, cfg, &failed) == vt_d::NegotiateStatus::no_qi);
    CHECK(failed == 1);

    // Too few domains when caller's cap is <= first_own_domain.
    CHECK(vt_d::negotiate_units(&high_fro, 1, 2, 2, kWin16k, cfg) == vt_d::NegotiateStatus::too_few_domains);
}

} // namespace

int main() {
    test_identity(vt_d::kLevels39);
    test_identity(vt_d::kLevels48);
    test_map_unmap(vt_d::kLevels39);
    test_map_unmap(vt_d::kLevels48);
    test_oom_rollback();
    test_structures_and_encodings();
    test_unit_negotiation();

    if (g_failures != 0) {
        std::fprintf(stderr, "vt_d_tables_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("vt_d_tables_test: ok");
    return 0;
}
