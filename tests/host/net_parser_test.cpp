// Host tests for kernel/net.cpp and kernel/dhcp.cpp over an in-memory fake NIC:
// adversarial Ethernet/ARP/IPv4/ICMP/UDP/TCP/DHCP parsing, TCP state machine
// with 32-bit sequence wraparound and out-of-order reassembly, out-of-sequence
// RST rejection, socket table exhaustion with zero-leak reclamation.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "abi/savanxp_abi.h"
#include "dhcp.hpp"
#include "kernel/credentials.hpp"
#include "kernel/device.hpp"
#include "kernel/net.hpp"
#include "kernel/nic.hpp"
#include "kernel/object.hpp"
#include "kernel/process.hpp"
#include "kernel/smp.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/timer.hpp"

namespace {

int g_checks = 0;
uint64_t g_now_ns = 1000000000ULL;
nic::Events g_nic_events = {};
std::vector<std::vector<uint8_t>> g_tx_frames;
uint8_t g_local_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
uint8_t g_peer_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x99};
constexpr uint32_t kLocalIp = 0x0a00020f; // 10.0.2.15
constexpr uint32_t kPeerIp = 0x0a000263;  // 10.0.2.99
bool g_driver_dhcp = false;

void check(bool ok, const char* why) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "net-parser-test: FAIL %s\n", why);
        std::exit(1);
    }
}

void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v & 0xff); }
void put32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);  p[3] = uint8_t(v & 0xff);
}
uint16_t get16(const uint8_t* p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }
uint32_t get32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

uint16_t ip_checksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2) sum += (uint32_t(data[i]) << 8) | data[i + 1];
    if (len & 1) sum += uint32_t(data[len - 1]) << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return uint16_t(~sum);
}

uint16_t l4_checksum(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t* data, size_t len) {
    uint8_t ph[12] = {};
    put32(ph, src);
    put32(ph + 4, dst);
    ph[9] = proto;
    put16(ph + 10, uint16_t(len));
    uint32_t sum = 0;
    for (size_t i = 0; i < 12; i += 2) sum += (uint32_t(ph[i]) << 8) | ph[i + 1];
    for (size_t i = 0; i + 1 < len; i += 2) sum += (uint32_t(data[i]) << 8) | data[i + 1];
    if (len & 1) sum += uint32_t(data[len - 1]) << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    uint16_t cs = uint16_t(~sum);
    return cs ? cs : 0xffff;
}

std::vector<uint8_t> make_arp_frame(uint16_t op, const uint8_t smac[6], uint32_t sip,
                                    const uint8_t tmac[6], uint32_t tip) {
    std::vector<uint8_t> f(14 + 28, 0);
    std::memcpy(f.data(), tmac, 6);
    std::memcpy(f.data() + 6, smac, 6);
    put16(f.data() + 12, 0x0806);
    put16(f.data() + 14, 1);
    put16(f.data() + 16, 0x0800);
    f[18] = 6;
    f[19] = 4;
    put16(f.data() + 20, op);
    std::memcpy(f.data() + 22, smac, 6);
    put32(f.data() + 28, sip);
    std::memcpy(f.data() + 32, tmac, 6);
    put32(f.data() + 38, tip);
    return f;
}

std::vector<uint8_t> make_ipv4_frame(uint8_t proto, uint32_t sip, uint32_t dip,
                                     const std::vector<uint8_t>& l4,
                                     uint16_t flags_frag = 0, uint8_t ver_ihl = 0x45,
                                     bool corrupt_csum = false) {
    std::vector<uint8_t> f(14 + 20 + l4.size(), 0);
    std::memcpy(f.data(), g_local_mac, 6);
    std::memcpy(f.data() + 6, g_peer_mac, 6);
    put16(f.data() + 12, 0x0800);
    f[14] = ver_ihl;
    put16(f.data() + 16, uint16_t(20 + l4.size()));
    put16(f.data() + 20, flags_frag);
    f[22] = 64;
    f[23] = proto;
    put32(f.data() + 26, sip);
    put32(f.data() + 30, dip);
    uint16_t cs = ip_checksum(f.data() + 14, 20);
    if (corrupt_csum) cs ^= 0xffff;
    put16(f.data() + 24, cs);
    if (!l4.empty()) std::memcpy(f.data() + 34, l4.data(), l4.size());
    return f;
}

std::vector<uint8_t> make_tcp_frame(uint32_t sip, uint16_t sport, uint32_t dip, uint16_t dport,
                                    uint32_t seq, uint32_t ack, uint8_t flags,
                                    const uint8_t* payload, size_t len, bool corrupt_csum = false) {
    std::vector<uint8_t> tcp(20 + len, 0);
    put16(tcp.data(), sport);
    put16(tcp.data() + 2, dport);
    put32(tcp.data() + 4, seq);
    put32(tcp.data() + 8, ack);
    tcp[12] = 0x50;
    tcp[13] = flags;
    put16(tcp.data() + 14, 8192);
    if (len != 0) std::memcpy(tcp.data() + 20, payload, len);
    uint16_t cs = l4_checksum(sip, dip, 6, tcp.data(), tcp.size());
    if (corrupt_csum) cs ^= 0x00ff;
    put16(tcp.data() + 16, cs);
    return make_ipv4_frame(6, sip, dip, tcp);
}

void inject(const std::vector<uint8_t>& frame) {
    net::ScopedNetLock guard;
    g_nic_events.frame(frame.data(), frame.size());
}

nic::Driver g_fake_driver = {"fake-nic", 1, nullptr, nullptr, false, false};

} // namespace

namespace arch {
bool g_lock_spin_pause = false;
uint64_t save_and_disable_interrupts() { return 0; }
void restore_interrupts(uint64_t) {}
} // namespace arch

namespace lock_rank {
void check_acquire(Rank) {}
void note_held(Rank) {}
void note_released(Rank) {}
void report_unheld(Rank, const char*) {}
void assert_held(Rank, const char*) {}
bool is_held_here(Rank) { return true; }
} // namespace lock_rank

namespace console {
void printf(const char*, ...) {}
void vprintf(const char*, va_list) {}
} // namespace console

namespace device {
bool register_node(const char*, Device*, bool, uint16_t) { return true; }
} // namespace device

namespace object {
IoObject* as_io(Header*) { return nullptr; }
EventObject* as_event(Header*) { return nullptr; }
void retain(Header*) {}
void release(Header*&) {}
void set_event(EventObject*) {}
} // namespace object

namespace process {
Process* current() { return nullptr; }
bool current_thread_must_stop() { return false; }
void notify_object_signal(object::Header*) {}
bool validate_user_range(uint64_t addr, size_t count, bool) { return addr != 0 || count == 0; }
bool copy_from_user(void* dst, uint64_t src, size_t count) {
    if (count == 0) return true;
    std::memcpy(dst, reinterpret_cast<const void*>(src), count);
    return true;
}
bool copy_to_user(uint64_t dst, const void* src, size_t count) {
    if (count == 0) return true;
    std::memcpy(reinterpret_cast<void*>(dst), src, count);
    return true;
}
} // namespace process

namespace smp {
void wait_for_interrupt() { g_now_ns += 1000000ULL; }
} // namespace smp

namespace timer {
uint64_t monotonic_ns() { return g_now_ns; }
} // namespace timer

namespace nic {
const Driver* bound_driver() {
    g_fake_driver.dhcp = g_driver_dhcp;
    return &g_fake_driver;
}
bool requires_kernel_lock() { return false; }
bool present() { return true; }
void attach(const Events& events) { g_nic_events = events; }
bool bring_up() { return true; }
int prepare() { return 0; }
bool is_up() { return true; }
const uint8_t* mac_address() { return g_local_mac; }
bool transmit(const void* frame, size_t length, const void*) {
    const auto* b = static_cast<const uint8_t*>(frame);
    g_tx_frames.emplace_back(b, b + length);
    return true;
}
void cancel_transmit(const void*) {}
void discard_transmit() {}
void poll_receive() {}
void poll_from_tick() {}
void get_stats(Stats& s) { s = {}; }
} // namespace nic

namespace {

void test_adversarial_parsing() {
    g_tx_frames.clear();
    // Ethernet too short / unknown type.
    for (size_t n : {size_t(0), size_t(1), size_t(13), size_t(14)}) {
        std::vector<uint8_t> short_f(n, 0);
        inject(short_f);
    }
    std::vector<uint8_t> unk(60, 0);
    put16(unk.data() + 12, 0x88b5);
    inject(unk);
    check(g_tx_frames.empty(), "short/unknown eth frames emit nothing");

    // Truncated ARP and wrong hw/proto sizes.
    inject(std::vector<uint8_t>(14 + 10, 0x08));
    auto bad_arp = make_arp_frame(1, g_peer_mac, kPeerIp, g_local_mac, kLocalIp);
    bad_arp[18] = 8;
    inject(bad_arp);
    check(g_tx_frames.empty(), "malformed ARP emits nothing");

    // Valid ARP request -> valid ARP reply with local MAC.
    uint8_t bcast[6] = {255, 255, 255, 255, 255, 255};
    inject(make_arp_frame(1, g_peer_mac, kPeerIp, bcast, kLocalIp));
    check(g_tx_frames.size() == 1 && get16(g_tx_frames[0].data() + 12) == 0x0806 &&
              get16(g_tx_frames[0].data() + 20) == 2 &&
              std::memcmp(g_tx_frames[0].data() + 22, g_local_mac, 6) == 0,
          "valid ARP request yields ARP reply");
    g_tx_frames.clear();

    // Malformed IPv4: short, wrong version, ihl < 5, total_len < hlen, bad csum, fragmented, wrong dst.
    inject(make_ipv4_frame(1, kPeerIp, kLocalIp, {}, 0, 0x65));          // version 6
    inject(make_ipv4_frame(1, kPeerIp, kLocalIp, {}, 0, 0x44));          // ihl 4
    inject(make_ipv4_frame(1, kPeerIp, kLocalIp, {}, 0, 0x45, true));    // bad checksum
    inject(make_ipv4_frame(1, kPeerIp, kLocalIp, {}, 0x2000));           // MF fragment
    inject(make_ipv4_frame(1, kPeerIp, 0x0a000201, {}));                 // wrong dst
    {
        auto f = make_ipv4_frame(1, kPeerIp, kLocalIp, {});
        put16(f.data() + 16, 12); // total_len < 20
        put16(f.data() + 24, 0);
        put16(f.data() + 24, ip_checksum(f.data() + 14, 20));
        inject(f);
    }
    check(g_tx_frames.empty(), "malformed IPv4 frames dropped");

    // ICMP: truncated, bad checksum, then valid Echo Request -> Echo Reply.
    inject(make_ipv4_frame(1, kPeerIp, kLocalIp, {8, 0, 0, 0}));
    std::vector<uint8_t> icmp = {8, 0, 0, 0, 0x12, 0x34, 0x00, 0x07, 'p', 'i', 'n', 'g'};
    inject(make_ipv4_frame(1, kPeerIp, kLocalIp, icmp)); // bad checksum
    check(g_tx_frames.empty(), "bad ICMP checksum dropped");
    put16(icmp.data() + 2, ip_checksum(icmp.data(), icmp.size()));
    inject(make_ipv4_frame(1, kPeerIp, kLocalIp, icmp));
    check(g_tx_frames.size() == 1 && g_tx_frames[0][34] == 0 &&
              get16(g_tx_frames[0].data() + 38) == 0x1234 &&
              get16(g_tx_frames[0].data() + 40) == 7 &&
              ip_checksum(g_tx_frames[0].data() + 34, icmp.size()) == 0,
          "valid ICMP Echo Request emits valid Echo Reply");
    g_tx_frames.clear();

    // UDP: malformed lengths/checksums dropped; valid checksum + checksum==0 delivered.
    net::Socket* udp = nullptr;
    check(net::create_socket(SAVANXP_AF_INET, SAVANXP_SOCK_DGRAM, SAVANXP_IPPROTO_UDP, udp) == 0,
          "create UDP socket");
    savanxp_sockaddr_in bind_addr = {0, 5000, 0};
    check(net::bind_ipv4(udp, bind_addr) == 0, "bind UDP socket");
    inject(make_ipv4_frame(17, kPeerIp, kLocalIp, {1, 2, 3})); // truncated
    {
        std::vector<uint8_t> u = {0x13, 0x88, 0x13, 0x88, 0x00, 0x04, 0x00, 0x00}; // len 4 < 8
        inject(make_ipv4_frame(17, kPeerIp, kLocalIp, u));
        std::vector<uint8_t> u2 = {0x13, 0x88, 0x13, 0x88, 0x00, 0x0c, 0xde, 0xad, 'h', 'i', '!', '!'};
        inject(make_ipv4_frame(17, kPeerIp, kLocalIp, u2)); // bad csum
    }
    check(!net::socket_can_read(udp), "malformed UDP packets not delivered");
    std::vector<uint8_t> good_udp = {0x04, 0xd2, 0x13, 0x88, 0x00, 0x0a, 0x00, 0x00, 'o', 'k'};
    inject(make_ipv4_frame(17, kPeerIp, kLocalIp, good_udp)); // checksum == 0 allowed in IPv4
    uint8_t rx[16] = {};
    savanxp_sockaddr_in peer = {};
    int got = net::recvfrom_ipv4(udp, reinterpret_cast<uint64_t>(rx), sizeof(rx), &peer, 0, true);
    check(got == 2 && rx[0] == 'o' && rx[1] == 'k' && peer.port == 1234, "UDP checksum==0 delivered");
    net::close_socket(udp);

    // TCP: truncated, data_offset < 5, bad checksum.
    inject(make_ipv4_frame(6, kPeerIp, kLocalIp, {0, 1, 2, 3}));
    std::vector<uint8_t> bad_doff(20, 0);
    bad_doff[12] = 0x30; // data offset 3 * 4 = 12 < 20
    put16(bad_doff.data() + 16, l4_checksum(kPeerIp, kLocalIp, 6, bad_doff.data(), bad_doff.size()));
    inject(make_ipv4_frame(6, kPeerIp, kLocalIp, bad_doff));
    inject(make_tcp_frame(kPeerIp, 80, kLocalIp, 40000, 1, 1, 0x02, nullptr, 0, true));
}

void test_tcp_wraparound_and_rst() {
    g_tx_frames.clear();
    // Seed ARP cache for kPeerIp via ARP reply.
    inject(make_arp_frame(2, g_peer_mac, kPeerIp, g_local_mac, kLocalIp));
    g_tx_frames.clear();

    net::Socket* s = nullptr;
    check(net::create_socket(SAVANXP_AF_INET, SAVANXP_SOCK_STREAM, SAVANXP_IPPROTO_TCP, s) == 0,
          "create TCP socket");
    check(net::connect_ipv4(s, kPeerIp, 8080, 0, true) == -SAVANXP_EAGAIN,
          "nonblocking connect returns EAGAIN after sending SYN");
    check(g_tx_frames.size() == 1, "SYN transmitted");
    const uint16_t local_port = get16(g_tx_frames[0].data() + 34);
    const uint32_t client_isn = get32(g_tx_frames[0].data() + 38);
    g_tx_frames.clear();

    // Wrong ACK in SYN-ACK must be ignored.
    const uint32_t peer_isn = 0xfffffff8u;
    inject(make_tcp_frame(kPeerIp, 8080, kLocalIp, local_port, peer_isn, client_isn + 5, 0x12, nullptr, 0));
    check(!net::socket_can_write(s), "wrong SYN-ACK ACK ignored");

    // Valid SYN-ACK with ISN near 2^32 to force sequence wraparound!
    inject(make_tcp_frame(kPeerIp, 8080, kLocalIp, local_port, peer_isn, client_isn + 1, 0x12, nullptr, 0));
    check(net::socket_can_write(s), "valid SYN-ACK transitions to established");
    g_tx_frames.clear();

    // Out-of-order segments straddling 0xffffffff -> 0x00000000.
    // peer_isn + 1 = 0xfffffff9.
    const uint8_t part1[] = "ABCDEFGH"; // seq 0xfffffff9..0x00000000
    const uint8_t part2[] = "1234";     // seq 0x00000001..0x00000004
    inject(make_tcp_frame(kPeerIp, 8080, kLocalIp, local_port, peer_isn + 9, client_isn + 1, 0x18, part2, 4));
    uint8_t out[16] = {};
    check(net::read_socket_bytes(s, out, sizeof(out), true) == -SAVANXP_EAGAIN,
          "out-of-order second segment held until gap closes");
    inject(make_tcp_frame(kPeerIp, 8080, kLocalIp, local_port, peer_isn + 1, client_isn + 1, 0x18, part1, 8));
    int got = net::read_socket_bytes(s, out, sizeof(out), true);
    check(got == 12 && std::memcmp(out, "ABCDEFGH1234", 12) == 0,
          "out-of-order TCP wraparound segments reassembled cleanly");

    // Out-of-sequence RST ignored; challenge ACK emitted.
    g_tx_frames.clear();
    inject(make_tcp_frame(kPeerIp, 8080, kLocalIp, local_port, peer_isn + 99, client_isn + 1, 0x04, nullptr, 0));
    check(!net::socket_has_error(s) && g_tx_frames.size() == 1, "out-of-sequence RST ignored");

    // In-sequence RST aborts stream.
    inject(make_tcp_frame(kPeerIp, 8080, kLocalIp, local_port, peer_isn + 13, client_isn + 1, 0x04, nullptr, 0));
    check(net::socket_has_error(s), "in-sequence RST aborts stream");
    net::close_socket(s);
}

void test_socket_exhaustion_and_dhcp() {
    std::vector<net::Socket*> held;
    for (int i = 0; i < 64; ++i) {
        net::Socket* s = nullptr;
        int rc = net::create_socket(SAVANXP_AF_INET, SAVANXP_SOCK_DGRAM, SAVANXP_IPPROTO_UDP, s);
        if (rc != 0) {
            break;
        }
        held.push_back(s);
    }
    const size_t cap = held.size();
    check(cap == 32, "socket table holds exactly 32 sockets");
    for (net::Socket* s : held) {
        net::close_socket(s);
    }
    held.clear();
    for (size_t i = 0; i < cap; ++i) {
        net::Socket* s = nullptr;
        check(net::create_socket(SAVANXP_AF_INET, SAVANXP_SOCK_DGRAM, SAVANXP_IPPROTO_UDP, s) == 0,
              "closed socket slots reclaimed with zero leaks");
        held.push_back(s);
    }
    for (net::Socket* s : held) {
        net::close_socket(s);
    }

    // DHCP decode edge cases.
    dhcp::Reply reply = {};
    uint8_t short_dhcp[128] = {};
    check(!dhcp::decode(short_dhcp, sizeof(short_dhcp), 0x1234, g_local_mac, reply),
          "truncated DHCP rejected");
    uint8_t pkt[300] = {};
    pkt[0] = 2; // BOOTREPLY
    pkt[1] = 1; // Ethernet
    pkt[2] = 6; // MAC length
    put32(pkt + 4, 0x11223344);
    put32(pkt + 16, 0x0a00022a); // yiaddr 10.0.2.42
    std::memcpy(pkt + 28, g_local_mac, 6);
    check(!dhcp::decode(pkt, sizeof(pkt), 0x11223344, g_local_mac, reply),
          "bad DHCP magic cookie rejected");
    put32(pkt + 236, 0x63825363);
    // Option with overflowing length.
    pkt[240] = 53; pkt[241] = 1; pkt[242] = 2; // OFFER
    pkt[243] = 6;  pkt[244] = 250; // overflows packet
    check(!dhcp::decode(pkt, sizeof(pkt), 0x11223344, g_local_mac, reply),
          "overflowing DHCP option length rejected");
    pkt[243] = 54; pkt[244] = 4; put32(pkt + 245, 0x0a000201);
    pkt[249] = 255;
    check(dhcp::decode(pkt, sizeof(pkt), 0x11223344, g_local_mac, reply) &&
              reply.type == dhcp::Type::offer && reply.lease.address == 0x0a00022a,
          "valid DHCP OFFER decoded cleanly");
}

} // namespace

int main() {
    net::initialize();
    test_adversarial_parsing();
    test_tcp_wraparound_and_rst();
    test_socket_exhaustion_and_dhcp();
    std::printf("net-parser-test: PASS (%d checks)\n", g_checks);
    return 0;
}
