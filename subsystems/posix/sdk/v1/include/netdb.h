#pragma once

/* Name resolution for POSIX programs (docs/net/NETWORKING.md, "Name
 * resolution"): getaddrinfo and gethostbyname over the same DNS wire format
 * as SUN's sxndns.
 *
 * A name is IPv4 only. Numeric IPv4 and "localhost" never touch the network;
 * anything else is one A/IN question over UDP to the system DNS server
 * (/dev/net0's, from DHCP or the static settings), retried once, asked again
 * over TCP when the reply comes back truncated, with CNAME chains followed.
 * Replies are believed only from the server's own address and port, for this
 * transaction and this question. Nothing is cached between calls.
 *
 * SAVANXP_DNS_SERVER="a.b.c.d" or "a.b.c.d:port" in the environment sends the
 * questions to another server, for tests and for a network whose DNS the
 * stack does not know.
 *
 * A service is a decimal port: there is no services database.
 */

#include <stddef.h>

#include "sys/socket.h"
#include "sys/types.h"

#ifdef __cplusplus
extern "C" {
#endif

struct addrinfo {
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    socklen_t ai_addrlen;
    struct sockaddr* ai_addr;
    char* ai_canonname;
    struct addrinfo* ai_next;
};

/* ai_flags */
#define AI_PASSIVE 0x0001     /* no node: the wildcard address, for bind() */
#define AI_CANONNAME 0x0002   /* fill ai_canonname of the first entry */
#define AI_NUMERICHOST 0x0004 /* the node must be numeric: never ask DNS */
#define AI_NUMERICSERV 0x0400 /* the service must be numeric (it always is) */
#define AI_ADDRCONFIG 0x0020  /* accepted; IPv4 is the only family */
#define AI_V4MAPPED 0x0008    /* accepted; there is no IPv6 */
#define AI_ALL 0x0010         /* accepted; there is no IPv6 */

/* getaddrinfo's results besides 0; gai_strerror names each one. */
#define EAI_BADFLAGS (-1)  /* a flag this resolver does not know */
#define EAI_NONAME (-2)    /* the name does not exist, has no address, or is not a host name */
#define EAI_AGAIN (-3)     /* no answer in time, or the server failed: try later */
#define EAI_FAIL (-4)      /* the server's replies were malformed or looped */
#define EAI_FAMILY (-6)    /* a family other than AF_UNSPEC or AF_INET */
#define EAI_SOCKTYPE (-7)  /* a socket type other than 0, SOCK_STREAM or SOCK_DGRAM */
#define EAI_SERVICE (-8)   /* the service is not a port number for that socket type */
#define EAI_MEMORY (-10)   /* out of memory */
#define EAI_SYSTEM (-11)   /* a system error: see errno */
#define EAI_OVERFLOW (-12) /* a buffer was too small */

int getaddrinfo(const char* node, const char* service, const struct addrinfo* hints, struct addrinfo** result);
void freeaddrinfo(struct addrinfo* list);
const char* gai_strerror(int code);

struct hostent {
    char* h_name;
    char** h_aliases;
    int h_addrtype;
    int h_length;
    char** h_addr_list;
};
#define h_addr h_addr_list[0]

/* h_errno after gethostbyname fails. */
#define HOST_NOT_FOUND 1 /* the name does not exist */
#define TRY_AGAIN 2      /* no answer in time, or the server failed */
#define NO_RECOVERY 3    /* malformed replies, or no network */
#define NO_DATA 4        /* the name exists but has no IPv4 address */
#define NO_ADDRESS NO_DATA

/* One per thread, like errno. */
int* __h_errno_location(void);
#define h_errno (*__h_errno_location())

/* The result lives in storage of the calling thread, overwritten by its next
 * call. NULL with h_errno set when the name cannot be resolved. */
struct hostent* gethostbyname(const char* name);
const char* hstrerror(int code);

#ifdef __cplusplus
}
#endif
