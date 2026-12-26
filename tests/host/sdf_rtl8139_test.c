/* Host test suite for the SDF RTL8139 driver (drivers/rtl8139/rtl8139_sdf.c)
 * compiled unchanged against the SDF test host (F1 of DRIVER_FRAMEWORK_ROADMAP.md).
 *
 * Exercises:
 * - Match table and probe()
 * - Injected failure at every start step (BAR, IRQ, each of the 5 DMA buffers, NIC register)
 *   with zero leaked resources
 * - Polling fallback when INTx is unsupported
 * - Bring-up, reset timeout, MAC read, TX frame submission, RX ring delivery via IRQ,
 *   malformed RX record resynchronization
 * - Failed quiesce retaining DMA buffers + recover() bringing the device back cleanly
 * - DMA fault containment */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdf_test_host.h"

extern const sdf_driver_t sdf_driver_rtl8139;

static int g_checks = 0;

static void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        fprintf(stderr, "sdf-rtl8139-test: FAIL %s\n", what);
        exit(1);
    }
}

typedef struct fake_rtl8139 {
    uint8_t mac[6];
    uint8_t command;
    uint16_t imr;
    uint16_t isr;
    uint16_t capr;
    uint16_t cbr;
    uint32_t rx_buf_addr;
    uint32_t tx_addr[4];
    uint32_t tx_status[4];
    unsigned reset_reads_remaining;
    bool stick_reset;
    bool stick_quiesce;
    unsigned tx_writes;
} fake_rtl8139_t;

static uint32_t rtl_reg_read(sdf_test_host_t* host, uint8_t bar, uint64_t offset, uint8_t width) {
    (void)bar; (void)width;
    fake_rtl8139_t* hw = (fake_rtl8139_t*)host->user_ctx;
    if (offset < 6u) {
        return hw->mac[offset];
    }
    switch (offset) {
    case 0x10u: case 0x14u: case 0x18u: case 0x1cu:
        return hw->tx_status[(offset - 0x10u) / 4u];
    case 0x37u:
        if ((hw->command & 0x10u) != 0u && !hw->stick_reset) {
            if (hw->reset_reads_remaining > 0u) {
                --hw->reset_reads_remaining;
            } else {
                hw->command = (uint8_t)(hw->command & ~0x10u);
            }
        }
        return hw->command;
    case 0x38u: return hw->capr;
    case 0x3au: return hw->cbr;
    case 0x3cu: return hw->imr;
    case 0x3eu: return hw->isr;
    default: return 0u;
    }
}

static void rtl_reg_write(sdf_test_host_t* host, uint8_t bar, uint64_t offset, uint8_t width, uint32_t value) {
    (void)bar; (void)width;
    fake_rtl8139_t* hw = (fake_rtl8139_t*)host->user_ctx;
    switch (offset) {
    case 0x20u: case 0x24u: case 0x28u: case 0x2cu:
        hw->tx_addr[(offset - 0x20u) / 4u] = value;
        break;
    case 0x10u: case 0x14u: case 0x18u: case 0x1cu:
        /* Mark TX complete immediately in simulated hardware. */
        hw->tx_status[(offset - 0x10u) / 4u] = value | (1u << 15);
        ++hw->tx_writes;
        break;
    case 0x30u:
        hw->rx_buf_addr = value;
        break;
    case 0x37u:
        if (value == 0x10u) {
            hw->command = 0x10u;
            hw->imr = 0u;
            hw->isr = 0u;
            hw->reset_reads_remaining = 1u;
        } else if (value == 0x00u && hw->stick_quiesce) {
            /* Simulated stuck device that refuses to clear RX/TX enable. */
            hw->command = 0x0cu;
        } else {
            hw->command = (uint8_t)value;
            if ((value & 0x08u) != 0u) {
                hw->command |= 0x01u; /* RX buffer starts empty */
            }
        }
        break;
    case 0x38u:
        hw->capr = (uint16_t)value;
        /* When CAPR catches up to CBR - 16, mark RX empty. */
        if ((uint16_t)(hw->capr + 16u) == hw->cbr) {
            hw->command |= 0x01u;
        }
        break;
    case 0x3cu:
        hw->imr = (uint16_t)value;
        break;
    case 0x3eu:
        hw->isr = (uint16_t)(hw->isr & ~(uint16_t)value);
        break;
    default:
        break;
    }
}

static void setup_host(sdf_test_host_t* host, fake_rtl8139_t* hw) {
    memset(hw, 0, sizeof(*hw));
    const uint8_t mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
    memcpy(hw->mac, mac, 6);

    sdf_pci_info_t pci = {0};
    pci.vendor_id = 0x10ecu;
    pci.device_id = 0x8139u;

    sdf_test_host_init(host, &sdf_driver_rtl8139, &pci);
    host->bar_cfg[0].present = true;
    host->bar_cfg[0].io_space = true;
    host->bar_cfg[0].length = 256u;
    host->on_reg_read = rtl_reg_read;
    host->on_reg_write = rtl_reg_write;
    host->user_ctx = hw;
}

static void test_probe_and_descriptor(void) {
    check(sdf_driver_rtl8139.sdf_major == SDF_VERSION_MAJOR, "descriptor major matches");
    check((sdf_driver_rtl8139.capabilities & (SDF_CAP_BLOCKING | SDF_CAP_USERLAND_ONLY)) == 0u,
        "rtl8139 is TKD-eligible");

    sdf_pci_info_t good = {0};
    good.vendor_id = 0x10ecu;
    good.device_id = 0x8139u;
    check(sdf_driver_rtl8139.probe(NULL, &good) >= 0, "probe accepts RTL8139");

    sdf_pci_info_t other = {0};
    other.vendor_id = 0x10ecu;
    other.device_id = 0x8168u;
    check(sdf_driver_rtl8139.probe(NULL, &other) < 0, "probe declines RTL8168");
}

static void test_injected_start_failures(void) {
    sdf_test_host_t host;
    fake_rtl8139_t hw;

    /* Fail BAR map */
    setup_host(&host, &hw);
    host.fail_bar_map_at = 1u;
    check(sdf_test_start(&host) != SDF_OK, "start fails when BAR map fails");
    check(sdf_test_active_bars(&host) == 0 && !host.irq_active &&
          sdf_test_active_dma_bufs(&host) == 0 && !host.nic_registered, "no leaks after BAR failure");
    sdf_test_host_destroy(&host);

    /* Fail IRQ request */
    setup_host(&host, &hw);
    host.fail_irq_request_at = 1u;
    check(sdf_test_start(&host) != SDF_OK, "start fails when IRQ request fails");
    check(sdf_test_active_bars(&host) == 0 && !host.irq_active &&
          sdf_test_active_dma_bufs(&host) == 0 && !host.nic_registered, "no leaks after IRQ failure");
    sdf_test_host_destroy(&host);

    /* Fail each of the 5 DMA allocations (1 RX + 4 TX) */
    for (unsigned step = 1u; step <= 5u; ++step) {
        setup_host(&host, &hw);
        host.fail_dma_alloc_at = step;
        check(sdf_test_start(&host) != SDF_OK, "start fails on injected DMA alloc failure");
        check(sdf_test_active_bars(&host) == 0 && !host.irq_active &&
              sdf_test_active_dma_bufs(&host) == 0 && !host.nic_registered, "no leaks after partial DMA failure");
        sdf_test_host_destroy(&host);
    }

    /* Fail NIC registration */
    setup_host(&host, &hw);
    host.fail_nic_register_at = 1u;
    check(sdf_test_start(&host) != SDF_OK, "start fails when NIC register fails");
    check(sdf_test_active_bars(&host) == 0 && !host.irq_active &&
          sdf_test_active_dma_bufs(&host) == 0 && !host.nic_registered, "no leaks after NIC register failure");
    sdf_test_host_destroy(&host);

    /* Non-I/O BAR 0 refused cleanly */
    setup_host(&host, &hw);
    host.bar_cfg[0].io_space = false;
    check(sdf_test_start(&host) == SDF_ERR_UNSUPPORTED, "MMIO-only BAR 0 refused");
    check(sdf_test_active_bars(&host) == 0, "rolled back non-IO BAR");
    sdf_test_host_destroy(&host);
}

static void test_tx_rx_and_polling_fallback(void) {
    sdf_test_host_t host;
    fake_rtl8139_t hw;
    setup_host(&host, &hw);

    check(sdf_test_start(&host) == SDF_OK, "start succeeds");
    check(sdf_test_active_dma_bufs(&host) == 5u, "1 RX + 4 TX DMA buffers allocated");
    check(host.nic_registered, "NIC registered");

    check(host.nic_ops.bring_up(host.nic_drv_ctx) == SDF_OK, "bring_up succeeds");
    check(host.nic_ops.is_up(host.nic_drv_ctx), "NIC reports up");
    check(hw.imr == 0x000fu, "IMR enabled when IRQ routed");

    uint8_t mac[6] = {0};
    host.nic_ops.get_mac(host.nic_drv_ctx, mac);
    check(memcmp(mac, hw.mac, 6) == 0, "MAC address read from registers");

    /* Transmit a frame */
    const uint8_t frame[64] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x08, 0x06};
    check(host.nic_ops.transmit(host.nic_drv_ctx, frame, sizeof(frame)) == SDF_OK, "transmit succeeds");
    check(hw.tx_writes == 1u, "TX status register written");
    check(host.dma_slots[1].sync_to_dev_count == 1u, "TX DMA synced to device");

    /* Inject a valid RX packet into RX ring buffer (slot 0) and fire IRQ */
    uint8_t* rx = (uint8_t*)host.dma_slots[0].cpu_addr;
    const uint16_t pkt_len = 64u; /* 60-byte payload + 4-byte CRC */
    rx[0] = 0x01u; rx[1] = 0x00u; /* status = ROK */
    rx[2] = (uint8_t)(pkt_len & 0xffu); rx[3] = (uint8_t)(pkt_len >> 8);
    memset(rx + 4, 0xAB, 60);
    hw.cbr = (uint16_t)((4u + pkt_len + 3u) & ~3u);
    hw.command = (uint8_t)(hw.command & ~0x01u); /* RX not empty */
    hw.isr = 0x0001u;

    sdf_test_trigger_irq(&host);
    check(host.rx_count == 1u && host.rx_lengths[0] == 60u && host.rx_frames[0][0] == 0xAB,
        "RX frame delivered upward via IRQ");
    check(host.irq_rearm_count == 1u, "IRQ re-armed");

    /* Inject malformed RX record: must report RX_INVALID and resync CAPR */
    rx[hw.cbr + 0] = 0x00u; rx[hw.cbr + 1] = 0x00u; /* bad status */
    rx[hw.cbr + 2] = 0xffu; rx[hw.cbr + 3] = 0x7fu; /* huge invalid length */
    hw.cbr = (uint16_t)(hw.cbr + 64u);
    hw.command = (uint8_t)(hw.command & ~0x01u);
    host.nic_ops.poll_receive(host.nic_drv_ctx);
    check(host.last_nic_status == SDF_NIC_STATUS_RX_INVALID, "malformed RX reported");

    sdf_nic_stats_t stats = {0};
    host.nic_ops.get_stats(host.nic_drv_ctx, &stats);
    check(stats.tx_frames == 1u && stats.rx_frames == 1u && stats.rx_errors == 1u, "stats accurate");

    check(sdf_test_stop(&host) == SDF_OK, "clean stop succeeds");
    check(sdf_test_active_bars(&host) == 0 && sdf_test_active_dma_bufs(&host) == 0 && !host.irq_active,
        "stop released every resource");
    sdf_test_host_destroy(&host);

    /* Polling fallback when INTx unsupported */
    setup_host(&host, &hw);
    host.irq_unsupported = true;
    check(sdf_test_start(&host) == SDF_OK, "start succeeds without INTx");
    check(host.nic_ops.bring_up(host.nic_drv_ctx) == SDF_OK, "bring_up succeeds in polling mode");
    uint32_t delivered = 99u;
    check(!host.nic_ops.get_interrupts(host.nic_drv_ctx, &delivered) && delivered == 0u,
        "reports polling mode");
    check(hw.imr == 0u, "IMR stays masked in polling mode");
    check(sdf_test_stop(&host) == SDF_OK, "polling-mode stop clean");
    sdf_test_host_destroy(&host);
}

static void test_reset_timeout_quiesce_recover_and_dma_fault(void) {
    sdf_test_host_t host;
    fake_rtl8139_t hw;

    /* Reset timeout during bring_up */
    setup_host(&host, &hw);
    hw.stick_reset = true;
    check(sdf_test_start(&host) == SDF_OK, "start ok");
    check(host.nic_ops.bring_up(host.nic_drv_ctx) == SDF_ERR_TIMEOUT, "stuck reset times out");
    check(host.last_nic_status == SDF_NIC_STATUS_BRING_UP_FAILED, "timeout reported bring-up failure");
    check(sdf_test_stop(&host) == SDF_OK, "stop after timeout ok");
    sdf_test_host_destroy(&host);

    /* Failed quiesce retains DMA buffers; recover resets and restarts cleanly */
    setup_host(&host, &hw);
    check(sdf_test_start(&host) == SDF_OK, "start ok");
    check(host.nic_ops.bring_up(host.nic_drv_ctx) == SDF_OK, "bring_up ok");
    hw.stick_quiesce = true;
    check(sdf_test_stop(&host) != SDF_OK, "stuck device fails quiesce");
    check(host.retained_on_failed_quiesce && sdf_test_active_dma_bufs(&host) == 5u,
        "failed quiesce retains all 5 DMA buffers");

    hw.stick_quiesce = false;
    check(sdf_test_recover(&host) == SDF_OK, "recover resets and restarts device");
    check(host.nic_ops.bring_up(host.nic_drv_ctx) == SDF_OK, "recovered device comes up");

    /* DMA fault stops card and disables bus mastering */
    sdf_test_trigger_dma_fault(&host, 0x80010000ull, false);
    check(!host.nic_ops.is_up(host.nic_drv_ctx) && !host.bus_master && hw.imr == 0u,
        "DMA fault stops card, clears IMR and disables bus mastering");
    const uint8_t frame[60] = {0};
    check(host.nic_ops.transmit(host.nic_drv_ctx, frame, sizeof(frame)) != SDF_OK,
        "transmit refused after DMA fault");

    check(sdf_test_stop(&host) == SDF_OK, "final stop clean");
    check(sdf_test_active_dma_bufs(&host) == 0 && sdf_test_active_bars(&host) == 0, "zero leaks");
    sdf_test_host_destroy(&host);
}

static sdf_status_t bar_bounds_start(sdf_device_t* dev, void* drv_ctx) {
    (void)drv_ctx;
    sdf_bar_t* bar = NULL;
    check(sdf_bar_map(dev, 0, &bar) == SDF_OK && bar != NULL, "map bar0 for bounds test");
    const uint64_t len = sdf_bar_length(bar);
    check(len == 256u, "bar0 length is 256");

    /* Near-UINT64_MAX offsets must not wrap around offset + width <= length. */
    check(sdf_bar_read8(bar, UINT64_MAX) == 0xffu, "read8 UINT64_MAX refused");
    check(sdf_bar_read8(bar, len) == 0xffu, "read8 at length refused");
    check(sdf_bar_read16(bar, UINT64_MAX) == 0xffffu, "read16 UINT64_MAX refused");
    check(sdf_bar_read16(bar, UINT64_MAX - 1u) == 0xffffu, "read16 UINT64_MAX-1 refused");
    check(sdf_bar_read16(bar, len - 1u) == 0xffffu, "read16 straddling end refused");
    check(sdf_bar_read32(bar, UINT64_MAX) == 0xffffffffu, "read32 UINT64_MAX refused");
    check(sdf_bar_read32(bar, UINT64_MAX - 3u) == 0xffffffffu, "read32 UINT64_MAX-3 refused");
    check(sdf_bar_read32(bar, len - 3u) == 0xffffffffu, "read32 straddling end refused");
    check(sdf_bar_read64(bar, UINT64_MAX) == ~0ull, "read64 UINT64_MAX refused");
    check(sdf_bar_read64(bar, UINT64_MAX - 7u) == ~0ull, "read64 UINT64_MAX-7 refused");
    check(sdf_bar_read64(bar, len - 7u) == ~0ull, "read64 straddling end refused");

    /* Out-of-bounds/wrapping writes must not reach the register callback. */
    sdf_bar_write8(bar, UINT64_MAX, 0x99u);
    sdf_bar_write16(bar, UINT64_MAX - 1u, 0x9999u);
    sdf_bar_write32(bar, UINT64_MAX - 3u, 0x99999999u);
    sdf_bar_write64(bar, UINT64_MAX - 7u, 0x9999999999999999ull);
    return SDF_OK;
}

static sdf_status_t bar_bounds_quiesce(sdf_device_t* dev, void* drv_ctx) {
    (void)dev;
    (void)drv_ctx;
    return SDF_OK;
}

static void bar_bounds_stop(sdf_device_t* dev, void* drv_ctx) {
    (void)dev;
    (void)drv_ctx;
}

static const sdf_driver_t kBarBoundsDriver = {
    .name = "bar_bounds_test",
    .version = "1.0",
    .sdf_major = SDF_VERSION_MAJOR,
    .sdf_minor = SDF_VERSION_MINOR,
    .device_class = SDF_CLASS_OTHER,
    .priority = 1,
    .capabilities = SDF_CAP_PORT_IO,
    .instance_size = 16,
    .start = bar_bounds_start,
    .quiesce = bar_bounds_quiesce,
    .stop = bar_bounds_stop,
};

static void test_bar_bounds_overflow(void) {
    fake_rtl8139_t nic;
    sdf_test_host_t host;
    setup_host(&host, &nic);
    host.driver = &kBarBoundsDriver;
    nic.command = 0x12u;

    check(sdf_test_start(&host) == SDF_OK, "bar bounds driver starts");
    check(nic.command == 0x12u, "overflow writes did not mutate device state");
    check(sdf_test_stop(&host) == SDF_OK, "bar bounds driver stops cleanly");
    check(sdf_test_active_bars(&host) == 0u, "bar bounds stop released BAR");

    sdf_test_host_destroy(&host);
}

int main(void) {
    test_probe_and_descriptor();
    test_injected_start_failures();
    test_tx_rx_and_polling_fallback();
    test_reset_timeout_quiesce_recover_and_dma_fault();
    test_bar_bounds_overflow();
    printf("sdf-rtl8139-test: %d checks passed\n", g_checks);
    return 0;
}
