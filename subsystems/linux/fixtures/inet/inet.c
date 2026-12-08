/* L7 fixture "inet": IPv4 socket calls and the file and clock calls the
 * network clients need, libc-free and without a network.
 *
 * Each line names a case and says whether the result was the one Linux
 * gives; the same file prints the same lines on Linux and on SSLX. Nothing
 * here sends a packet, so it needs no interface: socket types and options,
 * bind and its refusals, send flags and destinations, a TCP socket that
 * never connected, clock_getres, and ftruncate on a file it makes in the
 * directory named by its one argument. It ends with exit_group(0).
 *
 *   clang -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector \
 *         -O1 -fuse-ld=lld -o inet inet.c
 */

typedef unsigned long u64;

enum {
    SYS_read = 0, SYS_write = 1, SYS_open = 2, SYS_close = 3, SYS_fstat = 5,
    SYS_lseek = 8, SYS_socket = 41, SYS_sendto = 44, SYS_recvfrom = 45,
    SYS_bind = 49, SYS_getsockopt = 55, SYS_fcntl = 72, SYS_ftruncate = 77,
    SYS_unlink = 87, SYS_clock_getres = 229, SYS_exit_group = 231,
};

enum {
    EBADF = 9, EINVAL = 22, EPIPE = 32, EDESTADDRREQ = 89, EPROTONOSUPPORT = 93,
    EOPNOTSUPP = 95, EAFNOSUPPORT = 97, EADDRINUSE = 98, ENOTCONN = 107,
};

static long sys6(long n, long a, long b, long c, long d, long e, long f)
{
    long r;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

static long sys3(long n, long a, long b, long c)
{
    return sys6(n, a, b, c, 0, 0, 0);
}

static u64 len(const char *s)
{
    u64 n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void say(const char *what, int ok)
{
    sys3(SYS_write, 1, (long)what, (long)len(what));
    const char *verdict = ok ? " ok\n" : " WRONG\n";
    sys3(SYS_write, 1, (long)verdict, (long)len(verdict));
}

/* struct sockaddr_in: family, port and address in network order. */
static void endpoint(unsigned char out[16], unsigned family, unsigned port)
{
    for (int i = 0; i < 16; ++i) {
        out[i] = 0;
    }
    out[0] = (unsigned char)family;
    out[2] = (unsigned char)(port >> 8);
    out[3] = (unsigned char)port;
}

static long socket_type(long fd)
{
    int value = -1;
    unsigned size = sizeof(value);
    const long r = sys6(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, 3 /* SO_TYPE */,
                        (long)&value, (long)&size, 0);
    return r < 0 ? r : value;
}

static void sockets(void)
{
    const long udp = sys3(SYS_socket, 2 /* AF_INET */, 2 /* SOCK_DGRAM */ | 04000 /* SOCK_NONBLOCK */, 0);
    say("an IPv4 datagram socket opens", udp >= 0);
    say("SOCK_NONBLOCK shows in F_GETFL", (sys3(SYS_fcntl, udp, 3 /* F_GETFL */, 0) & 04000) != 0);
    say("SO_TYPE of the datagram socket is SOCK_DGRAM", socket_type(udp) == 2);
    say("a stream socket with IPPROTO_UDP is -EPROTONOSUPPORT",
        sys3(SYS_socket, 2, 1 /* SOCK_STREAM */, 17 /* IPPROTO_UDP */) == -EPROTONOSUPPORT);

    unsigned char address[16];
    endpoint(address, 2, 47321);
    say("bind with a short address is -EINVAL", sys3(SYS_bind, udp, (long)address, 8) == -EINVAL);
    unsigned char local[16];
    endpoint(local, 1 /* AF_UNIX */, 47321);
    say("bind with another family is -EAFNOSUPPORT", sys3(SYS_bind, udp, (long)local, 16) == -EAFNOSUPPORT);
    say("bind to a free port is 0", sys3(SYS_bind, udp, (long)address, 16) == 0);
    say("binding the same socket again is -EINVAL", sys3(SYS_bind, udp, (long)address, 16) == -EINVAL);
    const long other = sys3(SYS_socket, 2, 2, 17);
    say("binding another socket to that port is -EADDRINUSE",
        other >= 0 && sys3(SYS_bind, other, (long)address, 16) == -EADDRINUSE);

    const char byte = 'x';
    say("sendto with MSG_OOB on UDP is -EOPNOTSUPP",
        sys6(SYS_sendto, udp, (long)&byte, 1, 0x1 /* MSG_OOB */, (long)address, 16) == -EOPNOTSUPP);
    say("sendto without a destination is -EDESTADDRREQ",
        sys6(SYS_sendto, udp, (long)&byte, 1, 0, 0, 0) == -EDESTADDRREQ);

    const long tcp = sys3(SYS_socket, 2, 1, 0);
    say("SO_TYPE of the stream socket is SOCK_STREAM", socket_type(tcp) == 1);
    char buffer[4];
    say("recv on a TCP socket that never connected is -ENOTCONN",
        sys6(SYS_recvfrom, tcp, (long)buffer, sizeof(buffer), 0x40 /* MSG_DONTWAIT */, 0, 0) == -ENOTCONN);
    say("read on it is -ENOTCONN", sys3(SYS_read, tcp, (long)buffer, sizeof(buffer)) == -ENOTCONN);
    say("send with MSG_NOSIGNAL on it is -EPIPE",
        sys6(SYS_sendto, tcp, (long)&byte, 1, 0x4000 /* MSG_NOSIGNAL */, 0, 0) == -EPIPE);
    say("ftruncate on a socket is -EINVAL", sys3(SYS_ftruncate, tcp, 0, 0) == -EINVAL);

    say("the three sockets close",
        sys3(SYS_close, udp, 0, 0) == 0 && sys3(SYS_close, other, 0, 0) == 0 && sys3(SYS_close, tcp, 0, 0) == 0);
}

static void clocks(void)
{
    long resolution[2] = {-1, -1};
    say("clock_getres of CLOCK_MONOTONIC is 0", sys3(SYS_clock_getres, 1, (long)resolution, 0) == 0);
    say("its resolution is above zero and below a second",
        resolution[0] == 0 && resolution[1] > 0 && resolution[1] < 1000000000);
    say("clock_getres of CLOCK_REALTIME without a buffer is 0", sys3(SYS_clock_getres, 0, 0, 0) == 0);
    say("clock_getres of clock 99 is -EINVAL", sys3(SYS_clock_getres, 99, (long)resolution, 0) == -EINVAL);
}

static void files(const char *directory)
{
    char path[256];
    u64 used = len(directory);
    if (used > sizeof(path) - 20) {
        say("the directory argument fits", 0);
        return;
    }
    for (u64 i = 0; i < used; ++i) {
        path[i] = directory[i];
    }
    const char name[] = "/sslx-ftruncate";
    for (u64 i = 0; i < sizeof(name); ++i) {
        path[used + i] = name[i];
    }

    const long fd = sys3(SYS_open, (long)path, 02 /* O_RDWR */ | 0100 /* O_CREAT */ | 01000 /* O_TRUNC */, 0600);
    say("a new file opens for reading and writing", fd >= 0);
    say("ten bytes are written", sys3(SYS_write, fd, (long)"0123456789", 10) == 10);
    say("ftruncate to four bytes is 0", sys3(SYS_ftruncate, fd, 4, 0) == 0);
    unsigned long status[18];
    say("fstat then gives a size of 4", sys3(SYS_fstat, fd, (long)status, 0) == 0 && status[6] == 4);
    say("ftruncate to twelve bytes is 0", sys3(SYS_ftruncate, fd, 12, 0) == 0);
    char data[16];
    const long got = sys3(SYS_lseek, fd, 0, 0) == 0 ? sys3(SYS_read, fd, (long)data, sizeof(data)) : -1;
    int extended = got == 12;
    for (int i = 0; extended && i < 12; ++i) {
        extended = data[i] == (i < 4 ? '0' + i : 0);
    }
    say("the file keeps four bytes, then reads zeros to twelve", extended);
    say("ftruncate to a negative length is -EINVAL", sys3(SYS_ftruncate, fd, -1, 0) == -EINVAL);
    sys3(SYS_close, fd, 0, 0);

    const long reader = sys3(SYS_open, (long)path, 0 /* O_RDONLY */, 0);
    say("ftruncate on a read-only descriptor is -EINVAL",
        reader >= 0 && sys3(SYS_ftruncate, reader, 0, 0) == -EINVAL);
    sys3(SYS_close, reader, 0, 0);
    say("ftruncate on a closed descriptor is -EBADF", sys3(SYS_ftruncate, 99, 0, 0) == -EBADF);
    say("the file is removed", sys3(SYS_unlink, (long)path, 0, 0) == 0);
}

__attribute__((used)) static void start(long *stack)
{
    const long argc = stack[0];
    char **argv = (char **)(stack + 1);
    sockets();
    clocks();
    if (argc > 1) {
        files(argv[1]);
    } else {
        say("a directory argument is given", 0);
    }
    sys3(SYS_exit_group, 0, 0, 0);
    for (;;) {
    }
}

__attribute__((naked, noreturn)) void _start(void)
{
    __asm__ volatile("mov %rsp, %rdi\n"
                     "and $-16, %rsp\n"
                     "call start\n"
                     "ud2\n");
}
