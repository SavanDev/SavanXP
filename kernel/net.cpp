#include "kernel/credentials.hpp"
#include "kernel/net.hpp"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "abi/savanxp_abi.h"
#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/device.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/nic.hpp"
#include "kernel/object.hpp"
#include "kernel/process.hpp"
#include "kernel/smp.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"

#include "dhcp.hpp"

namespace net {

enum class TcpState : uint8_t {
    closed = 0,
    syn_sent = 1,
    established = 2,
    close_wait = 3,
    fin_wait_1,
    fin_wait_2,
    closing,
    last_ack,
    time_wait,
};

struct UdpPacket {
    bool in_use;
    uint32_t source_ip;
    uint16_t source_port;
    uint16_t length;
    uint16_t wire_length;
    uint8_t data[kMaxUdpPayload];
};

// Tope de payload por segmento y ranuras de reensamblado. Cuatro tramos
// alcanzan para el caso normal -- una sola perdida deja un solo agujero --; si
// se llenan, los datos se descartan y el peer los retransmite.
constexpr size_t kTcpSegmentMax = 1024;
constexpr size_t kTcpOutOfOrderSlots = 4;

// Tramo de bytes recibidos fuera de orden, en secuencias absolutas.
// start == end marca la ranura libre.
struct TcpRange {
    uint32_t start;
    uint32_t end;
};

struct Socket {
    bool in_use;
    bool bound;
    bool detached;
    uint64_t close_deadline_ms;
    bool ack_pending;
    bool asynchronous;
    bool route_pending;
    bool tx_route_wait;
    uint32_t route_ip;
    uint64_t route_deadline_ms;
    uint64_t route_retry_ms;
    int route_error;
    uint32_t domain;
    uint32_t type;
    uint32_t protocol;
    uint16_t local_port;
    uint16_t remote_port;
    uint32_t remote_ip;
    // The address bind_ipv4 was given: 0 for any, else the interface's.
    uint32_t bound_ip;
    TcpState tcp_state;
    bool connected;
    bool fin_received;
    // La conexion murio sin cierre limpio: RST del peer, o retransmisiones
    // agotadas. Va aparte de fin_received porque el lector tiene que ver un
    // error y no un fin de archivo -- si no, un cuerpo HTTP cortado a la mitad
    // pasa por completo y el error aparece mucho despues, en el parser.
    bool aborted;
    sx_status abort_error; // Retained failure; querying it does not clear it.
    uint32_t send_unacked;
    uint32_t send_next;
    uint32_t recv_next;
    uint32_t initial_sequence;
    // Un solo segmento en vuelo (stop-and-wait). Guardar la copia es lo que
    // habilita retransmitir: antes se mandaba una vez y se avanzaba send_next,
    // asi que un segmento perdido dejaba el stream desincronizado para siempre
    // mientras el socket seguia diciendo que estaba conectado.
    bool tx_pending;
    uint8_t tx_flags;
    uint32_t tx_sequence;
    uint32_t tx_seq_length; // payload, o 1 si el segmento lleva SYN o FIN
    uint32_t tx_length;     // bytes utiles de tx_buffer
    uint64_t tx_deadline_ms;
    uint32_t tx_rto_ms;
    uint32_t tx_retries;
    uint8_t tx_buffer[kTcpSegmentMax];
    // Ventana anunciada en el ultimo segmento. Si llego a cero hay que mandar
    // una actualizacion cuando la app libere lugar, o los dos lados se quedan
    // esperando al otro.
    uint16_t advertised_window;
    // Plazos de la app (SO_RCVTIMEO / SO_SNDTIMEO), en milisegundos. 0 =
    // esperar indefinidamente, como manda POSIX. Viven en el socket y no en la
    // capa POSIX de userland para que valgan igual por read() que por recv():
    // el plazo es una propiedad del socket, no del envoltorio por el que se
    // entro.
    uint32_t recv_timeout_ms;
    uint32_t send_timeout_ms;
    // Lock-free readiness snapshot published whenever Rank::net releases so
    // scheduler-locked wait/poll checks never need to acquire Rank::net.
    uint32_t readiness_flags;
    TcpRange out_of_order[kTcpOutOfOrderSlots];
    size_t packet_queue_head;
    size_t packet_queue_size;
    UdpPacket queue[16];
    size_t rx_head;
    size_t rx_size;
    uint8_t rx_buffer[8192];
};

} // namespace net

namespace {

constexpr uint16_t kEtherTypeArp = 0x0806;
constexpr uint16_t kEtherTypeIpv4 = 0x0800;
constexpr uint16_t kArpHardwareEthernet = 1;
constexpr uint16_t kArpOpRequest = 1;
constexpr uint16_t kArpOpReply = 2;
constexpr uint8_t kIpProtocolIcmp = 1;
constexpr uint8_t kIpProtocolUdp = 17;
constexpr uint8_t kIpProtocolTcp = 6;
constexpr uint16_t kPingIdentifier = 0x5358;
constexpr size_t kMaxSockets = 32;
constexpr uint32_t kSocketReadyRead = 1u << 0;
constexpr uint32_t kSocketReadyWrite = 1u << 1;
constexpr uint32_t kSocketReadyError = 1u << 2;
constexpr uint32_t kSocketReadyHangup = 1u << 3;
constexpr uint32_t kSocketReadyBound = 1u << 4;

// Serializes the network stack, NIC dispatcher and NIC drivers (slice 5.7c).
constinit sync::SpinLock g_net_lock{lock_rank::Rank::net};

struct NetLockStats {
    uint64_t acquisitions = 0;
    uint64_t contended = 0;
    uint64_t wait_cycles = 0;
    uint64_t wait_max = 0;
    uint64_t hold_cycles = 0;
    uint64_t hold_max = 0;
};

NetLockStats g_net_lock_stats = {};
uint64_t g_net_lock_acquired_tsc = 0;
uint32_t g_active_socket_mask = 0;

constexpr size_t kMaxDeferredNetSignals = 8;
object::Header* g_deferred_net_signals[kMaxDeferredNetSignals] = {};
size_t g_deferred_net_signal_count = 0;

void record_net_acquire(bool waited, uint64_t wait_cycles) {
    __atomic_fetch_add(&g_net_lock_stats.acquisitions, 1u, __ATOMIC_RELAXED);
    if (!waited) {
        return;
    }
    __atomic_fetch_add(&g_net_lock_stats.contended, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_net_lock_stats.wait_cycles, wait_cycles, __ATOMIC_RELAXED);
    uint64_t current = __atomic_load_n(&g_net_lock_stats.wait_max, __ATOMIC_RELAXED);
    while (wait_cycles > current &&
           !__atomic_compare_exchange_n(
               &g_net_lock_stats.wait_max, &current, wait_cycles, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

void record_net_release(uint64_t hold_cycles) {
    __atomic_fetch_add(&g_net_lock_stats.hold_cycles, hold_cycles, __ATOMIC_RELAXED);
    uint64_t current = __atomic_load_n(&g_net_lock_stats.hold_max, __ATOMIC_RELAXED);
    while (hold_cycles > current &&
           !__atomic_compare_exchange_n(
               &g_net_lock_stats.hold_max, &current, hold_cycles, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

struct DeferredNetSignalBatch {
    object::Header* objects[kMaxDeferredNetSignals] = {};
    size_t count = 0;

    void take_locked() {
        count = g_deferred_net_signal_count;
        for (size_t i = 0; i < count; ++i) {
            objects[i] = g_deferred_net_signals[i];
            g_deferred_net_signals[i] = nullptr;
        }
        g_deferred_net_signal_count = 0;
    }

    void dispatch_unlocked() {
        for (size_t i = 0; i < count; ++i) {
            object::Header* header = objects[i];
            objects[i] = nullptr;
            if (header == nullptr) {
                continue;
            }
            if (object::EventObject* event = object::as_event(header)) {
                object::set_event(event);
            }
            process::notify_object_signal(header);
            object::release(header);
        }
        count = 0;
    }
};

uint32_t compute_socket_readiness(const net::Socket& socket) {
    if (!socket.in_use) {
        return 0;
    }
    uint32_t flags = 0;
    const bool has_error = socket.aborted || socket.route_error != 0;
    if (has_error) {
        flags |= kSocketReadyRead | kSocketReadyWrite | kSocketReadyError;
    } else if (socket.type == SAVANXP_SOCK_DGRAM) {
        if (socket.packet_queue_size != 0) {
            flags |= kSocketReadyRead;
        }
        if (!socket.route_pending) {
            flags |= kSocketReadyWrite;
        }
    } else if (socket.type == SAVANXP_SOCK_STREAM) {
        if (socket.rx_size != 0 || socket.fin_received) {
            flags |= kSocketReadyRead;
        }
        if (socket.connected && !socket.fin_received && !socket.tx_pending) {
            flags |= kSocketReadyWrite;
        }
    }
    if (socket.type == SAVANXP_SOCK_STREAM && socket.fin_received) {
        flags |= kSocketReadyHangup;
    }
    if (socket.bound) {
        flags |= kSocketReadyBound;
    }
    return flags;
}

void sync_active_socket_readiness();
constexpr uint16_t kEphemeralPortStart = 49152;
constexpr uint16_t kEphemeralPortEnd = 65535;
// LAN/slirp retransmission: exponential backoff and six retries give about
// 17 seconds before declaring an unanswered connection dead.
constexpr uint32_t kTcpInitialRtoMs = 300;
constexpr uint32_t kTcpMaxRtoMs = 4000;
constexpr uint32_t kTcpMaxRetries = 6;
// MSL is 30 seconds on this static IPv4 client stack. Keep the tuple for
// twice that after active close; FIN_WAIT_2 also has a bounded orphan lifetime.
constexpr uint64_t kTcpTimeWaitMs = 60000;
constexpr uint64_t kTcpCloseTimeoutMs = 60000;
// Cuanto retiene el inyector de fallas un segmento antes de soltarlo si no
// llega otro atras. Sin este tope, invertir un par de segmentos traba una
// conversacion de ida y vuelta: el segundo segmento nunca llega porque el
// primero es el que lo provoca.
constexpr uint32_t kTcpReorderHoldMs = 40;
// Umbral de la actualizacion de ventana. Anunciar de a poco es peor que no
// anunciar: el peer manda segmentos diminutos y el ancho de banda se va en
// cabeceras (silly window syndrome). Un MSS de Ethernet es la unidad minima
// que vale la pena ofrecer.
constexpr size_t kTcpMinUsefulWindow = 1460;
constexpr uint8_t kTcpFlagFin = 0x01;
constexpr uint8_t kTcpFlagSyn = 0x02;
constexpr uint8_t kTcpFlagRst = 0x04;
constexpr uint8_t kTcpFlagPsh = 0x08;
constexpr uint8_t kTcpFlagAck = 0x10;

struct [[gnu::packed]] EthernetHeader {
    uint8_t destination[6];
    uint8_t source[6];
    uint16_t type;
};

struct [[gnu::packed]] ArpPacket {
    uint16_t hardware_type;
    uint16_t protocol_type;
    uint8_t hardware_size;
    uint8_t protocol_size;
    uint16_t operation;
    uint8_t sender_mac[6];
    uint32_t sender_ip;
    uint8_t target_mac[6];
    uint32_t target_ip;
};

struct [[gnu::packed]] Ipv4Header {
    uint8_t version_ihl;
    uint8_t dscp_ecn;
    uint16_t total_length;
    uint16_t identification;
    uint16_t flags_fragment;
    uint8_t ttl;
    uint8_t protocol;
    uint16_t checksum;
    uint32_t source_ip;
    uint32_t destination_ip;
};

struct [[gnu::packed]] IcmpEchoHeader {
    uint8_t type;
    uint8_t code;
    uint16_t checksum;
    uint16_t identifier;
    uint16_t sequence;
};

struct [[gnu::packed]] UdpHeader {
    uint16_t source_port;
    uint16_t destination_port;
    uint16_t length;
    uint16_t checksum;
};

struct [[gnu::packed]] TcpHeader {
    uint16_t source_port;
    uint16_t destination_port;
    uint32_t sequence_number;
    uint32_t acknowledgement_number;
    uint8_t data_offset_reserved;
    uint8_t flags;
    uint16_t window_size;
    uint16_t checksum;
    uint16_t urgent_pointer;
};

device::Device g_device = {
    .name = "net0",
    .read = nullptr,
    .write = nullptr,
    .ioctl = nullptr,
    .close = nullptr,
    .can_read = nullptr,
};

// Cache ARP. Una sola entrada alcanzaba mientras el unico destino era el
// gateway de slirp, pero se pisaba con cada frame ARP que pasara por el cable:
// hablar con dos IPs a la vez obligaba a re-resolver en cada paquete, y peor,
// un ARP ajeno entre resolve_arp() y el transmit mandaba el frame a la MAC
// equivocada. Por eso resolve_arp() ahora devuelve la MAC por copia y nadie
// lee la cache directamente.
constexpr size_t kArpCacheEntries = 16;
// Las entradas se re-resuelven pasado este tiempo: si una IP cambia de MAC
// (reboot del gateway, failover) la cache no puede quedar mintiendo para
// siempre.
constexpr uint64_t kArpEntryLifetimeMs = 60u * 1000u;

struct ArpEntry {
    uint32_t ip;         // 0 = ranura libre; ninguna IP valida es 0.
    uint8_t mac[6];
    uint64_t learned_ms; // Sirve para expirar y, si esta todo lleno, para elegir victima.
};

ArpEntry g_arp_cache[kArpCacheEntries] = {};
uint32_t g_pending_ping_ip = 0;
uint16_t g_pending_ping_sequence = 0;
savanxp_net_ping_result g_pending_ping_result = {};
uint32_t g_last_status = SAVANXP_NET_STATUS_UNKNOWN;
uint32_t g_arp_requests = 0;
uint32_t g_arp_timeouts = 0;
uint32_t g_ping_requests = 0;
uint32_t g_ping_timeouts = 0;
bool g_up = false;
bool g_ping_complete = false;
bool g_ready = false;
net::Socket g_sockets[kMaxSockets] = {};
uint16_t g_next_ephemeral_port = kEphemeralPortStart;
savanxp_net_tcp_stats g_tcp_stats = {};
uint32_t g_fin_retransmits = 0, g_close_timeouts = 0;
savanxp_net_tcp_fault g_tcp_fault = {};
// The copy the injector damages; the frame itself belongs to the driver.
uint8_t g_tcp_corrupt_segment[1600];
uint32_t g_tcp_corrupt_counter = 0;
// More-fragments and the fragment offset: nonzero in every fragment.
constexpr uint16_t kIpv4FragmentMask = 0x3fffu;
uint32_t g_tcp_tx_counter = 0;
uint32_t g_tcp_rx_counter = 0;
uint32_t g_tcp_reorder_counter = 0;

// Segmento retenido por el inyector de reordenamiento. Uno solo alcanza: lo
// que se quiere reproducir es el par invertido, que es el caso que el
// reensamblado tiene que resolver.
struct ReorderStash {
    bool in_use;
    // Delivery can send an ACK and reenter receive processing. Keep nested
    // callbacks from overwriting the stash or delivering the segment twice.
    bool releasing;
    uint64_t deadline_ms;
    uint32_t source_ip;
    size_t length;
    uint8_t data[1600];
};

ReorderStash g_tcp_reorder = {};
constexpr bool kLogNet = false;

constexpr uint32_t kStaticIpv4 = 0x0a00020f;
constexpr uint32_t kStaticMask = 0xffffff00;
constexpr uint32_t kStaticGateway = 0x0a000202;
constexpr uint32_t kStaticDns = 0x0a000203;
constexpr uint32_t kIpv4Broadcast = 0xffffffff;
constexpr uint8_t kEthernetBroadcast[] = {255, 255, 255, 255, 255, 255};

uint32_t g_ipv4 = kStaticIpv4;
uint32_t g_mask = kStaticMask;
uint32_t g_gateway = kStaticGateway;
uint32_t g_dns = kStaticDns;

enum class DhcpPhase { idle, selecting, requesting, bound, rebinding };
struct DhcpClient {
    DhcpPhase phase;
    dhcp::Lease lease;
    uint32_t transaction;
    uint64_t retry_ms;
    uint64_t offer_deadline_ms;
    uint64_t rebind_ms;
    uint64_t expires_ms;
    uint64_t started_ms;
    uint64_t next_diag_ms;
    uint32_t discovers_sent;
    uint32_t requests_sent;
    uint32_t udp68_seen;
    uint32_t udp68_bad_csum;
    uint32_t decode_failed;
    uint32_t offers_seen;
    uint32_t acks_rejected;
    uint32_t naks_seen;
    uint8_t diag_reports;
    bool offer_logged;
    bool decode_fail_logged;
    bool ack_reject_logged;
    bool nak_logged;
};
DhcpClient g_dhcp = {};
uint32_t g_last_transaction = 0;

bool uses_dhcp() {
    const nic::Driver* driver = nic::bound_driver();
    return driver != nullptr && driver->dhcp;
}


int negative_error(sx_status code) {
    return -static_cast<int>(code);
}

void set_status(uint32_t status) {
    g_last_status = status;
}

bool resolve_arp(uint32_t target_ip, uint32_t timeout_ms, uint8_t out_mac[6]);
int prepare_route(net::Socket& socket, uint32_t destination_ip, uint8_t out_mac[6]);
int prepare_interface();
void interface_lost_locked();

void net_log(const char* format, ...) {
    if (!kLogNet) {
        return;
    }

    va_list args;
    va_start(args, format);
    console::vprintf(format, args);
    va_end(args);
}

uint16_t byteswap16(uint16_t value) {
    return static_cast<uint16_t>((value >> 8) | (value << 8));
}

uint32_t byteswap32(uint32_t value) {
    return ((value & 0x000000ffu) << 24) |
        ((value & 0x0000ff00u) << 8) |
        ((value & 0x00ff0000u) >> 8) |
        ((value & 0xff000000u) >> 24);
}

uint16_t host_to_be16(uint16_t value) {
    return byteswap16(value);
}

uint32_t host_to_be32(uint32_t value) {
    return byteswap32(value);
}

uint16_t be16_to_host(uint16_t value) {
    return byteswap16(value);
}

uint32_t be32_to_host(uint32_t value) {
    return byteswap32(value);
}

// Aritmetica de numeros de secuencia (RFC 1982). Comparar con < y > directo
// se rompe cuando el contador de 32 bits da la vuelta, y a 1 KiB por segmento
// eso pasa a los 4 GiB transferidos, no "nunca".
bool seq_lt(uint32_t left, uint32_t right) {
    return static_cast<int32_t>(left - right) < 0;
}

bool seq_leq(uint32_t left, uint32_t right) {
    return static_cast<int32_t>(left - right) <= 0;
}

bool seq_gt(uint32_t left, uint32_t right) {
    return static_cast<int32_t>(left - right) > 0;
}

bool seq_geq(uint32_t left, uint32_t right) {
    return static_cast<int32_t>(left - right) >= 0;
}

bool same_subnet(uint32_t left, uint32_t right) {
    return (left & g_mask) == (right & g_mask);
}

uint16_t compute_checksum(const void* data, size_t length) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    uint32_t sum = 0;

    for (size_t index = 0; index + 1 < length; index += 2) {
        sum += (static_cast<uint32_t>(bytes[index]) << 8) | bytes[index + 1];
    }
    if ((length & 1u) != 0) {
        sum += static_cast<uint32_t>(bytes[length - 1]) << 8;
    }

    while ((sum >> 16) != 0) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
}

uint16_t compute_transport_checksum(uint32_t source_ip, uint32_t destination_ip, uint8_t protocol, const void* data, size_t length) {
    uint32_t sum = 0;
    const uint8_t pseudo_header[12] = {
        static_cast<uint8_t>((source_ip >> 24) & 0xffu),
        static_cast<uint8_t>((source_ip >> 16) & 0xffu),
        static_cast<uint8_t>((source_ip >> 8) & 0xffu),
        static_cast<uint8_t>(source_ip & 0xffu),
        static_cast<uint8_t>((destination_ip >> 24) & 0xffu),
        static_cast<uint8_t>((destination_ip >> 16) & 0xffu),
        static_cast<uint8_t>((destination_ip >> 8) & 0xffu),
        static_cast<uint8_t>(destination_ip & 0xffu),
        0,
        protocol,
        static_cast<uint8_t>((length >> 8) & 0xffu),
        static_cast<uint8_t>(length & 0xffu),
    };

    for (size_t index = 0; index < sizeof(pseudo_header); index += 2) {
        sum += (static_cast<uint32_t>(pseudo_header[index]) << 8) | pseudo_header[index + 1];
    }

    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    for (size_t index = 0; index + 1 < length; index += 2) {
        sum += (static_cast<uint32_t>(bytes[index]) << 8) | bytes[index + 1];
    }
    if ((length & 1u) != 0) {
        sum += static_cast<uint32_t>(bytes[length - 1]) << 8;
    }

    while ((sum >> 16) != 0) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    {
        const uint16_t checksum = static_cast<uint16_t>(~sum);
        return checksum != 0 ? checksum : 0xffffu;
    }
}

// A received header or datagram carries its own checksum, so the sum over it
// comes out as all ones and its complement as zero.
bool checksum_valid(const void* data, size_t length) {
    return compute_checksum(data, length) == 0;
}

// The same for TCP and UDP, whose sum also covers the pseudo header.
// compute_transport_checksum never returns zero: it reports a zero complement
// as 0xffff, which is how a valid segment comes back.
bool transport_checksum_valid(uint32_t source_ip, uint32_t destination_ip, uint8_t protocol, const void* data, size_t length) {
    return compute_transport_checksum(source_ip, destination_ip, protocol, data, length) == 0xffffu;
}

// Sleeps until the next interrupt. True when the calling thread must give
// up its call instead of looping again: its process is ending, or an exec of a
// sibling asked it to end (process::current_thread_must_stop). The loops
// below return -EINTR then, which nobody in user mode ever sees.
bool wait_for_tick() {
    net::ScopedNetUnlock unlock_guard;
    smp::wait_for_interrupt();
    return process::current_thread_must_stop();
}

// Deadlines follow elapsed monotonic time even when interrupt delivery is
// delayed. The heartbeat is the service trigger, never the clock itself.
uint64_t monotonic_ms() {
    return timer::monotonic_ns() / 1000000ull;
}


bool send_arp(uint16_t operation, const uint8_t* target_mac, uint32_t sender_ip, uint32_t target_ip) {
    uint8_t frame[64] = {};
    auto* ethernet = reinterpret_cast<EthernetHeader*>(frame);
    auto* arp = reinterpret_cast<ArpPacket*>(frame + sizeof(EthernetHeader));

    if (operation == kArpOpReply && target_mac != nullptr) {
        memcpy(ethernet->destination, target_mac, 6);
        memcpy(arp->target_mac, target_mac, 6);
    } else {
        memset(ethernet->destination, 0xff, 6);
        memset(arp->target_mac, 0x00, 6);
    }

    memcpy(ethernet->source, nic::mac_address(), 6);
    ethernet->type = host_to_be16(kEtherTypeArp);

    arp->hardware_type = host_to_be16(kArpHardwareEthernet);
    arp->protocol_type = host_to_be16(kEtherTypeIpv4);
    arp->hardware_size = 6;
    arp->protocol_size = 4;
    arp->operation = host_to_be16(operation);
    memcpy(arp->sender_mac, nic::mac_address(), 6);
    arp->sender_ip = host_to_be32(sender_ip);
    arp->target_ip = host_to_be32(target_ip);

    if (operation == kArpOpRequest) {
        ++g_arp_requests;
        set_status(SAVANXP_NET_STATUS_ARP_RESOLVING);
    }

    return nic::transmit(frame, sizeof(EthernetHeader) + sizeof(ArpPacket));
}

bool send_icmp_echo(uint32_t destination_ip, const uint8_t* destination_mac, uint16_t sequence, uint16_t payload_size) {
    if (payload_size == 0 || payload_size > 512) {
        payload_size = 32;
    }

    uint8_t frame[14 + 20 + 8 + 512] = {};
    auto* ethernet = reinterpret_cast<EthernetHeader*>(frame);
    auto* ipv4 = reinterpret_cast<Ipv4Header*>(frame + sizeof(EthernetHeader));
    auto* icmp = reinterpret_cast<IcmpEchoHeader*>(frame + sizeof(EthernetHeader) + sizeof(Ipv4Header));
    uint8_t* payload = frame + sizeof(EthernetHeader) + sizeof(Ipv4Header) + sizeof(IcmpEchoHeader);

    memcpy(ethernet->destination, destination_mac, 6);
    memcpy(ethernet->source, nic::mac_address(), 6);
    ethernet->type = host_to_be16(kEtherTypeIpv4);

    ipv4->version_ihl = 0x45;
    ipv4->dscp_ecn = 0;
    ipv4->total_length = host_to_be16(static_cast<uint16_t>(sizeof(Ipv4Header) + sizeof(IcmpEchoHeader) + payload_size));
    ipv4->identification = host_to_be16(sequence);
    ipv4->flags_fragment = destination_ip == kIpv4Broadcast ? 0 : host_to_be16(0x4000);
    ipv4->ttl = 64;
    ipv4->protocol = kIpProtocolIcmp;
    ipv4->checksum = 0;
    ipv4->source_ip = host_to_be32(g_ipv4);
    ipv4->destination_ip = host_to_be32(destination_ip);

    icmp->type = 8;
    icmp->code = 0;
    icmp->checksum = 0;
    icmp->identifier = host_to_be16(kPingIdentifier);
    icmp->sequence = host_to_be16(sequence);

    for (uint16_t index = 0; index < payload_size; ++index) {
        payload[index] = static_cast<uint8_t>('A' + (index % 26));
    }

    icmp->checksum = host_to_be16(compute_checksum(icmp, sizeof(IcmpEchoHeader) + payload_size));
    ipv4->checksum = host_to_be16(compute_checksum(ipv4, sizeof(Ipv4Header)));
    set_status(SAVANXP_NET_STATUS_ICMP_SENT);

    return nic::transmit(frame, sizeof(EthernetHeader) + sizeof(Ipv4Header) + sizeof(IcmpEchoHeader) + payload_size);
}

bool send_icmp_reply(
    const EthernetHeader& ethernet,
    const Ipv4Header& ipv4,
    const IcmpEchoHeader& icmp,
    const uint8_t* payload,
    size_t payload_size
) {
    uint8_t frame[14 + 20 + 8 + 512] = {};
    if (payload_size > 512) {
        return false;
    }

    auto* out_eth = reinterpret_cast<EthernetHeader*>(frame);
    auto* out_ipv4 = reinterpret_cast<Ipv4Header*>(frame + sizeof(EthernetHeader));
    auto* out_icmp = reinterpret_cast<IcmpEchoHeader*>(frame + sizeof(EthernetHeader) + sizeof(Ipv4Header));
    uint8_t* out_payload = frame + sizeof(EthernetHeader) + sizeof(Ipv4Header) + sizeof(IcmpEchoHeader);

    memcpy(out_eth->destination, ethernet.source, 6);
    memcpy(out_eth->source, nic::mac_address(), 6);
    out_eth->type = host_to_be16(kEtherTypeIpv4);

    *out_ipv4 = ipv4;
    out_ipv4->source_ip = host_to_be32(g_ipv4);
    out_ipv4->destination_ip = ipv4.source_ip;
    out_ipv4->ttl = 64;
    out_ipv4->checksum = 0;

    *out_icmp = icmp;
    out_icmp->type = 0;
    out_icmp->checksum = 0;
    memcpy(out_payload, payload, payload_size);

    out_icmp->checksum = host_to_be16(compute_checksum(out_icmp, sizeof(IcmpEchoHeader) + payload_size));
    out_ipv4->checksum = host_to_be16(compute_checksum(out_ipv4, sizeof(Ipv4Header)));

    return nic::transmit(frame, sizeof(EthernetHeader) + sizeof(Ipv4Header) + sizeof(IcmpEchoHeader) + payload_size);
}

// Copia la MAC de ip si esta cacheada y todavia es fresca. La entrada vencida
// se libera aca mismo, asi la ranura vuelve al pool sin esperar a un desalojo.
bool arp_lookup(uint32_t ip, uint8_t out_mac[6]) {
    if (ip == 0) {
        return false;
    }

    const uint64_t now = monotonic_ms();
    for (auto& entry : g_arp_cache) {
        if (entry.ip != ip) {
            continue;
        }
        if (now - entry.learned_ms >= kArpEntryLifetimeMs) {
            entry.ip = 0;
            return false;
        }
        memcpy(out_mac, entry.mac, 6);
        return true;
    }
    return false;
}

// Aprende una asociacion ip->mac. Refresca la entrada que ya exista; si no,
// toma una ranura libre o una vencida, y recien en ultima instancia desaloja la
// mas vieja.
void remember_arp(uint32_t ip, const uint8_t* mac) {
    if (ip == 0) {
        return;
    }

    const uint64_t now = monotonic_ms();
    ArpEntry* reusable = nullptr; // Primera ranura libre o vencida.
    ArpEntry* oldest = nullptr;   // Victima si no hay ninguna reusable.

    for (auto& entry : g_arp_cache) {
        if (entry.ip == ip) {
            reusable = &entry;
            break;
        }
        if (reusable == nullptr && (entry.ip == 0 || now - entry.learned_ms >= kArpEntryLifetimeMs)) {
            reusable = &entry;
        }
        if (oldest == nullptr || entry.learned_ms < oldest->learned_ms) {
            oldest = &entry;
        }
    }

    ArpEntry* target = reusable != nullptr ? reusable : oldest;
    if (target == nullptr) {
        return;
    }

    target->ip = ip;
    memcpy(target->mac, mac, 6);
    target->learned_ms = now;
    set_status(SAVANXP_NET_STATUS_ARP_RESOLVED);
}

void flush_arp_cache() {
    memset(g_arp_cache, 0, sizeof(g_arp_cache));
}

net::Socket* find_bound_socket(uint16_t port) {
    for (auto& socket : g_sockets) {
        if (socket.in_use && socket.bound && socket.local_port == port) {
            return &socket;
        }
    }
    return nullptr;
}

uint16_t allocate_ephemeral_port() {
    for (uint32_t attempt = 0; attempt <= (uint32_t)(kEphemeralPortEnd - kEphemeralPortStart); ++attempt) {
        const uint16_t port = g_next_ephemeral_port;
        g_next_ephemeral_port = static_cast<uint16_t>(port >= kEphemeralPortEnd ? kEphemeralPortStart : (port + 1));
        if (find_bound_socket(port) == nullptr) {
            return port;
        }
    }
    return 0;
}

int bind_socket_port(net::Socket* socket, uint16_t port) {
    if (socket == nullptr || !socket->in_use) {
        return negative_error(SX_EBADF);
    }
    if (!((socket->type == SAVANXP_SOCK_DGRAM && socket->protocol == SAVANXP_IPPROTO_UDP) ||
        (socket->type == SAVANXP_SOCK_STREAM && socket->protocol == SAVANXP_IPPROTO_TCP))) {
        return negative_error(SX_EBADF);
    }

    if (socket->bound) {
        return negative_error(SX_EBUSY);
    }

    if (port == 0) {
        port = allocate_ephemeral_port();
        if (port == 0) {
            return negative_error(SX_ENOSPC);
        }
    } else if (find_bound_socket(port) != nullptr ||
        (uses_dhcp() && port == dhcp::kClientPort && socket->type == SAVANXP_SOCK_DGRAM)) {
        return negative_error(SX_EBUSY);
    }

    socket->bound = true;
    socket->local_port = port;
    return 0;
}

int ensure_socket_bound(net::Socket* socket) {
    if (socket == nullptr) {
        return negative_error(SX_EBADF);
    }
    if (socket->bound) {
        return 0;
    }
    return bind_socket_port(socket, 0);
}

bool enqueue_udp_packet(net::Socket& socket, uint32_t source_ip, uint16_t source_port, const uint8_t* payload, size_t length) {
    if (socket.packet_queue_size >= (sizeof(socket.queue) / sizeof(socket.queue[0]))) {
        return false;
    }

    // The IPv4 UDP length is 16-bit; local sends are bounded by the same queue.
    const auto wire_length = static_cast<uint16_t>(length);
    if (length > sizeof(socket.queue[0].data)) {
        length = sizeof(socket.queue[0].data);
    }

    net::UdpPacket& packet = socket.queue[(socket.packet_queue_head + socket.packet_queue_size) % (sizeof(socket.queue) / sizeof(socket.queue[0]))];
    memset(&packet, 0, sizeof(packet));
    packet.in_use = true;
    packet.source_ip = source_ip;
    packet.source_port = source_port;
    packet.length = static_cast<uint16_t>(length);
    packet.wire_length = wire_length;
    memcpy(packet.data, payload, length);
    socket.packet_queue_size += 1;
    return true;
}

bool dequeue_udp_packet(net::Socket& socket, net::UdpPacket& packet) {
    if (socket.packet_queue_size == 0) {
        return false;
    }

    packet = socket.queue[socket.packet_queue_head];
    memset(&socket.queue[socket.packet_queue_head], 0, sizeof(socket.queue[socket.packet_queue_head]));
    socket.packet_queue_head = (socket.packet_queue_head + 1) % (sizeof(socket.queue) / sizeof(socket.queue[0]));
    socket.packet_queue_size -= 1;
    return true;
}

bool deliver_udp_payload(uint32_t source_ip, uint16_t source_port, uint32_t destination_ip, uint16_t destination_port, const uint8_t* payload, size_t length) {
    if (destination_ip != g_ipv4) {
        return false;
    }

    net::Socket* socket = find_bound_socket(destination_port);
    if (socket == nullptr) {
        return false;
    }

    return enqueue_udp_packet(*socket, source_ip, source_port, payload, length);
}

size_t tcp_rx_free(const net::Socket& socket) {
    return sizeof(socket.rx_buffer) - socket.rx_size;
}

// Ventana que se le anuncia al peer: el lugar libre real del buffer de
// recepcion. Antes era una constante de 4096 sobre un buffer de 8192, asi que
// el numero mentia en las dos direcciones -- invitaba a mandar cuando ya no
// entraba nada, y desperdiciaba la mitad cuando si entraba.
uint16_t tcp_window(const net::Socket& socket) {
    const size_t free_space = tcp_rx_free(socket);
    return free_space > 65535u ? 65535u : static_cast<uint16_t>(free_space);
}

// Escribe los bytes en el ring en la posicion que les toca por numero de
// secuencia, este el tramo en orden o no. El offset se mide desde recv_next,
// que es donde termina lo que ya se puede leer.
void tcp_store_at(net::Socket& socket, uint32_t offset, const uint8_t* data, size_t length) {
    const size_t base = (socket.rx_head + socket.rx_size + offset) % sizeof(socket.rx_buffer);
    for (size_t index = 0; index < length; ++index) {
        socket.rx_buffer[(base + index) % sizeof(socket.rx_buffer)] = data[index];
    }
}

// Despues de que recv_next avanza, los tramos fuera de orden que quedaron
// pegados pasan a ser legibles. Se repite hasta que no haya mas: rellenar un
// agujero puede encadenar varios tramos de golpe.
void tcp_absorb_ranges(net::Socket& socket) {
    bool progress = true;
    while (progress) {
        progress = false;
        for (auto& range : socket.out_of_order) {
            if (range.start == range.end) {
                continue;
            }
            if (seq_leq(range.end, socket.recv_next)) {
                range.start = 0;
                range.end = 0;
                continue;
            }
            if (seq_leq(range.start, socket.recv_next)) {
                socket.rx_size += range.end - socket.recv_next;
                socket.recv_next = range.end;
                range.start = 0;
                range.end = 0;
                progress = true;
            }
        }
    }
}

// Anota [start, end) fusionandolo con los tramos que toque. Fusionar es lo que
// permite que cuatro ranuras alcancen: sin eso, cada segmento fuera de orden
// gastaria una.
bool tcp_record_range(net::Socket& socket, uint32_t start, uint32_t end) {
    bool merged = true;
    while (merged) {
        merged = false;
        for (auto& range : socket.out_of_order) {
            if (range.start == range.end) {
                continue;
            }
            if (seq_leq(start, range.end) && seq_leq(range.start, end)) {
                if (seq_lt(range.start, start)) {
                    start = range.start;
                }
                if (seq_gt(range.end, end)) {
                    end = range.end;
                }
                range.start = 0;
                range.end = 0;
                merged = true;
            }
        }
    }

    for (auto& range : socket.out_of_order) {
        if (range.start == range.end) {
            range.start = start;
            range.end = end;
            return true;
        }
    }
    return false;
}

// Camino de datos de un segmento recibido. Recorta lo que ya se entrego y lo
// que no entra en la ventana, deja el resto en su lugar del ring y avanza
// recv_next solo cuando el tramo empieza justo donde toca.
void tcp_receive_data(net::Socket& socket, uint32_t sequence, const uint8_t* data, size_t length) {
    if (data == nullptr || length == 0) {
        return;
    }

    // Se recorta en vez de descartar el segmento entero: una retransmision del
    // peer suele traer bytes ya vistos y bytes nuevos en el mismo segmento.
    if (seq_lt(sequence, socket.recv_next)) {
        const uint32_t already_seen = socket.recv_next - sequence;
        ++g_tcp_stats.rx_duplicates;
        if (already_seen >= length) {
            return;
        }
        data += already_seen;
        length -= already_seen;
        sequence = socket.recv_next;
    }

    const size_t free_space = tcp_rx_free(socket);
    if (free_space == 0 || seq_geq(sequence, socket.recv_next + static_cast<uint32_t>(free_space))) {
        ++g_tcp_stats.rx_out_of_window;
        return;
    }

    const uint32_t offset = sequence - socket.recv_next;
    if (offset + length > free_space) {
        length = free_space - offset;
    }

    tcp_store_at(socket, offset, data, length);

    if (offset == 0) {
        socket.rx_size += length;
        socket.recv_next += static_cast<uint32_t>(length);
        tcp_absorb_ranges(socket);
        return;
    }

    ++g_tcp_stats.rx_out_of_order;
    (void)tcp_record_range(socket, sequence, sequence + static_cast<uint32_t>(length));
}

size_t dequeue_tcp_bytes(net::Socket& socket, uint8_t* output, size_t length) {
    size_t count = length < socket.rx_size ? length : socket.rx_size;
    if (output == nullptr) {
        return 0;
    }
    for (size_t index = 0; index < count; ++index) {
        output[index] = socket.rx_buffer[(socket.rx_head + index) % sizeof(socket.rx_buffer)];
    }
    socket.rx_head = (socket.rx_head + count) % sizeof(socket.rx_buffer);
    socket.rx_size -= count;
    return count;
}

net::Socket* find_tcp_socket(uint16_t local_port, uint16_t remote_port, uint32_t remote_ip) {
    for (auto& socket : g_sockets) {
        if (!socket.in_use || socket.type != SAVANXP_SOCK_STREAM || socket.protocol != SAVANXP_IPPROTO_TCP) {
            continue;
        }
        if (!socket.bound || socket.local_port != local_port) {
            continue;
        }
        if (socket.connected) {
            if (socket.remote_port == remote_port && socket.remote_ip == remote_ip) {
                return &socket;
            }
        } else if (socket.tcp_state == net::TcpState::syn_sent && socket.remote_port == remote_port && socket.remote_ip == remote_ip) {
            return &socket;
        }
    }
    return nullptr;
}

bool send_tcp_segment(
    net::Socket& socket,
    uint8_t flags,
    const uint8_t* payload,
    size_t payload_length,
    uint32_t sequence_number,
    uint32_t acknowledgement_number
) {
    if (payload_length > net::kTcpSegmentMax) {
        return false;
    }

    const uint32_t destination_ip = socket.remote_ip;
    uint8_t next_hop_mac[6] = {};
    // The shared pump must never sleep on behalf of another socket, including
    // a POSIX socket, while servicing a native waiter.
    if (prepare_route(socket, destination_ip, next_hop_mac) < 0) {
        return false;
    }

    uint8_t frame[14 + 20 + 20 + net::kTcpSegmentMax] = {};
    auto* ethernet = reinterpret_cast<EthernetHeader*>(frame);
    auto* ipv4 = reinterpret_cast<Ipv4Header*>(frame + sizeof(EthernetHeader));
    auto* tcp = reinterpret_cast<TcpHeader*>(frame + sizeof(EthernetHeader) + sizeof(Ipv4Header));
    uint8_t* out_payload = frame + sizeof(EthernetHeader) + sizeof(Ipv4Header) + sizeof(TcpHeader);

    memcpy(ethernet->destination, next_hop_mac, 6);
    memcpy(ethernet->source, nic::mac_address(), 6);
    ethernet->type = host_to_be16(kEtherTypeIpv4);

    ipv4->version_ihl = 0x45;
    ipv4->dscp_ecn = 0;
    ipv4->total_length = host_to_be16(static_cast<uint16_t>(sizeof(Ipv4Header) + sizeof(TcpHeader) + payload_length));
    ipv4->identification = 0;
    ipv4->flags_fragment = destination_ip == kIpv4Broadcast ? 0 : host_to_be16(0x4000);
    ipv4->ttl = 64;
    ipv4->protocol = kIpProtocolTcp;
    ipv4->checksum = 0;
    ipv4->source_ip = host_to_be32(g_ipv4);
    ipv4->destination_ip = host_to_be32(destination_ip);

    tcp->source_port = host_to_be16(socket.local_port);
    tcp->destination_port = host_to_be16(socket.remote_port);
    tcp->sequence_number = host_to_be32(sequence_number);
    tcp->acknowledgement_number = host_to_be32(acknowledgement_number);
    tcp->data_offset_reserved = static_cast<uint8_t>(5u << 4);
    tcp->flags = flags;
    const uint16_t window = tcp_window(socket);
    socket.advertised_window = window;
    tcp->window_size = host_to_be16(window);
    tcp->checksum = 0;
    tcp->urgent_pointer = 0;

    if (payload_length != 0) {
        memcpy(out_payload, payload, payload_length);
    }

    tcp->checksum = host_to_be16(compute_transport_checksum(g_ipv4, destination_ip, kIpProtocolTcp, tcp, sizeof(TcpHeader) + payload_length));
    ipv4->checksum = host_to_be16(compute_checksum(ipv4, sizeof(Ipv4Header)));

    ++g_tcp_stats.segments_sent;
    // Solo entran al sorteo los segmentos que consumen espacio de secuencia:
    // datos, SYN y FIN. Perder un ACK puro prueba la retransmision del OTRO
    // lado, no la propia, y como los ACK son la mayoria del trafico, incluirlos
    // dejaba el periodo gastado en ellos y la retransmision propia sin tocar.
    const bool consumes_sequence = payload_length != 0 || (flags & (kTcpFlagSyn | kTcpFlagFin)) != 0;
    if (consumes_sequence && g_tcp_fault.drop_tx_every != 0 &&
        (++g_tcp_tx_counter % g_tcp_fault.drop_tx_every) == 0) {
        // Se arma el frame entero y se tira aca a proposito: para el resto del
        // stack tiene que ser indistinguible de un segmento que salio y se
        // perdio en el cable.
        return true;
    }
    return nic::transmit(
        frame, sizeof(EthernetHeader) + sizeof(Ipv4Header) + sizeof(TcpHeader) + payload_length,
        &socket);
}

// Manda el segmento y lo deja guardado para poder repetirlo. seq_length es
// cuanto avanza el espacio de secuencias: el payload, o 1 cuando el segmento
// lleva SYN o FIN y no lleva datos.
bool tcp_arm_segment(
    net::Socket& socket,
    uint8_t flags,
    const uint8_t* payload,
    size_t length,
    uint32_t sequence,
    uint32_t seq_length
) {
    if (length > net::kTcpSegmentMax) {
        return false;
    }
    if (length != 0 && payload != nullptr) {
        memcpy(socket.tx_buffer, payload, length);
    }
    socket.tx_flags = flags;
    socket.tx_sequence = sequence;
    socket.tx_seq_length = seq_length;
    socket.tx_length = static_cast<uint32_t>(length);
    socket.tx_pending = true;
    socket.tx_retries = 0;
    socket.tx_rto_ms = kTcpInitialRtoMs;
    socket.tx_deadline_ms = monotonic_ms() + kTcpInitialRtoMs;
    const bool sent =
        send_tcp_segment(socket, flags, socket.tx_buffer, length, sequence, socket.recv_next);
    socket.tx_route_wait = !sent && socket.route_pending;
    if (!sent && !socket.route_pending) {
        socket.connected = false;
        socket.tcp_state = net::TcpState::closed;
        socket.aborted = true;
        socket.abort_error =
            static_cast<sx_status>(socket.route_error ? -socket.route_error : SX_EIO);
        socket.tx_pending = false;
    }
    return sent || socket.tx_route_wait;
}

// Only an ACK covering the outstanding segment, within sent sequence space,
// releases the retransmission slot.
void tcp_complete_send(net::Socket& socket, uint32_t acknowledgement) {
    if (!socket.tx_pending) {
        return;
    }
    if (seq_geq(acknowledgement, socket.tx_sequence + socket.tx_seq_length) &&
        seq_leq(acknowledgement, socket.send_next)) {
        socket.tx_pending = false;
        socket.tx_length = 0;
        socket.tx_seq_length = 0;
        socket.tx_retries = 0;
        socket.tx_rto_ms = kTcpInitialRtoMs;
    }
}

void tcp_abort(net::Socket& socket, uint32_t status) {
    nic::cancel_transmit(&socket);
    socket.ack_pending = false;
    socket.tx_route_wait = false;
    socket.route_pending = false;
    socket.abort_error = status == SAVANXP_NET_STATUS_TCP_TIMEOUT ? SX_ETIMEDOUT :
        (socket.tcp_state == net::TcpState::syn_sent ? SX_ECONNREFUSED : SX_ECONNRESET);
    socket.connected = false;
    socket.tcp_state = net::TcpState::closed;
    socket.aborted = true;
    // Wake poll/read waiters as well; aborted distinguishes failure from EOF.
    socket.fin_received = true;
    socket.tx_pending = false;
    ++g_tcp_stats.aborts;
    set_status(status);
}

// A failed handshake is a refusal, an established peer's RST is a reset,
// and exhausted retries are a timeout. Never report these failures as EOF.
int tcp_abort_error(const net::Socket& socket) {
    return negative_error(socket.abort_error);
}

void tcp_time_wait(net::Socket& socket) {
    socket.tcp_state = net::TcpState::time_wait;
    socket.tx_pending = false;
    socket.close_deadline_ms = monotonic_ms() + kTcpTimeWaitMs;
}

void tcp_send_ack(net::Socket& socket) {
    socket.ack_pending =
        !send_tcp_segment(socket, kTcpFlagAck, nullptr, 0, socket.send_next, socket.recv_next);
    if (socket.ack_pending && !socket.route_pending) {
        tcp_abort(socket, SAVANXP_NET_STATUS_TCP_RESET);
        socket.abort_error =
            static_cast<sx_status>(socket.route_error ? -socket.route_error : SX_EIO);
        socket.ack_pending = false;
    }
}

void tcp_service_socket(net::Socket& socket) {
    if (!socket.in_use || socket.type != SAVANXP_SOCK_STREAM) {
        return;
    }
    const uint64_t now_ms = monotonic_ms();
    // A retained failure is quiescent until an explicit new connect attempt.
    if (socket.aborted && !socket.detached) {
        return;
    }
    if (socket.detached) {
        if (socket.aborted || now_ms >= socket.close_deadline_ms) {
            if (socket.tcp_state != net::TcpState::time_wait &&
                (!socket.aborted || socket.abort_error == SX_ETIMEDOUT)) {
                ++g_close_timeouts;
            }
            nic::cancel_transmit(&socket);
            memset(&socket, 0, sizeof(socket));
            return;
        }
        if (socket.tcp_state == net::TcpState::time_wait) {
            if (socket.ack_pending) {
                tcp_send_ack(socket);
            }
            return;
        }
        if (!socket.tx_pending && (socket.tcp_state == net::TcpState::established ||
                                   socket.tcp_state == net::TcpState::close_wait)) {
            socket.tcp_state =
                socket.fin_received ? net::TcpState::last_ack : net::TcpState::fin_wait_1;
            const uint32_t sequence = socket.send_next++;
            (void)tcp_arm_segment(socket, kTcpFlagFin | kTcpFlagAck, nullptr, 0, sequence, 1);
        }
    }
    if (socket.ack_pending) {
        tcp_send_ack(socket);
    }
    if (!socket.tx_pending) {
        return;
    }

    if (socket.tx_route_wait) {
        if (send_tcp_segment(socket, socket.tx_flags, socket.tx_buffer, socket.tx_length,
                             socket.tx_sequence, socket.recv_next)) {
            socket.tx_route_wait = false;
            socket.tx_deadline_ms = now_ms + kTcpInitialRtoMs;
        } else if (!socket.route_pending) {
            socket.connected = false;
            socket.aborted = true;
            socket.abort_error =
                static_cast<sx_status>(socket.route_error ? -socket.route_error : SX_EIO);
            socket.tcp_state = net::TcpState::closed;
            socket.tx_pending = false;
        }
        return;
    }
    if (now_ms < socket.tx_deadline_ms) {
        return;
    }
    if (socket.tx_retries >= kTcpMaxRetries) {
        tcp_abort(socket, SAVANXP_NET_STATUS_TCP_TIMEOUT);
        return;
    }

    ++socket.tx_retries;
    ++g_tcp_stats.retransmits;
    if (socket.tx_flags & kTcpFlagFin) {
        ++g_fin_retransmits;
    }
    const uint32_t next_rto = socket.tx_rto_ms * 2u;
    socket.tx_rto_ms = next_rto > kTcpMaxRtoMs ? kTcpMaxRtoMs : next_rto;
    socket.tx_deadline_ms = now_ms + socket.tx_rto_ms;
    // Retain failure from retransmissions as well as from the initial send.
    if (!send_tcp_segment(socket, socket.tx_flags, socket.tx_buffer, socket.tx_length,
                          socket.tx_sequence, socket.recv_next)) {
        if (socket.route_pending) {
            socket.tx_route_wait = true;
        } else {
            tcp_abort(socket, SAVANXP_NET_STATUS_TCP_RESET);
            socket.abort_error =
                static_cast<sx_status>(socket.route_error ? -socket.route_error : SX_EIO);
        }
    }
}

bool send_udp_datagram(
    uint32_t destination_ip,
    const uint8_t* destination_mac,
    uint16_t source_port,
    uint16_t destination_port,
    const uint8_t* payload,
    size_t payload_length,
    uint32_t source_ip
) {
    if (payload == nullptr || payload_length > 1024 || destination_mac == nullptr) {
        return false;
    }

    uint8_t frame[14 + 20 + 8 + 1024] = {};
    auto* ethernet = reinterpret_cast<EthernetHeader*>(frame);
    auto* ipv4 = reinterpret_cast<Ipv4Header*>(frame + sizeof(EthernetHeader));
    auto* udp = reinterpret_cast<UdpHeader*>(frame + sizeof(EthernetHeader) + sizeof(Ipv4Header));
    uint8_t* out_payload = frame + sizeof(EthernetHeader) + sizeof(Ipv4Header) + sizeof(UdpHeader);

    memcpy(ethernet->destination, destination_mac, 6);
    memcpy(ethernet->source, nic::mac_address(), 6);
    ethernet->type = host_to_be16(kEtherTypeIpv4);

    ipv4->version_ihl = 0x45;
    ipv4->dscp_ecn = 0;
    ipv4->total_length = host_to_be16(static_cast<uint16_t>(sizeof(Ipv4Header) + sizeof(UdpHeader) + payload_length));
    ipv4->identification = 0;
    ipv4->flags_fragment = destination_ip == kIpv4Broadcast ? 0 : host_to_be16(0x4000);
    ipv4->ttl = 64;
    ipv4->protocol = kIpProtocolUdp;
    ipv4->checksum = 0;
    ipv4->source_ip = host_to_be32(source_ip);
    ipv4->destination_ip = host_to_be32(destination_ip);

    udp->source_port = host_to_be16(source_port);
    udp->destination_port = host_to_be16(destination_port);
    udp->length = host_to_be16(static_cast<uint16_t>(sizeof(UdpHeader) + payload_length));
    udp->checksum = 0;

    memcpy(out_payload, payload, payload_length);
    udp->checksum = host_to_be16(compute_transport_checksum(
        source_ip, destination_ip, kIpProtocolUdp, udp, sizeof(UdpHeader) + payload_length));
    ipv4->checksum = host_to_be16(compute_checksum(ipv4, sizeof(Ipv4Header)));
    return nic::transmit(frame, sizeof(EthernetHeader) + sizeof(Ipv4Header) + sizeof(UdpHeader) + payload_length);
}

void start_dhcp_transaction(DhcpPhase phase, uint64_t now) {
    g_dhcp.phase = phase;
    g_dhcp.transaction = static_cast<uint32_t>(timer::monotonic_ns()) ^ ++g_last_transaction;
    g_dhcp.retry_ms = now;
}

void dhcp_tick() {
    if (!uses_dhcp() || !nic::present() || nic::prepare() != 0) {
        return;
    }
    const uint64_t now = monotonic_ms();
    if (g_up && now >= g_dhcp.expires_ms) {
        interface_lost_locked();
    }
    if (g_dhcp.phase == DhcpPhase::idle ||
        (g_dhcp.phase == DhcpPhase::requesting && now >= g_dhcp.offer_deadline_ms)) {
        const bool was_idle = g_dhcp.phase == DhcpPhase::idle;
        g_ipv4 = g_mask = g_gateway = g_dns = 0;
        if (was_idle) {
            g_dhcp.started_ms = now;
            g_dhcp.next_diag_ms = now + 5000;
            g_dhcp.diag_reports = 0;
        }
        start_dhcp_transaction(DhcpPhase::selecting, now);
    } else if (g_dhcp.phase == DhcpPhase::bound) {
        if (now < g_dhcp.rebind_ms) {
            return;
        }
        start_dhcp_transaction(DhcpPhase::rebinding, now);
    }
    if (!g_up && g_dhcp.diag_reports < 3 && g_dhcp.next_diag_ms != 0 && now >= g_dhcp.next_diag_ms) {
        nic::Stats stats = {};
        nic::get_stats(stats);
        const char* phase_name = g_dhcp.phase == DhcpPhase::selecting ? "selecting"
            : g_dhcp.phase == DhcpPhase::requesting ? "requesting"
            : g_dhcp.phase == DhcpPhase::rebinding ? "rebinding"
            : g_dhcp.phase == DhcpPhase::bound ? "bound"
            : "idle";
        console::printf(
            "net: DHCP pending phase=%s sent=%u/%u tx=%u rx=%u txerr=%u rxerr=%u udp68=%u csum_err=%u dec_err=%u offers=%u ack_rej=%u\n",
            phase_name, g_dhcp.discovers_sent, g_dhcp.requests_sent,
            stats.tx_frames, stats.rx_frames, stats.tx_errors, stats.rx_errors,
            g_dhcp.udp68_seen, g_dhcp.udp68_bad_csum, g_dhcp.decode_failed,
            g_dhcp.offers_seen, g_dhcp.acks_rejected);
        ++g_dhcp.diag_reports;
        g_dhcp.next_diag_ms = now + 30000;
    }
    if (now < g_dhcp.retry_ms) {
        return;
    }
    const bool rebinding = g_dhcp.phase == DhcpPhase::rebinding;
    const auto type = g_dhcp.phase == DhcpPhase::selecting ? dhcp::Type::discover : dhcp::Type::request;
    uint8_t request[dhcp::kRequestSize];
    dhcp::encode(request, g_dhcp.transaction, nic::mac_address(), g_dhcp.lease, type, rebinding);
    const bool sent = send_udp_datagram(kIpv4Broadcast, kEthernetBroadcast, dhcp::kClientPort, dhcp::kServerPort,
        request, sizeof(request), rebinding ? g_ipv4 : 0);
    if (sent) {
        if (type == dhcp::Type::discover) {
            ++g_dhcp.discovers_sent;
        } else {
            ++g_dhcp.requests_sent;
        }
    }
    g_dhcp.retry_ms = now + (sent ? 1000 : 50);
}

void handle_dhcp(const uint8_t* data, size_t length, uint32_t source_ip) {
    dhcp::Reply reply;
    const auto phase = g_dhcp.phase;
    if (phase == DhcpPhase::idle || phase == DhcpPhase::bound) {
        return;
    }
    if (!dhcp::decode(data, length, g_dhcp.transaction, nic::mac_address(), reply)) {
        ++g_dhcp.decode_failed;
        if (!g_dhcp.decode_fail_logged) {
            g_dhcp.decode_fail_logged = true;
            auto read_be32_bytes = [](const uint8_t* p) -> uint32_t {
                return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
            };
            const unsigned op = length > 0 ? data[0] : 0;
            const bool xid_ok = length >= 8 && read_be32_bytes(data + 4) == g_dhcp.transaction;
            const bool mac_ok = length >= 34 && memcmp(data + 28, nic::mac_address(), 6) == 0;
            const bool cookie_ok = length >= 240 && read_be32_bytes(data + 236) == 0x63825363u;
            console::printf("net: DHCP decode failed len=%u op=%u xid_ok=%u mac_ok=%u cookie_ok=%u src=%u.%u.%u.%u\n",
                static_cast<unsigned>(length), op, xid_ok ? 1u : 0u, mac_ok ? 1u : 0u, cookie_ok ? 1u : 0u,
                source_ip >> 24, (source_ip >> 16) & 255, (source_ip >> 8) & 255, source_ip & 255);
        }
        return;
    }
    const uint64_t now = monotonic_ms();
    const auto& lease = reply.lease;
    if (phase == DhcpPhase::selecting) {
        if (reply.type == dhcp::Type::offer && lease.address != 0) {
            ++g_dhcp.offers_seen;
            if (!g_dhcp.offer_logged) {
                g_dhcp.offer_logged = true;
                console::printf(
                    "net: DHCP offer %u.%u.%u.%u from %u.%u.%u.%u (mask %u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u lease %us)\n",
                    lease.address >> 24, (lease.address >> 16) & 255, (lease.address >> 8) & 255, lease.address & 255,
                    lease.server >> 24, (lease.server >> 16) & 255, (lease.server >> 8) & 255, lease.server & 255,
                    lease.mask >> 24, (lease.mask >> 16) & 255, (lease.mask >> 8) & 255, lease.mask & 255,
                    lease.gateway >> 24, (lease.gateway >> 16) & 255, (lease.gateway >> 8) & 255, lease.gateway & 255,
                    lease.dns >> 24, (lease.dns >> 16) & 255, (lease.dns >> 8) & 255, lease.dns & 255,
                    lease.seconds);
            }
            g_dhcp.lease = lease;
            g_dhcp.phase = DhcpPhase::requesting;
            g_dhcp.offer_deadline_ms = now + 3500;
            g_dhcp.retry_ms = now;
        }
        return;
    }
    if (phase == DhcpPhase::requesting && lease.server != g_dhcp.lease.server) {
        ++g_dhcp.acks_rejected;
        if (!g_dhcp.ack_reject_logged) {
            g_dhcp.ack_reject_logged = true;
            console::printf("net: DHCP reject type=%u addr=%u.%u.%u.%u srv=%u.%u.%u.%u (want %u.%u.%u.%u)\n",
                static_cast<unsigned>(reply.type),
                lease.address >> 24, (lease.address >> 16) & 255, (lease.address >> 8) & 255, lease.address & 255,
                lease.server >> 24, (lease.server >> 16) & 255, (lease.server >> 8) & 255, lease.server & 255,
                g_dhcp.lease.server >> 24, (g_dhcp.lease.server >> 16) & 255, (g_dhcp.lease.server >> 8) & 255,
                g_dhcp.lease.server & 255);
        }
        return;
    }
    if (reply.type == dhcp::Type::nak) {
        ++g_dhcp.naks_seen;
        if (!g_dhcp.nak_logged) {
            g_dhcp.nak_logged = true;
            console::printf("net: DHCP NAK from %u.%u.%u.%u\n",
                lease.server >> 24, (lease.server >> 16) & 255, (lease.server >> 8) & 255, lease.server & 255);
        }
        interface_lost_locked();
        return;
    }
    const uint32_t mask = lease.mask != 0 ? lease.mask : g_dhcp.lease.mask;
    const uint32_t gateway = lease.gateway != 0 ? lease.gateway : g_dhcp.lease.gateway;
    const uint32_t seconds = lease.seconds != 0 ? lease.seconds : g_dhcp.lease.seconds;
    const uint32_t dns = lease.dns != 0 ? lease.dns : g_dhcp.lease.dns;
    if (reply.type != dhcp::Type::ack || lease.address != g_dhcp.lease.address ||
        mask == 0 || gateway == 0 || seconds == 0) {
        ++g_dhcp.acks_rejected;
        if (!g_dhcp.ack_reject_logged) {
            g_dhcp.ack_reject_logged = true;
            console::printf(
                "net: DHCP reject type=%u addr=%u.%u.%u.%u srv=%u.%u.%u.%u mask=%u.%u.%u.%u gw=%u.%u.%u.%u sec=%u\n",
                static_cast<unsigned>(reply.type),
                lease.address >> 24, (lease.address >> 16) & 255, (lease.address >> 8) & 255, lease.address & 255,
                lease.server >> 24, (lease.server >> 16) & 255, (lease.server >> 8) & 255, lease.server & 255,
                mask >> 24, (mask >> 16) & 255, (mask >> 8) & 255, mask & 255,
                gateway >> 24, (gateway >> 16) & 255, (gateway >> 8) & 255, gateway & 255,
                seconds);
        }
        return;
    }
    const bool changed = !g_up || g_ipv4 != lease.address || g_mask != mask ||
        g_gateway != gateway || g_dns != dns;
    if (changed) {
        flush_arp_cache();
    }
    g_ipv4 = lease.address;
    g_mask = mask;
    g_gateway = gateway;
    g_dns = dns;
    g_dhcp.lease = lease;
    g_dhcp.lease.mask = mask;
    g_dhcp.lease.gateway = gateway;
    g_dhcp.lease.seconds = seconds;
    g_dhcp.lease.dns = dns;
    g_dhcp.phase = DhcpPhase::bound;
    g_dhcp.rebind_ms = now + uint64_t(seconds) * 875;
    g_dhcp.expires_ms = now + uint64_t(seconds) * 1000;
    g_up = true;
    if (changed) {
        set_status(SAVANXP_NET_STATUS_READY);
        console::printf("net: DHCP ready %u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u\n",
            g_ipv4 >> 24, (g_ipv4 >> 16) & 255, (g_ipv4 >> 8) & 255, g_ipv4 & 255,
            g_gateway >> 24, (g_gateway >> 16) & 255, (g_gateway >> 8) & 255, g_gateway & 255,
            g_dns >> 24, (g_dns >> 16) & 255, (g_dns >> 8) & 255, g_dns & 255);
    }
}

void handle_arp(const EthernetHeader&, const uint8_t* payload, size_t length) {
    if ((!g_up && uses_dhcp()) || length < sizeof(ArpPacket)) {
        return;
    }

    const auto* arp = reinterpret_cast<const ArpPacket*>(payload);
    if (be16_to_host(arp->hardware_type) != kArpHardwareEthernet ||
        be16_to_host(arp->protocol_type) != kEtherTypeIpv4 ||
        arp->hardware_size != 6 ||
        arp->protocol_size != 4) {
        return;
    }

    const uint32_t sender_ip = be32_to_host(arp->sender_ip);
    const uint32_t target_ip = be32_to_host(arp->target_ip);
    net_log(
        "net: arp op=%u sender=%u.%u.%u.%u target=%u.%u.%u.%u\n",
        (unsigned)be16_to_host(arp->operation),
        (unsigned)((sender_ip >> 24) & 0xffu),
        (unsigned)((sender_ip >> 16) & 0xffu),
        (unsigned)((sender_ip >> 8) & 0xffu),
        (unsigned)(sender_ip & 0xffu),
        (unsigned)((target_ip >> 24) & 0xffu),
        (unsigned)((target_ip >> 16) & 0xffu),
        (unsigned)((target_ip >> 8) & 0xffu),
        (unsigned)(target_ip & 0xffu)
    );
    remember_arp(sender_ip, arp->sender_mac);

    if (be16_to_host(arp->operation) == kArpOpRequest && target_ip == g_ipv4) {
        (void)send_arp(kArpOpReply, arp->sender_mac, g_ipv4, sender_ip);
    }
}

void handle_icmp(const EthernetHeader& ethernet, const Ipv4Header& ipv4, const uint8_t* payload, size_t length) {
    if (length < sizeof(IcmpEchoHeader)) {
        return;
    }

    if (!checksum_valid(payload, length)) {
        return;
    }

    const auto* icmp = reinterpret_cast<const IcmpEchoHeader*>(payload);
    const uint16_t identifier = be16_to_host(icmp->identifier);
    const uint16_t sequence = be16_to_host(icmp->sequence);
    const size_t payload_size = length - sizeof(IcmpEchoHeader);
    const uint32_t source_ip = be32_to_host(ipv4.source_ip);

    if (icmp->type == 8 && icmp->code == 0) {
        net_log("net: icmp echo request seq=%u\n", (unsigned)sequence);
        (void)send_icmp_reply(ethernet, ipv4, *icmp, payload + sizeof(IcmpEchoHeader), payload_size);
        return;
    }

    if (icmp->type == 0 &&
        icmp->code == 0 &&
        identifier == kPingIdentifier &&
        source_ip == g_pending_ping_ip &&
        sequence == g_pending_ping_sequence) {
        net_log("net: icmp echo reply seq=%u ttl=%u\n", (unsigned)sequence, (unsigned)ipv4.ttl);
        g_pending_ping_result.ipv4 = g_pending_ping_ip;
        g_pending_ping_result.reply_ipv4 = source_ip;
        g_pending_ping_result.ttl = ipv4.ttl;
        g_ping_complete = true;
        set_status(SAVANXP_NET_STATUS_ICMP_REPLY);
    }
}

void handle_udp(const Ipv4Header& ipv4, const uint8_t* payload, size_t length) {
    if (length < sizeof(UdpHeader)) {
        return;
    }

    const auto* udp = reinterpret_cast<const UdpHeader*>(payload);
    const uint16_t udp_length = be16_to_host(udp->length);
    if (udp_length < sizeof(UdpHeader) || udp_length > length) {
        return;
    }

    const uint16_t destination_port = be16_to_host(udp->destination_port);
    const uint16_t source_port = be16_to_host(udp->source_port);
    const uint8_t* udp_payload = payload + sizeof(UdpHeader);
    const size_t udp_payload_length = udp_length - sizeof(UdpHeader);
    const uint32_t source_ip = be32_to_host(ipv4.source_ip);

    // Over IPv4 a sender may leave the UDP checksum out, and says so with zero.
    const uint32_t destination_ip = be32_to_host(ipv4.destination_ip);
    const bool is_dhcp_reply =
        uses_dhcp() && source_port == dhcp::kServerPort && destination_port == dhcp::kClientPort;
    if (is_dhcp_reply) {
        ++g_dhcp.udp68_seen;
    }
    if (udp->checksum != 0 &&
        !transport_checksum_valid(source_ip, destination_ip, kIpProtocolUdp, payload, udp_length)) {
        if (is_dhcp_reply) {
            ++g_dhcp.udp68_bad_csum;
        }
        return;
    }

    if (is_dhcp_reply) {
        handle_dhcp(udp_payload, udp_payload_length, source_ip);
    } else if (destination_ip == g_ipv4 && (!uses_dhcp() || g_up)) {
        (void)deliver_udp_payload(source_ip, source_port, destination_ip, destination_port, udp_payload, udp_payload_length);
    }
}

void deliver_tcp(uint32_t source_ip, const uint8_t* payload, size_t length) {
    const auto* tcp = reinterpret_cast<const TcpHeader*>(payload);
    const size_t header_length = static_cast<size_t>((tcp->data_offset_reserved >> 4) * 4u);
    if (header_length < sizeof(TcpHeader) || header_length > length) {
        return;
    }

    const uint16_t destination_port = be16_to_host(tcp->destination_port);
    const uint16_t source_port = be16_to_host(tcp->source_port);
    const uint32_t sequence_number = be32_to_host(tcp->sequence_number);
    const uint32_t acknowledgement_number = be32_to_host(tcp->acknowledgement_number);
    const uint8_t flags = tcp->flags;
    const uint8_t* tcp_payload = payload + header_length;
    const size_t tcp_payload_length = length - header_length;

    // The whole tuple, also for a connection still in its handshake: an
    // answer from an address the SYN did not go to is not an answer.
    net::Socket* socket = find_tcp_socket(destination_port, source_port, source_ip);
    if (socket == nullptr) {
        return;
    }

    // Only an acknowledgement of our SYN can complete or reject a pending
    // connection. Other ACKs must not disarm the SYN retransmission timer.
    if (socket->tcp_state == net::TcpState::syn_sent) {
        if ((flags & kTcpFlagAck) == 0 || acknowledgement_number != socket->send_next) return;
        if (flags & kTcpFlagRst) {
            tcp_abort(*socket, SAVANXP_NET_STATUS_TCP_RESET);
        } else if (flags & kTcpFlagSyn) {
            tcp_complete_send(*socket, acknowledgement_number);
            socket->recv_next = sequence_number + 1;
            socket->send_unacked = acknowledgement_number;
            socket->connected = true;
            socket->tcp_state = net::TcpState::established;
            set_status(SAVANXP_NET_STATUS_TCP_ESTABLISHED);
            tcp_send_ack(*socket);
        }
        return;
    }

    if (socket->tcp_state == net::TcpState::time_wait) {
        // Ignore resets and old data. A retransmitted FIN means our last ACK
        // was lost: acknowledge it and restart the full quiet interval.
        if ((flags & kTcpFlagFin) &&
            sequence_number + tcp_payload_length + 1 == socket->recv_next) {
            socket->close_deadline_ms = monotonic_ms() + kTcpTimeWaitMs;
            tcp_send_ack(*socket);
        }
        return;
    }
    if ((flags & kTcpFlagRst) != 0) {
        // Only an in-sequence reset is allowed to tear down a live stream.
        if (sequence_number == socket->recv_next) {
            tcp_abort(*socket, SAVANXP_NET_STATUS_TCP_RESET);
        } else {
            tcp_send_ack(*socket);
        }
        return;
    }
    if (!socket->connected) {
        return;
    }
    if ((flags & kTcpFlagAck) && seq_gt(acknowledgement_number, socket->send_next)) {
        tcp_send_ack(*socket);
        return;
    }
    if ((flags & kTcpFlagAck) && seq_geq(acknowledgement_number, socket->send_unacked)) {
        socket->send_unacked = acknowledgement_number;
        tcp_complete_send(*socket, acknowledgement_number);
        if (!socket->tx_pending) {
            if (socket->tcp_state == net::TcpState::last_ack) {
                nic::cancel_transmit(socket);
                memset(socket, 0, sizeof(*socket));
                return;
            }
            if (socket->tcp_state == net::TcpState::closing) {
                tcp_time_wait(*socket);
            } else if (socket->tcp_state == net::TcpState::fin_wait_1) {
                socket->tcp_state = net::TcpState::fin_wait_2;
            }
        }
    }
    // The peer may repeat its SYN-ACK when the final handshake ACK was lost.
    if (flags & kTcpFlagSyn) {
        tcp_send_ack(*socket);
        return;
    }

    bool needs_ack = false;
    if (tcp_payload_length != 0 && !socket->fin_received) {
        tcp_receive_data(*socket, sequence_number, tcp_payload, tcp_payload_length);
        if (socket->detached) {
            // No reader remains. Drain contiguous bytes to keep the receive
            // window open until the peer can send FIN, including large replies.
            socket->rx_head = (socket->rx_head + socket->rx_size) % sizeof(socket->rx_buffer);
            socket->rx_size = 0;
        }
        // Duplicate ACKs also help the peer recover holes before its RTO.
        needs_ack = true;
    }

    if ((flags & kTcpFlagFin) != 0) {
        // FIN is accepted only after every preceding byte is contiguous.
        const uint32_t fin_sequence = sequence_number + static_cast<uint32_t>(tcp_payload_length);
        if (!socket->fin_received && fin_sequence == socket->recv_next) {
            socket->recv_next += 1;
            socket->fin_received = true;
            if (socket->tcp_state == net::TcpState::fin_wait_2) {
                tcp_time_wait(*socket);
            } else if (socket->tcp_state == net::TcpState::fin_wait_1) {
                socket->tcp_state = net::TcpState::closing;
            } else {
                socket->tcp_state = net::TcpState::close_wait;
            }
            set_status(SAVANXP_NET_STATUS_TCP_FIN);
        }
        needs_ack = true;
    }

    if (needs_ack) {
        tcp_send_ack(*socket);
    }
}

// TCP's entry point from IPv4. The fault injector lives here and nowhere
// else: the protocol logic is all in deliver_tcp, which does not know the
// injector exists. The checksum is verified here too, after the injector has
// had its chance to damage the segment, so a corrupted one is dropped like
// any other the wire damaged and the peer's retransmission repairs it.
void handle_tcp(const Ipv4Header& ipv4, const uint8_t* payload, size_t length) {
    if (length < sizeof(TcpHeader)) {
        return;
    }

    const uint32_t source_ip = be32_to_host(ipv4.source_ip);
    ++g_tcp_stats.segments_received;

    if (g_tcp_fault.corrupt_rx_every != 0 && length <= sizeof(g_tcp_corrupt_segment)) {
        // Only segments with data, as for reordering: a damaged bare ACK
        // exercises nothing an application could notice.
        const auto* header = reinterpret_cast<const TcpHeader*>(payload);
        const size_t header_length = static_cast<size_t>((header->data_offset_reserved >> 4) * 4u);
        if (header_length >= sizeof(TcpHeader) && header_length < length &&
            (++g_tcp_corrupt_counter % g_tcp_fault.corrupt_rx_every) == 0) {
            memcpy(g_tcp_corrupt_segment, payload, length);
            g_tcp_corrupt_segment[length - 1] ^= 0x5au;
            payload = g_tcp_corrupt_segment;
        }
    }

    if (!transport_checksum_valid(source_ip, g_ipv4, kIpProtocolTcp, payload, length)) {
        return;
    }

    if (g_tcp_fault.drop_rx_every != 0 && (++g_tcp_rx_counter % g_tcp_fault.drop_rx_every) == 0) {
        return;
    }

    if (g_tcp_fault.reorder_rx_every != 0) {
        if (g_tcp_reorder.in_use) {
            // Ya habia uno retenido: entra primero el que acaba de llegar y el
            // viejo sale atras, que es la inversion que se queria provocar.
            g_tcp_reorder.in_use = false;
            g_tcp_reorder.releasing = true;
            deliver_tcp(source_ip, payload, length);
            g_tcp_reorder.releasing = false;
            deliver_tcp(g_tcp_reorder.source_ip, g_tcp_reorder.data, g_tcp_reorder.length);
            return;
        }
        if (g_tcp_reorder.releasing) {
            deliver_tcp(source_ip, payload, length);
            return;
        }
        // Solo se retienen segmentos con datos. Invertir un ACK vacio no
        // ejercita nada del reensamblado y hace que el periodo se gaste en el
        // trafico de control, que es la mayoria: el test quedaba dependiendo de
        // cuantos ACKs sueltos hubiera pasado justo antes.
        const auto* header = reinterpret_cast<const TcpHeader*>(payload);
        const size_t header_length = static_cast<size_t>((header->data_offset_reserved >> 4) * 4u);
        const bool carries_data = header_length >= sizeof(TcpHeader) && header_length < length;
        if (carries_data && length <= sizeof(g_tcp_reorder.data) &&
            (++g_tcp_reorder_counter % g_tcp_fault.reorder_rx_every) == 0) {
            g_tcp_reorder.in_use = true;
            g_tcp_reorder.deadline_ms = monotonic_ms() + kTcpReorderHoldMs;
            g_tcp_reorder.source_ip = source_ip;
            g_tcp_reorder.length = length;
            memcpy(g_tcp_reorder.data, payload, length);
            return;
        }
    }

    deliver_tcp(source_ip, payload, length);
}

void handle_ipv4(const EthernetHeader& ethernet, const uint8_t* payload, size_t length) {
    if (length < sizeof(Ipv4Header)) {
        return;
    }

    const auto* ipv4 = reinterpret_cast<const Ipv4Header*>(payload);
    const size_t header_length = (ipv4->version_ihl & 0x0fu) * 4u;
    const uint16_t total_length = be16_to_host(ipv4->total_length);
    const uint32_t destination_ip = be32_to_host(ipv4->destination_ip);
    if ((ipv4->version_ihl >> 4) != 4 || header_length < sizeof(Ipv4Header) || total_length < header_length || total_length > length) {
        return;
    }
    if (!checksum_valid(ipv4, header_length)) {
        return;
    }
    // There is no reassembly: a fragment handed up as if it were the whole
    // datagram would be read as a header it does not have.
    if ((be16_to_host(ipv4->flags_fragment) & kIpv4FragmentMask) != 0) {
        return;
    }
    if (ipv4->protocol == kIpProtocolUdp && uses_dhcp() &&
        (!g_up || destination_ip == kIpv4Broadcast || destination_ip == g_ipv4)) {
        handle_udp(*ipv4, payload + header_length, total_length - header_length);
        return;
    }
    if (destination_ip != g_ipv4 || (uses_dhcp() && !g_up)) {
        return;
    }
    if (ipv4->protocol == kIpProtocolIcmp) {
        handle_icmp(
            ethernet,
            *ipv4,
            payload + header_length,
            total_length - header_length
        );
    } else if (ipv4->protocol == kIpProtocolUdp) {
        handle_udp(*ipv4, payload + header_length, total_length - header_length);
    } else if (ipv4->protocol == kIpProtocolTcp) {
        handle_tcp(*ipv4, payload + header_length, total_length - header_length);
    }
}

void process_frame(const uint8_t* frame, size_t length) {
    if (length < sizeof(EthernetHeader)) {
        return;
    }

    const auto* ethernet = reinterpret_cast<const EthernetHeader*>(frame);
    const uint16_t ether_type = be16_to_host(ethernet->type);
    const uint8_t* payload = frame + sizeof(EthernetHeader);
    const size_t payload_length = length - sizeof(EthernetHeader);

    if (ether_type == kEtherTypeArp) {
        handle_arp(*ethernet, payload, payload_length);
    } else if (ether_type == kEtherTypeIpv4) {
        handle_ipv4(*ethernet, payload, payload_length);
    }
}

// Callbacks con los que el driver del NIC habla hacia arriba: un frame
// Ethernet crudo entra por aca, y los estados que solo el driver puede
// diagnosticar (TX_FAILED, RX_INVALID, ...) llegan por set_status.
void on_frame(const uint8_t* data, size_t length) {
    process_frame(data, length);
}

const nic::Events kNicEvents = {
    &on_frame,
    &set_status,
};

// Suelta el segmento retenido por el inyector de reordenamiento cuando se
// vencio la espera y no llego otro atras.
void tcp_release_stash() {
    if (!g_tcp_reorder.in_use || g_tcp_reorder.releasing || monotonic_ms() < g_tcp_reorder.deadline_ms) {
        return;
    }
    g_tcp_reorder.in_use = false;
    g_tcp_reorder.releasing = true;
    deliver_tcp(g_tcp_reorder.source_ip, g_tcp_reorder.data, g_tcp_reorder.length);
    g_tcp_reorder.releasing = false;
}

// The BSP heartbeat services this scan even when every consumer is running
// elsewhere or asleep without a socket wait. Every path that reaches the
// network stack still holds the BKL (converted system calls do not reach it);
// callbacks never sleep. A guard prevents nested service from duplicating work.
bool g_in_pump = false;

void net_pump(bool from_tick = false) {
    if (g_in_pump) {
        return;
    }
    g_in_pump = true;
    dhcp_tick();
    if (from_tick) {
        nic::poll_from_tick();
    } else {
        nic::poll_receive();
    }
    tcp_release_stash();
    for (auto& socket : g_sockets) {
        if (socket.in_use && socket.asynchronous && socket.type == SAVANXP_SOCK_DGRAM &&
            socket.bound && !g_up) {
            int result = prepare_interface();
            if (result < 0 && result != -SX_EAGAIN) {
                socket.route_error = result;
            }
        }
        if (socket.in_use && socket.type == SAVANXP_SOCK_DGRAM && socket.route_pending) {
            uint8_t mac[6];
            (void)prepare_route(socket, socket.route_ip, mac);
        }
        tcp_service_socket(socket);
    }
    g_in_pump = false;
}


// Deja en out_mac la MAC de target_ip, resolviendola por ARP si hace falta. La
// MAC se copia aca y no queda en ningun global: entre este punto y el transmit
// del llamador puede entrar cualquier frame ARP ajeno y reescribir la cache.
bool resolve_arp(uint32_t target_ip, uint32_t timeout_ms, uint8_t out_mac[6]) {
    if (arp_lookup(target_ip, out_mac)) {
        net_log("net: arp cache hit\n");
        set_status(SAVANXP_NET_STATUS_ARP_RESOLVED);
        return true;
    }

    net_log(
        "net: arp resolve %u.%u.%u.%u timeout=%u\n",
        (unsigned)((target_ip >> 24) & 0xffu),
        (unsigned)((target_ip >> 16) & 0xffu),
        (unsigned)((target_ip >> 8) & 0xffu),
        (unsigned)(target_ip & 0xffu),
        (unsigned)timeout_ms
    );
    if (!send_arp(kArpOpRequest, nullptr, g_ipv4, target_ip)) {
        return false;
    }

    const uint64_t start_ms = monotonic_ms();
    while (true) {
        nic::poll_receive();
        if (arp_lookup(target_ip, out_mac)) {
            return true;
        }

        const uint64_t now_ms = monotonic_ms();
        if (now_ms - start_ms >= timeout_ms) {
            net_log("net: arp timeout\n");
            ++g_arp_timeouts;
            set_status(SAVANXP_NET_STATUS_ARP_TIMEOUT);
            return false;
        }
        if (wait_for_tick()) {
            return false;
        }
    }
}

// Bring up hardware, then wait for address configuration when the link uses DHCP.
bool bring_up() {
    if (!nic::present()) {
        set_status(SAVANXP_NET_STATUS_NO_DEVICE);
        return false;
    }
    if (g_up) {
        set_status(SAVANXP_NET_STATUS_READY);
        return true;
    }

    if (uses_dhcp()) {
        const uint64_t deadline = monotonic_ms() + 6000;
        while (!g_up && nic::present() && monotonic_ms() < deadline) {
            net_pump();
            if (!g_up && wait_for_tick()) {
                return false;
            }
        }
        return g_up;
    }

    if (!nic::bring_up()) {
        // The driver reports the specific failure through Events::status.
        return false;
    }

    flush_arp_cache();
    g_up = true;
    set_status(SAVANXP_NET_STATUS_READY);
    return true;
}


int prepare_interface() {
    if (g_up) {
        return 0;
    }
    if (uses_dhcp()) {
        if (!nic::present()) {
            return -SX_ENODEV;
        }
        dhcp_tick();
        return -SX_EAGAIN;
    }
    const int result = nic::prepare();
    if (result == 0) {
        flush_arp_cache();
        g_up = true;
        set_status(SAVANXP_NET_STATUS_READY);
    }
    return result;
}

// SUN never sleeps inside setup or address resolution. A pending route owns
// only its deadline and retry state; closing its socket cancels it immediately.
int prepare_route(net::Socket& socket, uint32_t destination_ip, uint8_t out_mac[6]) {
    const uint64_t now = monotonic_ms();
    if (socket.route_ip != destination_ip) {
        socket.route_ip = destination_ip;
        socket.route_pending = false;
        socket.route_error = 0;
    }
    if (socket.route_error) {
        return socket.route_error;
    }
    if (!socket.route_pending) {
        socket.route_pending = true;
        socket.route_deadline_ms = now + 6000u;
        socket.route_retry_ms = 0;
    }
    const int result = prepare_interface();
    const uint32_t hop = same_subnet(g_ipv4, destination_ip) ? destination_ip : g_gateway;
    if (result == 0 && arp_lookup(hop, out_mac)) {
        socket.route_pending = false;
        return 0;
    }
    if (result != -SX_EAGAIN && result < 0) {
        socket.route_error = result;
    } else if (now >= socket.route_deadline_ms) {
        socket.route_error = -SX_ETIMEDOUT;
        ++g_arp_timeouts;
        set_status(SAVANXP_NET_STATUS_ARP_TIMEOUT);
    } else if (result == 0 && now >= socket.route_retry_ms) {
        socket.route_retry_ms = now + 250u;
        if (!send_arp(kArpOpRequest, nullptr, g_ipv4, hop)) {
            socket.route_error = -SX_EIO;
        }
    }
    if (socket.route_error) {
        socket.route_pending = false;
        return socket.route_error;
    }
    return -SX_EAGAIN;
}


int net_ioctl(uint64_t request, uint64_t argument, uint32_t granted_access) {
    net::ScopedNetLock guard;
    if (request != NET_IOC_GET_INFO && request != NET_IOC_GET_TCP_STATS &&
        request != NET_IOC_GET_TCP_LIFETIMES && request != NET_IOC_GET_DNS && (granted_access & object::access_write) == 0) {
        return negative_error(SX_EACCES);
    }
    switch (request) {
        case NET_IOC_GET_DNS:
            if (uses_dhcp() && !g_up) {
                return negative_error(nic::present() ? SX_EAGAIN : SX_ENODEV);
            }
            return process::copy_to_user(argument, &g_dns, sizeof(g_dns)) ? 0 : negative_error(SX_EINVAL);
        case NET_IOC_GET_INFO: {
            if (!process::validate_user_range(argument, sizeof(savanxp_net_info), true)) {
                return negative_error(SX_EINVAL);
            }

            nic::Stats stats = {};
            nic::get_stats(stats);
            savanxp_net_info info = {};
            info.present = nic::present() ? 1u : 0u;
            info.up = g_up ? 1u : 0u;
            info.link = (nic::present() && g_up) ? 1u : 0u;
            memcpy(info.mac, nic::mac_address(), sizeof(info.mac));
            info.ipv4 = g_ipv4;
            info.netmask = g_mask;
            info.gateway = g_gateway;
            info.last_status = g_last_status;
            info.tx_frames = stats.tx_frames;
            info.rx_frames = stats.rx_frames;
            info.tx_errors = stats.tx_errors;
            info.rx_errors = stats.rx_errors;
            info.arp_requests = g_arp_requests;
            info.arp_timeouts = g_arp_timeouts;
            info.ping_requests = g_ping_requests;
            info.ping_timeouts = g_ping_timeouts;
            return process::copy_to_user(argument, &info, sizeof(info)) ? 0 : negative_error(SX_EINVAL);
        }
        case NET_IOC_GET_TCP_STATS: {
            if (!process::validate_user_range(argument, sizeof(savanxp_net_tcp_stats), true)) {
                return negative_error(SX_EINVAL);
            }
            return process::copy_to_user(argument, &g_tcp_stats, sizeof(g_tcp_stats)) ? 0 : negative_error(SX_EINVAL);
        }
        case NET_IOC_GET_TCP_LIFETIMES: {
            savanxp_net_tcp_lifetimes info = {};
            for (const auto& socket : g_sockets) {
                if (!socket.in_use || socket.type != SAVANXP_SOCK_STREAM) {
                    continue;
                }
                if (!socket.detached) {
                    ++info.attached;
                } else if (socket.tcp_state == net::TcpState::time_wait) {
                    ++info.time_wait;
                } else {
                    ++info.closing;
                }
            }
            info.fin_retransmits = g_fin_retransmits;
            info.close_timeouts = g_close_timeouts;
            return process::copy_to_user(argument, &info, sizeof(info)) ? 0
                                                                        : negative_error(SX_EINVAL);
        }
        case NET_IOC_SET_TCP_FAULT: {
            // /dev/net0 is everyone's to bring up and query; damaging every
            // connection in the system is not.
            const process::Process* caller = process::current();
            if (caller == nullptr || !cred::acts_as_system(caller->credentials)) {
                return negative_error(SX_EPERM);
            }
            if (!process::validate_user_range(argument, sizeof(savanxp_net_tcp_fault), false)) {
                return negative_error(SX_EINVAL);
            }
            savanxp_net_tcp_fault fault = {};
            if (!process::copy_from_user(&fault, argument, sizeof(fault))) {
                return negative_error(SX_EINVAL);
            }
            g_tcp_fault = fault;
            g_tcp_tx_counter = 0;
            g_tcp_rx_counter = 0;
            g_tcp_reorder_counter = 0;
            g_tcp_corrupt_counter = 0;
            // Apagar el inyector con un segmento retenido lo perderia, y el
            // test que apaga las fallas al terminar veria un agujero que ya no
            // se puede explicar.
            if (g_tcp_reorder.in_use && !g_tcp_reorder.releasing) {
                g_tcp_reorder.in_use = false;
                g_tcp_reorder.releasing = true;
                deliver_tcp(g_tcp_reorder.source_ip, g_tcp_reorder.data, g_tcp_reorder.length);
                g_tcp_reorder.releasing = false;
            }
            return 0;
        }
        case NET_IOC_UP:
            return bring_up() ? 0 : negative_error(nic::present() ? SX_EIO : SX_ENODEV);
        case NET_IOC_PING: {
            if (!process::validate_user_range(argument, sizeof(savanxp_net_ping_request), false)) {
                return negative_error(SX_EINVAL);
            }

            savanxp_net_ping_request request_data = {};
            if (!process::copy_from_user(&request_data, argument, sizeof(request_data))) {
                return negative_error(SX_EINVAL);
            }
            if (request_data.result_ptr == 0 || !process::validate_user_range(request_data.result_ptr, sizeof(savanxp_net_ping_result), true)) {
                return negative_error(SX_EINVAL);
            }
            if (!bring_up()) {
                return negative_error(nic::present() ? SX_EIO : SX_ENODEV);
            }

            const uint32_t next_hop = same_subnet(g_ipv4, request_data.ipv4) ? request_data.ipv4 : g_gateway;
            uint8_t next_hop_mac[6] = {};
            if (!resolve_arp(next_hop, request_data.timeout_ms != 0 ? request_data.timeout_ms : 1000u, next_hop_mac)) {
                return negative_error(SX_ETIMEDOUT);
            }

            memset(&g_pending_ping_result, 0, sizeof(g_pending_ping_result));
            g_pending_ping_ip = request_data.ipv4;
            g_pending_ping_sequence = request_data.sequence;
            g_ping_complete = false;
            ++g_ping_requests;

            if (!send_icmp_echo(request_data.ipv4, next_hop_mac, request_data.sequence, request_data.payload_size)) {
                return negative_error(SX_EIO);
            }

            const uint64_t start_ms = monotonic_ms();
            const uint32_t timeout_ms = request_data.timeout_ms != 0 ? request_data.timeout_ms : 1000u;
            while (true) {
                nic::poll_receive();
                if (g_ping_complete) {
                    const uint64_t now_ms = monotonic_ms();
                    g_pending_ping_result.elapsed_ms = static_cast<uint32_t>(now_ms - start_ms);
                    return process::copy_to_user(request_data.result_ptr, &g_pending_ping_result, sizeof(g_pending_ping_result))
                        ? 0
                        : negative_error(SX_EINVAL);
                }

                const uint64_t now_ms = monotonic_ms();
                if (now_ms - start_ms >= timeout_ms) {
                    ++g_ping_timeouts;
                    set_status(SAVANXP_NET_STATUS_ICMP_TIMEOUT);
                    return negative_error(SX_ETIMEDOUT);
                }
                if (wait_for_tick()) {
                    return negative_error(SX_EINTR);
                }
            }
        }
        default:
            return negative_error(SX_ENOSYS);
    }
}

void sync_active_socket_readiness() {
    uint32_t mask = g_active_socket_mask;
    uint32_t next_mask = 0;
    while (mask != 0) {
        const uint32_t bit_index = static_cast<uint32_t>(__builtin_ctz(mask));
        mask &= mask - 1u;
        net::Socket& socket = g_sockets[bit_index];
        const uint32_t flags = compute_socket_readiness(socket);
        __atomic_store_n(&socket.readiness_flags, flags, __ATOMIC_RELEASE);
        if (socket.in_use) {
            next_mask |= (1u << bit_index);
        }
    }
    g_active_socket_mask = next_mask;
}

void mark_socket_active(const net::Socket* socket) {
    if (socket == nullptr) {
        return;
    }
    const ptrdiff_t index = socket - g_sockets;
    if (index >= 0 && static_cast<size_t>(index) < kMaxSockets) {
        g_active_socket_mask |= (1u << static_cast<uint32_t>(index));
    }
}

void interface_lost_locked() {
    g_up = false;
    if (uses_dhcp()) {
        g_ipv4 = g_mask = g_gateway = g_dns = 0;
    } else {
        g_ipv4 = kStaticIpv4;
        g_mask = kStaticMask;
        g_gateway = kStaticGateway;
        g_dns = kStaticDns;
    }
    g_dhcp = {};
    flush_arp_cache();
    nic::discard_transmit();
    g_tcp_reorder.in_use = false;
    for (auto& socket : g_sockets) {
        if (!socket.in_use) {
            continue;
        }
        socket.route_pending = false;
        socket.route_error = 0;
        socket.packet_queue_head = 0;
        socket.packet_queue_size = 0;
        if (socket.type == SAVANXP_SOCK_STREAM && socket.tcp_state != net::TcpState::closed) {
            tcp_abort(socket, SAVANXP_NET_STATUS_TCP_RESET);
        }
    }
    set_status(nic::present() ? SAVANXP_NET_STATUS_IDLE : SAVANXP_NET_STATUS_NO_DEVICE);
}

int bind_ipv4_locked(net::Socket* socket, const savanxp_sockaddr_in& address);
int connect_ipv4_locked(net::Socket* socket, uint32_t ipv4, uint16_t port, uint32_t timeout_ms, bool nonblocking);
int socket_status_locked(const net::Socket* socket);
int sendto_ipv4_locked(net::Socket* socket, uint64_t user_buffer, size_t count, const savanxp_sockaddr_in& address);
int recvfrom_ipv4_locked(net::Socket* socket, uint64_t user_buffer, size_t count,
                         savanxp_sockaddr_in* peer, uint32_t timeout_ms, bool nonblocking,
                         size_t* packet_size = nullptr);
int read_socket_bytes_locked(net::Socket* socket, uint8_t* output, size_t count, bool nonblocking);
int read_socket_locked(net::Socket* socket, uint64_t user_buffer, size_t count, bool nonblocking);
int write_socket_locked(net::Socket* socket, uint64_t user_buffer, size_t count, bool nonblocking);

} // namespace

namespace net {

ScopedNetLock::ScopedNetLock() : start_(0) {
    const uint64_t before = arch::read_timestamp_counter();
    const bool waited = sync::acquire(g_net_lock);
    const uint64_t now = arch::read_timestamp_counter();
    g_net_lock_acquired_tsc = now;
    start_ = now;
    record_net_acquire(waited, waited ? (now - before) : 0);
}

ScopedNetLock::~ScopedNetLock() {
    sync_active_socket_readiness();
    DeferredNetSignalBatch batch;
    batch.take_locked();
    const uint64_t hold = arch::read_timestamp_counter() - g_net_lock_acquired_tsc;
    record_net_release(hold);
    sync::release(g_net_lock);
    batch.dispatch_unlocked();
}

ScopedTryNetLock::ScopedTryNetLock() : start_(0), acquired_(false) {
    if (!sync::try_acquire(g_net_lock)) {
        return;
    }
    acquired_ = true;
    const uint64_t now = arch::read_timestamp_counter();
    g_net_lock_acquired_tsc = now;
    start_ = now;
    record_net_acquire(false, 0);
}

ScopedTryNetLock::~ScopedTryNetLock() {
    if (!acquired_) {
        return;
    }
    sync_active_socket_readiness();
    DeferredNetSignalBatch batch;
    batch.take_locked();
    const uint64_t hold = arch::read_timestamp_counter() - g_net_lock_acquired_tsc;
    record_net_release(hold);
    sync::release(g_net_lock);
    batch.dispatch_unlocked();
}

ScopedNetUnlock::ScopedNetUnlock() : was_held_(lock_rank::is_held_here(lock_rank::Rank::net)) {
    if (!was_held_) {
        return;
    }
    sync_active_socket_readiness();
    DeferredNetSignalBatch batch;
    batch.take_locked();
    const uint64_t hold = arch::read_timestamp_counter() - g_net_lock_acquired_tsc;
    record_net_release(hold);
    sync::release(g_net_lock);
    batch.dispatch_unlocked();
}

ScopedNetUnlock::~ScopedNetUnlock() {
    if (!was_held_) {
        return;
    }
    const uint64_t before = arch::read_timestamp_counter();
    const bool waited = sync::acquire(g_net_lock);
    const uint64_t now = arch::read_timestamp_counter();
    g_net_lock_acquired_tsc = now;
    record_net_acquire(waited, waited ? (now - before) : 0);
}

void defer_object_signal(object::Header* header) {
    if (header == nullptr) {
        return;
    }
    if (!lock_rank::is_held_here(lock_rank::Rank::net)) {
        if (object::EventObject* event = object::as_event(header)) {
            object::set_event(event);
        }
        process::notify_object_signal(header);
        return;
    }
    for (size_t i = 0; i < g_deferred_net_signal_count; ++i) {
        if (g_deferred_net_signals[i] == header) {
            return;
        }
    }
    if (g_deferred_net_signal_count < kMaxDeferredNetSignals) {
        object::retain(header);
        g_deferred_net_signals[g_deferred_net_signal_count++] = header;
    }
}

void report_net_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz) {
    const uint64_t acq = __atomic_exchange_n(&g_net_lock_stats.acquisitions, 0u, __ATOMIC_RELAXED);
    const uint64_t cont = __atomic_exchange_n(&g_net_lock_stats.contended, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_c = __atomic_exchange_n(&g_net_lock_stats.wait_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t wait_m = __atomic_exchange_n(&g_net_lock_stats.wait_max, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_c = __atomic_exchange_n(&g_net_lock_stats.hold_cycles, 0u, __ATOMIC_RELAXED);
    const uint64_t hold_m = __atomic_exchange_n(&g_net_lock_stats.hold_max, 0u, __ATOMIC_RELAXED);
    if (window_cycles == 0 || tsc_khz == 0 || core_count <= 1 || acq == 0) {
        return;
    }
    auto to_us = [tsc_khz](uint64_t cycles) { return (cycles * 1000ull) / tsc_khz; };
    const uint64_t core_cycles = window_cycles * core_count;
    console::printf(
        "smp-stats: net-lock acq=%llu contended=%llu%% wait=%llu%% (max %llu us) "
        "held=%llu%% (max %llu us)\n",
        (unsigned long long)acq,
        (unsigned long long)((cont * 100ull) / acq),
        (unsigned long long)(core_cycles != 0 ? (wait_c * 100ull) / core_cycles : 0),
        (unsigned long long)to_us(wait_m),
        (unsigned long long)((hold_c * 100ull) / window_cycles),
        (unsigned long long)to_us(hold_m));
}

bool is_net_device(const device::Device* dev) {
    return dev == &g_device;
}

bool ioctl_unlocked_eligible(uint64_t request) {
    switch (request) {
        case NET_IOC_GET_INFO:
        case NET_IOC_GET_TCP_STATS:
        case NET_IOC_GET_TCP_LIFETIMES:
        case NET_IOC_GET_DNS:
            return true;
        default:
            return false;
    }
}

int create_socket(uint32_t domain, uint32_t type, uint32_t protocol, Socket*& out_socket,
                  bool asynchronous) {
    ScopedNetLock guard;
    out_socket = nullptr;
    if (domain != SAVANXP_AF_INET) {
        return negative_error(SX_EINVAL);
    }
    if (type != SAVANXP_SOCK_DGRAM && type != SAVANXP_SOCK_STREAM) {
        return negative_error(SX_EINVAL);
    }
    if (type == SAVANXP_SOCK_DGRAM && protocol != 0 && protocol != SAVANXP_IPPROTO_UDP) {
        return negative_error(SX_EINVAL);
    }
    if (type == SAVANXP_SOCK_STREAM && protocol != 0 && protocol != SAVANXP_IPPROTO_TCP) {
        return negative_error(SX_EINVAL);
    }

    // A free slot, else the TIME_WAIT closest to expiry: it only waits out
    // stray segments of a finished connection, while a new socket would fail
    // with ENOMEM. Other closing states still owe data or a FIN and are kept.
    net::Socket* slot = nullptr;
    for (auto& socket : g_sockets) {
        if (!socket.in_use) {
            slot = &socket;
            break;
        }
    }
    if (slot == nullptr) {
        for (auto& socket : g_sockets) {
            if (socket.type == SAVANXP_SOCK_STREAM && socket.detached &&
                socket.tcp_state == net::TcpState::time_wait &&
                (slot == nullptr || socket.close_deadline_ms < slot->close_deadline_ms)) {
                slot = &socket;
            }
        }
    }
    if (slot == nullptr) {
        return negative_error(SX_ENOMEM);
    }
    nic::cancel_transmit(slot);
    memset(slot, 0, sizeof(*slot));
    slot->in_use = true;
    slot->asynchronous = asynchronous;
    slot->domain = domain;
    slot->type = type;
    slot->protocol = type == SAVANXP_SOCK_STREAM ? SAVANXP_IPPROTO_TCP : SAVANXP_IPPROTO_UDP;
    slot->tcp_state = net::TcpState::closed;
    mark_socket_active(slot);
    out_socket = slot;
    return 0;
}

void close_socket(Socket* socket) {
    ScopedNetLock guard;
    if (socket == nullptr || !socket->in_use) {
        return;
    }
    mark_socket_active(socket);
    if (socket->type == SAVANXP_SOCK_STREAM && socket->connected && !socket->aborted) {
        // Final handle release detaches the protocol state. Preserve accepted
        // data until acknowledged before putting FIN in its single send slot.
        socket->detached = true;
        socket->rx_head = (socket->rx_head + socket->rx_size) % sizeof(socket->rx_buffer);
        socket->rx_size = 0;
        socket->close_deadline_ms = monotonic_ms() + kTcpCloseTimeoutMs;
        tcp_service_socket(*socket);
        return;
    }
    nic::cancel_transmit(socket);
    memset(socket, 0, sizeof(*socket));
}

int bind_socket(Socket* socket, uint64_t user_address) {
    ScopedNetLock guard;
    if (socket == nullptr || !socket->in_use) {
        return negative_error(SX_EBADF);
    }
    if (user_address == 0 || !process::validate_user_range(user_address, sizeof(savanxp_sockaddr_in), false)) {
        return negative_error(SX_EINVAL);
    }

    savanxp_sockaddr_in address = {};
    if (!process::copy_from_user(&address, user_address, sizeof(address))) {
        return negative_error(SX_EINVAL);
    }
    return bind_ipv4_locked(socket, address);
}

int bind_ipv4(Socket* socket, const savanxp_sockaddr_in& address) {
    ScopedNetLock guard;
    return bind_ipv4_locked(socket, address);
}

int connect_socket(Socket* socket, uint64_t user_address, uint32_t timeout_ms, bool nonblocking) {
    ScopedNetLock guard;
    if (socket == nullptr || !socket->in_use || socket->type != SAVANXP_SOCK_STREAM || socket->protocol != SAVANXP_IPPROTO_TCP) {
        return negative_error(SX_EBADF);
    }
    if (user_address == 0 || !process::validate_user_range(user_address, sizeof(savanxp_sockaddr_in), false)) {
        return negative_error(SX_EINVAL);
    }
    savanxp_sockaddr_in address = {};
    if (!process::copy_from_user(&address, user_address, sizeof(address))) {
        return negative_error(SX_EINVAL);
    }
    return connect_ipv4_locked(socket, address.ipv4, address.port, timeout_ms, nonblocking);
}

int connect_ipv4(Socket* socket, uint32_t ipv4, uint16_t port, uint32_t timeout_ms, bool nonblocking) {
    ScopedNetLock guard;
    return connect_ipv4_locked(socket, ipv4, port, timeout_ms, nonblocking);
}

int socket_status(const Socket* socket) {
    ScopedNetLock guard;
    return socket_status_locked(socket);
}

bool socket_local_endpoint(const Socket* socket, savanxp_sockaddr_in& endpoint) {
    ScopedNetLock guard;
    if (socket == nullptr || !socket->in_use) return false;
    endpoint = {};
    endpoint.port = socket->bound ? socket->local_port : 0;
    // A stream that reached for a peer has the interface's address as its
    // source; a datagram socket keeps the address it was bound to.
    const bool reached = socket->type == SAVANXP_SOCK_STREAM &&
        (socket->connected || socket->tcp_state != TcpState::closed);
    endpoint.ipv4 = reached ? g_ipv4 : socket->bound_ip;
    return true;
}

bool socket_remote_endpoint(const Socket* socket, savanxp_sockaddr_in& endpoint) {
    ScopedNetLock guard;
    if (socket == nullptr || !socket->in_use || socket->type != SAVANXP_SOCK_STREAM || !socket->connected) {
        return false;
    }
    endpoint = {};
    endpoint.ipv4 = socket->remote_ip;
    endpoint.port = socket->remote_port;
    return true;
}

int sendto_socket(Socket* socket, uint64_t user_buffer, size_t count, uint64_t user_address, bool nonblocking) {
    ScopedNetLock guard;
    // A TCP send on an already connected stream has no destination argument.
    if (socket != nullptr && socket->in_use && socket->type == SAVANXP_SOCK_STREAM) {
        if (user_address != 0) {
            return negative_error(SX_EINVAL);
        }
        return write_socket_locked(socket, user_buffer, count, nonblocking);
    }

    if (socket == nullptr || !socket->in_use || socket->type != SAVANXP_SOCK_DGRAM || socket->protocol != SAVANXP_IPPROTO_UDP || count == 0 || count > kMaxUdpPayload) {
        return count == 0 ? 0 : negative_error(SX_EINVAL);
    }
    if (user_address == 0 || !process::validate_user_range(user_address, sizeof(savanxp_sockaddr_in), false) ||
        !process::validate_user_range(user_buffer, count, false)) {
        return negative_error(SX_EINVAL);
    }
    savanxp_sockaddr_in address = {};
    if (!process::copy_from_user(&address, user_address, sizeof(address))) {
        return negative_error(SX_EINVAL);
    }
    return sendto_ipv4_locked(socket, user_buffer, count, address);
}

int sendto_ipv4(Socket* socket, uint64_t user_buffer, size_t count,
                const savanxp_sockaddr_in& address) {
    ScopedNetLock guard;
    return sendto_ipv4_locked(socket, user_buffer, count, address);
}

int recvfrom_socket(Socket* socket, uint64_t user_buffer, size_t count, uint64_t user_address, uint32_t timeout_ms, bool nonblocking) {
    ScopedNetLock guard;
    if (socket && socket->type == SAVANXP_SOCK_DGRAM && socket->route_error) {
        return socket->route_error;
    }
    // A connected TCP stream uses the same receive deadline as read().
    if (socket != nullptr && socket->in_use && socket->type == SAVANXP_SOCK_STREAM) {
        const int received = read_socket_locked(socket, user_buffer, count, nonblocking);
        if (received >= 0 && user_address != 0) {
            if (!process::validate_user_range(user_address, sizeof(savanxp_sockaddr_in), true)) {
                return negative_error(SX_EINVAL);
            }
            savanxp_sockaddr_in address = {};
            address.ipv4 = socket->remote_ip;
            address.port = socket->remote_port;
            if (!process::copy_to_user(user_address, &address, sizeof(address))) {
                return negative_error(SX_EINVAL);
            }
        }
        return received;
    }

    if (socket == nullptr || !socket->in_use || socket->type != SAVANXP_SOCK_DGRAM || socket->protocol != SAVANXP_IPPROTO_UDP || count == 0 || !process::validate_user_range(user_buffer, count, true)) {
        return negative_error(SX_EINVAL);
    }
    if (user_address != 0 && !process::validate_user_range(user_address, sizeof(savanxp_sockaddr_in), true)) {
        return negative_error(SX_EINVAL);
    }
    savanxp_sockaddr_in peer = {};
    const int result = recvfrom_ipv4_locked(socket, user_buffer, count, user_address ? &peer : nullptr,
                                            timeout_ms, nonblocking);
    if (result >= 0 && user_address && !process::copy_to_user(user_address, &peer, sizeof(peer))) {
        return negative_error(SX_EINVAL);
    }
    return result;
}

int recvfrom_ipv4(Socket* socket, uint64_t user_buffer, size_t count,
                  savanxp_sockaddr_in* peer, uint32_t timeout_ms, bool nonblocking,
                  size_t* packet_size) {
    ScopedNetLock guard;
    return recvfrom_ipv4_locked(socket, user_buffer, count, peer, timeout_ms, nonblocking, packet_size);
}

int read_socket_bytes(Socket* socket, uint8_t* output, size_t count, bool nonblocking) {
    ScopedNetLock guard;
    return read_socket_bytes_locked(socket, output, count, nonblocking);
}

int read_socket(Socket* socket, uint64_t user_buffer, size_t count, bool nonblocking) {
    ScopedNetLock guard;
    return read_socket_locked(socket, user_buffer, count, nonblocking);
}

int write_socket(Socket* socket, uint64_t user_buffer, size_t count, bool nonblocking) {
    ScopedNetLock guard;
    return write_socket_locked(socket, user_buffer, count, nonblocking);
}

int set_socket_option(Socket* socket, uint32_t option, uint64_t value) {
    ScopedNetLock guard;
    if (socket == nullptr || !socket->in_use) {
        return negative_error(SX_EBADF);
    }
    if (value > 0xffffffffull) {
        return negative_error(SX_EINVAL);
    }
    switch (option) {
        case SAVANXP_SO_RCVTIMEO:
            __atomic_store_n(&socket->recv_timeout_ms, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
            return 0;
        case SAVANXP_SO_SNDTIMEO:
            socket->send_timeout_ms = static_cast<uint32_t>(value);
            return 0;
        default:
            return negative_error(SX_ENOSYS);
    }
}

uint32_t socket_recv_timeout_ms(const Socket* socket) {
    return socket != nullptr ? __atomic_load_n(&socket->recv_timeout_ms, __ATOMIC_ACQUIRE) : 0;
}

bool socket_can_read(const Socket* socket) {
    return socket != nullptr && (__atomic_load_n(&socket->readiness_flags, __ATOMIC_ACQUIRE) & kSocketReadyRead) != 0;
}

bool socket_can_write(const Socket* socket) {
    return socket != nullptr && (__atomic_load_n(&socket->readiness_flags, __ATOMIC_ACQUIRE) & kSocketReadyWrite) != 0;
}

bool socket_bound(const Socket* socket) {
    return socket != nullptr && (__atomic_load_n(&socket->readiness_flags, __ATOMIC_ACQUIRE) & kSocketReadyBound) != 0;
}

bool socket_has_error(const Socket* socket) {
    return socket != nullptr && (__atomic_load_n(&socket->readiness_flags, __ATOMIC_ACQUIRE) & kSocketReadyError) != 0;
}

bool socket_has_hangup(const Socket* socket) {
    return socket != nullptr && (__atomic_load_n(&socket->readiness_flags, __ATOMIC_ACQUIRE) & kSocketReadyHangup) != 0;
}

void initialize() {
    ScopedNetLock guard;
    memset(g_sockets, 0, sizeof(g_sockets));
    g_active_socket_mask = 0;
    g_device.ioctl = net_ioctl;
    g_ready = device::register_node("/dev/net0", &g_device, true);

    if (uses_dhcp()) {
        g_ipv4 = g_mask = g_gateway = g_dns = 0;
    }
    // The selected NIC delivers frames and reports driver failures through these callbacks.
    nic::attach(kNicEvents);
    set_status(nic::present() ? SAVANXP_NET_STATUS_IDLE : SAVANXP_NET_STATUS_NO_DEVICE);
}

void interface_lost() {
    ScopedNetLock guard;
    interface_lost_locked();
}

bool ready() {
    return __atomic_load_n(&g_up, __ATOMIC_ACQUIRE);
}

bool present() {
    return nic::present();
}

void poll() {
    ScopedNetLock guard;
    net_pump();
}

void tick() {
    ScopedTryNetLock guard;
    if (!guard.acquired()) {
        return;
    }
    net_pump(true);
}

} // namespace net

namespace {

int bind_ipv4_locked(net::Socket* socket, const savanxp_sockaddr_in& address) {
    if (socket == nullptr || !socket->in_use) {
        return negative_error(SX_EBADF);
    }
    if (address.ipv4 != 0 && address.ipv4 != g_ipv4) {
        return negative_error(SX_EINVAL);
    }
    const int result = bind_socket_port(socket, address.port);
    if (result == 0) socket->bound_ip = address.ipv4;
    return result;
}

int connect_ipv4_locked(net::Socket* socket, uint32_t ipv4, uint16_t port, uint32_t timeout_ms, bool nonblocking) {
    if (socket == nullptr || !socket->in_use || socket->type != SAVANXP_SOCK_STREAM || socket->protocol != SAVANXP_IPPROTO_TCP) {
        return negative_error(SX_EBADF);
    }
    if (!socket->asynchronous && !bring_up()) {
        return negative_error(nic::present() ? SX_EIO : SX_ENODEV);
    }
    if (ipv4 == 0 || port == 0) {
        return negative_error(SX_EINVAL);
    }
    if (socket->connected || socket->tcp_state == net::TcpState::syn_sent) {
        return negative_error(SX_EBUSY);
    }

    const int bind_result = ensure_socket_bound(socket);
    if (bind_result < 0) {
        return bind_result;
    }

    nic::cancel_transmit(socket);
    socket->ack_pending = false;
    socket->tx_route_wait = false;
    socket->route_pending = false;
    socket->route_error = 0;
    socket->remote_ip = ipv4;
    socket->remote_port = port;
    socket->initial_sequence =
        0x53580000u + socket->local_port + static_cast<uint32_t>(monotonic_ms() * 250u);
    socket->send_unacked = socket->initial_sequence;
    socket->send_next = socket->initial_sequence + 1;
    socket->recv_next = 0;
    socket->connected = false;
    socket->fin_received = false;
    socket->aborted = false;
    socket->abort_error = static_cast<sx_status>(0);
    socket->tx_pending = false;
    socket->advertised_window = 0;
    memset(socket->out_of_order, 0, sizeof(socket->out_of_order));
    socket->rx_head = 0;
    socket->rx_size = 0;
    socket->tcp_state = net::TcpState::syn_sent;
    set_status(SAVANXP_NET_STATUS_TCP_SYN_SENT);

    // Retransmit SYN through the same pending-segment slot as data.
    if (!tcp_arm_segment(*socket, kTcpFlagSyn, nullptr, 0, socket->initial_sequence, 1)) {
        socket->tcp_state = net::TcpState::closed;
        return tcp_abort_error(*socket);
    }

    if (nonblocking) return socket_status_locked(socket);

    const uint32_t effective_timeout = timeout_ms != 0 ? timeout_ms : 3000u;
    const uint64_t start_ms = monotonic_ms();
    while (!socket->connected) {
        net_pump();
        if (socket->connected) {
            break;
        }
        if (socket->aborted) {
            return tcp_abort_error(*socket);
        }
        const uint64_t now_ms = monotonic_ms();
        if (now_ms - start_ms >= effective_timeout) {
            tcp_abort(*socket, SAVANXP_NET_STATUS_TCP_TIMEOUT);
            return negative_error(SX_ETIMEDOUT);
        }
        if (wait_for_tick()) {
            return negative_error(SX_EINTR);
        }
    }
    return 0;
}

int socket_status_locked(const net::Socket* socket) {
    if (socket == nullptr || !socket->in_use) return negative_error(SX_EBADF);
    if (socket->aborted) return tcp_abort_error(*socket);
    if (socket->route_error) {
        return socket->route_error;
    }
    if (socket->connected) return 0;
    if (socket->tcp_state == net::TcpState::syn_sent) return negative_error(SX_EAGAIN);
    return negative_error(SX_EINVAL);
}

int sendto_ipv4_locked(net::Socket* socket, uint64_t user_buffer, size_t count,
                       const savanxp_sockaddr_in& address) {
    // An empty datagram is valid: the POSIX path returns 0 before it gets
    // here, while Linux sends one.
    uint8_t payload[net::kMaxUdpPayload] = {};
    if (!socket || !socket->in_use || socket->type != SAVANXP_SOCK_DGRAM ||
        count > sizeof(payload)) {
        return negative_error(SX_EINVAL);
    }
    if (!socket->asynchronous && !bring_up()) {
        return negative_error(nic::present() ? SX_EIO : SX_ENODEV);
    }
    if (count && !process::copy_from_user(payload, user_buffer, count)) {
        return negative_error(SX_EINVAL);
    }
    if (address.port == 0 || address.ipv4 == 0) {
        return negative_error(SX_EINVAL);
    }

    const int bind_result = ensure_socket_bound(socket);
    if (bind_result < 0) {
        return bind_result;
    }

    if (address.ipv4 == g_ipv4) {
        if (!deliver_udp_payload(g_ipv4, socket->local_port, address.ipv4, address.port, payload, count)) {
            return negative_error(SX_EIO);
        }
        return static_cast<int>(count);
    }

    const uint32_t next_hop = same_subnet(g_ipv4, address.ipv4) ? address.ipv4 : g_gateway;
    uint8_t next_hop_mac[6] = {};
    if (socket->asynchronous) {
        int result = prepare_route(*socket, address.ipv4, next_hop_mac);
        if (result < 0) {
            return result;
        }
    } else if (!resolve_arp(next_hop, 1000u, next_hop_mac)) {
        return negative_error(SX_ETIMEDOUT);
    }
    if (!send_udp_datagram(address.ipv4, next_hop_mac, socket->local_port, address.port, payload, count, g_ipv4)) {
        return negative_error(SX_EIO);
    }
    return static_cast<int>(count);
}

int recvfrom_ipv4_locked(net::Socket* socket, uint64_t user_buffer, size_t count,
                         savanxp_sockaddr_in* peer, uint32_t timeout_ms, bool nonblocking,
                         size_t* packet_size) {
    if (!socket || !socket->in_use || socket->type != SAVANXP_SOCK_DGRAM ||
        (count && !process::validate_user_range(user_buffer, count, true))) {
        return negative_error(SX_EINVAL);
    }
    if (socket->route_error) return socket->route_error;
    if (socket->asynchronous) {
        const int result = prepare_interface();
        if (result < 0) {
            return result;
        }
    } else if (!bring_up()) {
        return negative_error(nic::present() ? SX_EIO : SX_ENODEV);
    }

    const int bind_result = ensure_socket_bound(socket);
    if (bind_result < 0) {
        return bind_result;
    }

    const uint64_t start_ms = monotonic_ms();
    while (true) {
        net_pump();

        net::UdpPacket packet = {};
        if (dequeue_udp_packet(*socket, packet)) {
            const size_t to_copy = packet.length < count ? packet.length : count;
            if (to_copy && !process::copy_to_user(user_buffer, packet.data, to_copy)) {
                return negative_error(SX_EINVAL);
            }
            if (peer) *peer = {packet.source_ip, packet.source_port, 0};
            if (packet_size) *packet_size = packet.wire_length;
            return static_cast<int>(to_copy);
        }

        if (nonblocking) {
            return negative_error(SX_EAGAIN);
        }

        if (timeout_ms != 0) {
            const uint64_t now_ms = monotonic_ms();
            if (now_ms - start_ms >= timeout_ms) {
                return negative_error(SX_ETIMEDOUT);
            }
        }
        if (wait_for_tick()) {
            return negative_error(SX_EINTR);
        }
    }
}

int wait_for_send_window(net::Socket& socket) {
    const uint64_t start_ms = monotonic_ms();
    while (socket.tx_pending) {
        net_pump();
        if (!socket.tx_pending) {
            break;
        }
        if (socket.aborted) {
            return tcp_abort_error(socket);
        }
        // Without an application deadline, the retransmission budget aborts
        // after about 17 seconds and preserves the transport error.
        if (socket.send_timeout_ms != 0 && monotonic_ms() - start_ms >= socket.send_timeout_ms) {
            return negative_error(SX_ETIMEDOUT);
        }
        if (wait_for_tick()) {
            return negative_error(SX_EINTR);
        }
    }
    return socket.aborted ? tcp_abort_error(socket) : 0;
}

int read_socket_bytes_locked(net::Socket* socket, uint8_t* output, size_t count, bool nonblocking) {
    if (socket == nullptr || !socket->in_use || socket->type != SAVANXP_SOCK_STREAM || output == nullptr || count == 0) {
        return count == 0 ? 0 : negative_error(SX_EBADF);
    }
    if (!socket->connected && socket->rx_size == 0) {
        if (socket->aborted) {
            return tcp_abort_error(*socket);
        }
        if (socket->fin_received) {
            return 0;
        }
        return negative_error(socket->tcp_state == net::TcpState::syn_sent ? SX_EAGAIN : SX_EBADF);
    }
    const uint64_t start_ms = monotonic_ms();
    while (socket->rx_size == 0) {
        net_pump();
        if (socket->rx_size != 0) {
            break;
        }
        if (socket->aborted) {
            return tcp_abort_error(*socket);
        }
        if (socket->fin_received) {
            return 0;
        }
        if (nonblocking) {
            return negative_error(SX_EAGAIN);
        }
        if (socket->recv_timeout_ms != 0 && monotonic_ms() - start_ms >= socket->recv_timeout_ms) {
            return negative_error(SX_ETIMEDOUT);
        }
        if (wait_for_tick()) {
            return negative_error(SX_EINTR);
        }
    }

    const uint16_t window_before = socket->advertised_window;
    const size_t copied = dequeue_tcp_bytes(*socket, output, count < net::kTcpSegmentMax ? count : net::kTcpSegmentMax);
    const size_t free_after = tcp_rx_free(*socket);
    if (socket->connected &&
        window_before < kTcpMinUsefulWindow &&
        free_after >= kTcpMinUsefulWindow &&
        free_after > window_before) {
        ++g_tcp_stats.window_updates;
        tcp_send_ack(*socket);
    }
    return static_cast<int>(copied);
}

int read_socket_locked(net::Socket* socket, uint64_t user_buffer, size_t count, bool nonblocking) {
    if (!process::validate_user_range(user_buffer, count, true)) {
        return negative_error(SX_EINVAL);
    }

    uint8_t scratch[net::kTcpSegmentMax] = {};
    const int received = read_socket_bytes_locked(socket, scratch, count, nonblocking);
    if (received <= 0) {
        return received;
    }
    if (!process::copy_to_user(user_buffer, scratch, static_cast<size_t>(received))) {
        return negative_error(SX_EINVAL);
    }
    return received;
}

int write_socket_locked(net::Socket* socket, uint64_t user_buffer, size_t count, bool nonblocking) {
    if (socket == nullptr || !socket->in_use || socket->type != SAVANXP_SOCK_STREAM) {
        return negative_error(SX_EBADF);
    }
    if (socket->aborted) {
        return tcp_abort_error(*socket);
    }
    if (!socket->connected) {
        return negative_error(socket->tcp_state == net::TcpState::syn_sent ? SX_EAGAIN : SX_EBADF);
    }
    if (count == 0) {
        return 0;
    }
    if (!process::validate_user_range(user_buffer, count, false)) {
        return negative_error(SX_EINVAL);
    }
    if (count > net::kTcpSegmentMax) {
        count = net::kTcpSegmentMax;
    }

    if (socket->tx_pending) {
        if (nonblocking) {
            return negative_error(SX_EAGAIN);
        }
        const int drained = wait_for_send_window(*socket);
        if (drained < 0) {
            return drained;
        }
    }

    // A blocking writer releases Rank::net and the kernel lock while sleeping.
    // Another operation may have reset the stream before it resumes.
    if (socket->aborted) {
        return tcp_abort_error(*socket);
    }
    uint8_t payload[net::kTcpSegmentMax] = {};
    if (!process::copy_from_user(payload, user_buffer, count)) {
        return negative_error(SX_EINVAL);
    }

    if (!tcp_arm_segment(*socket, kTcpFlagAck | kTcpFlagPsh, payload, count, socket->send_next, static_cast<uint32_t>(count))) {
        return socket->aborted ? tcp_abort_error(*socket) : negative_error(SX_EIO);
    }
    socket->send_next += static_cast<uint32_t>(count);

    if (nonblocking) {
        return static_cast<int>(count);
    }

    const int flushed = wait_for_send_window(*socket);
    if (flushed < 0) {
        return flushed;
    }
    return static_cast<int>(count);
}

} // namespace
