#pragma once

// Pure PCI security and reset rules shared between the kernel and host tests:
// - MSI-X Table and PBA BAR page exclusion for IUD BAR mappings
// - Filtered PCI configuration-space write validation (command, BARs,
//   expansion ROM, IRQ line, PM/MSI/PCIe/MSI-X/AF capabilities)
// - PCIe and PCI Advanced Features Function-Level Reset (FLR) capability decoding

#include <stddef.h>
#include <stdint.h>

namespace pci_rules {

constexpr uint8_t kCapPowerManagement = 0x01u;
constexpr uint8_t kCapMsi = 0x05u;
constexpr uint8_t kCapPcie = 0x10u;
constexpr uint8_t kCapMsix = 0x11u;
constexpr uint8_t kCapAf = 0x13u;

constexpr size_t kMaxProtectedCaps = 8;

struct MsixLayout {
    bool present = false;
    uint16_t table_size = 0; // number of entries (1..2048)
    uint8_t table_bir = 0;
    uint32_t table_offset = 0;
    uint64_t table_bytes = 0;
    uint8_t pba_bir = 0;
    uint32_t pba_offset = 0;
    uint64_t pba_bytes = 0;
};

struct ProtectedCapRange {
    uint8_t offset = 0;
    uint8_t length = 0;
};

// Decodes PCI MSI-X capability registers:
//   msg_ctrl  = 16-bit Message Control at cap + 0x02
//   table_reg = 32-bit Table Offset / BIR at cap + 0x04
//   pba_reg   = 32-bit PBA Offset / BIR at cap + 0x08
MsixLayout decode_msix_layout(uint16_t msg_ctrl, uint32_t table_reg, uint32_t pba_reg);

// True when the BAR page [page_offset_bytes, page_offset_bytes + page_size) on
// `bar_index` overlaps either the MSI-X vector table or the MSI-X PBA.
bool page_excluded_by_msix(const MsixLayout& msix, uint8_t bar_index, uint64_t page_offset_bytes,
    uint64_t page_size = 4096u);

// Byte length of a host-owned PCI capability structure to protect from IUD
// config-space writes (0 for capabilities the driver may write).
uint8_t protected_cap_length(uint8_t cap_id, uint16_t cap_flags);

// True when an IUD config-space write at [offset, offset + width) is permitted.
bool iud_config_write_allowed(uint32_t offset, uint32_t width, const ProtectedCapRange* caps, size_t cap_count);

// PCIe Device Capabilities (cap + 0x04): bit 28 = Function Level Reset Capability.
bool pcie_supports_flr(uint32_t dev_cap);

// PCI Advanced Features Capabilities (cap + 0x03): bit 0 = TP, bit 1 = FLR.
bool af_supports_flr(uint8_t af_cap);

} // namespace pci_rules
