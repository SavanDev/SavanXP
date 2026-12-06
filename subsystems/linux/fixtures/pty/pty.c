/* The same libc-free Unix98 probe runs on Linux and SSL. Check output
 * in both directions without depending on canonical line discipline. */
#include <stdint.h>

static long call(long n, long a, long b, long c) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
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
    // discipline, while SSL is raw. A complete line works on both.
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
