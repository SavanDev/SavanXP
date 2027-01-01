#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/dhcp.hpp"
#include "../../kernel/usb/rndis_packet.hpp"

namespace {

void check(bool passed, const char* what) {
    if (!passed) {
        std::fprintf(stderr, "rndis-network-test: FAIL: %s\n", what);
        std::exit(1);
    }
}

void packets() {
    using namespace usb::rndis;
    const uint8_t ethernet[60] = {0xa1, 0xb2, 0xc3};
    uint8_t transfer[2 * (sizeof(ethernet) + kPacketHeader) + 1] = {};
    const size_t first = encode_packet(transfer, sizeof(transfer), ethernet, sizeof(ethernet));
    const size_t second = encode_packet(transfer + first, sizeof(transfer) - first, ethernet, sizeof(ethernet));
    check(first == kPacketHeader + sizeof(ethernet) && second == first, "encode two RNDIS frames");
    const uint8_t* data = transfer;
    const uint8_t* frame = nullptr;
    size_t remaining = sizeof(transfer);
    size_t length = 0;
    for (unsigned packet = 0; packet < 2; ++packet) {
        check(next_packet(data, remaining, frame, length) == PacketResult::frame &&
            length == sizeof(ethernet) && std::memcmp(frame, ethernet, length) == 0, "decode each Ethernet frame");
    }
    check(next_packet(data, remaining, frame, length) == PacketResult::end, "accept trailing USB pad");
    data = transfer;
    remaining = first - 1;
    check(next_packet(data, remaining, frame, length) == PacketResult::invalid, "reject truncated USB data");
    remaining = sizeof(transfer);
    write_le32(transfer + 8, UINT32_MAX);
    check(next_packet(data, remaining, frame, length) == PacketResult::invalid, "reject invalid data offset");
    write_le32(transfer + 8, kPacketHeader - 8);
    write_le32(transfer + 12, UINT32_MAX);
    check(next_packet(data, remaining, frame, length) == PacketResult::invalid, "reject invalid frame length");
    check(encode_packet(transfer, kPacketHeader, ethernet, sizeof(ethernet)) == 0, "reject small output buffer");
}

void leases() {
    constexpr uint32_t kXid = 0x12345678;
    const uint8_t mac[] = {2, 0x11, 0x22, 0x33, 0x44, 0x55};
    const dhcp::Lease tether = {0xc0a82a04, 0xc0a82a01, 0xffffff00, 0xc0a82a01, 0x08080808, 3600};
    uint8_t wire[dhcp::kRequestSize];
    dhcp::encode(wire, kXid, mac, tether, dhcp::Type::request, false);
    check(wire[0] == 1 && wire[10] == 0x80 && wire[243] == 50 && wire[245] == 192 &&
        wire[248] == 4 && wire[249] == 54 && wire[254] == 1, "encode selected lease and server");
    // Option 61 (Client Identifier) sits immediately after Option 55 (6 bytes at offset 255) and before End (255).
    check(wire[261] == 61 && wire[262] == 7 && wire[263] == 1 &&
        std::memcmp(wire + 264, mac, 6) == 0 && wire[270] == 255, "encode client identifier option 61");

    // BOOTREPLY header and options for a tethered network.
    wire[0] = 2;
    wire[16] = 192;
    wire[17] = 168;
    wire[18] = 42;
    wire[19] = 4;
    const uint8_t options[] = {
        53, 1, 5, 54, 4, 192, 168, 42, 1, 0,
        1, 4, 255, 255, 255, 0, 3, 4, 192, 168, 42, 1,
        6, 8, 8, 8, 8, 8, 1, 1, 1, 1, 51, 4, 0, 0, 14, 16, 255,
    };
    std::memcpy(wire + 240, options, sizeof(options));
    dhcp::Reply reply;
    const size_t length = 240 + sizeof(options);
    check(dhcp::decode(wire, length, kXid, mac, reply) && reply.type == dhcp::Type::ack &&
        reply.lease.address == tether.address && reply.lease.server == tether.server &&
        reply.lease.mask == tether.mask && reply.lease.gateway == tether.gateway &&
        reply.lease.dns == tether.dns && reply.lease.seconds == tether.seconds, "decode IPv4 configuration");
    check(!dhcp::decode(wire, length - 2, kXid, mac, reply), "reject truncated options");
    check(!dhcp::decode(wire, length, kXid + 1, mac, reply), "reject another transaction");
    wire[28] ^= 1;
    check(!dhcp::decode(wire, length, kXid, mac, reply), "reject another MAC");
    wire[28] ^= 1;

    // Fallback to siaddr when Option 54 is omitted.
    const uint8_t options_no_srv[] = {
        53, 1, 5, 1, 4, 255, 255, 255, 0, 255,
    };
    std::memset(wire + 240, 0, 60);
    std::memcpy(wire + 240, options_no_srv, sizeof(options_no_srv));
    std::memset(wire + 20, 0, 4);
    check(!dhcp::decode(wire, 240 + sizeof(options_no_srv), kXid, mac, reply),
        "reject reply with neither option 54 nor siaddr");
    wire[20] = 192;
    wire[21] = 168;
    wire[22] = 42;
    wire[23] = 1;
    check(dhcp::decode(wire, 240 + sizeof(options_no_srv), kXid, mac, reply) &&
        reply.type == dhcp::Type::ack && reply.lease.server == tether.server,
        "accept siaddr fallback when option 54 is absent");
}

} // namespace

int main() {
    packets();
    leases();
    std::puts("rndis-network-test: PASS");
}
