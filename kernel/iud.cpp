// Kernel IUD device claim, teardown and non-blocking NIC proxy (include/kernel/iud.hpp).

#include "kernel/iud.hpp"

#include "abi/savanxp_abi.h"
#include "arch/cpu.hpp"
#include "arch/x86/io.hpp"
#include "kernel/console.hpp"
#include "kernel/dma.hpp"
#include "kernel/inventory.hpp"
#include "kernel/ioapic.hpp"
#include "kernel/iommu.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/net.hpp"
#include "kernel/nic.hpp"
#include "kernel/pci.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/process.hpp"
#include "kernel/smp.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/timer.hpp"
#include "kernel/uacpi_glue.hpp"
#include "kernel/usb.hpp"

namespace iud {

namespace {

using namespace arch::x86::port_io;

constexpr uint16_t kPciCommandOffset = 0x04;
constexpr uint16_t kPciCommandIo = 1u << 0;
constexpr uint16_t kPciCommandMemory = 1u << 1;
constexpr uint16_t kPciCommandBusMaster = 1u << 2;
constexpr uint16_t kPciCommandIntxDisable = 1u << 10;

constexpr size_t kMaxClaims = 8;
constexpr size_t kMaxDmaSlots = 16;
constexpr uint64_t kIrqRearmDeadlineMs = 500;

bool g_require_confinement = false;

struct ClaimBar {
    bool mapped = false;
    bool io_space = false;
    uint16_t io_base = 0;
    uint64_t phys_base = 0;
    uint64_t length = 0;
};

struct ClaimDmaSlot {
    bool used = false;
    dma::Buffer buf = {};
    object::SectionObject* section = nullptr;
};

} // namespace

struct ClaimObject {
    object::Header header = {};
    bool in_use = false;
    bool is_usb = false;
    uint8_t slot_index = 0;
    bool confined = false;
    bool faulted = false;

    uint32_t instance_id = 0;
    char driver_name[SXN_DEVICE_DRIVER_CAPACITY] = {};
    pci::DeviceInfo pci = {};
    usb::client::Claim usb_claim = {};
    dma::Context dma;

    ClaimBar bars[6] = {};
    ClaimDmaSlot dma_slots[kMaxDmaSlots] = {};

    // INTx delivery: masked in PCI Command on fire, re-armed by host.
    bool irq_active = false;
    uint32_t irq_gsi = 0;
    uint8_t irq_vector = 0;
    uint64_t irq_masked_since_ms = 0;
    object::EventObject* irq_event = nullptr;

    // Optional NIC class proxy state.
    bool nic_attached = false;
    object::SectionObject* nic_ring_section = nullptr;
    sxn_nic_ring* nic_ring = nullptr;
    object::EventObject* nic_tx_event = nullptr;
};

namespace {

ClaimObject g_claims[kMaxClaims] = {};

// Active NIC proxy binding (nic:: drives one NIC at a time).
ClaimObject* g_nic_claim = nullptr;
nic::Events g_nic_events = {};

void iud_dma_fault(void* context, uint16_t, uint64_t device_address, bool write) {
    auto* claim = static_cast<ClaimObject*>(context);
    if (claim == nullptr || !claim->in_use || claim->faulted) {
        return;
    }
    claim->faulted = true;
    const uint16_t cmd = pci::read_config_u16(claim->pci.bus, claim->pci.slot, claim->pci.function, kPciCommandOffset);
    pci::write_config_u16(claim->pci.bus, claim->pci.slot, claim->pci.function, kPciCommandOffset,
        static_cast<uint16_t>((cmd & ~kPciCommandBusMaster) | kPciCommandIntxDisable));
    iommu::block(claim->pci);
    if (claim->nic_ring != nullptr) {
        claim->nic_ring->link_up = 0;
        claim->nic_ring->bring_up_failed = 1;
    }
    if (claim->nic_tx_event != nullptr) {
        object::set_event(claim->nic_tx_event);
        process::notify_object_signal(&claim->nic_tx_event->header);
    }
    inventory::pci_failed(claim->pci);
    console::printf("iud: %s %x:%x.%u DMA %s fault at 0x%llx; device stopped and blocked\n",
        claim->driver_name, static_cast<unsigned>(claim->pci.bus), static_cast<unsigned>(claim->pci.slot),
        static_cast<unsigned>(claim->pci.function), write ? "write" : "read", device_address);
}

template <size_t Slot>
void iud_irq_trampoline() {
    ClaimObject& claim = g_claims[Slot];
    if (!claim.in_use || !claim.irq_active) {
        return;
    }
    // Mask the function's INTx line immediately (mask-deliver-rearm) so a
    // level-triggered line cannot storm while the user host is woken.
    const uint16_t cmd = pci::read_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset);
    pci::write_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset,
        static_cast<uint16_t>(cmd | kPciCommandIntxDisable));
    if (claim.irq_masked_since_ms == 0) {
        claim.irq_masked_since_ms = timer::monotonic_ms();
    }
    if (claim.irq_event != nullptr) {
        object::set_event(claim.irq_event);
        process::notify_object_signal(&claim.irq_event->header);
    }
}

using RawIrqFn = void (*)();
constexpr RawIrqFn kIrqTrampolines[kMaxClaims] = {
    &iud_irq_trampoline<0>, &iud_irq_trampoline<1>, &iud_irq_trampoline<2>, &iud_irq_trampoline<3>,
    &iud_irq_trampoline<4>, &iud_irq_trampoline<5>, &iud_irq_trampoline<6>, &iud_irq_trampoline<7>,
};

// --- Non-blocking kernel NIC proxy ------------------------------------------

void proxy_signal_host(ClaimObject& claim) {
    if (claim.nic_tx_event != nullptr) {
        net::defer_object_signal(&claim.nic_tx_event->header);
    }
}

void proxy_drain_rx(ClaimObject& claim) {
    if (claim.nic_ring == nullptr || g_nic_events.frame == nullptr) {
        return;
    }
    sxn_nic_ring& ring = *claim.nic_ring;
    for (size_t budget = 0; budget < SXN_NIC_RING_SLOTS; ++budget) {
        const uint32_t head = ring.rx_head;
        const uint32_t tail = ring.rx_tail;
        if (head == tail) {
            break;
        }
        const sxn_nic_ring_slot& slot = ring.rx[head % SXN_NIC_RING_SLOTS];
        const uint32_t len = slot.length;
        if (len > 0 && len <= SXN_NIC_FRAME_CAPACITY) {
            g_nic_events.frame(slot.data, len);
        }
        arch::memory_barrier();
        ring.rx_head = head + 1;
    }
}

void proxy_attach(const nic::Events& events) {
    g_nic_events = events;
}

int proxy_prepare() {
    if (g_nic_claim == nullptr || !g_nic_claim->in_use || g_nic_claim->nic_ring == nullptr || g_nic_claim->faulted) {
        return -SX_EIO;
    }
    sxn_nic_ring& ring = *g_nic_claim->nic_ring;
    if (ring.link_up != 0) {
        return 0;
    }
    if (ring.bring_up_failed != 0) {
        return -SX_EIO;
    }
    if (ring.bring_up_requested == 0) {
        ring.bring_up_requested = 1;
        arch::store_barrier();
        proxy_signal_host(*g_nic_claim);
    }
    return -SX_EAGAIN;
}

bool proxy_bring_up() {
    const uint64_t deadline = timer::monotonic_ns() + 2000000000ull;
    for (;;) {
        const int st = proxy_prepare();
        if (st == 0) {
            return true;
        }
        if (st != -SX_EAGAIN) {
            return false;
        }
        if (timer::monotonic_ns() >= deadline) {
            return false;
        }
        if (smp::kernel_locked_here()) {
            net::ScopedNetUnlock net_unlock;
            smp::wait_for_interrupt();
        } else {
            arch::lock_spin_hint();
        }
    }
}

bool proxy_is_up() {
    return g_nic_claim != nullptr && g_nic_claim->in_use && !g_nic_claim->faulted &&
        g_nic_claim->nic_ring != nullptr && g_nic_claim->nic_ring->link_up != 0;
}

const uint8_t* proxy_mac() {
    static uint8_t zero_mac[6] = {};
    if (g_nic_claim == nullptr || g_nic_claim->nic_ring == nullptr) {
        return zero_mac;
    }
    return g_nic_claim->nic_ring->mac;
}

bool proxy_transmit(const void* frame, size_t length) {
    if (!proxy_is_up() || frame == nullptr || length == 0 || length > SXN_NIC_FRAME_CAPACITY) {
        return false;
    }
    sxn_nic_ring& ring = *g_nic_claim->nic_ring;
    const uint32_t head = ring.tx_head;
    const uint32_t tail = ring.tx_tail;
    if (tail - head >= SXN_NIC_RING_SLOTS) {
        // Ring full: never wait for the host.
        return false;
    }
    sxn_nic_ring_slot& slot = ring.tx[tail % SXN_NIC_RING_SLOTS];
    memcpy(slot.data, frame, length);
    slot.length = static_cast<uint32_t>(length);
    slot.flags = 0;
    arch::store_barrier();
    ring.tx_tail = tail + 1;
    proxy_signal_host(*g_nic_claim);
    return true;
}

void proxy_poll_receive() {
    if (g_nic_claim != nullptr && g_nic_claim->in_use && g_nic_claim->nic_ring != nullptr) {
        proxy_drain_rx(*g_nic_claim);
    }
}

void proxy_get_stats(nic::Stats& stats) {
    if (g_nic_claim == nullptr || g_nic_claim->nic_ring == nullptr) {
        stats = {};
        return;
    }
    const sxn_nic_ring& ring = *g_nic_claim->nic_ring;
    stats.tx_frames = ring.tx_frames;
    stats.rx_frames = ring.rx_frames;
    stats.tx_errors = ring.tx_errors;
    stats.rx_errors = ring.rx_errors;
}

bool proxy_interrupts(uint32_t& delivered) {
    if (g_nic_claim == nullptr || g_nic_claim->nic_ring == nullptr) {
        delivered = 0;
        return false;
    }
    delivered = g_nic_claim->nic_ring->irq_delivered;
    return g_nic_claim->nic_ring->irq_routed != 0;
}

bool proxy_present() {
    return g_nic_claim != nullptr && g_nic_claim->in_use && !g_nic_claim->faulted;
}

const nic::Nic kProxyNic = {
    &proxy_attach,
    &proxy_bring_up,
    &proxy_is_up,
    &proxy_mac,
    &proxy_transmit,
    &proxy_poll_receive,
    &proxy_get_stats,
    &proxy_prepare,
    &proxy_interrupts,
    &proxy_present,
};

bool proxy_probe() {
    return g_nic_claim != nullptr && g_nic_claim->in_use;
}

const nic::Nic& proxy_nic_of() { return kProxyNic; }

const nic::Driver kProxyDriver = {
    "iud-nic",
    100,
    &proxy_probe,
    &proxy_nic_of,
};

// Kernel teardown when the claim's last handle closes (even if host crashed).
void destroy_claim(object::Header* header) {
    ClaimObject* claim = as_claim(header);
    if (claim == nullptr || !claim->in_use) {
        return;
    }

    if (claim->is_usb) {
        usb::client::release_interface(claim->usb_claim);
        const uint8_t saved_slot = claim->slot_index;
        *claim = {};
        claim->slot_index = saved_slot;
        return;
    }

    // 1. Detach NIC proxy first so net:: stops submitting frames.
    nic_detach(*claim);

    // 2. Mask and unroute IRQ.
    const uint16_t cmd = pci::read_config_u16(claim->pci.bus, claim->pci.slot, claim->pci.function, kPciCommandOffset);
    pci::write_config_u16(claim->pci.bus, claim->pci.slot, claim->pci.function, kPciCommandOffset,
        static_cast<uint16_t>((cmd & ~kPciCommandBusMaster) | kPciCommandIntxDisable));
    irq_detach(*claim);

    // 3. Block device in IOMMU before releasing any DMA section references,
    //    issue PCI FLR if supported, then destroy the domain.
    if (claim->dma.isolated()) {
        iommu::block(claim->pci);
    }
    (void)pci::function_level_reset(claim->pci);
    for (ClaimDmaSlot& slot : claim->dma_slots) {
        if (slot.used) {
            claim->dma.free(slot.buf, /*release_pages=*/false);
            if (slot.section != nullptr) {
                object::Header* sec_h = &slot.section->header;
                object::release(sec_h);
                slot.section = nullptr;
            }
            slot.used = false;
        }
    }
    claim->dma.shutdown(true);

    // 4. Clear IUD mode flags and release PCI claim in inventory.
    inventory::pci_set_flags(claim->pci, 0, SXN_DEVICE_IUD_CONFINED | SXN_DEVICE_IUD_UNCONFINED);
    (void)inventory::pci_release(claim->pci, claim->driver_name);

    const uint8_t saved_slot = claim->slot_index;
    *claim = {};
    claim->slot_index = saved_slot;
}

bool config_write_allowed(const pci::DeviceInfo& dev, uint32_t offset, uint32_t width) {
    pci_rules::ProtectedCapRange caps[pci_rules::kMaxProtectedCaps] = {};
    const size_t cap_count = pci::protected_cap_ranges(dev, caps, pci_rules::kMaxProtectedCaps);
    return pci_rules::iud_config_write_allowed(offset, width, caps, cap_count);
}

} // namespace

ClaimObject* as_claim(object::Header* header) {
    if (header == nullptr || header->type != object::Type::device_claim) {
        return nullptr;
    }
    return reinterpret_cast<ClaimObject*>(header);
}

bool require_confinement() {
    return g_require_confinement;
}

void set_require_confinement(bool require) {
    g_require_confinement = require;
}

uint32_t active_claim_count() {
    uint32_t count = 0;
    for (const ClaimObject& claim : g_claims) {
        if (claim.in_use) {
            ++count;
        }
    }
    return count;
}

int mark_host_gave_up(uint32_t instance_id) {
    pci::DeviceInfo pci_dev = {};
    if (!inventory::pci_device_by_id(instance_id, pci_dev)) {
        return sx::negative_error(SX_ENOENT);
    }
    inventory::pci_failed(pci_dev);
    inventory::pci_set_reason(pci_dev, SXN_DEVICE_REASON_HOST_GAVE_UP);
    return 0;
}

void tick(uint64_t now_ms) {
    for (ClaimObject& claim : g_claims) {
        if (!claim.in_use || claim.faulted || !claim.irq_active || claim.irq_masked_since_ms == 0) {
            continue;
        }
        if (now_ms >= claim.irq_masked_since_ms && (now_ms - claim.irq_masked_since_ms) >= kIrqRearmDeadlineMs) {
            claim.faulted = true;
            const uint16_t cmd =
                pci::read_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset);
            pci::write_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset,
                static_cast<uint16_t>((cmd & ~kPciCommandBusMaster) | kPciCommandIntxDisable));
            if (claim.dma.isolated()) {
                iommu::block(claim.pci);
            }
            if (claim.nic_ring != nullptr) {
                claim.nic_ring->link_up = 0;
                claim.nic_ring->bring_up_failed = 1;
            }
            if (claim.nic_tx_event != nullptr) {
                object::set_event(claim.nic_tx_event);
                process::notify_object_signal(&claim.nic_tx_event->header);
            }
            inventory::pci_failed(claim.pci);
            console::printf("iud: %s %x:%x.%u interrupt left masked past deadline; faulting device\n",
                claim.driver_name, static_cast<unsigned>(claim.pci.bus), static_cast<unsigned>(claim.pci.slot),
                static_cast<unsigned>(claim.pci.function));
        }
    }
}

int create_claim(const sxn_device_claim_request& req, ClaimObject*& out_claim, sxn_device_claim_info& out_info) {
    out_claim = nullptr;
    out_info = {};

    char name[SXN_DEVICE_DRIVER_CAPACITY] = {};
    size_t len = 0;
    while (len + 1 < sizeof(name) && req.driver_name[len] != '\0') {
        name[len] = req.driver_name[len];
        ++len;
    }
    if (len == 0) {
        return sx::negative_error(SX_EINVAL);
    }

    constexpr uint32_t kKnownClaimFlags = SXN_DEVICE_CLAIM_REQUIRE_CONFINED | SXN_DEVICE_CLAIM_USB;
    if ((req.flags & ~kKnownClaimFlags) != 0) {
        return sx::negative_error(SX_EINVAL);
    }

    if ((req.flags & SXN_DEVICE_CLAIM_USB) != 0) {
        // USB interface claim (F4): no IOMMU needed because the host controller
        // TKD owns DMA, so a USB IUD is always confined.
        ClaimObject* slot = nullptr;
        for (size_t i = 0; i < kMaxClaims; ++i) {
            if (!g_claims[i].in_use) {
                slot = &g_claims[i];
                slot->slot_index = static_cast<uint8_t>(i);
                break;
            }
        }
        if (slot == nullptr) {
            return sx::negative_error(SX_ENOMEM);
        }
        usb::client::Claim uclaim = {};
        const int rc = usb::client::claim_interface(req.instance_id, name, uclaim);
        if (rc < 0) {
            return rc;
        }
        slot->header.type = object::Type::device_claim;
        slot->header.destroy = &destroy_claim;
        slot->header.refcount = 0;
        slot->in_use = true;
        slot->is_usb = true;
        slot->confined = true;
        slot->faulted = false;
        slot->instance_id = req.instance_id;
        memcpy(slot->driver_name, name, sizeof(name));
        slot->usb_claim = uclaim;

        out_info.instance_id = req.instance_id;
        out_info.isolation_mode = SXN_DEVICE_MODE_CONFINED;
        out_claim = slot;
        return 0;
    }

    pci::DeviceInfo pci_dev = {};
    if (!inventory::pci_device_by_id(req.instance_id, pci_dev)) {
        return sx::negative_error(SX_ENOENT);
    }

    const bool can_confine = iommu::translating() && iommu::remapping_interrupts();
    const bool must_confine = g_require_confinement || (req.flags & SXN_DEVICE_CLAIM_REQUIRE_CONFINED) != 0;
    if (must_confine && !can_confine) {
        inventory::pci_set_reason(pci_dev, SXN_DEVICE_REASON_CONFINEMENT_REQUIRED, name);
        return sx::negative_error(SX_ENODEV);
    }

    ClaimObject* slot = nullptr;
    for (size_t i = 0; i < kMaxClaims; ++i) {
        if (!g_claims[i].in_use) {
            slot = &g_claims[i];
            slot->slot_index = static_cast<uint8_t>(i);
            break;
        }
    }
    if (slot == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }

    if (!inventory::pci_claim(pci_dev, name, req.device_class)) {
        return sx::negative_error(SX_EBUSY);
    }

    if (!slot->dma.initialize(pci_dev, &iud_dma_fault, slot, can_confine)) {
        (void)inventory::pci_release_failed(pci_dev, name);
        return sx::negative_error(SX_ENOMEM);
    }
    const bool confined = can_confine && slot->dma.isolated();
    if (must_confine && !confined) {
        slot->dma.shutdown(true);
        (void)inventory::pci_release(pci_dev, name);
        inventory::pci_set_reason(pci_dev, SXN_DEVICE_REASON_CONFINEMENT_REQUIRED, name);
        return sx::negative_error(SX_ENODEV);
    }

    slot->header.type = object::Type::device_claim;
    slot->header.destroy = &destroy_claim;
    slot->header.refcount = 0;
    slot->in_use = true;
    slot->confined = confined;
    slot->faulted = false;
    slot->instance_id = req.instance_id;
    memcpy(slot->driver_name, name, sizeof(name));
    slot->pci = pci_dev;

    inventory::pci_set_flags(pci_dev,
        confined ? SXN_DEVICE_IUD_CONFINED : SXN_DEVICE_IUD_UNCONFINED,
        SXN_DEVICE_IUD_CONFINED | SXN_DEVICE_IUD_UNCONFINED);
    inventory::pci_started(pci_dev);

    out_info.instance_id = req.instance_id;
    out_info.isolation_mode = confined ? SXN_DEVICE_MODE_CONFINED : SXN_DEVICE_MODE_UNCONFINED;
    out_info.bus = pci_dev.bus;
    out_info.slot = pci_dev.slot;
    out_info.function = pci_dev.function;
    out_info.revision = pci_dev.revision;
    out_info.vendor_id = pci_dev.vendor_id;
    out_info.device_id = pci_dev.device_id;
    out_info.subvendor_id = pci_dev.subsystem_vendor_id;
    out_info.subdevice_id = pci_dev.subsystem_device_id;
    out_info.class_code = pci_dev.class_code;
    out_info.subclass = pci_dev.subclass;
    out_info.prog_if = pci_dev.prog_if;
    out_info.irq_line = pci_dev.irq_line;

    out_claim = slot;
    return 0;
}

int config_op(ClaimObject& claim, uint32_t op, uint32_t offset, uint64_t& value_inout) {
    if (claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    if (!claim.in_use || claim.faulted) {
        return sx::negative_error(SX_EIO);
    }
    switch (op) {
    case SXN_DEVICE_CFG_READ8:
        if (offset >= 256) return sx::negative_error(SX_EINVAL);
        value_inout = pci::read_config_u8(claim.pci.bus, claim.pci.slot, claim.pci.function, static_cast<uint8_t>(offset));
        return 0;
    case SXN_DEVICE_CFG_READ16:
        if (offset >= 255 || (offset & 1u) != 0) return sx::negative_error(SX_EINVAL);
        value_inout = pci::read_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, static_cast<uint8_t>(offset));
        return 0;
    case SXN_DEVICE_CFG_READ32:
        if (offset >= 253 || (offset & 3u) != 0) return sx::negative_error(SX_EINVAL);
        value_inout = pci::read_config_u32(claim.pci.bus, claim.pci.slot, claim.pci.function, static_cast<uint8_t>(offset));
        return 0;
    case SXN_DEVICE_CFG_WRITE8:
        if (!config_write_allowed(claim.pci, offset, 1)) return sx::negative_error(SX_EPERM);
        pci::write_config_u8(claim.pci.bus, claim.pci.slot, claim.pci.function, static_cast<uint8_t>(offset),
            static_cast<uint8_t>(value_inout));
        return 0;
    case SXN_DEVICE_CFG_WRITE16:
        if ((offset & 1u) != 0 || !config_write_allowed(claim.pci, offset, 2)) return sx::negative_error(SX_EPERM);
        pci::write_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, static_cast<uint8_t>(offset),
            static_cast<uint16_t>(value_inout));
        return 0;
    case SXN_DEVICE_CFG_WRITE32:
        if ((offset & 3u) != 0 || !config_write_allowed(claim.pci, offset, 4)) return sx::negative_error(SX_EPERM);
        pci::write_config_u32(claim.pci.bus, claim.pci.slot, claim.pci.function, static_cast<uint8_t>(offset),
            static_cast<uint32_t>(value_inout));
        return 0;
    case SXN_DEVICE_CFG_SET_BUS_MASTER: {
        uint16_t cmd = pci::read_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset);
        cmd = value_inout != 0 ? static_cast<uint16_t>(cmd | kPciCommandBusMaster)
                               : static_cast<uint16_t>(cmd & ~kPciCommandBusMaster);
        pci::write_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset, cmd);
        return 0;
    }
    case SXN_DEVICE_CFG_GET_BUS_MASTER: {
        const uint16_t cmd = pci::read_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset);
        value_inout = (cmd & kPciCommandBusMaster) != 0 ? 1u : 0u;
        return 0;
    }
    case SXN_DEVICE_CFG_GET_BDF:
        value_inout = (static_cast<uint64_t>(claim.pci.bus) << 16) |
            (static_cast<uint64_t>(claim.pci.slot) << 8) |
            static_cast<uint64_t>(claim.pci.function);
        return 0;
    default:
        return sx::negative_error(SX_EINVAL);
    }
}

int bar_map(ClaimObject& claim, uint32_t bar_index, bool& is_io, uint64_t& length,
    object::SectionObject*& out_mmio_section) {
    out_mmio_section = nullptr;
    if (claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    if (!claim.in_use || claim.faulted || bar_index >= 6) {
        return sx::negative_error(SX_EINVAL);
    }

    ClaimBar& bar = claim.bars[bar_index];
    if (!bar.mapped) {
        pci::BarInfo info = {};
        if (!pci::bar_info(claim.pci, static_cast<uint8_t>(bar_index), info) || !info.present || info.size == 0) {
            return sx::negative_error(SX_ENOENT);
        }
        if (!inventory::pci_claim_bar(claim.pci, info)) {
            return sx::negative_error(SX_EBUSY);
        }
        bar.mapped = true;
        bar.io_space = info.io_space;
        bar.length = info.size;
        uint16_t cmd = pci::read_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset);
        if (info.io_space) {
            bar.io_base = static_cast<uint16_t>(info.base);
            pci::write_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset,
                static_cast<uint16_t>(cmd | kPciCommandIo));
        } else {
            bar.phys_base = info.base;
            pci::write_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset,
                static_cast<uint16_t>(cmd | kPciCommandMemory));
        }
    }

    is_io = bar.io_space;
    length = bar.length;
    if (!bar.io_space) {
        const uint64_t pages = (bar.length + memory::kPageSize - 1) / memory::kPageSize;
        pci_rules::MsixLayout msix = {};
        const bool has_msix = pci::msix_layout(claim.pci, msix);
        uint64_t mapped_pages = 0;
        for (uint64_t p = 0; p < pages; ++p) {
            if (!has_msix || !pci_rules::page_excluded_by_msix(msix, static_cast<uint8_t>(bar_index),
                    p * memory::kPageSize, memory::kPageSize)) {
                ++mapped_pages;
            }
        }
        if (mapped_pages == 0) {
            // Entire BAR holds kernel-owned MSI-X structures; refuse mapping.
            return sx::negative_error(SX_EPERM);
        }
        out_mmio_section = object::create_external_section(bar.phys_base, pages,
            object::access_read | object::access_write, /*uncached=*/true);
        if (out_mmio_section == nullptr) {
            return sx::negative_error(SX_ENOMEM);
        }
        if (has_msix) {
            for (uint64_t p = 0; p < pages; ++p) {
                if (pci_rules::page_excluded_by_msix(msix, static_cast<uint8_t>(bar_index),
                        p * memory::kPageSize, memory::kPageSize)) {
                    out_mmio_section->physical_pages[p] = 0;
                }
            }
        }
    }
    return 0;
}

int port_io(ClaimObject& claim, sxn_device_port_io& io) {
    if (claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    if (!claim.in_use || claim.faulted || io.bar_index >= 6) {
        return sx::negative_error(SX_EINVAL);
    }
    const ClaimBar& bar = claim.bars[io.bar_index];
    if (!bar.mapped || !bar.io_space) {
        return sx::negative_error(SX_EINVAL);
    }
    uint64_t width = 0;
    switch (io.op) {
    case SXN_DEVICE_PORT_READ8:
    case SXN_DEVICE_PORT_WRITE8:
        width = 1;
        break;
    case SXN_DEVICE_PORT_READ16:
    case SXN_DEVICE_PORT_WRITE16:
        width = 2;
        break;
    case SXN_DEVICE_PORT_READ32:
    case SXN_DEVICE_PORT_WRITE32:
        width = 4;
        break;
    default:
        return sx::negative_error(SX_EINVAL);
    }
    if (io.offset > bar.length || bar.length - io.offset < width) {
        return sx::negative_error(SX_EINVAL);
    }
    const uint16_t port = static_cast<uint16_t>(bar.io_base + io.offset);
    switch (io.op) {
    case SXN_DEVICE_PORT_READ8:
        io.value = in8(port);
        return 0;
    case SXN_DEVICE_PORT_READ16:
        io.value = in16(port);
        return 0;
    case SXN_DEVICE_PORT_READ32:
        io.value = in32(port);
        return 0;
    case SXN_DEVICE_PORT_WRITE8:
        out8(port, static_cast<uint8_t>(io.value));
        return 0;
    case SXN_DEVICE_PORT_WRITE16:
        out16(port, static_cast<uint16_t>(io.value));
        return 0;
    case SXN_DEVICE_PORT_WRITE32:
        out32(port, io.value);
        return 0;
    default:
        return sx::negative_error(SX_EINVAL);
    }
}

int irq_create(ClaimObject& claim, uint32_t flags, object::EventObject*& out_event) {
    out_event = nullptr;
    if (claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    if (!claim.in_use || claim.faulted || claim.irq_active || (flags & 1u) == 0) {
        return sx::negative_error(SX_EINVAL);
    }
    object::EventObject* ev = object::create_event(/*manual_reset=*/false, /*initial_state=*/false);
    if (ev == nullptr) {
        return sx::negative_error(SX_ENOMEM);
    }
    object::retain(&ev->header);

    uint32_t gsi = 0;
    const uint8_t vector = uacpi_glue::route_pci_intx(
        claim.pci.bus, claim.pci.slot, claim.pci.function, kIrqTrampolines[claim.slot_index], &gsi);
    if (vector == 0) {
        object::Header* h = &ev->header;
        object::release(h);
        return sx::negative_error(SX_ENODEV);
    }
    if (!inventory::pci_claim_resource(claim.pci, SXN_DEVICE_RESOURCE_IRQ, gsi, 1, SXN_DEVICE_RESOURCE_SHARED)) {
        (void)ioapic::unroute_gsi(gsi, kIrqTrampolines[claim.slot_index]);
        object::Header* h = &ev->header;
        object::release(h);
        return sx::negative_error(SX_EBUSY);
    }

    claim.irq_active = true;
    claim.irq_gsi = gsi;
    claim.irq_vector = vector;
    claim.irq_event = ev;
    // Clear IntxDisable so device interrupts can arrive once the driver enables them.
    const uint16_t cmd = pci::read_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset);
    pci::write_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset,
        static_cast<uint16_t>(cmd & ~kPciCommandIntxDisable));

    out_event = ev;
    return 0;
}

void irq_detach(ClaimObject& claim) {
    if (claim.irq_active) {
        const uint16_t cmd = pci::read_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset);
        pci::write_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset,
            static_cast<uint16_t>(cmd | kPciCommandIntxDisable));
        (void)ioapic::unroute_gsi(claim.irq_gsi, kIrqTrampolines[claim.slot_index]);
        claim.irq_active = false;
        claim.irq_gsi = 0;
        claim.irq_vector = 0;
        claim.irq_masked_since_ms = 0;
    }
    if (claim.irq_event != nullptr) {
        object::Header* ev = &claim.irq_event->header;
        object::release(ev);
        claim.irq_event = nullptr;
    }
}

int irq_rearm(ClaimObject& claim) {
    if (claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    if (!claim.in_use || claim.faulted || !claim.irq_active) {
        return sx::negative_error(SX_EINVAL);
    }
    claim.irq_masked_since_ms = 0;
    const uint16_t cmd = pci::read_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset);
    pci::write_config_u16(claim.pci.bus, claim.pci.slot, claim.pci.function, kPciCommandOffset,
        static_cast<uint16_t>(cmd & ~kPciCommandIntxDisable));
    return 0;
}

int dma_alloc(ClaimObject& claim, sxn_device_dma_alloc& req, object::SectionObject*& out_section) {
    out_section = nullptr;
    if (claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    if (!claim.in_use || claim.faulted || req.bytes == 0) {
        return sx::negative_error(SX_EINVAL);
    }
    size_t slot_idx = kMaxDmaSlots;
    for (size_t i = 0; i < kMaxDmaSlots; ++i) {
        if (!claim.dma_slots[i].used) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == kMaxDmaSlots) {
        return sx::negative_error(SX_ENOMEM);
    }

    dma::Constraints c = dma::Constraints::dma64();
    if (req.address_mask != 0) c.address_mask = req.address_mask;
    if (req.alignment != 0) c.alignment = req.alignment;
    c.boundary = req.boundary;

    unsigned access = 0;
    if ((req.access & 1u) != 0) access |= dma::kDeviceReads;
    if ((req.access & 2u) != 0) access |= dma::kDeviceWrites;

    dma::Buffer buf = {};
    if (!claim.dma.allocate(req.bytes, c, access, buf)) {
        return sx::negative_error(SX_ENOMEM);
    }

    // Transfer physical page ownership to the section so pages are freed only
    // in destroy_section() after all user views, handles, TLB shootdowns and
    // this DMA slot's reference are gone.
    object::SectionObject* sec = object::create_external_section(buf.physical_address, buf.page_count,
        object::access_read | object::access_write, /*uncached=*/false, /*own_pages=*/true);
    if (sec == nullptr) {
        claim.dma.free(buf);
        return sx::negative_error(SX_ENOMEM);
    }
    object::retain(&sec->header);

    claim.dma_slots[slot_idx].used = true;
    claim.dma_slots[slot_idx].buf = buf;
    claim.dma_slots[slot_idx].section = sec;
    req.slot_id = static_cast<uint32_t>(slot_idx);
    req.device_address = buf.device_address;
    out_section = sec;
    return 0;
}

int dma_free(ClaimObject& claim, uint32_t slot_id) {
    if (claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    if (!claim.in_use || slot_id >= kMaxDmaSlots || !claim.dma_slots[slot_id].used) {
        return sx::negative_error(SX_EINVAL);
    }
    claim.dma.free(claim.dma_slots[slot_id].buf, /*release_pages=*/false);
    if (claim.dma_slots[slot_id].section != nullptr) {
        object::Header* sec_h = &claim.dma_slots[slot_id].section->header;
        object::release(sec_h);
        claim.dma_slots[slot_id].section = nullptr;
    }
    claim.dma_slots[slot_id].used = false;
    return 0;
}

void nic_detach(ClaimObject& claim) {
    if (!claim.nic_attached) {
        return;
    }
    if (g_nic_claim == &claim) {
        net::interface_lost();
        {
            net::ScopedNetLock guard;
            (void)nic::unbind(kProxyDriver);
            g_nic_claim = nullptr;
        }
    }
    (void)inventory::pci_unreference(claim.pci, lifecycle::Holder::session);
    if (claim.nic_tx_event != nullptr) {
        object::Header* ev = &claim.nic_tx_event->header;
        object::release(ev);
        claim.nic_tx_event = nullptr;
    }
    claim.nic_ring = nullptr;
    if (claim.nic_ring_section != nullptr) {
        object::Header* sec_h = &claim.nic_ring_section->header;
        object::release(sec_h);
        claim.nic_ring_section = nullptr;
    }
    claim.nic_attached = false;
}

int nic_attach(ClaimObject& claim, object::SectionObject*& out_ring_section,
    object::EventObject*& out_tx_event) {
    out_ring_section = nullptr;
    out_tx_event = nullptr;
    if (claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    if (!claim.in_use || claim.faulted || claim.nic_attached || g_nic_claim != nullptr) {
        return sx::negative_error(SX_EBUSY);
    }

    const uint64_t ring_pages = (sizeof(sxn_nic_ring) + memory::kPageSize - 1) / memory::kPageSize;
    memory::PageAllocation alloc = {};
    if (!memory::allocate_contiguous_pages(ring_pages, alloc)) {
        return sx::negative_error(SX_ENOMEM);
    }
    memset(alloc.virtual_address, 0, static_cast<size_t>(ring_pages * memory::kPageSize));

    // Hand ownership of the ring pages to ring_sec so destroy_section() frees
    // them only after both the claim and every user mapping/shootdown finish.
    object::SectionObject* ring_sec = object::create_external_section(alloc.physical_address, ring_pages,
        object::access_read | object::access_write, /*uncached=*/false, /*own_pages=*/true);
    if (ring_sec == nullptr) {
        (void)memory::free_allocation(alloc);
        return sx::negative_error(SX_ENOMEM);
    }
    object::retain(&ring_sec->header);

    object::EventObject* tx_ev = object::create_event(/*manual_reset=*/false, /*initial_state=*/false);
    if (tx_ev == nullptr) {
        object::Header* sec_h = &ring_sec->header;
        object::release(sec_h);
        return sx::negative_error(SX_ENOMEM);
    }
    object::retain(&tx_ev->header);

    bool bound = false;
    {
        net::ScopedNetLock guard;
        claim.nic_ring_section = ring_sec;
        claim.nic_ring = static_cast<sxn_nic_ring*>(alloc.virtual_address);
        claim.nic_tx_event = tx_ev;
        claim.nic_attached = true;
        g_nic_claim = &claim;
        bound = nic::bind_if_unassigned(kProxyDriver);
        if (!bound) {
            g_nic_claim = nullptr;
        }
    }
    if (!bound) {
        claim.nic_attached = false;
        object::Header* ev_h = &tx_ev->header;
        object::release(ev_h);
        claim.nic_tx_event = nullptr;
        claim.nic_ring = nullptr;
        object::Header* sec_h = &ring_sec->header;
        object::release(sec_h);
        claim.nic_ring_section = nullptr;
        return sx::negative_error(SX_EBUSY);
    }

    (void)inventory::pci_reference(claim.pci, lifecycle::Holder::session);
    out_ring_section = ring_sec;
    out_tx_event = tx_ev;
    return 0;
}

int nic_notify(ClaimObject& claim, uint32_t) {
    if (claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    if (!claim.in_use || !claim.nic_attached || claim.nic_ring == nullptr) {
        return sx::negative_error(SX_EINVAL);
    }
    proxy_drain_rx(claim);
    return 0;
}

int usb_get_info(const ClaimObject& claim, sxn_device_usb_info& out) {
    if (!claim.in_use || !claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    return usb::client::get_info(claim.usb_claim, out);
}

int usb_control(ClaimObject& claim, uint8_t request_type, uint8_t request, uint16_t value,
    uint16_t index, void* data, uint16_t length, uint32_t& actual) {
    if (!claim.in_use || !claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    return usb::client::control_transfer(claim.usb_claim, request_type, request, value, index, data, length, actual);
}

int usb_bulk(ClaimObject& claim, uint8_t endpoint, void* data, uint32_t length,
    uint32_t& actual, uint32_t timeout_ms) {
    if (!claim.in_use || !claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    return usb::client::bulk_transfer(claim.usb_claim, endpoint, data, length, actual, timeout_ms);
}

int usb_interrupt(ClaimObject& claim, uint8_t endpoint, void* data, uint32_t length,
    uint32_t& actual, uint32_t timeout_ms) {
    if (!claim.in_use || !claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    return usb::client::interrupt_transfer(claim.usb_claim, endpoint, data, length, actual, timeout_ms);
}

int usb_clear_halt(ClaimObject& claim, uint8_t endpoint) {
    if (!claim.in_use || !claim.is_usb) {
        return sx::negative_error(SX_ENODEV);
    }
    return usb::client::clear_halt(claim.usb_claim, endpoint);
}

} // namespace iud
