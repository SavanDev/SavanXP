#pragma once

#include <stddef.h>
#include <stdint.h>

#include "kernel/pci.hpp"
#include "kernel/physical_memory.hpp"

namespace virtio_pci {

constexpr uint16_t kPciVendorVirtio = 0x1af4u;
constexpr uint16_t kPciCommandOffset = 0x04;
constexpr uint16_t kPciCommandMemory = 1u << 1;
constexpr uint16_t kPciCommandBusMaster = 1u << 2;
constexpr uint16_t kPciCommandInterruptDisable = 1u << 10;
// Written to msix_config / queue_msix_vector to select legacy INTx (ISR status)
// delivery when MSI-X is not in use.
constexpr uint16_t kVirtioMsiNoVector = 0xffffu;

constexpr uint8_t kPciCapabilityMsix = 0x11;
constexpr uint16_t kMsixControlEnable = 1u << 15;
constexpr uint16_t kMsixControlFunctionMask = 1u << 14;
constexpr uint32_t kMsixTableBirMask = 0x7u;
constexpr uint32_t kMsixTableEntryBytes = 16u;
// MSI message address routed to the boot CPU (APIC 0), fixed delivery, physical mode.
constexpr uint32_t kMsixMessageAddressBase = 0xfee00000u;

constexpr uint8_t kCapabilityCommonCfg = 1;
constexpr uint8_t kCapabilityNotifyCfg = 2;
constexpr uint8_t kCapabilityIsrCfg = 3;
constexpr uint8_t kCapabilityDeviceCfg = 4;

constexpr uint8_t kStatusAcknowledge = 1u << 0;
constexpr uint8_t kStatusDriver = 1u << 1;
constexpr uint8_t kStatusDriverOk = 1u << 2;
constexpr uint8_t kStatusFeaturesOk = 1u << 3;
constexpr uint8_t kStatusFailed = 1u << 7;

constexpr uint32_t kFeatureVersion1Word = 1u;
constexpr uint32_t kFeatureVersion1Bit = 1u << 0;

constexpr uint16_t kDescriptorFlagNext = 1u << 0;
constexpr uint16_t kDescriptorFlagWrite = 1u << 1;

struct [[gnu::packed]] CommonCfg {
    uint32_t device_feature_select;
    uint32_t device_feature;
    uint32_t driver_feature_select;
    uint32_t driver_feature;
    uint16_t msix_config;
    uint16_t num_queues;
    uint8_t device_status;
    uint8_t config_generation;
    uint16_t queue_select;
    uint16_t queue_size;
    uint16_t queue_msix_vector;
    uint16_t queue_enable;
    uint16_t queue_notify_off;
    uint64_t queue_desc;
    uint64_t queue_driver;
    uint64_t queue_device;
};

struct [[gnu::packed]] Descriptor {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct [[gnu::packed]] AvailHeader {
    uint16_t flags;
    uint16_t idx;
};

struct [[gnu::packed]] UsedElement {
    uint32_t id;
    uint32_t len;
};

struct [[gnu::packed]] UsedHeader {
    uint16_t flags;
    uint16_t idx;
};

struct MappedBar {
    bool mapped;
    pci::BarInfo info;
    uint8_t* base;
};

struct CapabilityView {
    bool valid;
    // Indice del BAR dentro de device.bars[], no un puntero a el. Device se
    // copia por valor -- un driver puede inicializar en un Device local y
    // publicarlo en su global solo si el intento resulto ser de otro tipo --
    // y un puntero al bars[] de origen quedaria apuntando a un frame de pila
    // ya muerto: base (que si se copia bien, por ser un puntero) quedaria bien
    // mientras bar->base, que se relee desde el frame muerto, seria cualquier
    // cosa. El BAR se resuelve por indice contra el Device que se esta usando.
    uint8_t bar_index;
    uint8_t* base;
    uint32_t offset_within_bar;
    uint32_t length;
    uint32_t extra;
};

struct Device {
    pci::DeviceInfo pci_device;
    MappedBar bars[6];
    CapabilityView common_view;
    CapabilityView notify_view;
    CapabilityView isr_view;
    CapabilityView device_view;
    bool ready;
    // MSI-X table index assigned to the queues / config vector, or
    // kVirtioMsiNoVector when MSI-X is not in use (legacy INTx / polling).
    uint16_t msix_vector;
};

struct QueueLayout {
    uint16_t size;
    size_t desc_offset;
    size_t avail_offset;
    size_t used_offset;
    size_t ring_bytes;
    size_t extra_offset;
    size_t total_bytes;
};

struct Queue {
    memory::PageAllocation allocation;
    QueueLayout layout;
    uint16_t index;
    uint16_t size;
    uint16_t notify_off;
    uint16_t last_used_index;
    uint16_t next_avail_index;
    bool enabled;
};

void memory_barrier();
size_t align_up(size_t value, size_t alignment);
// Los campos MMIO de 64 bits del device se tocan en DOS mitades de 32 bits, la
// baja primero: el spec de virtio (4.1.3.1) solo garantiza accesos del ancho
// natural de cada campo, y el unico acceso portable a uno de 64 bits es de a 32
// -- es lo que hace el driver de Linux. Un movq de 8 bytes de una sola vez lo
// parte QEMU por su cuenta, pero VirtualBox lo rechaza y se lleva puesta la VM
// entera con un guru meditation, asi que nadie escribe estos campos a mano.
void write_mmio_u64(volatile uint64_t& field, uint64_t value);
uint64_t read_mmio_u64(const volatile uint64_t& field);
bool looks_like_modern_device(const pci::DeviceInfo& info, uint16_t modern_device_id, uint16_t subsystem_device_id);
bool find_modern_device(uint16_t modern_device_id, uint16_t subsystem_device_id, pci::DeviceInfo& info);
// Como find_modern_device, pero arranca la busqueda en start_index y, si
// encuentra, deja en found_index el indice de pci:: del match para que el
// caller pueda seguir buscando otro device del mismo tipo desde found_index+1
// (varios devices virtio-input coexistiendo: tablet + teclado, por ejemplo).
bool find_modern_device_from(size_t start_index, uint16_t modern_device_id, uint16_t subsystem_device_id, pci::DeviceInfo& info, size_t& found_index);
bool initialize_device(const pci::DeviceInfo& pci_device, bool require_device_cfg, Device& device);
// Start and stop (docs/kernel/DRIVER_LIFECYCLE.md). quiesce_device resets
// the device, waits for its status to read back 0, after which it uses no
// queue, and turns bus mastering off; true only when both read back. A device
// that never initialized is quiet already.
bool quiesce_device(Device& device);
// The same reset, whether or not the device reads as quiet already: what a
// recover runs on a device whose stop failed. A device that does not read
// back stays ready, so the next quiesce tries again.
bool reset_device(Device& device);
// Gives back the function initialize_device claimed, as a failed start when
// `failed` (inventory::pci_release_failed), and clears `device`. Its register
// windows stay mapped for the next start (vm::map_device_registers).
void release_device(Device& device, const char* driver, bool failed);
// Frees what setup_queue allocated and clears `queue`; only once the device
// is quiet.
void release_queue(Queue& queue);
// Enable MSI-X on the device and route table entry 0 to the given local-APIC
// vector (delivered to the boot CPU). On success device.msix_vector becomes 0 so
// subsequent setup_queue() calls bind the queues to that vector. Returns false
// (leaving device.msix_vector at kVirtioMsiNoVector) if MSI-X is unavailable.
bool enable_msix(Device& device, uint8_t apic_vector);
// enable_msix undone: table entry 0 masked, MSI-X off with the function
// masked, device.msix_vector back to kVirtioMsiNoVector. The vector's
// handler is the caller's to take back. The IOMMU's entry for the vector
// stays (there is no call to revoke one yet); with MSI-X off the device
// cannot use it.
void disable_msix(Device& device);
volatile CommonCfg* common_cfg(Device& device);
const volatile CommonCfg* common_cfg(const Device& device);
uint8_t* device_cfg_base(Device& device);
const uint8_t* device_cfg_base(const Device& device);
uint8_t read_isr_status(Device& device);
void set_device_status(Device& device, uint8_t status);
uint8_t device_status(const Device& device);
bool negotiate_features(Device& device, uint32_t driver_features_word0, uint32_t driver_features_word1);
void fail_device(Device& device);
uint16_t choose_queue_size(uint16_t maximum, uint16_t limit);
QueueLayout build_queue_layout(uint16_t size, size_t extra_bytes, size_t extra_alignment);
bool setup_queue(Device& device, uint16_t queue_index, uint16_t queue_limit, size_t extra_bytes, size_t extra_alignment, Queue& queue);
Descriptor* queue_descriptors(Queue& queue);
const Descriptor* queue_descriptors(const Queue& queue);
AvailHeader* queue_avail_header(Queue& queue);
uint16_t* queue_avail_ring(Queue& queue);
UsedHeader* queue_used_header(Queue& queue);
const UsedHeader* queue_used_header(const Queue& queue);
UsedElement* queue_used_ring(Queue& queue);
const UsedElement* queue_used_ring(const Queue& queue);
uint8_t* queue_extra(Queue& queue, size_t offset = 0);
const uint8_t* queue_extra(const Queue& queue, size_t offset = 0);
uint64_t queue_extra_physical(const Queue& queue, size_t offset = 0);
void notify_queue(Device& device, const Queue& queue);
bool submit_descriptor_head(Queue& queue, uint16_t head);

} // namespace virtio_pci
