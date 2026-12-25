#pragma once

// Kernel support for Isolated Userland Drivers (IUDs) — F2 of
// docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md.
//
// Owns the exclusive device_claim object, filtered PCI config access, checked
// port I/O, MMIO/DMA external sections, mask-deliver-rearm INTx event delivery,
// non-blocking kernel NIC proxy, and guaranteed kernel teardown when a claim's
// last handle closes.

#include <stdint.h>

#include "abi/savanxp_native_abi.h"
#include "kernel/object.hpp"

namespace iud {

struct ClaimObject;

ClaimObject* as_claim(object::Header* header);

// Machine-wide confinement policy: when true, an IUD claim that cannot get a
// per-device IOMMU domain + interrupt remapping is refused with -SX_ENODEV.
bool require_confinement();
void set_require_confinement(bool require);
uint32_t active_claim_count();
int mark_host_gave_up(uint32_t instance_id);

// Called from the BSP tick alongside iommu::tick: faults any IUD claim whose
// masked interrupt was not re-armed before the deadline.
void tick(uint64_t now_ms);

// Claims an inventory PCI instance for an IUD host. On success, returns 0 with
// `out_claim` (no reference yet; caller installs it into a handle) and fills
// `out_info`. Negative SX_* error on failure.
int create_claim(const sxn_device_claim_request& req, ClaimObject*& out_claim, sxn_device_claim_info& out_info);

int config_op(ClaimObject& claim, uint32_t op, uint32_t offset, uint64_t& value_inout);
int bar_map(ClaimObject& claim, uint32_t bar_index, bool& is_io, uint64_t& length,
    object::SectionObject*& out_mmio_section);
int port_io(ClaimObject& claim, sxn_device_port_io& io);
int irq_create(ClaimObject& claim, uint32_t flags, object::EventObject*& out_event);
void irq_detach(ClaimObject& claim);
int irq_rearm(ClaimObject& claim);
int dma_alloc(ClaimObject& claim, sxn_device_dma_alloc& req, object::SectionObject*& out_section);
int dma_free(ClaimObject& claim, uint32_t slot_id);
int nic_attach(ClaimObject& claim, object::SectionObject*& out_ring_section,
    object::EventObject*& out_tx_event);
void nic_detach(ClaimObject& claim);
int nic_notify(ClaimObject& claim, uint32_t flags);

// F4: USB client operations on a USB interface claim.
int usb_get_info(const ClaimObject& claim, sxn_device_usb_info& out);
int usb_control(ClaimObject& claim, uint8_t request_type, uint8_t request, uint16_t value,
    uint16_t index, void* data, uint16_t length, uint32_t& actual);
int usb_bulk(ClaimObject& claim, uint8_t endpoint, void* data, uint32_t length,
    uint32_t& actual, uint32_t timeout_ms);
int usb_interrupt(ClaimObject& claim, uint8_t endpoint, void* data, uint32_t length,
    uint32_t& actual, uint32_t timeout_ms);
int usb_clear_halt(ClaimObject& claim, uint8_t endpoint);

} // namespace iud
