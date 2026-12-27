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
    std::puts("physical-memory-test: PASS (more holes than runs, no page lost or handed out twice)");
}
