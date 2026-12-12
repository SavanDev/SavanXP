/* <netdb.h>: getaddrinfo and gethostbyname (docs/net/NETWORKING.md, "Name
 * resolution"). The resolver behind them is SUN's sxndns written against POSIX
 * sockets: the same wire module (system/runtime/sxndns_message.c), the same
 * budgets and the same rules about which replies are believed. What it does
 * not keep is the cache: like a C library on other systems, each call asks.
 *
 * The runtime's own entry points (sx_socket, sx_close, ...) are called rather
 * than the public names, which are weak and a program may replace. */

#include <netdb.h>

#include <errno.h>
#include <stdint.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include "savanxp/libc.h"
#include "shared/sxndns_message.h"
#include "sx_thread.h"

int sx_socket(int domain, int type, int protocol);
int sx_connect(int fd, const struct sockaddr* address, socklen_t address_length);
ssize_t sx_sendto(int fd, const void* buffer, size_t count, int flags, const struct sockaddr* address, socklen_t address_length);
ssize_t sx_recvfrom(int fd, void* buffer, size_t count, int flags, struct sockaddr* address, socklen_t* address_length);
int sx_setsockopt(int fd, int level, int option_name, const void* option_value, socklen_t option_length);
int sx_close(int fd);
char* sx_getenv(const char* name);
int sx_clock_gettime(int clock_id, struct timespec* value);
int sx_getentropy(void* buffer, size_t length);
int sx_usleep(unsigned long microseconds);
void* sx_malloc(size_t size);
void* sx_calloc(size_t count, size_t size);
void sx_free(void* pointer);
void* sx_memcpy(void* destination, const void* source, size_t count);
void* sx_memset(void* destination, int value, size_t count);
size_t sx_strlen(const char* text);
int sx_strcmp(const char* left, const char* right);
unsigned long sx_htonl(unsigned long value);
unsigned short sx_htons(unsigned short value);

/* QEMU user-mode networking's DNS, what the stack uses without DHCP. */
#define NETDB_DEFAULT_SERVER 0x0A000203u
#define NETDB_DEFAULT_PORT 53u
#define NETDB_LOOPBACK 0x7F000001u

/* The budgets of include/sxn/sxndns.h, in milliseconds. */
#define NETDB_ROUTE_MS 6000u
#define NETDB_REPLY_MS 2000u
#define NETDB_ATTEMPTS 2
#define NETDB_ALIAS_QUERIES 4

/* What one resolution ends in, before getaddrinfo or gethostbyname turn it
 * into their own codes. */
enum netdb_status {
    NETDB_OK = 0,
    NETDB_NO_SUCH_NAME,
    NETDB_NO_ADDRESS,
    NETDB_BAD_NAME,
    NETDB_TIMEOUT,
    NETDB_SERVER_FAILURE,
    NETDB_BAD_REPLY,
    NETDB_NETWORK,
    NETDB_MEMORY,
};

struct netdb_server {
    uint32_t ipv4;
    uint16_t port;
};

/* ---- time and identifiers --------------------------------------------------- */

static uint64_t now_ms(void) {
    struct timespec value;
    if (sx_clock_gettime(CLOCK_MONOTONIC, &value) != 0) {
        return 0;
    }
    return (uint64_t)value.tv_sec * 1000u + (uint64_t)value.tv_nsec / 1000000u;
}

static uint16_t next_txid(void) {
    static uint32_t counter;
    uint16_t txid = 0;
    if (sx_getentropy(&txid, sizeof(txid)) != 0) {
        txid = (uint16_t)(now_ms() * 2654435761u + ++counter * 40503u);
    }
    return txid;
}

/* ---- the server ---------------------------------------------------------------- */

static int parse_decimal(const char* text, size_t length, unsigned limit, unsigned* value) {
    unsigned result = 0;
    if (length == 0 || length > 5) {
        return -1;
    }
    for (size_t index = 0; index < length; ++index) {
        if (text[index] < '0' || text[index] > '9') {
            return -1;
        }
        result = result * 10u + (unsigned)(text[index] - '0');
    }
    if (result > limit) {
        return -1;
    }
    *value = result;
    return 0;
}

/* Strict dotted-quad: four decimal parts of at most three digits, nothing
 * after them. The same rule as sxndns_parse_ipv4. 0 or -1. */
static int parse_ipv4(const char* text, size_t length, uint32_t* ipv4) {
    uint32_t result = 0;
    size_t cursor = 0;
    for (int part = 0; part < 4; ++part) {
        size_t start = cursor;
        unsigned value = 0;
        while (cursor < length && text[cursor] >= '0' && text[cursor] <= '9') {
            cursor += 1;
        }
        if (cursor - start > 3 || parse_decimal(text + start, cursor - start, 255u, &value) != 0) {
            return -1;
        }
        result = (result << 8) | value;
        if (part < 3) {
            if (cursor >= length || text[cursor] != '.') {
                return -1;
            }
            cursor += 1;
        }
    }
    if (cursor != length) {
        return -1;
    }
    *ipv4 = result;
    return 0;
}

/* SAVANXP_DNS_SERVER, "a.b.c.d" or "a.b.c.d:port". 0 or -1. */
static int parse_server(const char* text, struct netdb_server* server) {
    size_t length = sx_strlen(text);
    size_t colon = length;
    unsigned port = NETDB_DEFAULT_PORT;
    for (size_t index = 0; index < length; ++index) {
        if (text[index] == ':') {
            colon = index;
            break;
        }
    }
    if (parse_ipv4(text, colon, &server->ipv4) != 0 || server->ipv4 == 0) {
        return -1;
    }
    if (colon < length &&
        (parse_decimal(text + colon + 1, length - colon - 1, 65535u, &port) != 0 || port == 0)) {
        return -1;
    }
    server->port = (uint16_t)port;
    return 0;
}

/* The server to ask: the environment's, or /dev/net0's. A DHCP lease still
 * being negotiated is waited for, within the route budget. */
static enum netdb_status find_server(struct netdb_server* server) {
    const char* configured = sx_getenv("SAVANXP_DNS_SERVER");
    uint64_t deadline;
    uint32_t ipv4 = 0;
    long device;
    long status;

    if (configured != 0 && configured[0] != '\0') {
        return parse_server(configured, server) == 0 ? NETDB_OK : NETDB_NETWORK;
    }
    device = savanxp_open_mode("/dev/net0", SAVANXP_OPEN_READ);
    if (device < 0) {
        return NETDB_NETWORK;
    }
    deadline = now_ms() + NETDB_ROUTE_MS;
    while ((status = savanxp_ioctl((int)device, NET_IOC_GET_DNS, (unsigned long)&ipv4)) == -SAVANXP_EAGAIN &&
           now_ms() < deadline) {
        sx_usleep(50000);
    }
    savanxp_close((int)device);
    if (status == -SAVANXP_ENOSYS || status == -SAVANXP_EACCES) {
        ipv4 = NETDB_DEFAULT_SERVER; /* a kernel with only the static settings */
    } else if (status < 0 || ipv4 == 0) {
        return NETDB_NETWORK;
    }
    server->ipv4 = ipv4;
    server->port = NETDB_DEFAULT_PORT;
    return NETDB_OK;
}

static void endpoint(struct sockaddr_in* out, uint32_t ipv4, uint16_t port) {
    sx_memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = sx_htons(port);
    out->sin_addr.s_addr = (in_addr_t)sx_htonl(ipv4);
}

static int set_timeout(int fd, int option, uint64_t deadline) {
    uint64_t now = now_ms();
    unsigned long remaining = now >= deadline ? 1u : (unsigned long)(deadline - now);
    return sx_setsockopt(fd, SOL_SOCKET, option, &remaining, sizeof(remaining));
}

/* ---- asking ---------------------------------------------------------------------- */

/* A truncated reply, asked again over TCP within what is left of the attempt. */
static enum netdb_status ask_over_tcp(const struct netdb_server* server, const unsigned char* query,
                                      size_t query_length, uint64_t deadline, unsigned char* scratch,
                                      struct sxndns_answer* answer) {
    struct sockaddr_in peer;
    size_t have = 0;
    size_t sent = 0;
    long framed = 0;
    int fd = sx_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (fd < 0) {
        return NETDB_NETWORK;
    }
    endpoint(&peer, server->ipv4, server->port);
    set_timeout(fd, SO_SNDTIMEO, deadline);
    if (sx_connect(fd, (const struct sockaddr*)&peer, sizeof(peer)) != 0) {
        sx_close(fd);
        return errno == ETIMEDOUT ? NETDB_TIMEOUT : NETDB_NETWORK;
    }
    scratch[0] = (unsigned char)(query_length >> 8);
    scratch[1] = (unsigned char)query_length;
    sx_memcpy(scratch + 2, query, query_length);
    while (sent < query_length + 2) {
        ssize_t written = sx_sendto(fd, scratch + sent, query_length + 2 - sent, 0, 0, 0);
        if (written <= 0) {
            sx_close(fd);
            return NETDB_NETWORK;
        }
        sent += (size_t)written;
    }
    while ((framed = sxndns_tcp_frame(scratch, have, SXNDNS_TCP_MESSAGE_CAP + 2)) == 0) {
        ssize_t got;
        if (now_ms() >= deadline) {
            sx_close(fd);
            return NETDB_TIMEOUT;
        }
        set_timeout(fd, SO_RCVTIMEO, deadline);
        got = sx_recvfrom(fd, scratch + have, SXNDNS_TCP_MESSAGE_CAP + 2 - have, 0, 0, 0);
        if (got < 0) {
            sx_close(fd);
            return errno == ETIMEDOUT || errno == EAGAIN ? NETDB_TIMEOUT : NETDB_NETWORK;
        }
        if (got == 0) {
            sx_close(fd);
            return NETDB_BAD_REPLY; /* the server closed before the whole reply */
        }
        have += (size_t)got;
    }
    sx_close(fd);
    if (framed < 0 || sxndns_parse_reply(scratch + 2, (size_t)framed, query, query_length, answer) != 0 ||
        answer->outcome == SXNDNS_OUTCOME_TRUNCATED) {
        return NETDB_BAD_REPLY;
    }
    return NETDB_OK;
}

/* One A/IN question about `name`: two attempts over UDP, each with a new
 * transaction ID, then TCP when the reply is truncated. */
static enum netdb_status ask(const struct netdb_server* server, const char* name, unsigned char* scratch,
                             struct sxndns_answer* answer) {
    unsigned char query[SXNDNS_UDP_MESSAGE_CAP];
    size_t query_length = 0;
    struct sockaddr_in peer;
    enum netdb_status result = NETDB_TIMEOUT;
    int saw_bad = 0;
    int fd = sx_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

    if (fd < 0) {
        return NETDB_NETWORK;
    }
    endpoint(&peer, server->ipv4, server->port);
    for (int attempt = 0; attempt < NETDB_ATTEMPTS; ++attempt) {
        uint64_t deadline;

        if (sxndns_encode_query(name, next_txid(), query, sizeof(query), &query_length) != 0) {
            result = NETDB_BAD_NAME;
            break;
        }
        if (sx_sendto(fd, query, query_length, 0, (const struct sockaddr*)&peer, sizeof(peer)) < 0) {
            result = NETDB_NETWORK;
            break;
        }
        deadline = now_ms() + NETDB_REPLY_MS;
        while (now_ms() < deadline) {
            struct sockaddr_in from;
            socklen_t from_length = sizeof(from);
            ssize_t got;
            int parsed;

            set_timeout(fd, SO_RCVTIMEO, deadline);
            got = sx_recvfrom(fd, scratch, SXNDNS_UDP_MESSAGE_CAP, 0, (struct sockaddr*)&from, &from_length);
            if (got < 0) {
                if (errno == ETIMEDOUT || errno == EAGAIN) {
                    break; /* the next attempt, with a new transaction ID */
                }
                sx_close(fd);
                return NETDB_NETWORK;
            }
            /* Only the server's own address and port is believed. */
            if (from.sin_addr.s_addr != peer.sin_addr.s_addr || from.sin_port != peer.sin_port) {
                continue;
            }
            parsed = sxndns_parse_reply(scratch, (size_t)got, query, query_length, answer);
            if (parsed == -1) {
                continue; /* someone else's reply */
            }
            if (parsed != 0) {
                saw_bad = 1; /* keep waiting: the real reply may still come */
                continue;
            }
            sx_close(fd);
            if (answer->outcome == SXNDNS_OUTCOME_TRUNCATED) {
                return ask_over_tcp(server, query, query_length, deadline, scratch, answer);
            }
            return NETDB_OK;
        }
    }
    sx_close(fd);
    if (result == NETDB_TIMEOUT && saw_bad) {
        result = NETDB_BAD_REPLY;
    }
    return result;
}

/* Resolves `name` into *ipv4, writing the name the address belongs to (the end
 * of its CNAME chain) into `canonical`, which holds SXNDNS_NAME_CAP bytes. */
static enum netdb_status resolve(const char* name, int numeric_only, uint32_t* ipv4, char* canonical) {
    char current[SXNDNS_NAME_CAP];
    struct sxndns_answer answer;
    struct netdb_server server;
    unsigned char* scratch;
    enum netdb_status result;
    size_t length = sx_strlen(name);

    if (parse_ipv4(name, length, ipv4) == 0) {
        if (length < SXNDNS_NAME_CAP) {
            sx_memcpy(canonical, name, length + 1);
        }
        return NETDB_OK;
    }
    if (numeric_only || sxndns_normalize_name(name, current, sizeof(current)) != 0) {
        return NETDB_BAD_NAME;
    }
    /* RFC 6761: localhost is the loopback address, whatever a server says. */
    if (sx_strcmp(current, "localhost") == 0) {
        *ipv4 = NETDB_LOOPBACK;
        sx_memcpy(canonical, current, sx_strlen(current) + 1);
        return NETDB_OK;
    }
    result = find_server(&server);
    if (result != NETDB_OK) {
        return result;
    }
    scratch = (unsigned char*)sx_malloc(SXNDNS_TCP_MESSAGE_CAP + 2);
    if (scratch == 0) {
        return NETDB_MEMORY;
    }
    result = NETDB_BAD_REPLY; /* an alias chain longer than this follows */
    for (int question = 0; question <= NETDB_ALIAS_QUERIES; ++question) {
        enum netdb_status asked = ask(&server, current, scratch, &answer);
        if (asked != NETDB_OK) {
            result = asked;
            break;
        }
        if (answer.outcome == SXNDNS_OUTCOME_ADDRESS) {
            *ipv4 = answer.ipv4;
            sx_memcpy(canonical, answer.alias, sx_strlen(answer.alias) + 1);
            result = NETDB_OK;
            break;
        }
        if (answer.outcome == SXNDNS_OUTCOME_ALIAS) {
            /* The alias came off the wire: it must be a name we would ask. */
            if (sxndns_normalize_name(answer.alias, current, sizeof(current)) != 0) {
                break;
            }
            continue;
        }
        result = answer.outcome == SXNDNS_OUTCOME_NO_SUCH_NAME ? NETDB_NO_SUCH_NAME
               : answer.outcome == SXNDNS_OUTCOME_NO_ADDRESS ? NETDB_NO_ADDRESS
               : answer.outcome == SXNDNS_OUTCOME_SERVER_FAILURE ? NETDB_SERVER_FAILURE
               : NETDB_BAD_REPLY;
        break;
    }
    sx_free(scratch);
    return result;
}

/* ---- getaddrinfo ------------------------------------------------------------------ */

#define NETDB_KNOWN_FLAGS (AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST | AI_NUMERICSERV | AI_ADDRCONFIG | \
                           AI_V4MAPPED | AI_ALL)

/* One entry and its address in one allocation, so freeaddrinfo frees each
 * entry once; the canonical name, on the first entry only, is its own. */
struct netdb_entry {
    struct addrinfo info;
    struct sockaddr_in address;
};

static int status_to_eai(enum netdb_status status) {
    switch (status) {
        case NETDB_OK: return 0;
        case NETDB_NO_SUCH_NAME:
        case NETDB_NO_ADDRESS:
        case NETDB_BAD_NAME: return EAI_NONAME;
        case NETDB_TIMEOUT:
        case NETDB_SERVER_FAILURE: return EAI_AGAIN;
        case NETDB_MEMORY: return EAI_MEMORY;
        case NETDB_NETWORK:
        case NETDB_BAD_REPLY:
        default: return EAI_FAIL;
    }
}

void sx_freeaddrinfo(struct addrinfo* list);

int sx_getaddrinfo(const char* node, const char* service, const struct addrinfo* hints, struct addrinfo** result) {
    static const int kTypes[2] = {SOCK_STREAM, SOCK_DGRAM};
    static const int kProtocols[2] = {IPPROTO_TCP, IPPROTO_UDP};
    char canonical[SXNDNS_NAME_CAP];
    int flags = hints != 0 ? hints->ai_flags : 0;
    int family = hints != 0 ? hints->ai_family : AF_UNSPEC;
    int socktype = hints != 0 ? hints->ai_socktype : 0;
    int protocol = hints != 0 ? hints->ai_protocol : 0;
    unsigned port = 0;
    uint32_t ipv4 = 0;
    struct addrinfo* first = 0;
    struct addrinfo** tail = &first;

    if (result == 0) {
        return EAI_SYSTEM;
    }
    *result = 0;
    if ((node == 0 || node[0] == '\0') && (service == 0 || service[0] == '\0')) {
        return EAI_NONAME;
    }
    if ((flags & ~NETDB_KNOWN_FLAGS) != 0 || ((flags & AI_CANONNAME) != 0 && node == 0)) {
        return EAI_BADFLAGS;
    }
    if (family != AF_UNSPEC && family != AF_INET) {
        return EAI_FAMILY;
    }
    if (socktype != 0 && socktype != SOCK_STREAM && socktype != SOCK_DGRAM) {
        return EAI_SOCKTYPE;
    }
    if (protocol != 0 && !(protocol == IPPROTO_TCP && socktype != SOCK_DGRAM) &&
        !(protocol == IPPROTO_UDP && socktype != SOCK_STREAM)) {
        return EAI_SOCKTYPE;
    }
    if (service != 0 && service[0] != '\0' &&
        parse_decimal(service, sx_strlen(service), 65535u, &port) != 0) {
        return EAI_SERVICE; /* no services database: a port number only */
    }

    canonical[0] = '\0';
    if (node == 0 || node[0] == '\0') {
        ipv4 = (flags & AI_PASSIVE) != 0 ? INADDR_ANY : NETDB_LOOPBACK;
    } else {
        int code = status_to_eai(resolve(node, (flags & AI_NUMERICHOST) != 0, &ipv4, canonical));
        if (code != 0) {
            return code;
        }
    }

    for (int index = 0; index < 2; ++index) {
        struct netdb_entry* entry;
        if ((socktype != 0 && socktype != kTypes[index]) || (protocol != 0 && protocol != kProtocols[index])) {
            continue;
        }
        entry = (struct netdb_entry*)sx_calloc(1, sizeof(*entry));
        if (entry == 0) {
            goto out_of_memory;
        }
        endpoint(&entry->address, ipv4, (uint16_t)port);
        entry->info.ai_flags = flags;
        entry->info.ai_family = AF_INET;
        entry->info.ai_socktype = kTypes[index];
        entry->info.ai_protocol = kProtocols[index];
        entry->info.ai_addrlen = sizeof(entry->address);
        entry->info.ai_addr = (struct sockaddr*)&entry->address;
        *tail = &entry->info;
        tail = &entry->info.ai_next;
        if (first == &entry->info && (flags & AI_CANONNAME) != 0) {
            size_t length = sx_strlen(canonical);
            entry->info.ai_canonname = (char*)sx_malloc(length + 1);
            if (entry->info.ai_canonname == 0) {
                goto out_of_memory;
            }
            sx_memcpy(entry->info.ai_canonname, canonical, length + 1);
        }
    }
    *result = first;
    return 0;

out_of_memory:
    sx_freeaddrinfo(first);
    return EAI_MEMORY;
}

void sx_freeaddrinfo(struct addrinfo* list) {
    while (list != 0) {
        struct addrinfo* next = list->ai_next;
        sx_free(list->ai_canonname);
        sx_free(list); /* the entry and its address: struct netdb_entry */
        list = next;
    }
}

const char* sx_gai_strerror(int code) {
    switch (code) {
        case 0: return "Success";
        case EAI_BADFLAGS: return "Invalid flags";
        case EAI_NONAME: return "Name does not resolve";
        case EAI_AGAIN: return "Temporary failure in name resolution";
        case EAI_FAIL: return "Non-recoverable failure in name resolution";
        case EAI_FAMILY: return "Address family not supported";
        case EAI_SOCKTYPE: return "Socket type not supported";
        case EAI_SERVICE: return "Service not supported for socket type";
        case EAI_MEMORY: return "Out of memory";
        case EAI_SYSTEM: return "System error";
        case EAI_OVERFLOW: return "Buffer overflow";
        default: return "Unknown error";
    }
}

/* ---- gethostbyname ---------------------------------------------------------------- */

static int g_h_errno_early = 0;

int* sx_h_errno_location(void) {
    return sx_tls_ready ? &sx_tcb_self()->h_errno_value : &g_h_errno_early;
}

/* gethostbyname's one result. POSIX lets it be shared; it is per process,
 * overwritten by the next call from any thread, under a lock so that two
 * threads never see it half written. */
static struct sx_lock g_hostent_lock = SX_LOCK_INIT;
static struct {
    struct hostent entry;
    char name[SXNDNS_NAME_CAP];
    char* aliases[1];
    char* addresses[2];
    in_addr_t address;
} g_hostent;

struct hostent* sx_gethostbyname(const char* name) {
    char canonical[SXNDNS_NAME_CAP];
    uint32_t ipv4 = 0;
    enum netdb_status status;

    if (name == 0) {
        *sx_h_errno_location() = HOST_NOT_FOUND;
        return 0;
    }
    status = resolve(name, 0, &ipv4, canonical);
    if (status != NETDB_OK) {
        *sx_h_errno_location() = status == NETDB_NO_SUCH_NAME || status == NETDB_BAD_NAME ? HOST_NOT_FOUND
                               : status == NETDB_NO_ADDRESS ? NO_DATA
                               : status == NETDB_TIMEOUT || status == NETDB_SERVER_FAILURE ? TRY_AGAIN
                               : NO_RECOVERY;
        return 0;
    }
    sx_lock_acquire(&g_hostent_lock);
    sx_memcpy(g_hostent.name, canonical, sx_strlen(canonical) + 1);
    g_hostent.aliases[0] = 0;
    g_hostent.address = (in_addr_t)sx_htonl(ipv4);
    g_hostent.addresses[0] = (char*)&g_hostent.address;
    g_hostent.addresses[1] = 0;
    g_hostent.entry.h_name = g_hostent.name;
    g_hostent.entry.h_aliases = g_hostent.aliases;
    g_hostent.entry.h_addrtype = AF_INET;
    g_hostent.entry.h_length = (int)sizeof(in_addr_t);
    g_hostent.entry.h_addr_list = g_hostent.addresses;
    sx_lock_release(&g_hostent_lock);
    return &g_hostent.entry;
}

const char* sx_hstrerror(int code) {
    switch (code) {
        case 0: return "Resolver Error 0 (no error)";
        case HOST_NOT_FOUND: return "Unknown host";
        case TRY_AGAIN: return "Host name lookup failure";
        case NO_RECOVERY: return "Unknown server error";
        case NO_DATA: return "No address associated with name";
        default: return "Unknown resolver error";
    }
}

__attribute__((weak, alias("sx_getaddrinfo"))) int getaddrinfo(const char* node, const char* service,
                                                               const struct addrinfo* hints, struct addrinfo** result);
__attribute__((weak, alias("sx_freeaddrinfo"))) void freeaddrinfo(struct addrinfo* list);
__attribute__((weak, alias("sx_gai_strerror"))) const char* gai_strerror(int code);
__attribute__((weak, alias("sx_gethostbyname"))) struct hostent* gethostbyname(const char* name);
__attribute__((weak, alias("sx_hstrerror"))) const char* hstrerror(int code);
__attribute__((weak, alias("sx_h_errno_location"))) int* __h_errno_location(void);
