#include "dhcp.hpp"

#include "kernel/string.hpp"

namespace dhcp {
namespace {

constexpr uint32_t kCookie = 0x63825363;
constexpr size_t kOptions = 240;

uint32_t read_be32(const uint8_t* data) {
    return (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) | (uint32_t(data[2]) << 8) | data[3];
}

void write_be32(uint8_t* data, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        data[i] = static_cast<uint8_t>(value >> (24 - 8 * i));
    }
}

bool valid_reply(const Reply& reply) {
    return reply.lease.server != 0 &&
        (reply.type == Type::offer || reply.type == Type::ack || reply.type == Type::nak);
}

} // namespace

void encode(uint8_t (&data)[kRequestSize], uint32_t transaction, const uint8_t* mac, const Lease& lease,
    Type type, bool renewing) {
    memset(data, 0, sizeof(data));
    data[0] = 1; // BOOTREQUEST
    data[1] = 1; // Ethernet
    data[2] = 6;
    write_be32(data + 4, transaction);
    data[10] = 0x80; // Broadcast replies while the interface is being configured.
    if (renewing) {
        write_be32(data + 12, lease.address);
    }
    memcpy(data + 28, mac, 6);
    write_be32(data + 236, kCookie);
    uint8_t* options = data + kOptions;
    *options++ = 53;
    *options++ = 1;
    *options++ = static_cast<uint8_t>(type);
    if (type == Type::request && !renewing) {
        *options++ = 50;
        *options++ = 4;
        write_be32(options, lease.address);
        options += 4;
        *options++ = 54;
        *options++ = 4;
        write_be32(options, lease.server);
        options += 4;
    }
    constexpr uint8_t kParameters[] = {55, 4, 1, 3, 6, 51};
    memcpy(options, kParameters, sizeof(kParameters));
    options += sizeof(kParameters);
    *options++ = 61; // Client Identifier (hardware type 1 = Ethernet)
    *options++ = 7;
    *options++ = 1;
    memcpy(options, mac, 6);
    options += 6;
    *options++ = 255;
}

bool decode(const uint8_t* data, size_t length, uint32_t transaction, const uint8_t* mac, Reply& reply) {
    if (length <= kOptions || data[0] != 2 || data[1] != 1 || data[2] != 6 ||
        read_be32(data + 4) != transaction || memcmp(data + 28, mac, 6) != 0 ||
        read_be32(data + 236) != kCookie) {
        return false;
    }
    reply = {};
    reply.lease.address = read_be32(data + 16);
    const uint32_t siaddr = read_be32(data + 20);
    for (size_t offset = kOptions; offset < length;) {
        const uint8_t option = data[offset++];
        if (option == 0) {
            continue;
        }
        if (option == 255) {
            if (reply.lease.server == 0 && siaddr != 0) {
                reply.lease.server = siaddr;
            }
            return valid_reply(reply);
        }
        if (offset == length) {
            return false;
        }
        const size_t size = data[offset++];
        if (size > length - offset) {
            return false;
        }
        if (option == 53 && size == 1) {
            reply.type = static_cast<Type>(data[offset]);
        } else if (size >= 4) {
            switch (option) {
            case 1: reply.lease.mask = read_be32(data + offset); break;
            case 3: reply.lease.gateway = read_be32(data + offset); break;
            case 6: reply.lease.dns = read_be32(data + offset); break;
            case 51: reply.lease.seconds = read_be32(data + offset); break;
            case 54: reply.lease.server = read_be32(data + offset); break;
            default: break;
            }
        }
        offset += size;
    }
    if (reply.lease.server == 0 && siaddr != 0) {
        reply.lease.server = siaddr;
    }
    return valid_reply(reply);
}

} // namespace dhcp
