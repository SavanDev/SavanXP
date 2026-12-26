#pragma once

#include <stddef.h>
#include <stdint.h>

// Pure scoping and synchronous interrupt-transfer slot rules for USB IUDs
// (F4 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md). Compiled identically
// by the kernel (kernel/usb/usb_client.cpp) and host tests.
namespace usb::client {

constexpr size_t kMaxSyncInterrupts = 8;

// Returns true iff `endpoint` is in the claimed interface's endpoint list.
bool endpoint_allowed(const uint8_t* endpoints, uint8_t endpoint_count, uint8_t endpoint);

// Returns true iff a USB control request's bmRequestType recipient and wIndex
// are scoped strictly to `claim_interface` or one of its `endpoints`.
// Device-wide requests (SET_ADDRESS, SET_CONFIGURATION), foreign interfaces,
// foreign endpoints and RECIPIENT_OTHER are refused.
bool control_request_allowed(uint8_t claim_interface, const uint8_t* endpoints, uint8_t endpoint_count,
    uint8_t request_type, uint16_t index);

struct InterruptSlot {
    bool active;
    bool done;
    uintptr_t device_key;
    uint32_t generation;
    uint8_t endpoint;
    int status;
    uint32_t actual;
    uint8_t* dest;
    uint32_t capacity;
};

class InterruptSlotTable {
public:
    void reset();

    // Reserves a free slot for one in-flight synchronous interrupt transfer.
    // Returns nullptr when all kMaxSyncInterrupts slots are active.
    InterruptSlot* acquire(uintptr_t device_key, uint32_t generation, uint8_t endpoint,
        uint8_t* dest, uint32_t capacity);

    // Delivers a completion matching (device_key, generation, endpoint) to an
    // active, incomplete slot. Copies payload bytes only when status == ok_status.
    // Returns true if a waiting slot consumed the completion.
    bool complete(uintptr_t device_key, uint32_t generation, uint8_t endpoint,
        int status, int ok_status, const uint8_t* data, uint32_t length);

    // Releases a slot (on normal completion, disconnect or timeout after reset).
    void release(InterruptSlot* slot);

    size_t active_count() const;

private:
    InterruptSlot slots_[kMaxSyncInterrupts] = {};
};

} // namespace usb::client
