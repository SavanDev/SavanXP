/*
 * pci_rules_test.cpp -- Host unit test for pure PCI security and reset rules:
 *   - MSI-X Table and PBA BAR page exclusion (pci_rules::decode_msix_layout,
 *     pci_rules::page_excluded_by_msix)
 *   - Filtered IUD config-space write rules (header + host-owned capabilities)
 *   - PCIe and PCI Advanced Features Function-Level Reset capability decoding
 */

#include <stdint.h>
#include <cstdio>

#include "kernel/pci_rules.hpp"

namespace {

int g_failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "pci_rules_test:%d: FAILED: %s\n", __LINE__, #expr); \
        ++g_failures; \
    } \
} while (0)

void test_msix_bar_exclusion() {
    // 16 vectors (table_size_field = 15), table at BAR4+0x2000 (256 bytes),
    // PBA at BAR4+0x3000 (8 bytes).
    const pci_rules::MsixLayout msix = pci_rules::decode_msix_layout(
        15u, 0x2000u | 4u, 0x3000u | 4u);
    CHECK(msix.present);
    CHECK(msix.table_size == 16u);
    CHECK(msix.table_bir == 4u && msix.table_offset == 0x2000u && msix.table_bytes == 256u);
    CHECK(msix.pba_bir == 4u && msix.pba_offset == 0x3000u && msix.pba_bytes == 8u);

    // BAR4 pages 0 and 1 are safe; page 2 (table) and page 3 (PBA) are excluded; page 4 is safe.
    CHECK(!pci_rules::page_excluded_by_msix(msix, 4, 0x0000u));
    CHECK(!pci_rules::page_excluded_by_msix(msix, 4, 0x1000u));
    CHECK(pci_rules::page_excluded_by_msix(msix, 4, 0x2000u));
    CHECK(pci_rules::page_excluded_by_msix(msix, 4, 0x3000u));
    CHECK(!pci_rules::page_excluded_by_msix(msix, 4, 0x4000u));
    // Other BARs are unaffected.
    CHECK(!pci_rules::page_excluded_by_msix(msix, 0, 0x2000u));
    CHECK(!pci_rules::page_excluded_by_msix(msix, 2, 0x3000u));

    // Multi-page table: 512 vectors = 8192 bytes (2 pages) starting at unaligned 0x1f00
    // spans pages 0x1000, 0x2000, and 0x3000; PBA (64 bytes) on BAR2+0x0000.
    const pci_rules::MsixLayout big = pci_rules::decode_msix_layout(
        511u, 0x1f00u | 1u, 0x0000u | 2u);
    CHECK(big.table_size == 512u && big.table_bytes == 8192u && big.pba_bytes == 64u);
    CHECK(!pci_rules::page_excluded_by_msix(big, 1, 0x0000u));
    CHECK(pci_rules::page_excluded_by_msix(big, 1, 0x1000u));
    CHECK(pci_rules::page_excluded_by_msix(big, 1, 0x2000u));
    CHECK(pci_rules::page_excluded_by_msix(big, 1, 0x3000u));
    CHECK(!pci_rules::page_excluded_by_msix(big, 1, 0x4000u));
    CHECK(pci_rules::page_excluded_by_msix(big, 2, 0x0000u));
    CHECK(!pci_rules::page_excluded_by_msix(big, 2, 0x1000u));

    // Overflow fails closed (excluded).
    CHECK(pci_rules::page_excluded_by_msix(msix, 4, UINT64_MAX - 1024u, 4096u));

    // Absent MSI-X excludes nothing.
    pci_rules::MsixLayout none = {};
    CHECK(!pci_rules::page_excluded_by_msix(none, 4, 0x2000u));
}

void test_config_write_filtering() {
    CHECK(pci_rules::protected_cap_length(pci_rules::kCapPowerManagement, 0) == 8u);
    CHECK(pci_rules::protected_cap_length(pci_rules::kCapMsi, 0) == 12u);
    CHECK(pci_rules::protected_cap_length(pci_rules::kCapMsi, 1u << 7) == 16u);
    CHECK(pci_rules::protected_cap_length(pci_rules::kCapMsi, 1u << 8) == 20u);
    CHECK(pci_rules::protected_cap_length(pci_rules::kCapMsi, (1u << 7) | (1u << 8)) == 24u);
    CHECK(pci_rules::protected_cap_length(pci_rules::kCapPcie, 0) == 60u);
    CHECK(pci_rules::protected_cap_length(pci_rules::kCapMsix, 0) == 12u);
    CHECK(pci_rules::protected_cap_length(pci_rules::kCapAf, 0) == 6u);
    CHECK(pci_rules::protected_cap_length(0x09u, 0) == 0u); // vendor-specific cap not host-owned

    const pci_rules::ProtectedCapRange caps[] = {
        {0x50u, 8u},  // PM: 0x50..0x57
        {0x60u, 12u}, // MSI-X: 0x60..0x6b
        {0x80u, 60u}, // PCIe: 0x80..0xbb
    };

    // Standard Type 0 host-owned fields refused.
    CHECK(!pci_rules::iud_config_write_allowed(0x04u, 2u, caps, 3)); // Command
    CHECK(!pci_rules::iud_config_write_allowed(0x10u, 4u, caps, 3)); // BAR0
    CHECK(!pci_rules::iud_config_write_allowed(0x24u, 4u, caps, 3)); // BAR5
    CHECK(!pci_rules::iud_config_write_allowed(0x30u, 4u, caps, 3)); // Expansion ROM
    CHECK(!pci_rules::iud_config_write_allowed(0x3cu, 1u, caps, 3)); // Interrupt Line

    // Protected capabilities refused (including overlapping edges).
    CHECK(!pci_rules::iud_config_write_allowed(0x50u, 2u, caps, 3));
    CHECK(!pci_rules::iud_config_write_allowed(0x54u, 4u, caps, 3));
    CHECK(!pci_rules::iud_config_write_allowed(0x62u, 2u, caps, 3)); // MSI-X Message Control
    CHECK(!pci_rules::iud_config_write_allowed(0x88u, 2u, caps, 3)); // PCIe Device Control (FLR)
    CHECK(!pci_rules::iud_config_write_allowed(0xb8u, 4u, caps, 3));

    // Misaligned / invalid widths / out of bounds refused.
    CHECK(!pci_rules::iud_config_write_allowed(0x41u, 2u, caps, 3));
    CHECK(!pci_rules::iud_config_write_allowed(0x42u, 4u, caps, 3));
    CHECK(!pci_rules::iud_config_write_allowed(0x40u, 3u, caps, 3));
    CHECK(!pci_rules::iud_config_write_allowed(0xfcu, 8u, caps, 3));
    CHECK(!pci_rules::iud_config_write_allowed(0x100u, 1u, caps, 3));

    // Driver-owned registers outside protected ranges are allowed.
    CHECK(pci_rules::iud_config_write_allowed(0x0cu, 1u, caps, 3));  // Cache Line Size
    CHECK(pci_rules::iud_config_write_allowed(0x40u, 4u, caps, 3));  // Device-specific before PM
    CHECK(pci_rules::iud_config_write_allowed(0x58u, 4u, caps, 3));  // Gap between PM and MSI-X
    CHECK(pci_rules::iud_config_write_allowed(0x6cu, 4u, caps, 3));  // After MSI-X
    CHECK(pci_rules::iud_config_write_allowed(0xc0u, 4u, caps, 3));  // After PCIe
}

void test_flr_capabilities() {
    CHECK(!pci_rules::pcie_supports_flr(0u));
    CHECK(!pci_rules::pcie_supports_flr(0xefffffffu));
    CHECK(pci_rules::pcie_supports_flr(1u << 28));

    CHECK(!pci_rules::af_supports_flr(0x00u));
    CHECK(!pci_rules::af_supports_flr(0x01u)); // TP only
    CHECK(!pci_rules::af_supports_flr(0x02u)); // FLR without TP
    CHECK(pci_rules::af_supports_flr(0x03u));  // Both TP and FLR
}

} // namespace

int main() {
    test_msix_bar_exclusion();
    test_config_write_filtering();
    test_flr_capabilities();

    if (g_failures != 0) {
        std::fprintf(stderr, "pci_rules_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("pci_rules_test: ok");
    return 0;
}
