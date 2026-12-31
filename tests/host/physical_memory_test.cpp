// The physical page allocator (kernel/physical_memory.cpp) on a host buffer
// standing in for RAM: memory freed in scattered pages, more holes than its
// table of free runs holds, still comes back whole (docs/kernel/MEMORY_REGIONS.md,
// "The physical page allocator").
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>

#include "boot/boot_info.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/spinlock.hpp"

// What the spinlock reaches outside the header: one core, no interrupts.
namespace arch {
bool g_lock_spin_pause = false;
uint64_t save_and_disable_interrupts() { return 0; }
void restore_interrupts(uint64_t) {}
} // namespace arch
namespace lock_rank {
void check_acquire(Rank) {}
void note_held(Rank) {}
void note_released(Rank) {}
void report_unheld(Rank, const char*) {
    std::fprintf(stderr, "physical-memory-test: FAIL lock not held\n");
    std::exit(1);
}
void assert_held(Rank, const char*) {}
} // namespace lock_rank

static void check(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "physical-memory-test: FAIL %s\n", why);
        std::exit(1);
    }
}

int main() {
    constexpr uint64_t kPages = 6000; // three times the 2048 runs the table holds
    constexpr uint64_t kBase = 0x10000000; // the "physical" address of the buffer
    static_assert(kPages / 2 > 2048, "the holes must outnumber the table");
    void* ram = std::aligned_alloc(memory::kPageSize, kPages * memory::kPageSize);
    check(ram != nullptr, "host buffer");

    boot::MemoryRegion map[1] = {{kBase, kPages * memory::kPageSize, boot::MemoryRegionType::usable}};
    boot::BootInfo info = {};
    info.hhdm_offset = reinterpret_cast<uint64_t>(ram) - kBase;
    info.memory_map = map;
    info.memory_map_entries = 1;
    memory::initialize(info);
    check(memory::ready(), "initialize on one usable region");
    check(memory::free_page_count() == kPages, "every page free at start");

    // Every page taken one at a time, then every other one given back: each
    // freed page is a hole of its own, far more than the table holds.
    std::vector<uint64_t> pages;
    for (uint64_t i = 0; i < kPages; ++i) {
        memory::PageAllocation page = {};
        check(memory::allocate_page(page), "allocate every page");
        check(page.virtual_address == static_cast<char*>(ram) + (page.physical_address - kBase),
              "virtual address through the HHDM");
        pages.push_back(page.physical_address);
    }
    check(memory::free_page_count() == 0, "nothing free once all are taken");
    for (uint64_t i = 0; i < kPages; i += 2) check(memory::free_pages(pages[i], 1), "free a scattered page");
    check(memory::free_page_count() == kPages / 2, "scattered pages all counted free, none lost to a full table");

    // The rest goes back too: every page is free again.
    for (uint64_t i = 1; i < kPages; i += 2) check(memory::free_pages(pages[i], 1), "free the pages between");
    check(memory::free_page_count() == kPages, "every page free again");

    // And every one can be handed out once more, each exactly once.
    std::set<uint64_t> seen;
    for (uint64_t i = 0; i < kPages; ++i) {
        memory::PageAllocation page = {};
        check(memory::allocate_page(page), "allocate every page again");
        check(page.physical_address >= kBase && page.physical_address < kBase + kPages * memory::kPageSize,
              "a page inside the region");
        check(seen.insert(page.physical_address).second, "no page handed out twice");
    }
    check(memory::free_page_count() == 0, "nothing free after the second round");
    memory::PageAllocation none = {};
    check(!memory::allocate_page(none), "an empty allocator refuses");

    // Contiguous runs still come from the table once it has room again.
    for (uint64_t page : seen) check(memory::free_pages(page, 1), "free the second round");
    check(memory::free_page_count() == kPages, "every page free after the second round");
    memory::PageAllocation run = {};
    check(memory::allocate_contiguous_pages(8, run), "an 8-page run after the spill");
    check((run.physical_address & (memory::kPageSize - 1)) == 0 && run.page_count == 8, "a whole run");

    std::free(ram);

    // initialize() edge cases: missing HHDM or no usable regions.
    {
        boot::MemoryRegion empty_map[1] = {{kBase, 4 * memory::kPageSize, boot::MemoryRegionType::reserved}};
        boot::BootInfo bad_hhdm = {};
        bad_hhdm.hhdm_offset = 0;
        bad_hhdm.memory_map = map;
        bad_hhdm.memory_map_entries = 1;
        memory::initialize(bad_hhdm);
        check(!memory::ready(), "hhdm_offset==0 leaves allocator unready");
        memory::PageAllocation dummy = {};
        check(!memory::allocate_page(dummy), "unready allocator refuses allocations");

        boot::BootInfo no_usable = {};
        no_usable.hhdm_offset = 0x1000;
        no_usable.memory_map = empty_map;
        no_usable.memory_map_entries = 1;
        memory::initialize(no_usable);
        check(!memory::ready(), "no usable regions leaves allocator unready");
    }

    // Multi-region memory map: sub-1 MiB clamping, reserved ignored, unaligned
    // bounds rounded inward, and overlapping usable regions never double-counted.
    {
        constexpr uint64_t kLowBase = 0x00100000;
        constexpr uint64_t kLowPages = 16;
        constexpr uint64_t kHighBase = 0x100000000ULL;
        constexpr uint64_t kHighPages = 16;
        void* low_ram = std::aligned_alloc(memory::kPageSize, kLowPages * memory::kPageSize);
        check(low_ram != nullptr, "low RAM buffer");
        // Overlapping entries inside [kLowBase, kLowBase + kLowPages * 4 KiB],
        // a sub-1 MiB entry clamped at 1 MiB, an unaligned entry rounded inward,
        // and a reserved entry that must be ignored.
        boot::MemoryRegion multi[6] = {
            {0x00080000, (kLowBase + 8 * memory::kPageSize) - 0x00080000, boot::MemoryRegionType::usable},
            {kLowBase + 4 * memory::kPageSize, 12 * memory::kPageSize, boot::MemoryRegionType::usable},
            {kLowBase + 6 * memory::kPageSize + 123, 3 * memory::kPageSize, boot::MemoryRegionType::usable},
            {kLowBase + 100 * memory::kPageSize, 32 * memory::kPageSize, boot::MemoryRegionType::reserved},
            {0xfffffffffffff000ULL, 0x2000, boot::MemoryRegionType::usable}, // wraps: ignored
            {kHighBase, kHighPages * memory::kPageSize, boot::MemoryRegionType::usable},
        };
        // Note: use a single HHDM for low_ram tests below; test overlap count first.
        boot::BootInfo overlap_info = {};
        overlap_info.hhdm_offset = reinterpret_cast<uint64_t>(low_ram) - kLowBase;
        overlap_info.memory_map = multi;
        overlap_info.memory_map_entries = 6;
        memory::initialize(overlap_info);
        check(memory::ready(), "multi-region initialize");
        check(memory::total_page_count() == kLowPages + kHighPages,
              "overlapping usable entries are not double-counted");
        check(memory::free_page_count() == kLowPages + kHighPages,
              "free_page_count matches deduplicated total_page_count");

        // DMA32 allocation stays strictly below 4 GiB and fails once low RAM is exhausted.
        memory::PageAllocation low_run = {};
        check(memory::allocate_contiguous_pages_below(kLowPages, memory::kDma32Limit, low_run),
              "DMA32 run allocated from low region");
        check(low_run.physical_address == kLowBase &&
                  low_run.physical_address + low_run.page_count * memory::kPageSize <= memory::kDma32Limit,
              "DMA32 run strictly below 4 GiB");
        memory::PageAllocation none_low = {};
        check(!memory::allocate_contiguous_pages_below(1, memory::kDma32Limit, none_low),
              "DMA32 fails once low RAM is exhausted despite free high RAM");
        memory::PageAllocation high_run = {};
        check(memory::allocate_contiguous_pages(kHighPages, high_run),
              "unbounded allocation succeeds from high region");
        check(high_run.physical_address == kHighBase, "high allocation came from above 4 GiB");
        check(memory::free_page_count() == 0, "both regions exhausted");

        // Partial free of a contiguous run, then coalescing back into one run.
        check(memory::free_pages(low_run.physical_address, 3), "free first 3 pages of run");
        check(memory::free_pages(low_run.physical_address + 5 * memory::kPageSize, 3),
              "free pages 5..7 of run");
        check(memory::free_page_count() == 6, "partial frees counted accurately");
        check(memory::free_pages(low_run.physical_address + 3 * memory::kPageSize, 2),
              "free middle 2 pages of run");
        check(memory::free_page_count() == 8, "coalesced partial frees counted accurately");
        memory::PageAllocation recoalesced = {};
        check(memory::allocate_contiguous_pages_below(8, memory::kDma32Limit, recoalesced),
              "recoalesced 8-page DMA32 run succeeds");
        check(recoalesced.physical_address == kLowBase, "recoalesced run starts at base");

        // Invalid and overflow arguments must fail cleanly without changing free count.
        const uint64_t free_before = memory::free_page_count();
        memory::PageAllocation bad = {};
        check(!memory::allocate_contiguous_pages(0, bad), "0-page allocation refused");
        check(!memory::allocate_contiguous_pages(uint64_t(1) << 52, bad), "overflow page count refused");
        check(!memory::allocate_contiguous_pages_below(1, 2048, bad), "sub-page limit refused");
        check(!memory::free_pages(kLowBase + 1, 1), "unaligned free refused");
        check(!memory::free_pages(kLowBase, 0), "0-page free refused");
        check(!memory::free_pages(kLowBase, uint64_t(1) << 52), "overflow free count refused");
        check(memory::free_page_count() == free_before, "invalid calls leave free count untouched");

        std::free(low_ram);
    }

    std::puts("physical-memory-test: PASS (spill list, overlaps, DMA32 limit, partial free, invalid inputs)");
}
