#pragma once

#include <stddef.h>
#include <stdint.h>

namespace usb::rndis {

constexpr size_t kPacketHeader = 44;
constexpr size_t kMinFrame = 14;
constexpr size_t kMaxFrame = 1514;

uint32_t read_le32(const uint8_t* bytes);
void write_le32(uint8_t* bytes, uint32_t value);

enum class PacketResult { frame, end, invalid };
PacketResult next_packet(const uint8_t*& data, size_t& remaining, const uint8_t*& frame, size_t& length);
size_t encode_packet(uint8_t* data, size_t capacity, const void* frame, size_t length);

} // namespace usb::rndis
