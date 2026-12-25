#ifndef SAVANXP_SDF_NIC_H
#define SAVANXP_SDF_NIC_H

/* SDF network class interface (F1 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
 * Thin C image of kernel nic::Nic and nic::Events so an Ethernet-shaped driver
 * runs identically as a TKD, an IUD (F2) or under the host test harness. */

#include "sdf/sdf.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sdf_nic sdf_nic_t;

typedef struct sdf_nic_stats {
    uint32_t tx_frames;
    uint32_t rx_frames;
    uint32_t tx_errors;
    uint32_t rx_errors;
} sdf_nic_stats_t;

/* Diagnostic network status codes matching SAVANXP_NET_STATUS_*. */
typedef enum sdf_nic_status {
    SDF_NIC_STATUS_BRING_UP_FAILED = 1,
    SDF_NIC_STATUS_TX_FAILED = 2,
    SDF_NIC_STATUS_RX_INVALID = 3,
} sdf_nic_status_t;

typedef struct sdf_nic_ops {
    /* Non-blocking step of link/device bring-up. Return SDF_OK when ready,
     * SDF_ERR_AGAIN while a reset/negotiation is in progress, or an error. */
    sdf_status_t (*prepare)(void* drv_ctx);
    /* Complete bring-up synchronously (used by NET_IOC_UP / lifecycle bring_up). */
    sdf_status_t (*bring_up)(void* drv_ctx);
    bool (*is_up)(void* drv_ctx);
    void (*get_mac)(void* drv_ctx, uint8_t mac_out[6]);
    sdf_status_t (*transmit)(void* drv_ctx, const void* frame, size_t length);
    void (*poll_receive)(void* drv_ctx);
    void (*get_stats)(void* drv_ctx, sdf_nic_stats_t* stats_out);
    /* Returns true if interrupt-driven, and writes delivered IRQ count to *delivered_out. */
    bool (*get_interrupts)(void* drv_ctx, uint32_t* delivered_out);
} sdf_nic_ops_t;

/* Registers an Ethernet-shaped NIC endpoint owned by `dev`. Automatically
 * unregistered if start() fails or when the device stops. */
sdf_status_t sdf_nic_register(sdf_device_t* dev, const sdf_nic_ops_t* ops, void* drv_ctx, sdf_nic_t** out);

/* Deliver a received Ethernet frame (without FCS) upward to the network stack. */
void sdf_nic_rx_frame(sdf_nic_t* nic, const void* frame, size_t length);

/* Report a driver-diagnosed network status upward. */
void sdf_nic_report_status(sdf_nic_t* nic, sdf_nic_status_t status);

#ifdef __cplusplus
}
#endif

#endif /* SAVANXP_SDF_NIC_H */
