#ifndef SAVANXP_SDF_TEST_HOST_H
#define SAVANXP_SDF_TEST_HOST_H

/* SDF Test Host (F1 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
 * Compiles any SDF driver source unchanged on the build machine with scripted
 * registers, simulated DMA, synthetic interrupts and per-step fault injection. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdf/sdf.h"
#include "sdf/sdf_nic.h"
#include "sdf/sdf_usb.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SDF_TEST_MAX_DMA_BUFS 16u
#define SDF_TEST_MAX_RX_FRAMES 16u
#define SDF_TEST_MAX_FRAME_BYTES 1600u

typedef struct sdf_test_host sdf_test_host_t;

typedef uint32_t (*sdf_test_reg_read_fn)(sdf_test_host_t* host, uint8_t bar, uint64_t offset, uint8_t width);
typedef void (*sdf_test_reg_write_fn)(sdf_test_host_t* host, uint8_t bar, uint64_t offset, uint8_t width, uint32_t value);

typedef struct sdf_test_bar_cfg {
    bool present;
    bool io_space;
    uint64_t length;
} sdf_test_bar_cfg_t;

typedef struct sdf_test_dma_slot {
    bool used;
    void* cpu_addr;
    uint64_t dev_addr;
    uint64_t size;
    uint32_t access;
    uint32_t sync_to_dev_count;
    uint32_t sync_from_dev_count;
} sdf_test_dma_slot_t;

struct sdf_test_host {
    const sdf_driver_t* driver;
    sdf_pci_info_t pci_info;
    sdf_test_bar_cfg_t bar_cfg[6];
    bool bus_master;

    sdf_test_reg_read_fn on_reg_read;
    sdf_test_reg_write_fn on_reg_write;
    void* user_ctx;

    /* Virtual monotonic clock. */
    uint64_t now_ns;
    uint64_t step_ns_on_relax;

    /* Per-step fault injection (1-based call count; 0 = disabled). */
    unsigned fail_bar_map_at;
    unsigned fail_irq_request_at;
    unsigned fail_dma_alloc_at;
    unsigned fail_nic_register_at;
    bool irq_unsupported;

    /* Call counters for fault injection. */
    unsigned bar_map_calls;
    unsigned irq_request_calls;
    unsigned dma_alloc_calls;
    unsigned nic_register_calls;

    /* Live resource tracking (must return to 0 after failed start or stop). */
    bool bar_mapped[6];
    bool irq_active;
    sdf_irq_handler_t irq_handler;
    void* irq_drv_ctx;
    unsigned irq_rearm_count;

    sdf_test_dma_slot_t dma_slots[SDF_TEST_MAX_DMA_BUFS];
    uint64_t next_iova;

    bool nic_registered;
    sdf_nic_ops_t nic_ops;
    void* nic_drv_ctx;

    /* Captured NIC events. */
    uint8_t rx_frames[SDF_TEST_MAX_RX_FRAMES][SDF_TEST_MAX_FRAME_BYTES];
    size_t rx_lengths[SDF_TEST_MAX_RX_FRAMES];
    size_t rx_count;
    sdf_nic_status_t last_nic_status;
    unsigned nic_status_count;

    /* Fault reports. */
    unsigned fault_count;

    /* F4: Firmware fixtures and USB simulation. */
    struct {
        char name[68];
        const uint8_t* data;
        size_t size;
        bool used;
    } firmwares[8];
    unsigned firmware_load_calls;
    unsigned fail_firmware_load_at;
    size_t active_firmwares;
    void* fw_bufs[8];

    bool usb_present;
    sdf_usb_info_t usb_info;
    sdf_status_t (*on_usb_control)(sdf_test_host_t* host, const sdf_usb_setup_t* setup, void* data, uint32_t* actual);
    sdf_status_t (*on_usb_bulk)(sdf_test_host_t* host, uint8_t ep, void* data, uint32_t len, uint32_t* actual);
    sdf_status_t (*on_usb_interrupt)(sdf_test_host_t* host, uint8_t ep, void* data, uint32_t len, uint32_t* actual);
    unsigned usb_clear_halt_calls;

    /* Instance state. */
    bool started;
    bool retained_on_failed_quiesce;
#if defined(__cplusplus)
    alignas(16)
#else
    _Alignas(16)
#endif
    uint8_t drv_ctx[1024];
};

void sdf_test_host_init(sdf_test_host_t* host, const sdf_driver_t* driver, const sdf_pci_info_t* pci_info);
void sdf_test_host_destroy(sdf_test_host_t* host);

/* Runs driver->start() with automatic rollback on failure. */
sdf_status_t sdf_test_start(sdf_test_host_t* host);

/* Runs driver->quiesce() and, if quiet, driver->stop() + resource release.
 * If quiesce fails, retains all DMA buffers (matches D4/F1 safety contract). */
sdf_status_t sdf_test_stop(sdf_test_host_t* host);

/* Runs driver->recover() -> quiesce() -> stop() -> release -> start(). */
sdf_status_t sdf_test_recover(sdf_test_host_t* host);

void sdf_test_trigger_irq(sdf_test_host_t* host);
void sdf_test_trigger_dma_fault(sdf_test_host_t* host, uint64_t dev_addr, bool is_write);

size_t sdf_test_active_bars(const sdf_test_host_t* host);
size_t sdf_test_active_dma_bufs(const sdf_test_host_t* host);
bool sdf_test_add_firmware(sdf_test_host_t* host, const char* name, const uint8_t* data, size_t size);
size_t sdf_test_active_firmwares(const sdf_test_host_t* host);

#ifdef __cplusplus
}
#endif

#endif /* SAVANXP_SDF_TEST_HOST_H */
