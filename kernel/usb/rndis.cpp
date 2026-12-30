// RNDIS USB class driver adapted from OpenBSD if_urndis.c (1.75) and rndis.h (1.3).
/*
 * Copyright (c) 2010 Jonathan Armani <armani@openbsd.org>
 * Copyright (c) 2010 Fabien Romano <fabien@openbsd.org>
 * Copyright (c) 2010 Michael Knudsen <mk@openbsd.org>
 * All rights reserved.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "usb_internal.hpp"
#include "rndis_packet.hpp"

#include "abi/savanxp_abi.h"
#include "kernel/console.hpp"
#include "kernel/net.hpp"
#include "kernel/nic.hpp"
#include "kernel/string.hpp"
#include "kernel/usb.hpp"

namespace usb {
namespace {

constexpr uint8_t kSendEncapsulatedCommand = 0;
constexpr uint8_t kGetEncapsulatedResponse = 1;
constexpr uint32_t kInitialize = 2;
constexpr uint32_t kQuery = 4;
constexpr uint32_t kSet = 5;
constexpr uint32_t kComplete = 0x80000000;
constexpr uint32_t kPermanentAddress = 0x01010101;
constexpr uint32_t kCurrentPacketFilter = 0x0001010e;
constexpr uint32_t kDirectedAndBroadcast = 0x00000009;

struct BulkEndpoint {
    EndpointDescriptor descriptor;
    uint8_t burst;
};

struct InterfacePair {
    uint8_t data_interface;
    uint8_t alternate;
    BulkEndpoint in;
    BulkEndpoint out;
};

struct Link {
    Device* device;
    uint16_t max_tx;
    uint16_t out_packet;
    uint8_t in;
    uint8_t out;
    uint8_t data_interface;
    uint8_t mac[6];
    bool up;
    bool rx_pending;
    bool tx_pending;
    bool rx_stalled;
    bool tx_stalled;
    const uint8_t* rx_data;
    size_t rx_remaining;
    nic::Stats stats;
};

Link g_link = {};
nic::Events g_events = {};
uint32_t g_request_id = 0;

bool matches(const InterfaceDescriptor& interface) {
    constexpr uint8_t kControlClasses[][3] = {
        {0x02, 0x02, 0xff}, {0xe0, 0x01, 0x03}, {0xef, 0x01, 0x01}, {0xef, 0x04, 0x01},
    };
    for (const auto& signature : kControlClasses) {
        if (interface.interface_class == signature[0] && interface.interface_subclass == signature[1] &&
            interface.interface_protocol == signature[2]) {
            return true;
        }
    }
    return false;
}

bool valid_descriptor(const uint8_t* bytes, size_t left) {
    return left >= 2 && bytes[0] >= 2 && bytes[0] <= left;
}

bool find_data_interface(const Device& device, uint8_t control, const uint8_t* extra, size_t extra_size,
    InterfacePair& pair) {
    // The CDC Union associates the control interface with its data interface.
    // QEMU's CDC ACM variant omits it, with data immediately after control.
    int data_interface = static_cast<int>(control) + 1;
    while (valid_descriptor(extra, extra_size)) {
        if (extra[0] >= 5 && extra[1] == 0x24 && extra[2] == 6 && extra[3] == control) {
            data_interface = extra[4];
            break;
        }
        extra_size -= extra[0];
        extra += extra[0];
    }
    if (data_interface == control) {
        return false;
    }

    const uint8_t* bytes = device.configuration;
    size_t remaining = device.configuration_length;
    bool candidate = false;
    while (valid_descriptor(bytes, remaining)) {
        const size_t size = bytes[0];
        if (bytes[1] == kDescriptorInterface) {
            candidate = size >= sizeof(InterfaceDescriptor) && bytes[2] == data_interface && bytes[5] == 0x0a;
            pair = {};
            if (candidate) {
                pair.data_interface = bytes[2];
                pair.alternate = bytes[3];
            }
        } else if (candidate && bytes[1] == kDescriptorEndpoint && size >= sizeof(EndpointDescriptor) &&
            (bytes[3] & 3) == kTransferBulk && (bytes[2] & 0x70) == 0 && (bytes[2] & 0x0f) != 0) {
            auto& endpoint = (bytes[2] & 0x80) != 0 ? pair.in : pair.out;
            memcpy(&endpoint.descriptor, bytes, sizeof(EndpointDescriptor));
            if ((endpoint.descriptor.max_packet_size & 0x7ff) == 0) {
                return false;
            }
            if (device.speed >= Speed::super && remaining - size >= 6 && bytes[size] == 6 &&
                bytes[size + 1] == kDescriptorSsEndpointCompanion) {
                endpoint.burst = bytes[size + 2];
            }
            if (pair.in.descriptor.address && pair.out.descriptor.address) {
                return true;
            }
        }
        remaining -= size;
        bytes += size;
    }
    return false;
}

// Responses may include asynchronous status indications before the completion.
size_t command(Device& device, uint8_t interface, uint8_t* request, uint16_t length, uint8_t (&response)[1024]) {
    const uint32_t type = rndis::read_le32(request);
    const uint32_t id = ++g_request_id;
    rndis::write_le32(request + 4, length);
    rndis::write_le32(request + 8, id);
    const uint8_t recipient = kRequestClass | kRequestToInterface;
    const SetupPacket send = {recipient, kSendEncapsulatedCommand, 0, interface, length};
    if (hc::control(device, send, request) != status_ok) {
        return 0;
    }
    const SetupPacket get = {uint8_t(kRequestIn | recipient), kGetEncapsulatedResponse, 0, interface, sizeof(response)};
    for (unsigned attempt = 0; attempt < 5; ++attempt) {
        uint32_t actual = 0;
        if (hc::control(device, get, response, &actual) != status_ok) {
            return 0;
        }
        if (actual < 16 || rndis::read_le32(response) != (type | kComplete) ||
            rndis::read_le32(response + 8) != id) {
            continue;
        }
        const size_t size = rndis::read_le32(response + 4);
        return size >= 16 && size <= actual && rndis::read_le32(response + 12) == 0 ? size : 0;
    }
    return 0;
}

bool initialize_link(Device& device, uint8_t control, Link& link) {
    uint8_t response[1024];
    uint8_t init[24] = {};
    rndis::write_le32(init, kInitialize);
    rndis::write_le32(init + 12, 1);
    rndis::write_le32(init + 20, hc::kAsyncBulkCapacity);
    if (command(device, control, init, sizeof(init), response) < 52 ||
        rndis::read_le32(response + 24) != 1 || rndis::read_le32(response + 28) != 0) {
        return false;
    }
    const uint32_t max_tx = rndis::read_le32(response + 36);
    if (max_tx < rndis::kPacketHeader + rndis::kMaxFrame) {
        return false;
    }
    link.max_tx = max_tx < hc::kAsyncBulkCapacity ? max_tx : hc::kAsyncBulkCapacity;

    uint8_t query[28] = {};
    rndis::write_le32(query, kQuery);
    rndis::write_le32(query + 12, kPermanentAddress);
    const size_t size = command(device, control, query, sizeof(query), response);
    if (size < 24 || rndis::read_le32(response + 16) != sizeof(link.mac)) {
        return false;
    }
    const size_t offset = rndis::read_le32(response + 20);
    if (offset < 16 || size < 8 + sizeof(link.mac) || offset > size - 8 - sizeof(link.mac)) {
        return false;
    }
    memcpy(link.mac, response + 8 + offset, sizeof(link.mac));
    constexpr uint8_t kZeroMac[6] = {};
    if ((link.mac[0] & 1) != 0 || memcmp(link.mac, kZeroMac, sizeof(link.mac)) == 0) {
        return false;
    }

    uint8_t filter[32] = {};
    rndis::write_le32(filter, kSet);
    rndis::write_le32(filter + 12, kCurrentPacketFilter);
    rndis::write_le32(filter + 16, 4);
    rndis::write_le32(filter + 20, 20);
    rndis::write_le32(filter + 28, kDirectedAndBroadcast);
    return command(device, control, filter, sizeof(filter), response) >= 16;
}

bool probe(Device& device, const InterfaceDescriptor& interface, const uint8_t* extra, size_t extra_size) {
    if (g_link.device == &device) {
        return interface.interface_number == g_link.data_interface;
    }
    if (g_link.device != nullptr || !matches(interface) || !hc::supports_async_bulk(device)) {
        return false;
    }
    InterfacePair pair = {};
    if (!find_data_interface(device, interface.interface_number, extra, extra_size, pair)) {
        return false;
    }
    if (pair.alternate != 0) {
        const SetupPacket setup = {kRequestToInterface, kRequestSetInterface, pair.alternate, pair.data_interface, 0};
        if (hc::control(device, setup, nullptr) != status_ok) {
            return false;
        }
    }
    Link link = {};
    if (!initialize_link(device, interface.interface_number, link) ||
        !hc::add_async_bulk(device, pair.in.descriptor, pair.in.burst) ||
        !hc::add_async_bulk(device, pair.out.descriptor, pair.out.burst)) {
        console::printf("rndis: initialization failed\n");
        return false;
    }

    link.device = &device;
    link.data_interface = pair.data_interface;
    link.in = pair.in.descriptor.address;
    link.out = pair.out.descriptor.address;
    link.out_packet = pair.out.descriptor.max_packet_size & 0x7ff;
    g_link = link;
    if (nic::bind_if_unassigned(rndis_nic_driver())) {
        net::interface_lost();
        console::printf("nic: driver 'rndis'\n");
    }
    return true;
}

void detach(Device& device) {
    if (g_link.device == &device) {
        g_link = {};
        if (nic::bound_driver() == &rndis_nic_driver()) {
            net::interface_lost();
        }
    }
}

void received(Device& device, uint8_t, int status, const uint8_t* data, uint32_t length) {
    if (g_link.device != &device) {
        return;
    }
    g_link.rx_pending = false;
    if (status != status_ok) {
        g_link.rx_stalled = true;
        ++g_link.stats.rx_errors;
        return;
    }
    g_link.rx_data = data;
    g_link.rx_remaining = length;
}

void sent(Device& device, uint8_t, int status, const uint8_t*, uint32_t) {
    if (g_link.device == &device) {
        g_link.tx_pending = false;
        if (status != status_ok) {
            g_link.tx_stalled = true;
            ++g_link.stats.tx_errors;
        }
    }
}

bool recover(Device& device, uint8_t endpoint, bool& stalled) {
    if (!stalled) {
        return false;
    }
    stalled = !hc::reset_endpoint(device, endpoint) || clear_halt(device, endpoint) != status_ok;
    return !stalled;
}

bool service() {
    if (!g_link.up) {
        return false;
    }
    const bool rx = recover(*g_link.device, g_link.in, g_link.rx_stalled);
    const bool tx = recover(*g_link.device, g_link.out, g_link.tx_stalled);
    return rx || tx;
}

void poll_receive() {
    // While a stick's read owns the controllers its wait may complete our
    // transfers; what arrived is taken next time.
    if (!g_link.up || storage_reading_unlocked()) {
        return;
    }
    for (unsigned budget = 0; budget < 16 && g_link.rx_remaining; ++budget) {
        const uint8_t* frame = nullptr;
        size_t length = 0;
        const auto result = rndis::next_packet(g_link.rx_data, g_link.rx_remaining, frame, length);
        if (result != rndis::PacketResult::frame) {
            if (result == rndis::PacketResult::invalid) {
                ++g_link.stats.rx_errors;
            }
            g_link.rx_remaining = 0;
            break;
        }
        ++g_link.stats.rx_frames;
        if (g_events.frame != nullptr) {
            g_events.frame(frame, length);
        }
    }
    if (!g_link.rx_pending && !g_link.rx_stalled && g_link.rx_remaining == 0) {
        g_link.rx_pending = hc::submit_bulk(*g_link.device, g_link.in, nullptr, hc::kAsyncBulkCapacity, &received);
    }
}

bool transmit(const void* frame, size_t length) {
    if (!g_link.up || g_link.tx_pending || g_link.tx_stalled || storage_reading_unlocked()) {
        return false;
    }
    uint8_t packet[rndis::kPacketHeader + rndis::kMaxFrame + 1];
    size_t bytes = rndis::encode_packet(packet, sizeof(packet), frame, length);
    if (bytes == 0 || bytes > g_link.max_tx) {
        return false;
    }
    // A short last USB packet delimits the transfer, including when the
    // encoded size is an exact multiple of wMaxPacketSize.
    if (bytes % g_link.out_packet == 0) {
        if (bytes == g_link.max_tx) {
            return false;
        }
        packet[bytes++] = 0;
    }
    if (!hc::submit_bulk(*g_link.device, g_link.out, packet, bytes, &sent)) {
        return false;
    }
    g_link.tx_pending = true;
    ++g_link.stats.tx_frames;
    return true;
}

bool present() { return g_link.device != nullptr; }
bool is_up() { return g_link.up; }
const uint8_t* mac_address() { return g_link.mac; }
void attach(const nic::Events& events) { g_events = events; }
void get_stats(nic::Stats& stats) { stats = g_link.stats; }

int prepare() {
    if (!present()) {
        return -SAVANXP_ENODEV;
    }
    g_link.up = true;
    return 0;
}

bool bring_up() { return prepare() == 0; }

const nic::Nic kNic = {
    &attach, &bring_up, &is_up, &mac_address, &transmit, &poll_receive, &get_stats, &prepare, nullptr, &present,
};
const nic::Nic& nic_of() { return kNic; }

const ClassDriver kClass = {"rndis", &probe, &detach, nullptr, &service};
const nic::Driver kDriver = {"rndis", 120, &present, &nic_of, true, true};

} // namespace

void register_rndis_driver() { register_class_driver(kClass); }
const nic::Driver& rndis_nic_driver() { return kDriver; }

} // namespace usb
