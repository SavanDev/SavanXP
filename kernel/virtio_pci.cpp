#include "kernel/virtio_pci.hpp"

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/inventory.hpp"
#include "kernel/iommu.hpp"
#include "kernel/string.hpp"
#include "kernel/vmm.hpp"

namespace virtio_pci {

namespace {
// Register reads to wait for a reset to read back: generous, since each is a
// VM exit under virtualization.
constexpr uint32_t kResetSpins = 1000000u;
} // namespace

void memory_barrier() {
    arch::memory_barrier();
}

void write_mmio_u64(volatile uint64_t& field, uint64_t value) {
    volatile uint32_t* halves = reinterpret_cast<volatile uint32_t*>(&field);
    halves[0] = static_cast<uint32_t>(value);
    halves[1] = static_cast<uint32_t>(value >> 32);
}

uint64_t read_mmio_u64(const volatile uint64_t& field) {
    const volatile uint32_t* halves = reinterpret_cast<const volatile uint32_t*>(&field);
    const uint32_t low = halves[0];
    const uint32_t high = halves[1];
    return (static_cast<uint64_t>(high) << 32) | static_cast<uint64_t>(low);
}

size_t align_up(size_t value, size_t alignment) {
    const size_t mask = alignment - 1;
    return (value + mask) & ~mask;
}

bool looks_like_modern_device(const pci::DeviceInfo& info, uint16_t modern_device_id, uint16_t subsystem_device_id) {
    if (!info.present || info.vendor_id != kPciVendorVirtio) {
        return false;
    }
    return info.device_id == modern_device_id || info.subsystem_device_id == subsystem_device_id;
}

bool find_modern_device_from(size_t start_index, uint16_t modern_device_id, uint16_t subsystem_device_id, pci::DeviceInfo& info, size_t& found_index) {
    for (size_t index = start_index; index < pci::device_count(); ++index) {
        pci::DeviceInfo candidate = {};
        if (!pci::device_info(index, candidate)) {
            continue;
        }
        if (looks_like_modern_device(candidate, modern_device_id, subsystem_device_id)) {
            info = candidate;
            found_index = index;
            return true;
        }
    }
    return false;
}

bool find_modern_device(uint16_t modern_device_id, uint16_t subsystem_device_id, pci::DeviceInfo& info) {
    size_t found_index = 0;
    return find_modern_device_from(0, modern_device_id, subsystem_device_id, info, found_index);
}

static bool map_bar(Device& device, uint8_t bar_index, MappedBar*& mapped) {
    mapped = nullptr;
    if (bar_index >= 6) {
        return false;
    }

    MappedBar& bar = device.bars[bar_index];
    if (bar.mapped) {
        mapped = &bar;
        return true;
    }

    if (!pci::bar_info(device.pci_device, bar_index, bar.info) || bar.info.io_space ||
        !inventory::pci_claim_bar(device.pci_device, bar.info)) {
        return false;
    }

    // Kept for the rest of the boot and given back on the next start
    // (docs/kernel/DRIVER_LIFECYCLE.md).
    void* virtual_base = nullptr;
    if (!vm::map_device_registers(
            bar.info.base,
            static_cast<size_t>(bar.info.size),
            vm::kPageWriteThrough | vm::kPageCacheDisable,
            &virtual_base)) {
        return false;
    }

    bar.base = reinterpret_cast<uint8_t*>(virtual_base);
    bar.mapped = true;
    mapped = &bar;
    return true;
}

static bool resolve_capability(Device& device, uint8_t cfg_type, bool required, CapabilityView& view) {
    view = {};

    pci::VendorCapabilityInfo capability = {};
    if (!pci::find_vendor_capability(device.pci_device, cfg_type, capability)) {
        return !required;
    }

    MappedBar* mapped_bar = nullptr;
    if (!map_bar(device, capability.bar_index, mapped_bar) || mapped_bar == nullptr) {
        return false;
    }
    if (capability.capability_offset >= mapped_bar->info.size ||
        capability.capability_offset + capability.capability_length > mapped_bar->info.size) {
        return false;
    }

    view.valid = true;
    view.bar_index = static_cast<uint8_t>(capability.bar_index);
    view.base = mapped_bar->base + capability.capability_offset;
    view.offset_within_bar = capability.capability_offset;
    view.length = capability.capability_length;
    view.extra = capability.extra;
    return true;
}

// The driver's name in the hardware inventory, from the virtio device type:
// the modern ID's offset from 0x1040, or a transitional device's subsystem.
static const char* inventory_driver_name(const pci::DeviceInfo& info, uint32_t& device_class) {
    const uint16_t type = info.device_id >= 0x1040u ? static_cast<uint16_t>(info.device_id - 0x1040u)
                                                    : info.subsystem_device_id;
    device_class = SXN_DEVICE_CLASS_UNKNOWN;
    switch (type) {
        case 1: return "virtio-net";
        case 2: return "virtio-blk";
        case 4:
            // Its class code (0xff) says nothing; it is an entropy source.
            device_class = SXN_DEVICE_CLASS_SYSTEM;
            return "virtio-rng";
        case 16: return "virtio-gpu";
        case 18: return "virtio-input";
        case 25: return "virtio-sound";
        default: return "virtio";
    }
}

bool initialize_device(const pci::DeviceInfo& pci_device, bool require_device_cfg, Device& device) {
    // Taken from here on: DRIVER_OK says it started, fail_device() that it
    // did not. Refused, `device` stays cleared, so a fail_device() on it
    // reports nothing about a function another driver holds.
    memset(&device, 0, sizeof(device));
    uint32_t device_class = SXN_DEVICE_CLASS_UNKNOWN;
    const char* driver = inventory_driver_name(pci_device, device_class);
    if (!inventory::pci_claim(pci_device, driver, device_class)) {
        return false;
    }
    device.pci_device = pci_device;
    device.msix_vector = kVirtioMsiNoVector;

    if (!resolve_capability(device, kCapabilityCommonCfg, true, device.common_view) ||
        !resolve_capability(device, kCapabilityNotifyCfg, true, device.notify_view) ||
        !resolve_capability(device, kCapabilityDeviceCfg, require_device_cfg, device.device_view)) {
        memset(&device, 0, sizeof(device));
        return false;
    }
    (void)resolve_capability(device, kCapabilityIsrCfg, false, device.isr_view);

    uint16_t command = pci::read_config_u16(device.pci_device.bus, device.pci_device.slot, device.pci_device.function, kPciCommandOffset);
    command = static_cast<uint16_t>(command | kPciCommandMemory | kPciCommandBusMaster);
    // Clear the Interrupt Disable bit so the device can assert legacy INTx; we
    // drive completions by interrupt, falling back to polling if none arrive.
    command = static_cast<uint16_t>(command & ~kPciCommandInterruptDisable);
    pci::write_config_u16(device.pci_device.bus, device.pci_device.slot, device.pci_device.function, kPciCommandOffset, command);
    device.ready = true;
    return true;
}

bool quiesce_device(Device& device) {
    return !device.ready || reset_device(device);
}

bool reset_device(Device& device) {
    // A reset stops every queue: the device uses no buffer after it reads
    // back 0 (virtio 1.x, 2.4 and 4.1.4.3.2).
    common_cfg(device)->device_status = 0;
    bool reset = false;
    for (uint32_t spin = 0; spin < kResetSpins && !reset; ++spin) {
        memory_barrier();
        reset = common_cfg(device)->device_status == 0;
    }
    const pci::DeviceInfo& pci_device = device.pci_device;
    const uint16_t command = pci::read_config_u16(pci_device.bus, pci_device.slot, pci_device.function, kPciCommandOffset);
    pci::write_config_u16(pci_device.bus, pci_device.slot, pci_device.function, kPciCommandOffset,
        static_cast<uint16_t>(command & ~kPciCommandBusMaster));
    const bool no_master = (pci::read_config_u16(pci_device.bus, pci_device.slot, pci_device.function,
        kPciCommandOffset) & kPciCommandBusMaster) == 0;
    const bool quiet = reset && no_master;
    if (quiet) {
        device.ready = false;
    }
    return quiet;
}

void release_device(Device& device, const char* driver, bool failed) {
    if (device.pci_device.present) {
        if (failed) {
            (void)inventory::pci_release_failed(device.pci_device, driver);
        } else {
            (void)inventory::pci_release(device.pci_device, driver);
        }
    }
    memset(&device, 0, sizeof(device));
}

void release_queue(Queue& queue) {
    if (queue.allocation.physical_address != 0) {
        (void)memory::free_allocation(queue.allocation);
    }
    memset(&queue, 0, sizeof(queue));
}

bool enable_msix(Device& device, uint8_t apic_vector) {
    uint8_t cap = 0;
    if (!pci::find_capability(device.pci_device, kPciCapabilityMsix, cap)) {
        console::write_line("virtio-pci: msi-x capability absent");
        return false;
    }

    const uint8_t bus = device.pci_device.bus;
    const uint8_t slot = device.pci_device.slot;
    const uint8_t function = device.pci_device.function;

    const uint16_t control = pci::read_config_u16(bus, slot, function, static_cast<uint8_t>(cap + 2));
    const uint32_t table = pci::read_config_u32(bus, slot, function, static_cast<uint8_t>(cap + 4));
    const uint8_t bir = static_cast<uint8_t>(table & kMsixTableBirMask);
    const uint32_t table_offset = table & ~kMsixTableBirMask;

    MappedBar* mapped_bar = nullptr;
    if (!map_bar(device, bir, mapped_bar) || mapped_bar == nullptr) {
        console::printf("virtio-pci: msi-x bar %u map failed\n", static_cast<unsigned>(bir));
        return false;
    }
    if (static_cast<uint64_t>(table_offset) + kMsixTableEntryBytes > mapped_bar->info.size) {
        console::printf("virtio-pci: msi-x table offset 0x%x beyond bar size 0x%llx\n",
            static_cast<unsigned>(table_offset),
            static_cast<unsigned long long>(mapped_bar->info.size));
        return false;
    }

    // With interrupt remapping on, the IOMMU delivers only the vectors it was
    // told about; format_msi produces compatibility format on AMD-Vi and
    // remappable format on VT-d.
    uint64_t msi_address = kMsixMessageAddressBase;
    uint32_t msi_data = apic_vector;
    if (!iommu::format_msi(device.pci_device, apic_vector, 0, msi_address, msi_data)) {
        console::printf("virtio-pci: the IOMMU did not take msi-x vector %u\n", static_cast<unsigned>(apic_vector));
        return false;
    }

    // Program table entry 0: route to apic_vector on the boot CPU, then unmask.
    volatile uint32_t* entry = reinterpret_cast<volatile uint32_t*>(mapped_bar->base + table_offset);
    entry[0] = static_cast<uint32_t>(msi_address);
    entry[1] = static_cast<uint32_t>(msi_address >> 32);
    entry[2] = msi_data;
    memory_barrier();
    entry[3] = 0u;
    memory_barrier();

    const uint16_t enabled = static_cast<uint16_t>((control | kMsixControlEnable) & ~kMsixControlFunctionMask);
    pci::write_config_u16(bus, slot, function, static_cast<uint8_t>(cap + 2), enabled);

    device.msix_vector = 0u;
    return true;
}

void disable_msix(Device& device) {
    uint8_t cap = 0;
    if (device.msix_vector == kVirtioMsiNoVector || !pci::find_capability(device.pci_device, kPciCapabilityMsix, cap)) {
        device.msix_vector = kVirtioMsiNoVector;
        return;
    }
    const uint8_t bus = device.pci_device.bus;
    const uint8_t slot = device.pci_device.slot;
    const uint8_t function = device.pci_device.function;
    const uint16_t control = pci::read_config_u16(bus, slot, function, static_cast<uint8_t>(cap + 2));
    const uint32_t table = pci::read_config_u32(bus, slot, function, static_cast<uint8_t>(cap + 4));
    MappedBar* mapped_bar = nullptr;
    if (map_bar(device, static_cast<uint8_t>(table & kMsixTableBirMask), mapped_bar) && mapped_bar != nullptr) {
        // Entry 0's vector control: masked.
        volatile uint32_t* entry =
            reinterpret_cast<volatile uint32_t*>(mapped_bar->base + (table & ~kMsixTableBirMask));
        entry[3] = 1u;
        memory_barrier();
    }
    pci::write_config_u16(bus, slot, function, static_cast<uint8_t>(cap + 2),
        static_cast<uint16_t>((control | kMsixControlFunctionMask) & ~kMsixControlEnable));
    device.msix_vector = kVirtioMsiNoVector;
}

volatile CommonCfg* common_cfg(Device& device) {
    return reinterpret_cast<volatile CommonCfg*>(device.common_view.base);
}

const volatile CommonCfg* common_cfg(const Device& device) {
    return reinterpret_cast<const volatile CommonCfg*>(device.common_view.base);
}

uint8_t* device_cfg_base(Device& device) {
    return device.device_view.base;
}

const uint8_t* device_cfg_base(const Device& device) {
    return device.device_view.base;
}

uint8_t read_isr_status(Device& device) {
    if (!device.isr_view.valid || device.isr_view.base == nullptr) {
        return 0;
    }
    return *reinterpret_cast<volatile uint8_t*>(device.isr_view.base);
}

void set_device_status(Device& device, uint8_t status) {
    common_cfg(device)->device_status = status;
    if ((status & kStatusFailed) == 0 && (status & kStatusDriverOk) != 0 && device.pci_device.present) {
        inventory::pci_started(device.pci_device);
    }
}

uint8_t device_status(const Device& device) {
    return common_cfg(device)->device_status;
}

bool negotiate_features(Device& device, uint32_t driver_features_word0, uint32_t driver_features_word1) {
    volatile CommonCfg* cfg = common_cfg(device);
    cfg->device_feature_select = 0;
    memory_barrier();
    const uint32_t device_features_word0 = cfg->device_feature;
    cfg->device_feature_select = kFeatureVersion1Word;
    memory_barrier();
    const uint32_t device_features_word1 = cfg->device_feature;

    if ((device_features_word1 & kFeatureVersion1Bit) == 0) {
        return false;
    }
    if ((driver_features_word0 & ~device_features_word0) != 0 ||
        (driver_features_word1 & ~device_features_word1) != 0) {
        return false;
    }

    cfg->driver_feature_select = 0;
    cfg->driver_feature = driver_features_word0;
    cfg->driver_feature_select = kFeatureVersion1Word;
    cfg->driver_feature = driver_features_word1;
    memory_barrier();

    set_device_status(device, static_cast<uint8_t>(device_status(device) | kStatusFeaturesOk));
    memory_barrier();
    return (device_status(device) & kStatusFeaturesOk) != 0;
}

void fail_device(Device& device) {
    if (device.ready) {
        set_device_status(device, static_cast<uint8_t>(device_status(device) | kStatusFailed));
    }
    device.ready = false;
    if (device.pci_device.present) {
        inventory::pci_failed(device.pci_device);
    }
}

uint16_t choose_queue_size(uint16_t maximum, uint16_t limit) {
    if (maximum == 0 || limit == 0) {
        return 0;
    }

    uint16_t chosen = maximum > limit ? limit : maximum;
    uint16_t power_of_two = 1;
    while (static_cast<uint16_t>(power_of_two << 1) != 0 &&
           static_cast<uint16_t>(power_of_two << 1) <= chosen) {
        power_of_two = static_cast<uint16_t>(power_of_two << 1);
    }
    return power_of_two;
}

QueueLayout build_queue_layout(uint16_t size, size_t extra_bytes, size_t extra_alignment) {
    QueueLayout layout = {};
    layout.size = size;
    layout.desc_offset = 0;
    layout.avail_offset = sizeof(Descriptor) * size;
    layout.used_offset = align_up(layout.avail_offset + sizeof(AvailHeader) + (sizeof(uint16_t) * size), 4);
    layout.ring_bytes = layout.used_offset + sizeof(UsedHeader) + (sizeof(UsedElement) * size);
    layout.extra_offset = align_up(layout.ring_bytes, extra_alignment != 0 ? extra_alignment : 1);
    layout.total_bytes = layout.extra_offset + extra_bytes;
    return layout;
}

bool setup_queue(Device& device, uint16_t queue_index, uint16_t queue_limit, size_t extra_bytes, size_t extra_alignment, Queue& queue) {
    memset(&queue, 0, sizeof(queue));

    volatile CommonCfg* cfg = common_cfg(device);
    cfg->queue_select = queue_index;
    memory_barrier();

    // Bind this queue and the device config-change vector to the device's MSI-X
    // table entry, or to kVirtioMsiNoVector (legacy INTx) when MSI-X is not set up.
    cfg->queue_msix_vector = device.msix_vector;
    cfg->msix_config = device.msix_vector;
    memory_barrier();

    const uint16_t chosen_size = choose_queue_size(cfg->queue_size, queue_limit);
    if (chosen_size == 0) {
        return false;
    }

    queue.layout = build_queue_layout(chosen_size, extra_bytes, extra_alignment);
    const uint64_t page_count = static_cast<uint64_t>((queue.layout.total_bytes + memory::kPageSize - 1) / memory::kPageSize);
    if (!memory::allocate_contiguous_pages(page_count, queue.allocation)) {
        return false;
    }
    memset(queue.allocation.virtual_address, 0, queue.allocation.page_count * memory::kPageSize);

    queue.index = queue_index;
    queue.size = chosen_size;
    queue.notify_off = cfg->queue_notify_off;
    queue.last_used_index = 0;
    queue.next_avail_index = 0;

    cfg->queue_size = chosen_size;
    memory_barrier();
    write_mmio_u64(cfg->queue_desc, queue.allocation.physical_address + queue.layout.desc_offset);
    write_mmio_u64(cfg->queue_driver, queue.allocation.physical_address + queue.layout.avail_offset);
    write_mmio_u64(cfg->queue_device, queue.allocation.physical_address + queue.layout.used_offset);
    cfg->queue_enable = 1;
    memory_barrier();

    queue.enabled = cfg->queue_enable != 0;
    return queue.enabled;
}

Descriptor* queue_descriptors(Queue& queue) {
    return reinterpret_cast<Descriptor*>(static_cast<uint8_t*>(queue.allocation.virtual_address) + queue.layout.desc_offset);
}

const Descriptor* queue_descriptors(const Queue& queue) {
    return reinterpret_cast<const Descriptor*>(static_cast<const uint8_t*>(queue.allocation.virtual_address) + queue.layout.desc_offset);
}

AvailHeader* queue_avail_header(Queue& queue) {
    return reinterpret_cast<AvailHeader*>(static_cast<uint8_t*>(queue.allocation.virtual_address) + queue.layout.avail_offset);
}

uint16_t* queue_avail_ring(Queue& queue) {
    return reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(queue.allocation.virtual_address) + queue.layout.avail_offset + sizeof(AvailHeader));
}

UsedHeader* queue_used_header(Queue& queue) {
    return reinterpret_cast<UsedHeader*>(static_cast<uint8_t*>(queue.allocation.virtual_address) + queue.layout.used_offset);
}

const UsedHeader* queue_used_header(const Queue& queue) {
    return reinterpret_cast<const UsedHeader*>(static_cast<const uint8_t*>(queue.allocation.virtual_address) + queue.layout.used_offset);
}

UsedElement* queue_used_ring(Queue& queue) {
    return reinterpret_cast<UsedElement*>(static_cast<uint8_t*>(queue.allocation.virtual_address) + queue.layout.used_offset + sizeof(UsedHeader));
}

const UsedElement* queue_used_ring(const Queue& queue) {
    return reinterpret_cast<const UsedElement*>(static_cast<const uint8_t*>(queue.allocation.virtual_address) + queue.layout.used_offset + sizeof(UsedHeader));
}

uint8_t* queue_extra(Queue& queue, size_t offset) {
    return static_cast<uint8_t*>(queue.allocation.virtual_address) + queue.layout.extra_offset + offset;
}

const uint8_t* queue_extra(const Queue& queue, size_t offset) {
    return static_cast<const uint8_t*>(queue.allocation.virtual_address) + queue.layout.extra_offset + offset;
}

uint64_t queue_extra_physical(const Queue& queue, size_t offset) {
    return queue.allocation.physical_address + queue.layout.extra_offset + offset;
}

void notify_queue(Device& device, const Queue& queue) {
    // notify_off_multiplier == 0 es valido (todas las colas comparten la misma
    // direccion de notify), asi que no se exige extra != 0.
    if (!device.notify_view.valid) {
        return;
    }

    // El BAR se busca por indice contra *este* Device, no contra el que
    // resolvio la capacidad: Device se copia por valor y un puntero guardado en
    // la vista quedaria apuntando al original. Con notify_off == 0 -- el caso
    // del unico notify que usa el arbol -- el BAR del notify es el del indice
    // que guardo la vista, y el offset de la capacidad es lo que lo separa del
    // inicio del BAR.
    const MappedBar& bar = device.bars[device.notify_view.bar_index];
    if (!bar.mapped || bar.base == nullptr) {
        return;
    }

    volatile uint16_t* notify = reinterpret_cast<volatile uint16_t*>(
        bar.base + device.notify_view.offset_within_bar + (queue.notify_off * device.notify_view.extra)
    );
    *notify = queue.index;
}

bool submit_descriptor_head(Queue& queue, uint16_t head) {
    if (!queue.enabled || queue.size == 0 || head >= queue.size) {
        return false;
    }

    uint16_t* ring = queue_avail_ring(queue);
    AvailHeader* avail = queue_avail_header(queue);
    ring[queue.next_avail_index % queue.size] = head;
    queue.next_avail_index = static_cast<uint16_t>(queue.next_avail_index + 1);
    memory_barrier();
    avail->idx = queue.next_avail_index;
    return true;
}

} // namespace virtio_pci
