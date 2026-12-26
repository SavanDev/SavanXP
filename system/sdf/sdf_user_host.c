/* SDF User Host (F2 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
 *
 * Hosts an SDF driver (compiled unchanged from its C source, e.g.
 * drivers/rtl8139/rtl8139_sdf.c) as an Isolated Userland Driver (IUD) SUN
 * process. Receives only its device_claim handle at fd 3 from driverd via
 * SXN_SYS_SPAWN_EX — no ambient authority, no raw device opens. */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/savanxp_native_abi.h"
#include "sdf/sdf.h"
#include "sdf/sdf_nic.h"
#include "sdf/sdf_usb.h"
#include "sxn/sxn.h"

extern const sdf_driver_t sdf_driver_rtl8139;

#define IUD_CLAIM_FD 3
#define IUD_MAX_DMA_BUFS 16u
#define IUD_MAX_FW_BUFS 8u

struct sdf_bar {
    uint8_t index;
    bool mapped;
    bool is_io;
    uint64_t length;
    volatile uint8_t* mmio;
    int32_t section_fd;
};

struct sdf_irq {
    bool active;
    int32_t event_fd;
    sdf_irq_handler_t handler;
    void* drv_ctx;
};

struct sdf_nic {
    bool registered;
    sdf_nic_ops_t ops;
    void* drv_ctx;
    int32_t ring_sec_fd;
    int32_t tx_event_fd;
    struct sxn_nic_ring* ring;
    uint32_t rx_pushed_this_pass;
};

struct sdf_device {
    int32_t claim_fd;
    const sdf_driver_t* driver;
    struct sdf_bar bars[6];
    struct sdf_irq irq;
    struct sdf_nic nic;
    struct {
        bool used;
        uint32_t slot_id;
        int32_t sec_fd;
        void* view;
    } dma_slots[IUD_MAX_DMA_BUFS];
    void* fw_bufs[IUD_MAX_FW_BUFS];
    _Alignas(16) uint8_t drv_ctx[1024];
};

static struct sdf_device g_dev;
static bool g_fail_start = false;
static bool g_fault_dma = false;
static bool g_drop_irq = false;
static bool g_fault_dma_fired = false;
static bool g_audit_security = false;

/* --- SDF C API implementation (user host over SXN_SYS_DEVICE_*) ------------ */

sdf_status_t sdf_pci_get_info(sdf_device_t* dev, sdf_pci_info_t* out) {
    if (dev == NULL || out == NULL) return SDF_ERR_INVALID;
    memset(out, 0, sizeof(*out));
    uint32_t id = 0, class_rev = 0, subsys = 0, irq_reg = 0, bdf = 0;
    if (sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_READ32, 0x00u, (unsigned long)&id) < 0 ||
        sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_READ32, 0x08u, (unsigned long)&class_rev) < 0 ||
        sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_READ32, 0x2cu, (unsigned long)&subsys) < 0 ||
        sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_READ32, 0x3cu, (unsigned long)&irq_reg) < 0 ||
        sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_GET_BDF, 0x00u, (unsigned long)&bdf) < 0) {
        return SDF_ERR_IO;
    }
    out->bus = (uint8_t)((bdf >> 16) & 0xffu);
    out->slot = (uint8_t)((bdf >> 8) & 0xffu);
    out->function = (uint8_t)(bdf & 0xffu);
    out->vendor_id = (uint16_t)(id & 0xffffu);
    out->device_id = (uint16_t)(id >> 16);
    out->revision = (uint8_t)(class_rev & 0xffu);
    out->prog_if = (uint8_t)((class_rev >> 8) & 0xffu);
    out->subclass = (uint8_t)((class_rev >> 16) & 0xffu);
    out->class_code = (uint8_t)((class_rev >> 24) & 0xffu);
    out->subvendor_id = (uint16_t)(subsys & 0xffffu);
    out->subdevice_id = (uint16_t)(subsys >> 16);
    out->irq_line = (uint8_t)(irq_reg & 0xffu);
    return SDF_OK;
}

sdf_status_t sdf_pci_read8(sdf_device_t* dev, uint16_t offset, uint8_t* out) {
    uint32_t val = 0;
    if (dev == NULL || out == NULL) return SDF_ERR_INVALID;
    if (sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_READ8, offset, (unsigned long)&val) < 0) {
        return SDF_ERR_IO;
    }
    *out = (uint8_t)val;
    return SDF_OK;
}

sdf_status_t sdf_pci_read16(sdf_device_t* dev, uint16_t offset, uint16_t* out) {
    uint32_t val = 0;
    if (dev == NULL || out == NULL) return SDF_ERR_INVALID;
    if (sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_READ16, offset, (unsigned long)&val) < 0) {
        return SDF_ERR_IO;
    }
    *out = (uint16_t)val;
    return SDF_OK;
}

sdf_status_t sdf_pci_read32(sdf_device_t* dev, uint16_t offset, uint32_t* out) {
    uint32_t val = 0;
    if (dev == NULL || out == NULL) return SDF_ERR_INVALID;
    if (sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_READ32, offset, (unsigned long)&val) < 0) {
        return SDF_ERR_IO;
    }
    *out = val;
    return SDF_OK;
}

sdf_status_t sdf_pci_write8(sdf_device_t* dev, uint16_t offset, uint8_t value) {
    if (dev == NULL) return SDF_ERR_INVALID;
    return sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_WRITE8, offset, value) < 0 ? SDF_ERR_IO : SDF_OK;
}

sdf_status_t sdf_pci_write16(sdf_device_t* dev, uint16_t offset, uint16_t value) {
    if (dev == NULL) return SDF_ERR_INVALID;
    return sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_WRITE16, offset, value) < 0 ? SDF_ERR_IO : SDF_OK;
}

sdf_status_t sdf_pci_write32(sdf_device_t* dev, uint16_t offset, uint32_t value) {
    if (dev == NULL) return SDF_ERR_INVALID;
    return sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_WRITE32, offset, value) < 0 ? SDF_ERR_IO : SDF_OK;
}

sdf_status_t sdf_pci_set_bus_master(sdf_device_t* dev, bool enable) {
    if (dev == NULL) return SDF_ERR_INVALID;
    return sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_SET_BUS_MASTER, 0, enable ? 1u : 0u) < 0
        ? SDF_ERR_IO
        : SDF_OK;
}

sdf_status_t sdf_pci_get_bus_master(sdf_device_t* dev, bool* enabled) {
    uint32_t val = 0;
    if (dev == NULL || enabled == NULL) return SDF_ERR_INVALID;
    if (sxn_device_config(dev->claim_fd, SXN_DEVICE_CFG_GET_BUS_MASTER, 0, (unsigned long)&val) < 0) {
        return SDF_ERR_IO;
    }
    *enabled = val != 0u;
    return SDF_OK;
}

sdf_status_t sdf_bar_map(sdf_device_t* dev, uint8_t bar_index, sdf_bar_t** out) {
    if (dev == NULL || out == NULL || bar_index >= 6u) return SDF_ERR_INVALID;
    struct sdf_bar* bar = &dev->bars[bar_index];
    if (bar->mapped) {
        *out = bar;
        return SDF_OK;
    }
    struct sxn_device_bar_info info;
    memset(&info, 0, sizeof(info));
    if (sxn_device_bar_map(dev->claim_fd, bar_index, &info) < 0) {
        return SDF_ERR_IO;
    }
    bar->index = bar_index;
    bar->is_io = info.is_io != 0u;
    bar->length = info.length;
    bar->section_fd = info.section_handle;
    bar->mmio = NULL;
    if (!bar->is_io && bar->section_fd >= 0) {
        const long addr = sxn_map_view(bar->section_fd, SXN_SECTION_READ | SXN_SECTION_WRITE);
        if (addr < 0) {
            sxn_close(bar->section_fd);
            bar->section_fd = -1;
            return SDF_ERR_NO_MEMORY;
        }
        bar->mmio = (volatile uint8_t*)(uintptr_t)addr;
    }
    bar->mapped = true;
    *out = bar;
    return SDF_OK;
}

bool sdf_bar_is_io(const sdf_bar_t* bar) { return bar != NULL && bar->mapped && bar->is_io; }
uint64_t sdf_bar_length(const sdf_bar_t* bar) { return (bar != NULL && bar->mapped) ? bar->length : 0u; }

uint8_t sdf_bar_read8(sdf_bar_t* bar, uint64_t offset) {
    if (bar == NULL || !bar->mapped || offset >= bar->length) return 0xffu;
    if (bar->is_io) {
        struct sxn_device_port_io io = {bar->index, SXN_DEVICE_PORT_READ8, offset, 0, 0};
        return sxn_device_port_io(g_dev.claim_fd, &io) == 0 ? (uint8_t)io.value : 0xffu;
    }
    return bar->mmio[offset];
}

uint16_t sdf_bar_read16(sdf_bar_t* bar, uint64_t offset) {
    if (bar == NULL || !bar->mapped || offset > bar->length || bar->length - offset < 2u) return 0xffffu;
    if (bar->is_io) {
        struct sxn_device_port_io io = {bar->index, SXN_DEVICE_PORT_READ16, offset, 0, 0};
        return sxn_device_port_io(g_dev.claim_fd, &io) == 0 ? (uint16_t)io.value : 0xffffu;
    }
    return *(volatile uint16_t*)(bar->mmio + offset);
}

uint32_t sdf_bar_read32(sdf_bar_t* bar, uint64_t offset) {
    if (bar == NULL || !bar->mapped || offset > bar->length || bar->length - offset < 4u) return 0xffffffffu;
    if (bar->is_io) {
        struct sxn_device_port_io io = {bar->index, SXN_DEVICE_PORT_READ32, offset, 0, 0};
        return sxn_device_port_io(g_dev.claim_fd, &io) == 0 ? io.value : 0xffffffffu;
    }
    return *(volatile uint32_t*)(bar->mmio + offset);
}

uint64_t sdf_bar_read64(sdf_bar_t* bar, uint64_t offset) {
    if (bar == NULL || !bar->mapped || offset > bar->length || bar->length - offset < 8u) return ~0ull;
    const uint64_t lo = sdf_bar_read32(bar, offset);
    const uint64_t hi = sdf_bar_read32(bar, offset + 4u);
    return lo | (hi << 32);
}

void sdf_bar_write8(sdf_bar_t* bar, uint64_t offset, uint8_t value) {
    if (bar == NULL || !bar->mapped || offset >= bar->length) return;
    if (bar->is_io) {
        struct sxn_device_port_io io = {bar->index, SXN_DEVICE_PORT_WRITE8, offset, value, 0};
        (void)sxn_device_port_io(g_dev.claim_fd, &io);
        return;
    }
    bar->mmio[offset] = value;
}

void sdf_bar_write16(sdf_bar_t* bar, uint64_t offset, uint16_t value) {
    if (bar == NULL || !bar->mapped || offset > bar->length || bar->length - offset < 2u) return;
    if (bar->is_io) {
        struct sxn_device_port_io io = {bar->index, SXN_DEVICE_PORT_WRITE16, offset, value, 0};
        (void)sxn_device_port_io(g_dev.claim_fd, &io);
        return;
    }
    *(volatile uint16_t*)(bar->mmio + offset) = value;
}

void sdf_bar_write32(sdf_bar_t* bar, uint64_t offset, uint32_t value) {
    if (bar == NULL || !bar->mapped || offset > bar->length || bar->length - offset < 4u) return;
    if (bar->is_io) {
        struct sxn_device_port_io io = {bar->index, SXN_DEVICE_PORT_WRITE32, offset, value, 0};
        (void)sxn_device_port_io(g_dev.claim_fd, &io);
        return;
    }
    *(volatile uint32_t*)(bar->mmio + offset) = value;
}

void sdf_bar_write64(sdf_bar_t* bar, uint64_t offset, uint64_t value) {
    if (bar == NULL || !bar->mapped || offset > bar->length || bar->length - offset < 8u) return;
    sdf_bar_write32(bar, offset, (uint32_t)value);
    sdf_bar_write32(bar, offset + 4u, (uint32_t)(value >> 32));
}

sdf_status_t sdf_irq_request(sdf_device_t* dev, uint32_t flags, sdf_irq_handler_t handler,
    void* drv_ctx, sdf_irq_t** out) {
    if (dev == NULL || handler == NULL || out == NULL) return SDF_ERR_INVALID;
    const long ev_fd = sxn_device_irq_create(dev->claim_fd, flags);
    if (ev_fd < 0) {
        return SDF_ERR_UNSUPPORTED;
    }
    dev->irq.active = true;
    dev->irq.event_fd = (int32_t)ev_fd;
    dev->irq.handler = handler;
    dev->irq.drv_ctx = drv_ctx;
    *out = &dev->irq;
    return SDF_OK;
}

void sdf_irq_ack_rearm(sdf_irq_t* irq) {
    if (g_drop_irq) {
        return;
    }
    if (irq != NULL && irq->active) {
        (void)sxn_device_irq_rearm(g_dev.claim_fd);
    }
}

sdf_status_t sdf_dma_alloc(sdf_device_t* dev, uint64_t bytes, const sdf_dma_constraints_t* constraints,
    uint32_t access, sdf_dma_buf_t* out) {
    if (dev == NULL || out == NULL || bytes == 0u) return SDF_ERR_INVALID;
    size_t idx = IUD_MAX_DMA_BUFS;
    for (size_t i = 0; i < IUD_MAX_DMA_BUFS; ++i) {
        if (!dev->dma_slots[i].used) {
            idx = i;
            break;
        }
    }
    if (idx == IUD_MAX_DMA_BUFS) return SDF_ERR_NO_MEMORY;

    struct sxn_device_dma_alloc req;
    memset(&req, 0, sizeof(req));
    req.bytes = bytes;
    req.address_mask = (constraints != NULL && constraints->address_mask != 0) ? constraints->address_mask : UINT64_MAX;
    req.alignment = (constraints != NULL && constraints->alignment != 0) ? constraints->alignment : 4096u;
    req.boundary = constraints != NULL ? constraints->boundary : 0u;
    req.access = access;
    req.section_handle = -1;

    if (sxn_device_dma_alloc(dev->claim_fd, &req) < 0 || req.section_handle < 0) {
        return SDF_ERR_NO_MEMORY;
    }
    const long view = sxn_map_view(req.section_handle, SXN_SECTION_READ | SXN_SECTION_WRITE);
    if (view < 0) {
        sxn_close(req.section_handle);
        (void)sxn_device_dma_free(dev->claim_fd, req.slot_id);
        return SDF_ERR_NO_MEMORY;
    }

    dev->dma_slots[idx].used = true;
    dev->dma_slots[idx].slot_id = req.slot_id;
    dev->dma_slots[idx].sec_fd = req.section_handle;
    dev->dma_slots[idx].view = (void*)(uintptr_t)view;

    out->cpu_addr = (void*)(uintptr_t)view;
    out->dev_addr = req.device_address;
    out->size = bytes;
    out->access = access;
    out->_host_slot = (uint32_t)idx;
    return SDF_OK;
}

void sdf_dma_free(sdf_device_t* dev, sdf_dma_buf_t* buf) {
    if (dev == NULL || buf == NULL || buf->cpu_addr == NULL) return;
    const uint32_t idx = buf->_host_slot;
    if (idx < IUD_MAX_DMA_BUFS && dev->dma_slots[idx].used) {
        (void)sxn_unmap_view((uint64_t)(uintptr_t)dev->dma_slots[idx].view);
        sxn_close(dev->dma_slots[idx].sec_fd);
        (void)sxn_device_dma_free(dev->claim_fd, dev->dma_slots[idx].slot_id);
        dev->dma_slots[idx].used = false;
    }
    memset(buf, 0, sizeof(*buf));
}

void sdf_dma_sync(sdf_device_t* dev, const sdf_dma_buf_t* buf, sdf_dma_sync_t dir) {
    (void)dev; (void)buf; (void)dir;
    __sync_synchronize();
}

uint64_t sdf_monotonic_ns(void) {
    return sxn_clock_ns();
}

void sdf_udelay(uint32_t microseconds) {
    const uint32_t capped = microseconds > 5000u ? 5000u : microseconds;
    const uint64_t deadline = sxn_clock_ns() + (uint64_t)capped * 1000ull;
    while (sxn_clock_ns() < deadline) {
        sdf_cpu_relax();
    }
}

void sdf_cpu_relax(void) {
    __asm__ volatile("pause" : : : "memory");
}

void* sdf_memcpy(void* dst, const void* src, size_t n) { return memcpy(dst, src, n); }
void* sdf_memset(void* dst, int value, size_t n) { return memset(dst, value, n); }
int sdf_memcmp(const void* a, const void* b, size_t n) { return memcmp(a, b, n); }
size_t sdf_strlen(const char* s) { return strlen(s); }

void sdf_log(sdf_device_t* dev, sdf_log_level_t level, const char* fmt, ...) {
    if (level == SDF_LOG_DEBUG || fmt == NULL) return;
    char msg[192];
    char line[224];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);
    snprintf(line, sizeof(line), "%s(iud): %s",
        (dev != NULL && dev->driver != NULL) ? dev->driver->name : "sdf", msg);
    (void)sxn_log(line);
}

void sdf_report_fault(sdf_device_t* dev, const char* reason) {
    sdf_log(dev, SDF_LOG_ERROR, "fault: %s", reason != NULL ? reason : "unknown");
}

sdf_status_t sdf_nic_register(sdf_device_t* dev, const sdf_nic_ops_t* ops, void* drv_ctx, sdf_nic_t** out) {
    if (dev == NULL || ops == NULL || out == NULL) return SDF_ERR_INVALID;
    struct sxn_device_nic_attach ch = {-1, -1};
    if (sxn_device_nic_attach(dev->claim_fd, &ch) < 0 || ch.ring_section_handle < 0 || ch.tx_event_handle < 0) {
        return SDF_ERR_IO;
    }
    const long view = sxn_map_view(ch.ring_section_handle, SXN_SECTION_READ | SXN_SECTION_WRITE);
    if (view < 0) {
        sxn_close(ch.ring_section_handle);
        sxn_close(ch.tx_event_handle);
        return SDF_ERR_NO_MEMORY;
    }
    dev->nic.registered = true;
    dev->nic.ops = *ops;
    dev->nic.drv_ctx = drv_ctx;
    dev->nic.ring_sec_fd = ch.ring_section_handle;
    dev->nic.tx_event_fd = ch.tx_event_handle;
    dev->nic.ring = (struct sxn_nic_ring*)(uintptr_t)view;
    dev->nic.ring->host_ready = 1u;
    *out = &dev->nic;
    return SDF_OK;
}

void sdf_nic_rx_frame(sdf_nic_t* nic, const void* frame, size_t length) {
    if (nic == NULL || nic->ring == NULL || frame == NULL || length == 0u || length > SXN_NIC_FRAME_CAPACITY) {
        return;
    }
    struct sxn_nic_ring* ring = nic->ring;
    const uint32_t head = ring->rx_head;
    const uint32_t tail = ring->rx_tail;
    if (tail - head >= SXN_NIC_RING_SLOTS) {
        return;
    }
    struct sxn_nic_ring_slot* slot = &ring->rx[tail % SXN_NIC_RING_SLOTS];
    memcpy(slot->data, frame, length);
    slot->length = (uint32_t)length;
    slot->flags = 0u;
    __sync_synchronize();
    ring->rx_tail = tail + 1u;
    ++nic->rx_pushed_this_pass;
}

void sdf_nic_report_status(sdf_nic_t* nic, sdf_nic_status_t status) {
    if (nic != NULL && nic->ring != NULL && status == SDF_NIC_STATUS_BRING_UP_FAILED) {
        nic->ring->bring_up_failed = 1u;
    }
}

static bool valid_firmware_name(const char* name) {
    if (name == NULL || name[0] == '\0') return false;
    if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) return false;
    size_t len = 0;
    while (name[len] != '\0') {
        const char c = name[len];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok || len >= 64u) return false;
        ++len;
    }
    return true;
}

sdf_status_t sdf_firmware_load(sdf_device_t* dev, const char* name, sdf_firmware_t* out) {
    if (dev == NULL || out == NULL || !valid_firmware_name(name)) {
        return SDF_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    size_t fw_slot = IUD_MAX_FW_BUFS;
    for (size_t i = 0; i < IUD_MAX_FW_BUFS; ++i) {
        if (dev->fw_bufs[i] == NULL) {
            fw_slot = i;
            break;
        }
    }
    if (fw_slot == IUD_MAX_FW_BUFS) {
        return SDF_ERR_NO_MEMORY;
    }
    char path[96];
    snprintf(path, sizeof(path), "/system/firmware/%s", name);
    /* Refuse symlinks and non-regular nodes under /system/firmware/. */
    struct sxn_file_info linfo;
    memset(&linfo, 0, sizeof(linfo));
    if (sxn_query_link(path, &linfo) < 0) {
        return SDF_ERR_NOT_FOUND;
    }
    if (linfo.type != SXN_FILE_TYPE_FILE) {
        return SDF_ERR_INVALID;
    }
    const long fd = sxn_open_file(path, SXN_FILE_READ);
    if (fd < 0) {
        return SDF_ERR_NOT_FOUND;
    }
    struct sxn_file_info fi;
    memset(&fi, 0, sizeof(fi));
    if (sxn_query_file(fd, &fi) < 0 || fi.type != SXN_FILE_TYPE_FILE ||
        fi.size == 0u || fi.size > (4u * 1024u * 1024u)) {
        sxn_close((int)fd);
        return SDF_ERR_IO;
    }
    uint8_t* buf = (uint8_t*)malloc((size_t)fi.size);
    if (buf == NULL) {
        sxn_close((int)fd);
        return SDF_ERR_NO_MEMORY;
    }
    size_t got = 0;
    while (got < (size_t)fi.size) {
        const long n = sxn_read((int)fd, buf + got, (size_t)fi.size - got);
        if (n <= 0) {
            free(buf);
            sxn_close((int)fd);
            return SDF_ERR_IO;
        }
        got += (size_t)n;
    }
    sxn_close((int)fd);
    dev->fw_bufs[fw_slot] = buf;
    out->data = buf;
    out->size = got;
    out->_host_ptr = buf;
    return SDF_OK;
}

void sdf_firmware_free(sdf_device_t* dev, sdf_firmware_t* fw) {
    if (fw == NULL) return;
    if (fw->_host_ptr != NULL) {
        if (dev != NULL) {
            for (size_t i = 0; i < IUD_MAX_FW_BUFS; ++i) {
                if (dev->fw_bufs[i] == fw->_host_ptr) {
                    dev->fw_bufs[i] = NULL;
                    break;
                }
            }
        }
        free(fw->_host_ptr);
    }
    memset(fw, 0, sizeof(*fw));
}

sdf_status_t sdf_usb_get_info(sdf_device_t* dev, sdf_usb_info_t* out) {
    if (dev == NULL || out == NULL) return SDF_ERR_INVALID;
    struct sxn_device_usb_info info;
    memset(&info, 0, sizeof(info));
    struct sxn_device_usb_op op;
    memset(&op, 0, sizeof(op));
    op.op = SXN_DEVICE_USB_GET_INFO;
    op.length = sizeof(info);
    op.buffer = (uint64_t)(uintptr_t)&info;
    if (sxn_device_usb_op(dev->claim_fd, &op) < 0) return SDF_ERR_IO;
    memset(out, 0, sizeof(*out));
    out->vendor_id = info.vendor_id;
    out->product_id = info.product_id;
    out->bcd_device = info.bcd_device;
    out->speed = info.speed;
    out->interface_number = info.interface_number;
    out->interface_class = info.interface_class;
    out->interface_subclass = info.interface_subclass;
    out->interface_protocol = info.interface_protocol;
    out->endpoint_count = info.endpoint_count;
    for (uint8_t i = 0; i < info.endpoint_count && i < SDF_USB_MAX_ENDPOINTS; ++i) {
        out->endpoints[i].address = info.endpoints[i].address;
        out->endpoints[i].attributes = info.endpoints[i].attributes;
        out->endpoints[i].max_packet_size = info.endpoints[i].max_packet_size;
        out->endpoints[i].interval = info.endpoints[i].interval;
    }
    return SDF_OK;
}

sdf_status_t sdf_usb_control(sdf_device_t* dev, const sdf_usb_setup_t* setup, void* data, uint32_t* actual) {
    if (dev == NULL || setup == NULL) return SDF_ERR_INVALID;
    struct sxn_device_usb_op op;
    memset(&op, 0, sizeof(op));
    op.op = SXN_DEVICE_USB_CONTROL;
    op.request_type = setup->request_type;
    op.request = setup->request;
    op.value = setup->value;
    op.index = setup->index;
    op.length = setup->length;
    op.buffer = (uint64_t)(uintptr_t)data;
    const long rc = sxn_device_usb_op(dev->claim_fd, &op);
    if (actual != NULL) *actual = op.actual;
    return rc < 0 ? SDF_ERR_IO : SDF_OK;
}

sdf_status_t sdf_usb_bulk(sdf_device_t* dev, uint8_t endpoint, void* data, uint32_t length,
    uint32_t* actual, uint32_t timeout_ms) {
    if (dev == NULL) return SDF_ERR_INVALID;
    struct sxn_device_usb_op op;
    memset(&op, 0, sizeof(op));
    op.op = SXN_DEVICE_USB_BULK;
    op.endpoint = endpoint;
    op.length = length;
    op.timeout_ms = timeout_ms;
    op.buffer = (uint64_t)(uintptr_t)data;
    const long rc = sxn_device_usb_op(dev->claim_fd, &op);
    if (actual != NULL) *actual = op.actual;
    return rc < 0 ? SDF_ERR_IO : SDF_OK;
}

sdf_status_t sdf_usb_interrupt(sdf_device_t* dev, uint8_t endpoint, void* data, uint32_t length,
    uint32_t* actual, uint32_t timeout_ms) {
    if (dev == NULL) return SDF_ERR_INVALID;
    struct sxn_device_usb_op op;
    memset(&op, 0, sizeof(op));
    op.op = SXN_DEVICE_USB_INTERRUPT;
    op.endpoint = endpoint;
    op.length = length;
    op.timeout_ms = timeout_ms;
    op.buffer = (uint64_t)(uintptr_t)data;
    const long rc = sxn_device_usb_op(dev->claim_fd, &op);
    if (actual != NULL) *actual = op.actual;
    return rc < 0 ? SDF_ERR_IO : SDF_OK;
}

sdf_status_t sdf_usb_clear_halt(sdf_device_t* dev, uint8_t endpoint) {
    if (dev == NULL) return SDF_ERR_INVALID;
    struct sxn_device_usb_op op;
    memset(&op, 0, sizeof(op));
    op.op = SXN_DEVICE_USB_CLEAR_HALT;
    op.endpoint = endpoint;
    return sxn_device_usb_op(dev->claim_fd, &op) < 0 ? SDF_ERR_IO : SDF_OK;
}

/* --- User host event loop -------------------------------------------------- */

static void service_nic_pass(struct sdf_device* dev) {
    struct sdf_nic* nic = &dev->nic;
    struct sxn_nic_ring* ring = nic->ring;
    if (!nic->registered || ring == NULL) {
        return;
    }

    if (ring->bring_up_failed != 0u) {
        (void)sxn_log("iud_rtl8139: device faulted; exiting for restart");
        sxn_exit(3);
    }

    if (ring->bring_up_requested != 0u && ring->link_up == 0u && ring->bring_up_failed == 0u) {
        if (nic->ops.bring_up != NULL && nic->ops.bring_up(nic->drv_ctx) == SDF_OK) {
            if (nic->ops.get_mac != NULL) {
                nic->ops.get_mac(nic->drv_ctx, ring->mac);
            }
            uint32_t delivered = 0u;
            ring->irq_routed = (nic->ops.get_interrupts != NULL &&
                nic->ops.get_interrupts(nic->drv_ctx, &delivered)) ? 1u : 0u;
            ring->irq_delivered = delivered;
            __sync_synchronize();
            ring->link_up = 1u;
            (void)sxn_log("iud_rtl8139: link up");
            if (g_fault_dma && !g_fault_dma_fired) {
                g_fault_dma_fired = true;
                /* Deliberately program an unmapped DMA address outside the
                 * IOMMU domain (0x90000000) to exercise F3 DMA fault containment. */
                sdf_bar_write32(&dev->bars[0], 0x20u, 0x90000000u);
                sdf_bar_write32(&dev->bars[0], 0x10u, 60u);
            }
        } else {
            ring->bring_up_failed = 1u;
            (void)sxn_log("iud_rtl8139: bring_up failed");
            sxn_exit(2);
        }
    }

    if (ring->link_up != 0u) {
        /* Drain TX ring from kernel proxy. */
        while (ring->tx_head != ring->tx_tail) {
            const uint32_t head = ring->tx_head;
            const struct sxn_nic_ring_slot* slot = &ring->tx[head % SXN_NIC_RING_SLOTS];
            if (slot->length > 0u && slot->length <= SXN_NIC_FRAME_CAPACITY && nic->ops.transmit != NULL) {
                const sdf_status_t st = nic->ops.transmit(nic->drv_ctx, slot->data, slot->length);
                if (st == SDF_ERR_BUSY) {
                    break;
                }
            }
            __sync_synchronize();
            ring->tx_head = head + 1u;
        }

        if (nic->ops.poll_receive != NULL) {
            nic->ops.poll_receive(nic->drv_ctx);
        }

        if (nic->ops.get_stats != NULL) {
            sdf_nic_stats_t stats = {0};
            nic->ops.get_stats(nic->drv_ctx, &stats);
            ring->tx_frames = stats.tx_frames;
            ring->rx_frames = stats.rx_frames;
            ring->tx_errors = stats.tx_errors;
            ring->rx_errors = stats.rx_errors;
        }
        if (nic->ops.get_interrupts != NULL) {
            uint32_t delivered = 0u;
            ring->irq_routed = nic->ops.get_interrupts(nic->drv_ctx, &delivered) ? 1u : 0u;
            ring->irq_delivered = delivered;
        }

        if (nic->rx_pushed_this_pass != 0u) {
            nic->rx_pushed_this_pass = 0u;
            (void)sxn_device_nic_notify(dev->claim_fd, 0u);
        }
    }
}

static void audit_fail(const char* step) {
    char msg[128];
    snprintf(msg, sizeof(msg), "IUD SECURITY AUDIT FAIL: %s", step);
    (void)sxn_log(msg);
    sxn_exit(3);
}

/* Exercises IUD security, rollback, integer-overflow and anti-UAF invariants
 * from inside a real driverd-spawned host process holding fd 3 (claim_fd),
 * then exits so driverd restarts a clean host for netsmoke recovery. */
static void run_security_audit(void) {
    /* 1. Unprivileged identity and privilege boundary checks. */
    struct sxn_identity id;
    memset(&id, 0, sizeof(id));
    if (sxn_query_identity(&id) != 0 || id.uid != 65534u || id.euid != 65534u || id.gid != 65534u) {
        audit_fail("identity is not unprivileged 65534");
    }
    if (sxn_open_file("/system/driverd.sxe", SXN_FILE_WRITE) >= 0) {
        audit_fail("unprivileged IUD opened /system file for write");
    }
    struct sxn_device_claim_request creq;
    struct sxn_device_claim_info cinfo;
    memset(&creq, 0, sizeof(creq));
    creq.instance_id = 0x7fffffffu;
    memcpy(creq.driver_name, "rogue", 6);
    if (sxn_device_claim(&creq, &cinfo) != -SX_EPERM) {
        audit_fail("unprivileged IUD claim was not -EPERM");
    }
    if (sxn_device_manage(0x7fffffffu, SXN_DEVICE_CTL_DISABLE, 0u) != -SX_EPERM) {
        audit_fail("unprivileged IUD manage DISABLE was not -EPERM");
    }
    if (sxn_device_policy(SXN_DEVICE_POLICY_SET_CONFINEMENT, 1u) != -SX_EPERM) {
        audit_fail("unprivileged IUD policy SET was not -EPERM");
    }
    if (sxn_port_create("sys.rogue_iud") != -SX_EPERM) {
        audit_fail("unprivileged IUD created sys.* service port");
    }

    /* 2. Full sdf_pci_get_info() population (including BDF, class, irq). */
    sdf_pci_info_t pci;
    if (sdf_pci_get_info(&g_dev, &pci) != SDF_OK ||
        pci.vendor_id != 0x10ecu || pci.device_id != 0x8139u ||
        pci.class_code != 0x02u || pci.irq_line == 0u || pci.slot == 0u) {
        audit_fail("sdf_pci_get_info incomplete or mismatched");
    }

    /* 3. Cross-type claim confusion: USB op on a PCI claim must fail with -ENODEV. */
    struct sxn_device_usb_op uop;
    memset(&uop, 0, sizeof(uop));
    uop.op = SXN_DEVICE_USB_GET_INFO;
    uop.length = sizeof(struct sxn_device_usb_info);
    if (sxn_device_usb_op(g_dev.claim_fd, &uop) != -SX_ENODEV) {
        audit_fail("USB op on PCI claim was not -ENODEV");
    }

    /* 4. Filtered PCI config space writes must be rejected with -EPERM. */
    if (sxn_device_config(g_dev.claim_fd, SXN_DEVICE_CFG_WRITE16, 0x04u, 0u) != -SX_EPERM ||
        sxn_device_config(g_dev.claim_fd, SXN_DEVICE_CFG_WRITE32, 0x10u, 0u) != -SX_EPERM) {
        audit_fail("filtered config write was not -EPERM");
    }

    /* 5. BAR / port_io uint64_t integer-overflow bounds checks. */
    sdf_bar_t* bar0 = NULL;
    if (sdf_bar_map(&g_dev, 0u, &bar0) != SDF_OK || bar0 == NULL || !bar0->is_io || bar0->length < 4u) {
        audit_fail("bar0 map failed");
    }
    const uint64_t bad_offsets16[] = {UINT64_MAX, UINT64_MAX - 1u, bar0->length, bar0->length - 1u};
    for (size_t i = 0; i < sizeof(bad_offsets16) / sizeof(bad_offsets16[0]); ++i) {
        struct sxn_device_port_io pio = {0u, SXN_DEVICE_PORT_READ16, bad_offsets16[i], 0u, 0u};
        if (sxn_device_port_io(g_dev.claim_fd, &pio) != -SX_EINVAL) {
            audit_fail("port_io READ16 accepted out-of-bounds/overflow offset");
        }
        pio.op = SXN_DEVICE_PORT_WRITE16;
        if (sxn_device_port_io(g_dev.claim_fd, &pio) != -SX_EINVAL) {
            audit_fail("port_io WRITE16 accepted out-of-bounds/overflow offset");
        }
    }
    const uint64_t bad_offsets32[] = {UINT64_MAX, UINT64_MAX - 1u, UINT64_MAX - 3u, bar0->length, bar0->length - 3u};
    for (size_t i = 0; i < sizeof(bad_offsets32) / sizeof(bad_offsets32[0]); ++i) {
        struct sxn_device_port_io pio = {0u, SXN_DEVICE_PORT_READ32, bad_offsets32[i], 0u, 0u};
        if (sxn_device_port_io(g_dev.claim_fd, &pio) != -SX_EINVAL) {
            audit_fail("port_io READ32 accepted out-of-bounds/overflow offset");
        }
    }
    if (sdf_bar_read16(bar0, UINT64_MAX - 1u) != 0xffffu ||
        sdf_bar_read32(bar0, UINT64_MAX - 3u) != 0xffffffffu ||
        sdf_bar_read64(bar0, UINT64_MAX - 7u) != ~0ull) {
        audit_fail("sdf_bar_read wrapped on near-UINT64_MAX offset");
    }

    /* 6. Syscall error-path rollback under FD exhaustion and bad user pointers. */
    const long base_ev = sxn_event_create(0u);
    if (base_ev < 0) {
        audit_fail("base event create failed");
    }
    int dummy_fds[128];
    size_t dummy_count = 0;
    while (dummy_count < 128u) {
        const long dup = sxn_duplicate(base_ev);
        if (dup < 0) {
            break;
        }
        dummy_fds[dummy_count++] = (int)dup;
    }
    if (dummy_count == 0u) {
        audit_fail("could not fill FD table");
    }
    /* 6a. 0 free FDs: irq_create, dma_alloc and nic_attach must fail and roll back. */
    if (sxn_device_irq_create(g_dev.claim_fd, 1u) != -SX_ENOMEM) {
        audit_fail("irq_create did not fail with -ENOMEM when FD table full");
    }
    struct sxn_device_dma_alloc dma_req;
    memset(&dma_req, 0, sizeof(dma_req));
    dma_req.bytes = 4096u;
    dma_req.address_mask = 0xffffffffull;
    dma_req.alignment = 4096u;
    dma_req.access = 3u;
    if (sxn_device_dma_alloc(g_dev.claim_fd, &dma_req) != -SX_ENOMEM) {
        audit_fail("dma_alloc did not fail with -ENOMEM when FD table full");
    }
    struct sxn_device_nic_attach nic_ch = {-1, -1};
    if (sxn_device_nic_attach(g_dev.claim_fd, &nic_ch) != -SX_ENOMEM) {
        audit_fail("nic_attach (0 FDs) did not fail with -ENOMEM");
    }
    /* 6b. 1 free FD: nic_attach allocates ring_fd then fails on ev_fd; must roll back both. */
    sxn_close(dummy_fds[--dummy_count]);
    if (sxn_device_nic_attach(g_dev.claim_fd, &nic_ch) != -SX_ENOMEM) {
        audit_fail("nic_attach (1 FD) did not fail with -ENOMEM");
    }
    while (dummy_count > 0u) {
        sxn_close(dummy_fds[--dummy_count]);
    }
    sxn_close((int)base_ev);

    /* 6c. Bad user pointer in nic_attach must roll back both FDs and kernel proxy. */
    if (sxn_device_nic_attach(g_dev.claim_fd, (struct sxn_device_nic_attach*)(uintptr_t)1u) != -SX_EINVAL) {
        audit_fail("nic_attach with bad pointer did not return -EINVAL");
    }

    /* 6d. All three operations must succeed cleanly now (proving rollback left no residue). */
    const long irq_fd = sxn_device_irq_create(g_dev.claim_fd, 1u);
    if (irq_fd < 0) {
        audit_fail("irq_create retry after rollback failed");
    }
    if (sxn_device_nic_attach(g_dev.claim_fd, &nic_ch) != 0 ||
        nic_ch.ring_section_handle < 0 || nic_ch.tx_event_handle < 0) {
        audit_fail("nic_attach retry after rollback failed");
    }
    memset(&dma_req, 0, sizeof(dma_req));
    dma_req.bytes = 4096u;
    dma_req.address_mask = 0xffffffffull;
    dma_req.alignment = 4096u;
    dma_req.access = 3u;
    if (sxn_device_dma_alloc(g_dev.claim_fd, &dma_req) != 0 || dma_req.section_handle < 0) {
        audit_fail("dma_alloc retry after rollback failed");
    }

    /* 7. Anti-UAF lifetime: mapped DMA & NIC ring sections must keep their physical
     * pages alive after dma_free + close(claim_fd) under physical page churn. */
    const long dma_view_addr = sxn_map_view(dma_req.section_handle, SXN_SECTION_READ | SXN_SECTION_WRITE);
    const long ring_view_addr = sxn_map_view(nic_ch.ring_section_handle, SXN_SECTION_READ | SXN_SECTION_WRITE);
    if (dma_view_addr < 0 || ring_view_addr < 0) {
        audit_fail("mapping DMA/ring views failed");
    }
    uint8_t* dma_bytes = (uint8_t*)(uintptr_t)dma_view_addr;
    struct sxn_nic_ring* ring = (struct sxn_nic_ring*)(uintptr_t)ring_view_addr;
    memset(dma_bytes, 0x5Au, 4096u);
    dma_bytes[0] = 0x11u;
    dma_bytes[4095] = 0xEEu;

    if (sxn_device_dma_free(g_dev.claim_fd, dma_req.slot_id) != 0) {
        audit_fail("dma_free before teardown failed");
    }
    /* Close the claim handle so kernel destroy_claim() runs while views stay mapped. */
    if (sxn_close(g_dev.claim_fd) != 0) {
        audit_fail("close(claim_fd) failed");
    }
    g_dev.claim_fd = -1;

    /* Write ring sentinel after teardown detached the kernel NIC proxy. */
    for (size_t i = 0; i < 64u; ++i) {
        ring->rx[0].data[i] = (uint8_t)(0xA0u ^ (uint8_t)i);
    }

    /* Churn physical memory via fresh anonymous sections to detect premature page free. */
    for (unsigned round = 0; round < 4u; ++round) {
        const long sec = sxn_section_create(256u * 1024u, SXN_SECTION_READ | SXN_SECTION_WRITE);
        if (sec < 0) {
            audit_fail("churn section_create failed");
        }
        const long addr = sxn_map_view((int)sec, SXN_SECTION_READ | SXN_SECTION_WRITE);
        if (addr < 0) {
            sxn_close((int)sec);
            audit_fail("churn map_view failed");
        }
        memset((void*)(uintptr_t)addr, 0xCC, 256u * 1024u);
        (void)sxn_unmap_view((uint64_t)addr);
        sxn_close((int)sec);
    }

    if (dma_bytes[0] != 0x11u || dma_bytes[2048] != 0x5Au || dma_bytes[4095] != 0xEEu) {
        audit_fail("DMA section pages were corrupted after claim teardown (UAF)");
    }
    for (size_t i = 0; i < 64u; ++i) {
        if (ring->rx[0].data[i] != (uint8_t)(0xA0u ^ (uint8_t)i)) {
            audit_fail("NIC ring section pages were corrupted after claim teardown (UAF)");
        }
    }

    (void)sxn_unmap_view((uint64_t)dma_view_addr);
    (void)sxn_unmap_view((uint64_t)ring_view_addr);
    sxn_close(dma_req.section_handle);
    sxn_close(nic_ch.ring_section_handle);
    sxn_close(nic_ch.tx_event_handle);
    sxn_close((int)irq_fd);

    (void)sxn_log("IUD SECURITY AUDIT PASS");
    /* Exit non-zero so driverd restarts a fresh production host for netsmoke. */
    sxn_exit(2);
}

int main(int argc, char** argv) {
    memset(&g_dev, 0, sizeof(g_dev));
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--fail-start") == 0) {
            g_fail_start = true;
        } else if (strcmp(argv[i], "--fault-dma") == 0) {
            g_fault_dma = true;
        } else if (strcmp(argv[i], "--drop-irq") == 0) {
            g_drop_irq = true;
        } else if (strcmp(argv[i], "--audit-security") == 0) {
            g_audit_security = true;
        }
    }
    if (g_fail_start) {
        (void)sxn_log("iud_rtl8139: failing start as requested (--fail-start)");
        sxn_exit(2);
    }

    g_dev.claim_fd = IUD_CLAIM_FD;
    g_dev.driver = &sdf_driver_rtl8139;
    if (g_audit_security) {
        run_security_audit();
    }

    if (sdf_driver_rtl8139.start(&g_dev, g_dev.drv_ctx) != SDF_OK) {
        for (size_t i = 0; i < IUD_MAX_FW_BUFS; ++i) {
            if (g_dev.fw_bufs[i] != NULL) {
                free(g_dev.fw_bufs[i]);
                g_dev.fw_bufs[i] = NULL;
            }
        }
        (void)sxn_log("iud_rtl8139: driver start failed");
        sxn_exit(1);
    }
    (void)sxn_log("iud_rtl8139: started");

    for (;;) {
        int32_t wait_handles[2];
        unsigned long wait_count = 0;
        int tx_idx = -1;
        int irq_idx = -1;

        if (g_dev.irq.active && g_dev.irq.event_fd >= 0) {
            irq_idx = (int)wait_count;
            wait_handles[wait_count++] = g_dev.irq.event_fd;
        }
        if (g_dev.nic.registered && g_dev.nic.tx_event_fd >= 0) {
            tx_idx = (int)wait_count;
            wait_handles[wait_count++] = g_dev.nic.tx_event_fd;
        }

        const long woken = wait_count > 0 ? sxn_wait_many(wait_handles, wait_count, 5) : -1;
        if (g_dev.irq.active && g_dev.irq.handler != NULL) {
            if ((woken >= 0 && woken == irq_idx) ||
                (woken != irq_idx && sxn_wait_one(g_dev.irq.event_fd, 0) == 0)) {
                g_dev.irq.handler(&g_dev, &g_dev.irq, g_dev.irq.drv_ctx);
            }
        }
        (void)tx_idx;
        service_nic_pass(&g_dev);
    }
}
