#include "kernel/usb_client_rules.hpp"

namespace usb::client {

namespace {

constexpr uint8_t kRecipientMask = 0x1fu;
constexpr uint8_t kRecipientInterface = 1u;
constexpr uint8_t kRecipientEndpoint = 2u;

} // namespace

bool endpoint_allowed(const uint8_t* endpoints, uint8_t endpoint_count, uint8_t endpoint) {
    if (endpoints == nullptr || endpoint_count == 0) {
        return false;
    }
    for (uint8_t i = 0; i < endpoint_count; ++i) {
        if (endpoints[i] == endpoint) {
            return true;
        }
    }
    return false;
}

bool control_request_allowed(uint8_t claim_interface, const uint8_t* endpoints, uint8_t endpoint_count,
    uint8_t request_type, uint16_t index) {
    const uint8_t recipient = request_type & kRecipientMask;
    if (recipient == kRecipientInterface) {
        return (index & 0xffu) == claim_interface;
    }
    if (recipient == kRecipientEndpoint) {
        return endpoint_allowed(endpoints, endpoint_count, static_cast<uint8_t>(index & 0xffu));
    }
    return false;
}

void InterruptSlotTable::reset() {
    for (InterruptSlot& slot : slots_) {
        slot = {};
    }
}

InterruptSlot* InterruptSlotTable::acquire(uintptr_t device_key, uint32_t generation, uint8_t endpoint,
    uint8_t* dest, uint32_t capacity) {
    if (device_key == 0 || endpoint == 0) {
        return nullptr;
    }
    for (InterruptSlot& slot : slots_) {
        if (!slot.active) {
            slot = {};
            slot.active = true;
            slot.device_key = device_key;
            slot.generation = generation;
            slot.endpoint = endpoint;
            slot.dest = dest;
            slot.capacity = capacity;
            return &slot;
        }
    }
    return nullptr;
}

bool InterruptSlotTable::complete(uintptr_t device_key, uint32_t generation, uint8_t endpoint,
    int status, int ok_status, const uint8_t* data, uint32_t length) {
    for (InterruptSlot& slot : slots_) {
        if (!slot.active || slot.done) {
            continue;
        }
        if (slot.device_key != device_key || slot.generation != generation || slot.endpoint != endpoint) {
            continue;
        }
        slot.status = status;
        if (status == ok_status && data != nullptr && slot.dest != nullptr) {
            const uint32_t copy = length < slot.capacity ? length : slot.capacity;
            for (uint32_t i = 0; i < copy; ++i) {
                slot.dest[i] = data[i];
            }
            slot.actual = copy;
        }
        slot.done = true;
        return true;
    }
    return false;
}

void InterruptSlotTable::release(InterruptSlot* slot) {
    if (slot == nullptr) {
        return;
    }
    for (InterruptSlot& candidate : slots_) {
        if (&candidate == slot) {
            candidate = {};
            return;
        }
    }
}

size_t InterruptSlotTable::active_count() const {
    size_t count = 0;
    for (const InterruptSlot& slot : slots_) {
        if (slot.active) {
            ++count;
        }
    }
    return count;
}

} // namespace usb::client
