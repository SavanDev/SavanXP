/* Freestanding Linux process/descriptor ABI probe, shared across guest and reference. */
#include <stdint.h>

static long call4(long n, long a, long b, long c, long d) {
    register long r10 __asm__("r10") = d;
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return result;
}
static long call(long n, long a, long b, long c) { return call4(n, a, b, c, 0); }
static long open(const char* p) { return call(2, (long)p, 2, 0); }
static int equal(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
static volatile unsigned sentinel = 0x1234;
long fixture_main(uint64_t* stack) {
    if (stack[0] == 2) {
        const char* option = (const char*)stack[2];
        if (!equal(option,"child") || !stack[4] || !equal((const char*)stack[4],"EXEC_TEST=yes")) return 41;
        char byte = 0;
        if (call(0, 10, (long)&byte, 1) != -9 || sentinel != 0x1234) return 42;
        return call(1, 1, (long)"exec", 4) == 4 ? 7 : 43;
    }
    int io[2] = {};
    if (call(293,(long)io,02000000,0)) return 1;
    const long master = open("/dev/ptmx");
    int idx = 0, unlock = 0;
    if (master < 0 || call(16,master,0x80045430,(long)&idx) ||
        call(16,master,0x40045431,(long)&unlock) || idx < 0 || idx > 99) return 2;
    char name[12] = "/dev/pts/";
    unsigned at = 9;
    if (idx > 9) name[at++] = '0' + idx / 10;
    name[at++] = '0' + idx % 10; name[at] = 0;
    const long child = call(57,0,0,0);
    if (child < 0) return 3;
    if (!child) {
        sentinel++;
        const long pid = call(39,0,0,0);
        if (call(112,0,0,0) != pid || call(124,0,0,0) != pid) return 20;
        const long slave = open(name), tty = open("/dev/tty");
        struct { uint32_t i,o,c,l; uint8_t line, cc[19]; } mode;
        if (slave < 0 || tty < 0 || call(16,tty,0x5401,(long)&mode) || !(mode.l & 2u)) return 21;
        int pgrp = 0;
        if (call(16,tty,0x540f,(long)&pgrp) || pgrp != pid) return 22;
        if (call(33,io[1],1,0) != 1 || call(72,io[1],1030,10) != 10) return 23;
        char* argv[] = {"/fixtures/process","child",0};
        char* envp[] = {"EXEC_TEST=yes",0};
        (void)call(59,(long)argv[0],(long)argv,(long)envp);
        return 24;
    }
    if (call(3,io[1],0,0)) return 4;
    char a[3] = {}, b[3] = {};
    struct { char* base; unsigned long length; } vector[] = {{a,2},{b,2}};
    long first = call(19,io[0],(long)vector,2);
    if (first == 2 && call(0,io[0],(long)b,2) == 2) first = 4;
    if (first != 4 || !equal(a,"ex") || !equal(b,"ec")) return 5;
    int status = 0;
    if (call4(61,child,(long)&status,0,0) != child || status != 7 << 8 || sentinel != 0x1234) return 6;
    if (call4(61,child,(long)&status,1,0) != -10) return 7;
    (void)call(3,master,0,0); (void)call(3,io[0],0,0);
    (void)call(1,1,(long)"process spawn ok\n",17);
    return 0;
}
