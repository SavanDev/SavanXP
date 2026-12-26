#include "kernel/vt_d_tables.hpp"

namespace vt_d {

namespace {

constexpr uint64_t kLargePageSize = 2ull << 20;
constexpr uint64_t kPhysicalLimit = 1ull << 52;
constexpr uint64_t kAccessMask = kRead | kWrite;

bool valid_levels(unsigned levels) {
    return levels == kLevels39 || levels == kLevels48;
}

unsigned level_shift(unsigned level) {
    return 12u + (level - 1u) * 9u;
}

size_t level_index(uint64_t address, unsigned level) {
    return static_cast<size_t>((address >> level_shift(level)) & 0x1ffu);
}

bool page_aligned(uint64_t value) {
    return (value & (kPageSize - 1)) == 0;
}

uint64_t* descend_alloc(const TableMemory& memory, uint64_t table_phys, size_t index) {
    uint64_t* table = memory.access(table_phys, memory.context);
    if (table == nullptr) {
        return nullptr;
    }
    const uint64_t entry = table[index];
    if ((entry & kAccessMask) != 0) {
        if ((entry & kSuperPage) != 0) {
            return nullptr; // already a superpage
        }
        return memory.access(entry & kAddressMask, memory.context);
    }
    const uint64_t child = memory.allocate(memory.context);
    if (child == 0) {
        return nullptr;
    }
    // Non-leaf entries in VT-d second-level tables carry R=1, W=1, SP=0.
    table[index] = (child & kAddressMask) | kRead | kWrite;
    return memory.access(child, memory.context);
}

bool walk_to_parent(const TableMemory& memory, uint64_t root, unsigned levels, uint64_t address,
    unsigned target_level, uint64_t*& parent_table, bool& covered_by_superpage) {
    covered_by_superpage = false;
    uint64_t current = root;
    for (unsigned level = levels; level > target_level; --level) {
        uint64_t* table = memory.access(current, memory.context);
        if (table == nullptr) {
            return false;
        }
        const size_t idx = level_index(address, level);
        const uint64_t entry = table[idx];
        if ((entry & kAccessMask) != 0 && (entry & kSuperPage) != 0) {
            covered_by_superpage = true;
            return true;
        }
        uint64_t* next = descend_alloc(memory, current, idx);
        if (next == nullptr) {
            return false;
        }
        current = table[idx] & kAddressMask;
    }
    parent_table = memory.access(current, memory.context);
    return parent_table != nullptr;
}

bool leaf_mapped(const TableMemory& memory, uint64_t root, unsigned levels, uint64_t address) {
    uint64_t current = root;
    for (unsigned level = levels; level >= 1; --level) {
        uint64_t* table = memory.access(current, memory.context);
        if (table == nullptr) {
            return false;
        }
        const uint64_t entry = table[level_index(address, level)];
        if ((entry & kAccessMask) == 0) {
            return false;
        }
        if (level == 1 || (entry & kSuperPage) != 0) {
            return true;
        }
        current = entry & kAddressMask;
    }
    return false;
}

void free_subtree(const TableMemory& memory, uint64_t table_phys, unsigned level) {
    if (table_phys == 0) {
        return;
    }
    if (level > 1) {
        uint64_t* table = memory.access(table_phys, memory.context);
        if (table != nullptr) {
            for (size_t i = 0; i < 512; ++i) {
                const uint64_t entry = table[i];
                if ((entry & kAccessMask) != 0 && (entry & kSuperPage) == 0) {
                    free_subtree(memory, entry & kAddressMask, level - 1);
                }
            }
        }
    }
    memory.release(table_phys, memory.context);
}

} // namespace

uint64_t address_limit(unsigned levels) {
    if (levels == kLevels39) {
        return 1ull << 39;
    }
    if (levels == kLevels48) {
        return 1ull << 48;
    }
    return 0;
}

bool map_identity(const TableMemory& memory, uint64_t root, unsigned levels,
    uint64_t base, uint64_t end, bool allow_2m) {
    if (!valid_levels(levels) || root == 0 || !page_aligned(base) || !page_aligned(end) || end < base) {
        return false;
    }
    const uint64_t limit = address_limit(levels);
    if (end > limit) {
        return false;
    }
    uint64_t at = base;
    while (at < end) {
        if (allow_2m && (at & (kLargePageSize - 1)) == 0 && (end - at) >= kLargePageSize) {
            uint64_t* pd = nullptr;
            bool covered = false;
            if (!walk_to_parent(memory, root, levels, at, 2, pd, covered)) {
                return false;
            }
            if (!covered) {
                const size_t idx = level_index(at, 2);
                if ((pd[idx] & kAccessMask) == 0) {
                    pd[idx] = (at & kAddressMask) | kSuperPage | kRead | kWrite;
                    at += kLargePageSize;
                    continue;
                }
                if ((pd[idx] & kSuperPage) != 0) {
                    at += kLargePageSize;
                    continue;
                }
                // Already split into a 4 KiB PT: fall through to map 4 KiB leaves.
            } else {
                at += kLargePageSize;
                continue;
            }
        }
        uint64_t* pt = nullptr;
        bool covered = false;
        if (!walk_to_parent(memory, root, levels, at, 1, pt, covered)) {
            return false;
        }
        if (!covered) {
            const size_t idx = level_index(at, 1);
            if ((pt[idx] & kAccessMask) == 0) {
                pt[idx] = (at & kAddressMask) | kRead | kWrite;
            }
        }
        at += kPageSize;
    }
    return true;
}

bool map_pages(const TableMemory& memory, uint64_t root, unsigned levels,
    uint64_t device_address, uint64_t physical, uint64_t bytes, uint64_t access) {
    if (!valid_levels(levels) || root == 0 || bytes == 0 ||
        !page_aligned(device_address) || !page_aligned(physical) || !page_aligned(bytes)) {
        return false;
    }
    if (access == 0 || (access & ~kAccessMask) != 0) {
        return false;
    }
    const uint64_t limit = address_limit(levels);
    if (device_address >= limit || bytes > limit - device_address) {
        return false;
    }
    if (physical >= kPhysicalLimit || bytes > kPhysicalLimit - physical) {
        return false;
    }
    for (uint64_t off = 0; off < bytes; off += kPageSize) {
        if (leaf_mapped(memory, root, levels, device_address + off)) {
            return false;
        }
    }
    uint64_t mapped = 0;
    for (; mapped < bytes; mapped += kPageSize) {
        uint64_t* pt = nullptr;
        bool covered = false;
        if (!walk_to_parent(memory, root, levels, device_address + mapped, 1, pt, covered) || covered) {
            if (mapped > 0) {
                (void)unmap_pages(memory, root, levels, device_address, mapped);
            }
            return false;
        }
        pt[level_index(device_address + mapped, 1)] = ((physical + mapped) & kAddressMask) | access;
    }
    return true;
}

uint64_t unmap_pages(const TableMemory& memory, uint64_t root, unsigned levels,
    uint64_t device_address, uint64_t bytes) {
    if (!valid_levels(levels) || root == 0 || bytes == 0 ||
        !page_aligned(device_address) || !page_aligned(bytes)) {
        return 0;
    }
    const uint64_t limit = address_limit(levels);
    if (device_address >= limit) {
        return 0;
    }
    const uint64_t clamped = bytes > limit - device_address ? (limit - device_address) : bytes;
    uint64_t removed = 0;
    for (uint64_t off = 0; off < clamped; off += kPageSize) {
        const uint64_t address = device_address + off;
        uint64_t current = root;
        bool found = true;
        for (unsigned level = levels; level > 1; --level) {
            uint64_t* table = memory.access(current, memory.context);
            if (table == nullptr) {
                found = false;
                break;
            }
            const uint64_t entry = table[level_index(address, level)];
            if ((entry & kAccessMask) == 0 || (entry & kSuperPage) != 0) {
                found = false;
                break;
            }
            current = entry & kAddressMask;
        }
        if (!found) {
            continue;
        }
        uint64_t* pt = memory.access(current, memory.context);
        if (pt == nullptr) {
            continue;
        }
        const size_t idx = level_index(address, 1);
        if ((pt[idx] & kAccessMask) != 0) {
            pt[idx] = 0;
            ++removed;
        }
    }
    return removed;
}

void free_tables(const TableMemory& memory, uint64_t root, unsigned levels) {
    if (!valid_levels(levels) || root == 0) {
        return;
    }
    free_subtree(memory, root, levels);
}

bool translate(const TableMemory& memory, uint64_t root, unsigned levels,
    uint64_t address, uint64_t& physical, uint64_t access) {
    if (!valid_levels(levels) || root == 0 || access == 0 || (access & ~kAccessMask) != 0) {
        return false;
    }
    if (address >= address_limit(levels)) {
        return false;
    }
    uint64_t current = root;
    for (unsigned level = levels; level >= 1; --level) {
        uint64_t* table = memory.access(current, memory.context);
        if (table == nullptr) {
            return false;
        }
        const uint64_t entry = table[level_index(address, level)];
        if ((entry & access) != access) {
            return false;
        }
        if (level == 1) {
            physical = (entry & kAddressMask) | (address & (kPageSize - 1));
            return true;
        }
        if ((entry & kSuperPage) != 0) {
            if (level != 2) {
                return false;
            }
            const uint64_t mask = kLargePageSize - 1;
            physical = (entry & kAddressMask & ~mask) | (address & mask);
            return true;
        }
        current = entry & kAddressMask;
    }
    return false;
}

void root_entry(uint64_t context_table_physical, uint64_t (&entry)[2]) {
    entry[0] = (context_table_physical & kAddressMask) | 1ull; // Present
    entry[1] = 0;
}

void context_entry(uint64_t slpt_root, uint16_t domain_id, unsigned levels, uint64_t (&entry)[2]) {
    const uint64_t aw = levels == kLevels48 ? 2ull : 1ull; // 010b=48-bit, 001b=39-bit
    entry[0] = (slpt_root & kAddressMask) | 1ull;          // Present, FPD=0, T=00
    entry[1] = (static_cast<uint64_t>(domain_id) << 8) | aw;
}

void irte_entry(uint8_t vector, uint8_t dest_apic, uint16_t source_id, bool level, uint64_t (&entry)[2]) {
    // Low: P=1, FPD=0, DM=0 (physical), RH=0, TM=level, DLM=000 (Fixed),
    // V=vector (bits 23:16), DST[15:8]=dest_apic (bits 47:40 in xAPIC mode).
    entry[0] = 1ull | (level ? (1ull << 4) : 0ull) | (static_cast<uint64_t>(vector) << 16) |
        (static_cast<uint64_t>(dest_apic) << 40);
    // High: SID=source_id (bits 15:0), SQ=00 (verify all 16 bits), SVT=01.
    entry[1] = static_cast<uint64_t>(source_id) | (1ull << 18);
}

uint32_t remappable_msi_address(uint16_t handle) {
    return 0xfee00000u | (static_cast<uint32_t>(handle & 0x7fffu) << 5) | (1u << 4) |
        (static_cast<uint32_t>(handle >> 15) << 2);
}

uint32_t remappable_ioapic_high(uint16_t handle) {
    return (static_cast<uint32_t>(handle & 0x7fffu) << 17) | (1u << 16);
}

uint32_t remappable_ioapic_low_extra(uint16_t handle) {
    return (static_cast<uint32_t>(handle >> 15) & 1u) << 11;
}

QiDescriptor qi_context_global() {
    return {0x01ull | (1ull << 4), 0};
}

QiDescriptor qi_context_domain(uint16_t domain_id) {
    return {0x01ull | (2ull << 4) | (static_cast<uint64_t>(domain_id) << 16), 0};
}

QiDescriptor qi_context_device(uint16_t domain_id, uint16_t source_id) {
    return {0x01ull | (3ull << 4) | (static_cast<uint64_t>(domain_id) << 16) |
        (static_cast<uint64_t>(source_id) << 32), 0};
}

QiDescriptor qi_iotlb_global() {
    // Type 2 (IOTLB), G=01 (Global), DW=1 (bit 6), DR=1 (bit 7).
    return {0x02ull | (1ull << 4) | (1ull << 6) | (1ull << 7), 0};
}

QiDescriptor qi_iotlb_domain(uint16_t domain_id) {
    // Type 2 (IOTLB), G=10 (Domain-selective), DW=1, DR=1, DID=domain_id.
    return {0x02ull | (2ull << 4) | (1ull << 6) | (1ull << 7) | (static_cast<uint64_t>(domain_id) << 16), 0};
}

QiDescriptor qi_iec_global() {
    // Type 4 (IEC), G=0 (Global).
    return {0x04ull, 0};
}

QiDescriptor qi_iec_index(uint16_t index) {
    // Type 4 (IEC), G=1 (Index-selective), IM=0 (1 entry), IIDX=index (bits 47:32).
    return {0x04ull | (1ull << 4) | (static_cast<uint64_t>(index) << 32), 0};
}

QiDescriptor qi_wait(uint64_t status_physical, uint32_t status_data) {
    // Type 5 (Wait), SW=1 (bit 5), FN=1 (bit 6), Status Data in bits 63:32.
    return {0x05ull | (1ull << 5) | (1ull << 6) | (static_cast<uint64_t>(status_data) << 32),
        status_physical & ~3ull};
}

FaultRecord decode_fault(uint64_t low, uint64_t high) {
    FaultRecord out = {};
    out.valid = (high & (1ull << 63)) != 0;
    // VT-d FRR bit 62 (T): 0 = Write, 1 = Read.
    out.write = (high & (1ull << 62)) == 0;
    out.reason = static_cast<uint8_t>((high >> 32) & 0xffu);
    out.source_id = static_cast<uint16_t>(high & 0xffffu);
    out.address = low & ~0xfffull;
    out.is_interrupt = out.reason >= 0x20u && out.reason <= 0x26u;
    return out;
}

const char* fault_reason_name(uint8_t reason) {
    switch (reason) {
    case 0x01: return "root entry not present";
    case 0x02: return "context entry not present";
    case 0x03: return "invalid context entry";
    case 0x04: return "address beyond AGAW";
    case 0x05: return "write to read-only page";
    case 0x06: return "read from write-only page";
    case 0x07: return "invalid page table entry";
    case 0x20: return "invalid interrupt remapping format";
    case 0x21: return "interrupt handle out of range";
    case 0x22: return "interrupt entry not present";
    case 0x23: return "invalid interrupt entry";
    case 0x25: return "interrupt blocked (compatibility format disabled)";
    case 0x26: return "interrupt source verification failed";
    default: return "I/O page fault";
    }
}

NegotiateStatus negotiate_units(const UnitCaps* units, size_t count, size_t max_domains_cap,
    size_t first_own_domain, uint32_t mmio_window_bytes, NegotiatedConfig& out, size_t* failed_unit) {
    out = {};
    if (failed_unit != nullptr) {
        *failed_unit = 0;
    }
    if (units == nullptr || count == 0) {
        return NegotiateStatus::no_units;
    }
    constexpr uint64_t kCapSagaw39 = 1ull << 9;
    constexpr uint64_t kCapSagaw48 = 1ull << 10;
    constexpr uint64_t kCapSllps2m = 1ull << 34;
    constexpr uint64_t kEcapQi = 1ull << 1;

    uint64_t common_sagaw = kCapSagaw39 | kCapSagaw48;
    bool allow_2m = true;
    size_t hw_domain_cap = max_domains_cap;

    for (size_t i = 0; i < count; ++i) {
        const UnitCaps& u = units[i];
        if (u.segment != 0) {
            if (failed_unit != nullptr) *failed_unit = i;
            return NegotiateStatus::bad_segment;
        }
        if ((u.ecap & kEcapQi) == 0) {
            if (failed_unit != nullptr) *failed_unit = i;
            return NegotiateStatus::no_qi;
        }
        const uint32_t fro = static_cast<uint32_t>(((u.cap >> 24) & 0x3ffu) * 16u);
        if (fro + 16u > mmio_window_bytes) {
            if (failed_unit != nullptr) *failed_unit = i;
            return NegotiateStatus::bad_fro;
        }
        common_sagaw &= (u.cap & (kCapSagaw39 | kCapSagaw48));
        const unsigned nd = static_cast<unsigned>(u.cap & 0x7u);
        const size_t unit_domains = size_t{1} << (4u + 2u * nd);
        // domain_id(slot) == slot + 1, so usable slots < unit_domains - 1.
        const size_t usable_slots = unit_domains > 1 ? unit_domains - 1 : 0;
        if (usable_slots < hw_domain_cap) {
            hw_domain_cap = usable_slots;
        }
        if ((u.cap & kCapSllps2m) == 0) {
            allow_2m = false;
        }
    }

    unsigned levels = 0;
    if ((common_sagaw & kCapSagaw48) != 0) {
        levels = kLevels48;
    } else if ((common_sagaw & kCapSagaw39) != 0) {
        levels = kLevels39;
    } else {
        return NegotiateStatus::no_common_sagaw;
    }
    if (hw_domain_cap <= first_own_domain) {
        return NegotiateStatus::too_few_domains;
    }
    out.levels = levels;
    out.max_domains = hw_domain_cap;
    out.allow_2m = allow_2m;
    return NegotiateStatus::ok;
}

} // namespace vt_d
