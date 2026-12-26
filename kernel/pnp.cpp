// Kernel central Plug and Play PCI driver binding registry (include/kernel/pnp.hpp).

#include "kernel/pnp.hpp"

#include "kernel/console.hpp"
#include "kernel/inventory.hpp"
#include "kernel/string.hpp"

namespace {

pnp::DriverRegistry g_registry;
bool g_ready = false;

constexpr uint16_t kVendorVirtio = 0x1af4u;
constexpr uint16_t kVendorRealtek = 0x10ecu;

// Exact vendor/device and subsystem rules (specificity 100 / 80).
constexpr pnp::MatchRule kRtl8139Rules[] = {
    {kVendorRealtek, 0x8139u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kRtl8168Rules[] = {
    {kVendorRealtek, 0x8168u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorRealtek, 0x8161u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorRealtek, 0x8136u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorRealtek, 0x8169u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorRealtek, 0x8167u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kVirtioNetRules[] = {
    {kVendorVirtio, 0x1041u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorVirtio, pnp::kAnyId, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, 1u},
};

constexpr pnp::MatchRule kVirtioBlkRules[] = {
    {kVendorVirtio, 0x1042u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorVirtio, pnp::kAnyId, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, 2u},
};

constexpr pnp::MatchRule kVirtioRngRules[] = {
    {kVendorVirtio, 0x1044u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorVirtio, pnp::kAnyId, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, 4u},
};

constexpr pnp::MatchRule kVirtioGpuRules[] = {
    {kVendorVirtio, 0x1050u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorVirtio, pnp::kAnyId, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, 16u},
};

constexpr pnp::MatchRule kVirtioInputRules[] = {
    {kVendorVirtio, 0x1052u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorVirtio, pnp::kAnyId, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, 18u},
};

constexpr pnp::MatchRule kVirtioSoundRules[] = {
    {kVendorVirtio, 0x1059u, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
    {kVendorVirtio, pnp::kAnyId, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyClass, pnp::kAnyId, 25u},
};

// Class/subclass/prog-if rules (specificity 30 / 20).
constexpr pnp::MatchRule kAc97Rules[] = {
    {pnp::kAnyId, pnp::kAnyId, 0x04u, 0x01u, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kAzaliaRules[] = {
    {pnp::kAnyId, pnp::kAnyId, 0x04u, 0x03u, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kAhciRules[] = {
    {pnp::kAnyId, pnp::kAnyId, 0x01u, 0x06u, 0x01u, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kNvmeRules[] = {
    {pnp::kAnyId, pnp::kAnyId, 0x01u, 0x08u, 0x02u, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kAtaRules[] = {
    {pnp::kAnyId, pnp::kAnyId, 0x01u, 0x01u, pnp::kAnyClass, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kUhciRules[] = {
    {pnp::kAnyId, pnp::kAnyId, 0x0cu, 0x03u, 0x00u, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kOhciRules[] = {
    {pnp::kAnyId, pnp::kAnyId, 0x0cu, 0x03u, 0x10u, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kEhciRules[] = {
    {pnp::kAnyId, pnp::kAnyId, 0x0cu, 0x03u, 0x20u, pnp::kAnyId, pnp::kAnyId},
};

constexpr pnp::MatchRule kXhciRules[] = {
    {pnp::kAnyId, pnp::kAnyId, 0x0cu, 0x03u, 0x30u, pnp::kAnyId, pnp::kAnyId},
};

} // namespace

namespace pnp {

void initialize() {
    g_registry = DriverRegistry{};
    const DriverRecord kBuiltinDrivers[] = {
        {"rtl8139", 100, kRtl8139Rules, sizeof(kRtl8139Rules) / sizeof(kRtl8139Rules[0])},
        {"rtl8168", 100, kRtl8168Rules, sizeof(kRtl8168Rules) / sizeof(kRtl8168Rules[0])},
        {"virtio-net", 100, kVirtioNetRules, sizeof(kVirtioNetRules) / sizeof(kVirtioNetRules[0])},
        {"virtio-blk", 100, kVirtioBlkRules, sizeof(kVirtioBlkRules) / sizeof(kVirtioBlkRules[0])},
        {"virtio-rng", 100, kVirtioRngRules, sizeof(kVirtioRngRules) / sizeof(kVirtioRngRules[0])},
        {"virtio-gpu", 100, kVirtioGpuRules, sizeof(kVirtioGpuRules) / sizeof(kVirtioGpuRules[0])},
        {"virtio-input", 100, kVirtioInputRules, sizeof(kVirtioInputRules) / sizeof(kVirtioInputRules[0])},
        {"virtio-sound", 100, kVirtioSoundRules, sizeof(kVirtioSoundRules) / sizeof(kVirtioSoundRules[0])},
        {"ac97", 50, kAc97Rules, sizeof(kAc97Rules) / sizeof(kAc97Rules[0])},
        {"azalia", 60, kAzaliaRules, sizeof(kAzaliaRules) / sizeof(kAzaliaRules[0])},
        {"ahci", 70, kAhciRules, sizeof(kAhciRules) / sizeof(kAhciRules[0])},
        {"nvme", 70, kNvmeRules, sizeof(kNvmeRules) / sizeof(kNvmeRules[0])},
        {"ata", 40, kAtaRules, sizeof(kAtaRules) / sizeof(kAtaRules[0])},
        {"uhci", 60, kUhciRules, sizeof(kUhciRules) / sizeof(kUhciRules[0])},
        {"ohci", 60, kOhciRules, sizeof(kOhciRules) / sizeof(kOhciRules[0])},
        {"ehci", 60, kEhciRules, sizeof(kEhciRules) / sizeof(kEhciRules[0])},
        {"xhci", 60, kXhciRules, sizeof(kXhciRules) / sizeof(kXhciRules[0])},
    };
    for (const DriverRecord& drv : kBuiltinDrivers) {
        if (!g_registry.register_driver(drv)) {
            console::printf("pnp: failed to register PCI match rules for '%s'\n", drv.name);
        }
    }
    g_ready = true;
}

bool ready() {
    return g_ready;
}

PciIdentity identity_of(const pci::DeviceInfo& device) {
    PciIdentity id = {};
    id.vendor_id = device.vendor_id;
    id.device_id = device.device_id;
    id.class_code = device.class_code;
    id.subclass = device.subclass;
    id.prog_if = device.prog_if;
    id.subsystem_vendor_id = device.subsystem_vendor_id;
    id.subsystem_device_id = device.subsystem_device_id;
    return id;
}

bool pci_matches_driver(const pci::DeviceInfo& device, const char* driver_name) {
    if (!device.present || driver_name == nullptr || driver_name[0] == '\0') {
        return false;
    }
    if (!g_ready) {
        return true;
    }
    const DriverRecord* best = nullptr;
    const MatchStatus status = g_registry.select_best(identity_of(device), best);
    if (status == MatchStatus::ambiguous) {
        console::printf("pnp: ambiguous driver match for PCI %x:%x.%u (%x:%x); refused\n",
            static_cast<unsigned>(device.bus), static_cast<unsigned>(device.slot),
            static_cast<unsigned>(device.function), static_cast<unsigned>(device.vendor_id),
            static_cast<unsigned>(device.device_id));
        return false;
    }
    return status == MatchStatus::matched && best != nullptr && strcmp(best->name, driver_name) == 0;
}

bool find_pci_device(const char* driver_name, size_t from_index, pci::DeviceInfo& out, size_t& out_index) {
    if (!pci::ready() || driver_name == nullptr || driver_name[0] == '\0') {
        return false;
    }
    const size_t total = pci::device_count();
    for (size_t index = from_index; index < total; ++index) {
        pci::DeviceInfo info = {};
        if (!pci::device_info(index, info)) {
            continue;
        }
        if (pci_matches_driver(info, driver_name) && inventory::pci_available(info, driver_name)) {
            out = info;
            out_index = index;
            return true;
        }
    }
    return false;
}

const DriverRegistry& registry() {
    return g_registry;
}

} // namespace pnp
