/* L7 fixture "signals": the Linux x86-64 signal frame, libc-free.
 *
 * Each line names a case and says whether the result was the one Linux
 * gives; the same file prints the same lines on Linux and on SSLX. It covers
 * three-argument handlers and their siginfo (from kill, from an interval
 * timer and for SIGCHLD), the mask a handler runs under (sa_mask,
 * SA_NODEFER) and SA_RESETHAND, nested handlers, a ucontext the handler
 * edits (a general register, the signal mask, an XMM register and MXCSR in
 * the saved FPU state, which the handler itself starts without),
 * sigaltstack with SA_ONSTACK and SS_AUTODISARM, SA_RESTART on wait4
 * against nanosleep, which Linux never restarts once a handler ran, and
 * wait4 selecting children by process group. Last, frames a handler made
 * hostile: reserved MXCSR bits, or a return to a non-canonical address, end
 * the process with SIGSEGV. It ends with exit_group(0).
 *
 *   clang -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector \
 *         -O1 -fuse-ld=lld -o signals signals.c
 */

typedef unsigned long u64;
typedef unsigned short u16;

enum {
    SYS_write = 1, SYS_rt_sigaction = 13, SYS_rt_sigprocmask = 14, SYS_nanosleep = 35,
    SYS_setitimer = 38, SYS_getpid = 39, SYS_fork = 57, SYS_wait4 = 61, SYS_kill = 62,
    SYS_getuid = 102, SYS_setpgid = 109, SYS_sigaltstack = 131, SYS_exit_group = 231,
};
enum { EINTR = 4, ENOMEM = 12, EINVAL = 22, EPERM = 1, ECHILD = 10 };
enum { SIGUSR1 = 10, SIGUSR2 = 12, SIGALRM = 14, SIGCHLD = 17, SIGWINCH = 28 };
#define SA_SIGINFO 4ul
#define SA_RESTORER 0x04000000ul
#define SA_ONSTACK 0x08000000ul
#define SA_RESTART 0x10000000ul
#define SA_NODEFER 0x40000000ul
#define SA_RESETHAND 0x80000000ul
#define SS_ONSTACK 1
#define SS_DISABLE 2
#define SS_AUTODISARM (1u << 31)
#define SI_USER 0
#define SI_KERNEL 0x80
#define CLD_EXITED 1

struct action { u64 handler, flags, restorer, mask; };
struct stack { u64 sp; int flags; u64 size; };
struct machine {
    u64 r8, r9, r10, r11, r12, r13, r14, r15;
    u64 rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, flags;
    u16 cs, gs, fs, ss;
    u64 err, trapno, oldmask, cr2, fpstate, reserved[8];
};
struct ucontext { u64 flags, link; struct stack stack; struct machine machine; u64 mask; };
struct siginfo { int signo, error, code, pad, pid; unsigned uid; int status; };
struct timespec { long sec, nsec; };
struct itimerval { struct timespec interval, value; }; /* timeval: same shape */

static long sys6(long n, long a, long b, long c, long d, long e, long f)
{
    long out;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(out) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return out;
}
static long sys3(long n, long a, long b, long c) { return sys6(n, a, b, c, 0, 0, 0); }
static long sys4(long n, long a, long b, long c, long d) { return sys6(n, a, b, c, d, 0, 0); }

static unsigned long len(const char *s)
{
    unsigned long n = 0;
    while (s[n]) ++n;
    return n;
}
static void say(const char *what, int ok)
{
    sys3(SYS_write, 1, (long)what, (long)len(what));
    const char *verdict = ok ? " ok\n" : " WRONG\n";
    sys3(SYS_write, 1, (long)verdict, (long)len(verdict));
}

static __attribute__((naked)) void restore(void)
{
    __asm__ volatile("mov $15, %eax; syscall; ud2");
}

static u64 bit(int sig) { return 1ul << (sig - 1); }
static long handle(int sig, void *handler, u64 flags, u64 mask)
{
    struct action set = {(u64)handler, flags | SA_RESTORER, (u64)restore, mask};
    return sys4(SYS_rt_sigaction, sig, (long)&set, 0, 8);
}
static u64 current_mask(void)
{
    u64 mask = 0;
    sys4(SYS_rt_sigprocmask, 0, 0, (long)&mask, 8);
    return mask;
}
static void set_mask(u64 mask) { sys4(SYS_rt_sigprocmask, 2, (long)&mask, 0, 8); }
static long raise(int sig) { return sys3(SYS_kill, sys3(SYS_getpid, 0, 0, 0), sig, 0); }

static volatile int count;
static volatile struct siginfo seen;
static volatile u64 seen_mask, seen_uc_mask, seen_context;
static volatile char order[8];
static volatile int order_at;

static void note(char c) { if (order_at < 7) order[order_at++] = c; }
static int order_is(const char *want)
{
    for (int i = 0; i < 8; ++i) {
        if (order[i] != want[i]) return 0;
        if (!want[i]) return 1;
    }
    return 0;
}
static void order_reset(void) { for (int i = 0; i < 8; ++i) order[i] = 0; order_at = 0; }

static void informed(int sig, struct siginfo *info, void *context)
{
    ++count;
    seen.signo = info->signo; seen.code = info->code; seen.pid = info->pid;
    seen.uid = info->uid; seen.status = info->status; seen.error = info->error;
    seen_mask = current_mask();
    seen_uc_mask = ((struct ucontext *)context)->mask;
    seen_context = (u64)context;
    (void)sig;
}

static void siginfo_cases(void)
{
    const long pid = sys3(SYS_getpid, 0, 0, 0);
    const long uid = sys3(SYS_getuid, 0, 0, 0);
    set_mask(bit(SIGWINCH));
    handle(SIGUSR1, informed, SA_SIGINFO, bit(SIGUSR2));
    count = 0;
    raise(SIGUSR1);
    say("an SA_SIGINFO handler runs once for kill", count == 1);
    say("siginfo from kill: signo, SI_USER, no error", seen.signo == SIGUSR1 && seen.code == SI_USER && seen.error == 0);
    say("siginfo from kill: the sender's pid and uid", seen.pid == pid && seen.uid == (unsigned)uid);
    say("the handler's mask adds the signal and sa_mask", seen_mask == (bit(SIGWINCH) | bit(SIGUSR1) | bit(SIGUSR2)));
    say("ucontext keeps the mask from before the signal", seen_uc_mask == bit(SIGWINCH) && seen_context != 0);
    say("the mask is back after the handler returns", current_mask() == bit(SIGWINCH));
    set_mask(0);

    handle(SIGUSR1, informed, SA_SIGINFO | SA_NODEFER, 0);
    raise(SIGUSR1);
    say("SA_NODEFER leaves the signal unblocked in its handler", !(seen_mask & bit(SIGUSR1)));

    handle(SIGUSR1, informed, SA_SIGINFO | SA_RESETHAND, 0);
    count = 0;
    raise(SIGUSR1);
    struct action now = {};
    sys4(SYS_rt_sigaction, SIGUSR1, 0, (long)&now, 8);
    say("SA_RESETHAND runs the handler, then restores SIG_DFL", count == 1 && now.handler == 0);

    handle(SIGALRM, informed, SA_SIGINFO, 0);
    struct itimerval shot = {{0, 0}, {0, 20000}};
    struct timespec nap = {1, 0};
    count = 0;
    sys3(SYS_setitimer, 0, (long)&shot, 0);
    const long slept = sys3(SYS_nanosleep, (long)&nap, 0, 0);
    say("siginfo from an interval timer is SI_KERNEL", slept == -EINTR && count == 1 &&
        seen.signo == SIGALRM && seen.code == SI_KERNEL);

    handle(SIGCHLD, informed, SA_SIGINFO, 0);
    count = 0;
    const long child = sys3(SYS_fork, 0, 0, 0);
    if (child == 0) sys3(SYS_exit_group, 7, 0, 0);
    int status = 0;
    const long reaped = sys4(SYS_wait4, child, (long)&status, 0, 0);
    say("siginfo for SIGCHLD: CLD_EXITED, the child's pid and status",
        reaped == child && count == 1 && seen.signo == SIGCHLD && seen.code == CLD_EXITED &&
        seen.pid == child && seen.status == 7);
    handle(SIGCHLD, 0, 0, 0);
}

static void inner(int sig) { note('b'); (void)sig; }
static void outer(int sig)
{
    note('a');
    raise(SIGUSR2);
    note('c');
    (void)sig;
}

static void nesting_cases(void)
{
    handle(SIGUSR2, inner, 0, 0);
    handle(SIGUSR1, outer, 0, 0);
    order_reset();
    raise(SIGUSR1);
    say("a second signal nests inside a running handler", order_is("abc"));
    handle(SIGUSR1, outer, 0, bit(SIGUSR2));
    order_reset();
    raise(SIGUSR1);
    say("blocked by sa_mask, it runs once the handler returns", order_is("acb"));
}

static volatile unsigned handler_mxcsr, saved_mxcsr;
static void editor(int sig, struct siginfo *info, void *context)
{
    unsigned mxcsr;
    __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
    handler_mxcsr = mxcsr;
    struct ucontext *uc = context;
    uc->machine.rbx = 0x5eb3a7c0ffee1234ul;
    uc->mask |= bit(SIGWINCH);
    unsigned char *fp = (unsigned char *)uc->machine.fpstate;
    if (fp) {
        saved_mxcsr = *(unsigned *)(fp + 24);
        u64 *xmm15 = (u64 *)(fp + 160 + 15 * 16);
        xmm15[0] = 0x0123456789abcdeful;
    }
    (void)sig; (void)info;
}

static void context_cases(void)
{
    handle(SIGUSR1, editor, SA_SIGINFO, 0);
    const long pid = sys3(SYS_getpid, 0, 0, 0);
    unsigned rounding = 0x5f80, back_mxcsr = 0;
    u64 value = 1, marker = 0x193dcc5858a2b192ul, back = 0;
    long result;
    __asm__ volatile("ldmxcsr %0" :: "m"(rounding));
    __asm__ volatile("movq %0, %%xmm15" :: "r"(marker) : "xmm15");
    __asm__ volatile("syscall" : "=a"(result), "+b"(value)
                     : "a"((long)SYS_kill), "D"(pid), "S"((long)SIGUSR1) : "rcx", "r11", "memory");
    __asm__ volatile("movq %%xmm15, %0" : "=r"(back));
    __asm__ volatile("stmxcsr %0" : "=m"(back_mxcsr));
    unsigned plain = 0x1f80;
    __asm__ volatile("ldmxcsr %0" :: "m"(plain));
    say("a register the handler sets in ucontext is restored", result == 0 && value == 0x5eb3a7c0ffee1234ul);
    say("a mask the handler sets in ucontext is restored", current_mask() == bit(SIGWINCH));
    set_mask(0);
    say("the handler starts with the default MXCSR", handler_mxcsr == 0x1f80);
    say("the saved FPU state holds the interrupted MXCSR", saved_mxcsr == 0x5f80);
    say("an XMM register the handler sets in the FPU state is restored", back == 0x0123456789abcdeful);
    say("MXCSR is the interrupted one after return", back_mxcsr == 0x5f80);
}

static unsigned char alternate[16384] __attribute__((aligned(16)));
static volatile u64 local_at;
static volatile int query_flags, change_result, try_change;
static volatile struct stack saved_stack;
static void on_stack(int sig, struct siginfo *info, void *context)
{
    int here = 0;
    local_at = (u64)&here;
    struct stack old = {};
    sys3(SYS_sigaltstack, 0, (long)&old, 0);
    query_flags = old.flags;
    struct stack other = {(u64)alternate, 0, sizeof alternate};
    if (try_change) change_result = (int)sys3(SYS_sigaltstack, (long)&other, 0, 0);
    const struct ucontext *uc = context;
    saved_stack.sp = uc->stack.sp; saved_stack.flags = uc->stack.flags; saved_stack.size = uc->stack.size;
    (void)sig; (void)info;
}
static int inside(u64 at) { return at > (u64)alternate && at <= (u64)alternate + sizeof alternate; }

static void altstack_cases(void)
{
    struct stack old = {};
    say("no alternate stack at start: SS_DISABLE",
        sys3(SYS_sigaltstack, 0, (long)&old, 0) == 0 && old.flags == SS_DISABLE);
    struct stack small = {(u64)alternate, 0, 1024};
    say("an alternate stack under MINSIGSTKSZ is -ENOMEM", sys3(SYS_sigaltstack, (long)&small, 0, 0) == -ENOMEM);
    struct stack odd = {(u64)alternate, 7, sizeof alternate};
    say("an unknown sigaltstack mode is -EINVAL", sys3(SYS_sigaltstack, (long)&odd, 0, 0) == -EINVAL);
    struct stack set = {(u64)alternate, 0, sizeof alternate};
    say("sigaltstack takes a stack and reports it back",
        sys3(SYS_sigaltstack, (long)&set, (long)&old, 0) == 0 && old.flags == SS_DISABLE &&
        sys3(SYS_sigaltstack, 0, (long)&old, 0) == 0 && old.sp == (u64)alternate &&
        old.size == sizeof alternate && old.flags == 0);

    handle(SIGUSR1, on_stack, SA_SIGINFO | SA_ONSTACK, 0);
    local_at = 0;
    try_change = 1;
    raise(SIGUSR1);
    try_change = 0;
    say("an SA_ONSTACK handler runs on the alternate stack", inside(local_at));
    say("inside it, sigaltstack reports SS_ONSTACK", query_flags == SS_ONSTACK);
    say("changing the stack while on it is -EPERM", change_result == -EPERM);
    say("ucontext records the alternate stack",
        saved_stack.sp == (u64)alternate && saved_stack.flags == 0 && saved_stack.size == sizeof alternate);
    say("after return the stack is no longer in use",
        sys3(SYS_sigaltstack, 0, (long)&old, 0) == 0 && old.flags == 0);

    handle(SIGUSR1, on_stack, SA_SIGINFO, 0);
    local_at = 0;
    raise(SIGUSR1);
    say("without SA_ONSTACK the handler stays on the normal stack", local_at && !inside(local_at));

    struct stack disarm = {(u64)alternate, (int)SS_AUTODISARM, sizeof alternate};
    sys3(SYS_sigaltstack, (long)&disarm, 0, 0);
    handle(SIGUSR1, on_stack, SA_SIGINFO | SA_ONSTACK, 0);
    local_at = 0;
    raise(SIGUSR1);
    say("SS_AUTODISARM: the handler sees the stack disabled", inside(local_at) && query_flags == SS_DISABLE);
    say("SS_AUTODISARM: the stack is armed again after return",
        sys3(SYS_sigaltstack, 0, (long)&old, 0) == 0 && (unsigned)old.flags == SS_AUTODISARM &&
        old.sp == (u64)alternate);

    struct stack off = {0, SS_DISABLE, 0};
    say("SS_DISABLE removes the alternate stack",
        sys3(SYS_sigaltstack, (long)&off, 0, 0) == 0 && sys3(SYS_sigaltstack, 0, (long)&old, 0) == 0 &&
        old.flags == SS_DISABLE);
    handle(SIGUSR1, 0, 0, 0);
}

static void counted(int sig) { ++count; (void)sig; }

static long sleeper(long ms)
{
    const long child = sys3(SYS_fork, 0, 0, 0);
    if (child == 0) {
        struct timespec nap = {0, ms * 1000000};
        sys3(SYS_nanosleep, (long)&nap, 0, 0);
        sys3(SYS_exit_group, 5, 0, 0);
    }
    return child;
}

static void restart_cases(void)
{
    struct itimerval shot = {{0, 0}, {0, 30000}};
    int status = 0;

    handle(SIGALRM, counted, SA_RESTART, 0);
    count = 0;
    long child = sleeper(200);
    sys3(SYS_setitimer, 0, (long)&shot, 0);
    long reaped = sys4(SYS_wait4, child, (long)&status, 0, 0);
    say("SA_RESTART: wait4 resumes after the handler and reaps the child",
        reaped == child && count == 1 && status == (5 << 8));

    handle(SIGALRM, counted, 0, 0);
    count = 0;
    child = sleeper(200);
    sys3(SYS_setitimer, 0, (long)&shot, 0);
    reaped = sys4(SYS_wait4, child, (long)&status, 0, 0);
    say("without SA_RESTART, wait4 is -EINTR", reaped == -EINTR && count == 1);
    reaped = sys4(SYS_wait4, child, (long)&status, 0, 0);
    say("the child is still there for the next wait4", reaped == child && status == (5 << 8));

    handle(SIGALRM, counted, SA_RESTART, 0);
    count = 0;
    struct timespec nap = {1, 0};
    sys3(SYS_setitimer, 0, (long)&shot, 0);
    say("SA_RESTART does not restart nanosleep", sys3(SYS_nanosleep, (long)&nap, 0, 0) == -EINTR && count == 1);
    handle(SIGALRM, 0, 0, 0);
}

static void group_cases(void)
{
    int status = 0;
    /* One child leads a group of its own and ends first; the other stays in
     * the caller's group. setpgid from both sides, as a shell does. */
    const long apart = sys3(SYS_fork, 0, 0, 0);
    if (apart == 0) {
        sys3(SYS_setpgid, 0, 0, 0);
        struct timespec nap = {0, 20000000};
        sys3(SYS_nanosleep, (long)&nap, 0, 0);
        sys3(SYS_exit_group, 3, 0, 0);
    }
    sys3(SYS_setpgid, apart, apart, 0);
    const long near = sleeper(120);
    long reaped = sys4(SYS_wait4, 0, (long)&status, 0, 0);
    say("wait4(0) waits for a child in the caller's group", reaped == near && status == (5 << 8));
    say("wait4(0) with no child left in the group is -ECHILD", sys4(SYS_wait4, 0, (long)&status, 0, 0) == -ECHILD);
    reaped = sys4(SYS_wait4, -apart, (long)&status, 0, 0);
    say("wait4(-pgid) reaps the child in that group", reaped == apart && status == (3 << 8));
    say("wait4 for a group with no children is -ECHILD", sys4(SYS_wait4, -apart, (long)&status, 0, 0) == -ECHILD);
}

static void bad_mxcsr(int sig, struct siginfo *info, void *context)
{
    unsigned char *fp = (unsigned char *)((struct ucontext *)context)->machine.fpstate;
    if (fp) *(unsigned *)(fp + 24) = 0xffffffffu;
    (void)sig; (void)info;
}
static void bad_rip(int sig, struct siginfo *info, void *context)
{
    ((struct ucontext *)context)->machine.rip = 0x8000000000000000ul;
    (void)sig; (void)info;
}

/* Runs `handler` for SIGUSR1 in a child and returns its wait status. */
static int child_status(void *handler)
{
    int status = 0;
    const long child = sys3(SYS_fork, 0, 0, 0);
    if (child == 0) {
        handle(SIGUSR1, handler, SA_SIGINFO, 0);
        raise(SIGUSR1);
        sys3(SYS_exit_group, 9, 0, 0);
    }
    return sys4(SYS_wait4, child, (long)&status, 0, 0) == child ? status : -1;
}

static void hostile_cases(void)
{
    say("a frame with reserved MXCSR bits is SIGSEGV", (child_status(bad_mxcsr) & 0x7f) == 11);
    say("a frame returning to a non-canonical address is SIGSEGV", (child_status(bad_rip) & 0x7f) == 11);
}

__attribute__((force_align_arg_pointer, noreturn)) void _start(void)
{
    siginfo_cases();
    nesting_cases();
    context_cases();
    altstack_cases();
    restart_cases();
    group_cases();
    hostile_cases();
    sys3(SYS_exit_group, 0, 0, 0);
    for (;;) {}
}
