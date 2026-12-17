/* yt-dlp profile fixture "script": execve of a "#!" script, libc-free.
 *
 * yt-dlp is a Python script (/usr/bin/yt-dlp starts "#!/usr/bin/python3"),
 * and Linux's execve runs the interpreter it names. This file is both sides:
 *   - run with no arguments, it is the test: it starts each case with vfork
 *     and execve, waits for it and prints its exit status, or the errno of
 *     an execve that failed;
 *   - run with arguments, it is the interpreter the scripts name: it prints
 *     the argv it was given, which shows how Linux built it.
 * The scripts sit next to it (script-*). The cases:
 *   - an interpreter with an argument: the rest of the line, trimmed, is one
 *     argument, then the script's path, then the script's argv past argv[0];
 *   - spaces before the interpreter, and no argument;
 *   - a script whose interpreter is another script: both lines apply;
 *   - an interpreter that does not exist: -ENOENT;
 *   - an empty "#!" line: -ENOEXEC;
 *   - a script that names itself: -ELOOP.
 * It ends with exit_group(0).
 *
 *   clang -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector \
 *         -O1 -fuse-ld=lld -o script script.c
 */

typedef unsigned long u64;

__asm__(".text\n"
        ".globl _start\n"
        "_start:\n"
        "    mov %rsp, %rdi\n"
        "    and $-16, %rsp\n"
        "    call fixture_main\n"
        "    ud2\n"
        /* vfork as musl calls it: see fixtures/vfork. */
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
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c)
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

static void put(const char *s)
{
    sys3(1, 1, (long)s, (long)len(s));
}

static void put_number(long value)
{
    char text[24];
    int at = sizeof(text) - 1;
    const int negative = value < 0;
    unsigned long n = negative ? -(unsigned long)value : (unsigned long)value;
    text[at] = 0;
    do {
        text[--at] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    if (negative) {
        text[--at] = '-';
    }
    put(text + at);
}

static volatile long g_error;

static void run(const char *name, const char *path)
{
    char *argv[] = {"name-dropped", "one", "two words", 0};
    char *no_env[] = {0};
    g_error = 0;
    const long child = call_vfork();
    if (child == 0) {
        g_error = sys3(59, (long)path, (long)argv, (long)no_env);
        finish(127);
    }
    int status = -1;
    sys3(61, child, (long)&status, 0);
    put(name);
    if (g_error) {
        put(": execve ");
        put_number(g_error);
    } else {
        put(": exit ");
        put_number((status >> 8) & 0xff);
    }
    put("\n");
}

__attribute__((noreturn)) void fixture_main(long *stack)
{
    const long argc = stack[0];
    char **argv = (char **)(stack + 1);
    if (argc > 1) {
        put("  argv:");
        for (long i = 0; i < argc; i++) {
            put(" [");
            put(argv[i]);
            put("]");
        }
        put("\n");
        finish(4);
    }
    run("argument", "/fixtures/script-argument");
    run("no argument", "/fixtures/script-plain");
    run("nested", "/fixtures/script-nested");
    run("missing interpreter", "/fixtures/script-missing");
    run("empty line", "/fixtures/script-empty");
    run("names itself", "/fixtures/script-loop");
    finish(0);
}
