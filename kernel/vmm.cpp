#include "kernel/vmm.hpp"

#include "arch/cpu.hpp"
#include "kernel/block.hpp"
#include "kernel/console.hpp"
#include "kernel/heap.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/object.hpp"
#include "kernel/panic.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/region_list.hpp"
#include "kernel/smp.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/string.hpp"

/* vmm.hpp no puede incluir physical_memory.hpp (la dependencia va al reves),
 * asi que repite el tamano de pagina. Aca se comprueba que no se separen. */
static_assert(vm::kPageSizeBytes == memory::kPageSize,
              "vm::kPageSizeBytes drifted from memory::kPageSize");

namespace {

using arch::invalidate_page;
using arch::read_page_table_root;

constexpr uint64_t kPageMask = 0x000ffffffffff000ULL;
constexpr uint64_t kKernelPml4Start = 256;
constexpr uint64_t kKernelPml4WindowBytes = 1ULL << 39;
constexpr uint64_t kSectionAslrWindowBytes = 16ULL << 30;
// The access bits a section view can carry.
constexpr uint32_t kViewAccessBits = object::access_read | object::access_write | object::access_execute;

uint64_t g_hhdm_offset = 0;
uint64_t g_kernel_pml4_physical = 0;
uint64_t g_kernel_mmio_base = 0;
uint64_t g_kernel_mmio_next = 0;
uint64_t g_kernel_mmio_limit = 0;
bool g_ready = false;

// How many times a kernel page was unmapped. It goes up with the kernel lock
// held and is read by every core as it enters the kernel, lock or not, so it
// is only touched with atomics. See sync_kernel_tlb() in vmm.hpp.
uint64_t g_kernel_tlb_generation = 0;
// The generation each core's TLB was last brought up to. Written by that
// core, read by a core that unmaps (wait_for_kernel_tlb): atomics too.
uint64_t g_kernel_tlb_synced[arch::kMaxCpus] = {};

// User-half shootdown (see vmm.hpp). Per-space stale CPU masks live in
// VmSpace::stale_cpus under VmSpace::lock. The global shootdown sequence,
// flush-request updates and deferred view/page lists are guarded by
// g_shootdown_lock (Rank::tlb). g_flush_requested and g_flush_done are also
// read and written by a core as it enters the kernel (vm::sync_user_tlb), so
// those two go through atomics.
static_assert(arch::kMaxCpus <= 32, "deferred_cpus is a 32-bit mask");
// The user address space each core has in CR3 (its PML4), 0 for none yet.
uint64_t g_loaded_pml4[arch::kMaxCpus] = {};
// Shootdown numbers: the last one that asked each core to flush, and the last
// one each core has flushed for. Equal means up to date.
sync::SpinLock g_shootdown_lock{lock_rank::Rank::tlb};
uint64_t g_shootdown_sequence = 0;
uint64_t g_flush_requested[arch::kMaxCpus] = {};
uint64_t g_flush_done[arch::kMaxCpus] = {};
// Section references that wait for g_flush_done to catch up. Guarded by
// g_shootdown_lock.
object::SectionObject* g_deferred_views = nullptr;

struct LockStats {
    uint64_t acquisitions;
    uint64_t contended;
    uint64_t wait_cycles;
    uint64_t wait_max;
    uint64_t hold_cycles;
    uint64_t hold_max;
};

LockStats g_space_lock_stats = {};
LockStats g_tlb_lock_stats = {};

void assert_space_held(const vm::VmSpace& space, const char* where) {
    if (space.lock != nullptr) {
        sync::assert_held(*space.lock, where);
    }
}

void record_lock_acquire(LockStats& stats, bool waited, uint64_t wait_cycles) {
    __atomic_fetch_add(&stats.acquisitions, 1u, __ATOMIC_RELAXED);
    if (waited) {
        __atomic_fetch_add(&stats.contended, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&stats.wait_cycles, wait_cycles, __ATOMIC_RELAXED);
        uint64_t cur = __atomic_load_n(&stats.wait_max, __ATOMIC_RELAXED);
        while (wait_cycles > cur &&
               !__atomic_compare_exchange_n(&stats.wait_max, &cur, wait_cycles,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
    }
}

void record_lock_release(LockStats& stats, uint64_t hold_cycles) {
    __atomic_fetch_add(&stats.hold_cycles, hold_cycles, __ATOMIC_RELAXED);
    uint64_t cur = __atomic_load_n(&stats.hold_max, __ATOMIC_RELAXED);
    while (hold_cycles > cur &&
           !__atomic_compare_exchange_n(&stats.hold_max, &cur, hold_cycles,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

class ScopedShootdownLock {
public:
    ScopedShootdownLock() : saved_if_(arch::save_and_disable_interrupts()), start_(0) {
        const uint64_t before = arch::read_timestamp_counter();
        const bool waited = sync::acquire(g_shootdown_lock);
        const uint64_t now = arch::read_timestamp_counter();
        start_ = now;
        record_lock_acquire(g_tlb_lock_stats, waited, waited ? (now - before) : 0);
    }

    ~ScopedShootdownLock() {
        const uint64_t hold = arch::read_timestamp_counter() - start_;
        record_lock_release(g_tlb_lock_stats, hold);
        sync::release(g_shootdown_lock);
        arch::restore_interrupts(saved_if_);
    }

    ScopedShootdownLock(const ScopedShootdownLock&) = delete;
    ScopedShootdownLock& operator=(const ScopedShootdownLock&) = delete;

private:
    uint64_t saved_if_;
    uint64_t start_;
};

void report_lock_stats_line(const char* name, LockStats& stats,
                            uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    const uint64_t acq = __atomic_exchange_n(&stats.acquisitions, 0u, __ATOMIC_RELAXED);
    const uint64_t cont = __atomic_exchange_n(&stats.contended, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_c = __atomic_exchange_n(&stats.wait_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_m = __atomic_exchange_n(&stats.wait_max, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_c = __atomic_exchange_n(&stats.hold_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_m = __atomic_exchange_n(&stats.hold_max, 0u, __ATOMIC_RELAXED);
    if (window_cycles == 0 || tsc_khz == 0 || core_count <= 1 || acq == 0) {
        return;
    }
    auto to_us = [tsc_khz](uint64_t cycles) { return (cycles * 1000ull) / tsc_khz; };
    const uint64_t core_cycles = window_cycles * core_count;
    console::printf(
        "smp-stats: %s acq=%llu contended=%llu%% wait=%llu%% (max %llu us) "
        "held=%llu%% (max %llu us)\n",
        name,
        (unsigned long long)acq,
        (unsigned long long)((cont * 100ull) / acq),
        (unsigned long long)(core_cycles != 0 ? (wait_c * 100ull) / core_cycles : 0),
        (unsigned long long)to_us(wait_m),
        (unsigned long long)((hold_c * 100ull) / window_cycles),
        (unsigned long long)to_us(hold_m));
}

bool map_page_locked(vm::VmSpace& space, uint64_t virtual_address, uint64_t physical_address, uint64_t flags);
bool unmap_page_locked(vm::VmSpace& space, uint64_t virtual_address, uint64_t* physical_address);
bool ensure_user_stack_page_locked(vm::VmSpace& space, uint64_t address);
bool fault_in_region_locked(vm::VmSpace& space, uint64_t address, bool write, bool execute);
vm::RegionStatus map_region_locked(vm::VmSpace& space, uint64_t& address, uint64_t size, uint8_t access,
                                   vm::RegionPlacement placement);

uint64_t pml4_index(uint64_t virtual_address) {
    return (virtual_address >> 39) & 0x1ff;
}

uint64_t pdpt_index(uint64_t virtual_address) {
    return (virtual_address >> 30) & 0x1ff;
}

uint64_t pd_index(uint64_t virtual_address) {
    return (virtual_address >> 21) & 0x1ff;
}

uint64_t pt_index(uint64_t virtual_address) {
    return (virtual_address >> 12) & 0x1ff;
}

uint64_t align_up(uint64_t value, uint64_t alignment) {
    const uint64_t mask = alignment - 1;
    return (value + mask) & ~mask;
}

uint64_t sign_extend_48(uint64_t value) {
    if ((value & (1ULL << 47)) != 0) {
        value |= 0xffff000000000000ULL;
    }
    return value;
}

uint64_t pml4_base(uint64_t index) {
    return sign_extend_48(index << 39);
}

bool canonical_user_address(uint64_t virtual_address) {
    return virtual_address >= vm::kUserFloor && virtual_address < kKernelPml4Start * (1ULL << 39);
}

bool canonical_user_range(uint64_t virtual_address, uint64_t size) {
    if (size == 0) {
        return false;
    }

    const uint64_t last = virtual_address + size - 1;
    if (last < virtual_address) {
        return false;
    }

    return canonical_user_address(virtual_address) &&
        canonical_user_address(last) &&
        last < vm::kUserStackGuardBottom;
}

constexpr uint64_t kRegionHidden = 1ULL << 9;

uint64_t* page_table_for(const vm::VmSpace& space, uint64_t virtual_address, bool require_write, bool hidden = false) {
    if (!canonical_user_address(virtual_address)) {
        return nullptr;
    }

    const uint64_t pml4e = space.pml4_virtual[pml4_index(virtual_address)];
    if ((pml4e & vm::kPagePresent) == 0 || (pml4e & vm::kPageUser) == 0) {
        return nullptr;
    }

    uint64_t* pdpt = vm::physical_to_virtual(pml4e & kPageMask);
    const uint64_t pdpte = pdpt[pdpt_index(virtual_address)];
    if ((pdpte & vm::kPagePresent) == 0 || (pdpte & vm::kPageUser) == 0) {
        return nullptr;
    }

    uint64_t* pd = vm::physical_to_virtual(pdpte & kPageMask);
    const uint64_t pde = pd[pd_index(virtual_address)];
    if ((pde & vm::kPagePresent) == 0 || (pde & vm::kPageUser) == 0) {
        return nullptr;
    }

    uint64_t* pt = vm::physical_to_virtual(pde & kPageMask);
    const uint64_t pte = pt[pt_index(virtual_address)];
    if ((pte & vm::kPagePresent) == 0 || ((pte & vm::kPageUser) == 0 && !(hidden && (pte & kRegionHidden)))) {
        return nullptr;
    }
    if (require_write && (pte & vm::kPageWrite) == 0) {
        return nullptr;
    }

    return pt;
}

const vm::VmSpace::SectionView* section_view_for_address(const vm::VmSpace& space, uint64_t virtual_address) {
    for (const vm::VmSpace::SectionView& view : space.section_views) {
        if (view.section == nullptr) {
            continue;
        }
        if (virtual_address >= view.base_address && virtual_address < (view.base_address + view.size_bytes)) {
            return &view;
        }
    }
    return nullptr;
}

vm::VmSpace::SectionView* find_section_view(vm::VmSpace& space, uint64_t base_address) {
    for (vm::VmSpace::SectionView& view : space.section_views) {
        if (view.section != nullptr && view.base_address == base_address) {
            return &view;
        }
    }
    return nullptr;
}

vm::VmSpace::SectionView* find_free_section_view(vm::VmSpace& space) {
    for (vm::VmSpace::SectionView& view : space.section_views) {
        if (view.section == nullptr) {
            return &view;
        }
    }
    return nullptr;
}

bool user_range_is_free(const vm::VmSpace& space, uint64_t virtual_address, uint64_t size) {
    if (!canonical_user_range(virtual_address, size)) {
        return false;
    }

    const uint64_t last = virtual_address + size - 1;
    const uint64_t last_page = last & ~(memory::kPageSize - 1);
    for (uint64_t page = virtual_address; page <= last_page; page += memory::kPageSize) {
        if (page_table_for(space, page, false) != nullptr) {
            return false;
        }
        if (page == last_page) {
            break;
        }
    }

    for (const vm::VmSpace::SectionView& view : space.section_views) {
        if (view.section == nullptr) {
            continue;
        }
        const uint64_t view_end = view.base_address + view.size_bytes;
        const uint64_t range_end = virtual_address + size;
        if (virtual_address < view_end && range_end > view.base_address) {
            return false;
        }
    }

    // A region's untouched pages have no table entry yet, and are taken all
    // the same.
    if (space.regions != nullptr && region::overlaps(*space.regions, virtual_address, virtual_address + size)) {
        return false;
    }

    return true;
}

bool choose_section_view_base(vm::VmSpace& space, uint64_t size, uint64_t& base_address) {
    const uint64_t aligned_size = align_up(size, memory::kPageSize);
    const uint64_t start = align_up(space.next_section_base != 0 ? space.next_section_base : vm::kSectionViewBase, memory::kPageSize);
    const uint64_t stack_bottom = vm::kUserStackGuardBottom;

    for (uint64_t candidate = start; candidate < stack_bottom; candidate += memory::kPageSize) {
        if (candidate + aligned_size < candidate || candidate + aligned_size > stack_bottom) {
            break;
        }
        if (!user_range_is_free(space, candidate, aligned_size)) {
            continue;
        }
        base_address = candidate;
        space.next_section_base = candidate + aligned_size;
        return true;
    }

    for (uint64_t candidate = vm::kSectionViewBase; candidate < start; candidate += memory::kPageSize) {
        if (candidate + aligned_size < candidate || candidate + aligned_size > stack_bottom) {
            break;
        }
        if (!user_range_is_free(space, candidate, aligned_size)) {
            continue;
        }
        base_address = candidate;
        space.next_section_base = candidate + aligned_size;
        return true;
    }

    return false;
}

uint64_t* allocate_table_page(uint64_t& physical) {
    memory::PageAllocation allocation = {};
    if (!memory::allocate_page(allocation)) {
        return nullptr;
    }

    physical = allocation.physical_address;
    auto* table = static_cast<uint64_t*>(allocation.virtual_address);
    memset(table, 0, memory::kPageSize);
    return table;
}

uint64_t* next_table(uint64_t* table, uint64_t index, uint64_t flags) {
    if ((table[index] & vm::kPagePresent) != 0) {
        return vm::physical_to_virtual(table[index] & kPageMask);
    }

    uint64_t next_physical = 0;
    uint64_t* next = allocate_table_page(next_physical);
    if (next == nullptr) {
        return nullptr;
    }

    table[index] = next_physical | flags | vm::kPagePresent | vm::kPageWrite;
    return next;
}

void destroy_table(uint64_t table_physical, uint8_t level) {
    uint64_t* table = vm::physical_to_virtual(table_physical);
    if (table == nullptr) {
        return;
    }

    for (size_t index = 0; index < 512; ++index) {
        const uint64_t entry = table[index];
        if ((entry & vm::kPagePresent) == 0) {
            continue;
        }

        const uint64_t child_physical = entry & kPageMask;
        if (level == 1) {
            (void)memory::free_pages(child_physical, 1);
            continue;
        }

        destroy_table(child_physical, static_cast<uint8_t>(level - 1));
        (void)memory::free_pages(child_physical, 1);
    }
}

uint64_t* kernel_pml4() {
    return vm::physical_to_virtual(g_kernel_pml4_physical);
}

bool reserve_kernel_mmio_window() {
    uint64_t* pml4 = kernel_pml4();
    if (pml4 == nullptr) {
        return false;
    }

    for (uint64_t index = 510; index >= kKernelPml4Start; --index) {
        if (pml4[index] == 0) {
            uint64_t pdpt_physical = 0;
            if (allocate_table_page(pdpt_physical) == nullptr) {
                return false;
            }
            pml4[index] = pdpt_physical | vm::kPagePresent | vm::kPageWrite;
            g_kernel_mmio_base = pml4_base(index);
            g_kernel_mmio_next = g_kernel_mmio_base;
            g_kernel_mmio_limit = g_kernel_mmio_base + kKernelPml4WindowBytes;
            return true;
        }
        if (index == kKernelPml4Start) {
            break;
        }
    }

    return false;
}

bool map_kernel_page(uint64_t virtual_address, uint64_t physical_address, uint64_t flags) {
    if (!g_ready || (virtual_address & (memory::kPageSize - 1)) != 0 || (physical_address & (memory::kPageSize - 1)) != 0) {
        return false;
    }

    uint64_t* pml4 = kernel_pml4();
    if (pml4 == nullptr) {
        return false;
    }

    uint64_t* pdpt = next_table(pml4, pml4_index(virtual_address), 0);
    if (pdpt == nullptr) {
        return false;
    }

    uint64_t* pd = next_table(pdpt, pdpt_index(virtual_address), 0);
    if (pd == nullptr) {
        return false;
    }

    uint64_t* pt = next_table(pd, pd_index(virtual_address), 0);
    if (pt == nullptr) {
        return false;
    }

    const uint64_t entry_index = pt_index(virtual_address);
    if ((pt[entry_index] & vm::kPagePresent) != 0) {
        return false;
    }

    pt[entry_index] = (physical_address & kPageMask) | flags | vm::kPagePresent;
    invalidate_page(virtual_address);
    return true;
}

bool unmap_kernel_page(uint64_t virtual_address) {
    if (!g_ready || (virtual_address & (memory::kPageSize - 1)) != 0) {
        return false;
    }

    uint64_t* pml4 = kernel_pml4();
    if (pml4 == nullptr) {
        return false;
    }

    const uint64_t pml4e = pml4[pml4_index(virtual_address)];
    if ((pml4e & vm::kPagePresent) == 0) {
        return false;
    }

    uint64_t* pdpt = vm::physical_to_virtual(pml4e & kPageMask);
    if (pdpt == nullptr) {
        return false;
    }
    const uint64_t pdpte = pdpt[pdpt_index(virtual_address)];
    if ((pdpte & vm::kPagePresent) == 0) {
        return false;
    }

    uint64_t* pd = vm::physical_to_virtual(pdpte & kPageMask);
    if (pd == nullptr) {
        return false;
    }
    const uint64_t pde = pd[pd_index(virtual_address)];
    if ((pde & vm::kPagePresent) == 0) {
        return false;
    }

    uint64_t* pt = vm::physical_to_virtual(pde & kPageMask);
    if (pt == nullptr) {
        return false;
    }

    const uint64_t entry_index = pt_index(virtual_address);
    if ((pt[entry_index] & vm::kPagePresent) == 0) {
        return false;
    }

    pt[entry_index] = 0;
    invalidate_page(virtual_address);

    // The other cores catch up as they enter the kernel, and the caller waits
    // for the ones inside (wait_for_kernel_tlb). This one already invalidated
    // the page: if it was up to date, it still is.
    const uint32_t cpu = arch::cpu_index();
    const uint64_t previous = __atomic_load_n(&g_kernel_tlb_generation, __ATOMIC_RELAXED);
    const bool was_synced = __atomic_load_n(&g_kernel_tlb_synced[cpu], __ATOMIC_RELAXED) == previous;
    // Sequentially consistent: a core entering stores in_kernel and then reads
    // this, and the waiter stores this and then reads in_kernel.
    __atomic_store_n(&g_kernel_tlb_generation, previous + 1, __ATOMIC_SEQ_CST);
    if (was_synced) {
        __atomic_store_n(&g_kernel_tlb_synced[cpu], previous + 1, __ATOMIC_RELEASE);
    }
    return true;
}

// A user page of `space` stopped being mapped, or lost permissions: this core
// invalidates it if it holds the space, and every other core holding it is
// noted on `space.stale_cpus` for finish_shootdown(). Caller holds space.lock.
void note_user_unmap(vm::VmSpace& space, uint64_t virtual_address) {
    assert_space_held(space, "vm::note_user_unmap");
    const uint32_t self = arch::cpu_index();
    if ((read_page_table_root() & kPageMask) == space.pml4_physical) {
        invalidate_page(virtual_address);
    }
    for (uint32_t cpu = 0; cpu < arch::kMaxCpus; ++cpu) {
        if (cpu != self && __atomic_load_n(&g_loaded_pml4[cpu], __ATOMIC_SEQ_CST) == space.pml4_physical) {
            space.stale_cpus |= 1u << cpu;
        }
    }
}

bool flushed_since(uint32_t cpus, uint64_t sequence) {
    for (uint32_t cpu = 0; cpu < arch::kMaxCpus; ++cpu) {
        if ((cpus & (1u << cpu)) != 0 && __atomic_load_n(&g_flush_done[cpu], __ATOMIC_ACQUIRE) < sequence) {
            return false;
        }
    }
    return true;
}

// Ends a batch of user unmaps on `space`. The cores noted stale get a strictly
// monotonic shootdown number under g_shootdown_lock and a reschedule IPI;
// nobody waits for them. Returns the number, or 0 when no other core held the
// space, which also leaves *cpus at 0.
uint64_t finish_shootdown(vm::VmSpace& space, uint32_t& cpus) {
    assert_space_held(space, "vm::finish_shootdown");
    cpus = space.stale_cpus;
    space.stale_cpus = 0;
    if (cpus == 0) {
        return 0;
    }
    uint64_t sequence = 0;
    {
        ScopedShootdownLock guard;
        g_shootdown_sequence += 1;
        sequence = g_shootdown_sequence;
        for (uint32_t cpu = 0; cpu < arch::kMaxCpus; ++cpu) {
            if ((cpus & (1u << cpu)) != 0) {
                __atomic_store_n(&g_flush_requested[cpu], sequence, __ATOMIC_RELEASE);
            }
        }
    }
    for (uint32_t cpu = 0; cpu < arch::kMaxCpus; ++cpu) {
        if ((cpus & (1u << cpu)) != 0) {
            smp::kick(cpu);
        }
    }
    return sequence;
}

// Gives up one reference to `section` whose pages were just unmapped. Released
// now when no other core can reach them; otherwise queued until the cores of
// this shootdown have flushed. A section already queued waits for the highest
// shootdown sequence among its pending unmaps.
void release_section_after_shootdown(object::SectionObject& section, uint32_t cpus, uint64_t sequence) {
    if (sequence == 0) {
        object::Header* header = &section.header;
        object::release(header);
        return;
    }
    ScopedShootdownLock guard;
    if (section.deferred_refs == 0) {
        section.deferred_next = g_deferred_views;
        g_deferred_views = &section;
    }
    section.deferred_refs += 1;
    section.deferred_cpus |= cpus;
    if (sequence > section.deferred_sequence) {
        section.deferred_sequence = sequence;
    }
}

// --- Anonymous regions (vm::map_region and the rest) -------------------------

// Raw pages an unmap freed while another core may still reach them through
// its TLB. reclaim_deferred_views() frees them once those cores have flushed,
// as it does the section references above. The record is on the kernel heap,
// never in the pages themselves: a stale translation could still write there.
constexpr uint32_t kDeferredPagesPerRecord = 254;

struct DeferredPages {
    DeferredPages* next;
    uint64_t sequence;
    uint32_t cpus;
    uint32_t count;
    uint64_t pages[kDeferredPagesPerRecord];
};

DeferredPages* g_deferred_pages = nullptr;

constexpr uint32_t kInitialRegionCapacity = 16;

const region::List kNoRegions = {nullptr, 0, 0};

const region::List& regions_of(const vm::VmSpace& space) {
    return space.regions != nullptr ? *space.regions : kNoRegions;
}

uint64_t next_boundary(uint64_t address, uint64_t span) {
    const uint64_t next = (address & ~(span - 1)) + span;
    return next > address ? next : ~0ULL;
}

// The first page of [start, end) that has a table entry in `space`, or `end`.
// An absent table skips its whole span, so a large empty range costs little.
uint64_t next_mapped_page(const vm::VmSpace& space, uint64_t start, uint64_t end) {
    uint64_t address = start & ~(memory::kPageSize - 1);
    while (address < end) {
        const uint64_t pml4e = space.pml4_virtual[pml4_index(address)];
        if ((pml4e & vm::kPagePresent) == 0) {
            address = next_boundary(address, 1ULL << 39);
            continue;
        }
        const uint64_t* pdpt = vm::physical_to_virtual(pml4e & kPageMask);
        const uint64_t pdpte = pdpt[pdpt_index(address)];
        if ((pdpte & vm::kPagePresent) == 0) {
            address = next_boundary(address, 1ULL << 30);
            continue;
        }
        const uint64_t* pd = vm::physical_to_virtual(pdpte & kPageMask);
        const uint64_t pde = pd[pd_index(address)];
        if ((pde & vm::kPagePresent) == 0) {
            address = next_boundary(address, 1ULL << 21);
            continue;
        }
        const uint64_t* pt = vm::physical_to_virtual(pde & kPageMask);
        if ((pt[pt_index(address)] & vm::kPagePresent) != 0) {
            return address;
        }
        address += memory::kPageSize;
    }
    return end;
}

// The table that holds the entry for `address`, made with its parents when
// missing. nullptr when a table page could not be allocated.
uint64_t* leaf_table(vm::VmSpace& space, uint64_t address) {
    uint64_t* pdpt = next_table(space.pml4_virtual, pml4_index(address), vm::kPageUser);
    if (pdpt == nullptr) {
        return nullptr;
    }
    uint64_t* pd = next_table(pdpt, pdpt_index(address), vm::kPageUser);
    if (pd == nullptr) {
        return nullptr;
    }
    return next_table(pd, pd_index(address), vm::kPageUser);
}

bool loaded_on_another_core(const vm::VmSpace& space) {
    const uint32_t self = arch::cpu_index();
    for (uint32_t cpu = 0; cpu < arch::kMaxCpus; ++cpu) {
        if (cpu != self && __atomic_load_n(&g_loaded_pml4[cpu], __ATOMIC_SEQ_CST) == space.pml4_physical) {
            return true;
        }
    }
    return false;
}

void free_deferred_record(DeferredPages* record) {
    for (uint32_t index = 0; index < record->count; ++index) {
        (void)memory::free_pages(record->pages[index], 1);
    }
    heap::free(record);
}

// Unmaps every page of [start, end) that has an entry and frees it, or, when
// another core holds the space, queues it until that core flushes. False,
// with nothing changed, when the queue needs a record the heap cannot give.
bool release_mapped_pages(vm::VmSpace& space, uint64_t start, uint64_t end) {
    uint64_t count = 0;
    for (uint64_t page = next_mapped_page(space, start, end); page < end;
         page = next_mapped_page(space, page + memory::kPageSize, end)) {
        ++count;
    }
    if (count == 0) {
        return true;
    }

    DeferredPages* records = nullptr;
    if (loaded_on_another_core(space)) {
        for (uint64_t needed = (count + kDeferredPagesPerRecord - 1) / kDeferredPagesPerRecord; needed > 0;
             --needed) {
            auto* record = static_cast<DeferredPages*>(heap::allocate(sizeof(DeferredPages)));
            if (record == nullptr) {
                while (records != nullptr) {
                    DeferredPages* next = records->next;
                    heap::free(records);
                    records = next;
                }
                return false;
            }
            record->next = records;
            record->sequence = 0;
            record->cpus = 0;
            record->count = 0;
            records = record;
        }
    }

    DeferredPages* filling = records;
    for (uint64_t page = next_mapped_page(space, start, end); page < end;
         page = next_mapped_page(space, page + memory::kPageSize, end)) {
        uint64_t physical = 0;
        (void)unmap_page_locked(space, page, &physical);
        if (filling == nullptr) {
            // No other core holds the space: this one already dropped the
            // translation, or never had it.
            (void)memory::free_pages(physical, 1);
            continue;
        }
        if (filling->count == kDeferredPagesPerRecord) {
            filling = filling->next;
        }
        filling->pages[filling->count++] = physical;
    }

    uint32_t cpus = 0;
    const uint64_t sequence = finish_shootdown(space, cpus);
    if (sequence == 0) {
        while (records != nullptr) {
            DeferredPages* next = records->next;
            free_deferred_record(records);
            records = next;
        }
    } else if (records != nullptr) {
        ScopedShootdownLock guard;
        while (records != nullptr) {
            DeferredPages* next = records->next;
            records->sequence = sequence;
            records->cpus = cpus;
            records->next = g_deferred_pages;
            g_deferred_pages = records;
            records = next;
        }
    }
    return true;
}

// Room in the space's list for `extra` more entries, making the list on its
// first use. False when the heap has none or the list would pass kMaxRegions.
bool reserve_regions(vm::VmSpace& space, uint32_t extra) {
    region::List* list = space.regions;
    if (list == nullptr) {
        list = static_cast<region::List*>(heap::allocate(sizeof(region::List)));
        if (list == nullptr) {
            return false;
        }
        *list = region::List{nullptr, 0, 0};
        space.regions = list;
    }
    const uint64_t needed = static_cast<uint64_t>(list->count) + extra;
    if (needed <= list->capacity) {
        return true;
    }
    if (needed > vm::kMaxRegions) {
        return false;
    }
    uint64_t capacity = list->capacity == 0 ? kInitialRegionCapacity : list->capacity * 2ULL;
    while (capacity < needed) {
        capacity *= 2;
    }
    if (capacity > vm::kMaxRegions) {
        capacity = vm::kMaxRegions;
    }
    auto* entries = static_cast<region::Region*>(heap::allocate(capacity * sizeof(region::Region)));
    if (entries == nullptr) {
        return false;
    }
    if (list->count != 0) {
        memcpy(entries, list->entries, list->count * sizeof(region::Region));
    }
    if (list->entries != nullptr) {
        heap::free(list->entries);
    }
    list->entries = entries;
    list->capacity = static_cast<uint32_t>(capacity);
    return true;
}

void free_regions(vm::VmSpace& space) {
    if (space.regions == nullptr) {
        return;
    }
    if (space.regions->entries != nullptr) {
        heap::free(space.regions->entries);
    }
    heap::free(space.regions);
    space.regions = nullptr;
}

// What [start, end) holds besides regions: a section view, the stack's
// reserved range, or a page with an entry that no region covers (the image's,
// the stack's). 0 when nothing; otherwise an address past the first one, for
// region::find_gap to resume from.
uint64_t other_mapping(void* context, uint64_t start, uint64_t end) {
    const vm::VmSpace& space = *static_cast<const vm::VmSpace*>(context);
    for (const vm::VmSpace::SectionView& view : space.section_views) {
        if (view.section != nullptr && start < view.base_address + view.size_bytes &&
            end > view.base_address) {
            return view.base_address + view.size_bytes;
        }
    }
    if (end > vm::kUserStackGuardBottom && start < vm::kUserStackTop) {
        return vm::kUserStackTop;
    }
    const region::List& list = regions_of(space);
    for (uint64_t page = next_mapped_page(space, start, end); page < end;
         page = next_mapped_page(space, page + memory::kPageSize, end)) {
        if (region::find(list, page) < 0) {
            return page + memory::kPageSize;
        }
    }
    return 0;
}

bool region_overlaps(const vm::VmSpace& space, uint64_t start, uint64_t end) {
    return space.regions != nullptr && region::overlaps(*space.regions, start, end);
}

// A page-aligned range of user addresses below the stack's guard page.
bool region_range(uint64_t start, uint64_t size) {
    return size != 0 && (start & (memory::kPageSize - 1)) == 0 && (size & (memory::kPageSize - 1)) == 0 &&
           canonical_user_range(start, size);
}

bool valid_region_access(uint8_t access) {
    const uint8_t known = region::kRead | region::kWrite | region::kExecute;
    return (access & ~known) == 0 &&
           !((access & region::kWrite) != 0 && (access & region::kExecute) != 0);
}

uint64_t region_page_flags(uint8_t access) {
    uint64_t flags = vm::kPageUser;
    if ((access & region::kWrite) != 0) {
        flags |= vm::kPageWrite;
    }
    if ((access & region::kExecute) == 0) {
        flags |= vm::kPageNoExecute;
    }
    return flags;
}

// Moves the entry of `from`, which is mapped, to `to`, whose table exists:
// the page changes address and keeps its contents and its access.
void move_page(vm::VmSpace& space, uint64_t from, uint64_t to) {
    uint64_t* from_table = page_table_for(space, from, false, true);
    uint64_t* to_table = leaf_table(space, to);
    const uint64_t entry = from_table[pt_index(from)];
    from_table[pt_index(from)] = 0;
    note_user_unmap(space, from);
    to_table[pt_index(to)] = entry;
}

bool map_page_locked(vm::VmSpace& space, uint64_t virtual_address, uint64_t physical_address, uint64_t flags) {
    assert_space_held(space, "vm::map_page_locked");
    if (!g_ready || !canonical_user_address(virtual_address) ||
        (virtual_address & 0xfff) != 0 || (physical_address & 0xfff) != 0) {
        return false;
    }

    // NX is enforced at the leaf. Do not copy it into upper-level entries:
    // an upper-level NX bit would constrain every executable page in that
    // subtree when a later mapping needs different permissions.
    const uint64_t table_flags = (flags & ~(vm::kPageNoExecute | kRegionHidden)) | vm::kPageUser;
    uint64_t* pdpt = next_table(space.pml4_virtual, pml4_index(virtual_address), table_flags);
    if (pdpt == nullptr) {
        return false;
    }

    uint64_t* pd = next_table(pdpt, pdpt_index(virtual_address), table_flags);
    if (pd == nullptr) {
        return false;
    }

    uint64_t* pt = next_table(pd, pd_index(virtual_address), table_flags);
    if (pt == nullptr) {
        return false;
    }

    const uint64_t entry_index = pt_index(virtual_address);
    if ((pt[entry_index] & vm::kPagePresent) != 0) {
        return false;
    }

    pt[entry_index] = (physical_address & kPageMask) | flags | vm::kPagePresent;
    if ((read_page_table_root() & kPageMask) == space.pml4_physical) {
        invalidate_page(virtual_address);
    }
    return true;
}

bool unmap_page_locked(vm::VmSpace& space, uint64_t virtual_address, uint64_t* physical_address) {
    assert_space_held(space, "vm::unmap_page_locked");
    if (!g_ready || (virtual_address & 0xfff) != 0) {
        return false;
    }

    uint64_t* pt = page_table_for(space, virtual_address, false, true);
    if (pt == nullptr) {
        return false;
    }

    const uint64_t entry_index = pt_index(virtual_address);
    const uint64_t entry = pt[entry_index];
    if ((entry & vm::kPagePresent) == 0) {
        return false;
    }

    if (physical_address != nullptr) {
        *physical_address = entry & kPageMask;
    }
    pt[entry_index] = 0;
    note_user_unmap(space, virtual_address);
    return true;
}

bool ensure_user_stack_page_locked(vm::VmSpace& space, uint64_t address) {
    assert_space_held(space, "vm::ensure_user_stack_page_locked");
    memory::PageAllocation allocation = {};
    const uint64_t page = address & ~static_cast<uint64_t>(memory::kPageSize - 1);

    if (!g_ready || address < vm::kUserStackBottom || address >= vm::kUserStackTop) {
        return false;
    }
    if (page_table_for(space, page, true) != nullptr) {
        return true;
    }
    if (!memory::allocate_page(allocation)) {
        return false;
    }
    memset(allocation.virtual_address, 0, memory::kPageSize);
    if (!map_page_locked(space, page, allocation.physical_address, vm::kPageUser | vm::kPageWrite | vm::kPageNoExecute)) {
        (void)memory::free_allocation(allocation);
        return false;
    }
    return true;
}

bool fault_in_region_locked(vm::VmSpace& space, uint64_t address, bool write, bool execute) {
    assert_space_held(space, "vm::fault_in_region_locked");
    if (!g_ready || space.regions == nullptr || !canonical_user_address(address)) {
        return false;
    }
    const int32_t index = region::find(*space.regions, address);
    if (index < 0) {
        return false;
    }
    const uint8_t access = space.regions->entries[index].access;
    if (access == 0 || (write && (access & region::kWrite) == 0) ||
        (execute && (access & region::kExecute) == 0)) {
        return false;
    }
    const uint64_t page = address & ~static_cast<uint64_t>(memory::kPageSize - 1);
    if (page_table_for(space, page, false) != nullptr) {
        return true;
    }
    if (!space.regions->entries[index].anonymous) return false;
    memory::PageAllocation allocation = {};
    if (!memory::allocate_page(allocation)) {
        return false;
    }
    memset(allocation.virtual_address, 0, memory::kPageSize);
    if (!map_page_locked(space, page, allocation.physical_address, region_page_flags(access))) {
        (void)memory::free_allocation(allocation);
        return false;
    }
    return true;
}

vm::RegionStatus map_region_locked(vm::VmSpace& space, uint64_t& address, uint64_t size, uint8_t access,
                                   vm::RegionPlacement placement) {
    assert_space_held(space, "vm::map_region_locked");
    if (!g_ready || !valid_region_access(access) || size == 0 || (size & (memory::kPageSize - 1)) != 0) {
        return vm::RegionStatus::invalid;
    }
    uint64_t start = address;
    if (placement == vm::RegionPlacement::anywhere) {
        const bool hint_free = start != 0 && region_range(start, size) &&
                               !region_overlaps(space, start, start + size) &&
                               other_mapping(&space, start, start + size) == 0;
        if (!hint_free && !region::find_gap(regions_of(space), size, vm::kRegionBase, vm::kUserStackGuardBottom,
                                            other_mapping, &space, start)) {
            return vm::RegionStatus::no_memory;
        }
    } else {
        if (!region_range(start, size)) {
            return vm::RegionStatus::invalid;
        }
        const uint64_t end = start + size;
        if (placement == vm::RegionPlacement::exact) {
            if (region_overlaps(space, start, end) || other_mapping(&space, start, end) != 0) {
                return vm::RegionStatus::occupied;
            }
        } else if (other_mapping(&space, start, end) != 0) {
            return vm::RegionStatus::foreign;
        }
    }

    if (!reserve_regions(space, 2 * region::kMaxGrowth)) {
        return vm::RegionStatus::no_memory;
    }
    const uint64_t end = start + size;
    if (placement == vm::RegionPlacement::replace) {
        if (!release_mapped_pages(space, start, end)) {
            return vm::RegionStatus::no_memory;
        }
        (void)region::remove(*space.regions, start, end);
    }
    if (!region::insert(*space.regions, start, end, access)) {
        return vm::RegionStatus::no_memory;
    }
    address = start;
    return vm::RegionStatus::ok;
}

} // namespace

namespace vm {

/* Reason for the last map_section_view failure, to distinguish it from the
 * generic ENOMEM it returns: 1 invalid section, 2 grant, 3 no free slot,
 * 4 occupied range, 5 no free view slot, 6 map_page. */
uint32_t g_view_failure = 0;

void initialize(const boot::BootInfo& boot_info) {
    g_hhdm_offset = boot_info.hhdm_offset;
    g_kernel_pml4_physical = read_page_table_root() & kPageMask;
    g_kernel_mmio_base = 0;
    g_kernel_mmio_next = 0;
    g_kernel_mmio_limit = 0;
    g_ready = g_hhdm_offset != 0 && g_kernel_pml4_physical != 0;
    if (g_ready) {
        (void)reserve_kernel_mmio_window();
    }
}

bool ready() {
    return g_ready;
}

uint32_t last_view_failure() {
    return __atomic_load_n(&g_view_failure, __ATOMIC_RELAXED);
}


bool create_address_space(VmSpace& space) {
    if (!g_ready) {
        return false;
    }

    uint64_t pml4_physical = 0;
    uint64_t* pml4_virtual = allocate_table_page(pml4_physical);
    if (pml4_virtual == nullptr) {
        return false;
    }

    auto* kernel_pml4 = physical_to_virtual(g_kernel_pml4_physical);
    for (uint64_t index = kKernelPml4Start; index < 512; ++index) {
        pml4_virtual[index] = kernel_pml4[index];
    }

    space.pml4_physical = pml4_physical;
    space.pml4_virtual = pml4_virtual;
    space.next_section_base = kSectionViewBase;
    memset(space.section_views, 0, sizeof(space.section_views));
    space.regions = nullptr;
    space.image_end = 0;
    space.stale_cpus = 0;
    return true;
}

void randomize_section_base(VmSpace& space, uint64_t seed) {
    if (space.pml4_virtual == nullptr) {
        return;
    }

    const uint64_t offset = (seed % kSectionAslrWindowBytes) & ~(memory::kPageSize - 1);
    space.next_section_base = kSectionViewBase + offset;
}

ScopedSpaceLock::ScopedSpaceLock(const VmSpace& space) : lock_(space.lock), start_(0) {
    if (lock_ == nullptr) {
        return;
    }
    const uint64_t before = arch::read_timestamp_counter();
    const bool waited = sync::acquire(*lock_);
    const uint64_t now = arch::read_timestamp_counter();
    start_ = now;
    record_lock_acquire(g_space_lock_stats, waited, waited ? (now - before) : 0);
}

ScopedSpaceLock::~ScopedSpaceLock() {
    if (lock_ == nullptr) {
        return;
    }
    const uint64_t hold = arch::read_timestamp_counter() - start_;
    record_lock_release(g_space_lock_stats, hold);
    sync::release(*lock_);
}

void transfer_address_space(VmSpace& dst, VmSpace& src) {
    sync::SpinLock* const dst_lock = dst.lock;
    sync::SpinLock* const src_lock = src.lock;
    dst = src;
    dst.lock = dst_lock;
    memset(&src, 0, sizeof(src));
    src.lock = src_lock;
}

void report_space_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    report_lock_stats_line("space-lock", g_space_lock_stats, window_cycles, core_count, tsc_khz);
}

void report_tlb_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    report_lock_stats_line("tlb-lock", g_tlb_lock_stats, window_cycles, core_count, tsc_khz);
}

void destroy_address_space(VmSpace& space) {
    if (!g_ready || space.pml4_physical == 0 || space.pml4_virtual == nullptr) {
        return;
    }

    // Its process runs nowhere else by now, and the cores that ran it loaded
    // another space since. This core may still hold it (a process that reaps
    // itself, or exec replacing its own image): switch hardware CR3 back to
    // the kernel PML4 before freeing any page tables so a concurrent BKL-free
    // allocation on another core cannot zero the live PML4.
    const uint32_t self = arch::cpu_index();
    for (uint32_t cpu = 0; cpu < arch::kMaxCpus; ++cpu) {
        if (__atomic_load_n(&g_loaded_pml4[cpu], __ATOMIC_SEQ_CST) != space.pml4_physical) {
            continue;
        }
        if (cpu != self) {
            panic("vm: destroying an address space another core has loaded");
        }
        __atomic_store_n(&g_loaded_pml4[cpu], 0ULL, __ATOMIC_SEQ_CST);
    }
    if ((read_page_table_root() & kPageMask) == space.pml4_physical) {
        arch::load_page_table_root(g_kernel_pml4_physical);
    }

    for (size_t index = 0; index < kMaxSectionViews; ++index) {
        if (space.section_views[index].section != nullptr) {
            (void)unmap_section_view(space, space.section_views[index].base_address);
        }
    }

    ScopedSpaceLock guard(space);
    for (uint64_t index = 0; index < kKernelPml4Start; ++index) {
        const uint64_t entry = space.pml4_virtual[index];
        if ((entry & kPagePresent) == 0) {
            continue;
        }

        destroy_table(entry & kPageMask, 3);
        (void)memory::free_pages(entry & kPageMask, 1);
        space.pml4_virtual[index] = 0;
    }

    (void)memory::free_pages(space.pml4_physical, 1);
    space.pml4_physical = 0;
    space.pml4_virtual = nullptr;
    space.next_section_base = 0;
    memset(space.section_views, 0, sizeof(space.section_views));
    // The regions' pages went with the tables above; this is their list.
    free_regions(space);
    space.image_end = 0;
    space.stale_cpus = 0;
}

uint64_t resident_user_bytes(const VmSpace& space) {
    ScopedSpaceLock guard(space);
    if (!g_ready || space.pml4_virtual == nullptr) {
        return 0;
    }

    // Se cuenta recorriendo las tablas en vez de llevar un contador incremental.
    // Un contador habria que mantenerlo en map_page, unmap_page, el fork (que
    // copia tablas sin pasar por map_page), las vistas de seccion y el destroy:
    // cinco lugares donde desincronizarse. El recorrido no puede mentir, y solo
    // pasa por las entradas presentes, asi que cuesta proporcional a lo mapeado
    // y no al espacio de direcciones. Lo pide el administrador de tareas una vez
    // por proceso por refresco.
    uint64_t pages = 0;
    for (uint64_t pml4_slot = 0; pml4_slot < kKernelPml4Start; ++pml4_slot) {
        const uint64_t pml4e = space.pml4_virtual[pml4_slot];
        if ((pml4e & kPagePresent) == 0 || (pml4e & kPageUser) == 0) {
            continue;
        }

        const uint64_t* pdpt = physical_to_virtual(pml4e & kPageMask);
        if (pdpt == nullptr) {
            continue;
        }
        for (uint64_t pdpt_slot = 0; pdpt_slot < 512; ++pdpt_slot) {
            const uint64_t pdpte = pdpt[pdpt_slot];
            if ((pdpte & kPagePresent) == 0 || (pdpte & kPageUser) == 0) {
                continue;
            }

            const uint64_t* pd = physical_to_virtual(pdpte & kPageMask);
            if (pd == nullptr) {
                continue;
            }
            for (uint64_t pd_slot = 0; pd_slot < 512; ++pd_slot) {
                const uint64_t pde = pd[pd_slot];
                if ((pde & kPagePresent) == 0 || (pde & kPageUser) == 0) {
                    continue;
                }

                const uint64_t* pt = physical_to_virtual(pde & kPageMask);
                if (pt == nullptr) {
                    continue;
                }
                for (uint64_t pt_slot = 0; pt_slot < 512; ++pt_slot) {
                    const uint64_t pte = pt[pt_slot];
                    if ((pte & kPagePresent) != 0 && ((pte & kPageUser) != 0 || (pte & kRegionHidden) != 0)) {
                        pages += 1;
                    }
                }
            }
        }
    }

    return pages * kPageSizeBytes;
}

bool map_page(VmSpace& space, uint64_t virtual_address, uint64_t physical_address, uint64_t flags) {
    ScopedSpaceLock guard(space);
    return map_page_locked(space, virtual_address, physical_address, flags);
}

bool unmap_page(VmSpace& space, uint64_t virtual_address, uint64_t* physical_address) {
    ScopedSpaceLock guard(space);
    return unmap_page_locked(space, virtual_address, physical_address);
}

bool clone_address_space(const VmSpace& source, VmSpace& destination, const CloneOptions* options) {
    if (!g_ready) {
        return false;
    }

    struct CloneScratch {
        VmSpace clone;
        VmSpace::SectionView snapped_views[kMaxSectionViews];
    };
    auto* scratch = static_cast<CloneScratch*>(heap::allocate(sizeof(CloneScratch), alignof(CloneScratch)));
    if (scratch == nullptr) {
        return false;
    }
    memset(scratch, 0, sizeof(*scratch));

    const bool destination_ready = options != nullptr && options->destination_ready;
    bool (*const should_abort)(void*) = options != nullptr ? options->should_abort : nullptr;
    void (*const yield_point)(void*) = options != nullptr ? options->yield_point : nullptr;
    void* const cb_ctx = options != nullptr ? options->context : nullptr;

    VmSpace& target = destination_ready ? destination : scratch->clone;
    if (!destination_ready && !create_address_space(target)) {
        heap::free(scratch);
        return false;
    }

    auto in_snapped_views = [](const VmSpace::SectionView* views, size_t count, uint64_t address) -> bool {
        for (size_t i = 0; i < count; ++i) {
            const uint64_t base = views[i].base_address;
            if (address >= base && address - base < views[i].size_bytes) {
                return true;
            }
        }
        return false;
    };

    size_t snapped_count = 0;
    bool copy_ok = true;

    // Step 1: snapshot metadata, regions and retained section views under
    // source's address-space lock so private-page copying and section cloning
    // run in bounded batches without holding Rank::address_space across MBs.
    {
        ScopedSpaceLock source_guard(source);
        if (source.pml4_physical == 0 || source.pml4_virtual == nullptr) {
            copy_ok = false;
        } else {
            target.next_section_base = source.next_section_base;
            target.image_end = source.image_end;
            if (source.regions != nullptr && source.regions->count != 0) {
                if (!reserve_regions(target, source.regions->count)) {
                    copy_ok = false;
                } else {
                    memcpy(target.regions->entries, source.regions->entries,
                           source.regions->count * sizeof(region::Region));
                    target.regions->count = source.regions->count;
                }
            }
            if (copy_ok) {
                for (const VmSpace::SectionView& view : source.section_views) {
                    if (view.section == nullptr) {
                        continue;
                    }
                    object::retain(&view.section->header);
                    scratch->snapped_views[snapped_count++] = view;
                }
            }
        }
    }

    // Step 2: copy present private (non-section) user pages in 16-page batches,
    // releasing source's space lock and opening an interrupt window between
    // batches so timer ticks, IRQs, TLB shootdowns and kills never stall.
    constexpr uint64_t kEndPageCursor = kKernelPml4Start << 27;
    constexpr size_t kCloneBatchPages = 16;
    constexpr size_t kScanBatchLimit = 4096;
    uint64_t page_cursor = 0;
    while (copy_ok && page_cursor < kEndPageCursor) {
        if (should_abort != nullptr && should_abort(cb_ctx)) {
            copy_ok = false;
            break;
        }
        {
            ScopedSpaceLock source_guard(source);
            if (source.pml4_physical == 0 || source.pml4_virtual == nullptr) {
                copy_ok = false;
                break;
            }
            size_t copied_in_batch = 0;
            size_t scanned_in_batch = 0;
            while (copy_ok && page_cursor < kEndPageCursor &&
                   copied_in_batch < kCloneBatchPages && scanned_in_batch < kScanBatchLimit) {
                const uint64_t pml4_slot = (page_cursor >> 27) & 0x1ffu;
                const uint64_t pml4e = source.pml4_virtual[pml4_slot];
                if ((pml4e & kPagePresent) == 0 || (pml4e & kPageUser) == 0) {
                    page_cursor = (pml4_slot + 1u) << 27;
                    continue;
                }
                uint64_t* pdpt = physical_to_virtual(pml4e & kPageMask);
                if (pdpt == nullptr) {
                    copy_ok = false;
                    break;
                }
                const uint64_t pdpt_slot = (page_cursor >> 18) & 0x1ffu;
                const uint64_t pdpte = pdpt[pdpt_slot];
                if ((pdpte & kPagePresent) == 0 || (pdpte & kPageUser) == 0) {
                    page_cursor = (page_cursor + (1ull << 18)) & ~((1ull << 18) - 1ull);
                    continue;
                }
                uint64_t* pd = physical_to_virtual(pdpte & kPageMask);
                if (pd == nullptr) {
                    copy_ok = false;
                    break;
                }
                const uint64_t pd_slot = (page_cursor >> 9) & 0x1ffu;
                const uint64_t pde = pd[pd_slot];
                if ((pde & kPagePresent) == 0 || (pde & kPageUser) == 0) {
                    page_cursor = (page_cursor + (1ull << 9)) & ~((1ull << 9) - 1ull);
                    continue;
                }
                uint64_t* pt = physical_to_virtual(pde & kPageMask);
                if (pt == nullptr) {
                    copy_ok = false;
                    break;
                }
                const uint64_t pt_slot = page_cursor & 0x1ffu;
                const uint64_t pte = pt[pt_slot];
                ++page_cursor;
                ++scanned_in_batch;
                if ((pte & kPagePresent) == 0 || ((pte & kPageUser) == 0 && (pte & kRegionHidden) == 0)) {
                    continue;
                }
                const uint64_t virtual_address =
                    sign_extend_48((pml4_slot << 39) | (pdpt_slot << 30) | (pd_slot << 21) | (pt_slot << 12));
                if (section_view_for_address(source, virtual_address) != nullptr ||
                    in_snapped_views(scratch->snapped_views, snapped_count, virtual_address)) {
                    continue;
                }
                memory::PageAllocation page = {};
                if (!memory::allocate_page(page)) {
                    copy_ok = false;
                    break;
                }
                const uint64_t source_physical = pte & kPageMask;
                uint64_t flags = pte & (kPageUser | kRegionHidden);
                if ((pte & kPageWrite) != 0) {
                    flags |= kPageWrite;
                }
                if ((pte & kPageNoExecute) != 0) {
                    flags |= kPageNoExecute;
                }
                memcpy(page.virtual_address, physical_to_virtual(source_physical), memory::kPageSize);
                if (!map_page_locked(target, virtual_address, page.physical_address, flags)) {
                    (void)memory::free_allocation(page);
                    copy_ok = false;
                    break;
                }
                ++copied_in_batch;
            }
        }
        if (copy_ok && page_cursor < kEndPageCursor && yield_point != nullptr) {
            yield_point(cb_ctx);
        }
    }

    // Step 3: map shared section views and clone private section views.
    for (size_t i = 0; copy_ok && i < snapped_count; ++i) {
        if (should_abort != nullptr && should_abort(cb_ctx)) {
            copy_ok = false;
            break;
        }
        const VmSpace::SectionView& view = scratch->snapped_views[i];
        uint64_t base_address = view.base_address;
        bool mapped = false;
        if (view.share_on_fork != 0) {
            mapped = map_section_view(target, *view.section, view.access_mask, view.max_access, base_address, true);
        } else {
            object::SectionObject* cloned_section =
                object::clone_section(*view.section, should_abort, yield_point, cb_ctx);
            if (cloned_section != nullptr) {
                mapped = map_section_view(target, *cloned_section, view.access_mask, view.max_access, base_address, false);
                if (!mapped) {
                    object::Header* header = &cloned_section->header;
                    object::release(header);
                }
            }
        }
        if (!mapped) {
            copy_ok = false;
            break;
        }
        if (yield_point != nullptr) {
            yield_point(cb_ctx);
        }
    }

    // Hand retained source sections back to the caller if deferred release was
    // requested; otherwise release them now.
    size_t deferred_out = 0;
    const bool defer_releases =
        options != nullptr && options->deferred_releases != nullptr &&
        options->deferred_release_count != nullptr &&
        options->deferred_release_capacity >= snapped_count;
    for (size_t i = 0; i < snapped_count; ++i) {
        object::Header* header = &scratch->snapped_views[i].section->header;
        if (defer_releases) {
            options->deferred_releases[deferred_out++] = header;
        } else {
            object::release(header);
        }
    }
    if (options != nullptr && options->deferred_release_count != nullptr) {
        *options->deferred_release_count = deferred_out;
    }

    if (!destination_ready) {
        if (!copy_ok) {
            destroy_address_space(scratch->clone);
        } else {
            transfer_address_space(destination, scratch->clone);
        }
    }
    heap::free(scratch);
    return copy_ok;
}

bool map_section_view(VmSpace& space, object::SectionObject& section, uint32_t access_mask, uint32_t max_access,
                      uint64_t& base_address, bool share_on_fork) {
    bool rollback_release = false;
    uint32_t rollback_cpus = 0;
    uint64_t rollback_seq = 0;
    {
        ScopedSpaceLock guard(space);
        __atomic_store_n(&g_view_failure, 1u, __ATOMIC_RELAXED);
        if (!g_ready || !section.in_use || section.page_count == 0 || section.physical_pages == nullptr) {
            return false;
        }

        if ((access_mask & section.access_mask) != access_mask || (access_mask & max_access) != access_mask) {
            __atomic_store_n(&g_view_failure, 2u, __ATOMIC_RELAXED);
            return false;
        }

        const bool wants_execute = (access_mask & object::access_execute) != 0;
        if (wants_execute && (access_mask & object::access_write) != 0) {
            return false;
        }

        const uint64_t view_size = section.size_bytes;
        if (view_size == 0) {
            return false;
        }

        if (base_address == 0) {
            if (!choose_section_view_base(space, view_size, base_address)) {
                __atomic_store_n(&g_view_failure, 3u, __ATOMIC_RELAXED);
                return false;
            }
        } else if (!user_range_is_free(space, base_address, view_size)) {
            __atomic_store_n(&g_view_failure, 4u, __ATOMIC_RELAXED);
            return false;
        }

        VmSpace::SectionView* view = find_free_section_view(space);
        if (view == nullptr) {
            __atomic_store_n(&g_view_failure, 5u, __ATOMIC_RELAXED);
            return false;
        }

        uint64_t page_flags = kPageUser;
        if ((access_mask & object::access_write) != 0) {
            page_flags |= kPageWrite;
        }
        if (!wants_execute) {
            page_flags |= kPageNoExecute;
        }
        if (section.uncached != 0) {
            page_flags |= kPageCacheDisable | kPageWriteThrough;
        }

        for (uint64_t page_index = 0; page_index < section.page_count; ++page_index) {
            if (section.external_memory != 0 && section.physical_pages[page_index] == 0) {
                continue;
            }
            const uint64_t virtual_address = base_address + (page_index * memory::kPageSize);
            if (!map_page_locked(space, virtual_address, section.physical_pages[page_index], page_flags)) {
                __atomic_store_n(&g_view_failure, 6u, __ATOMIC_RELAXED);
                for (uint64_t rollback = 0; rollback < page_index; ++rollback) {
                    if (section.external_memory != 0 && section.physical_pages[rollback] == 0) {
                        continue;
                    }
                    (void)unmap_page_locked(space, base_address + (rollback * memory::kPageSize), nullptr);
                }
                object::retain(&section.header);
                rollback_seq = finish_shootdown(space, rollback_cpus);
                rollback_release = true;
                break;
            }
        }

        if (!rollback_release) {
            object::retain(&section.header);
            view->base_address = base_address;
            view->size_bytes = view_size;
            view->section = &section;
            view->access_mask = access_mask;
            view->share_on_fork = share_on_fork ? 1u : 0u;
            view->max_access = static_cast<uint8_t>(max_access & section.access_mask & kViewAccessBits);
            view->reserved1 = 0;
            if (base_address + view_size > space.next_section_base) {
                space.next_section_base = base_address + view_size;
            }
            return true;
        }
    }
    release_section_after_shootdown(section, rollback_cpus, rollback_seq);
    return false;
}

ViewProtect protect_section_view(VmSpace& space, uint64_t base_address, uint32_t access_mask) {
    ScopedSpaceLock guard(space);
    VmSpace::SectionView* view = find_section_view(space, base_address);
    if (!g_ready || view == nullptr) {
        return ViewProtect::not_a_view;
    }
    if (access_mask == 0 || (access_mask & ~kViewAccessBits) != 0 ||
        ((access_mask & object::access_execute) != 0 && (access_mask & object::access_write) != 0)) {
        return ViewProtect::invalid;
    }
    if ((access_mask & view->max_access) != access_mask) {
        return ViewProtect::denied;
    }

    uint64_t page_flags = kPageUser;
    if ((access_mask & object::access_write) != 0) {
        page_flags |= kPageWrite;
    }
    if ((access_mask & object::access_execute) == 0) {
        page_flags |= kPageNoExecute;
    }
    if (view->section != nullptr && view->section->uncached != 0) {
        page_flags |= kPageCacheDisable | kPageWriteThrough;
    }
    const uint64_t page_count = view->size_bytes / memory::kPageSize;
    for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
        const uint64_t page = view->base_address + (page_index * memory::kPageSize);
        uint64_t* table = leaf_table(space, page);
        if (table == nullptr) {
            continue;
        }
        uint64_t& entry = table[pt_index(page)];
        if ((entry & kPagePresent) == 0) {
            continue; // keep excluded MMIO pages unmapped
        }
        entry = (entry & kPageMask) | page_flags | kPagePresent;
        note_user_unmap(space, page);
    }
    uint32_t cpus = 0;
    (void)finish_shootdown(space, cpus);
    view->access_mask = access_mask;
    return ViewProtect::ok;
}

FixedRange classify_fixed_range(const VmSpace& space, uint64_t base_address, uint64_t size) {
    ScopedSpaceLock guard(space);
    if (!canonical_user_range(base_address, size)) {
        return FixedRange::outside;
    }
    return user_range_is_free(space, base_address, size) ? FixedRange::free : FixedRange::occupied;
}

UnmapViewStatus unmap_section_view_ex(VmSpace& space, uint64_t base_address, bool allow_file_backed) {
    object::SectionObject* released_section = nullptr;
    uint32_t cpus = 0;
    uint64_t sequence = 0;
    {
        ScopedSpaceLock guard(space);
        VmSpace::SectionView* view = find_section_view(space, base_address);
        if (view == nullptr) {
            return UnmapViewStatus::not_found;
        }
        if (!allow_file_backed && view->section != nullptr && view->section->file_backed != 0) {
            return UnmapViewStatus::needs_bkl;
        }

        const uint64_t page_count = view->size_bytes / memory::kPageSize;
        for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
            (void)unmap_page_locked(space, view->base_address + (page_index * memory::kPageSize), nullptr);
        }

        released_section = view->section;
        sequence = finish_shootdown(space, cpus);
        memset(view, 0, sizeof(*view));
    }

    reclaim_deferred_views();
    if (released_section != nullptr) {
        release_section_after_shootdown(*released_section, cpus, sequence);
    }
    return UnmapViewStatus::ok;
}

bool unmap_section_view(VmSpace& space, uint64_t base_address) {
    return unmap_section_view_ex(space, base_address, true) == UnmapViewStatus::ok;
}

bool map_kernel_pages(const uint64_t* physical_pages, uint64_t page_count, uint64_t flags, void** virtual_base) {
    if (!g_ready || g_kernel_mmio_base == 0 || virtual_base == nullptr || physical_pages == nullptr || page_count == 0) {
        return false;
    }

    const uint64_t total_bytes = align_up(page_count * memory::kPageSize, memory::kPageSize);
    const uint64_t mapping_base = align_up(g_kernel_mmio_next, memory::kPageSize);
    if (mapping_base < g_kernel_mmio_base ||
        mapping_base + total_bytes < mapping_base ||
        mapping_base + total_bytes > g_kernel_mmio_limit) {
        return false;
    }

    uint64_t mapped_pages = 0;
    for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
        if ((physical_pages[page_index] & (memory::kPageSize - 1)) != 0 ||
            !map_kernel_page(
                mapping_base + (page_index * memory::kPageSize),
                physical_pages[page_index],
                (flags | vm::kPageWrite | vm::kPageNoExecute) & ~vm::kPageUser)) {
            for (uint64_t rollback = 0; rollback < mapped_pages; ++rollback) {
                (void)unmap_kernel_page(mapping_base + (rollback * memory::kPageSize));
            }
            return false;
        }
        mapped_pages += 1;
    }

    g_kernel_mmio_next = mapping_base + total_bytes;
    *virtual_base = reinterpret_cast<void*>(mapping_base);
    return true;
}

bool unmap_kernel_pages(void* virtual_base, uint64_t page_count) {
    if (!g_ready || virtual_base == nullptr || page_count == 0) {
        return false;
    }

    const uint64_t mapping_base = reinterpret_cast<uint64_t>(virtual_base);
    if ((mapping_base & (memory::kPageSize - 1)) != 0) {
        return false;
    }

    bool unmapped_any = false;
    for (uint64_t page_index = 0; page_index < page_count; ++page_index) {
        unmapped_any = unmap_kernel_page(mapping_base + (page_index * memory::kPageSize)) || unmapped_any;
    }
    if (unmapped_any) {
        // One wait for the whole range: once it returns, no core can still
        // reach these pages, and the caller may give them back.
        vm::wait_for_kernel_tlb();
    }
    return unmapped_any;
}

bool map_kernel_device_memory(uint64_t physical_base, size_t size, uint64_t flags, void** virtual_base) {
    if (!g_ready || g_kernel_mmio_base == 0 || virtual_base == nullptr || size == 0) {
        return false;
    }

    const uint64_t aligned_physical = physical_base & kPageMask;
    const uint64_t intra_page_offset = physical_base - aligned_physical;
    const uint64_t total_bytes = align_up(intra_page_offset + static_cast<uint64_t>(size), memory::kPageSize);
    const uint64_t mapping_base = align_up(g_kernel_mmio_next, memory::kPageSize);

    if (mapping_base < g_kernel_mmio_base ||
        mapping_base + total_bytes < mapping_base ||
        mapping_base + total_bytes > g_kernel_mmio_limit) {
        return false;
    }

    uint64_t mapped_bytes = 0;
    for (uint64_t offset = 0; offset < total_bytes; offset += memory::kPageSize) {
        if (!map_kernel_page(
                mapping_base + offset,
                aligned_physical + offset,
                (flags | vm::kPageWrite | vm::kPageNoExecute) & ~vm::kPageUser)) {
            for (uint64_t rollback = 0; rollback < mapped_bytes; rollback += memory::kPageSize) {
                (void)unmap_kernel_page(mapping_base + rollback);
            }
            return false;
        }
        mapped_bytes += memory::kPageSize;
    }

    g_kernel_mmio_next = mapping_base + total_bytes;
    *virtual_base = reinterpret_cast<void*>(mapping_base + intra_page_offset);
    return true;
}

bool map_kernel_mmio(uint64_t physical_base, size_t size, uint64_t flags, void** virtual_base) {
    // Registros de dispositivo: siempre sin cachear.
    return map_kernel_device_memory(
        physical_base, size, flags | vm::kPageCacheDisable, virtual_base);
}

namespace {

// The windows map_device_registers() handed out, to give them back.
struct KeptWindow {
    uint64_t physical;  // page aligned
    uint64_t bytes;     // whole pages
    uint64_t flags;
    uint64_t virtual_base;
};
constexpr size_t kMaxKeptWindows = 64;
KeptWindow g_kept_windows[kMaxKeptWindows] = {};
size_t g_kept_window_count = 0;

} // namespace

bool map_device_registers(uint64_t physical_base, size_t size, uint64_t flags, void** virtual_base) {
    if (virtual_base == nullptr || size == 0) {
        return false;
    }
    const uint64_t effective_flags = flags | vm::kPageCacheDisable;
    const uint64_t aligned_physical = physical_base & kPageMask;
    const uint64_t end = align_up(physical_base + static_cast<uint64_t>(size), memory::kPageSize);
    for (size_t index = 0; index < g_kept_window_count; ++index) {
        const KeptWindow& window = g_kept_windows[index];
        if (window.flags == effective_flags && aligned_physical >= window.physical &&
            end <= window.physical + window.bytes) {
            *virtual_base = reinterpret_cast<void*>(window.virtual_base + (physical_base - window.physical));
            return true;
        }
    }
    if (!map_kernel_mmio(physical_base, size, flags, virtual_base)) {
        return false;
    }
    if (g_kept_window_count < kMaxKeptWindows) {
        // Remembered from its page boundary, whatever offset the caller asked.
        const uint64_t window_base = reinterpret_cast<uint64_t>(*virtual_base) - (physical_base - aligned_physical);
        g_kept_windows[g_kept_window_count++] = {aligned_physical, end - aligned_physical, effective_flags, window_base};
    } else {
        console::printf("vm: device register windows full; %llx mapped without being kept\n", physical_base);
    }
    return true;
}

bool kernel_page_cache_flags(uint64_t virtual_address, uint64_t& flags) {
    if (!g_ready) {
        return false;
    }

    uint64_t* table = vm::physical_to_virtual(g_kernel_pml4_physical);
    if (table == nullptr) {
        return false;
    }

    for (int level = 3; level >= 0; --level) {
        const uint64_t index = (virtual_address >> (12 + (level * 9))) & 0x1FFull;
        const uint64_t entry = table[index];
        if ((entry & vm::kPagePresent) == 0) {
            return false;
        }

        // Una entrada intermedia con PS prendido ya ES la hoja: es una pagina
        // grande. Ahi PWT y PCD estan en el mismo lugar pero el bit PAT es el
        // 12, no el 7 (que es justamente el PS). Hay que traducirlo al encoding
        // de una pagina de 4 KiB, que es lo que devuelve esta funcion.
        // Confundirlos hace leer PS como PAT y elegir el tipo de memoria
        // equivocado -- el framebuffer de Limine viene mapeado asi.
        const bool large_page = level > 0 && (entry & (1ull << 7)) != 0;
        if (large_page || level == 0) {
            uint64_t cache_bits = entry & (vm::kPageWriteThrough | vm::kPageCacheDisable);
            const uint64_t pat_bit = large_page ? (1ull << 12) : vm::kPagePat;
            if ((entry & pat_bit) != 0) {
                cache_bits |= vm::kPagePat;
            }
            flags = cache_bits;
            return true;
        }

        table = vm::physical_to_virtual(entry & kPageMask);
        if (table == nullptr) {
            return false;
        }
    }
    return false;
}

bool write_combining_page_flags(uint64_t& flags) {
    if (!g_ready) {
        return false;
    }

    // Which IA32_PAT index is set up as write-combining is the boot loader's
    // choice, so it is looked up rather than assumed. Limine 10 programs WC in
    // entry 5 and, under QEMU, maps the framebuffer through it; what a given
    // machine's mapping really gets is the `framebuffer: cache` boot log line
    // (FB2, docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md), not this comment.
    constexpr uint32_t kMsrPat = 0x277u;
    const uint64_t pat = arch::read_msr(kMsrPat);

    constexpr uint64_t kMemoryTypeWriteCombining = 0x01;
    for (uint64_t index = 0; index < 8; ++index) {
        if (((pat >> (index * 8)) & 0xFFull) != kMemoryTypeWriteCombining) {
            continue;
        }
        uint64_t cache_bits = 0;
        if ((index & 1u) != 0) {
            cache_bits |= vm::kPageWriteThrough;
        }
        if ((index & 2u) != 0) {
            cache_bits |= vm::kPageCacheDisable;
        }
        if ((index & 4u) != 0) {
            cache_bits |= vm::kPagePat;
        }
        flags = cache_bits;
        return true;
    }
    return false;
}

uint64_t current_pml4() {
    return g_kernel_pml4_physical;
}

uint64_t hhdm_offset() {
    return g_hhdm_offset;
}

uint64_t* physical_to_virtual(uint64_t physical_address) {
    return reinterpret_cast<uint64_t*>(physical_address + g_hhdm_offset);
}

/* Agrega permisos a una pagina de usuario ya mapeada. Devuelve false si no lo
 * esta. Existe para los ELF donde dos PT_LOAD comparten una pagina: la pagina
 * tiene que quedar con la union de los permisos de los dos. */
bool add_user_page_flags(VmSpace& space, uint64_t address, uint64_t flags) {
    ScopedSpaceLock guard(space);
    const uint64_t page = address & ~static_cast<uint64_t>(memory::kPageSize - 1);
    uint64_t* table = page_table_for(space, page, false);

    if (table == nullptr) {
        return false;
    }
    if ((flags & kPageNoExecute) == 0) {
        table[pt_index(page)] &= ~static_cast<uint64_t>(kPageNoExecute);
    }
    table[pt_index(page)] |= (flags & (kPageWrite | kPageUser | kPageNoExecute));
    if ((read_page_table_root() & kPageMask) == space.pml4_physical) {
        invalidate_page(page);
    }
    return true;
}

bool retarget_kernel_page(void* virtual_address, uint64_t physical_address, uint64_t flags) {
    const uint64_t address = reinterpret_cast<uint64_t>(virtual_address);
    const bool unmapped = unmap_kernel_page(address);
    if (unmapped) {
        wait_for_kernel_tlb();
    }
    return unmapped &&
        map_kernel_page(address, physical_address,
                        (flags | vm::kPageWrite | vm::kPageNoExecute) & ~vm::kPageUser);
}

void sync_kernel_tlb() {
    const uint32_t cpu = arch::cpu_index();
    const uint64_t generation = __atomic_load_n(&g_kernel_tlb_generation, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_kernel_tlb_synced[cpu], __ATOMIC_RELAXED) == generation) {
        return;
    }
    arch::flush_tlb();
    __atomic_store_n(&g_kernel_tlb_synced[cpu], generation, __ATOMIC_RELEASE);
}

uint64_t kernel_tlb_generation() {
    return __atomic_load_n(&g_kernel_tlb_generation, __ATOMIC_SEQ_CST);
}

bool kernel_tlb_behind(uint32_t cpu, uint64_t generation) {
    return cpu < arch::kMaxCpus && smp::inside_kernel(cpu) &&
        __atomic_load_n(&g_kernel_tlb_synced[cpu], __ATOMIC_ACQUIRE) < generation;
}

void wait_for_kernel_tlb() {
    // The cores waited on run their entry to completion, and none of them
    // may be waiting for a lock this core holds: the kernel lock does not
    // count (a core spinning for it is outside), any other one would.
    const uint32_t held = lock_rank::held_here() & ~lock_rank::bit(lock_rank::Rank::kernel);
    if (held != 0) {
        panic("vm: a kernel unmap waits for the TLB with a lock held");
    }
    const uint32_t self = arch::cpu_index();
    const uint64_t generation = kernel_tlb_generation();
    for (uint32_t cpu = 0; cpu < arch::kMaxCpus; ++cpu) {
        if (cpu == self) {
            continue;
        }
        while (kernel_tlb_behind(cpu, generation)) {
            arch::lock_spin_hint();
        }
    }
}

void load_address_space(const VmSpace& space) {
    const uint32_t cpu = arch::cpu_index();
    __atomic_store_n(&g_loaded_pml4[cpu], space.pml4_physical, __ATOMIC_SEQ_CST);
    if ((read_page_table_root() & kPageMask) == space.pml4_physical) {
        return;
    }
    // Capture the shootdown request BEFORE reloading CR3 so a shootdown issued
    // concurrently during the reload is never swallowed as already flushed.
    const uint64_t requested = __atomic_load_n(&g_flush_requested[cpu], __ATOMIC_ACQUIRE);
    arch::load_page_table_root(space.pml4_physical);
    __atomic_store_n(&g_flush_done[cpu], requested, __ATOMIC_RELEASE);
}

void sync_user_tlb() {
    const uint32_t cpu = arch::cpu_index();
    const uint64_t requested = __atomic_load_n(&g_flush_requested[cpu], __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&g_flush_done[cpu], __ATOMIC_RELAXED) == requested) {
        return;
    }
    arch::load_page_table_root(read_page_table_root());
    __atomic_store_n(&g_flush_done[cpu], requested, __ATOMIC_RELEASE);
}

void reclaim_deferred_views() {
    // Releasing a file-backed section calls vfs::release(), which requires
    // storage to be free and serialized. Leave file-backed entries for a later
    // reclaim when called without the BKL or while another core owns storage.
    const bool can_release_file_backed =
        (smp::scheduling_count() <= 1 || smp::kernel_locked_here()) && !block::storage_busy();

    struct ReadySection {
        object::SectionObject* section;
        uint32_t refs;
    };
    constexpr size_t kBatch = 32;

    for (;;) {
        DeferredPages* ready_pages = nullptr;
        ReadySection ready_sections[kBatch] = {};
        size_t ready_section_count = 0;
        bool more_sections = false;

        {
            ScopedShootdownLock guard;
            DeferredPages** pages_link = &g_deferred_pages;
            while (*pages_link != nullptr) {
                DeferredPages* const record = *pages_link;
                if (!flushed_since(record->cpus, record->sequence)) {
                    pages_link = &record->next;
                    continue;
                }
                *pages_link = record->next;
                record->next = ready_pages;
                ready_pages = record;
            }

            object::SectionObject** link = &g_deferred_views;
            while (*link != nullptr) {
                object::SectionObject* const section = *link;
                if ((section->file_backed != 0 && !can_release_file_backed) ||
                    !flushed_since(section->deferred_cpus, section->deferred_sequence)) {
                    link = &section->deferred_next;
                    continue;
                }
                if (ready_section_count >= kBatch) {
                    more_sections = true;
                    break;
                }
                *link = section->deferred_next;
                ready_sections[ready_section_count++] = {section, section->deferred_refs};
                section->deferred_next = nullptr;
                section->deferred_refs = 0;
                section->deferred_cpus = 0;
                section->deferred_sequence = 0;
            }
        }

        const bool any = ready_pages != nullptr || ready_section_count != 0;
        while (ready_pages != nullptr) {
            DeferredPages* next = ready_pages->next;
            free_deferred_record(ready_pages);
            ready_pages = next;
        }
        for (size_t i = 0; i < ready_section_count; ++i) {
            uint32_t refs = ready_sections[i].refs;
            while (refs-- > 0) {
                object::Header* header = &ready_sections[i].section->header;
                object::release(header);
            }
        }
        if (!more_sections || !any) {
            break;
        }
    }
}

bool ensure_user_stack_page(VmSpace& space, uint64_t address) {
    ScopedSpaceLock guard(space);
    return ensure_user_stack_page_locked(space, address);
}

bool is_user_range_accessible_locked(const VmSpace& space, uint64_t virtual_address, size_t size, bool require_write) {
    assert_space_held(space, "vm::is_user_range_accessible_locked");
    if (size == 0) {
        return true;
    }
    if (space.pml4_virtual == nullptr) {
        return false;
    }

    const uint64_t last = virtual_address + static_cast<uint64_t>(size - 1);
    if (last < virtual_address) {
        return false;
    }

    uint64_t page = virtual_address & ~static_cast<uint64_t>(memory::kPageSize - 1);
    const uint64_t last_page = last & ~static_cast<uint64_t>(memory::kPageSize - 1);
    while (page <= last_page) {
        if (page_table_for(space, page, require_write) == nullptr) {
            VmSpace& writable = const_cast<VmSpace&>(space);
            const bool made = (page >= kUserStackBottom && page < kUserStackTop)
                ? ensure_user_stack_page_locked(writable, page)
                : fault_in_region_locked(writable, page, require_write, false);
            if (!made) {
                return false;
            }
        }
        if (page == last_page) {
            break;
        }
        page += memory::kPageSize;
    }
    return true;
}

bool is_user_range_accessible(const VmSpace& space, uint64_t virtual_address, size_t size, bool require_write) {
    if (size == 0) {
        return true;
    }
    ScopedSpaceLock guard(space);
    return is_user_range_accessible_locked(space, virtual_address, size, require_write);
}

RegionStatus map_region(VmSpace& space, uint64_t& address, uint64_t size, uint8_t access,
                        RegionPlacement placement) {
    ScopedSpaceLock guard(space);
    return map_region_locked(space, address, size, access, placement);
}

RegionStatus protect_regions(VmSpace& space, uint64_t address, uint64_t size, uint8_t access) {
    ScopedSpaceLock guard(space);
    if (!g_ready || !region_range(address, size) || !valid_region_access(access)) return RegionStatus::invalid;
    const uint64_t end = address + size;
    if (!region::covers(regions_of(space), address, end)) return RegionStatus::not_mapped;
    if (loaded_on_another_core(space)) return RegionStatus::no_memory;
    if (!reserve_regions(space, 2) || !region::protect(*space.regions, address, end, access))
        return RegionStatus::no_memory;
    for (uint64_t page = next_mapped_page(space, address, end); page < end;
         page = next_mapped_page(space, page + memory::kPageSize, end)) {
        uint64_t* table = leaf_table(space, page);
        uint64_t& entry = table[pt_index(page)];
        const uint64_t flags = access ? region_page_flags(access) : kRegionHidden | kPageNoExecute;
        entry = (entry & kPageMask) | flags | kPagePresent;
        note_user_unmap(space, page);
    }
    uint32_t cpus = 0;
    (void)finish_shootdown(space, cpus);
    return RegionStatus::ok;
}

RegionStatus map_private_file(VmSpace& space, uint64_t& address, uint64_t size, uint8_t access,
                              RegionPlacement placement, RegionReader reader, void* context,
                              uint64_t file_size, uint64_t offset) {
    if (!reader || !valid_region_access(access) || !size || (size & (memory::kPageSize - 1)) ||
        (offset & (memory::kPageSize - 1))) return RegionStatus::invalid;
    uint64_t target = address;
    {
        ScopedSpaceLock guard(space);
        if (placement == RegionPlacement::anywhere) {
            const bool free_hint = region_range(target, size) &&
                !region_overlaps(space, target, target + size) && other_mapping(&space, target, target + size) == 0;
            if (!free_hint && !region::find_gap(regions_of(space), size, kRegionBase, kUserStackGuardBottom,
                                               other_mapping, &space, target)) return RegionStatus::no_memory;
        } else if (!region_range(target, size)) return RegionStatus::invalid;
        if (placement == RegionPlacement::exact &&
            (region_overlaps(space, target, target + size) || other_mapping(&space, target, target + size)))
            return RegionStatus::occupied;
        if (placement == RegionPlacement::replace && other_mapping(&space, target, target + size))
            return RegionStatus::foreign;
        if (!reserve_regions(space, 4)) return RegionStatus::no_memory;
    }
    const uint64_t available = offset < file_size ? file_size - offset : 0;
    const uint64_t bytes = available < size ? available : size;
    const size_t pages = (bytes + memory::kPageSize - 1) / memory::kPageSize;
    auto* backing = pages ? static_cast<uint64_t*>(heap::allocate(pages * sizeof(uint64_t))) : nullptr;
    if (pages && !backing) return RegionStatus::no_memory;
    size_t allocated = 0;
    RegionStatus status = RegionStatus::ok;
    // Stage physical pages without holding space.lock across disk reads.
    for (size_t index = 0; index < pages; ++index) {
        memory::PageAllocation page{};
        if (!memory::allocate_page(page)) { status = RegionStatus::no_memory; break; }
        backing[allocated++] = page.physical_address;
        memset(page.virtual_address, 0, memory::kPageSize);
        const uint64_t done = index * memory::kPageSize;
        const size_t chunk = bytes - done < memory::kPageSize ? bytes - done : memory::kPageSize;
        if (!reader(context, offset + done, page.virtual_address, chunk)) {
            status = RegionStatus::io_error; break;
        }
        ScopedSpaceLock guard(space);
        if (!leaf_table(space, target + done)) { status = RegionStatus::no_memory; break; }
    }
    if (status == RegionStatus::ok) {
        ScopedSpaceLock guard(space);
        status = map_region_locked(space, target, size, access,
                                   placement == RegionPlacement::replace ? placement : RegionPlacement::exact);
        if (status == RegionStatus::ok) {
            for (size_t index = 0; index < pages; ++index) {
                const uint64_t page = target + index * memory::kPageSize;
                uint64_t* table = leaf_table(space, page);
                table[pt_index(page)] = backing[index] | kPagePresent |
                    (access ? region_page_flags(access) : kRegionHidden | kPageNoExecute);
                note_user_unmap(space, page);
            }
            uint32_t cpus = 0;
            (void)finish_shootdown(space, cpus);
            (void)region::remove(*space.regions, target, target + size);
            (void)region::insert(*space.regions, target, target + size, access, false);
            address = target;
        }
    }
    if (status != RegionStatus::ok) {
        for (size_t index = 0; index < allocated; ++index) (void)memory::free_pages(backing[index], 1);
    }
    if (backing) heap::free(backing);
    return status;
}

RegionStatus unmap_regions(VmSpace& space, uint64_t address, uint64_t size) {
    ScopedSpaceLock guard(space);
    if (!g_ready || !region_range(address, size)) {
        return RegionStatus::invalid;
    }
    const uint64_t end = address + size;
    if (other_mapping(&space, address, end) != 0) {
        return RegionStatus::foreign;
    }
    if (!region_overlaps(space, address, end)) {
        return RegionStatus::ok;
    }
    if (!reserve_regions(space, region::kMaxGrowth) || !release_mapped_pages(space, address, end)) {
        return RegionStatus::no_memory;
    }
    (void)region::remove(*space.regions, address, end);
    return RegionStatus::ok;
}

RegionStatus remap_region(VmSpace& space, uint64_t address, uint64_t old_size, uint64_t new_size,
                          bool may_move, uint64_t& new_address) {
    ScopedSpaceLock guard(space);
    if (!g_ready || !region_range(address, old_size) || new_size == 0 ||
        (new_size & (memory::kPageSize - 1)) != 0) {
        return RegionStatus::invalid;
    }
    const uint64_t old_end = address + old_size;
    const int32_t index = region::containing(regions_of(space), address, old_end);
    if (index < 0) {
        return RegionStatus::not_mapped;
    }
    const uint8_t access = space.regions->entries[index].access;
    if (!space.regions->entries[index].anonymous && new_size > old_size) return RegionStatus::invalid;

    if (new_size == old_size) {
        new_address = address;
        return RegionStatus::ok;
    }
    if (new_size < old_size) {
        if (!reserve_regions(space, region::kMaxGrowth) ||
            !release_mapped_pages(space, address + new_size, old_end)) {
            return RegionStatus::no_memory;
        }
        (void)region::remove(*space.regions, address + new_size, old_end);
        new_address = address;
        return RegionStatus::ok;
    }

    // In place, when what follows is free.
    const uint64_t new_end = address + new_size;
    if (region_range(address, new_size) && !region_overlaps(space, old_end, new_end) &&
        other_mapping(&space, old_end, new_end) == 0) {
        if (!reserve_regions(space, region::kMaxGrowth) ||
            !region::insert(*space.regions, old_end, new_end, access)) {
            return RegionStatus::no_memory;
        }
        new_address = address;
        return RegionStatus::ok;
    }
    if (!may_move) {
        return RegionStatus::no_memory;
    }

    // Elsewhere: the pages' entries move, their contents stay put. Every
    // table the destination needs is made first, so the move itself cannot
    // fail half way.
    uint64_t target = 0;
    if (!region::find_gap(regions_of(space), new_size, kRegionBase, kUserStackGuardBottom, other_mapping, &space,
                          target) ||
        !reserve_regions(space, 2 * region::kMaxGrowth)) {
        return RegionStatus::no_memory;
    }
    for (uint64_t page = next_mapped_page(space, address, old_end); page < old_end;
         page = next_mapped_page(space, page + memory::kPageSize, old_end)) {
        if (leaf_table(space, target + (page - address)) == nullptr) {
            return RegionStatus::no_memory;
        }
    }
    for (uint64_t page = next_mapped_page(space, address, old_end); page < old_end;
         page = next_mapped_page(space, page + memory::kPageSize, old_end)) {
        move_page(space, page, target + (page - address));
    }
    // The pages stay owned, so nothing waits for the other cores' flush: they
    // only have to stop using the old addresses.
    uint32_t cpus = 0;
    (void)finish_shootdown(space, cpus);
    (void)region::remove(*space.regions, address, old_end);
    (void)region::insert(*space.regions, target, target + new_size, access);
    new_address = target;
    return RegionStatus::ok;
}

bool fault_in_region(VmSpace& space, uint64_t address, bool write, bool execute) {
    ScopedSpaceLock guard(space);
    return fault_in_region_locked(space, address, write, execute);
}

} // namespace vm
