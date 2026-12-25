/*
 * sdf_f4_test.c -- Host test for SDF F4 (firmware files and USB client API).
 * Exercises an SDF driver using sdf_firmware_load/free and sdf_usb_* over
 * the SDF test host, including path-traversal rejection, fault injection,
 * and resource leak verification.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sdf/sdf.h"
#include "sdf/sdf_usb.h"
#include "sdf_test_host.h"

static int g_failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "sdf_f4_test:%d: FAILED: %s\n", __LINE__, #expr); \
        ++g_failures; \
    } \
} while (0)

typedef struct fake_usb_drv_ctx {
    sdf_firmware_t fw;
    bool fw_loaded;
    sdf_usb_info_t info;
    uint32_t last_ctrl_actual;
    uint32_t last_bulk_actual;
    uint32_t last_int_actual;
    uint8_t rx_buf[64];
} fake_usb_drv_ctx_t;

static sdf_status_t fake_usb_start(sdf_device_t* dev, void* drv_ctx) {
    fake_usb_drv_ctx_t* ctx = (fake_usb_drv_ctx_t*)drv_ctx;
    sdf_status_t st = sdf_firmware_load(dev, "test_chip.bin", &ctx->fw);
    if (st != SDF_OK) {
        return st;
    }
    ctx->fw_loaded = true;

    st = sdf_usb_get_info(dev, &ctx->info);
    if (st != SDF_OK) {
        sdf_firmware_free(dev, &ctx->fw);
        ctx->fw_loaded = false;
        return st;
    }

    sdf_usb_setup_t setup = {0x80u, 0x06u, 0x0100u, 0u, 18u};
    st = sdf_usb_control(dev, &setup, ctx->rx_buf, &ctx->last_ctrl_actual);
    if (st != SDF_OK) {
        sdf_firmware_free(dev, &ctx->fw);
        ctx->fw_loaded = false;
        return st;
    }

    uint8_t bulk_out[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    st = sdf_usb_bulk(dev, 0x02u, bulk_out, sizeof(bulk_out), &ctx->last_bulk_actual, 500u);
    if (st != SDF_OK) {
        sdf_firmware_free(dev, &ctx->fw);
        ctx->fw_loaded = false;
        return st;
    }

    st = sdf_usb_interrupt(dev, 0x81u, ctx->rx_buf, 16u, &ctx->last_int_actual, 500u);
    if (st != SDF_OK) {
        sdf_firmware_free(dev, &ctx->fw);
        ctx->fw_loaded = false;
        return st;
    }

    return sdf_usb_clear_halt(dev, 0x02u);
}

static sdf_status_t fake_usb_quiesce(sdf_device_t* dev, void* drv_ctx) {
    (void)dev;
    (void)drv_ctx;
    return SDF_OK;
}

static void fake_usb_stop(sdf_device_t* dev, void* drv_ctx) {
    fake_usb_drv_ctx_t* ctx = (fake_usb_drv_ctx_t*)drv_ctx;
    if (ctx->fw_loaded) {
        sdf_firmware_free(dev, &ctx->fw);
        ctx->fw_loaded = false;
    }
}

static const sdf_driver_t kFakeUsbDriver = {
    .name = "fake_usb_f4",
    .version = "1.0",
    .sdf_major = SDF_VERSION_MAJOR,
    .sdf_minor = SDF_VERSION_MINOR,
    .device_class = SDF_CLASS_OTHER,
    .priority = 10,
    .capabilities = SDF_CAP_USB | SDF_CAP_FIRMWARE | SDF_CAP_USERLAND_ONLY,
    .pci_matches = NULL,
    .pci_match_count = 0,
    .instance_size = sizeof(fake_usb_drv_ctx_t),
    .probe = NULL,
    .start = fake_usb_start,
    .quiesce = fake_usb_quiesce,
    .stop = fake_usb_stop,
    .remove = NULL,
    .recover = NULL,
    .on_dma_fault = NULL,
    .suspend = NULL,
    .resume = NULL,
};

static sdf_status_t sim_usb_control(sdf_test_host_t* host, const sdf_usb_setup_t* setup,
    void* data, uint32_t* actual) {
    (void)host;
    if (setup->request == 0x06u && setup->length >= 18u && data != NULL) {
        uint8_t* p = (uint8_t*)data;
        memset(p, 0, 18u);
        p[0] = 18u;
        p[1] = 1u;
        p[8] = 0x03u;
        p[9] = 0x04u;
        if (actual != NULL) *actual = 18u;
        return SDF_OK;
    }
    return SDF_ERR_IO;
}

static sdf_status_t sim_usb_bulk(sdf_test_host_t* host, uint8_t ep, void* data, uint32_t len, uint32_t* actual) {
    (void)host;
    (void)data;
    if (ep != 0x02u) return SDF_ERR_NOT_FOUND;
    if (actual != NULL) *actual = len;
    return SDF_OK;
}

static sdf_status_t sim_usb_int(sdf_test_host_t* host, uint8_t ep, void* data, uint32_t len, uint32_t* actual) {
    (void)host;
    if (ep != 0x81u || data == NULL || len < 4u) return SDF_ERR_INVALID;
    uint8_t* p = (uint8_t*)data;
    p[0] = 0xAAu;
    p[1] = 0x55u;
    p[2] = 0x01u;
    p[3] = 0x02u;
    if (actual != NULL) *actual = 4u;
    return SDF_OK;
}

/* Helper driver to test firmware bare-name validation directly. */
static sdf_status_t fw_validation_start(sdf_device_t* dev, void* drv_ctx) {
    (void)drv_ctx;
    sdf_firmware_t fw;
    CHECK(sdf_firmware_load(dev, "", &fw) == SDF_ERR_INVALID);
    CHECK(sdf_firmware_load(dev, ".", &fw) == SDF_ERR_INVALID);
    CHECK(sdf_firmware_load(dev, "..", &fw) == SDF_ERR_INVALID);
    CHECK(sdf_firmware_load(dev, "../secret.bin", &fw) == SDF_ERR_INVALID);
    CHECK(sdf_firmware_load(dev, "/etc/passwd", &fw) == SDF_ERR_INVALID);
    CHECK(sdf_firmware_load(dev, "sub/fw.bin", &fw) == SDF_ERR_INVALID);
    CHECK(sdf_firmware_load(dev, "sub\\fw.bin", &fw) == SDF_ERR_INVALID);
    CHECK(sdf_firmware_load(dev, "bad name.bin", &fw) == SDF_ERR_INVALID);
    CHECK(sdf_firmware_load(dev, "missing.bin", &fw) == SDF_ERR_NOT_FOUND);
    return SDF_OK;
}

static const sdf_driver_t kFwValidationDriver = {
    .name = "fw_val",
    .version = "1.0",
    .sdf_major = SDF_VERSION_MAJOR,
    .sdf_minor = SDF_VERSION_MINOR,
    .device_class = SDF_CLASS_OTHER,
    .priority = 1,
    .capabilities = SDF_CAP_FIRMWARE,
    .instance_size = 16,
    .start = fw_validation_start,
    .quiesce = fake_usb_quiesce,
    .stop = fake_usb_stop,
};

int main(void) {
    static const uint8_t kFwBlob[16] = {
        0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02, 0x03, 0x04,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88
    };

    /* 1. Bare-name validation rejects traversal and invalid characters. */
    sdf_test_host_t val_host;
    sdf_pci_info_t empty_pci;
    memset(&empty_pci, 0, sizeof(empty_pci));
    sdf_test_host_init(&val_host, &kFwValidationDriver, &empty_pci);
    CHECK(sdf_test_start(&val_host) == SDF_OK);
    CHECK(sdf_test_stop(&val_host) == SDF_OK);
    CHECK(sdf_test_active_firmwares(&val_host) == 0);
    sdf_test_host_destroy(&val_host);

    /* 2. Full USB + firmware start/stop lifecycle and fault injection. */
    sdf_test_host_t host;
    sdf_test_host_init(&host, &kFakeUsbDriver, &empty_pci);
    CHECK(sdf_test_add_firmware(&host, "test_chip.bin", kFwBlob, sizeof(kFwBlob)));
    host.usb_present = true;
    host.usb_info.vendor_id = 0x0403u;
    host.usb_info.product_id = 0x6001u;
    host.usb_info.interface_number = 0u;
    host.usb_info.endpoint_count = 2u;
    host.usb_info.endpoints[0].address = 0x81u;
    host.usb_info.endpoints[0].attributes = SDF_USB_XFER_INTERRUPT;
    host.usb_info.endpoints[1].address = 0x02u;
    host.usb_info.endpoints[1].attributes = SDF_USB_XFER_BULK;
    host.on_usb_control = sim_usb_control;
    host.on_usb_bulk = sim_usb_bulk;
    host.on_usb_interrupt = sim_usb_int;

    /* Inject firmware load failure first: start fails cleanly with zero leaks. */
    host.fail_firmware_load_at = 1u;
    CHECK(sdf_test_start(&host) == SDF_ERR_IO);
    CHECK(sdf_test_active_firmwares(&host) == 0);

    /* Normal start: firmware loaded, control/bulk/interrupt/clear_halt succeed. */
    host.fail_firmware_load_at = 0u;
    CHECK(sdf_test_start(&host) == SDF_OK);
    CHECK(sdf_test_active_firmwares(&host) == 1);
    const fake_usb_drv_ctx_t* ctx = (const fake_usb_drv_ctx_t*)host.drv_ctx;
    CHECK(ctx->fw.size == sizeof(kFwBlob));
    CHECK(memcmp(ctx->fw.data, kFwBlob, sizeof(kFwBlob)) == 0);
    CHECK(ctx->info.vendor_id == 0x0403u && ctx->info.product_id == 0x6001u);
    CHECK(ctx->last_ctrl_actual == 18u);
    CHECK(ctx->last_bulk_actual == 8u);
    CHECK(ctx->last_int_actual == 4u);
    CHECK(ctx->rx_buf[0] == 0xAAu && ctx->rx_buf[1] == 0x55u);
    CHECK(host.usb_clear_halt_calls == 1u);

    /* Stop frees firmware cleanly. */
    CHECK(sdf_test_stop(&host) == SDF_OK);
    CHECK(sdf_test_active_firmwares(&host) == 0);
    sdf_test_host_destroy(&host);

    /* 3. Automatic firmware rollback when driver->start() fails after loading firmware. */
    {
        sdf_test_host_t rb_host;
        sdf_test_host_init(&rb_host, &kFakeUsbDriver, &empty_pci);
        CHECK(sdf_test_add_firmware(&rb_host, "test_chip.bin", kFwBlob, sizeof(kFwBlob)));
        /* usb_present == false causes fake_usb_start to fail AFTER sdf_firmware_load(). */
        rb_host.usb_present = false;
        CHECK(sdf_test_start(&rb_host) != SDF_OK);
        CHECK(sdf_test_active_firmwares(&rb_host) == 0);
        sdf_test_host_destroy(&rb_host);
    }

    if (g_failures != 0) {
        fprintf(stderr, "sdf_f4_test: %d failure(s)\n", g_failures);
        return 1;
    }
    puts("sdf_f4_test: ok");
    return 0;
}
