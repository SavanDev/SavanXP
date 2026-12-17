/* yt-dlp profile fixture "limits": resource limits, libc-free.
 *
 * Python's subprocess closes every descriptor up to RLIMIT_NOFILE in the
 * child when it cannot list /proc/self/fd, and musl's sysconf(_SC_OPEN_MAX)
 * reads the limit through getrlimit. The values differ between systems, so
 * each line checks what holds on any Linux:
 *   - getrlimit(RLIMIT_NOFILE) is finite, at least 3, soft no above hard;
 *   - prlimit64 on the calling process gives the same pair;
 *   - an unknown resource is -EINVAL;
 *   - setting the limits in force is accepted;
 *   - a soft limit above the hard one is -EINVAL.
 * It ends with exit_group(0).
 *
 *   clang -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector \
 *         -O1 -fuse-ld=lld -o limits limits.c
 */

typedef unsigned long u64;

struct rlimit {
    u64 current;
    u64 maximum;
};

static long sys4(long n, long a, long b, long c, long d)
{
    long r;
    register long r10 __asm__("r10") = d;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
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
    sys4(1, 1, (long)what, (long)len(what), 0);
    const char *verdict = ok ? " ok\n" : " WRONG\n";
    sys4(1, 1, (long)verdict, (long)len(verdict), 0);
}

enum { getrlimit = 97, setrlimit = 160, prlimit64 = 302, nofile = 7 };

__attribute__((force_align_arg_pointer, noreturn)) void _start(void)
{
    struct rlimit mine = {0, 0}, again = {1, 1};
    const long got = sys4(getrlimit, nofile, (long)&mine, 0, 0);
    say("getrlimit(RLIMIT_NOFILE) is finite, at least 3, soft not above hard",
        got == 0 && mine.maximum != ~0ul && mine.current >= 3 && mine.current <= mine.maximum);
    say("prlimit64 on the caller gives the same pair",
        sys4(prlimit64, 0, nofile, 0, (long)&again) == 0 && again.current == mine.current &&
            again.maximum == mine.maximum);
    say("an unknown resource is -EINVAL", sys4(getrlimit, 99, (long)&again, 0, 0) == -22);
    say("setting the limits in force is accepted", sys4(setrlimit, nofile, (long)&mine, 0, 0) == 0);
    struct rlimit inverted = {mine.maximum, mine.maximum - 1};
    say("a soft limit above the hard one is -EINVAL", sys4(setrlimit, nofile, (long)&inverted, 0, 0) == -22);
    sys4(231, 0, 0, 0, 0);
    for (;;) {
    }
}
