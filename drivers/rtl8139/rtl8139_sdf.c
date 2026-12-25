/* Realtek RTL8139 driver written against the Savan Driver Framework (SDF).
 *
 * This single C source compiles unchanged for:
 *   - the kernel host (TKD, linked into the kernel),
 *   - the host test harness (savanxp-sdf-rtl8139-test), and
 *   - the user host (IUD, phase F2).
 *
 * Includes only SDF headers: no kernel headers, no libc, no inline assembly,
 * no global mutable state. */

#include "sdf/sdf.h"
#include "sdf/sdf_nic.h"

#define RTL_VENDOR_REALTEK 0x10ecu
#define RTL_DEVICE_8139    0x8139u

#define RTL_REG_MAC0       0x00u
#define RTL_REG_TX_STATUS0 0x10u
#define RTL_REG_TX_ADDR0   0x20u
#define RTL_REG_RX_BUFFER  0x30u
#define RTL_REG_COMMAND    0x37u
#define RTL_REG_CAPR       0x38u
#define RTL_REG_CBR        0x3au
#define RTL_REG_IMR        0x3cu
#define RTL_REG_ISR        0x3eu
#define RTL_REG_TCR        0x40u
#define RTL_REG_RCR        0x44u
#define RTL_REG_CONFIG1    0x52u

#define RTL_CMD_RX_EMPTY   0x01u
#define RTL_CMD_TX_ENABLE  0x04u
#define RTL_CMD_RX_ENABLE  0x08u
#define RTL_CMD_RESET      0x10u

#define RTL_RX_RING_SIZE   8192u
#define RTL_RX_HDR_BYTES   4u
#define RTL_MAX_RX_RECORD  (RTL_RX_HDR_BYTES + 1514u)
#define RTL_RX_BUF_BYTES   (RTL_RX_RING_SIZE + 16u + RTL_MAX_RX_RECORD)
#define RTL_TX_BUF_BYTES   2048u

#define RTL_RX_OK          0x0001u
#define RTL_TX_OK          (1u << 15)
#define RTL_TX_ERR         (1u << 29)

#define RTL_RCR_AAP        (1u << 0)
#define RTL_RCR_APM        (1u << 1)
#define RTL_RCR_AM         (1u << 2)
#define RTL_RCR_AB         (1u << 3)
#define RTL_RCR_WRAP       (1u << 7)

#define RTL_RESET_TIMEOUT_NS 100000000ull

typedef struct rtl8139_state {
    sdf_device_t* dev;
    sdf_bar_t* io;
    sdf_irq_t* irq;
    sdf_nic_t* nic;

    sdf_dma_buf_t rx_buf;
    sdf_dma_buf_t tx_buf[4];

    uint16_t cur_rx;
    uint8_t tx_index;
    bool tx_busy[4];
    uint8_t mac[6];

    uint32_t tx_frames;
    uint32_t rx_frames;
    uint32_t tx_errors;
    uint32_t rx_errors;
    uint32_t irq_count;

    bool irq_routed;
    bool up;
    bool failed;
    unsigned prepare_phase;
    uint64_t prepare_deadline_ns;
} rtl8139_state_t;

static void rtl_clear_isr(rtl8139_state_t* s) {
    const uint16_t isr = sdf_bar_read16(s->io, RTL_REG_ISR);
    if (isr != 0u) {
        sdf_bar_write16(s->io, RTL_REG_ISR, isr);
    }
}

static void rtl_poll_receive(void* drv_ctx) {
    rtl8139_state_t* s = (rtl8139_state_t*)drv_ctx;
    if (!s->up || s->failed) {
        return;
    }

    rtl_clear_isr(s);
    sdf_dma_sync(s->dev, &s->rx_buf, SDF_DMA_SYNC_FROM_DEVICE);
    uint8_t* rx = (uint8_t*)s->rx_buf.cpu_addr;

    for (size_t budget = 0; budget < 16u &&
         (sdf_bar_read8(s->io, RTL_REG_COMMAND) & RTL_CMD_RX_EMPTY) == 0u; ++budget) {
        const uint8_t* packet = rx + s->cur_rx;
        const uint16_t status = (uint16_t)packet[0] | (uint16_t)((uint16_t)packet[1] << 8);
        const uint16_t length = (uint16_t)packet[2] | (uint16_t)((uint16_t)packet[3] << 8);

        const uint64_t record_end = (uint64_t)s->cur_rx + RTL_RX_HDR_BYTES + length;
        const bool fits_buffer = s->cur_rx < RTL_RX_RING_SIZE &&
            length >= RTL_RX_HDR_BYTES && length <= RTL_MAX_RX_RECORD &&
            record_end <= RTL_RX_BUF_BYTES;

        if ((status & RTL_RX_OK) == 0u || !fits_buffer) {
            ++s->rx_errors;
            sdf_nic_report_status(s->nic, SDF_NIC_STATUS_RX_INVALID);
            /* The card has already advanced its write pointer (CBR); resync
             * CAPR to it instead of re-reading the same malformed record. */
            s->cur_rx = (uint16_t)(sdf_bar_read16(s->io, RTL_REG_CBR) & (RTL_RX_RING_SIZE - 1u));
            sdf_bar_write16(s->io, RTL_REG_CAPR,
                (uint16_t)(s->cur_rx == 0u ? 0xfff0u : (s->cur_rx - 16u)));
            break;
        }

        const size_t frame_len = (size_t)(length - RTL_RX_HDR_BYTES);
        ++s->rx_frames;
        sdf_nic_rx_frame(s->nic, packet + RTL_RX_HDR_BYTES, frame_len);

        s->cur_rx = (uint16_t)((s->cur_rx + length + 4u + 3u) & ~3u);
        s->cur_rx = (uint16_t)(s->cur_rx % RTL_RX_RING_SIZE);
        sdf_bar_write16(s->io, RTL_REG_CAPR,
            (uint16_t)(s->cur_rx == 0u ? 0xfff0u : (s->cur_rx - 16u)));
    }
}

static void rtl_irq_handler(sdf_device_t* dev, sdf_irq_t* irq, void* drv_ctx) {
    rtl8139_state_t* s = (rtl8139_state_t*)drv_ctx;
    ++s->irq_count;
    if (s->irq_count == 1u) {
        sdf_log(dev, SDF_LOG_INFO, "first INTx received via IOAPIC (interrupt-driven ok)");
    }
    rtl_poll_receive(s);
    sdf_irq_ack_rearm(irq);
}

static sdf_status_t rtl_prepare(void* drv_ctx) {
    rtl8139_state_t* s = (rtl8139_state_t*)drv_ctx;
    if (s->failed) {
        return SDF_ERR_IO;
    }
    if (s->up) {
        return SDF_OK;
    }

    if (s->prepare_phase == 0u) {
        if (sdf_pci_set_bus_master(s->dev, true) != SDF_OK) {
            return SDF_ERR_IO;
        }
        sdf_memset(s->rx_buf.cpu_addr, 0, (size_t)s->rx_buf.size);
        for (size_t i = 0; i < 4u; ++i) {
            sdf_memset(s->tx_buf[i].cpu_addr, 0, (size_t)s->tx_buf[i].size);
        }

        sdf_bar_write8(s->io, RTL_REG_CONFIG1, 0x00u);
        sdf_bar_write8(s->io, RTL_REG_COMMAND, RTL_CMD_RESET);
        s->prepare_deadline_ns = sdf_monotonic_ns() + RTL_RESET_TIMEOUT_NS;
        s->prepare_phase = 1u;
        return SDF_ERR_AGAIN;
    }

    if ((sdf_bar_read8(s->io, RTL_REG_COMMAND) & RTL_CMD_RESET) != 0u) {
        if (sdf_monotonic_ns() < s->prepare_deadline_ns) {
            return SDF_ERR_AGAIN;
        }
        sdf_nic_report_status(s->nic, SDF_NIC_STATUS_BRING_UP_FAILED);
        return SDF_ERR_TIMEOUT;
    }

    for (uint8_t i = 0; i < 6u; ++i) {
        s->mac[i] = sdf_bar_read8(s->io, (uint64_t)(RTL_REG_MAC0 + i));
    }

    sdf_bar_write32(s->io, RTL_REG_RX_BUFFER, (uint32_t)s->rx_buf.dev_addr);
    sdf_bar_write16(s->io, RTL_REG_IMR, 0x0000u);
    sdf_bar_write16(s->io, RTL_REG_ISR, 0xffffu);
    sdf_bar_write32(s->io, RTL_REG_TCR, 0x03000700u);
    sdf_bar_write32(s->io, RTL_REG_RCR,
        RTL_RCR_WRAP | RTL_RCR_AAP | RTL_RCR_APM | RTL_RCR_AM | RTL_RCR_AB);
    sdf_bar_write16(s->io, RTL_REG_CAPR, 0xfff0u);
    sdf_bar_write8(s->io, RTL_REG_COMMAND, (uint8_t)(RTL_CMD_RX_ENABLE | RTL_CMD_TX_ENABLE));

    s->cur_rx = 0u;
    s->up = true;
    if (s->irq_routed) {
        sdf_bar_write16(s->io, RTL_REG_IMR, 0x000fu);
    }
    return SDF_OK;
}

static sdf_status_t rtl_bring_up(void* drv_ctx) {
    sdf_status_t st;
    do {
        st = rtl_prepare(drv_ctx);
        if (st == SDF_ERR_AGAIN) {
            sdf_cpu_relax();
        }
    } while (st == SDF_ERR_AGAIN);
    return st;
}

static bool rtl_is_up(void* drv_ctx) {
    const rtl8139_state_t* s = (const rtl8139_state_t*)drv_ctx;
    return s->up && !s->failed;
}

static void rtl_get_mac(void* drv_ctx, uint8_t mac_out[6]) {
    const rtl8139_state_t* s = (const rtl8139_state_t*)drv_ctx;
    sdf_memcpy(mac_out, s->mac, 6u);
}

static sdf_status_t rtl_transmit(void* drv_ctx, const void* frame, size_t length) {
    rtl8139_state_t* s = (rtl8139_state_t*)drv_ctx;
    if (!s->up || s->failed || frame == NULL || length == 0u || length > RTL_TX_BUF_BYTES) {
        ++s->tx_errors;
        sdf_nic_report_status(s->nic, SDF_NIC_STATUS_TX_FAILED);
        return SDF_ERR_INVALID;
    }

    const size_t slot = s->tx_index % 4u;
    if (s->tx_busy[slot]) {
        const uint32_t status = sdf_bar_read32(s->io, (uint64_t)(RTL_REG_TX_STATUS0 + slot * 4u));
        if ((status & (RTL_TX_OK | RTL_TX_ERR)) == 0u) {
            return SDF_ERR_BUSY;
        }
        if ((status & RTL_TX_ERR) != 0u) {
            ++s->tx_errors;
            sdf_nic_report_status(s->nic, SDF_NIC_STATUS_TX_FAILED);
        }
        s->tx_busy[slot] = false;
    }

    uint8_t* tx_buf = (uint8_t*)s->tx_buf[slot].cpu_addr;
    const size_t wire_len = length < 60u ? 60u : length;
    sdf_memset(tx_buf, 0, wire_len);
    sdf_memcpy(tx_buf, frame, length);
    sdf_dma_sync(s->dev, &s->tx_buf[slot], SDF_DMA_SYNC_TO_DEVICE);

    sdf_bar_write32(s->io, (uint64_t)(RTL_REG_TX_ADDR0 + slot * 4u), (uint32_t)s->tx_buf[slot].dev_addr);
    sdf_bar_write32(s->io, (uint64_t)(RTL_REG_TX_STATUS0 + slot * 4u), (uint32_t)wire_len);

    s->tx_busy[slot] = true;
    ++s->tx_frames;
    s->tx_index = (uint8_t)((s->tx_index + 1u) % 4u);
    return SDF_OK;
}

static void rtl_get_stats(void* drv_ctx, sdf_nic_stats_t* stats_out) {
    const rtl8139_state_t* s = (const rtl8139_state_t*)drv_ctx;
    stats_out->tx_frames = s->tx_frames;
    stats_out->rx_frames = s->rx_frames;
    stats_out->tx_errors = s->tx_errors;
    stats_out->rx_errors = s->rx_errors;
}

static bool rtl_get_interrupts(void* drv_ctx, uint32_t* delivered_out) {
    const rtl8139_state_t* s = (const rtl8139_state_t*)drv_ctx;
    *delivered_out = s->irq_count;
    return s->irq_routed;
}

static const sdf_nic_ops_t k_rtl8139_nic_ops = {
    .prepare = rtl_prepare,
    .bring_up = rtl_bring_up,
    .is_up = rtl_is_up,
    .get_mac = rtl_get_mac,
    .transmit = rtl_transmit,
    .poll_receive = rtl_poll_receive,
    .get_stats = rtl_get_stats,
    .get_interrupts = rtl_get_interrupts,
};

static int rtl_probe(sdf_device_t* dev, const sdf_pci_info_t* info) {
    (void)dev;
    if (info == NULL) {
        return -1;
    }
    if (info->vendor_id == RTL_VENDOR_REALTEK && info->device_id == RTL_DEVICE_8139) {
        return 100;
    }
    return -1;
}

static sdf_status_t rtl_start(sdf_device_t* dev, void* drv_ctx) {
    rtl8139_state_t* s = (rtl8139_state_t*)drv_ctx;
    sdf_memset(s, 0, sizeof(*s));
    s->dev = dev;

    sdf_status_t st = sdf_bar_map(dev, 0u, &s->io);
    if (st != SDF_OK) {
        return st;
    }
    if (!sdf_bar_is_io(s->io)) {
        return SDF_ERR_UNSUPPORTED;
    }

    /* Silence any stale interrupts left by a previously crashed host before
     * requesting the IRQ line. */
    sdf_bar_write16(s->io, RTL_REG_IMR, 0x0000u);
    rtl_clear_isr(s);

    st = sdf_irq_request(dev, SDF_IRQ_INTX, rtl_irq_handler, s, &s->irq);
    if (st == SDF_OK) {
        s->irq_routed = true;
    } else if (st == SDF_ERR_UNSUPPORTED) {
        /* Polling fallback when INTx cannot be routed. */
        s->irq_routed = false;
    } else {
        return st;
    }

    const sdf_dma_constraints_t dma32 = {
        .address_mask = 0xffffffffull,
        .alignment = 4096u,
        .boundary = 0u,
    };
    st = sdf_dma_alloc(dev, RTL_RX_BUF_BYTES, &dma32, SDF_DMA_WRITE, &s->rx_buf);
    if (st != SDF_OK) {
        return st;
    }
    for (size_t i = 0; i < 4u; ++i) {
        st = sdf_dma_alloc(dev, RTL_TX_BUF_BYTES, &dma32, SDF_DMA_READ, &s->tx_buf[i]);
        if (st != SDF_OK) {
            return st;
        }
    }

    st = sdf_nic_register(dev, &k_rtl8139_nic_ops, s, &s->nic);
    if (st != SDF_OK) {
        return st;
    }
    return SDF_OK;
}

static sdf_status_t rtl_quiesce(sdf_device_t* dev, void* drv_ctx) {
    rtl8139_state_t* s = (rtl8139_state_t*)drv_ctx;
    s->up = false;

    sdf_bar_write16(s->io, RTL_REG_IMR, 0x0000u);
    sdf_bar_write8(s->io, RTL_REG_COMMAND, 0x00u);
    rtl_clear_isr(s);
    (void)sdf_pci_set_bus_master(dev, false);

    const bool engines_off =
        (sdf_bar_read8(s->io, RTL_REG_COMMAND) & (RTL_CMD_RX_ENABLE | RTL_CMD_TX_ENABLE)) == 0u;
    const bool masked = sdf_bar_read16(s->io, RTL_REG_IMR) == 0u;
    bool bus_master = true;
    const bool bm_read_ok = sdf_pci_get_bus_master(dev, &bus_master) == SDF_OK;
    if (engines_off && masked && bm_read_ok && !bus_master) {
        return SDF_OK;
    }
    return SDF_ERR_FAILED;
}

static void rtl_stop(sdf_device_t* dev, void* drv_ctx) {
    (void)dev;
    rtl8139_state_t* s = (rtl8139_state_t*)drv_ctx;
    s->up = false;
    s->prepare_phase = 0u;
    s->cur_rx = 0u;
    s->tx_index = 0u;
    for (size_t i = 0; i < 4u; ++i) {
        s->tx_busy[i] = false;
    }
}

static sdf_status_t rtl_recover(sdf_device_t* dev, void* drv_ctx) {
    (void)dev;
    rtl8139_state_t* s = (rtl8139_state_t*)drv_ctx;
    sdf_bar_write8(s->io, RTL_REG_COMMAND, RTL_CMD_RESET);
    const uint64_t deadline = sdf_monotonic_ns() + RTL_RESET_TIMEOUT_NS;
    while ((sdf_bar_read8(s->io, RTL_REG_COMMAND) & RTL_CMD_RESET) != 0u &&
           sdf_monotonic_ns() < deadline) {
        sdf_cpu_relax();
    }
    return SDF_OK;
}

static void rtl_on_dma_fault(sdf_device_t* dev, void* drv_ctx, uint64_t dev_addr, bool is_write) {
    (void)dev_addr;
    rtl8139_state_t* s = (rtl8139_state_t*)drv_ctx;
    if (s->failed) {
        return;
    }
    s->failed = true;
    s->up = false;
    sdf_bar_write16(s->io, RTL_REG_IMR, 0x0000u);
    sdf_bar_write8(s->io, RTL_REG_COMMAND, 0x00u);
    sdf_log(dev, SDF_LOG_ERROR,
        "a DMA %s outside the card's domain; the card is stopped and blocked",
        is_write ? "write" : "read");
}

static const sdf_pci_match_t k_rtl8139_matches[] = {
    {
        .vendor_id = RTL_VENDOR_REALTEK,
        .device_id = RTL_DEVICE_8139,
        .subvendor_id = SDF_PCI_ANY_ID,
        .subdevice_id = SDF_PCI_ANY_ID,
        .class_code = SDF_PCI_ANY_CLASS,
        .subclass = SDF_PCI_ANY_CLASS,
        .rev_min = 0u,
        .rev_max = 0xffu,
    },
};

const sdf_driver_t sdf_driver_rtl8139 = {
    .name = "rtl8139",
    .version = "1.0",
    .sdf_major = SDF_VERSION_MAJOR,
    .sdf_minor = SDF_VERSION_MINOR,
    .device_class = SDF_CLASS_NET,
    .priority = 100,
    .capabilities = SDF_CAP_PORT_IO | SDF_CAP_DMA | SDF_CAP_INTX | SDF_CAP_POLLING,
    .pci_matches = k_rtl8139_matches,
    .pci_match_count = 1u,
    .instance_size = sizeof(rtl8139_state_t),
    .probe = rtl_probe,
    .start = rtl_start,
    .quiesce = rtl_quiesce,
    .stop = rtl_stop,
    .remove = NULL,
    .recover = rtl_recover,
    .on_dma_fault = rtl_on_dma_fault,
    .suspend = NULL,
    .resume = NULL,
};
