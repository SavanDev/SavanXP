/* yt-dlp profile fixture "vfork": the parent lends its memory to the child,
 * libc-free (docs/kernel/USER_ADDRESS_SPACE.md, "Lending the space: vfork").
 *
 * Each case lets the child write g_shared and checks it in the parent: with a
 * copy (fork) the parent would still read its own value. On Linux the parent
 * resumes only when the child calls execve or ends, so every line is
 * deterministic and the same file prints the same lines on SSLX.
 *   - the child ends: the parent sees its write (its getppid), and wait4
 *     gives the child's status;
 *   - the child calls execve: the parent resumes then, sees the write made
 *     before it, and wait4 gives the new image's status;
 *   - an execve that fails leaves the child on the lent memory: it stores
 *     the error there and ends.
 * The children call only execve and exit_group and never return: they run on
 * the parent's stack. It ends with exit_group(0).
 *
 *   clang -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector \
 *         -O1 -fuse-ld=lld -o vfork vfork.c
 */

typedef unsigned long u64;

/* The process starts here: argc and argv are on the stack it was given. */
__asm__(".text\n"
        ".globl _start\n"
        "_start:\n"
        "    mov %rsp, %rdi\n"
        "    and $-16, %rsp\n"
        "    call fixture_main\n"
        "    ud2\n"
        /* vfork as musl calls it: the return address waits in rdx, which the
         * kernel keeps for each side, so the child leaves nothing on the
         * shared stack for the parent to find overwritten. */
        ".globl call_vfork\n"
        "call_vfork:\n"
        "    pop %rdx\n"
        "    mov $58, %eax\n"
        "    syscall\n"
        "    push %rdx\n"
        "    ret\n");

long call_vfork(void);

static long sys3(long n, long a, long b, long c)
{
    long r;
    register long r10 __asm__("r10") = 0;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

__attribute__((noreturn)) static void finish(long code)
{
    sys3(231, code, 0, 0);
    __builtin_unreachable();
}

static u64 len(const char *s)
{
    u64 n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void say(const char *what, int ok)
{
    sys3(1, 1, (long)what, (long)len(what));
    const char *verdict = ok ? " ok\n" : " WRONG\n";
    sys3(1, 1, (long)verdict, (long)len(verdict));
}

static volatile long g_shared;

static int reaped(long child, int status)
{
    int got = -1;
    return sys3(61, child, (long)&got, 0) == child && got == status;
}

__attribute__((noreturn)) void fixture_main(long *stack)
{
    const long argc = stack[0];
    char **argv = (char **)(stack + 1);
    if (argc == 2 && same(argv[1], "exit")) {
        finish(5);
    }
    const long self = sys3(39, 0, 0, 0);

    g_shared = 0;
    long child = call_vfork();
    if (child == 0) {
        g_shared = sys3(110, 0, 0, 0);
        finish(7);
    }
    say("vfork gives the parent a child pid", child > 0 && child != self);
    say("the parent resumes after the child ends, and sees its getppid", g_shared == self);
    say("wait4 gives the child's status", reaped(child, 7 << 8));

    char *exec_argv[] = {argv[0], "exit", 0};
    char *no_env[] = {0};
    g_shared = 0;
    child = call_vfork();
    if (child == 0) {
        g_shared = 2;
        sys3(59, (long)argv[0], (long)exec_argv, (long)no_env);
        finish(99);
    }
    say("the parent resumes at the child's execve, and sees its write", g_shared == 2);
    say("wait4 gives the new image's status", reaped(child, 5 << 8));

    char *missing_argv[] = {"/fixtures/vfork-missing", 0};
    g_shared = 0;
    child = call_vfork();
    if (child == 0) {
        g_shared = -sys3(59, (long)missing_argv[0], (long)missing_argv, (long)no_env);
        finish(3);
    }
    say("a failed execve leaves the child on the lent memory, with ENOENT", g_shared == 2);
    say("and it ends as it chose", reaped(child, 3 << 8));
    finish(0);
}
