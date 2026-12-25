/* SDF Test Host implementation (tests/host/sdf_test_host.h). */

#include "sdf_test_host.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct sdf_device {
    sdf_test_host_t* host;
};

struct sdf_bar {
    sdf_test_host_t* host;
    uint8_t index;
};

struct sdf_irq {
    sdf_test_host_t* host;
};

struct sdf_nic {
    sdf_test_host_t* host;
};

/* Static handle objects backed by the active test host. */
static struct sdf_device g_dev;
static struct sdf_bar g_bars[6];
static struct sdf_irq g_irq;
static struct sdf_nic g_nic;

static void release_all_resources(sdf_test_host_t* host) {
    host->nic_registered = false;
    memset(&host->nic_ops, 0, sizeof(host->nic_ops));
    host->nic_drv_ctx = NULL;

    for (size_t i = 0; i < SDF_TEST_MAX_DMA_BUFS; ++i) {
        if (host->dma_slots[i].used) {
            free(host->dma_slots[i].cpu_addr);
            memset(&host->dma_slots[i], 0, sizeof(host->dma_slots[i]));
        }
    }

    host->irq_active = false;
    host->irq_handler = NULL;
    host->irq_drv_ctx = NULL;

    for (size_t i = 0; i < 8; ++i) {
        if (host->fw_bufs[i] != NULL) {
            free(host->fw_bufs[i]);
            host->fw_bufs[i] = NULL;
        }
    }
    host->active_firmwares = 0;

    for (size_t i = 0; i < 6; ++i) {
        host->bar_mapped[i] = false;
    }
    host->bus_master = false;
}

void sdf_test_host_init(sdf_test_host_t* host, const sdf_driver_t* driver, const sdf_pci_info_t* pci_info) {
    memset(host, 0, sizeof(*host));
    host->driver = driver;
    if (pci_info != NULL) {
        host->pci_info = *pci_info;
    }
    host->next_iova = 0x80000000ull;
    host->step_ns_on_relax = 1000000ull; /* 1 ms per relax for fast deterministic timeouts */

    g_dev.host = host;
    for (uint8_t i = 0; i < 6; ++i) {
        g_bars[i].host = host;
        g_bars[i].index = i;
    }
    g_irq.host = host;
    g_nic.host = host;
}

void sdf_test_host_destroy(sdf_test_host_t* host) {
    release_all_resources(host);
    host->started = false;
    host->retained_on_failed_quiesce = false;
}

sdf_status_t sdf_test_start(sdf_test_host_t* host) {
    if (host == NULL || host->driver == NULL) {
        return SDF_ERR_INVALID;
    }
    if (host->driver->sdf_major != SDF_VERSION_MAJOR || host->driver->sdf_minor > SDF_VERSION_MINOR) {
        return SDF_ERR_UNSUPPORTED;
    }
    if (host->driver->instance_size > sizeof(host->drv_ctx)) {
        return SDF_ERR_NO_MEMORY;
    }

    host->bar_map_calls = 0;
    host->irq_request_calls = 0;
    host->dma_alloc_calls = 0;
    host->nic_register_calls = 0;
    host->retained_on_failed_quiesce = false;
    memset(host->drv_ctx, 0, sizeof(host->drv_ctx));

    g_dev.host = host;
    const sdf_status_t st = host->driver->start != NULL
        ? host->driver->start(&g_dev, host->drv_ctx)
        : SDF_OK;
    if (st != SDF_OK) {
        release_all_resources(host);
        host->started = false;
        return st;
    }
    host->started = true;
    return SDF_OK;
}

sdf_status_t sdf_test_stop(sdf_test_host_t* host) {
    if (!host->started) {
        return SDF_OK;
    }
    g_dev.host = host;
    const sdf_status_t q = host->driver->quiesce != NULL
        ? host->driver->quiesce(&g_dev, host->drv_ctx)
        : SDF_OK;
    if (q != SDF_OK) {
        host->retained_on_failed_quiesce = true;
        return q;
    }
    if (host->driver->stop != NULL) {
        host->driver->stop(&g_dev, host->drv_ctx);
    }
    release_all_resources(host);
    host->started = false;
    host->retained_on_failed_quiesce = false;
    return SDF_OK;
}

sdf_status_t sdf_test_recover(sdf_test_host_t* host) {
    if (!host->started || host->driver->recover == NULL) {
        return SDF_ERR_UNSUPPORTED;
    }
    g_dev.host = host;
    sdf_status_t st = host->driver->recover(&g_dev, host->drv_ctx);
    if (st != SDF_OK) {
        return st;
    }
    st = host->driver->quiesce != NULL ? host->driver->quiesce(&g_dev, host->drv_ctx) : SDF_OK;
    if (st != SDF_OK) {
        host->retained_on_failed_quiesce = true;
        return st;
    }
    if (host->driver->stop != NULL) {
        host->driver->stop(&g_dev, host->drv_ctx);
    }
    release_all_resources(host);
    host->started = false;
    host->retained_on_failed_quiesce = false;
    return sdf_test_start(host);
}

void sdf_test_trigger_irq(sdf_test_host_t* host) {
    if (host->irq_active && host->irq_handler != NULL) {
        g_dev.host = host;
        g_irq.host = host;
        host->irq_handler(&g_dev, &g_irq, host->irq_drv_ctx);
    }
}

void sdf_test_trigger_dma_fault(sdf_test_host_t* host, uint64_t dev_addr, bool is_write) {
    if (host->started && host->driver->on_dma_fault != NULL) {
        g_dev.host = host;
        host->driver->on_dma_fault(&g_dev, host->drv_ctx, dev_addr, is_write);
    }
    host->bus_master = false;
}

size_t sdf_test_active_bars(const sdf_test_host_t* host) {
    size_t n = 0;
    for (size_t i = 0; i < 6; ++i) {
        if (host->bar_mapped[i]) ++n;
    }
    return n;
}

size_t sdf_test_active_dma_bufs(const sdf_test_host_t* host) {
    size_t n = 0;
    for (size_t i = 0; i < SDF_TEST_MAX_DMA_BUFS; ++i) {
        if (host->dma_slots[i].used) ++n;
    }
    return n;
}

/* --- SDF C API implementation (test host) ---------------------------------- */

sdf_status_t sdf_pci_get_info(sdf_device_t* dev, sdf_pci_info_t* out) {
    if (dev == NULL || out == NULL) return SDF_ERR_INVALID;
    *out = dev->host->pci_info;
    return SDF_OK;
}

sdf_status_t sdf_pci_read8(sdf_device_t* dev, uint16_t offset, uint8_t* out) {
    (void)dev; (void)offset;
    if (out == NULL) return SDF_ERR_INVALID;
    *out = 0;
    return SDF_OK;
}

sdf_status_t sdf_pci_read16(sdf_device_t* dev, uint16_t offset, uint16_t* out) {
    (void)dev; (void)offset;
    if (out == NULL) return SDF_ERR_INVALID;
    *out = 0;
    return SDF_OK;
}

sdf_status_t sdf_pci_read32(sdf_device_t* dev, uint16_t offset, uint32_t* out) {
    (void)dev; (void)offset;
    if (out == NULL) return SDF_ERR_INVALID;
    *out = 0;
    return SDF_OK;
}

sdf_status_t sdf_pci_write8(sdf_device_t* dev, uint16_t offset, uint8_t value) {
    (void)dev; (void)offset; (void)value;
    return SDF_OK;
}

sdf_status_t sdf_pci_write16(sdf_device_t* dev, uint16_t offset, uint16_t value) {
    (void)dev; (void)offset; (void)value;
    return SDF_OK;
}

sdf_status_t sdf_pci_write32(sdf_device_t* dev, uint16_t offset, uint32_t value) {
    (void)dev; (void)offset; (void)value;
    return SDF_OK;
}

sdf_status_t sdf_pci_set_bus_master(sdf_device_t* dev, bool enable) {
    if (dev == NULL) return SDF_ERR_INVALID;
    dev->host->bus_master = enable;
    return SDF_OK;
}

sdf_status_t sdf_pci_get_bus_master(sdf_device_t* dev, bool* enabled) {
    if (dev == NULL || enabled == NULL) return SDF_ERR_INVALID;
    *enabled = dev->host->bus_master;
    return SDF_OK;
}

sdf_status_t sdf_bar_map(sdf_device_t* dev, uint8_t bar_index, sdf_bar_t** out) {
    if (dev == NULL || out == NULL || bar_index >= 6) return SDF_ERR_INVALID;
    sdf_test_host_t* host = dev->host;
    ++host->bar_map_calls;
    if (host->fail_bar_map_at != 0 && host->bar_map_calls == host->fail_bar_map_at) {
        return SDF_ERR_IO;
    }
    if (!host->bar_cfg[bar_index].present) {
        return SDF_ERR_NOT_FOUND;
    }
    host->bar_mapped[bar_index] = true;
    g_bars[bar_index].host = host;
    g_bars[bar_index].index = bar_index;
    *out = &g_bars[bar_index];
    return SDF_OK;
}

bool sdf_bar_is_io(const sdf_bar_t* bar) {
    return bar != NULL && bar->host->bar_mapped[bar->index] && bar->host->bar_cfg[bar->index].io_space;
}

uint64_t sdf_bar_length(const sdf_bar_t* bar) {
    return (bar != NULL && bar->host->bar_mapped[bar->index]) ? bar->host->bar_cfg[bar->index].length : 0;
}

uint8_t sdf_bar_read8(sdf_bar_t* bar, uint64_t offset) {
    if (bar == NULL || !bar->host->bar_mapped[bar->index] || bar->host->on_reg_read == NULL) return 0xffu;
    const uint64_t len = bar->host->bar_cfg[bar->index].length;
    if (offset >= len) return 0xffu;
    return (uint8_t)bar->host->on_reg_read(bar->host, bar->index, offset, 1u);
}

uint16_t sdf_bar_read16(sdf_bar_t* bar, uint64_t offset) {
    if (bar == NULL || !bar->host->bar_mapped[bar->index] || bar->host->on_reg_read == NULL) return 0xffffu;
    const uint64_t len = bar->host->bar_cfg[bar->index].length;
    if (offset > len || len - offset < 2u) return 0xffffu;
    return (uint16_t)bar->host->on_reg_read(bar->host, bar->index, offset, 2u);
}

uint32_t sdf_bar_read32(sdf_bar_t* bar, uint64_t offset) {
    if (bar == NULL || !bar->host->bar_mapped[bar->index] || bar->host->on_reg_read == NULL) return 0xffffffffu;
    const uint64_t len = bar->host->bar_cfg[bar->index].length;
    if (offset > len || len - offset < 4u) return 0xffffffffu;
    return bar->host->on_reg_read(bar->host, bar->index, offset, 4u);
}

uint64_t sdf_bar_read64(sdf_bar_t* bar, uint64_t offset) {
    if (bar == NULL || !bar->host->bar_mapped[bar->index] || bar->host->on_reg_read == NULL) return ~0ull;
    const uint64_t len = bar->host->bar_cfg[bar->index].length;
    if (offset > len || len - offset < 8u) return ~0ull;
    const uint64_t lo = sdf_bar_read32(bar, offset);
    const uint64_t hi = sdf_bar_read32(bar, offset + 4u);
    return lo | (hi << 32);
}

void sdf_bar_write8(sdf_bar_t* bar, uint64_t offset, uint8_t value) {
    if (bar != NULL && bar->host->bar_mapped[bar->index] && bar->host->on_reg_write != NULL) {
        const uint64_t len = bar->host->bar_cfg[bar->index].length;
        if (offset < len) {
            bar->host->on_reg_write(bar->host, bar->index, offset, 1u, value);
        }
    }
}

void sdf_bar_write16(sdf_bar_t* bar, uint64_t offset, uint16_t value) {
    if (bar != NULL && bar->host->bar_mapped[bar->index] && bar->host->on_reg_write != NULL) {
        const uint64_t len = bar->host->bar_cfg[bar->index].length;
        if (offset <= len && len - offset >= 2u) {
            bar->host->on_reg_write(bar->host, bar->index, offset, 2u, value);
        }
    }
}

void sdf_bar_write32(sdf_bar_t* bar, uint64_t offset, uint32_t value) {
    if (bar != NULL && bar->host->bar_mapped[bar->index] && bar->host->on_reg_write != NULL) {
        const uint64_t len = bar->host->bar_cfg[bar->index].length;
        if (offset <= len && len - offset >= 4u) {
            bar->host->on_reg_write(bar->host, bar->index, offset, 4u, value);
        }
    }
}

void sdf_bar_write64(sdf_bar_t* bar, uint64_t offset, uint64_t value) {
    if (bar != NULL && bar->host->bar_mapped[bar->index] && bar->host->on_reg_write != NULL) {
        const uint64_t len = bar->host->bar_cfg[bar->index].length;
        if (offset <= len && len - offset >= 8u) {
            sdf_bar_write32(bar, offset, (uint32_t)value);
            sdf_bar_write32(bar, offset + 4u, (uint32_t)(value >> 32));
        }
    }
}

sdf_status_t sdf_irq_request(sdf_device_t* dev, uint32_t flags, sdf_irq_handler_t handler,
    void* drv_ctx, sdf_irq_t** out) {
    (void)flags;
    if (dev == NULL || handler == NULL || out == NULL) return SDF_ERR_INVALID;
    sdf_test_host_t* host = dev->host;
    ++host->irq_request_calls;
    if (host->fail_irq_request_at != 0 && host->irq_request_calls == host->fail_irq_request_at) {
        return SDF_ERR_IO;
    }
    if (host->irq_unsupported) {
        return SDF_ERR_UNSUPPORTED;
    }
    host->irq_active = true;
    host->irq_handler = handler;
    host->irq_drv_ctx = drv_ctx;
    g_irq.host = host;
    *out = &g_irq;
    return SDF_OK;
}

void sdf_irq_ack_rearm(sdf_irq_t* irq) {
    if (irq != NULL) {
        ++irq->host->irq_rearm_count;
    }
}

sdf_status_t sdf_dma_alloc(sdf_device_t* dev, uint64_t bytes, const sdf_dma_constraints_t* constraints,
    uint32_t access, sdf_dma_buf_t* out) {
    (void)constraints;
    if (dev == NULL || out == NULL || bytes == 0) return SDF_ERR_INVALID;
    sdf_test_host_t* host = dev->host;
    ++host->dma_alloc_calls;
    if (host->fail_dma_alloc_at != 0 && host->dma_alloc_calls == host->fail_dma_alloc_at) {
        return SDF_ERR_NO_MEMORY;
    }

    size_t slot = SDF_TEST_MAX_DMA_BUFS;
    for (size_t i = 0; i < SDF_TEST_MAX_DMA_BUFS; ++i) {
        if (!host->dma_slots[i].used) {
            slot = i;
            break;
        }
    }
    if (slot == SDF_TEST_MAX_DMA_BUFS) return SDF_ERR_NO_MEMORY;

    const uint64_t rounded = (bytes + 4095ull) & ~4095ull;
    void* mem = calloc(1, (size_t)rounded);
    if (mem == NULL) return SDF_ERR_NO_MEMORY;

    const uint64_t iova = host->next_iova;
    host->next_iova += rounded;

    host->dma_slots[slot].used = true;
    host->dma_slots[slot].cpu_addr = mem;
    host->dma_slots[slot].dev_addr = iova;
    host->dma_slots[slot].size = bytes;
    host->dma_slots[slot].access = access;

    out->cpu_addr = mem;
    out->dev_addr = iova;
    out->size = bytes;
    out->access = access;
    out->_host_slot = (uint32_t)slot;
    return SDF_OK;
}

void sdf_dma_free(sdf_device_t* dev, sdf_dma_buf_t* buf) {
    if (dev == NULL || buf == NULL || buf->cpu_addr == NULL) return;
    const uint32_t slot = buf->_host_slot;
    if (slot < SDF_TEST_MAX_DMA_BUFS && dev->host->dma_slots[slot].used) {
        free(dev->host->dma_slots[slot].cpu_addr);
        memset(&dev->host->dma_slots[slot], 0, sizeof(dev->host->dma_slots[slot]));
    }
    memset(buf, 0, sizeof(*buf));
}

void sdf_dma_sync(sdf_device_t* dev, const sdf_dma_buf_t* buf, sdf_dma_sync_t dir) {
    if (dev == NULL || buf == NULL || buf->cpu_addr == NULL) return;
    const uint32_t slot = buf->_host_slot;
    if (slot < SDF_TEST_MAX_DMA_BUFS && dev->host->dma_slots[slot].used) {
        if (dir == SDF_DMA_SYNC_TO_DEVICE) {
            ++dev->host->dma_slots[slot].sync_to_dev_count;
        } else {
            ++dev->host->dma_slots[slot].sync_from_dev_count;
        }
    }
}

uint64_t sdf_monotonic_ns(void) {
    return g_dev.host != NULL ? g_dev.host->now_ns : 0;
}

void sdf_udelay(uint32_t microseconds) {
    if (g_dev.host != NULL) {
        g_dev.host->now_ns += (uint64_t)microseconds * 1000ull;
    }
}

void sdf_cpu_relax(void) {
    if (g_dev.host != NULL) {
        g_dev.host->now_ns += g_dev.host->step_ns_on_relax;
    }
}

void* sdf_memcpy(void* dst, const void* src, size_t n) { return memcpy(dst, src, n); }
void* sdf_memset(void* dst, int value, size_t n) { return memset(dst, value, n); }
int sdf_memcmp(const void* a, const void* b, size_t n) { return memcmp(a, b, n); }
size_t sdf_strlen(const char* s) { return strlen(s); }

void sdf_log(sdf_device_t* dev, sdf_log_level_t level, const char* fmt, ...) {
    (void)dev; (void)level; (void)fmt;
}

void sdf_report_fault(sdf_device_t* dev, const char* reason) {
    (void)reason;
    if (dev != NULL) {
        ++dev->host->fault_count;
    }
}

sdf_status_t sdf_nic_register(sdf_device_t* dev, const sdf_nic_ops_t* ops, void* drv_ctx, sdf_nic_t** out) {
    if (dev == NULL || ops == NULL || out == NULL) return SDF_ERR_INVALID;
    sdf_test_host_t* host = dev->host;
    ++host->nic_register_calls;
    if (host->fail_nic_register_at != 0 && host->nic_register_calls == host->fail_nic_register_at) {
        return SDF_ERR_NO_MEMORY;
    }
    host->nic_registered = true;
    host->nic_ops = *ops;
    host->nic_drv_ctx = drv_ctx;
    g_nic.host = host;
    *out = &g_nic;
    return SDF_OK;
}

void sdf_nic_rx_frame(sdf_nic_t* nic, const void* frame, size_t length) {
    if (nic == NULL || frame == NULL) return;
    sdf_test_host_t* host = nic->host;
    if (host->rx_count < SDF_TEST_MAX_RX_FRAMES && length <= SDF_TEST_MAX_FRAME_BYTES) {
        memcpy(host->rx_frames[host->rx_count], frame, length);
        host->rx_lengths[host->rx_count] = length;
        ++host->rx_count;
    }
}

void sdf_nic_report_status(sdf_nic_t* nic, sdf_nic_status_t status) {
    if (nic != NULL) {
        nic->host->last_nic_status = status;
        ++nic->host->nic_status_count;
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

bool sdf_test_add_firmware(sdf_test_host_t* host, const char* name, const uint8_t* data, size_t size) {
    if (host == NULL || name == NULL || data == NULL || size == 0) return false;
    for (size_t i = 0; i < 8; ++i) {
        if (!host->firmwares[i].used) {
            host->firmwares[i].used = true;
            strncpy(host->firmwares[i].name, name, sizeof(host->firmwares[i].name) - 1);
            host->firmwares[i].name[sizeof(host->firmwares[i].name) - 1] = '\0';
            host->firmwares[i].data = data;
            host->firmwares[i].size = size;
            return true;
        }
    }
    return false;
}

size_t sdf_test_active_firmwares(const sdf_test_host_t* host) {
    return host != NULL ? host->active_firmwares : 0;
}

sdf_status_t sdf_firmware_load(sdf_device_t* dev, const char* name, sdf_firmware_t* out) {
    if (dev == NULL || out == NULL || !valid_firmware_name(name)) return SDF_ERR_INVALID;
    memset(out, 0, sizeof(*out));
    sdf_test_host_t* host = dev->host;
    ++host->firmware_load_calls;
    if (host->fail_firmware_load_at != 0 && host->firmware_load_calls == host->fail_firmware_load_at) {
        return SDF_ERR_IO;
    }
    size_t fw_slot = 8;
    for (size_t i = 0; i < 8; ++i) {
        if (host->fw_bufs[i] == NULL) {
            fw_slot = i;
            break;
        }
    }
    if (fw_slot == 8) return SDF_ERR_NO_MEMORY;
    for (size_t i = 0; i < 8; ++i) {
        if (host->firmwares[i].used && strcmp(host->firmwares[i].name, name) == 0) {
            uint8_t* copy = (uint8_t*)malloc(host->firmwares[i].size);
            if (copy == NULL) return SDF_ERR_NO_MEMORY;
            memcpy(copy, host->firmwares[i].data, host->firmwares[i].size);
            host->fw_bufs[fw_slot] = copy;
            out->data = copy;
            out->size = host->firmwares[i].size;
            out->_host_ptr = copy;
            ++host->active_firmwares;
            return SDF_OK;
        }
    }
    return SDF_ERR_NOT_FOUND;
}

void sdf_firmware_free(sdf_device_t* dev, sdf_firmware_t* fw) {
    if (fw == NULL) return;
    if (fw->_host_ptr != NULL) {
        if (dev != NULL && dev->host != NULL) {
            for (size_t i = 0; i < 8; ++i) {
                if (dev->host->fw_bufs[i] == fw->_host_ptr) {
                    dev->host->fw_bufs[i] = NULL;
                    break;
                }
            }
            if (dev->host->active_firmwares > 0) {
                --dev->host->active_firmwares;
            }
        }
        free(fw->_host_ptr);
    }
    memset(fw, 0, sizeof(*fw));
}

sdf_status_t sdf_usb_get_info(sdf_device_t* dev, sdf_usb_info_t* out) {
    if (dev == NULL || out == NULL) return SDF_ERR_INVALID;
    if (!dev->host->usb_present) return SDF_ERR_UNSUPPORTED;
    *out = dev->host->usb_info;
    return SDF_OK;
}

sdf_status_t sdf_usb_control(sdf_device_t* dev, const sdf_usb_setup_t* setup, void* data, uint32_t* actual) {
    if (dev == NULL || setup == NULL) return SDF_ERR_INVALID;
    if (!dev->host->usb_present || dev->host->on_usb_control == NULL) return SDF_ERR_UNSUPPORTED;
    return dev->host->on_usb_control(dev->host, setup, data, actual);
}

sdf_status_t sdf_usb_bulk(sdf_device_t* dev, uint8_t endpoint, void* data, uint32_t length,
    uint32_t* actual, uint32_t timeout_ms) {
    (void)timeout_ms;
    if (dev == NULL) return SDF_ERR_INVALID;
    if (!dev->host->usb_present || dev->host->on_usb_bulk == NULL) return SDF_ERR_UNSUPPORTED;
    return dev->host->on_usb_bulk(dev->host, endpoint, data, length, actual);
}

sdf_status_t sdf_usb_interrupt(sdf_device_t* dev, uint8_t endpoint, void* data, uint32_t length,
    uint32_t* actual, uint32_t timeout_ms) {
    (void)timeout_ms;
    if (dev == NULL) return SDF_ERR_INVALID;
    if (!dev->host->usb_present || dev->host->on_usb_interrupt == NULL) return SDF_ERR_UNSUPPORTED;
    return dev->host->on_usb_interrupt(dev->host, endpoint, data, length, actual);
}

sdf_status_t sdf_usb_clear_halt(sdf_device_t* dev, uint8_t endpoint) {
    (void)endpoint;
    if (dev == NULL) return SDF_ERR_INVALID;
    if (!dev->host->usb_present) return SDF_ERR_UNSUPPORTED;
    ++dev->host->usb_clear_halt_calls;
    return SDF_OK;
}
