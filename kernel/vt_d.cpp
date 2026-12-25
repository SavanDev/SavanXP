#include "kernel/vt_d.hpp"

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"
#include "kernel/vmm.hpp"
#include "kernel/vt_d_tables.hpp"

namespace vt_d {

namespace {

using iommu_tables::Report;

// VT-d MMIO registers (chapter 11).
constexpr uint32_t kCap = 0x0008;
constexpr uint32_t kEcap = 0x0010;
constexpr uint32_t kGcmd = 0x0018;
constexpr uint32_t kGsts = 0x001c;
constexpr uint32_t kRtaddr = 0x0020;
constexpr uint32_t kFsts = 0x0034;
constexpr uint32_t kFectl = 0x0038;
constexpr uint32_t kIqt = 0x0088;
constexpr uint32_t kIqa = 0x0090;
constexpr uint32_t kIrta = 0x00b8;

// CAP_REG bits.
constexpr uint64_t kCapRwbf = 1ull << 4;
constexpr uint64_t kCapSagaw39 = 1ull << 9;
constexpr uint64_t kCapSagaw48 = 1ull << 10;
constexpr uint64_t kCapSllps2m = 1ull << 34;

// ECAP_REG bits.
constexpr uint64_t kEcapQi = 1ull << 1;
constexpr uint64_t kEcapIr = 1ull << 3;

// GCMD / GSTS bits.
constexpr uint32_t kGcmdTe = 1u << 31;
constexpr uint32_t kGcmdSrtp = 1u << 30;
constexpr uint32_t kGcmdEafl = 1u << 28;
constexpr uint32_t kGcmdWbf = 1u << 27;
constexpr uint32_t kGcmdQie = 1u << 26;
constexpr uint32_t kGcmdIre = 1u << 25;
constexpr uint32_t kGcmdSirtp = 1u << 24;
constexpr uint32_t kGcmdCfi = 1u << 23;
// Persistent enable bits preserved when writing GCMD (never one-shot bits).
constexpr uint32_t kGcmdPreserveMask = kGcmdTe | kGcmdEafl | kGcmdQie | kGcmdIre | kGcmdCfi;

// FSTS bits.
constexpr uint32_t kFstsPfo = 1u << 0;
constexpr uint32_t kFstsClearable = 0x7fu;

// FECTL bits.
constexpr uint32_t kFectlMask = 1u << 31;

// Queued invalidation ring: 1 page = 256 128-bit descriptors (QS = 0).
constexpr size_t kQiRingEntries = 256;
constexpr size_t kQiRingMask = kQiRingEntries - 1;

// Interrupt remapping table: 1 page = 256 128-bit IRTEs (S = 7 -> 2^(7+1)).
constexpr size_t kIrteCount = 256;
constexpr uint64_t kIrtaSizeCode = 7;

constexpr uint32_t kDeviceCount = 65536;
constexpr int kFirstOwnDomain = 2;
constexpr uint64_t kWaitMs = 1000;
constexpr uint32_t kMaxInterruptDestination = 254;
constexpr uint64_t kUnitWindowBytes = 16 * 1024;

struct UnitState {
    volatile uint8_t* registers;
    uint64_t cap;
    uint64_t ecap;
    uint32_t frr_offset;
    uint32_t frr_count;
    bool rwbf;
    QiDescriptor* qi_ring;
    uint64_t qi_physical;
    size_t qi_tail;
};

struct DomainState {
    bool used;
    uint64_t root;
    FaultHandler handler;
    void* context;
};

struct IrteSlot {
    bool used;
    uint16_t source_id;
    uint8_t vector;
    uint8_t dest_apic;
    bool level;
};

const Report* g_report = nullptr;
UnitState g_units[iommu_tables::kMaxUnits];
size_t g_unit_count = 0;
bool g_running = false;
unsigned g_levels = kLevels39;
bool g_allow_2m = false;
size_t g_max_domains = kMaxDomains;

DomainState g_domains[kMaxDomains];
uint8_t g_owner[kDeviceCount];

// Root table (256 buses) + shared identity context table + per-bus private tables.
uint64_t* g_root_table = nullptr;
uint64_t g_root_physical = 0;
uint64_t* g_identity_context = nullptr;
uint64_t g_identity_context_physical = 0;
uint64_t* g_bus_context[256] = {};

// Interrupt remapping state.
bool g_remapping = false;
uint64_t* g_irta = nullptr;
uint64_t g_irta_physical = 0;
IrteSlot g_irte_slots[kIrteCount];
InterruptSources g_interrupt_sources = {};
uint64_t g_refused_interrupts = 0;

// QI wait completion dword.
volatile uint32_t* g_completion = nullptr;
uint64_t g_completion_physical = 0;
uint32_t g_completion_seq = 0;

uint64_t g_table_pages = 0;
uint64_t g_fault_count = 0;
uint64_t g_overflow_count = 0;
uint16_t g_last_fault_device = 0;
uint64_t g_last_fault_address = 0;

uint32_t read32(const UnitState& unit, uint32_t offset) {
    return *reinterpret_cast<const volatile uint32_t*>(unit.registers + offset);
}

void write32(const UnitState& unit, uint32_t offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t*>(unit.registers + offset) = value;
}

uint64_t read64(const UnitState& unit, uint32_t offset) {
    const uint64_t low = read32(unit, offset);
    return low | (static_cast<uint64_t>(read32(unit, offset + 4)) << 32);
}

void write64(const UnitState& unit, uint32_t offset, uint64_t value) {
    write32(unit, offset, static_cast<uint32_t>(value));
    write32(unit, offset + 4, static_cast<uint32_t>(value >> 32));
}

uint64_t deadline() {
    return timer::monotonic_ms() + kWaitMs;
}

bool wait_gsts_mask(const UnitState& unit, uint32_t mask, uint32_t expected) {
    const uint64_t until = deadline();
    while ((read32(unit, kGsts) & mask) != expected) {
        if (timer::monotonic_ms() > until) {
            return false;
        }
        arch::cpu_relax();
    }
    return true;
}

bool set_gcmd_bit(const UnitState& unit, uint32_t bit, bool enable) {
    uint32_t cmd = read32(unit, kGsts) & kGcmdPreserveMask;
    if (enable) {
        cmd |= bit;
    } else {
        cmd &= ~bit;
    }
    write32(unit, kGcmd, cmd);
    return wait_gsts_mask(unit, bit, enable ? bit : 0u);
}

bool issue_gcmd_oneshot(const UnitState& unit, uint32_t bit, bool wait_set) {
    const uint32_t cmd = (read32(unit, kGsts) & kGcmdPreserveMask) | bit;
    write32(unit, kGcmd, cmd);
    return wait_gsts_mask(unit, bit, wait_set ? bit : 0u);
}

void flush_write_buffers(const UnitState& unit) {
    if (unit.rwbf) {
        (void)issue_gcmd_oneshot(unit, kGcmdWbf, false);
    }
}

bool allocate_zero_page(void*& virt, uint64_t& phys) {
    memory::PageAllocation page = {};
    if (!memory::allocate_page(page)) {
        return false;
    }
    memset(page.virtual_address, 0, memory::kPageSize);
    virt = page.virtual_address;
    phys = page.physical_address;
    return true;
}

uint64_t allocate_table_page(void*) {
    void* virt = nullptr;
    uint64_t phys = 0;
    if (!allocate_zero_page(virt, phys)) {
        return 0;
    }
    ++g_table_pages;
    return phys;
}

uint64_t* access_table_page(uint64_t physical, void*) {
    return static_cast<uint64_t*>(vm::physical_to_virtual(physical));
}

void release_table_page(uint64_t physical, void*) {
    memory::PageAllocation page = {};
    page.physical_address = physical;
    page.virtual_address = vm::physical_to_virtual(physical);
    page.page_count = 1;
    memory::free_allocation(page);
    if (g_table_pages > 0) {
        --g_table_pages;
    }
}

TableMemory table_memory() {
    return {&allocate_table_page, &access_table_page, &release_table_page, nullptr};
}

void qi_enqueue(UnitState& unit, const QiDescriptor& desc) {
    unit.qi_ring[unit.qi_tail] = desc;
    unit.qi_tail = (unit.qi_tail + 1) & kQiRingMask;
}

bool qi_submit_and_wait(UnitState& unit) {
    const uint32_t seq = ++g_completion_seq;
    qi_enqueue(unit, qi_wait(g_completion_physical, seq));
    arch::memory_barrier();
    write64(unit, kIqt, static_cast<uint64_t>(unit.qi_tail) << 4);
    const uint64_t until = deadline();
    while (*g_completion != seq) {
        if (timer::monotonic_ms() > until) {
            return false;
        }
        arch::cpu_relax();
    }
    return true;
}

bool flush_context_and_iotlb_all() {
    for (size_t i = 0; i < g_unit_count; ++i) {
        flush_write_buffers(g_units[i]);
        qi_enqueue(g_units[i], qi_context_global());
        qi_enqueue(g_units[i], qi_iotlb_global());
        if (!qi_submit_and_wait(g_units[i])) {
            return false;
        }
    }
    return true;
}

bool flush_iotlb_domain(uint16_t did) {
    for (size_t i = 0; i < g_unit_count; ++i) {
        flush_write_buffers(g_units[i]);
        qi_enqueue(g_units[i], qi_iotlb_domain(did));
        if (!qi_submit_and_wait(g_units[i])) {
            return false;
        }
    }
    return true;
}

bool flush_iec_global() {
    for (size_t i = 0; i < g_unit_count; ++i) {
        flush_write_buffers(g_units[i]);
        qi_enqueue(g_units[i], qi_iec_global());
        if (!qi_submit_and_wait(g_units[i])) {
            return false;
        }
    }
    return true;
}

bool flush_iec_index(uint16_t index) {
    for (size_t i = 0; i < g_unit_count; ++i) {
        flush_write_buffers(g_units[i]);
        qi_enqueue(g_units[i], qi_iec_index(index));
        if (!qi_submit_and_wait(g_units[i])) {
            return false;
        }
    }
    return true;
}

bool build_identity_domain(const Report& report, const boot::BootInfo& boot_info) {
    const TableMemory mem = table_memory();
    const uint64_t root = allocate_table_page(nullptr);
    if (root == 0) {
        return false;
    }
    const uint64_t limit = address_limit(g_levels);
    for (size_t i = 0; i < boot_info.memory_map_entries; ++i) {
        const boot::MemoryRegion& region = boot_info.memory_map[i];
        if (region.type == boot::MemoryRegionType::reserved ||
            region.type == boot::MemoryRegionType::reserved_mapped ||
            region.type == boot::MemoryRegionType::bad_memory ||
            region.type == boot::MemoryRegionType::framebuffer ||
            region.length == 0) {
            continue;
        }
        uint64_t base = region.base & ~(kPageSize - 1);
        uint64_t end = (region.base + region.length + kPageSize - 1) & ~(kPageSize - 1);
        if (base >= limit) {
            continue;
        }
        if (end > limit) {
            end = limit;
        }
        if (!map_identity(mem, root, g_levels, base, end, g_allow_2m)) {
            free_tables(mem, root, g_levels);
            return false;
        }
    }
    for (size_t i = 0; i < report.reserved_count; ++i) {
        uint64_t base = report.reserved[i].base;
        uint64_t end = report.reserved[i].end;
        if (base >= limit) {
            continue;
        }
        if (end > limit) {
            end = limit;
        }
        if (!map_identity(mem, root, g_levels, base, end, g_allow_2m)) {
            free_tables(mem, root, g_levels);
            return false;
        }
    }
    g_domains[kIdentityDomain] = {true, root, nullptr, nullptr};
    return true;
}

bool set_device_domain(uint16_t requester, int slot) {
    const uint8_t bus = static_cast<uint8_t>(requester >> 8);
    const uint8_t devfn = static_cast<uint8_t>(requester & 0xffu);
    if (g_bus_context[bus] == g_identity_context) {
        void* virt = nullptr;
        uint64_t phys = 0;
        if (!allocate_zero_page(virt, phys)) {
            return false;
        }
        memcpy(virt, g_identity_context, kPageSize);
        g_bus_context[bus] = static_cast<uint64_t*>(virt);
        uint64_t re[2] = {};
        root_entry(phys, re);
        g_root_table[bus * 2 + 1] = re[1];
        __atomic_thread_fence(__ATOMIC_RELEASE);
        g_root_table[bus * 2] = re[0];
    }
    uint64_t ce[2] = {};
    context_entry(g_domains[slot].root, domain_id(slot), g_levels, ce);
    // VT-d Spec 6.5.3.3: when translation is active, clear P=0 and invalidate
    // context-cache + IOTLB before installing the new {DID, SLPTPTR} pair so
    // hardware never observes a torn {new_root, old_did} entry.
    if (g_running) {
        g_bus_context[bus][devfn * 2] = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        (void)flush_context_and_iotlb_all();
    }
    g_bus_context[bus][devfn * 2 + 1] = ce[1];
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_bus_context[bus][devfn * 2] = ce[0];
    g_owner[requester] = static_cast<uint8_t>(slot);
    return true;
}

bool move_group(const iommu_tables::Group& group, int slot) {
    for (size_t i = 0; i < group.range_count; ++i) {
        for (uint32_t device = group.ranges[i].first; device <= group.ranges[i].last; ++device) {
            if (!set_device_domain(static_cast<uint16_t>(device), slot)) {
                return false;
            }
        }
    }
    return true;
}

void stop_all_units() {
    for (size_t i = 0; i < g_unit_count; ++i) {
        (void)set_gcmd_bit(g_units[i], kGcmdTe, false);
        (void)set_gcmd_bit(g_units[i], kGcmdIre, false);
        (void)set_gcmd_bit(g_units[i], kGcmdQie, false);
    }
}

bool find_ioapic_requester(uint8_t ioapic_id, uint16_t& requester) {
    for (size_t i = 0; i < g_interrupt_sources.ioapic_count; ++i) {
        if (g_interrupt_sources.ioapic_id[i] == ioapic_id) {
            requester = g_interrupt_sources.ioapic_requester[i];
            return true;
        }
    }
    return false;
}

int allocate_or_update_irte(uint16_t source_id, uint8_t vector, uint32_t apic_id, bool level) {
    if (apic_id > kMaxInterruptDestination) {
        return -1;
    }
    int slot = -1;
    for (size_t i = 0; i < kIrteCount; ++i) {
        if (g_irte_slots[i].used && g_irte_slots[i].source_id == source_id &&
            g_irte_slots[i].vector == vector) {
            slot = static_cast<int>(i);
            break;
        }
    }
    if (slot < 0) {
        for (size_t i = 0; i < kIrteCount; ++i) {
            if (!g_irte_slots[i].used) {
                slot = static_cast<int>(i);
                break;
            }
        }
    }
    if (slot < 0) {
        return -1;
    }
    uint64_t entry[2] = {};
    irte_entry(vector, static_cast<uint8_t>(apic_id), source_id, level, entry);
    g_irta[slot * 2] = entry[0];
    g_irta[slot * 2 + 1] = entry[1];
    g_irte_slots[slot] = {true, source_id, vector, static_cast<uint8_t>(apic_id), level};
    if (!flush_iec_index(static_cast<uint16_t>(slot))) {
        return -1;
    }
    return slot;
}

void clear_unit_faults(UnitState& unit) {
    for (uint32_t i = 0; i < unit.frr_count; ++i) {
        const uint32_t off = unit.frr_offset + i * 16;
        if (off + 16 > kUnitWindowBytes) {
            break;
        }
        const uint32_t high_hi = read32(unit, off + 12);
        if ((high_hi & (1u << 31)) != 0) {
            write32(unit, off + 12, 1u << 31);
        }
    }
    write32(unit, kFsts, kFstsClearable);
}

} // namespace

uint16_t domain_id(int domain) {
    return static_cast<uint16_t>(domain + 1);
}

bool start(const Report& report, volatile uint8_t* const* registers, const boot::BootInfo& boot_info,
    const InterruptSources* interrupts) {
    if (report.unit_count == 0) {
        return false;
    }
    g_report = &report;
    g_unit_count = report.unit_count;
    uint64_t common_sagaw = kCapSagaw39 | kCapSagaw48;
    g_allow_2m = true;
    size_t hw_domain_cap = kMaxDomains;

    for (size_t i = 0; i < g_unit_count; ++i) {
        if (report.units[i].segment != 0) {
            console::printf("iommu: unit %u is on PCI segment %u (only segment 0 supported); VT-d stays off\n",
                static_cast<unsigned>(i), static_cast<unsigned>(report.units[i].segment));
            return false;
        }
        if (registers[i] == nullptr) {
            console::printf("iommu: unit %u registers are not mapped; VT-d stays off\n", static_cast<unsigned>(i));
            return false;
        }
        UnitState& u = g_units[i];
        u = {};
        u.registers = registers[i];
        u.cap = read64(u, kCap);
        u.ecap = read64(u, kEcap);
        u.frr_offset = static_cast<uint32_t>(((u.cap >> 24) & 0x3ffu) * 16u);
        u.frr_count = static_cast<uint32_t>(((u.cap >> 40) & 0xffu) + 1u);
        u.rwbf = (u.cap & kCapRwbf) != 0;

        if ((u.ecap & kEcapQi) == 0) {
            console::printf("iommu: unit %u lacks queued invalidation; VT-d stays off\n", static_cast<unsigned>(i));
            return false;
        }
        common_sagaw &= (u.cap & (kCapSagaw39 | kCapSagaw48));
        const unsigned nd = static_cast<unsigned>(u.cap & 0x7u);
        const size_t unit_domains = 1u << (4u + 2u * nd);
        // domain_id(slot) == slot + 1, so usable slots < unit_domains - 1.
        const size_t usable_slots = unit_domains > 1 ? unit_domains - 1 : 0;
        if (usable_slots < hw_domain_cap) {
            hw_domain_cap = usable_slots;
        }
        if ((u.cap & kCapSllps2m) == 0) {
            g_allow_2m = false;
        }
    }
    if ((common_sagaw & kCapSagaw48) != 0) {
        g_levels = kLevels48;
    } else if ((common_sagaw & kCapSagaw39) != 0) {
        g_levels = kLevels39;
    } else {
        console::printf("iommu: VT-d units share neither 39-bit nor 48-bit page tables; VT-d stays off\n");
        return false;
    }
    if (hw_domain_cap <= static_cast<size_t>(kFirstOwnDomain)) {
        console::printf("iommu: VT-d CAP.ND provides too few domains; VT-d stays off\n");
        return false;
    }
    g_max_domains = hw_domain_cap;

    // Allocate shared completion page, root table, identity context table,
    // identity domain and blocked domain.
    void* completion_virt = nullptr;
    if (!allocate_zero_page(completion_virt, g_completion_physical)) {
        console::printf("iommu: no memory for VT-d completion page\n");
        return false;
    }
    g_completion = static_cast<volatile uint32_t*>(completion_virt);

    void* root_virt = nullptr;
    void* ctx_virt = nullptr;
    if (!allocate_zero_page(root_virt, g_root_physical) ||
        !allocate_zero_page(ctx_virt, g_identity_context_physical)) {
        console::printf("iommu: no memory for VT-d root/context tables\n");
        return false;
    }
    g_root_table = static_cast<uint64_t*>(root_virt);
    g_identity_context = static_cast<uint64_t*>(ctx_virt);

    memset(g_domains, 0, sizeof(g_domains));
    if (!build_identity_domain(report, boot_info)) {
        console::printf("iommu: no memory for VT-d identity domain\n");
        return false;
    }
    const uint64_t blocked_root = allocate_table_page(nullptr);
    if (blocked_root == 0) {
        console::printf("iommu: no memory for VT-d blocked domain\n");
        return false;
    }
    g_domains[kBlockedDomain] = {true, blocked_root, nullptr, nullptr};

    // Populate the shared identity context table and point every bus at it.
    uint64_t id_ce[2] = {};
    context_entry(g_domains[kIdentityDomain].root, domain_id(kIdentityDomain), g_levels, id_ce);
    for (size_t devfn = 0; devfn < 256; ++devfn) {
        g_identity_context[devfn * 2] = id_ce[0];
        g_identity_context[devfn * 2 + 1] = id_ce[1];
    }
    uint64_t re[2] = {};
    root_entry(g_identity_context_physical, re);
    for (size_t bus = 0; bus < 256; ++bus) {
        g_root_table[bus * 2] = re[0];
        g_root_table[bus * 2 + 1] = re[1];
        g_bus_context[bus] = g_identity_context;
    }
    memset(g_owner, kIdentityDomain, sizeof(g_owner));

    // Allocate per-unit QI rings.
    for (size_t i = 0; i < g_unit_count; ++i) {
        void* qi_virt = nullptr;
        if (!allocate_zero_page(qi_virt, g_units[i].qi_physical)) {
            console::printf("iommu: no memory for VT-d invalidation queue\n");
            return false;
        }
        g_units[i].qi_ring = static_cast<QiDescriptor*>(qi_virt);
        g_units[i].qi_tail = 0;
    }

    // Take over every unit, enable QI, set root table, flush caches, enable TE.
    for (size_t i = 0; i < g_unit_count; ++i) {
        UnitState& u = g_units[i];
        if (!set_gcmd_bit(u, kGcmdTe, false) ||
            !set_gcmd_bit(u, kGcmdIre, false) ||
            !set_gcmd_bit(u, kGcmdQie, false)) {
            console::printf("iommu: unit %u did not stop; VT-d stays off\n", static_cast<unsigned>(i));
            stop_all_units();
            return false;
        }
        write32(u, kFectl, kFectlMask);
        clear_unit_faults(u);

        // Enable Queued Invalidation (QS=0 -> 256 entries, 128-bit descriptors).
        write64(u, kIqt, 0);
        write64(u, kIqa, u.qi_physical);
        if (!set_gcmd_bit(u, kGcmdQie, true)) {
            console::printf("iommu: unit %u queued invalidation did not start\n", static_cast<unsigned>(i));
            stop_all_units();
            return false;
        }

        // Install Root Table Pointer (legacy mode, bits 11:10 = 00).
        write64(u, kRtaddr, g_root_physical);
        if (!issue_gcmd_oneshot(u, kGcmdSrtp, true)) {
            console::printf("iommu: unit %u did not latch root table pointer\n", static_cast<unsigned>(i));
            stop_all_units();
            return false;
        }
    }

    if (!flush_context_and_iotlb_all()) {
        console::printf("iommu: VT-d initial cache invalidation timed out\n");
        stop_all_units();
        return false;
    }

    for (size_t i = 0; i < g_unit_count; ++i) {
        if (!set_gcmd_bit(g_units[i], kGcmdTe, true)) {
            console::printf("iommu: unit %u translation did not turn on\n", static_cast<unsigned>(i));
            stop_all_units();
            return false;
        }
    }

    g_running = true;
    console::printf("iommu: VT-d translating, %u unit%s, one identity domain (%u-bit)\n",
        static_cast<unsigned>(g_unit_count), g_unit_count == 1 ? "" : "s",
        g_levels == kLevels48 ? 48u : 39u);

    // Optional Interrupt Remapping (M4 on VT-d).
    g_remapping = false;
    if (interrupts != nullptr) {
        bool all_ir = true;
        for (size_t i = 0; i < g_unit_count; ++i) {
            if ((g_units[i].ecap & kEcapIr) == 0) {
                all_ir = false;
            }
        }
        if (all_ir) {
            void* irta_virt = nullptr;
            if (allocate_zero_page(irta_virt, g_irta_physical)) {
                g_irta = static_cast<uint64_t*>(irta_virt);
                memset(g_irte_slots, 0, sizeof(g_irte_slots));
                g_interrupt_sources = *interrupts;
                bool ok = true;
                for (size_t i = 0; i < g_unit_count; ++i) {
                    write64(g_units[i], kIrta, g_irta_physical | kIrtaSizeCode);
                    if (!issue_gcmd_oneshot(g_units[i], kGcmdSirtp, true)) {
                        ok = false;
                        break;
                    }
                }
                if (ok && flush_iec_global()) {
                    for (size_t i = 0; i < g_unit_count; ++i) {
                        // Enable IRE with CFI=0 (compatibility format blocked).
                        uint32_t cmd = (read32(g_units[i], kGsts) & kGcmdPreserveMask & ~kGcmdCfi) | kGcmdIre;
                        write32(g_units[i], kGcmd, cmd);
                        if (!wait_gsts_mask(g_units[i], kGcmdIre, kGcmdIre)) {
                            ok = false;
                            break;
                        }
                    }
                } else {
                    ok = false;
                }
                if (ok) {
                    g_remapping = true;
                    console::printf("iommu: interrupts remapped; a device raises only the vectors it was given\n");
                } else {
                    for (size_t i = 0; i < g_unit_count; ++i) {
                        (void)set_gcmd_bit(g_units[i], kGcmdIre, false);
                    }
                    console::printf("iommu: VT-d interrupt remapping failed to start; left off\n");
                }
            }
        }
    }

    return true;
}

bool running() {
    return g_running;
}

void drain_events() {
    if (!g_running) {
        return;
    }
    for (size_t u = 0; u < g_unit_count; ++u) {
        UnitState& unit = g_units[u];
        const uint32_t fsts = read32(unit, kFsts);
        const bool had_overflow = (fsts & kFstsPfo) != 0;
        for (uint32_t i = 0; i < unit.frr_count; ++i) {
            const uint32_t off = unit.frr_offset + i * 16;
            if (off + 16 > kUnitWindowBytes) {
                break;
            }
            const uint64_t high = read64(unit, off + 8);
            if ((high & (1ull << 63)) == 0) {
                continue;
            }
            const uint64_t low = read64(unit, off);
            // Clear the F bit (bit 63 of the 128-bit FRR = bit 31 of offset+12).
            write32(unit, off + 12, 1u << 31);

            const FaultRecord fault = decode_fault(low, high);
            char dev[8];
            iommu_tables::format_requester_id(fault.source_id, dev);
            if (fault.is_interrupt) {
                ++g_refused_interrupts;
                console::printf("iommu: interrupt from %s refused (%s, reason 0x%x)\n",
                    dev, fault_reason_name(fault.reason), static_cast<unsigned>(fault.reason));
            } else {
                ++g_fault_count;
                g_last_fault_device = fault.source_id;
                g_last_fault_address = fault.address;
                const int owner = g_owner[fault.source_id];
                console::printf("iommu: I/O page fault from %s at 0x%llx, %s, domain %u (%s)\n",
                    dev, static_cast<unsigned long long>(fault.address),
                    fault.write ? "write" : "read",
                    static_cast<unsigned>(domain_id(owner)),
                    fault_reason_name(fault.reason));
                if (owner >= kFirstOwnDomain && owner < static_cast<int>(g_max_domains) &&
                    g_domains[owner].used && g_domains[owner].handler != nullptr) {
                    g_domains[owner].handler(g_domains[owner].context, fault.source_id, fault.address, fault.write);
                }
            }
        }
        // VT-d Spec 7.2.1: clear FSTS.PFO only AFTER draining FRCD_REG[i].F
        // so hardware does not immediately re-overflow into full registers.
        if (had_overflow) {
            ++g_overflow_count;
            console::printf("iommu: unit %u fault log overflowed\n", static_cast<unsigned>(u));
            write32(unit, kFsts, kFstsPfo);
        }
    }
}

uint64_t fault_count() {
    return g_fault_count;
}

bool last_fault(uint16_t& device, uint64_t& address) {
    if (g_fault_count == 0) {
        return false;
    }
    device = g_last_fault_device;
    address = g_last_fault_address;
    return true;
}

uint64_t overflow_count() {
    return g_overflow_count;
}

bool identity_maps(uint64_t address) {
    if (!g_running) {
        return false;
    }
    uint64_t physical = 0;
    return translate(table_memory(), g_domains[kIdentityDomain].root, g_levels, address, physical) &&
        physical == address;
}

int create_domain(FaultHandler handler, void* context) {
    if (!g_running) {
        return -1;
    }
    for (int slot = kFirstOwnDomain; slot < static_cast<int>(g_max_domains); ++slot) {
        if (!g_domains[slot].used) {
            const uint64_t root = allocate_table_page(nullptr);
            if (root == 0) {
                return -1;
            }
            g_domains[slot] = {true, root, handler, context};
            return slot;
        }
    }
    return -1;
}

void destroy_domain(int domain) {
    if (!g_running || domain < kFirstOwnDomain || domain >= static_cast<int>(g_max_domains) ||
        !g_domains[domain].used) {
        return;
    }
    bool moved = false;
    for (uint32_t id = 0; id < kDeviceCount; ++id) {
        if (g_owner[id] == domain) {
            (void)set_device_domain(static_cast<uint16_t>(id), kBlockedDomain);
            moved = true;
        }
    }
    if (moved) {
        (void)flush_context_and_iotlb_all();
    } else {
        (void)flush_iotlb_domain(domain_id(domain));
    }
    free_tables(table_memory(), g_domains[domain].root, g_levels);
    g_domains[domain] = {};
}

bool attach(int domain, uint16_t requester) {
    if (!g_running || g_report == nullptr || domain < kFirstOwnDomain ||
        domain >= static_cast<int>(g_max_domains) || !g_domains[domain].used) {
        return false;
    }
    iommu_tables::Group group = {};
    if (!iommu_tables::isolation_group(*g_report, requester, group)) {
        return false;
    }
    for (size_t i = 0; i < group.range_count; ++i) {
        for (uint32_t device = group.ranges[i].first; device <= group.ranges[i].last; ++device) {
            const int current = g_owner[device];
            if (current >= kFirstOwnDomain && current != domain) {
                return false;
            }
        }
    }
    if (!move_group(group, domain)) {
        return false;
    }
    return flush_context_and_iotlb_all();
}

void block(uint16_t requester) {
    if (!g_running) {
        return;
    }
    iommu_tables::Group group = {};
    if (g_report == nullptr || !iommu_tables::isolation_group(*g_report, requester, group)) {
        group.range_count = 0;
        group.ranges[group.range_count++] = {requester, requester};
        if (group.alias != requester) {
            group.ranges[group.range_count++] = {group.alias, group.alias};
        }
    }
    if (move_group(group, kBlockedDomain)) {
        (void)flush_context_and_iotlb_all();
    }
}

int domain_of(uint16_t requester) {
    return g_owner[requester];
}

bool map(int domain, uint64_t device_address, uint64_t physical, uint64_t bytes, uint64_t access) {
    if (!g_running || domain < kFirstOwnDomain || domain >= static_cast<int>(g_max_domains) ||
        !g_domains[domain].used) {
        return false;
    }
    if (!map_pages(table_memory(), g_domains[domain].root, g_levels, device_address, physical, bytes, access)) {
        return false;
    }
    // Always invalidate on map (required when CAP.CM=1, as on QEMU intel-iommu).
    return flush_iotlb_domain(domain_id(domain));
}

bool unmap(int domain, uint64_t device_address, uint64_t bytes) {
    if (!g_running || domain < kFirstOwnDomain || domain >= static_cast<int>(g_max_domains) ||
        !g_domains[domain].used) {
        return false;
    }
    const uint64_t removed = unmap_pages(table_memory(), g_domains[domain].root, g_levels, device_address, bytes);
    if (removed == 0) {
        return true;
    }
    return flush_iotlb_domain(domain_id(domain));
}

uint64_t table_pages() {
    return g_table_pages;
}

bool remapping_interrupts() {
    return g_running && g_remapping;
}

bool allow_interrupt(uint16_t requester, uint8_t vector, uint32_t apic_id) {
    if (!g_running || !g_remapping) {
        return true;
    }
    return allocate_or_update_irte(requester, vector, apic_id, false) >= 0;
}

bool allow_ioapic_interrupt(uint8_t ioapic_id, uint8_t vector, uint32_t apic_id, bool level) {
    if (!g_running || !g_remapping) {
        return true;
    }
    uint16_t requester = 0;
    if (!find_ioapic_requester(ioapic_id, requester)) {
        return false;
    }
    return allocate_or_update_irte(requester, vector, apic_id, level) >= 0;
}

bool format_msi(uint16_t requester, uint8_t vector, uint32_t apic_id, uint64_t& address, uint32_t& data) {
    if (!g_running || !g_remapping) {
        address = 0xfee00000ull | ((static_cast<uint64_t>(apic_id) & 0xffu) << 12);
        data = vector;
        return true;
    }
    const int handle = allocate_or_update_irte(requester, vector, apic_id, false);
    if (handle < 0) {
        return false;
    }
    address = remappable_msi_address(static_cast<uint16_t>(handle));
    data = remappable_msi_data();
    return true;
}

bool format_ioapic_rte(uint8_t ioapic_id, uint8_t vector, uint32_t apic_id, bool level,
    uint32_t& low_extra, uint32_t& high) {
    if (!g_running || !g_remapping) {
        low_extra = 0;
        high = (apic_id & 0xffu) << 24;
        return true;
    }
    uint16_t requester = 0;
    if (!find_ioapic_requester(ioapic_id, requester)) {
        return false;
    }
    const int handle = allocate_or_update_irte(requester, vector, apic_id, level);
    if (handle < 0) {
        return false;
    }
    low_extra = remappable_ioapic_low_extra(static_cast<uint16_t>(handle));
    high = remappable_ioapic_high(static_cast<uint16_t>(handle));
    return true;
}

uint64_t refused_interrupt_count() {
    return g_refused_interrupts;
}

} // namespace vt_d
