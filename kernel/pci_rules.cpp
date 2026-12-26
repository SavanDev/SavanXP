#include "kernel/pci_rules.hpp"

namespace pci_rules {

namespace {

bool ranges_overlap(uint64_t a_start, uint64_t a_len, uint64_t b_start, uint64_t b_len) {
    if (a_len == 0 || b_len == 0) {
        return false;
    }
    if (a_start > UINT64_MAX - a_len || b_start > UINT64_MAX - b_len) {
        return true; // fail closed on overflow
    }
    const uint64_t a_end = a_start + a_len;
    const uint64_t b_end = b_start + b_len;
    return a_start < b_end && b_start < a_end;
}

} // namespace

MsixLayout decode_msix_layout(uint16_t msg_ctrl, uint32_t table_reg, uint32_t pba_reg) {
    MsixLayout out = {};
    out.present = true;
    out.table_size = static_cast<uint16_t>((msg_ctrl & 0x07ffu) + 1u);
    out.table_bir = static_cast<uint8_t>(table_reg & 0x7u);
    out.table_offset = table_reg & ~0x7u;
    out.table_bytes = static_cast<uint64_t>(out.table_size) * 16ull;
    out.pba_bir = static_cast<uint8_t>(pba_reg & 0x7u);
    out.pba_offset = pba_reg & ~0x7u;
    out.pba_bytes = ((static_cast<uint64_t>(out.table_size) + 63ull) / 64ull) * 8ull;
    return out;
}

bool page_excluded_by_msix(const MsixLayout& msix, uint8_t bar_index, uint64_t page_offset_bytes,
    uint64_t page_size) {
    if (!msix.present || page_size == 0) {
        return false;
    }
    if (msix.table_bir == bar_index &&
        ranges_overlap(page_offset_bytes, page_size, msix.table_offset, msix.table_bytes)) {
        return true;
    }
    if (msix.pba_bir == bar_index &&
        ranges_overlap(page_offset_bytes, page_size, msix.pba_offset, msix.pba_bytes)) {
        return true;
    }
    return false;
}

uint8_t protected_cap_length(uint8_t cap_id, uint16_t cap_flags) {
    switch (cap_id) {
    case kCapPowerManagement:
        return 8u;
    case kCapMsi: {
        // MSI Message Control bits: bit 7 = 64-bit capable, bit 8 = per-vector masking.
        const bool is64 = (cap_flags & (1u << 7)) != 0;
        const bool pvm = (cap_flags & (1u << 8)) != 0;
        if (is64) {
            return pvm ? 24u : 16u;
        }
        return pvm ? 20u : 12u;
    }
    case kCapPcie:
        return 60u;
    case kCapMsix:
        return 12u;
    case kCapAf:
        return 6u;
    default:
        return 0u;
    }
}

bool iud_config_write_allowed(uint32_t offset, uint32_t width, const ProtectedCapRange* caps, size_t cap_count) {
    if (width != 1u && width != 2u && width != 4u) {
        return false;
    }
    if ((offset & (width - 1u)) != 0 || offset > 256u || width > 256u - offset) {
        return false;
    }
    const uint32_t end = offset + width;
    // PCI Type 0 header fields owned by the kernel host:
    // - 0x04..0x05 Command register
    // - 0x10..0x27 BAR0..BAR5
    // - 0x30..0x33 Expansion ROM BAR
    // - 0x3c..0x3f Interrupt Line / Pin / Min_Gnt / Max_Lat
    if (offset < 0x06u && end > 0x04u) return false;
    if (offset < 0x28u && end > 0x10u) return false;
    if (offset < 0x34u && end > 0x30u) return false;
    if (offset < 0x40u && end > 0x3cu) return false;

    if (caps != nullptr) {
        for (size_t i = 0; i < cap_count; ++i) {
            if (caps[i].length == 0 || caps[i].offset < 0x40u) {
                continue;
            }
            const uint32_t cap_start = caps[i].offset;
            const uint32_t cap_end = cap_start + caps[i].length;
            if (offset < cap_end && end > cap_start) {
                return false;
            }
        }
    }
    return true;
}

bool pcie_supports_flr(uint32_t dev_cap) {
    return (dev_cap & (1u << 28)) != 0;
}

bool af_supports_flr(uint8_t af_cap) {
    return (af_cap & 0x03u) == 0x03u;
}

} // namespace pci_rules
