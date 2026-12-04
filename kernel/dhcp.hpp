#pragma once

#include <stddef.h>
#include <stdint.h>

namespace dhcp {

constexpr uint16_t kServerPort = 67;
constexpr uint16_t kClientPort = 68;
constexpr size_t kRequestSize = 300;

enum class Type : uint8_t { discover = 1, offer, request, decline, ack, nak };

struct Lease {
    uint32_t address;
    uint32_t server;
    uint32_t mask;
    uint32_t gateway;
    uint32_t dns;
    uint32_t seconds;
};

struct Reply {
    Type type;
    Lease lease;
};

void encode(uint8_t (&data)[kRequestSize], uint32_t transaction, const uint8_t* mac, const Lease& lease,
    Type type, bool renewing);
bool decode(const uint8_t* data, size_t length, uint32_t transaction, const uint8_t* mac, Reply& reply);

} // namespace dhcp
