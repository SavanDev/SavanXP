// USB client API for IUDs (F4 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
// Allows claiming an unclaimed USB interface by inventory ID and submitting
// control, bulk, and interrupt transfers through the kernel host controller.

#include "kernel/usb.hpp"

#include "abi/savanxp_abi.h"
#include "arch/cpu.hpp"
#include "kernel/inventory.hpp"
#include "kernel/smp.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/timer.hpp"
#include "kernel/usb_client_rules.hpp"
#include "usb_internal.hpp"

namespace usb::client {

namespace {

constexpr uint32_t kMaxControlBytes = 4096;
constexpr uint32_t kMaxInterruptBytes = 1024;
constexpr uint32_t kMaxTimeoutMs = 5000;

Device* resolve_claim(const Claim& claim) {
    if (!claim.active || claim.device_index >= kMaxDevices) {
        return nullptr;
    }
    Device* dev = device_at(claim.device_index);
    if (dev == nullptr || !dev->present || dev->generation != claim.generation) {
        return nullptr;
    }
    if (claim.interface_slot >= dev->interface_count) {
        return nullptr;
    }
    if (!dev->interfaces[claim.interface_slot].iud_claimed) {
        return nullptr;
    }
    return dev;
}

// Parses endpoints belonging to `iface_num` from the active configuration descriptor.
uint8_t collect_interface_endpoints(const Device& dev, uint8_t iface_num,
    EndpointDescriptor* out_eps, uint8_t max_eps) {
    uint8_t count = 0;
    bool in_target = false;
    size_t pos = 0;
    while (pos + 2 <= dev.configuration_length) {
        const uint8_t len = dev.configuration[pos];
        const uint8_t type = dev.configuration[pos + 1];
        if (len < 2 || pos + len > dev.configuration_length) {
            break;
        }
        if (type == kDescriptorInterface && len >= sizeof(InterfaceDescriptor)) {
            InterfaceDescriptor id = {};
            memcpy(&id, dev.configuration + pos, sizeof(id));
            in_target = (id.interface_number == iface_num && id.alternate_setting == 0);
        } else if (in_target && type == kDescriptorEndpoint && len >= sizeof(EndpointDescriptor)) {
            if (count < max_eps) {
                memcpy(&out_eps[count], dev.configuration + pos, sizeof(EndpointDescriptor));
                ++count;
            }
        }
        pos += len;
    }
    return count;
}

bool find_endpoint(const Device& dev, uint8_t iface_num, uint8_t ep_addr, uint8_t xfer_type,
    EndpointDescriptor& out, uint8_t& out_index) {
    EndpointDescriptor eps[SXN_USB_MAX_ENDPOINTS] = {};
    const uint8_t count = collect_interface_endpoints(dev, iface_num, eps, SXN_USB_MAX_ENDPOINTS);
    for (uint8_t i = 0; i < count; ++i) {
        if (eps[i].address == ep_addr && (eps[i].attributes & 0x03u) == xfer_type) {
            out = eps[i];
            out_index = i;
            return true;
        }
    }
    return false;
}

uint8_t collect_interface_endpoint_addrs(const Device& dev, uint8_t iface_num, uint8_t* out, uint8_t capacity) {
    EndpointDescriptor eps[SXN_USB_MAX_ENDPOINTS] = {};
    const uint8_t count = collect_interface_endpoints(dev, iface_num, eps, SXN_USB_MAX_ENDPOINTS);
    const uint8_t limit = count < capacity ? count : capacity;
    for (uint8_t i = 0; i < limit; ++i) {
        out[i] = eps[i].address;
    }
    return limit;
}

int usb_status_to_sx(int status) {
    switch (status) {
    case status_ok: return 0;
    case status_timeout: return sx::negative_error(SX_ETIMEDOUT);
    case status_no_device: return sx::negative_error(SX_ENODEV);
    case status_stall: return sx::negative_error(SX_EIO);
    default: return sx::negative_error(SX_EIO);
    }
}

InterruptSlotTable g_int_slots;

void sync_interrupt_cb(Device& dev, uint8_t endpoint, int status, const uint8_t* data, uint32_t length) {
    (void)g_int_slots.complete(reinterpret_cast<uintptr_t>(&dev), dev.generation, endpoint,
        status, status_ok, data, length);
}

} // namespace

int claim_interface(uint32_t inventory_id, const char* driver_name, Claim& out) {
    out = {};
    if (inventory_id == 0 || driver_name == nullptr || driver_name[0] == '\0') {
        return sx::negative_error(SX_EINVAL);
    }
    for (size_t di = 0; di < kMaxDevices; ++di) {
        Device* dev = device_at(di);
        if (dev == nullptr || !dev->present) {
            continue;
        }
        for (uint8_t ii = 0; ii < dev->interface_count; ++ii) {
            InterfaceRecord& iface = dev->interfaces[ii];
            if (iface.inventory_id != inventory_id) {
                continue;
            }
            if (iface.driver != nullptr || iface.iud_claimed) {
                return sx::negative_error(SX_EBUSY);
            }
            iface.iud_claimed = true;
            memset(iface.iud_driver, 0, sizeof(iface.iud_driver));
            size_t len = 0;
            while (len + 1 < sizeof(iface.iud_driver) && driver_name[len] != '\0') {
                iface.iud_driver[len] = driver_name[len];
                ++len;
            }
            out.device_index = static_cast<uint32_t>(di);
            out.generation = dev->generation;
            out.interface_slot = ii;
            out.interface_number = iface.number;
            out.configured_ep_mask = 0;
            out.active = true;
            inventory::changed();
            return 0;
        }
    }
    return sx::negative_error(SX_ENOENT);
}

void release_interface(Claim& claim) {
    if (!claim.active) {
        return;
    }
    Device* dev = resolve_claim(claim);
    if (dev != nullptr) {
        InterfaceRecord& iface = dev->interfaces[claim.interface_slot];
        iface.iud_claimed = false;
        memset(iface.iud_driver, 0, sizeof(iface.iud_driver));
        inventory::changed();
    }
    claim = {};
}

int get_info(const Claim& claim, sxn_device_usb_info& out) {
    out = {};
    Device* dev = resolve_claim(claim);
    if (dev == nullptr) {
        return sx::negative_error(SX_ENODEV);
    }
    const InterfaceRecord& iface = dev->interfaces[claim.interface_slot];
    out.vendor_id = dev->descriptor.vendor_id;
    out.product_id = dev->descriptor.product_id;
    out.bcd_device = dev->descriptor.device_version;
    out.speed = static_cast<uint8_t>(dev->speed);
    out.interface_number = iface.number;
    out.interface_class = iface.interface_class;
    out.interface_subclass = iface.interface_subclass;
    out.interface_protocol = iface.interface_protocol;

    EndpointDescriptor eps[SXN_USB_MAX_ENDPOINTS] = {};
    const uint8_t count = collect_interface_endpoints(*dev, iface.number, eps, SXN_USB_MAX_ENDPOINTS);
    out.endpoint_count = count;
    for (uint8_t i = 0; i < count; ++i) {
        out.endpoints[i].address = eps[i].address;
        out.endpoints[i].attributes = eps[i].attributes;
        out.endpoints[i].max_packet_size = eps[i].max_packet_size;
        out.endpoints[i].interval = eps[i].interval;
    }
    return 0;
}

int control_transfer(Claim& claim, uint8_t request_type, uint8_t request, uint16_t value,
    uint16_t index, void* data, uint16_t length, uint32_t& actual) {
    actual = 0;
    if (length > kMaxControlBytes) {
        return sx::negative_error(SX_EINVAL);
    }
    Device* dev = resolve_claim(claim);
    if (dev == nullptr) {
        return sx::negative_error(SX_ENODEV);
    }
    // Scope control requests strictly to the claimed interface or one of its
    // endpoints so a USB IUD on a composite device cannot issue device-wide
    // requests (SET_ADDRESS, SET_CONFIGURATION) or touch another interface.
    uint8_t ep_addrs[SXN_USB_MAX_ENDPOINTS] = {};
    const uint8_t ep_count = collect_interface_endpoint_addrs(*dev, claim.interface_number, ep_addrs, SXN_USB_MAX_ENDPOINTS);
    if (!control_request_allowed(claim.interface_number, ep_addrs, ep_count, request_type, index)) {
        return sx::negative_error(SX_EPERM);
    }
    SetupPacket setup = {};
    setup.request_type = request_type;
    setup.request = request;
    setup.value = value;
    setup.index = index;
    setup.length = length;
    const int st = hc::control(*dev, setup, data, &actual);
    return usb_status_to_sx(st);
}

int bulk_transfer(Claim& claim, uint8_t endpoint, void* data, uint32_t length,
    uint32_t& actual, uint32_t timeout_ms) {
    actual = 0;
    if (length > hc::kMaxBulkBytes) {
        return sx::negative_error(SX_EINVAL);
    }
    Device* dev = resolve_claim(claim);
    if (dev == nullptr) {
        return sx::negative_error(SX_ENODEV);
    }
    EndpointDescriptor ep = {};
    uint8_t ep_idx = 0;
    if (!find_endpoint(*dev, claim.interface_number, endpoint, kTransferBulk, ep, ep_idx)) {
        return sx::negative_error(SX_ENOENT);
    }
    if ((claim.configured_ep_mask & (1u << ep_idx)) == 0) {
        if (!hc::add_endpoint(*dev, ep)) {
            return sx::negative_error(SX_EIO);
        }
        claim.configured_ep_mask |= (1u << ep_idx);
    }
    if (timeout_ms == 0 || timeout_ms > kMaxTimeoutMs) {
        timeout_ms = kMaxTimeoutMs;
    }
    const int st = hc::bulk(*dev, endpoint, data, length, &actual, timeout_ms);
    return usb_status_to_sx(st);
}

int interrupt_transfer(Claim& claim, uint8_t endpoint, void* data, uint32_t length,
    uint32_t& actual, uint32_t timeout_ms) {
    actual = 0;
    if (length == 0 || length > kMaxInterruptBytes || (endpoint & 0x80u) == 0) {
        return sx::negative_error(SX_EINVAL);
    }
    Device* dev = resolve_claim(claim);
    if (dev == nullptr) {
        return sx::negative_error(SX_ENODEV);
    }
    EndpointDescriptor ep = {};
    uint8_t ep_idx = 0;
    if (!find_endpoint(*dev, claim.interface_number, endpoint, kTransferInterrupt, ep, ep_idx)) {
        return sx::negative_error(SX_ENOENT);
    }
    if ((claim.configured_ep_mask & (1u << ep_idx)) == 0) {
        if (!hc::add_endpoint(*dev, ep)) {
            return sx::negative_error(SX_EIO);
        }
        claim.configured_ep_mask |= (1u << ep_idx);
    }
    if (timeout_ms == 0 || timeout_ms > kMaxTimeoutMs) {
        timeout_ms = kMaxTimeoutMs;
    }
    InterruptSlot* slot = g_int_slots.acquire(reinterpret_cast<uintptr_t>(dev), dev->generation,
        endpoint, static_cast<uint8_t*>(data), length);
    if (slot == nullptr) {
        return sx::negative_error(SX_EBUSY);
    }
    if (!hc::submit_interrupt(*dev, endpoint, static_cast<uint16_t>(length), &sync_interrupt_cb)) {
        g_int_slots.release(slot);
        return sx::negative_error(SX_EIO);
    }
    const uint64_t deadline = timer::monotonic_ms() + timeout_ms;
    while (!slot->done) {
        hc::poll();
        if (slot->done) {
            break;
        }
        Device* current = resolve_claim(claim);
        if (current == nullptr) {
            g_int_slots.release(slot);
            return sx::negative_error(SX_ENODEV);
        }
        if (timer::monotonic_ms() > deadline) {
            // Cancel/reset the endpoint in the HC before releasing the slot so
            // no stale completion callback can fire later.
            (void)hc::reset_endpoint(*current, endpoint);
            g_int_slots.release(slot);
            return sx::negative_error(SX_ETIMEDOUT);
        }
        // Release the kernel lock while waiting for the next tick/IRQ instead
        // of busy-spinning under the BKL.
        smp::wait_for_interrupt();
    }
    const int status = slot->status;
    actual = slot->actual;
    g_int_slots.release(slot);
    return usb_status_to_sx(status);
}

int clear_halt(Claim& claim, uint8_t endpoint) {
    Device* dev = resolve_claim(claim);
    if (dev == nullptr) {
        return sx::negative_error(SX_ENODEV);
    }
    uint8_t ep_addrs[SXN_USB_MAX_ENDPOINTS] = {};
    const uint8_t ep_count = collect_interface_endpoint_addrs(*dev, claim.interface_number, ep_addrs, SXN_USB_MAX_ENDPOINTS);
    if (!endpoint_allowed(ep_addrs, ep_count, endpoint)) {
        return sx::negative_error(SX_EPERM);
    }
    (void)hc::reset_endpoint(*dev, endpoint);
    return usb_status_to_sx(usb::clear_halt(*dev, endpoint));
}

} // namespace usb::client
