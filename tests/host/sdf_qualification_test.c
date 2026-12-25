/*
 * sdf_qualification_test.c -- F5 promotion and qualification gate tests.
 * Verifies:
 *   1. SDF_TKD_FORBIDDEN_CAPS rejects blocking, userland-only, USB and firmware drivers.
 *   2. RTL8139 SDF driver satisfies all software F5 promotion gates:
 *      - declares no TKD-forbidden capability,
 *      - passes 20 repeated start/stop/recover cycles with zero leaked BARs,
 *        IRQs, DMA buffers or firmware allocations.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sdf/sdf.h"
#include "sdf/sdf_nic.h"
#include "sdf_test_host.h"

extern const sdf_driver_t sdf_driver_rtl8139;

static int g_failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "sdf_qualification_test:%d: FAILED: %s\n", __LINE__, #expr); \
        ++g_failures; \
    } \
} while (0)

typedef struct fake_rtl_regs {
    uint8_t cmd;
    uint16_t imr;
    uint16_t isr;
    uint32_t rbstart;
    uint32_t rcr;
    uint32_t tcr;
    uint32_t tsad[4];
    uint32_t tsd[4];
    uint8_t mac[6];
} fake_rtl_regs_t;

static uint32_t rtl_read(sdf_test_host_t* host, uint8_t bar, uint64_t off, uint8_t width) {
    (void)bar;
    (void)width;
    fake_rtl_regs_t* r = (fake_rtl_regs_t*)host->user_ctx;
    if (off < 6u) return r->mac[off];
    if (off == 0x37u) return r->cmd;
    if (off == 0x3cu) return r->imr;
    if (off == 0x3eu) return r->isr;
    if (off == 0x30u) return r->rbstart;
    if (off == 0x44u) return r->rcr;
    if (off == 0x40u) return r->tcr;
    return 0u;
}

static void rtl_write(sdf_test_host_t* host, uint8_t bar, uint64_t off, uint8_t width, uint32_t val) {
    (void)bar;
    (void)width;
    fake_rtl_regs_t* r = (fake_rtl_regs_t*)host->user_ctx;
    if (off == 0x37u) {
        /* Software reset bit (0x10) clears immediately in simulation. */
        r->cmd = (uint8_t)(val & ~0x10u);
    } else if (off == 0x3cu) {
        r->imr = (uint16_t)val;
    } else if (off == 0x3eu) {
        r->isr &= (uint16_t)~val;
    } else if (off == 0x30u) {
        r->rbstart = val;
    } else if (off == 0x44u) {
        r->rcr = val;
    } else if (off == 0x40u) {
        r->tcr = val;
    }
}

static bool tkd_eligible(const sdf_driver_t* drv) {
    if (drv == NULL || drv->name == NULL) return false;
    if (drv->sdf_major != SDF_VERSION_MAJOR || drv->sdf_minor > SDF_VERSION_MINOR) return false;
    return (drv->capabilities & SDF_TKD_FORBIDDEN_CAPS) == 0u;
}

int main(void) {
    /* 1. Capability gate checks. */
    CHECK(tkd_eligible(&sdf_driver_rtl8139));

    sdf_driver_t blocked = sdf_driver_rtl8139;
    blocked.capabilities |= SDF_CAP_BLOCKING;
    CHECK(!tkd_eligible(&blocked));

    sdf_driver_t user_only = sdf_driver_rtl8139;
    user_only.capabilities |= SDF_CAP_USERLAND_ONLY;
    CHECK(!tkd_eligible(&user_only));

    sdf_driver_t usb_drv = sdf_driver_rtl8139;
    usb_drv.capabilities |= SDF_CAP_USB;
    CHECK(!tkd_eligible(&usb_drv));

    sdf_driver_t fw_drv = sdf_driver_rtl8139;
    fw_drv.capabilities |= SDF_CAP_FIRMWARE;
    CHECK(!tkd_eligible(&fw_drv));

    /* 2. 20-cycle start/stop/recover zero-leak qualification for RTL8139. */
    sdf_pci_info_t pci;
    memset(&pci, 0, sizeof(pci));
    pci.vendor_id = 0x10ecu;
    pci.device_id = 0x8139u;

    fake_rtl_regs_t regs;
    memset(&regs, 0, sizeof(regs));
    regs.mac[0] = 0x52; regs.mac[1] = 0x54; regs.mac[2] = 0x00;
    regs.mac[3] = 0x12; regs.mac[4] = 0x34; regs.mac[5] = 0x56;

    sdf_test_host_t host;
    sdf_test_host_init(&host, &sdf_driver_rtl8139, &pci);
    host.bar_cfg[0].present = true;
    host.bar_cfg[0].io_space = true;
    host.bar_cfg[0].length = 256u;
    host.on_reg_read = rtl_read;
    host.on_reg_write = rtl_write;
    host.user_ctx = &regs;

    for (unsigned round = 0; round < 20u; ++round) {
        CHECK(sdf_test_start(&host) == SDF_OK);
        CHECK(host.nic_registered);
        CHECK(sdf_test_active_bars(&host) == 1u);
        CHECK(sdf_test_active_dma_bufs(&host) > 0u);
        if ((round % 4u) == 0u) {
            CHECK(sdf_test_recover(&host) == SDF_OK);
        }
        CHECK(sdf_test_stop(&host) == SDF_OK);
        CHECK(sdf_test_active_bars(&host) == 0u);
        CHECK(sdf_test_active_dma_bufs(&host) == 0u);
        CHECK(sdf_test_active_firmwares(&host) == 0u);
        CHECK(!host.irq_active);
        CHECK(!host.bus_master);
    }

    sdf_test_host_destroy(&host);

    if (g_failures != 0) {
        fprintf(stderr, "sdf_qualification_test: %d failure(s)\n", g_failures);
        return 1;
    }
    puts("sdf_qualification_test: ok");
    return 0;
}
