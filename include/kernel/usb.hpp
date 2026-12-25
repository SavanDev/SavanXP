#pragma once

#include "abi/savanxp_native_abi.h"
#include "kernel/block.hpp"

namespace inventory {
struct Sink;
}
namespace lifecycle {
struct Subject;
}

// The USB stack (kernel/usb/): xHCI controllers, the devices on their ports,
// and the class drivers that turn them into keyboards, pointers and disks.
// Polled, like every driver here. See docs/roadmaps/done/USB_ROADMAP.md.
namespace nic { struct Driver; }

namespace usb {

const nic::Driver& rndis_nic_driver();

// Starts every xHCI controller and enumerates what is plugged in. Runs once
// at boot, after pci:: and before input and storage are probed.
void initialize();
// Registers USB keyboards and pointers with the input layer. Runs after the
// other input drivers, so that they all coexist (docs/kernel/INPUT.md).
void start_input();
// Whether any controller started.
bool ready();
// Drains the controllers' events and lets the class drivers act on them.
// Short work only: it runs from the timer tick.
void poll();
// The long work: devices plugged in or pulled out of a root port or a hub,
// and pulled sticks whose volumes can now be released. Runs where the disk
// writeback queue drains, when a core has nothing else to do. Returns
// whether it did something.
bool service();
// USB sticks as block devices (usb0, usb1...), below the system disk and the
// LiveCD's volume in the probe order.
const block::Driver& storage_driver();
// Every USB device present and its interfaces, as hardware inventory
// records, hubs before what hangs from them (docs/kernel/DEVICE_INVENTORY.md).
// Reads only what attach recorded: no transfer.
void describe(inventory::Sink& sink);

// Each host controller driver's start and stop, one controller at a time, for
// `lifecycle-selftest=uhci` and the others (docs/kernel/DRIVER_LIFECYCLE.md).
namespace uhci {
const lifecycle::Subject& lifecycle_subject();
}
namespace ohci {
const lifecycle::Subject& lifecycle_subject();
}
namespace ehci {
const lifecycle::Subject& lifecycle_subject();
}
namespace xhci {
const lifecycle::Subject& lifecycle_subject();
}

// USB client API for IUDs (F4 of DRIVER_FRAMEWORK_ROADMAP.md). Allows claiming
// an unclaimed USB interface by its inventory ID and submitting control, bulk,
// and interrupt transfers through the kernel host controller without touching
// host controller or class drivers.
namespace client {

struct Claim {
    uint32_t device_index = 0;
    uint32_t generation = 0;
    uint8_t interface_slot = 0;
    uint8_t interface_number = 0;
    uint32_t configured_ep_mask = 0;
    bool active = false;
};

int claim_interface(uint32_t inventory_id, const char* driver_name, Claim& out);
void release_interface(Claim& claim);
int get_info(const Claim& claim, sxn_device_usb_info& out);
int control_transfer(Claim& claim, uint8_t request_type, uint8_t request, uint16_t value,
    uint16_t index, void* data, uint16_t length, uint32_t& actual);
int bulk_transfer(Claim& claim, uint8_t endpoint, void* data, uint32_t length,
    uint32_t& actual, uint32_t timeout_ms);
int interrupt_transfer(Claim& claim, uint8_t endpoint, void* data, uint32_t length,
    uint32_t& actual, uint32_t timeout_ms);
int clear_halt(Claim& claim, uint8_t endpoint);

} // namespace client

} // namespace usb
