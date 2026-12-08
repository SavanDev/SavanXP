#pragma once

#include <stddef.h>
#include <stdint.h>

struct savanxp_sockaddr_in;

namespace process {
struct Process;
}

namespace net {

struct Socket;
constexpr size_t kMaxUdpPayload = 1024;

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
