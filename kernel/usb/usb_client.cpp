// USB client API for IUDs (F4 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
// Allows claiming an unclaimed USB interface by inventory ID and submitting
// control, bulk, and interrupt transfers through the kernel host controller.

#include "kernel/usb.hpp"

#include "abi/savanxp_abi.h"
#include "arch/cpu.hpp"
#include "kernel/inventory.hpp"
#include "kernel/string.hpp"
#include "kernel/sx.hpp"
#include "kernel/timer.hpp"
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

int usb_status_to_sx(int status) {
    switch (status) {
    case status_ok: return 0;
    case status_timeout: return sx::negative_error(SX_ETIMEDOUT);
    case status_no_device: return sx::negative_error(SX_ENODEV);
    case status_stall: return sx::negative_error(SX_EIO);
    default: return sx::negative_error(SX_EIO);
    }
}

struct SyncInterruptState {
    bool active;
    bool done;
    int status;
    uint32_t actual;
    uint8_t* dest;
    uint32_t capacity;
};

SyncInterruptState g_sync_int = {};

void sync_interrupt_cb(Device&, uint8_t, int status, const uint8_t* data, uint32_t length) {
    if (!g_sync_int.active || g_sync_int.done) {
        return;
    }
    g_sync_int.status = status;
    if (status == status_ok && data != nullptr && g_sync_int.dest != nullptr) {
        const uint32_t copy = length < g_sync_int.capacity ? length : g_sync_int.capacity;
        memcpy(g_sync_int.dest, data, copy);
        g_sync_int.actual = copy;
    }
    g_sync_int.done = true;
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
    g_sync_int = {};
    g_sync_int.active = true;
    g_sync_int.dest = static_cast<uint8_t*>(data);
    g_sync_int.capacity = length;
    if (!hc::submit_interrupt(*dev, endpoint, static_cast<uint16_t>(length), &sync_interrupt_cb)) {
        g_sync_int.active = false;
        return sx::negative_error(SX_EIO);
    }
    const uint64_t deadline = timer::monotonic_ms() + timeout_ms;
    while (!g_sync_int.done) {
        hc::poll();
        if (g_sync_int.done) {
            break;
        }
        if (timer::monotonic_ms() > deadline) {
            g_sync_int.active = false;
            return sx::negative_error(SX_ETIMEDOUT);
        }
        arch::cpu_relax();
    }
    g_sync_int.active = false;
    actual = g_sync_int.actual;
    return usb_status_to_sx(g_sync_int.status);
}

int clear_halt(Claim& claim, uint8_t endpoint) {
    Device* dev = resolve_claim(claim);
    if (dev == nullptr) {
        return sx::negative_error(SX_ENODEV);
    }
    (void)hc::reset_endpoint(*dev, endpoint);
    return usb_status_to_sx(usb::clear_halt(*dev, endpoint));
}

} // namespace usb::client
