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
extern void sigreturn(void);
static volatile unsigned winches;
static void resized(int sig) { if (sig == 28) ++winches; }
static long install(unsigned sig, void (*handler)(int)) {
    const uint64_t action[] = {(uint64_t)handler, 0x04000000, (uint64_t)sigreturn, 0};
    return call4(13,sig,(long)action,0,8);
}
static void nap(int64_t seconds) {
    const int64_t delay[] = {seconds,0};
    (void)call(35,(long)delay,0,0);
}
static void finish(int code) {
    (void)call(231,code,0,0);
    __builtin_unreachable();
}

static int report(const char* label, unsigned value) {
    char text[] = "terminal failure 00 \n";
    text[17] = '0' + value / 10;
    text[18] = '0' + value % 10;
    (void)label;
    (void)call(1,1,(long)text,sizeof(text)-1);
    return value;
}

static int job_control(long master, long tty, int shell_group) {
    const uint64_t ignore[] = {1,0,0,0};
    if (call4(13,22,(long)ignore,0,8)) return 25;
    const long job = call(57,0,0,0);
    if (job < 0) return 26;
    if (!job) { nap(90); finish(27); }
    int group = job, status = 0;
    if (call(109,job,job,0) || call(16,tty,0x5410,(long)&group)) return 28;
    const char suspend = 26, interrupt = 3;
    if (call(1,master,(long)&suspend,1) != 1 ||
        call4(61,job,(long)&status,2,0) != job || status != (20 << 8 | 0x7f)) return 29;
    if (call4(61,job,(long)&status,3,0) != 0) return 30;
    if (call(62,-job,18,0) || call4(61,job,(long)&status,9,0) != job || status != 0xffff) return 31;
    if (call(1,master,(long)&suspend,1) != 1 ||
        call4(61,job,(long)&status,2,0) != job || status != (20 << 8 | 0x7f)) return 32;
    if (call(62,-job,18,0) || call(1,master,(long)&interrupt,1) != 1 ||
        call4(61,job,(long)&status,0,0) != job || status != 2) return 33;
    if (call(16,tty,0x5410,(long)&shell_group)) return 34;

    const long reader = call(57,0,0,0);
    if (reader < 0) return 35;
    if (!reader) {
        if (call(109,0,0,0)) finish(36);
        char line[2] = {};
        finish(call(0,tty,(long)line,2) == 2 && line[0] == 'x' && line[1] == '\n' ? 0 : 37);
    }
    group = reader;
    if (call4(61,reader,(long)&status,2,0) != reader || status != (21 << 8 | 0x7f)) return 38;
    if (call(16,tty,0x5410,(long)&group) || call(62,-reader,18,0) ||
        call(1,master,(long)"x\n",2) != 2 ||
        call4(61,reader,(long)&status,0,0) != reader || status != 0) return 39;
    if (call(16,tty,0x5410,(long)&shell_group)) return 40;

    uint16_t size[4] = {31,93,558,403}, observed[4] = {};
    uint64_t bit = (uint64_t)1 << (28 - 1);
    if (install(28,resized) || call4(14,0,(long)&bit,0,8) ||
        call(16,master,0x5414,(long)size) || winches) return 44;
    if (call4(14,1,(long)&bit,0,8) || winches != 1 ||
        call(16,tty,0x5413,(long)observed) || observed[0] != 31 || observed[1] != 93) return 45;
    if (call(16,master,0x5414,(long)size) || winches != 1) return 46;
    return 0;
}

static int open_pty(char name[12]) {
    int idx = 0, unlock = 0;
    int master = open("/dev/ptmx");
    if (master < 0 || call(16,master,0x80045430,(long)&idx) ||
        call(16,master,0x40045431,(long)&unlock) || idx < 0 || idx > 99) return -1;
    unsigned at = 9;
    if (idx > 9) name[at++] = '0' + idx / 10;
    name[at++] = '0' + idx % 10; name[at] = 0;
    return master;
}

static int test_hangup(void) {
    char path[12] = "/dev/pts/";
    const long master = open_pty(path);
    int ready[2], parked[2];
    if (master < 0 || call(22,(long)ready,0,0) || call(22,(long)parked,0,0)) return 47;
    const long child = call(57,0,0,0);
    if (child < 0) return 48;
    if (!child) {
        const long pid = call(39,0,0,0);
        if (call(3,master,0,0) || call(112,0,0,0) != pid) finish(49);
        const long slave = open(path);
        if (slave < 0 || call(16,slave,0x540e,0)) finish(50);
        if (call(1,ready[1],(long)"r",1) != 1) finish(51);
        char byte;
        (void)call(0,parked[0],(long)&byte,1);
        finish(52);
    }
    char byte;
    (void)call(3,ready[1],0,0);
    if (call(0,ready[0],(long)&byte,1) != 1 || byte != 'r' || call(3,master,0,0)) return 53;
    int status = 0;
    if (call4(61,child,(long)&status,0,0) != child || status != 1) return 54;
    (void)call(3,ready[0],0,0);
    (void)call(3,parked[0],0,0);
    (void)call(3,parked[1],0,0);
    return 0;
}

// The interactive probe writes independent evidence for the native QEMU runner.
static void size_report(const uint16_t* size, int changed) {
    char text[] = "START 000x000\n";
    if (changed) { text[0]='W'; text[1]='I'; text[2]='N'; text[3]='C'; text[4]='H'; }
    for (unsigned dim = 0; dim < 2; ++dim)
        for (unsigned digit = 0, div = 100; digit < 3; ++digit, div /= 10)
            text[6 + 4 * dim + digit] = '0' + (size[dim] / div) % 10;
    (void)call(1,1,(long)text,sizeof(text)-1);
}
static int observe(void) {
    uint16_t initial[4] = {}, next[4] = {};
    if (call(16,0,0x5413,(long)initial) || !initial[0] || !initial[1] || install(28,resized)) return 55;
    const int ids[] = {(int)call(39,0,0,0), (int)call(110,0,0,0)};
    long out = call(2,(long)"/work/xterm-terminal-observer",01101,0644);
    if (out < 0 || call(1,out,(long)ids,sizeof(ids)) != sizeof(ids) || call(3,out,0,0)) return 56;
    size_report(initial,0);
    for (;;) {
        const unsigned seen = winches;
        if (seen && !call(16,0,0x5413,(long)next) &&
            (initial[0] != next[0] || initial[1] != next[1])) {
            out = call(2,(long)"/work/xterm-terminal-observer",01001,0);
            if (out < 0 || call(1,out,(long)ids,sizeof(ids)) != sizeof(ids) || call(1,out,(long)next,sizeof(next)) != sizeof(next) || call(3,out,0,0)) return 57;
            size_report(next,1);
            for (;;) nap(5);
        }
        nap(1);
    }
}

long fixture_main(uint64_t* stack) {
    if (stack[0] == 2) {
        const char* option = (const char*)stack[2];
        if (equal(option,"observe")) return observe();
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
        const int check = job_control(master, tty, pgrp);
        if (check) return report("job",check);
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
    const int check = test_hangup();
    if (check) return report("hangup",check);
    (void)call(1,1,(long)"process spawn ok\n",17);
    return 0;
}
