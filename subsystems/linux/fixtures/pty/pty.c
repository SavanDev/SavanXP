/* The same libc-free Unix98 and termios probe runs on Linux and SSLX. */
#include <stdint.h>

static long call(long n, long a, long b, long c) {
    long r;
    register long fourth __asm__("r10") = 0;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(fourth) : "rcx", "r11", "memory");
    return r;
}
static long open_file(const char* p) {
    return call(2, (long)p, 2 | 0400, 0); // O_RDWR | O_NOCTTY
}
static long control(long fd, long request, void* arg) {
    return call(16, fd, request, (long)arg);
}
static void close_file(long fd) {
    (void)call(3, fd, 0, 0);
}
static void path_for(char p[20], uint32_t i) {
    char digits[10];
    unsigned n = 0, at = 9;
    do {
        digits[n++] = '0' + i % 10;
        i /= 10;
    } while (i);
    while (n != 0) p[at++] = digits[--n];
    p[at] = 0;
}
struct termios {
    uint32_t input, output, control, local;
    unsigned char line, chars[19];
};

struct timespec { int64_t sec, ns; };

static int64_t monotonic_ms(void) {
    struct timespec now;
    if (call(228, 1, (long)&now, 0)) return -1;
    return now.sec * 1000 + now.ns / 1000000;
}

static unsigned check_termios(long master, long slave) {
    struct termios mode = {.local = 2, .chars = {[4] = 4}}; // ICANON, VEOF = Ctrl+D
    char chars[16];
    if (control(slave, 0x5402, &mode)) return 13;
    if (call(1, master, (long)"abc\004def\n\004\004g\n", 12) != 12) return 14;
    if (call(0, slave, (long)chars, 1) != 1 || chars[0] != 'a') return 15;
    if (call(0, slave, (long)chars, sizeof(chars)) != 2 ||
        chars[0] != 'b' || chars[1] != 'c') return 16;
    if (call(0, slave, (long)chars, sizeof(chars)) != 4 ||
        chars[0] != 'd' || chars[1] != 'e' || chars[2] != 'f' || chars[3] != '\n') return 17;
    if (call(0, slave, (long)chars, sizeof(chars)) != 0 ||
        call(0, slave, (long)chars, sizeof(chars)) != 0) return 18;
    if (call(0, slave, (long)chars, sizeof(chars)) != 2 || chars[0] != 'g' || chars[1] != '\n') return 19;

    mode.local = 0;
    mode.chars[5] = 2; // VTIME in deciseconds
    if (control(slave, 0x5402, &mode)) return 20;
    int64_t start = monotonic_ms();
    if (start < 0 || call(0, slave, (long)chars, sizeof(chars)) != 0 ||
        monotonic_ms() - start < 190) return 21;
    if (call(1, master, (long)"x", 1) != 1 ||
        call(0, slave, (long)chars, sizeof(chars)) != 1 || chars[0] != 'x') return 22;

    mode.chars[5] = 4;
    mode.chars[6] = 3; // VMIN
    if (control(slave, 0x5402, &mode)) return 23;
    start = monotonic_ms();
    const long child = call(57, 0, 0, 0); // fork
    if (child < 0) return 24;
    if (child == 0) {
        const struct timespec first = {0, 500000000}, next = {0, 200000000};
        const int failed = call(35, (long)&first, 0, 0) || call(1, master, (long)"y", 1) != 1 ||
            call(35, (long)&next, 0, 0) || call(1, master, (long)"z", 1) != 1;
        (void)call(231, failed, 0, 0);
        for (;;) {}
    }
    const long got = call(0, slave, (long)chars, sizeof(chars));
    const int64_t elapsed = monotonic_ms() - start;
    int status;
    if (call(61, child, (long)&status, 0) != child || status) return 25;
    if (got != 2 || chars[0] != 'y' || chars[1] != 'z' || elapsed < 1080) return 26;
    return 0;
}

static unsigned check(void) {
    struct { uint16_t row, col, xp, yp; } wanted = {31, 92, 644, 403}, found = {0};
    const long master = open_file("/dev/ptmx");
    const long other = open_file("/dev/ptmx");
    uint32_t first = 0, second = 0;
    if (master < 0 || other < 0) return 1;
    // Both encodings occur in userspace wrappers; Linux consumes 32 bits.
    if (control(master, (long)(int32_t)0x80045430u, &first) ||
        control(other, 0x80045430, &second) || first == second) return 2;
    char path[20] = "/dev/pts/";
    path_for(path, first);
    if (open_file(path) != -5) return 3; // EIO while locked
    if (control(master, 0x80045430, (void*)0x1000) != -14) return 4; // EFAULT
    int32_t lock = 0;
    if (control(master, 0x40045431, &lock)) return 5;
    const long slave = open_file(path);
    if (slave < 0) return 6;
    if (control(master, 0x5414, &wanted) || control(slave, 0x5413, &found)) return 7;
    if (found.row != 31 || found.col != 92 || found.xp != 644 || found.yp != 403) return 8;
    // The default Linux slave accepts input through its canonical line
    // discipline, while SSLX is raw. A complete line works on both.
    char chars[4] = {0};
    struct { int64_t seconds, micros; } timeout = {0, 0};
    uint64_t set = UINT64_C(1) << master;
    long sel;
    register uint64_t* except __asm__("r10") = 0;
    register void* tv __asm__("r8") = &timeout;
    __asm__ volatile("syscall" : "=a"(sel) : "a"(23L), "D"(master + 1), "S"(&set), "d"(0), "r"(except), "r"(tv) : "rcx","r11","memory");
    if (sel != 0 || set) return 10;
    if (call(1, slave, (long)"A", 1) != 1 || call(0, master, (long)chars, 1) != 1 || chars[0] != 'A') return 11;
    if (call(1, master, (long)"B\n", 2) != 2 || call(0, slave, (long)chars, 2) != 2 || chars[0] != 'B' || chars[1] != '\n') return 12;
    const unsigned termios_status = check_termios(master, slave);
    if (termios_status) return termios_status;
    close_file(master);
    if (open_file(path) != -2) return 9; // unlink the slave name, not the open handle
    close_file(slave);
    close_file(other);
    return 0;
}
__attribute__((force_align_arg_pointer, noreturn)) void _start(void) {
    const unsigned status = check();
    if (status == 0) (void)call(1, 1, (long)"pty allocation ok\n", 18);
    (void)call(231, status, 0, 0);
    for (;;) {}
}
