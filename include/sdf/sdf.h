#ifndef SAVANXP_SDF_H
#define SAVANXP_SDF_H

/* Savan Driver Framework (SDF) common C API (F1 of
 * docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
 *
 * A driver written against this header (and its class headers such as
 * sdf_nic.h) compiles unchanged for three hosts:
 *   - Kernel host (TKD, linked into the kernel)
 *   - User host (IUD, a SUN process supervised by driverd, phase F2)
 *   - Test host (CTest on the build machine, with fault injection)
 *
 * Driver source must stay in the freestanding C subset: no floating point,
 * no libc headers beyond <stddef.h>/<stdint.h>/<stdbool.h>, no kernel headers,
 * no direct system calls (unless SDF_CAP_USERLAND_ONLY), no inline assembly. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SDF_VERSION_MAJOR 1u
#define SDF_VERSION_MINOR 0u

/* Status codes returned by SDF callbacks and host calls. */
typedef enum sdf_status {
    SDF_OK = 0,
    SDF_ERR_AGAIN = -1,
    SDF_ERR_INVALID = -2,
    SDF_ERR_NO_MEMORY = -3,
    SDF_ERR_BUSY = -4,
    SDF_ERR_IO = -5,
    SDF_ERR_TIMEOUT = -6,
    SDF_ERR_UNSUPPORTED = -7,
    SDF_ERR_NOT_FOUND = -8,
    SDF_ERR_FAILED = -9,
} sdf_status_t;

/* Device class advertised in the driver descriptor. */
typedef enum sdf_device_class {
    SDF_CLASS_OTHER = 0,
    SDF_CLASS_NET = 1,
    SDF_CLASS_BLOCK = 2,
    SDF_CLASS_AUDIO = 3,
    SDF_CLASS_INPUT = 4,
    SDF_CLASS_DISPLAY = 5,
} sdf_device_class_t;

/* Declared driver capabilities (bitmask).
 * A driver declaring SDF_CAP_BLOCKING or SDF_CAP_USERLAND_ONLY cannot be
 * hosted as a TKD in the kernel host. */
#define SDF_CAP_PORT_IO       (1u << 0)
#define SDF_CAP_MMIO          (1u << 1)
#define SDF_CAP_DMA           (1u << 2)
#define SDF_CAP_INTX          (1u << 3)
#define SDF_CAP_MSI           (1u << 4)
#define SDF_CAP_MSIX          (1u << 5)
#define SDF_CAP_POLLING       (1u << 6)
#define SDF_CAP_BLOCKING      (1u << 7)
#define SDF_CAP_USERLAND_ONLY (1u << 8)
#define SDF_CAP_USB           (1u << 9)
#define SDF_CAP_FIRMWARE      (1u << 10)

/* Capabilities forbidden in a TKD (kernel host): a TKD cannot block on the
 * syscall stack, cannot be userland-only, does not use the IUD USB client
 * proxy, and cannot require root-filesystem firmware during pre-root boot. */
#define SDF_TKD_FORBIDDEN_CAPS \
    (SDF_CAP_BLOCKING | SDF_CAP_USERLAND_ONLY | SDF_CAP_USB | SDF_CAP_FIRMWARE)

#if defined(__cplusplus)
#define SDF_ASSERT_TKD_ELIGIBLE(caps) \
    static_assert(((caps) & SDF_TKD_FORBIDDEN_CAPS) == 0u, \
        "SDF driver declares capabilities forbidden in a TKD kernel host")
#else
#define SDF_ASSERT_TKD_ELIGIBLE(caps) \
    _Static_assert(((caps) & SDF_TKD_FORBIDDEN_CAPS) == 0u, \
        "SDF driver declares capabilities forbidden in a TKD kernel host")
#endif

/* PCI match wildcard values. */
#define SDF_PCI_ANY_ID    0xffffu
#define SDF_PCI_ANY_CLASS 0xffu

/* Data-only PCI match entry, readable without executing driver code. */
typedef struct sdf_pci_match {
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t subvendor_id;
    uint16_t subdevice_id;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t rev_min;
    uint8_t rev_max;
} sdf_pci_match_t;

/* Read-only PCI identity passed to probe(). */
typedef struct sdf_pci_info {
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint8_t revision;
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t subvendor_id;
    uint16_t subdevice_id;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t irq_line;
} sdf_pci_info_t;

/* Opaque host handles. Drivers never see physical addresses or raw pointers
 * to kernel internals. */
typedef struct sdf_device sdf_device_t;
typedef struct sdf_bar sdf_bar_t;
typedef struct sdf_irq sdf_irq_t;

/* Interrupt delivery preference flags. */
#define SDF_IRQ_INTX (1u << 0)
#define SDF_IRQ_MSI  (1u << 1)
#define SDF_IRQ_MSIX (1u << 2)

typedef void (*sdf_irq_handler_t)(sdf_device_t* dev, sdf_irq_t* irq, void* drv_ctx);

/* DMA access direction flags (match dma::kDeviceReads / kDeviceWrites). */
#define SDF_DMA_READ          (1u << 0)
#define SDF_DMA_WRITE         (1u << 1)
#define SDF_DMA_BIDIRECTIONAL (SDF_DMA_READ | SDF_DMA_WRITE)

typedef enum sdf_dma_sync {
    SDF_DMA_SYNC_TO_DEVICE = 0,
    SDF_DMA_SYNC_FROM_DEVICE = 1,
} sdf_dma_sync_t;

typedef struct sdf_dma_constraints {
    uint64_t address_mask;
    uint64_t alignment;
    uint64_t boundary;
} sdf_dma_constraints_t;

/* Coherent DMA buffer allocated by the host. `dev_addr` is an IOMMU IOVA when
 * confined or a physical address otherwise; the driver never learns which. */
typedef struct sdf_dma_buf {
    void* cpu_addr;
    uint64_t dev_addr;
    uint64_t size;
    uint32_t access;
    uint32_t _host_slot;
} sdf_dma_buf_t;

typedef enum sdf_log_level {
    SDF_LOG_DEBUG = 0,
    SDF_LOG_INFO = 1,
    SDF_LOG_WARN = 2,
    SDF_LOG_ERROR = 3,
} sdf_log_level_t;

/* Driver descriptor exported by every SDF driver. */
typedef struct sdf_driver {
    const char* name;
    const char* version;
    uint16_t sdf_major;
    uint16_t sdf_minor;
    sdf_device_class_t device_class;
    int priority;
    uint32_t capabilities;
    const sdf_pci_match_t* pci_matches;
    size_t pci_match_count;
    size_t instance_size;

    /* Match check with no side effects on the device. Returns >= 0 match score
     * (higher wins), or < 0 to decline. Optional: NULL accepts any match-table hit. */
    int (*probe)(sdf_device_t* dev, const sdf_pci_info_t* info);

    /* Acquire resources and bring the device to a ready state. On error the
     * host rolls back every resource acquired during start(). */
    sdf_status_t (*start)(sdf_device_t* dev, void* drv_ctx);

    /* Stop new work, mask device interrupts, stop DMA engines, disable bus
     * mastering and read all of it back. Return SDF_OK only when quiet. */
    sdf_status_t (*quiesce)(sdf_device_t* dev, void* drv_ctx);

    /* Orderly teardown after quiesce() succeeded. The host releases tracked
     * resources automatically; stop() resets any driver-private state. */
    void (*stop)(sdf_device_t* dev, void* drv_ctx);

    /* Surprise removal (D5). Optional. */
    void (*remove)(sdf_device_t* dev, void* drv_ctx);

    /* Strongest device reset + quiesce for a FAILED device. Optional. */
    sdf_status_t (*recover)(sdf_device_t* dev, void* drv_ctx);

    /* Called when the host's IOMMU reports a DMA fault from this device. Optional. */
    void (*on_dma_fault)(sdf_device_t* dev, void* drv_ctx, uint64_t dev_addr, bool is_write);

    /* Reserved for D6 power transitions. Must be NULL until D6. */
    sdf_status_t (*suspend)(sdf_device_t* dev, void* drv_ctx);
    sdf_status_t (*resume)(sdf_device_t* dev, void* drv_ctx);
} sdf_driver_t;

/* --- Bus resources --------------------------------------------------------- */

sdf_status_t sdf_pci_get_info(sdf_device_t* dev, sdf_pci_info_t* out);
sdf_status_t sdf_pci_read8(sdf_device_t* dev, uint16_t offset, uint8_t* out);
sdf_status_t sdf_pci_read16(sdf_device_t* dev, uint16_t offset, uint16_t* out);
sdf_status_t sdf_pci_read32(sdf_device_t* dev, uint16_t offset, uint32_t* out);
sdf_status_t sdf_pci_write8(sdf_device_t* dev, uint16_t offset, uint8_t value);
sdf_status_t sdf_pci_write16(sdf_device_t* dev, uint16_t offset, uint16_t value);
sdf_status_t sdf_pci_write32(sdf_device_t* dev, uint16_t offset, uint32_t value);
sdf_status_t sdf_pci_set_bus_master(sdf_device_t* dev, bool enable);
sdf_status_t sdf_pci_get_bus_master(sdf_device_t* dev, bool* enabled);

/* BAR mapping (works uniformly for both MMIO and Port I/O BARs). */
sdf_status_t sdf_bar_map(sdf_device_t* dev, uint8_t bar_index, sdf_bar_t** out);
bool sdf_bar_is_io(const sdf_bar_t* bar);
uint64_t sdf_bar_length(const sdf_bar_t* bar);

uint8_t sdf_bar_read8(sdf_bar_t* bar, uint64_t offset);
uint16_t sdf_bar_read16(sdf_bar_t* bar, uint64_t offset);
uint32_t sdf_bar_read32(sdf_bar_t* bar, uint64_t offset);
uint64_t sdf_bar_read64(sdf_bar_t* bar, uint64_t offset);
void sdf_bar_write8(sdf_bar_t* bar, uint64_t offset, uint8_t value);
void sdf_bar_write16(sdf_bar_t* bar, uint64_t offset, uint16_t value);
void sdf_bar_write32(sdf_bar_t* bar, uint64_t offset, uint32_t value);
void sdf_bar_write64(sdf_bar_t* bar, uint64_t offset, uint64_t value);

/* --- Interrupts ------------------------------------------------------------ */

sdf_status_t sdf_irq_request(sdf_device_t* dev, uint32_t flags, sdf_irq_handler_t handler,
    void* drv_ctx, sdf_irq_t** out);
void sdf_irq_ack_rearm(sdf_irq_t* irq);

/* --- DMA ------------------------------------------------------------------- */

sdf_status_t sdf_dma_alloc(sdf_device_t* dev, uint64_t bytes, const sdf_dma_constraints_t* constraints,
    uint32_t access, sdf_dma_buf_t* out);
void sdf_dma_free(sdf_device_t* dev, sdf_dma_buf_t* buf);
void sdf_dma_sync(sdf_device_t* dev, const sdf_dma_buf_t* buf, sdf_dma_sync_t dir);

/* --- Time, freestanding primitives and diagnostics ------------------------- */

uint64_t sdf_monotonic_ns(void);
void sdf_udelay(uint32_t microseconds);
void sdf_cpu_relax(void);

void* sdf_memcpy(void* dst, const void* src, size_t n);
void* sdf_memset(void* dst, int value, size_t n);
int sdf_memcmp(const void* a, const void* b, size_t n);
size_t sdf_strlen(const char* s);

void sdf_log(sdf_device_t* dev, sdf_log_level_t level, const char* fmt, ...);
void sdf_report_fault(sdf_device_t* dev, const char* reason);

/* --- Firmware files (F4) --------------------------------------------------- */

/* Firmware image loaded by bare filename from /system/firmware/<name> only.
 * Any name containing '/', '\\', ".." or invalid characters is rejected with
 * SDF_ERR_INVALID. A TKD cannot load firmware before the root filesystem is
 * mounted (returns SDF_ERR_AGAIN). */
typedef struct sdf_firmware {
    const uint8_t* data;
    size_t size;
    void* _host_ptr;
} sdf_firmware_t;

sdf_status_t sdf_firmware_load(sdf_device_t* dev, const char* name, sdf_firmware_t* out);
void sdf_firmware_free(sdf_device_t* dev, sdf_firmware_t* fw);

#ifdef __cplusplus
}
#endif

#endif /* SAVANXP_SDF_H */
