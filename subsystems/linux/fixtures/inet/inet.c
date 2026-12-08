/* L7 fixture "inet": IPv4 socket calls and the file and clock calls the
 * network clients need, libc-free and without a network.
 *
 * Each line names a case and says whether the result was the one Linux
 * gives; the same file prints the same lines on Linux and on SSLX. Nothing
 * here sends a packet, so it needs no interface: socket types and options,
 * bind and its refusals, send flags and destinations, a TCP socket that
 * never connected, its address, options and FIONBIO, clock_getres, the
 * process calls Python's start-up makes (gettid, sysinfo, getrandom and
 * rt_sigaction), the supplementary-group calls (refused to an ordinary user,
 * kept for root as xterm's child sets them), and ftruncate on a file it
 * makes in the directory named by its one argument. It ends with exit_group(0).
 *
 *   clang -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector \
 *         -O1 -fuse-ld=lld -o inet inet.c
 */

typedef unsigned long u64;

enum {
    SYS_read = 0, SYS_write = 1, SYS_open = 2, SYS_close = 3, SYS_fstat = 5,
    SYS_lseek = 8, SYS_rt_sigaction = 13, SYS_ioctl = 16, SYS_getpid = 39,
    SYS_socket = 41, SYS_sendto = 44, SYS_recvfrom = 45, SYS_bind = 49,
    SYS_getsockname = 51, SYS_getpeername = 52, SYS_setsockopt = 54,
    SYS_getsockopt = 55, SYS_fcntl = 72, SYS_ftruncate = 77, SYS_unlink = 87,
    SYS_sysinfo = 99, SYS_geteuid = 107, SYS_getgroups = 115, SYS_setgroups = 116, SYS_gettid = 186, SYS_clock_getres = 229,
    SYS_exit_group = 231, SYS_getrandom = 318,
};

enum {
    EPERM = 1, EBADF = 9, EINVAL = 22, EPIPE = 32, EDESTADDRREQ = 89, EPROTONOSUPPORT = 93,
    EOPNOTSUPP = 95, EAFNOSUPPORT = 97, EADDRINUSE = 98, ENOTCONN = 107,
    ENOPROTOOPT = 92,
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

    int on = 1, off = 0;
    say("FIONBIO 1 is 0 and shows in F_GETFL",
        sys3(SYS_ioctl, tcp, 0x5421, (long)&on) == 0 && (sys3(SYS_fcntl, tcp, 3, 0) & 04000) != 0);
    say("FIONBIO 0 clears it",
        sys3(SYS_ioctl, tcp, 0x5421, (long)&off) == 0 && (sys3(SYS_fcntl, tcp, 3, 0) & 04000) == 0);

    unsigned char name[16];
    unsigned size = sizeof(name);
    for (int i = 0; i < 16; ++i) {
        name[i] = 0xee;
    }
    long r = sys3(SYS_getsockname, tcp, (long)name, (long)&size);
    int any = r == 0 && size == 16 && name[0] == 2 && name[1] == 0;
    for (int i = 2; any && i < 8; ++i) {
        any = name[i] == 0;
    }
    say("getsockname of an unbound stream is 0.0.0.0 port 0", any);
    size = sizeof(name);
    r = sys3(SYS_getsockname, udp, (long)name, (long)&size);
    say("getsockname of the bound datagram socket gives its port",
        r == 0 && size == 16 && name[0] == 2 && name[2] == (47321 >> 8) && name[3] == (47321 & 255) &&
            name[4] == 0 && name[7] == 0);
    for (int i = 0; i < 16; ++i) {
        name[i] = 0xee;
    }
    size = 4;
    r = sys3(SYS_getsockname, udp, (long)name, (long)&size);
    say("a short getsockname buffer gets four bytes and the full length",
        r == 0 && size == 16 && name[0] == 2 && name[3] == (47321 & 255) && name[4] == 0xee);
    size = sizeof(name);
    say("getpeername of a stream that never connected is -ENOTCONN",
        sys3(SYS_getpeername, tcp, (long)name, (long)&size) == -ENOTCONN);
    size = sizeof(name);
    say("getpeername of an unconnected datagram socket is -ENOTCONN",
        sys3(SYS_getpeername, udp, (long)name, (long)&size) == -ENOTCONN);

    int pending = -1;
    unsigned pending_size = sizeof(pending);
    say("SO_ERROR of a stream that never connected is 0",
        sys6(SYS_getsockopt, tcp, 1, 4 /* SO_ERROR */, (long)&pending, (long)&pending_size, 0) == 0 &&
            pending == 0 && pending_size == 4);
    say("TCP_NODELAY on the stream is 0",
        sys6(SYS_setsockopt, tcp, 6 /* SOL_TCP */, 1 /* TCP_NODELAY */, (long)&on, 4, 0) == 0);
    say("TCP_NODELAY with a two-byte value is -EINVAL",
        sys6(SYS_setsockopt, tcp, 6, 1, (long)&on, 2, 0) == -EINVAL);
    say("TCP_NODELAY on a datagram socket is -ENOPROTOOPT",
        sys6(SYS_setsockopt, udp, 6, 1, (long)&on, 4, 0) == -ENOPROTOOPT);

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

/* struct sysinfo of x86-64. */
struct sysinfo_record {
    long uptime;
    unsigned long loads[3];
    unsigned long totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    unsigned short procs, pad;
    unsigned long totalhigh, freehigh;
    unsigned mem_unit;
};

struct kernel_sigaction {
    unsigned long handler, flags, restorer, mask;
};

static void restorer(void)
{
}

static void handler(int signal)
{
    (void)signal;
}

static void process(void)
{
    say("gettid is the pid of a one-thread process", sys3(SYS_gettid, 0, 0, 0) == sys3(SYS_getpid, 0, 0, 0));

    /* The reference run on Linux is an ordinary user; linux-hello runs it as
     * root. The line holds for either: refused, or kept as it was set. */
    unsigned groups[2] = {7, 9};
    unsigned back[2] = {0, 0};
    say("getgroups with size 0 counts, without failing", sys3(SYS_getgroups, 0, 0, 0) >= 0);
    say("getgroups with a negative size is -EINVAL", sys3(SYS_getgroups, -1, (long)groups, 0) == -EINVAL);
    long set = sys3(SYS_setgroups, 2, (long)groups, 0);
    int kept = set == 0 && sys3(SYS_getgroups, 0, 0, 0) == 2 && sys3(SYS_getgroups, 1, (long)back, 0) == -EINVAL &&
               sys3(SYS_getgroups, 2, (long)back, 0) == 2 && back[0] == 7 && back[1] == 9;
    say("setgroups is -EPERM for a user and read back by getgroups for root",
        sys3(SYS_geteuid, 0, 0, 0) == 0 ? kept : set == -EPERM);

    struct sysinfo_record info;
    info.mem_unit = 0;
    say("sysinfo is 0", sys3(SYS_sysinfo, (long)&info, 0, 0) == 0);
    say("it counts memory and at least this process",
        info.mem_unit > 0 && info.totalram > 0 && info.freeram <= info.totalram && info.procs >= 1 &&
            info.uptime >= 0);

    unsigned char random[24];
    say("getrandom with GRND_NONBLOCK fills 24 bytes",
        sys3(SYS_getrandom, (long)random, sizeof(random), 1 /* GRND_NONBLOCK */) == 24);

    const unsigned long restore = 0x04000000 /* SA_RESTORER */, onstack = 0x08000000 /* SA_ONSTACK */;
    struct kernel_sigaction old = {7, 7, 7, 7};
    say("rt_sigaction asks about SIGSEGV: SIG_DFL",
        sys6(SYS_rt_sigaction, 11, 0, (long)&old, 8, 0, 0) == 0 && old.handler == 0 && old.flags == 0);
    old.handler = 7;
    say("and about signal 64: SIG_DFL",
        sys6(SYS_rt_sigaction, 64, 0, (long)&old, 8, 0, 0) == 0 && old.handler == 0);
    say("signal 65 is -EINVAL", sys6(SYS_rt_sigaction, 65, 0, (long)&old, 8, 0, 0) == -EINVAL);
    struct kernel_sigaction ignore = {1 /* SIG_IGN */, restore | onstack, (unsigned long)restorer, 0};
    say("SIGXFSZ set to SIG_IGN with SA_ONSTACK is 0",
        sys6(SYS_rt_sigaction, 25, (long)&ignore, 0, 8, 0, 0) == 0);
    say("and reads back as SIG_IGN",
        sys6(SYS_rt_sigaction, 25, 0, (long)&old, 8, 0, 0) == 0 && old.handler == 1 &&
            old.flags == (restore | onstack));
    struct kernel_sigaction catcher = {(unsigned long)handler, restore | onstack, (unsigned long)restorer, 0};
    struct kernel_sigaction none = {0, restore, (unsigned long)restorer, 0};
    say("a SIGINT handler with SA_ONSTACK is 0, then SIG_DFL again",
        sys6(SYS_rt_sigaction, 2, (long)&catcher, 0, 8, 0, 0) == 0 &&
            sys6(SYS_rt_sigaction, 2, (long)&none, (long)&old, 8, 0, 0) == 0 &&
            old.handler == (unsigned long)handler);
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
    process();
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
