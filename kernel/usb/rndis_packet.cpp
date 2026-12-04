// Packet format and encapsulation adapted from OpenBSD if_urndis.c (1.75).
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

#include "rndis_packet.hpp"

#include "kernel/string.hpp"

namespace usb::rndis {

uint32_t read_le32(const uint8_t* bytes) {
    return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
        (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
}

void write_le32(uint8_t* bytes, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        bytes[i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

PacketResult next_packet(const uint8_t*& data, size_t& remaining, const uint8_t*& frame, size_t& length) {
    constexpr uint32_t kPacketMessage = 1;
    constexpr size_t kOffsetBase = 8;
    if (remaining == 0 || (remaining == 1 && data[0] == 0)) {
        return PacketResult::end;
    }
    if (remaining < kPacketHeader || read_le32(data) != kPacketMessage) {
        return PacketResult::invalid;
    }
    const size_t message_size = read_le32(data + 4);
    const size_t offset = read_le32(data + 8);
    length = read_le32(data + 12);
    if (message_size < kPacketHeader || message_size > remaining || offset < kPacketHeader - kOffsetBase ||
        offset > message_size - kOffsetBase || length < kMinFrame || length > kMaxFrame ||
        length > message_size - kOffsetBase - offset) {
        return PacketResult::invalid;
    }
    frame = data + kOffsetBase + offset;
    data += message_size;
    remaining -= message_size;
    return PacketResult::frame;
}

size_t encode_packet(uint8_t* data, size_t capacity, const void* frame, size_t length) {
    if (length < kMinFrame || length > kMaxFrame || capacity < kPacketHeader + length) {
        return 0;
    }
    memset(data, 0, kPacketHeader);
    write_le32(data, 1);
    write_le32(data + 4, static_cast<uint32_t>(kPacketHeader + length));
    write_le32(data + 8, kPacketHeader - 8);
    write_le32(data + 12, static_cast<uint32_t>(length));
    memcpy(data + kPacketHeader, frame, length);
    return kPacketHeader + length;
}

} // namespace usb::rndis
