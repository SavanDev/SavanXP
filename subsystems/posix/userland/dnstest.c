/*
 * <netdb.h> in the guest: getaddrinfo and gethostbyname against the DNS
 * fixture of tools/dns_fixture.py, which tools/tcp_echo_server.py starts on the
 * host (10.0.2.2). The echo server's control channel says on which port
 * (DNS) and how often the fixture was asked about a name (DNSCOUNT), which is
 * how the test tells a question that reached the network from one that did not.
 *
 * The same names as nativetest's sxndns checks: one path of the resolver each
 * (docs/net/NETWORKING.md, "Name resolution").
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define HOST_IPV4 0x0A000202u /* the host, seen from QEMU's user-mode network */

static int g_failures = 0;

static void check_at(int ok, const char* what, int line) {
    if (!ok) {
        printf("dnstest: FAILED line %d: %s\n", line, what);
        g_failures += 1;
    }
}
#define check(condition) check_at((condition) != 0, #condition, __LINE__)

static unsigned long now_ms(void) {
    struct timespec value;
    clock_gettime(CLOCK_MONOTONIC, &value);
    return (unsigned long)value.tv_sec * 1000u + (unsigned long)value.tv_nsec / 1000000u;
}

/* One command on the control channel, one decimal line back. */
static unsigned control_number(int control, const char* command) {
    char byte = 0;
    unsigned value = 0;
    int digits = 0;
    if (send(control, command, strlen(command), 0) != (ssize_t)strlen(command)) {
        return 0xFFFFFFFFu;
    }
    while (recv(control, &byte, 1, 0) == 1 && byte >= '0' && byte <= '9' && digits < 10) {
        value = value * 10u + (unsigned)(byte - '0');
        digits += 1;
    }
    return byte == '\n' && digits > 0 ? value : 0xFFFFFFFFu;
}

static unsigned asked(int control, const char* name) {
    char command[96];
    snprintf(command, sizeof(command), "DNSCOUNT %s\n", name);
    return control_number(control, command);
}

/* The one IPv4 address getaddrinfo found for `name` with a stream hint, in
 * host order, or 0 with *code set. */
static unsigned long lookup(const char* name, int* code) {
    struct addrinfo hints;
    struct addrinfo* list = 0;
    unsigned long ipv4 = 0;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    *code = getaddrinfo(name, "80", &hints, &list);
    if (*code == 0 && list != 0) {
        ipv4 = ntohl(((struct sockaddr_in*)list->ai_addr)->sin_addr.s_addr);
        check(list->ai_next == 0);
        freeaddrinfo(list);
    }
    return ipv4;
}

static void test_without_network(void) {
    struct addrinfo hints;
    struct addrinfo* list = 0;
    struct sockaddr_in* address;
    int code = 0;

    /* Numeric addresses: one entry per socket type, the port in network order. */
    check(getaddrinfo("10.1.2.3", "8080", 0, &list) == 0);
    if (list != 0) {
        address = (struct sockaddr_in*)list->ai_addr;
        check(list->ai_family == AF_INET && list->ai_socktype == SOCK_STREAM && list->ai_protocol == IPPROTO_TCP);
        check(list->ai_addrlen == sizeof(struct sockaddr_in));
        check(address->sin_family == AF_INET && ntohs(address->sin_port) == 8080);
        check(ntohl(address->sin_addr.s_addr) == 0x0A010203u);
        check(list->ai_next != 0 && list->ai_next->ai_socktype == SOCK_DGRAM &&
              list->ai_next->ai_protocol == IPPROTO_UDP && list->ai_next->ai_next == 0);
        freeaddrinfo(list);
    }

    /* No node: the wildcard for bind(), the loopback address otherwise. */
    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_PASSIVE;
    hints.ai_socktype = SOCK_DGRAM;
    list = 0;
    check(getaddrinfo(0, "27015", &hints, &list) == 0 && list != 0 && list->ai_next == 0);
    if (list != 0) {
        check(((struct sockaddr_in*)list->ai_addr)->sin_addr.s_addr == htonl(INADDR_ANY));
        freeaddrinfo(list);
    }
    hints.ai_flags = 0;
    list = 0;
    check(getaddrinfo(0, "27015", &hints, &list) == 0 && list != 0);
    if (list != 0) {
        check(ntohl(((struct sockaddr_in*)list->ai_addr)->sin_addr.s_addr) == 0x7F000001u);
        freeaddrinfo(list);
    }

    /* localhost never reaches a server; AI_NUMERICHOST refuses any name. */
    check(lookup("localhost", &code) == 0x7F000001u && code == 0);
    check(lookup("LOCALHOST.", &code) == 0x7F000001u && code == 0);
    hints.ai_flags = AI_NUMERICHOST;
    hints.ai_socktype = 0;
    list = 0;
    check(getaddrinfo("localhost", 0, &hints, &list) == EAI_NONAME && list == 0);
    check(getaddrinfo("10.0.2.15", 0, &hints, &list) == 0 && list != 0);
    if (list != 0) {
        freeaddrinfo(list);
    }

    /* What the arguments themselves rule out. */
    memset(&hints, 0, sizeof(hints));
    list = 0;
    check(getaddrinfo(0, 0, &hints, &list) == EAI_NONAME);
    check(getaddrinfo("10.0.2.2", "http", &hints, &list) == EAI_SERVICE);
    check(getaddrinfo("10.0.2.2", "65536", &hints, &list) == EAI_SERVICE);
    hints.ai_family = 99;
    check(getaddrinfo("10.0.2.2", "80", &hints, &list) == EAI_FAMILY);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = 7;
    check(getaddrinfo("10.0.2.2", "80", &hints, &list) == EAI_SOCKTYPE);
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_TCP;
    check(getaddrinfo("10.0.2.2", "80", &hints, &list) == EAI_SOCKTYPE);
    hints.ai_socktype = 0;
    hints.ai_protocol = 0;
    hints.ai_flags = 0x4000;
    check(getaddrinfo("10.0.2.2", "80", &hints, &list) == EAI_BADFLAGS);
    hints.ai_flags = AI_CANONNAME;
    check(getaddrinfo(0, "80", &hints, &list) == EAI_BADFLAGS);
    check(lookup("a..savanxp", &code) == 0 && code == EAI_NONAME);
    check(lookup("a b.savanxp", &code) == 0 && code == EAI_NONAME);
    check(strcmp(gai_strerror(EAI_NONAME), "Name does not resolve") == 0);
    puts("dnstest: numeric addresses, localhost and bad arguments");
}

static void test_fixture(int control, unsigned dns_port) {
    struct addrinfo hints;
    struct addrinfo* list = 0;
    struct hostent* host;
    char server[32];
    unsigned long started;
    int code = 0;

    snprintf(server, sizeof(server), "10.0.2.2:%u", dns_port);
    check(setenv("SAVANXP_DNS_SERVER", server, 1) == 0);

    /* An answer, and no cache: the same name asks again. */
    check(lookup("test.savanxp", &code) == HOST_IPV4 && code == 0);
    check(asked(control, "test.savanxp") == 1);
    check(lookup("TEST.SavanXP.", &code) == HOST_IPV4 && code == 0);
    check(asked(control, "test.savanxp") == 2);
    puts("dnstest: getaddrinfo answers from the configured server");

    /* Aliases in one reply and across questions, with the canonical name. */
    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_CANONNAME;
    check(getaddrinfo("alias.savanxp", 0, &hints, &list) == 0 && list != 0);
    if (list != 0) {
        check(list->ai_canonname != 0 && strcmp(list->ai_canonname, "test.savanxp") == 0);
        check(list->ai_next != 0 && list->ai_next->ai_canonname == 0);
        freeaddrinfo(list);
    }
    check(lookup("chain.savanxp", &code) == HOST_IPV4 && code == 0);
    check(asked(control, "chain.savanxp") == 1);
    check(lookup("loop1.savanxp", &code) == 0 && code == EAI_FAIL);
    puts("dnstest: CNAME chains followed, loops refused");

    /* Truncated over UDP, asked again over TCP; a forged reply loses. */
    check(lookup("big.savanxp", &code) == 0x0A00020Au && code == 0);
    check(asked(control, "big.savanxp") == 2);
    check(lookup("spoof.savanxp", &code) == 0x0A00020Bu && code == 0);
    puts("dnstest: TCP after a truncated reply, only the server's own replies");

    /* Each failure as getaddrinfo names it. */
    check(lookup("nosuch.savanxp", &code) == 0 && code == EAI_NONAME);
    check(lookup("empty.savanxp", &code) == 0 && code == EAI_NONAME);
    check(lookup("servfail.savanxp", &code) == 0 && code == EAI_AGAIN);
    check(lookup("garbage.savanxp", &code) == 0 && code == EAI_FAIL);
    started = now_ms();
    check(lookup("silent.savanxp", &code) == 0 && code == EAI_AGAIN);
    check(now_ms() - started >= 3500u && now_ms() - started < 6000u);
    check(asked(control, "silent.savanxp") == 2);
    puts("dnstest: NXDOMAIN, no address, SERVFAIL, bad replies and timeouts");

    /* gethostbyname over the same resolver, h_errno for its failures. */
    host = gethostbyname("alias.savanxp");
    check(host != 0);
    if (host != 0) {
        check(host->h_addrtype == AF_INET && host->h_length == 4);
        check(strcmp(host->h_name, "test.savanxp") == 0);
        check(host->h_addr_list[0] != 0 && host->h_addr_list[1] == 0);
        check(ntohl(((struct in_addr*)host->h_addr)->s_addr) == HOST_IPV4);
    }
    check(gethostbyname("nosuch.savanxp") == 0 && h_errno == HOST_NOT_FOUND);
    check(gethostbyname("empty.savanxp") == 0 && h_errno == NO_DATA);
    check(gethostbyname("servfail.savanxp") == 0 && h_errno == TRY_AGAIN);
    puts("dnstest: gethostbyname and h_errno");

    /* A server the environment cannot name is a failure, not a guess. */
    check(setenv("SAVANXP_DNS_SERVER", "name:53", 1) == 0);
    check(lookup("test.savanxp", &code) == 0 && code == EAI_FAIL);
    check(asked(control, "test.savanxp") == 2);
    unsetenv("SAVANXP_DNS_SERVER");
}

int main(int argc, char** argv) {
    struct sockaddr_in peer;
    unsigned long timeout = 5000;
    unsigned dns_port;
    int control;

    if (argc < 2) {
        puts("usage: dnstest <control port>");
        return 2;
    }
    test_without_network();

    control = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    check(control >= 0);
    if (control >= 0) {
        memset(&peer, 0, sizeof(peer));
        peer.sin_family = AF_INET;
        peer.sin_port = htons((unsigned short)atoi(argv[1]));
        peer.sin_addr.s_addr = htonl(HOST_IPV4);
        setsockopt(control, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        check(connect(control, (struct sockaddr*)&peer, sizeof(peer)) == 0);
        dns_port = control_number(control, "DNS\n");
        check(dns_port > 0 && dns_port <= 65535);
        if (dns_port > 0 && dns_port <= 65535) {
            test_fixture(control, dns_port);
        }
        send(control, "QUIT\n", 5, 0);
        close(control);
    }

    if (g_failures != 0) {
        printf("DNS SMOKE FAIL %d\n", g_failures);
        return 1;
    }
    puts("DNS SMOKE PASS");
    return 0;
}
