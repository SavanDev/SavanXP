/* Real Unix x86-64 interval timer and signal return, without libc. */
#include <stdint.h>

struct action { uint64_t handler, flags, restorer, mask; };
struct time { int64_t sec, fraction; };
struct interval { struct time repeat, initial; };
static volatile unsigned caught, number;

static long call(long n, long a, long b, long c, long d) {
    long out;
    register long r10 __asm__("r10") = d;
    __asm__ volatile("syscall" : "=a"(out) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return out;
}

static __attribute__((naked)) void restore(void) {
    __asm__ volatile("mov $15, %eax; syscall; ud2");
}

static void receive(int signal) {
    number = (unsigned)signal;
    ++caught;
    __asm__ volatile("pxor %%xmm15, %%xmm15" ::: "xmm15");
}

static unsigned test(void) {
    struct action previous = {}, set = {(uint64_t)receive, 0x14000000u, (uint64_t)restore, 0};
    if (call(13, 14, (long)&set, (long)&previous, 8) != 0 || previous.handler != 0) return 1;
    if (call(13, 14, 0, (long)&previous, 8) != 0 || previous.handler != set.handler ||
        previous.restorer != set.restorer) return 2;
    struct interval shot = {{0, 0}, {0, 25000}}, old = {};
    if (call(38, 0, (long)&shot, (long)&old, 0) != 0 || old.initial.sec != 0 || old.initial.fraction != 0) return 3;
    struct time nap = {0, 250000000}, left = {};
    uint64_t marker = 0x193dcc5858a2b192ull, back = 0;
    __asm__ volatile("movq %0, %%xmm15" :: "r"(marker) : "xmm15");
    const long sleep = call(35, (long)&nap, (long)&left, 0, 0);
    __asm__ volatile("movq %%xmm15, %0" : "=r"(back));
    if (sleep != -4 || left.sec != 0 || left.fraction <= 0 || left.fraction >= 250000000) return 4;
    if (caught != 1 || number != 14 || back != marker) return 5;
    if (call(36, 0, (long)&old, 0, 0) != 0 || old.initial.sec != 0 || old.initial.fraction != 0) return 6;

    uint64_t bit = 1ull << 13;
    if (call(14, 0, (long)&bit, 0, 8) != 0 || call(38, 0, (long)&shot, 0, 0) != 0) return 7;
    if (call(7, 0, 0, 70, 0) != 0 || caught != 1) return 8;
    if (call(14, 1, (long)&bit, 0, 8) != 0 || caught != 2) return 9;

    struct interval disarm = {};
    shot.initial.fraction = 90000;
    if (call(38, 0, (long)&shot, 0, 0) != 0 ||
        call(38, 0, (long)&disarm, (long)&old, 0) != 0 ||
        old.initial.sec != 0 || old.initial.fraction <= 0 || old.initial.fraction > 90000) return 10;
    if (call(7, 0, 0, 110, 0) != 0 || caught != 2) return 11;
    shot.initial.fraction = -1;
    if (call(38, 0, (long)&shot, 0, 0) != -22 || call(36, 0, 0x1000, 0, 0) != -14) return 12;
    if (call(13, 14, 0, (long)&previous, 8) != 0 || previous.handler != set.handler) return 13;
    // A CPU-bound client does not have to enter a syscall to see the alarm.
    shot.initial.fraction = 25000; shot.repeat.fraction = 40000;
    if (call(38, 0, (long)&shot, 0, 0) != 0) return 14;
    for (unsigned n = 0; n < 500000000u && caught < 4; ++n)
        __asm__ volatile("" ::: "memory");
    if (caught < 4 || call(38, 0, (long)&disarm, (long)&old, 0) != 0 || old.repeat.fraction != 40000) return 15;
    return 0;
}

__attribute__((force_align_arg_pointer, noreturn)) void _start(void) {
    unsigned code = test();
    if (!code) (void)call(1, 1, (long)"alarm delivery ok\n", 18, 0);
    (void)call(231, code, 0, 0, 0);
    for (;;) {}
}
