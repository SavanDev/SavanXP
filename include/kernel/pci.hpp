#pragma once

#include <stddef.h>
#include <stdint.h>

#include "kernel/pci_rules.hpp"

namespace pci {

struct DeviceInfo {
    bool present;
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t subsystem_vendor_id;
    uint16_t subsystem_device_id;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t revision;
    uint8_t header_type;
    uint8_t irq_line;
    uint32_t bar[6];
    // INTA# to INTD# as 1-4; 0 when the function uses no INTx pin.
    uint8_t interrupt_pin;
    // Bridges only: the bus number behind the bridge.
    uint8_t secondary_bus;
};

struct BarInfo {
    bool present;
    bool io_space;
    bool is_64bit;
    bool prefetchable;
    uint64_t base;
    uint64_t size;
};

struct VendorCapabilityInfo {
    bool present;
    uint8_t offset;
    uint8_t cfg_type;
    uint8_t bar_index;
    uint8_t cap_length;
    uint32_t capability_offset;
    uint32_t capability_length;
    uint32_t extra;
};

void initialize();
bool ready();
size_t device_count();
bool device_info(size_t index, DeviceInfo& info);
bool find_device(uint16_t vendor_id, uint16_t device_id, DeviceInfo& info);
bool bar_info(const DeviceInfo& device, uint8_t bar_index, BarInfo& info);
bool find_vendor_capability(const DeviceInfo& device, uint8_t cfg_type, VendorCapabilityInfo& info);
// Locate a standard PCI capability by id (e.g. 0x11 MSI-X); returns its config-space offset.
bool find_capability(const DeviceInfo& device, uint8_t cap_id, uint8_t& cap_offset);
// Decodes the function's MSI-X capability (0x11) if present.
bool msix_layout(const DeviceInfo& device, pci_rules::MsixLayout& out);
// Collects host-owned PCI capability ranges (PM, MSI, PCIe, MSI-X, AF) that
// an IUD must not write through filtered config-space access.
size_t protected_cap_ranges(const DeviceInfo& device, pci_rules::ProtectedCapRange* out, size_t capacity);
// Issues PCIe or PCI AF Function-Level Reset if the function advertises FLR,
// saving and restoring BARs/config state while leaving bus mastering disabled
// and INTx masked. Returns true if FLR ran, false if unsupported.
bool function_level_reset(const DeviceInfo& device);
uint8_t read_config_u8(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset);
uint16_t read_config_u16(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset);
uint32_t read_config_u32(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset);
void write_config_u8(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset, uint8_t value);
void write_config_u16(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset, uint16_t value);
void write_config_u32(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset, uint32_t value);

} // namespace pci
