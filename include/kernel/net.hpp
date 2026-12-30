#pragma once

#include <stddef.h>
#include <stdint.h>

struct savanxp_sockaddr_in;

namespace device {
struct Device;
}
namespace object {
struct Header;
}
namespace process {
struct Process;
}

namespace net {

struct Socket;
constexpr size_t kMaxUdpPayload = 1024;

// Serializes the network stack, NIC dispatcher and network drivers under
// Rank::net (SMP_ROADMAP.md, slice 5.7c). Publishes atomic socket readiness
// flags and drains deferred IUD event signals on release.
class ScopedNetLock {
public:
    ScopedNetLock();
    ~ScopedNetLock();
    ScopedNetLock(const ScopedNetLock&) = delete;
    ScopedNetLock& operator=(const ScopedNetLock&) = delete;

private:
    uint64_t start_;
};

// Non-blocking acquisition for the BSP tick's net::tick(): skips when another
// core is already pumping or operating on the network stack.
class ScopedTryNetLock {
public:
    ScopedTryNetLock();
    ~ScopedTryNetLock();
    ScopedTryNetLock(const ScopedTryNetLock&) = delete;
    ScopedTryNetLock& operator=(const ScopedTryNetLock&) = delete;
    bool acquired() const { return acquired_; }

private:
    uint64_t start_;
    bool acquired_;
};

// Temporarily drops Rank::net (if held on this core) around a blocking
// smp::wait_for_interrupt(), draining deferred host event signals before
// sleeping and reacquiring Rank::net on wakeup.
class ScopedNetUnlock {
public:
    ScopedNetUnlock();
    ~ScopedNetUnlock();
    ScopedNetUnlock(const ScopedNetUnlock&) = delete;
    ScopedNetUnlock& operator=(const ScopedNetUnlock&) = delete;

private:
    bool was_held_;
};

// Queues an object::EventObject wakeup to run right after Rank::net is
// released so IUD proxy notifications never take scheduler/BKL locks while
// holding Rank::net.
void defer_object_signal(object::Header* header);
void report_net_lock_stats(uint64_t window_cycles, uint32_t core_count, uint64_t tsc_khz);
bool is_net_device(const device::Device* dev);
bool ioctl_unlocked_eligible(uint64_t request);

void initialize();
void interface_lost();
bool ready();
bool present();
void poll();
// The BSP tick's share: protocol timers every tick, the NIC as
// nic::poll_from_tick() decides.
void tick();
int create_socket(uint32_t domain, uint32_t type, uint32_t protocol, Socket*& out_socket, bool asynchronous = false);
void close_socket(Socket* socket);
int bind_ipv4(Socket* socket, const savanxp_sockaddr_in& address);
bool socket_bound(const Socket* socket);
int bind_socket(Socket* socket, uint64_t user_address);
int connect_socket(Socket* socket, uint64_t user_address, uint32_t timeout_ms, bool nonblocking = false);
int connect_ipv4(Socket* socket, uint32_t ipv4, uint16_t port, uint32_t timeout_ms, bool nonblocking);
int socket_status(const Socket* socket);
// The socket's own address and port, as getsockname reports them, and the
// peer of a connected stream (false when there is none).
bool socket_local_endpoint(const Socket* socket, savanxp_sockaddr_in& endpoint);
bool socket_remote_endpoint(const Socket* socket, savanxp_sockaddr_in& endpoint);
int sendto_socket(Socket* socket, uint64_t user_buffer, size_t count, uint64_t user_address, bool nonblocking);
int sendto_ipv4(Socket* socket, uint64_t user_buffer, size_t count,
                const savanxp_sockaddr_in& address);
int recvfrom_ipv4(Socket* socket, uint64_t user_buffer, size_t count,
                  savanxp_sockaddr_in* peer, uint32_t timeout_ms, bool nonblocking,
                  size_t* packet_size = nullptr);
int recvfrom_socket(Socket* socket, uint64_t user_buffer, size_t count, uint64_t user_address, uint32_t timeout_ms, bool nonblocking);
int read_socket(Socket* socket, uint64_t user_buffer, size_t count, bool nonblocking);
int read_socket_bytes(Socket* socket, uint8_t* output, size_t count, bool nonblocking);
int write_socket(Socket* socket, uint64_t user_buffer, size_t count, bool nonblocking);
int set_socket_option(Socket* socket, uint32_t option, uint64_t value);
uint32_t socket_recv_timeout_ms(const Socket* socket);
bool socket_can_read(const Socket* socket);
bool socket_can_write(const Socket* socket);
bool socket_has_error(const Socket* socket);
bool socket_has_hangup(const Socket* socket);

} // namespace net
