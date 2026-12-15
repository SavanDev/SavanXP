#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/memory_type.hpp"
#include "kernel/vmm.hpp"

namespace memory_type {

Audit audit_kernel_range(uint64_t virtual_base, uint64_t bytes, bool physical_known, uint64_t physical) {
    Audit audit = {};
    audit.pat = Type::reserved;
    audit.effective = Type::reserved;
    audit.physical_known = physical_known;

    Registers registers;
    arch::read_memory_type_registers(registers);

    constexpr uint64_t kPageSize = 4096;
    const uint64_t first = virtual_base & ~(kPageSize - 1u);
    const uint64_t end = virtual_base + bytes;
    bool seen = false;
    for (uint64_t page = first; page < end && page >= first; page += kPageSize) {
        ++audit.pages;
        uint64_t flags = 0;
        if (!vm::kernel_page_cache_flags(page, flags)) {
            ++audit.unmapped_pages;
            continue;
        }
        const uint8_t index = pat_index(flags);
        if (!seen) {
            audit.pat_index = index;
            audit.other_pat_index = index;
            seen = true;
        } else if (index != audit.pat_index && audit.other_pat_index == audit.pat_index) {
            audit.other_pat_index = index;
        }
    }
    if (seen) {
        audit.pat = pat_entry(registers, audit.pat_index);
    }

    if (physical_known) {
        audit.mtrr = mtrr_range(registers, physical, bytes);
    } else {
        audit.mtrr = {MtrrKind::uniform, Type::reserved, Type::reserved, false, 0};
    }
    if (seen && physical_known && audit.unmapped_pages == 0 &&
        audit.other_pat_index == audit.pat_index) {
        audit.effective = effective(audit.pat, audit.mtrr);
    }
    return audit;
}

void log_audit(const char* prefix, const Audit& audit) {
    Registers registers;
    arch::read_memory_type_registers(registers);

    if (audit.unmapped_pages == audit.pages) {
        console::printf("%s cache unknown: no page of the range is mapped\n", prefix);
        return;
    }
    if (audit.other_pat_index == audit.pat_index) {
        console::printf("%s cache PAT %u (%s) on %llu pages", prefix,
            static_cast<unsigned>(audit.pat_index), name(audit.pat), audit.pages);
    } else {
        console::printf("%s cache PAT mixed, %u (%s) and %u (%s) over %llu pages", prefix,
            static_cast<unsigned>(audit.pat_index), name(audit.pat),
            static_cast<unsigned>(audit.other_pat_index),
            name(pat_entry(registers, audit.other_pat_index)), audit.pages);
    }
    if (audit.unmapped_pages != 0) {
        console::printf(", %llu unmapped", audit.unmapped_pages);
    }
    if (!registers.pat_supported) {
        console::printf(" (no PAT: power-on layout)");
    }

    if (!audit.physical_known) {
        console::printf(", MTRR not consulted (physical address unknown)");
    } else {
        switch (audit.mtrr.kind) {
        case MtrrKind::unsupported:
            console::printf(", no MTRRs");
            break;
        case MtrrKind::disabled:
            console::printf(", MTRRs disabled (UC)");
            break;
        case MtrrKind::uniform:
            console::printf(", MTRR %s (%s)", name(audit.mtrr.type),
                audit.mtrr.from_default ? "default" : "range");
            break;
        case MtrrKind::mixed:
            console::printf(", MTRR mixed %s then %s", name(audit.mtrr.type), name(audit.mtrr.other));
            break;
        case MtrrKind::conflict:
            console::printf(", MTRR ranges overlap in a reserved way");
            break;
        }
    }
    if (audit.effective == Type::reserved) {
        console::printf(", effective type undetermined\n");
    } else {
        console::printf(", effective %s\n", name(audit.effective));
    }
}

} // namespace memory_type
