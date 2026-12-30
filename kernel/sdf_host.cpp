// SDF Kernel Host implementation (include/kernel/sdf_host.hpp).
// Bridges drivers written against the freestanding C SDF API (include/sdf/)
// onto SavanXP's D3 inventory/lifecycle contracts and D4 bus-DMA layer.

#include "kernel/sdf_host.hpp"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "abi/savanxp_abi.h"
#include "arch/cpu.hpp"
#include "arch/x86/io.hpp"
#include "kernel/console.hpp"
#include "kernel/credentials.hpp"
#include "kernel/dma.hpp"
#include "kernel/heap.hpp"
#include "kernel/inventory.hpp"
#include "kernel/ioapic.hpp"
#include "kernel/iommu.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/net.hpp"
#include "kernel/pci.hpp"
#include "kernel/pnp.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"
#include "kernel/uacpi_glue.hpp"
#include "kernel/vfs.hpp"
#include "kernel/vmm.hpp"
#include "sdf/sdf_nic.h"
#include "sdf/sdf_usb.h"

extern "C" const sdf_driver_t sdf_driver_rtl8139;

struct sdf_bar {
    sdf_device* owner = nullptr;
    uint8_t index = 0;
    bool mapped = false;
    bool io_space = false;
    uint16_t io_base = 0;
    volatile uint8_t* mmio_base = nullptr;
    uint64_t length = 0;
};

struct sdf_irq {
    sdf_device* owner = nullptr;
    bool active = false;
    uint32_t gsi = 0;
    uint8_t vector = 0;
    sdf_irq_handler_t handler = nullptr;
    void* drv_ctx = nullptr;
};

struct sdf_nic {
    sdf_device* owner = nullptr;
    bool registered = false;
    sdf_nic_ops_t ops = {};
    void* drv_ctx = nullptr;
    nic::Events events = {};
    uint8_t mac_cache[6] = {};
};

struct sdf_device {
    static constexpr size_t kMaxDmaBufs = 16;
    static constexpr size_t kMaxFirmwareBufs = 8;
    static constexpr size_t kMaxDrvCtxBytes = 1024;

    bool in_use = false;
    bool started = false;
    bool start_failing = false;
    bool in_start = false;
    uint8_t slot_index = 0;

    const sdf_driver_t* driver = nullptr;
    pci::DeviceInfo pci = {};
    lifecycle::Acquired acquired;
    dma::Context dma;

    sdf_bar bars[6] = {};
    sdf_irq irq = {};
    dma::Buffer dma_bufs[kMaxDmaBufs] = {};
    bool dma_buf_used[kMaxDmaBufs] = {};
    void* fw_bufs[kMaxFirmwareBufs] = {};
    sdf_nic nic = {};

    // Per-start stage injection tracking so lifecycle-selftest exercises
    // claim (1), dma (2), registers (3), interrupt (4), buffers (5).
    bool checked_bar_stage = false;
    bool checked_irq_stage = false;
    bool checked_dma_stage = false;
    bool leave_first_tx_unmapped = false;
    bool unmapped_first_tx = false;

    alignas(16) uint8_t drv_ctx[kMaxDrvCtxBytes] = {};
};

namespace {

using namespace arch::x86::port_io;

constexpr uint16_t kPciCommandOffset = 0x04;
constexpr uint16_t kPciCommandIo = 1u << 0;
constexpr uint16_t kPciCommandMemory = 1u << 1;
constexpr uint16_t kPciCommandBusMaster = 1u << 2;
constexpr uint32_t kMaxUdelayUs = 5000;

constexpr size_t kMaxSdfDevices = 8;
sdf_device g_devices[kMaxSdfDevices] = {};

// Per-slot IRQ trampolines because uacpi_glue::route_pci_intx takes void(*)().
template <size_t Slot>
void irq_trampoline() {
    sdf_device& dev = g_devices[Slot];
    if (!dev.in_use || !dev.irq.active || dev.irq.handler == nullptr) {
        return;
    }
    if (dev.driver != nullptr && dev.driver->device_class == SDF_CLASS_NET) {
        net::ScopedNetLock guard;
        if (dev.in_use && dev.irq.active && dev.irq.handler != nullptr) {
            dev.irq.handler(&dev, &dev.irq, dev.irq.drv_ctx);
        }
        return;
    }
    dev.irq.handler(&dev, &dev.irq, dev.irq.drv_ctx);
}

using RawIrqFn = void (*)();
constexpr RawIrqFn kTrampolines[kMaxSdfDevices] = {
    &irq_trampoline<0>, &irq_trampoline<1>, &irq_trampoline<2>, &irq_trampoline<3>,
    &irq_trampoline<4>, &irq_trampoline<5>, &irq_trampoline<6>, &irq_trampoline<7>,
};

bool stage_failed(const sdf_driver_t* driver, unsigned stage, const char* name) {
    if (driver == nullptr || !lifecycle::injected(driver->name, stage)) {
        return false;
    }
    console::printf("%s: start stage %u (%s) failed by injection\n", driver->name, stage, name);
    return true;
}

uint32_t to_inventory_class(sdf_device_class_t cls) {
    switch (cls) {
    case SDF_CLASS_NET: return SXN_DEVICE_CLASS_NETWORK;
    case SDF_CLASS_BLOCK: return SXN_DEVICE_CLASS_STORAGE;
    case SDF_CLASS_AUDIO: return SXN_DEVICE_CLASS_SOUND;
    case SDF_CLASS_INPUT: return SXN_DEVICE_CLASS_INPUT;
    case SDF_CLASS_DISPLAY: return SXN_DEVICE_CLASS_DISPLAY;
    case SDF_CLASS_OTHER: return SXN_DEVICE_CLASS_UNKNOWN;
    }
    return SXN_DEVICE_CLASS_UNKNOWN;
}

bool match_entry(const sdf_pci_match_t& m, const pci::DeviceInfo& info) {
    if (m.vendor_id != SDF_PCI_ANY_ID && m.vendor_id != info.vendor_id) return false;
    if (m.device_id != SDF_PCI_ANY_ID && m.device_id != info.device_id) return false;
    if (m.subvendor_id != SDF_PCI_ANY_ID && m.subvendor_id != info.subsystem_vendor_id) return false;
    if (m.subdevice_id != SDF_PCI_ANY_ID && m.subdevice_id != info.subsystem_device_id) return false;
    if (m.class_code != SDF_PCI_ANY_CLASS && m.class_code != info.class_code) return false;
    if (m.subclass != SDF_PCI_ANY_CLASS && m.subclass != info.subclass) return false;
    if (info.revision < m.rev_min || info.revision > m.rev_max) return false;
    return true;
}

void fill_pci_info(const pci::DeviceInfo& src, sdf_pci_info_t& dst) {
    dst.bus = src.bus;
    dst.slot = src.slot;
    dst.function = src.function;
    dst.revision = src.revision;
    dst.vendor_id = src.vendor_id;
    dst.device_id = src.device_id;
    dst.subvendor_id = src.subsystem_vendor_id;
    dst.subdevice_id = src.subsystem_device_id;
    dst.class_code = src.class_code;
    dst.subclass = src.subclass;
    dst.prog_if = src.prog_if;
    dst.irq_line = src.irq_line;
}

bool driver_matches_pci(const sdf_driver_t& drv, const pci::DeviceInfo& info) {
    if (!pnp::pci_matches_driver(info, drv.name) || !inventory::pci_available(info, drv.name)) {
        return false;
    }
    bool table_hit = false;
    for (size_t i = 0; i < drv.pci_match_count; ++i) {
        if (match_entry(drv.pci_matches[i], info)) {
            table_hit = true;
            break;
        }
    }
    if (!table_hit) {
        return false;
    }
    if (drv.probe != nullptr) {
        sdf_pci_info_t pci_info = {};
        fill_pci_info(info, pci_info);
        if (drv.probe(nullptr, &pci_info) < 0) {
            return false;
        }
    }
    return true;
}

bool find_nth_device(const sdf_driver_t& drv, size_t nth, pci::DeviceInfo& found) {
    size_t seen = 0;
    for (size_t i = 0; i < pci::device_count(); ++i) {
        pci::DeviceInfo info = {};
        if (pci::device_info(i, info) && driver_matches_pci(drv, info)) {
            if (seen == nth) {
                found = info;
                return true;
            }
            ++seen;
        }
    }
    return false;
}

void host_dma_fault(void* context, uint16_t, uint64_t device_address, bool write) {
    auto* dev = static_cast<sdf_device*>(context);
    if (dev == nullptr || !dev->in_use) {
        return;
    }
    if (dev->driver != nullptr && dev->driver->on_dma_fault != nullptr) {
        dev->driver->on_dma_fault(dev, dev->drv_ctx, device_address, write);
    }
    const uint16_t cmd = pci::read_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, kPciCommandOffset);
    pci::write_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, kPciCommandOffset,
        static_cast<uint16_t>(cmd & ~kPciCommandBusMaster));
    iommu::block(dev->pci);
}

void release_claim(void* ctx) {
    auto* dev = static_cast<sdf_device*>(ctx);
    if (dev->start_failing) {
        (void)inventory::pci_release_failed(dev->pci, dev->driver->name);
    } else {
        (void)inventory::pci_release(dev->pci, dev->driver->name);
    }
}

void release_dma_context(void* ctx) {
    auto* dev = static_cast<sdf_device*>(ctx);
    dev->dma.shutdown(true);
}

void release_all_dma_buffers(void* ctx) {
    auto* dev = static_cast<sdf_device*>(ctx);
    for (size_t i = 0; i < sdf_device::kMaxDmaBufs; ++i) {
        if (dev->dma_buf_used[i]) {
            dev->dma.free(dev->dma_bufs[i]);
            dev->dma_buf_used[i] = false;
        }
    }
}

void release_all_firmwares(void* ctx) {
    auto* dev = static_cast<sdf_device*>(ctx);
    for (size_t i = 0; i < sdf_device::kMaxFirmwareBufs; ++i) {
        if (dev->fw_bufs[i] != nullptr) {
            heap::free(dev->fw_bufs[i]);
            dev->fw_bufs[i] = nullptr;
        }
    }
}

void release_bar(void* ctx) {
    auto* bar = static_cast<sdf_bar*>(ctx);
    bar->mapped = false;
    bar->io_base = 0;
    bar->mmio_base = nullptr;
    bar->length = 0;
}

void release_irq(void* ctx) {
    auto* irq = static_cast<sdf_irq*>(ctx);
    if (irq->active) {
        if (!ioapic::unroute_gsi(irq->gsi, kTrampolines[irq->owner->slot_index])) {
            console::printf("%s: the handler was not on GSI %u\n", irq->owner->driver->name,
                static_cast<unsigned>(irq->gsi));
        }
        irq->active = false;
        irq->gsi = 0;
        irq->vector = 0;
        irq->handler = nullptr;
        irq->drv_ctx = nullptr;
    }
}

void release_nic(void* ctx) {
    auto* nic = static_cast<sdf_nic*>(ctx);
    nic->registered = false;
    nic->ops = {};
    nic->drv_ctx = nullptr;
}

void reset_device_slot(sdf_device& dev) {
    const uint8_t saved_slot = dev.slot_index;
    const bool saved_unmap = dev.leave_first_tx_unmapped;
    dev.in_use = false;
    dev.started = false;
    dev.start_failing = false;
    dev.in_start = false;
    dev.driver = nullptr;
    dev.pci = {};
    dev.checked_bar_stage = false;
    dev.checked_irq_stage = false;
    dev.checked_dma_stage = false;
    dev.unmapped_first_tx = false;
    for (sdf_bar& b : dev.bars) {
        b = {};
    }
    dev.irq = {};
    for (size_t i = 0; i < sdf_device::kMaxDmaBufs; ++i) {
        dev.dma_bufs[i] = {};
        dev.dma_buf_used[i] = false;
    }
    for (size_t i = 0; i < sdf_device::kMaxFirmwareBufs; ++i) {
        dev.fw_bufs[i] = nullptr;
    }
    dev.nic.registered = false;
    dev.nic.ops = {};
    dev.nic.drv_ctx = nullptr;
    memset(dev.drv_ctx, 0, sizeof(dev.drv_ctx));
    dev.slot_index = saved_slot;
    dev.leave_first_tx_unmapped = saved_unmap;
}

bool host_start(sdf_device& dev, const sdf_driver_t& drv, const pci::DeviceInfo& pci_dev) {
    if (!sdf_host::driver_supported(&drv) || drv.instance_size > sdf_device::kMaxDrvCtxBytes) {
        return false;
    }
    reset_device_slot(dev);
    dev.in_use = true;
    dev.in_start = true;
    dev.driver = &drv;
    dev.pci = pci_dev;

    // Stage 1: exclusive PCI claim.
    if (stage_failed(&drv, 1, "claim") ||
        !inventory::pci_claim(pci_dev, drv.name, to_inventory_class(drv.device_class))) {
        reset_device_slot(dev);
        return false;
    }
    if (!dev.acquired.push("claim", &release_claim, &dev)) {
        (void)inventory::pci_release(pci_dev, drv.name);
        reset_device_slot(dev);
        return false;
    }

    bool ok = dev.acquired.push("firmware", &release_all_firmwares, &dev);
    // Stage 2: DMA context (creates per-device IOMMU domain when translating).
    if (ok && (drv.capabilities & SDF_CAP_DMA) != 0) {
        ok = !stage_failed(&drv, 2, "dma") && dev.dma.initialize(pci_dev, &host_dma_fault, &dev);
        if (ok) {
            ok = dev.acquired.push("dma", &release_dma_context, &dev);
            if (!ok) {
                dev.dma.shutdown(true);
            }
        }
        if (ok) {
            ok = dev.acquired.push("dma_buffers", &release_all_dma_buffers, &dev);
        }
    }

    if (ok && drv.start != nullptr) {
        ok = (drv.start(&dev, dev.drv_ctx) == SDF_OK);
    }

    dev.in_start = false;
    if (!ok) {
        console::printf("%s: could not start at %x:%x.%u; everything it took is given back\n",
            drv.name, static_cast<unsigned>(pci_dev.bus), static_cast<unsigned>(pci_dev.slot),
            static_cast<unsigned>(pci_dev.function));
        dev.start_failing = true;
        dev.acquired.unwind();
        reset_device_slot(dev);
        return false;
    }

    dev.started = true;
    inventory::pci_started(pci_dev);
    return true;
}

bool host_quiesce(sdf_device& dev) {
    if (!dev.started || dev.driver == nullptr) {
        return true;
    }
    const bool driver_quiet = dev.driver->quiesce == nullptr || dev.driver->quiesce(&dev, dev.drv_ctx) == SDF_OK;
    const uint16_t cmd = pci::read_config_u16(dev.pci.bus, dev.pci.slot, dev.pci.function, kPciCommandOffset);
    pci::write_config_u16(dev.pci.bus, dev.pci.slot, dev.pci.function, kPciCommandOffset,
        static_cast<uint16_t>(cmd & ~kPciCommandBusMaster));
    const bool no_master =
        (pci::read_config_u16(dev.pci.bus, dev.pci.slot, dev.pci.function, kPciCommandOffset) &
            kPciCommandBusMaster) == 0;
    return driver_quiet && no_master && !lifecycle::quiesce_injected(dev.driver->name);
}

bool host_stop(sdf_device& dev) {
    if (!dev.started) {
        return true;
    }
    const bool is_net = dev.driver != nullptr && dev.driver->device_class == SDF_CLASS_NET;
    if (is_net) {
        net::ScopedNetLock guard;
        if (!host_quiesce(dev)) {
            console::printf("%s: the device did not quiesce; it keeps its buffers\n", dev.driver->name);
            inventory::pci_failed(dev.pci);
            return false;
        }
        if (dev.driver->stop != nullptr) {
            dev.driver->stop(&dev, dev.drv_ctx);
        }
        dev.started = false;
        dev.nic.registered = false;
    } else {
        if (!host_quiesce(dev)) {
            console::printf("%s: the device did not quiesce; it keeps its buffers\n", dev.driver->name);
            inventory::pci_failed(dev.pci);
            return false;
        }
        if (dev.driver->stop != nullptr) {
            dev.driver->stop(&dev, dev.drv_ctx);
        }
    }
    dev.acquired.unwind();
    if (is_net) {
        net::ScopedNetLock guard;
        reset_device_slot(dev);
    } else {
        reset_device_slot(dev);
    }
    return true;
}

bool host_remove(sdf_device& dev) {
    if (!dev.started) {
        return true;
    }
    const bool is_net = dev.driver != nullptr && dev.driver->device_class == SDF_CLASS_NET;
    if (is_net) {
        net::ScopedNetLock guard;
        dev.started = false;
        dev.nic.registered = false;
        if (dev.driver != nullptr && dev.driver->remove != nullptr) {
            dev.driver->remove(&dev, dev.drv_ctx);
        }
        if (dev.dma.isolated()) {
            iommu::block(dev.pci);
        }
    } else {
        dev.started = false;
        if (dev.driver != nullptr && dev.driver->remove != nullptr) {
            dev.driver->remove(&dev, dev.drv_ctx);
        }
        // Surprise removal: never touch absent hardware registers; block in IOMMU
        // if isolated and unwind software/host resources cleanly.
        if (dev.dma.isolated()) {
            iommu::block(dev.pci);
        }
    }
    dev.acquired.unwind();
    if (is_net) {
        net::ScopedNetLock guard;
        reset_device_slot(dev);
    } else {
        reset_device_slot(dev);
    }
    return true;
}

bool host_recover(sdf_device& dev, const pci::DeviceInfo& pci_dev) {
    if (!dev.started || dev.driver == nullptr || dev.driver->recover == nullptr) {
        return false;
    }
    const sdf_driver_t& drv = *dev.driver;
    const bool is_net = drv.device_class == SDF_CLASS_NET;
    if (is_net) {
        net::ScopedNetLock guard;
        const bool reset_ok = drv.recover(&dev, dev.drv_ctx) == SDF_OK;
        if (!reset_ok || !host_quiesce(dev)) {
            console::printf("%s: the device is still not quiet after its reset; it keeps its buffers\n", drv.name);
            inventory::pci_failed(dev.pci);
            return false;
        }
        if (drv.stop != nullptr) {
            drv.stop(&dev, dev.drv_ctx);
        }
        dev.started = false;
        dev.nic.registered = false;
    } else {
        const bool reset_ok = drv.recover(&dev, dev.drv_ctx) == SDF_OK;
        if (!reset_ok || !host_quiesce(dev)) {
            console::printf("%s: the device is still not quiet after its reset; it keeps its buffers\n", drv.name);
            inventory::pci_failed(dev.pci);
            return false;
        }
        if (drv.stop != nullptr) {
            drv.stop(&dev, dev.drv_ctx);
        }
    }
    dev.acquired.unwind();
    if (is_net) {
        net::ScopedNetLock guard;
        reset_device_slot(dev);
    } else {
        reset_device_slot(dev);
    }
    return host_start(dev, drv, pci_dev);
}

// --- RTL8139 binding on slot 0 (replaces legacy kernel/rtl8139.cpp) ---------

sdf_device& rtl_slot() {
    g_devices[0].slot_index = 0;
    return g_devices[0];
}

void rtl_attach(const nic::Events& events) {
    rtl_slot().nic.events = events;
}

int rtl_prepare() {
    sdf_device& dev = rtl_slot();
    if (!dev.started || !dev.nic.registered || dev.nic.ops.prepare == nullptr) {
        return -SX_EIO;
    }
    const sdf_status_t st = dev.nic.ops.prepare(dev.nic.drv_ctx);
    if (st == SDF_OK) return 0;
    if (st == SDF_ERR_AGAIN) return -SX_EAGAIN;
    return -SX_EIO;
}

bool rtl_bring_up() {
    sdf_device& dev = rtl_slot();
    if (!dev.started || !dev.nic.registered || dev.nic.ops.bring_up == nullptr) {
        return false;
    }
    const bool ok = dev.nic.ops.bring_up(dev.nic.drv_ctx) == SDF_OK;
    if (ok) {
        inventory::pci_started(dev.pci);
    } else {
        inventory::pci_failed(dev.pci);
    }
    return ok;
}

bool rtl_is_up() {
    sdf_device& dev = rtl_slot();
    return dev.started && dev.nic.registered && dev.nic.ops.is_up != nullptr && dev.nic.ops.is_up(dev.nic.drv_ctx);
}

const uint8_t* rtl_mac() {
    sdf_device& dev = rtl_slot();
    if (dev.started && dev.nic.registered && dev.nic.ops.get_mac != nullptr) {
        dev.nic.ops.get_mac(dev.nic.drv_ctx, dev.nic.mac_cache);
    }
    return dev.nic.mac_cache;
}

bool rtl_transmit(const void* frame, size_t length) {
    sdf_device& dev = rtl_slot();
    if (!dev.started || !dev.nic.registered || dev.nic.ops.transmit == nullptr) {
        return false;
    }
    return dev.nic.ops.transmit(dev.nic.drv_ctx, frame, length) == SDF_OK;
}

void rtl_poll_receive() {
    sdf_device& dev = rtl_slot();
    if (dev.started && dev.nic.registered && dev.nic.ops.poll_receive != nullptr) {
        dev.nic.ops.poll_receive(dev.nic.drv_ctx);
    }
}

void rtl_get_stats(nic::Stats& stats) {
    sdf_device& dev = rtl_slot();
    sdf_nic_stats_t s = {};
    if (dev.started && dev.nic.registered && dev.nic.ops.get_stats != nullptr) {
        dev.nic.ops.get_stats(dev.nic.drv_ctx, &s);
    }
    stats.tx_frames = s.tx_frames;
    stats.rx_frames = s.rx_frames;
    stats.tx_errors = s.tx_errors;
    stats.rx_errors = s.rx_errors;
}

bool rtl_interrupts(uint32_t& delivered) {
    sdf_device& dev = rtl_slot();
    delivered = 0;
    if (!dev.started || !dev.nic.registered || dev.nic.ops.get_interrupts == nullptr) {
        return false;
    }
    return dev.nic.ops.get_interrupts(dev.nic.drv_ctx, &delivered);
}

bool rtl_probe() {
    pci::DeviceInfo card = {};
    if (!find_nth_device(sdf_driver_rtl8139, 0, card)) {
        return false;
    }
    if (!host_start(rtl_slot(), sdf_driver_rtl8139, card)) {
        return false;
    }
    (void)inventory::pci_reference(card, lifecycle::Holder::session);
    return true;
}

const nic::Nic kRtlNic = {
    &rtl_attach,
    &rtl_bring_up,
    &rtl_is_up,
    &rtl_mac,
    &rtl_transmit,
    &rtl_poll_receive,
    &rtl_get_stats,
    &rtl_prepare,
    &rtl_interrupts,
};

const nic::Nic& rtl_nic_of() { return kRtlNic; }

const nic::Driver kRtlDriver = {
    "rtl8139",
    100,
    &rtl_probe,
    &rtl_nic_of,
};

bool rtl_subj_find(size_t nth, pci::DeviceInfo& device) {
    return nth == 0 && find_nth_device(sdf_driver_rtl8139, 0, device);
}

bool rtl_subj_start(const pci::DeviceInfo& device) {
    return host_start(rtl_slot(), sdf_driver_rtl8139, device);
}

bool rtl_subj_bring_up(const pci::DeviceInfo&) {
    return rtl_bring_up();
}

bool rtl_subj_stop(const pci::DeviceInfo&) {
    return host_stop(rtl_slot());
}

bool rtl_subj_idle(const pci::DeviceInfo&) {
    const sdf_device& dev = rtl_slot();
    return !dev.started && dev.acquired.count() == 0 && !dev.dma.active();
}

uint8_t rtl_subj_vector(const pci::DeviceInfo&) {
    return rtl_slot().irq.vector;
}

bool rtl_subj_recover(const pci::DeviceInfo& device) {
    return host_recover(rtl_slot(), device);
}

bool rtl_subj_remove(const pci::DeviceInfo&) {
    return host_remove(rtl_slot());
}

const lifecycle::Subject kRtlSubject = {
    "rtl8139",
    5,
    &rtl_subj_find,
    &rtl_subj_start,
    &rtl_subj_bring_up,
    &rtl_subj_stop,
    &rtl_subj_idle,
    &rtl_subj_vector,
    &rtl_subj_recover,
    &rtl_subj_remove,
};

} // namespace

// --- SDF C API implementation (kernel host) ---------------------------------

extern "C" {

sdf_status_t sdf_pci_get_info(sdf_device_t* dev, sdf_pci_info_t* out) {
    if (dev == nullptr || out == nullptr || !dev->in_use) {
        return SDF_ERR_INVALID;
    }
    fill_pci_info(dev->pci, *out);
    return SDF_OK;
}

sdf_status_t sdf_pci_read8(sdf_device_t* dev, uint16_t offset, uint8_t* out) {
    if (dev == nullptr || out == nullptr || !dev->in_use || offset >= 256) {
        return SDF_ERR_INVALID;
    }
    *out = pci::read_config_u8(dev->pci.bus, dev->pci.slot, dev->pci.function, static_cast<uint8_t>(offset));
    return SDF_OK;
}

sdf_status_t sdf_pci_read16(sdf_device_t* dev, uint16_t offset, uint16_t* out) {
    if (dev == nullptr || out == nullptr || !dev->in_use || offset >= 255 || (offset & 1u) != 0) {
        return SDF_ERR_INVALID;
    }
    *out = pci::read_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, static_cast<uint8_t>(offset));
    return SDF_OK;
}

sdf_status_t sdf_pci_read32(sdf_device_t* dev, uint16_t offset, uint32_t* out) {
    if (dev == nullptr || out == nullptr || !dev->in_use || offset >= 253 || (offset & 3u) != 0) {
        return SDF_ERR_INVALID;
    }
    *out = pci::read_config_u32(dev->pci.bus, dev->pci.slot, dev->pci.function, static_cast<uint8_t>(offset));
    return SDF_OK;
}

static bool config_write_allowed(uint16_t offset, uint16_t width) {
    const uint16_t end = static_cast<uint16_t>(offset + width);
    if (end > 256) return false;
    // Command register (0x04..0x05), BARs (0x10..0x27) and interrupt line/pin (0x3c..0x3f) belong to the host.
    if (offset < 0x06 && end > 0x04) return false;
    if (offset < 0x28 && end > 0x10) return false;
    if (offset < 0x40 && end > 0x3c) return false;
    return true;
}

sdf_status_t sdf_pci_write8(sdf_device_t* dev, uint16_t offset, uint8_t value) {
    if (dev == nullptr || !dev->in_use || !config_write_allowed(offset, 1)) {
        return SDF_ERR_INVALID;
    }
    pci::write_config_u8(dev->pci.bus, dev->pci.slot, dev->pci.function, static_cast<uint8_t>(offset), value);
    return SDF_OK;
}

sdf_status_t sdf_pci_write16(sdf_device_t* dev, uint16_t offset, uint16_t value) {
    if (dev == nullptr || !dev->in_use || (offset & 1u) != 0 || !config_write_allowed(offset, 2)) {
        return SDF_ERR_INVALID;
    }
    pci::write_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, static_cast<uint8_t>(offset), value);
    return SDF_OK;
}

sdf_status_t sdf_pci_write32(sdf_device_t* dev, uint16_t offset, uint32_t value) {
    if (dev == nullptr || !dev->in_use || (offset & 3u) != 0 || !config_write_allowed(offset, 4)) {
        return SDF_ERR_INVALID;
    }
    pci::write_config_u32(dev->pci.bus, dev->pci.slot, dev->pci.function, static_cast<uint8_t>(offset), value);
    return SDF_OK;
}

sdf_status_t sdf_pci_set_bus_master(sdf_device_t* dev, bool enable) {
    if (dev == nullptr || !dev->in_use) {
        return SDF_ERR_INVALID;
    }
    uint16_t cmd = pci::read_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, kPciCommandOffset);
    cmd = enable ? static_cast<uint16_t>(cmd | kPciCommandBusMaster)
                 : static_cast<uint16_t>(cmd & ~kPciCommandBusMaster);
    pci::write_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, kPciCommandOffset, cmd);
    return SDF_OK;
}

sdf_status_t sdf_pci_get_bus_master(sdf_device_t* dev, bool* enabled) {
    if (dev == nullptr || enabled == nullptr || !dev->in_use) {
        return SDF_ERR_INVALID;
    }
    const uint16_t cmd = pci::read_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, kPciCommandOffset);
    *enabled = (cmd & kPciCommandBusMaster) != 0;
    return SDF_OK;
}

sdf_status_t sdf_bar_map(sdf_device_t* dev, uint8_t bar_index, sdf_bar_t** out) {
    if (dev == nullptr || out == nullptr || !dev->in_use || bar_index >= 6) {
        return SDF_ERR_INVALID;
    }
    if (dev->in_start && !dev->checked_bar_stage) {
        dev->checked_bar_stage = true;
        if (stage_failed(dev->driver, 3, "registers")) {
            return SDF_ERR_IO;
        }
    }
    sdf_bar& bar = dev->bars[bar_index];
    if (bar.mapped) {
        *out = &bar;
        return SDF_OK;
    }

    pci::BarInfo info = {};
    if (!pci::bar_info(dev->pci, bar_index, info) || !info.present || info.size == 0) {
        return SDF_ERR_NOT_FOUND;
    }
    if (!inventory::pci_claim_bar(dev->pci, info)) {
        return SDF_ERR_BUSY;
    }

    bar.owner = dev;
    bar.index = bar_index;
    bar.io_space = info.io_space;
    bar.length = info.size;

    uint16_t cmd = pci::read_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, kPciCommandOffset);
    if (info.io_space) {
        bar.io_base = static_cast<uint16_t>(info.base);
        bar.mmio_base = nullptr;
        pci::write_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, kPciCommandOffset,
            static_cast<uint16_t>(cmd | kPciCommandIo));
    } else {
        void* mapped = nullptr;
        if (!vm::map_device_registers(info.base, static_cast<size_t>(info.size),
                vm::kPagePresent | vm::kPageWrite | vm::kPageNoExecute, &mapped)) {
            return SDF_ERR_NO_MEMORY;
        }
        bar.mmio_base = static_cast<volatile uint8_t*>(mapped);
        bar.io_base = 0;
        pci::write_config_u16(dev->pci.bus, dev->pci.slot, dev->pci.function, kPciCommandOffset,
            static_cast<uint16_t>(cmd | kPciCommandMemory));
    }

    bar.mapped = true;
    if (!dev->acquired.push("bar", &release_bar, &bar)) {
        release_bar(&bar);
        return SDF_ERR_NO_MEMORY;
    }
    *out = &bar;
    return SDF_OK;
}

bool sdf_bar_is_io(const sdf_bar_t* bar) {
    return bar != nullptr && bar->mapped && bar->io_space;
}

uint64_t sdf_bar_length(const sdf_bar_t* bar) {
    return (bar != nullptr && bar->mapped) ? bar->length : 0;
}

uint8_t sdf_bar_read8(sdf_bar_t* bar, uint64_t offset) {
    if (bar == nullptr || !bar->mapped || offset >= bar->length) return 0xffu;
    if (bar->io_space) return in8(static_cast<uint16_t>(bar->io_base + offset));
    return *reinterpret_cast<volatile uint8_t*>(bar->mmio_base + offset);
}

uint16_t sdf_bar_read16(sdf_bar_t* bar, uint64_t offset) {
    if (bar == nullptr || !bar->mapped || offset > bar->length || bar->length - offset < 2) return 0xffffu;
    if (bar->io_space) return in16(static_cast<uint16_t>(bar->io_base + offset));
    return *reinterpret_cast<volatile uint16_t*>(bar->mmio_base + offset);
}

uint32_t sdf_bar_read32(sdf_bar_t* bar, uint64_t offset) {
    if (bar == nullptr || !bar->mapped || offset > bar->length || bar->length - offset < 4) return 0xffffffffu;
    if (bar->io_space) return in32(static_cast<uint16_t>(bar->io_base + offset));
    return *reinterpret_cast<volatile uint32_t*>(bar->mmio_base + offset);
}

uint64_t sdf_bar_read64(sdf_bar_t* bar, uint64_t offset) {
    if (bar == nullptr || !bar->mapped || offset > bar->length || bar->length - offset < 8) return ~0ull;
    const uint64_t lo = sdf_bar_read32(bar, offset);
    const uint64_t hi = sdf_bar_read32(bar, offset + 4);
    return lo | (hi << 32);
}

void sdf_bar_write8(sdf_bar_t* bar, uint64_t offset, uint8_t value) {
    if (bar == nullptr || !bar->mapped || offset >= bar->length) return;
    if (bar->io_space) {
        out8(static_cast<uint16_t>(bar->io_base + offset), value);
    } else {
        *reinterpret_cast<volatile uint8_t*>(bar->mmio_base + offset) = value;
    }
}

void sdf_bar_write16(sdf_bar_t* bar, uint64_t offset, uint16_t value) {
    if (bar == nullptr || !bar->mapped || offset > bar->length || bar->length - offset < 2) return;
    if (bar->io_space) {
        out16(static_cast<uint16_t>(bar->io_base + offset), value);
    } else {
        *reinterpret_cast<volatile uint16_t*>(bar->mmio_base + offset) = value;
    }
}

void sdf_bar_write32(sdf_bar_t* bar, uint64_t offset, uint32_t value) {
    if (bar == nullptr || !bar->mapped || offset > bar->length || bar->length - offset < 4) return;
    if (bar->io_space) {
        out32(static_cast<uint16_t>(bar->io_base + offset), value);
    } else {
        *reinterpret_cast<volatile uint32_t*>(bar->mmio_base + offset) = value;
    }
}

void sdf_bar_write64(sdf_bar_t* bar, uint64_t offset, uint64_t value) {
    if (bar == nullptr || !bar->mapped || offset > bar->length || bar->length - offset < 8) return;
    sdf_bar_write32(bar, offset, static_cast<uint32_t>(value));
    sdf_bar_write32(bar, offset + 4, static_cast<uint32_t>(value >> 32));
}

sdf_status_t sdf_irq_request(sdf_device_t* dev, uint32_t flags, sdf_irq_handler_t handler,
    void* drv_ctx, sdf_irq_t** out) {
    if (dev == nullptr || handler == nullptr || out == nullptr || !dev->in_use) {
        return SDF_ERR_INVALID;
    }
    if (dev->in_start && !dev->checked_irq_stage) {
        dev->checked_irq_stage = true;
        if (stage_failed(dev->driver, 4, "interrupt")) {
            return SDF_ERR_IO;
        }
    }
    if ((flags & SDF_IRQ_INTX) == 0 || dev->irq.active) {
        return SDF_ERR_UNSUPPORTED;
    }

    uint32_t gsi = 0;
    const bool needs_bkl = dev->driver == nullptr || dev->driver->device_class != SDF_CLASS_NET;
    const uint8_t vector = uacpi_glue::route_pci_intx(
        dev->pci.bus, dev->pci.slot, dev->pci.function, kTrampolines[dev->slot_index], &gsi, needs_bkl);
    if (vector == 0) {
        return SDF_ERR_UNSUPPORTED;
    }

    dev->irq.owner = dev;
    dev->irq.active = true;
    dev->irq.gsi = gsi;
    dev->irq.vector = vector;
    dev->irq.handler = handler;
    dev->irq.drv_ctx = drv_ctx;

    if (!dev->acquired.push("interrupt", &release_irq, &dev->irq)) {
        release_irq(&dev->irq);
        return SDF_ERR_NO_MEMORY;
    }
    if (!inventory::pci_claim_resource(dev->pci, SXN_DEVICE_RESOURCE_IRQ, gsi, 1, SXN_DEVICE_RESOURCE_SHARED)) {
        return SDF_ERR_BUSY;
    }

    *out = &dev->irq;
    return SDF_OK;
}

void sdf_irq_ack_rearm(sdf_irq_t*) {
    // Kernel host EOI is handled by the vector dispatcher after the handler returns.
}

sdf_status_t sdf_dma_alloc(sdf_device_t* dev, uint64_t bytes, const sdf_dma_constraints_t* constraints,
    uint32_t access, sdf_dma_buf_t* out) {
    if (dev == nullptr || out == nullptr || !dev->in_use || !dev->dma.active() || bytes == 0) {
        return SDF_ERR_INVALID;
    }
    if (dev->in_start && !dev->checked_dma_stage) {
        dev->checked_dma_stage = true;
        if (stage_failed(dev->driver, 5, "buffers")) {
            return SDF_ERR_NO_MEMORY;
        }
    }

    size_t slot = sdf_device::kMaxDmaBufs;
    for (size_t i = 0; i < sdf_device::kMaxDmaBufs; ++i) {
        if (!dev->dma_buf_used[i]) {
            slot = i;
            break;
        }
    }
    if (slot == sdf_device::kMaxDmaBufs) {
        return SDF_ERR_NO_MEMORY;
    }

    dma::Constraints c = dma::Constraints::dma64();
    if (constraints != nullptr) {
        c.address_mask = constraints->address_mask != 0 ? constraints->address_mask : UINT64_MAX;
        c.alignment = constraints->alignment != 0 ? constraints->alignment : dma::kPageSize;
        c.boundary = constraints->boundary;
    }
    unsigned dma_access = 0;
    if ((access & SDF_DMA_READ) != 0) dma_access |= dma::kDeviceReads;
    if ((access & SDF_DMA_WRITE) != 0) dma_access |= dma::kDeviceWrites;

    dma::Buffer buf = {};
    if (!dev->dma.allocate(bytes, c, dma_access, buf)) {
        return SDF_ERR_NO_MEMORY;
    }

    // Boot-option fault test hook for iommu-rtl8139-fault.
    if (dev->leave_first_tx_unmapped && !dev->unmapped_first_tx &&
        (access & SDF_DMA_READ) != 0 && (access & SDF_DMA_WRITE) == 0 && dev->dma.isolated()) {
        dev->unmapped_first_tx = true;
        console::printf("%s: transmit buffer 0 left out of the card's domain (rtl8139-unmapped-tx)\n",
            dev->driver->name);
        (void)dev->dma.unmap_for_fault_test(buf);
    }

    dev->dma_bufs[slot] = buf;
    dev->dma_buf_used[slot] = true;

    out->cpu_addr = buf.cpu_address;
    out->dev_addr = buf.device_address;
    out->size = buf.size;
    out->access = access;
    out->_host_slot = static_cast<uint32_t>(slot);
    return SDF_OK;
}

void sdf_dma_free(sdf_device_t* dev, sdf_dma_buf_t* buf) {
    if (dev == nullptr || buf == nullptr || buf->cpu_addr == nullptr) {
        return;
    }
    const uint32_t slot = buf->_host_slot;
    if (slot < sdf_device::kMaxDmaBufs && dev->dma_buf_used[slot]) {
        dev->dma.free(dev->dma_bufs[slot]);
        dev->dma_buf_used[slot] = false;
    }
    *buf = {};
}

void sdf_dma_sync(sdf_device_t* dev, const sdf_dma_buf_t* buf, sdf_dma_sync_t dir) {
    if (dev == nullptr || buf == nullptr || buf->cpu_addr == nullptr) {
        return;
    }
    const uint32_t slot = buf->_host_slot;
    if (slot < sdf_device::kMaxDmaBufs && dev->dma_buf_used[slot]) {
        dev->dma.sync(dev->dma_bufs[slot],
            dir == SDF_DMA_SYNC_TO_DEVICE ? dma::SyncDirection::to_device : dma::SyncDirection::from_device);
    }
}

uint64_t sdf_monotonic_ns(void) {
    return timer::monotonic_ns();
}

void sdf_udelay(uint32_t microseconds) {
    const uint32_t capped = microseconds > kMaxUdelayUs ? kMaxUdelayUs : microseconds;
    const uint64_t deadline = timer::monotonic_ns() + static_cast<uint64_t>(capped) * 1000ull;
    while (timer::monotonic_ns() < deadline) {
        arch::cpu_relax();
    }
}

void sdf_cpu_relax(void) {
    arch::cpu_relax();
}

void* sdf_memcpy(void* dst, const void* src, size_t n) {
    return memcpy(dst, src, n);
}

void* sdf_memset(void* dst, int value, size_t n) {
    return memset(dst, value, n);
}

int sdf_memcmp(const void* a, const void* b, size_t n) {
    return memcmp(a, b, n);
}

size_t sdf_strlen(const char* s) {
    return strlen(s);
}

void sdf_log(sdf_device_t* dev, sdf_log_level_t level, const char* fmt, ...) {
    if (level == SDF_LOG_DEBUG || fmt == nullptr) {
        return;
    }
    if (dev != nullptr && dev->driver != nullptr && dev->driver->name != nullptr) {
        console::printf("%s: ", dev->driver->name);
    }
    va_list args;
    va_start(args, fmt);
    console::vprintf(fmt, args);
    va_end(args);
    console::write("\n");
}

void sdf_report_fault(sdf_device_t* dev, const char* reason) {
    if (dev == nullptr || !dev->in_use) {
        return;
    }
    console::printf("%s: fault reported: %s\n", dev->driver != nullptr ? dev->driver->name : "sdf",
        reason != nullptr ? reason : "unspecified");
    inventory::pci_failed(dev->pci);
}

sdf_status_t sdf_nic_register(sdf_device_t* dev, const sdf_nic_ops_t* ops, void* drv_ctx, sdf_nic_t** out) {
    if (dev == nullptr || ops == nullptr || out == nullptr || !dev->in_use) {
        return SDF_ERR_INVALID;
    }
    dev->nic.owner = dev;
    dev->nic.ops = *ops;
    dev->nic.drv_ctx = drv_ctx;
    dev->nic.registered = true;
    if (!dev->acquired.push("nic", &release_nic, &dev->nic)) {
        release_nic(&dev->nic);
        return SDF_ERR_NO_MEMORY;
    }
    *out = &dev->nic;
    return SDF_OK;
}

void sdf_nic_rx_frame(sdf_nic_t* nic, const void* frame, size_t length) {
    if (nic != nullptr && nic->events.frame != nullptr) {
        nic->events.frame(static_cast<const uint8_t*>(frame), length);
    }
}

void sdf_nic_report_status(sdf_nic_t* nic, sdf_nic_status_t status) {
    if (nic == nullptr || nic->events.status == nullptr) {
        return;
    }
    uint32_t net_status = 0;
    switch (status) {
    case SDF_NIC_STATUS_BRING_UP_FAILED: net_status = SAVANXP_NET_STATUS_BRING_UP_FAILED; break;
    case SDF_NIC_STATUS_TX_FAILED: net_status = SAVANXP_NET_STATUS_TX_FAILED; break;
    case SDF_NIC_STATUS_RX_INVALID: net_status = SAVANXP_NET_STATUS_RX_INVALID; break;
    }
    if (net_status != 0) {
        nic->events.status(net_status);
    }
}

static bool valid_firmware_name(const char* name) {
    if (name == nullptr || name[0] == '\0') return false;
    if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) return false;
    size_t len = 0;
    while (name[len] != '\0') {
        const char c = name[len];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok || len >= 64) return false;
        ++len;
    }
    return true;
}

sdf_status_t sdf_firmware_load(sdf_device_t* dev, const char* name, sdf_firmware_t* out) {
    if (dev == nullptr || out == nullptr || !valid_firmware_name(name)) {
        return SDF_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    // SDF_CAP_FIRMWARE is userland-only (SDF_CAPS_USERLAND_ONLY) so a TKD
    // never performs synchronous multi-megabyte disk reads under the BKL.
    if (dev->driver == nullptr || (dev->driver->capabilities & SDF_CAP_FIRMWARE) == 0) {
        return SDF_ERR_UNSUPPORTED;
    }
    if (!vfs::ready()) {
        return SDF_ERR_AGAIN;
    }
    size_t fw_slot = sdf_device::kMaxFirmwareBufs;
    for (size_t i = 0; i < sdf_device::kMaxFirmwareBufs; ++i) {
        if (dev->fw_bufs[i] == nullptr) {
            fw_slot = i;
            break;
        }
    }
    if (fw_slot == sdf_device::kMaxFirmwareBufs) {
        return SDF_ERR_NO_MEMORY;
    }
    char path[96] = "/system/firmware/";
    const size_t prefix = 17;
    size_t n = 0;
    while (name[n] != '\0' && prefix + n + 1 < sizeof(path)) {
        path[prefix + n] = name[n];
        ++n;
    }
    path[prefix + n] = '\0';

    // Refuse symlinks and non-regular nodes under /system/firmware/.
    const vfs::Vnode* meta = nullptr;
    if (vfs::lookup_nofollow(cred::system(), path, meta) != 0 || meta == nullptr) {
        return SDF_ERR_NOT_FOUND;
    }
    if (meta->type != vfs::NodeType::file || meta->backend == vfs::Backend::device) {
        return SDF_ERR_INVALID;
    }

    vfs::Vnode* node = nullptr;
    if (vfs::open(cred::system(), path, SAVANXP_OPEN_READ, 0, node) != 0 || node == nullptr) {
        return SDF_ERR_NOT_FOUND;
    }
    if (node->type != vfs::NodeType::file || node->backend == vfs::Backend::device) {
        vfs::release(*node);
        return SDF_ERR_INVALID;
    }
    constexpr size_t kMaxFirmwareBytes = 4u * 1024u * 1024u;
    if (node->size == 0 || node->size > kMaxFirmwareBytes) {
        vfs::release(*node);
        return SDF_ERR_IO;
    }
    auto* buf = static_cast<uint8_t*>(heap::allocate(node->size));
    if (buf == nullptr) {
        vfs::release(*node);
        return SDF_ERR_NO_MEMORY;
    }
    size_t got = 0;
    while (got < node->size) {
        const vfs::Transfer xfer = vfs::read(*node, got, buf + got, node->size - got);
        if (xfer.error != 0 || xfer.length == 0) {
            heap::free(buf);
            vfs::release(*node);
            return SDF_ERR_IO;
        }
        got += xfer.length;
    }
    vfs::release(*node);
    dev->fw_bufs[fw_slot] = buf;
    out->data = buf;
    out->size = got;
    out->_host_ptr = buf;
    return SDF_OK;
}

void sdf_firmware_free(sdf_device_t* dev, sdf_firmware_t* fw) {
    if (fw == nullptr) return;
    if (fw->_host_ptr != nullptr) {
        if (dev != nullptr) {
            for (size_t i = 0; i < sdf_device::kMaxFirmwareBufs; ++i) {
                if (dev->fw_bufs[i] == fw->_host_ptr) {
                    dev->fw_bufs[i] = nullptr;
                    break;
                }
            }
        }
        heap::free(fw->_host_ptr);
    }
    memset(fw, 0, sizeof(*fw));
}

sdf_status_t sdf_usb_get_info(sdf_device_t*, sdf_usb_info_t*) { return SDF_ERR_UNSUPPORTED; }
sdf_status_t sdf_usb_control(sdf_device_t*, const sdf_usb_setup_t*, void*, uint32_t*) { return SDF_ERR_UNSUPPORTED; }
sdf_status_t sdf_usb_bulk(sdf_device_t*, uint8_t, void*, uint32_t, uint32_t*, uint32_t) { return SDF_ERR_UNSUPPORTED; }
sdf_status_t sdf_usb_interrupt(sdf_device_t*, uint8_t, void*, uint32_t, uint32_t*, uint32_t) { return SDF_ERR_UNSUPPORTED; }
sdf_status_t sdf_usb_clear_halt(sdf_device_t*, uint8_t) { return SDF_ERR_UNSUPPORTED; }

} // extern "C"

namespace sdf_host {

bool driver_supported(const sdf_driver_t* driver) {
    if (driver == nullptr || driver->name == nullptr) {
        return false;
    }
    if (driver->sdf_major != SDF_VERSION_MAJOR || driver->sdf_minor > SDF_VERSION_MINOR) {
        return false;
    }
    // Kernel host cannot host drivers declaring TKD-forbidden capabilities.
    if ((driver->capabilities & SDF_TKD_FORBIDDEN_CAPS) != 0) {
        return false;
    }
    return true;
}

const nic::Driver& rtl8139_nic_driver() {
    return kRtlDriver;
}

const lifecycle::Subject& rtl8139_lifecycle_subject() {
    return kRtlSubject;
}

void rtl8139_leave_transmit_buffer_unmapped(bool leave) {
    rtl_slot().leave_first_tx_unmapped = leave;
}

} // namespace sdf_host
