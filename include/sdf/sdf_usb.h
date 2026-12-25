#ifndef SAVANXP_SDF_USB_H
#define SAVANXP_SDF_USB_H

/* Savan Driver Framework (SDF) USB client API (F4 of
 * docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
 *
 * A USB IUD claims an unclaimed USB interface and submits control, bulk and
 * interrupt transfers through the kernel's host controller TKD without doing
 * DMA directly — so it needs no IOMMU and is always confined. */

#include <stdint.h>

#include "sdf/sdf.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SDF_USB_MAX_ENDPOINTS 16u

#define SDF_USB_XFER_CONTROL   0u
#define SDF_USB_XFER_ISOCH     1u
#define SDF_USB_XFER_BULK      2u
#define SDF_USB_XFER_INTERRUPT 3u

typedef struct sdf_usb_endpoint {
    uint8_t address;
    uint8_t attributes;
    uint16_t max_packet_size;
    uint8_t interval;
    uint8_t reserved[3];
} sdf_usb_endpoint_t;

typedef struct sdf_usb_info {
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t bcd_device;
    uint8_t speed;
    uint8_t interface_number;
    uint8_t interface_class;
    uint8_t interface_subclass;
    uint8_t interface_protocol;
    uint8_t endpoint_count;
    sdf_usb_endpoint_t endpoints[SDF_USB_MAX_ENDPOINTS];
} sdf_usb_info_t;

typedef struct sdf_usb_setup {
    uint8_t request_type;
    uint8_t request;
    uint16_t value;
    uint16_t index;
    uint16_t length;
} sdf_usb_setup_t;

sdf_status_t sdf_usb_get_info(sdf_device_t* dev, sdf_usb_info_t* out);
sdf_status_t sdf_usb_control(sdf_device_t* dev, const sdf_usb_setup_t* setup, void* data, uint32_t* actual);
sdf_status_t sdf_usb_bulk(sdf_device_t* dev, uint8_t endpoint, void* data, uint32_t length,
    uint32_t* actual, uint32_t timeout_ms);
sdf_status_t sdf_usb_interrupt(sdf_device_t* dev, uint8_t endpoint, void* data, uint32_t length,
    uint32_t* actual, uint32_t timeout_ms);
sdf_status_t sdf_usb_clear_halt(sdf_device_t* dev, uint8_t endpoint);

#ifdef __cplusplus
}
#endif

#endif /* SAVANXP_SDF_USB_H */
