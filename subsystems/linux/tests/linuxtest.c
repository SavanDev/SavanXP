/*
 * linuxtest.sxe -- the linux-hello smoke scenario's runner (SSLX's L1 and L2
 * gates, docs/userland/LINUX.md). A SUN parent that runs each Linux fixture
 * through the launcher, /system/linux.sxe, captures its standard output
 * through a pipe, and compares the bytes and the exit status with what Linux
 * gave for the same file (subsystems/linux/profile/expected, installed under
 * /system/linux/fixtures/expected).
 *
 * The static musl fixtures of L2 are built only where the L0 profile's
 * Alpine root exists (subsystems/linux/Linux.cmake); without them each is
 * reported as skipped, not passed and not failed.
 *
 * With --tools it runs the L3 BusyBox profile and the directory, path,
 * permission and transfer edge cases.
 *
 * With --restart it is the linux-restart scenario instead: the first boot
 * runs `files write`, makes the volume durable and logs
 * "LINUX RESTART READY", the host resets the machine, and the second boot,
 * finding the file, runs `files check` and `files remove`.
 *
 * Then it asks the kernel to start images it must refuse, directly through
 * SXN_SPAWN_FLAG_SUBSYSTEM: a bad header, a truncated image and another
 * machine (damaged copies of hello the build makes), a missing file, a path out of the guest tree, a bad pointer in
 * the request and a missing handle. Each must fail with its error and leave
 * no process behind.
 *
 * Each case is a line of the system log; "LINUX TEST PASS" or
 * "LINUX TEST FAIL" ends the run.
 */
#include <stdint.h>

#include "abi/savanxp_abi.h"
#include "abi/savanxp_native_abi.h"
#include "sxn/sxn.h"

#define LAUNCHER "/system/linux.sxe"
#define GUEST "/system/linux"
#define EXPECTED GUEST "/fixtures/expected"

static int g_failures;
static int g_skipped;

static uint32_t length_of(const char *text) {
    uint32_t n = 0;
    while (text[n] != 0) {
        ++n;
    }
    return n;
}

static int same(const char *a, const char *b) {
    while (*a != 0 && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void say(const char *a, const char *b, const char *c) {
    char line[200];
    uint32_t n = 0;
    const char *parts[3] = {a, b, c};
    for (int i = 0; i < 3; ++i) {
        for (const char *p = parts[i]; *p != 0 && *p != '\n' && n + 1u < sizeof(line); ++p) {
            line[n++] = *p;
        }
    }
    line[n] = 0;
    (void)sxn_log(line);
}

static void join(char *out, uint32_t capacity, const char *dir, const char *name) {
    uint32_t n = 0;
    for (const char *p = dir; *p != 0 && n + 2u < capacity; ++p) {
        out[n++] = *p;
    }
    out[n++] = '/';
    for (const char *p = name; *p != 0 && n + 1u < capacity; ++p) {
        out[n++] = *p;
    }
    out[n] = 0;
}

/* EXPECTED/<name><suffix>. */
static void expected_path(char *out, uint32_t capacity, const char *name, const char *suffix) {
    join(out, capacity, EXPECTED, name);
    uint32_t n = length_of(out);
    for (uint32_t i = 0; suffix[i] != 0 && n + 1u < capacity; ++i) {
        out[n++] = suffix[i];
    }
    out[n] = 0;
}

static long read_file(const char *path, char *buffer, uint32_t capacity) {
    long handle = sxn_open_file(path, SXN_FILE_READ);
    if (handle < 0) {
        return -1;
    }
    uint32_t total = 0;
    for (;;) {
        long count = sxn_read(handle, buffer + total, capacity - total);
        if (count <= 0) {
            break;
        }
        total += (uint32_t)count;
    }
    (void)sxn_close(handle);
    return (long)total;
}

static int parse_status(const char *text, long size) {
    int value = 0;
    for (long i = 0; i < size && text[i] >= '0' && text[i] <= '9'; ++i) {
        value = value * 10 + (text[i] - '0');
    }
    return value;
}

/* Free memory now, after a short pause: the pages an unmap freed while
 * another core still held the space are released on that core's next flush
 * (docs/kernel/MEMORY_REGIONS.md). */
// Kibibytes as decimal text, for the failure lines.
static const char *kib_text(uint64_t bytes, char out[24]) {
    char digits[24];
    int n = 0;
    uint64_t value = bytes >> 10;
    do { digits[n++] = (char)('0' + value % 10); value /= 10; } while (value);
    for (int i = 0; i < n; ++i) out[i] = digits[n - 1 - i];
    out[n] = 0;
    return out;
}

static uint64_t settled_free_memory(void) {
    long pause = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    if (pause >= 0) {
        (void)sxn_wait_one(pause, 200);
        (void)sxn_close(pause);
    }
    struct savanxp_system_info info;
    if (sxn_system_info(&info) != 0) {
        return 0;
    }
    return info.memory_free_bytes;
}

static int live_processes(void) {
    struct savanxp_system_info info;
    if (sxn_system_info(&info) != 0) {
        return -1;
    }
    return (int)info.process_count;
}

/* One fixture through the launcher; argv[0] is the launcher's, the rest is
 * what `linux` receives. Compares with EXPECTED/<name>.stdout and .status. */
static void run(const char *name, char **arguments, int count) {
    static char output[65536];
    static char expected[65536];
    char status_text[16];
    char stdout_path[160];
    char status_path[160];

    expected_path(stdout_path, sizeof(stdout_path), name, ".stdout");
    expected_path(status_path, sizeof(status_path), name, ".status");
    long expected_size = read_file(stdout_path, expected, sizeof(expected));
    long status_size = read_file(status_path, status_text, sizeof(status_text));
    if (expected_size < 0 || status_size <= 0) {
        say("linuxtest: FAIL ", name, ": no expected output");
        g_failures++;
        return;
    }
    int expected_status = parse_status(status_text, status_size);
    if ((name[0] == 'b' && name[1] == 'b') || same(name, "jq-missing-lib") || same(name, "jq-missing-interp")) {
        expected_path(stdout_path, sizeof(stdout_path), name, ".stderr");
        long errors = read_file(stdout_path, expected + expected_size, sizeof(expected) - expected_size);
        if (errors < 0) { g_failures++; return; }
        expected_size += errors;
    }

    int32_t pipe[2] = {-1, -1};
    if (sxn_pipe_create(pipe) != 0) {
        say("linuxtest: FAIL ", name, ": no pipe");
        g_failures++;
        return;
    }
    char *argv[16];
    int argc = 0;
    argv[argc++] = LAUNCHER;
    for (int i = 0; i < count && argc < 16; ++i) {
        argv[argc++] = arguments[i];
    }
    struct sxn_spawn_request request;
    sxn_spawn_request_init(&request, LAUNCHER, argv, argc);
    request.std_handles[1] = pipe[1];
    if ((name[0] == 'b' && name[1] == 'b') || same(name, "jq-missing-lib") || same(name, "jq-missing-interp")) request.std_handles[2] = pipe[1];
    struct sxn_identity user = {.uid = 1000, .euid = 1000, .gid = 1000};
    long child = same(name, "tools-denied") ? sxn_spawn_ex_as(&request, &user) : sxn_spawn_ex(&request);
    (void)sxn_close(pipe[1]);
    if (child <= 0) {
        (void)sxn_close(pipe[0]);
        say("linuxtest: FAIL ", name, ": cannot start the launcher");
        g_failures++;
        return;
    }
    uint32_t total = 0;
    for (;;) {
        long got = sxn_read(pipe[0], output + total, sizeof(output) - total);
        if (got <= 0) {
            break;
        }
        total += (uint32_t)got;
    }
    (void)sxn_close(pipe[0]);
    int status = -1;
    long reaped = sxn_waitpid(child, &status);

    uint32_t output_start = 0;
    uint32_t expected_start = 0;
    if (same(name, "jq-missing-interp")) {
        /* chroot on Linux and the SUN launcher have different prefixes;
         * compare the complete error description and the 127 exit status. */
        for (uint32_t i = 0; i + 1 < total; ++i)
            if (output[i] == ':' && output[i + 1] == ' ') output_start = i + 2;
        for (uint32_t i = 0; (long)(i + 1) < expected_size; ++i)
            if (expected[i] == ':' && expected[i + 1] == ' ') expected_start = i + 2;
    }
    int same = (long)(total - output_start) == expected_size - expected_start;
    for (uint32_t i = 0; same && i < total - output_start; ++i) {
        same = output[output_start + i] == expected[expected_start + i];
    }
    if (!same) {
        uint32_t at = 0;
        uint32_t start = 0;
        while (at < total && (long)at < expected_size && output[at] == expected[at]) {
            if (output[at] == '\n') {
                start = at + 1u;
            }
            ++at;
        }
        char got_line[100];
        char wanted_line[100];
        uint32_t n = 0;
        for (uint32_t i = start; i < total && output[i] != '\n' && n + 1u < sizeof(got_line); ++i) {
            got_line[n++] = output[i];
        }
        got_line[n] = 0;
        n = 0;
        for (uint32_t i = start; (long)i < expected_size && expected[i] != '\n' && n + 1u < sizeof(wanted_line); ++i) {
            wanted_line[n++] = expected[i];
        }
        wanted_line[n] = 0;
        say("linuxtest: got    ", got_line, "");
        say("linuxtest: wanted ", wanted_line, "");
    }
    int ok = same && reaped == child && status == expected_status;
    say(ok ? "linuxtest: ok   " : "linuxtest: FAIL ", name,
        !same ? " (output differs)" : status != expected_status ? " (status differs)" : "");
    if (!ok) {
        g_failures++;
    }
}

/* A fixture that is only there when the build had the musl root. */
static int have_fixture(const char *file) {
    char path[160];
    struct sxn_file_info info;
    join(path, sizeof(path), GUEST "/fixtures", file);
    if (sxn_query_path(path, &info) == 0) {
        return 1;
    }
    say("linuxtest: skip ", file, " (not built: no musl root, see subsystems/linux/Linux.cmake)");
    g_skipped++;
    return 0;
}

/* A Linux spawn the kernel must refuse with `error`, leaving nothing. */
static void refuse(const char *what, const char *path, const struct sxn_spawn_subsystem *linux_abi,
                   int std_handle, long error) {
    char *argv[1] = {(char *)path};
    struct sxn_spawn_request request;
    sxn_spawn_request_init(&request, path, argv, 1);
    if (std_handle >= 0) {
        request.std_handles[1] = std_handle;
    }
    int before = live_processes();
    long result = sxn_spawn_ex_subsystem(&request, linux_abi);
    int after = live_processes();
    int ok = result == error && before == after && before > 0;
    if (result > 0) {
        int status = 0;
        (void)sxn_waitpid(result, &status);
    }
    say(ok ? "linuxtest: ok   refuses " : "linuxtest: FAIL refuses ", what, "");
    if (!ok) {
        g_failures++;
    }
}

static void test_refusals(void) {
    struct sxn_spawn_subsystem linux_abi = {.subsystem = SXN_SUBSYSTEM_LINUX, .envc = 0, .envp = 0};

    /* Damaged copies of hello, made by the build (subsystems/linux/profile/
     * damage.py) so they carry the fixture's permissions. */
    refuse("a bad header", "/fixtures/bad-header", &linux_abi, -1, -SAVANXP_ENOEXEC);
    refuse("a truncated image", "/fixtures/truncated", &linux_abi, -1, -SAVANXP_ENOEXEC);
    refuse("another machine", "/fixtures/other-machine", &linux_abi, -1, -SAVANXP_ENOEXEC);
    refuse("a missing file", "/fixtures/no-such-file", &linux_abi, -1, -SAVANXP_ENOENT);
    refuse("a path out of the guest tree", "/../../system/linux.sxe", &linux_abi, -1, -SAVANXP_ENOENT);
    refuse("a relative path", "fixtures/hello", &linux_abi, -1, -SAVANXP_ENOENT);
    refuse("a missing handle", "/fixtures/hello", &linux_abi, 77, -SAVANXP_EBADF);
    refuse("no subsystem block", "/fixtures/hello", (const struct sxn_spawn_subsystem *)0x1000, -1,
           -SAVANXP_EINVAL);
    struct sxn_spawn_subsystem bad_env = {.subsystem = SXN_SUBSYSTEM_LINUX, .envc = 1, .envp = 0x1000};
    refuse("a bad environment pointer", "/fixtures/hello", &bad_env, -1, -SAVANXP_EINVAL);
    struct sxn_spawn_subsystem bad_id = {.subsystem = 99, .envc = 0, .envp = 0};
    refuse("an unknown subsystem", "/fixtures/hello", &bad_id, -1, -SAVANXP_EINVAL);
}

/* The linux-restart scenario's two boots (see the top of the file). */
static int restart(void) {
    struct sxn_file_info info;
    if (!have_fixture("files")) {
        say("LINUX RESTART FAIL", "", "");
        return 1;
    }
    if (sxn_query_path(GUEST "/work/l2-files.dat", &info) != 0) {
        char *write[] = {"/fixtures/files", "write", "/work"};
        run("files-write", write, 3);
        /* Durable before the reset: flushing any file of the volume syncs
         * the whole of it, the fixture's file with it. */
        long marker = sxn_create_file(GUEST "/work/restart-marker", SXN_CREATE_ALWAYS);
        int durable = marker >= 0 && sxn_flush_file(marker) == 0;
        if (marker >= 0) {
            (void)sxn_close(marker);
        }
        if (g_failures != 0 || !durable) {
            say("LINUX RESTART FAIL", durable ? "" : ": the volume did not sync", "");
            return 1;
        }
        say("LINUX RESTART READY", "", "");
        long never = sxn_event_create(SXN_EVENT_MANUAL_RESET);
        for (;;) {
            (void)sxn_wait_one(never, -1);
        }
    }
    char *check[] = {"/fixtures/files", "check", "/work"};
    run("files-check", check, 3);
    char *remove[] = {"/fixtures/files", "remove", "/work"};
    run("files-remove", remove, 3);
    say(g_failures == 0 ? "LINUX RESTART PASS" : "LINUX RESTART FAIL", "", "");
    return g_failures == 0 ? 0 : 1;
}

static int tools(void) {
    struct sxn_file_info info;
    if (sxn_query_path(GUEST "/bin/busybox.static", &info) != 0) {
        say("LINUX TOOLS FAIL: pinned BusyBox missing", "", ""); return 1;
    }
    char *prepare[] = {"/bin/busybox.static", "mkdir", "-p", "/work/tree/a/b"};
    run("bb-mkdir", prepare, 4);
    const char *paths[] = {GUEST "/work/tree/a/f.txt", GUEST "/work/tree/z"};
    const char *data[] = {"one\ntwo three\n", "x\n"};
    for (int i = 0; i < 2; ++i) {
        long h = sxn_create_file(paths[i], SXN_CREATE_ALWAYS);
        if (h < 0 || sxn_write(h, data[i], length_of(data[i])) != (long)length_of(data[i])) g_failures++;
        if (h >= 0) (void)sxn_close(h);
    }
    char *echo[] = {"/bin/busybox.static", "echo", "hello", "world"}; run("bb-echo", echo, 4);
    char *cat[] = {"/bin/busybox.static", "cat", "/work/tree/a/f.txt"}; run("bb-cat", cat, 3);
    char *ls[] = {"/bin/busybox.static", "ls", "-1", "/work/tree", "/work/tree/a"}; run("bb-ls", ls, 5);
    /* The applets by name, through their links to the same BusyBox. */
    char *link_echo[] = {"/bin/echo", "hello", "world"}; run("bb-echo", link_echo, 3);
    char *link_cat[] = {"/bin/cat", "/work/tree/a/f.txt"}; run("bb-cat", link_cat, 2);
    char *link_wc[] = {"/usr/bin/wc", "/work/tree/a/f.txt"}; run("bb-wc", link_wc, 2);
    /* And from a shell, which finds them in PATH: the case that needs them. */
    char *shell[] = {"-e", "PATH=/bin:/usr/bin", "/bin/sh", "-c", "ls -1 /work/tree /work/tree/a"};
    run("bb-ls", shell, 5);
    /* A pipeline: the reader must see the end once the writer is gone. */
    char *pipeline[] = {"-e", "PATH=/bin:/usr/bin", "/bin/sh", "-c", "cat /work/tree/a/f.txt | cat"};
    run("bb-cat", pipeline, 5);
    /* /dev/null from a shell: written, read, and opened by `2>` with O_CREAT. */
    char *null[] = {"-e", "PATH=/bin:/usr/bin", "/bin/sh", "-c",
                    "echo gone >/dev/null; echo hidden 2>/dev/null >&2; cat /dev/null; wc -c </dev/null; echo kept"};
    run("bb-null", null, 5);
    char *pwd[] = {"/bin/busybox.static", "pwd"}; run("bb-pwd-root", pwd, 2);
    char *wc[] = {"/bin/busybox.static", "wc", "/work/tree/a/f.txt"}; run("bb-wc", wc, 3);
    char *mkdir[] = {"/bin/busybox.static", "mkdir", "-p", "/work/tree/new/deeper"}; run("bb-mkdir", mkdir, 4);
    char *missing[] = {"/bin/busybox.static", "cat", "/work/tree/missing"}; run("bb-cat-missing", missing, 3);
    char *edges[] = {"/fixtures/tools"}; run("tools", edges, 1);
    char *denied[] = {"/fixtures/tools", "denied"}; run("tools-denied", denied, 2);
    say(g_failures == 0 ? "LINUX TOOLS PASS" : "LINUX TOOLS FAIL", "", "");
    return g_failures != 0;
}

/* Platform policy assertions, separate from the byte-for-byte Linux cases.
 * SSLX has no signal delivery yet: a protection #PF exits with 128 + 14. */
static void dynamic_policy(const char *mode, int wanted) {
    char *argv[] = {LAUNCHER, "/fixtures/dynamic", (char *)mode};
    struct sxn_spawn_request request;
    sxn_spawn_request_init(&request, LAUNCHER, argv, 3);
    long child = sxn_spawn_ex(&request);
    int status = -1;
    int ok = child > 0 && sxn_waitpid(child, &status) == child && status == wanted;
    say(ok ? "linuxtest: ok   dynamic policy " : "linuxtest: FAIL dynamic policy ", mode, "");
    if (!ok) g_failures++;
}

static int dynamic(const char *mode) {
    struct sxn_spawn_subsystem linux_abi = {.subsystem = SXN_SUBSYSTEM_LINUX, .envc = 0, .envp = 0};
    if (same(mode, "nointerp")) {
        /* Linux execve refuses the original jq with ENOENT when PT_INTERP
         * cannot be opened. There is no guest chroot wrapper in SSLX. */
        refuse("a missing interpreter", "/usr/bin/jq", &linux_abi, -1, -SAVANXP_ENOENT);
        char *jq[] = {"/usr/bin/jq", "--version"};
        run("jq-missing-interp", jq, 2);
    } else if (same(mode, "nolib")) {
        char *jq[] = {"/usr/bin/jq", "--version"};
        run("jq-missing-lib", jq, 2);
    } else {
        refuse("duplicate PT_INTERP", "/fixtures/interp-duplicate", &linux_abi, -1, -SAVANXP_ENOEXEC);
        refuse("nested PT_INTERP", "/fixtures/interp-nested", &linux_abi, -1, -SAVANXP_ENOEXEC);
        refuse("unterminated PT_INTERP", "/fixtures/interp-unterminated", &linux_abi, -1, -SAVANXP_ENOEXEC);
        const uint64_t before = settled_free_memory();
        char *edges[] = {"/fixtures/dynamic"};
        run("dynamic", edges, 1);
        dynamic_policy("wx", 0);
        dynamic_policy("write", 128 + 14);
        dynamic_policy("execute", 128 + 14);
        const uint64_t after = settled_free_memory();
        if (before == 0 || after + (1u << 20) < before) {
            say("linuxtest: FAIL dynamic memory was not returned", "", "");
            g_failures++;
        }
        long file = sxn_create_file(GUEST "/work/in.json", SXN_CREATE_ALWAYS);
        const char input[] = "{\"a\":[1,2,3],\"s\":\"abbbc\"}\n";
        if (file < 0 || sxn_write(file, input, sizeof(input) - 1) != sizeof(input) - 1) g_failures++;
        if (file >= 0) (void)sxn_close(file);
        char *jq[] = {"-e", "HOME=/root", "/usr/bin/jq", "-c",
            "{d: (.a | map(. * 2)), m: (.s | test(\"ab+c\"))}", "/work/in.json"};
        run("jq", jq, 6);
    }
    say(g_failures == 0 ? "LINUX DYNAMIC PASS" : "LINUX DYNAMIC FAIL", "", "");
    return g_failures != 0;
}

static long start_service(const char* path) {
    char* args[] = {(char*)path};
    struct sxn_spawn_request request; sxn_spawn_request_init(&request, path, args, 1);
    return sxn_spawn_ex(&request);
}

static int transport(void) {
    long port = sxn_port_create("x11d.1");
    int32_t output[2];
    if (port < 0 || sxn_pipe_create(output)) return 0;
    char* args[] = {LAUNCHER, "/fixtures/transport"};
    struct sxn_spawn_request request; sxn_spawn_request_init(&request, LAUNCHER, args, 2);
    request.std_handles[1] = output[1]; request.std_handles[2] = output[1];
    long child = sxn_spawn_ex(&request); (void)sxn_close(output[1]);
    int ok = child > 0 && sxn_wait_one(port, 3000) >= 0;
    struct sxn_port_connection connection;
    if (ok) ok = sxn_port_accept(port, &connection) == 0;
    if (ok) {
        char byte;
        int exchange = sxn_wait_one(connection.read_handle, 3000) >= 0 &&
            sxn_read(connection.read_handle, &byte, 1) == 1 && byte == 'N';
        if (exchange) exchange = sxn_write(connection.write_handle, "abcdEFGH", 8) == 8;
        if (exchange) exchange = sxn_wait_one(connection.read_handle, 3000) >= 0 &&
            sxn_read(connection.read_handle, &byte, 1) == 0;
        if (exchange) exchange = sxn_write(connection.write_handle, "Z", 1) == 1;
        (void)sxn_close(connection.read_handle); (void)sxn_close(connection.write_handle);
        ok = exchange;
    }
    (void)sxn_close(port);
    char result[128]; unsigned count = 0;
    while (count + 1 < sizeof(result) && sxn_wait_one(output[0], 3000) >= 0) {
        long n = sxn_read(output[0], result + count, sizeof(result) - count - 1);
        if (n <= 0) break;
        count += n;
    }
    result[count] = 0; (void)sxn_close(output[0]);
    if (child > 0) {
        if (!ok) (void)sxn_terminate(child, 1);
        int status = -1; (void)sxn_waitpid(child, &status); if (status) ok = 0;
    }
    if (!same(result, "transport ok\n")) { say("linux transport: ", result, ""); ok = 0; }
    say(ok ? "linux transport: nonblocking, vectors, poll, errors and half-close PASS" : "linux transport: FAIL", "", "");
    return ok;
}

enum x_program { XCLIENT, XEYES, XTERM, XWGET, XWGET_DNS, XWGET_HTTPS, XPYTHON_HTTPS, XYTDLP };
static const char *const xterm_markers[] = {
    GUEST "/tmp/sx-xterm-a", GUEST "/tmp/sx-xterm-b",
};

static long attached_tcp_sockets(void) {
    const long net = sxn_open_device("net0", SXN_DEVICE_READ);
    if (net < 0) return net;
    struct savanxp_net_tcp_lifetimes life = {0};
    const long result = sxn_device_control(net, NET_IOC_GET_TCP_LIFETIMES, (unsigned long)&life);
    (void)sxn_close(net);
    return result < 0 ? result : (long)life.attached;
}

struct wget_dns_fixture {
    long socket;
    unsigned answered, missing;
    int https;
    uint16_t positive_port, negative_port;
};

static int dns_name_is(const unsigned char *data, unsigned available,
                       const char *name, unsigned size) {
    if (available < size) return 0;
    for (unsigned i = 0; i < size; ++i)
        if (data[i] != (unsigned char)name[i]) return 0;
    return 1;
}

/* A deterministic UDP resolver on the guest's QEMU IPv4 address. Only the
 * two test names are served. No host DNS settings or public names are used. */
static int poll_wget_dns(struct wget_dns_fixture *fixture) {
    unsigned char wire[512];
    struct sxn_ipv4_endpoint peer = {0};
    const long n = sxn_socket_recvfrom(fixture->socket, wire, sizeof(wire), &peer);
    if (n == -SAVANXP_EAGAIN) return 1;
    if (n < 17 || wire[2] & 0xf8 || wire[4] || wire[5] != 1) return 0;
    static const char positive[] = "\004wget\004sslx\004test";
    static const char negative[] = "\007missing\004sslx\004test";
    unsigned name_bytes = dns_name_is(wire + 12, n - 12, positive, sizeof(positive)) ? sizeof(positive) : 0;
    if (fixture->https) {
        static const char good[] = "\004good\003tls\007savanxp";
        static const char rogue[] = "\005rogue\003tls\007savanxp";
        static const char wrong[] = "\011wrongname\003tls\007savanxp";
        if (dns_name_is(wire + 12, n - 12, good, sizeof(good))) name_bytes = sizeof(good);
        if (dns_name_is(wire + 12, n - 12, rogue, sizeof(rogue))) name_bytes = sizeof(rogue);
        if (dns_name_is(wire + 12, n - 12, wrong, sizeof(wrong))) name_bytes = sizeof(wrong);
    }
    const int known = name_bytes != 0;
    const int missing = dns_name_is(wire + 12, n - 12, negative, sizeof(negative));
    if (!known && !missing) return 0;
    unsigned end = 12 + (known ? name_bytes : sizeof(negative));
    if (end + 4 > (unsigned)n || wire[end] || wire[end + 2] || wire[end + 3] != 1 ||
        (wire[end + 1] != 1 && wire[end + 1] != 28)) return 0;
    const int answer = known && wire[end + 1] == 1;
    wire[2] = 0x80 | (wire[2] & 1);  /* response, echo recursion desired */
    wire[3] = 0x80 | (missing ? 3 : 0);  /* recursion available, NXDOMAIN */
    wire[6] = wire[8] = wire[9] = wire[10] = wire[11] = 0;
    wire[7] = answer;
    end += 4;
    if (answer) {
        static const unsigned char rr[] = {0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 0, 2, 2};
        for (unsigned i = 0; i < sizeof(rr); ++i) wire[end++] = rr[i];
    }
    if (sxn_socket_sendto(fixture->socket, wire, end, &peer) != (long)end) return 0;
    if (answer) {
        ++fixture->answered;
        fixture->positive_port = peer.port;
    }
    if (missing) {
        ++fixture->missing;
        fixture->negative_port = peer.port;
    }
    return 1;
}

static int udp_port_released(uint16_t port) {
    if (!port) return 0;
    const long handle = sxn_socket_create(SXN_SOCKET_UDP);
    if (handle < 0) return 0;
    const struct sxn_ipv4_endpoint endpoint = {0, port, 0};
    const int result = sxn_socket_bind(handle, &endpoint) == 0;
    (void)sxn_close(handle);
    return result;
}

static int contains(const char *text, const char *part) {
    for (; *text; ++text) {
        unsigned i = 0;
        while (part[i] && text[i] == part[i]) ++i;
        if (!part[i]) return 1;
    }
    return 0;
}

/* GNU Wget returns 5 for a certificate verification error; Python's uncaught
 * URLError ends it with 1, after printing OpenSSL's CERTIFICATE_VERIFY_FAILED.
 * Both failed handshakes must leave no body (an -O file or Python's open() can
 * be created empty up front). The final case checks the TLS fixture's
 * /blob.sha256 response byte for byte. */
static int https_case(unsigned test, long tcp_before, const struct wget_dns_fixture *fixture, int python) {
    char status_path[] = GUEST "/tmp/sx-https-status-1";
    char body_path[] = GUEST "/tmp/sx-https-body-1";
    char log_path[] = GUEST "/tmp/sx-https-log-1";
    status_path[sizeof(status_path) - 2] += test;
    body_path[sizeof(body_path) - 2] += test;
    log_path[sizeof(log_path) - 2] += test;
    char status[8] = {0};
    if (read_file(status_path, status, sizeof(status) - 1) < 2) return 0;
    static const char body[] = "f4e02bc61ce34e24b0f2a4694d067f1fda7f93345d149513ae9a3e66354f85d4";
    char got[sizeof(body) + 1] = {0};
    const long size = read_file(body_path, got, sizeof(got) - 1);
    static char diagnostic[16384];
    for (unsigned i = 0; i < sizeof(diagnostic); ++i) diagnostic[i] = 0;
    (void)read_file(log_path, diagnostic, sizeof(diagnostic) - 1);
    const int refused = python ? same(status, "1\n") && contains(diagnostic, "CERTIFICATE_VERIFY_FAILED")
                               : same(status, "5\n");
    const int expected = test < 2 ? refused && size <= 0 :
        same(status, "0\n") && size == (long)sizeof(body) - 1 && same(got, body);
    if (!expected || !fixture->answered || !udp_port_released(fixture->positive_port) ||
        attached_tcp_sockets() != tcp_before) {
        say(python ? "LINUX PYTHON HTTPS FAIL unexpected exit, body or socket lifetime: "
                   : "LINUX WGET HTTPS FAIL unexpected exit, body or socket lifetime: ", status, "");
        say(python ? "linux-python HTTPS: " : "linux-wget HTTPS: ", diagnostic, "");
        return -1;
    }
    return 1;
}

/* The yt-dlp profile (docs/userland/LINUX_YTDLP_PROFILE.md): case 1 is the
 * untrusted server, which yt-dlp refuses with OpenSSL's
 * CERTIFICATE_VERIFY_FAILED and exit 1, saving nothing; case 2 the clip's own
 * URL and case 3 the page that names it, each saved whole (the host's
 * http_fixture.CLIP_SHA256, checked by BusyBox's sha256sum in the guest). No
 * case may leave a .part file. */
static int ytdlp_case(unsigned test, long tcp_before, const struct wget_dns_fixture *fixture) {
    char status_path[] = GUEST "/tmp/sx-ytdlp-status-1";
    char sum_path[] = GUEST "/tmp/sx-ytdlp-sum-1";
    char log_path[] = GUEST "/tmp/sx-ytdlp-log-1";
    char media_path[] = GUEST "/tmp/sx-ytdlp-1.webm";
    char part_path[] = GUEST "/tmp/sx-ytdlp-1.webm.part";
    status_path[sizeof(status_path) - 2] += test;
    sum_path[sizeof(sum_path) - 2] += test;
    log_path[sizeof(log_path) - 2] += test;
    media_path[sizeof(media_path) - 7] += test;
    part_path[sizeof(part_path) - 12] += test;
    char status[8] = {0};
    if (read_file(status_path, status, sizeof(status) - 1) < 2) return 0;
    static const char clip[] = "5f64b21858004938e630f900519299ced5f9390a41b17691bffd93803761604a";
    char sum[sizeof(clip)] = {0};
    (void)read_file(sum_path, sum, sizeof(sum) - 1);
    static char diagnostic[16384];
    for (unsigned i = 0; i < sizeof(diagnostic); ++i) diagnostic[i] = 0;
    (void)read_file(log_path, diagnostic, sizeof(diagnostic) - 1);
    struct sxn_file_info info;
    const int saved = sxn_query_path(media_path, &info) == 0;
    const int part_left = sxn_query_path(part_path, &info) != -SAVANXP_ENOENT;
    const int expected = test == 0
        ? same(status, "1\n") && contains(diagnostic, "CERTIFICATE_VERIFY_FAILED") && !saved
        : same(status, "0\n") && saved && same(sum, clip);
    const int udp_released = udp_port_released(fixture->positive_port);
    const long tcp_now = attached_tcp_sockets();
    if (!expected || part_left || !fixture->answered || !udp_released || tcp_now != tcp_before) {
        say("LINUX YTDLP FAIL unexpected exit, file or socket lifetime: ", status, "");
        say("linux-ytdlp: expected exit and file ", expected ? "yes" : "no", "");
        say("linux-ytdlp: saved file ", saved ? "present" : "absent", part_left ? ", .part left" : ", no .part");
        say("linux-ytdlp: sha256 ", sum, "");
        say("linux-ytdlp: DNS ", fixture->answered ? "answered" : "never asked",
            udp_released ? ", UDP port released" : ", UDP port still bound");
        say("linux-ytdlp: TCP sockets ", tcp_now == tcp_before ? "as before" : "left attached", "");
        // The whole log, a line at a time: a Python traceback is many lines.
        for (char *line = diagnostic; *line;) {
            char *end = line;
            while (*end && *end != '\n') ++end;
            const char kept = *end;
            *end = 0;
            say("linux-ytdlp: ", line, "");
            if (!kept) break;
            line = end + 1;
        }
        return -1;
    }
    return 1;
}

static int xclient(enum x_program mode, unsigned attempt_no) {
    const int eyes = mode == XEYES;
    const int python = mode == XPYTHON_HTTPS;
    const int ytdlp = mode == XYTDLP;
    const int https = mode == XWGET_HTTPS || python || ytdlp;
    const char *https_label = ytdlp ? "LINUX YTDLP" : python ? "LINUX PYTHON HTTPS" : "LINUX WGET HTTPS";
    const int dns = mode == XWGET_DNS || https;
    const int wget = mode == XWGET || dns;
    const int term = mode == XTERM || wget;
    const char *cycle_label = attempt_no == 0 ? "1" : attempt_no == 1 ? "2" : "3";
    if (mode == XCLIENT && !transport()) { say("LINUX XCLIENT FAIL transport", "", ""); return 1; }
    const long pause = sxn_event_create(0);
    long compositor = start_service("/system/compositord.sxe");
    long wm = 0;
    int started = 0;
    for (int attempt = 0; attempt < 300; ++attempt) {
        struct sxn_process_query query;
        if (wm > 0 && sxn_process_query(wm, &query) == 0 && query.state == SXN_PROCESS_ENDED) {
            int status; (void)sxn_waitpid(wm, &status); wm = 0;
        }
        if (wm <= 0) wm = start_service("/system/windowd.sxe");
        int32_t handles[2];
        if (sxn_port_connect("windowd", handles) == 0) {
            (void)sxn_close(handles[0]); (void)sxn_close(handles[1]); started = 1; break;
        }
        (void)sxn_wait_one(pause, 100);
    }
    if (!started || compositor <= 0) { say("LINUX XCLIENT FAIL desktop startup", "", ""); return 1; }
    (void)sxn_wait_one(pause, 500);
    const int before = live_processes();
    const long tcp_before = wget ? attached_tcp_sockets() : 0;
    if (tcp_before < 0) {
        say("LINUX WGET FAIL TCP diagnostics", "", "");
        return 1;
    }
    const uint64_t memory = settled_free_memory();
    struct savanxp_system_info resources_before = {0};
    if (sxn_system_info(&resources_before)) ++g_failures;
    struct sxn_process_query wm_before = {0}, compositor_before = {0};
    if (sxn_process_query(wm, &wm_before) || sxn_process_query(compositor, &compositor_before)) ++g_failures;
    int32_t output[2];
    if (sxn_pipe_create(output)) { say("LINUX XCLIENT FAIL capture pipe", "", ""); return 1; }
    struct wget_dns_fixture fixture = {0};
    fixture.https = https;
    if (dns) {
        const struct sxn_ipv4_endpoint here = {0, 53, 0};
        static const char resolver[] = "nameserver 10.0.2.15\noptions timeout:1 attempts:2\n";
        fixture.socket = sxn_socket_create(SXN_SOCKET_UDP);
        if (fixture.socket < 0 || sxn_socket_bind(fixture.socket, &here) != 0 ||
            sxn_write_file(GUEST "/etc/resolv.conf", resolver, sizeof(resolver) - 1) != 0) {
            say("LINUX WGET DNS FAIL fixture setup", "", "");
            return 1;
        }
    }
    char* args[] = {LAUNCHER, "-e", "DISPLAY=:0", eyes ? "/usr/bin/xeyes" : "/fixtures/xclient"};
    char* terminal[] = {LAUNCHER, "-e", "DISPLAY=:0", "-e", "TERM=xterm", "-e", "SHELL=/bin/sh",
                        "-e", "PATH=/bin:/usr/bin", "/usr/bin/xterm", "-ut", "-title", "SSLX smoke"};
    struct sxn_spawn_request request;
    sxn_spawn_request_init(&request, LAUNCHER, term ? terminal : args,
                           term ? sizeof(terminal) / sizeof(*terminal) : sizeof(args) / sizeof(*args));
    request.std_handles[1] = output[1]; request.std_handles[2] = output[1];
    const long child = sxn_spawn_ex(&request); (void)sxn_close(output[1]);
    if (child <= 0) { say("LINUX XCLIENT FAIL spawn", "", ""); return 1; }
    (void)sxn_set_nonblocking(output[0], 1);
    static int cycle;
    if (eyes) { ++cycle; say("LINUX XEYES READY ", cycle == 1 ? "1" : "2", ""); }
    if (https) say(https_label, " READY ", cycle_label);
    else if (term) say(dns ? "LINUX WGET DNS READY " : wget ? "LINUX WGET READY " : "LINUX XTERM READY ", cycle_label, "");
    char line[256]; unsigned used = 0;
    int mapped = 0, exposed = 0, resized = 0, redrawn = 0, deleted = 0, closed = 0;
    int command_ran = 0, observing = 0, resized_terminal = 0;
    // Python imports its standard library through SSLX before it connects,
    // which is slow under TCG; yt-dlp imports several hundred modules more.
    const uint64_t deadline = sxn_clock_ns() +
        (ytdlp ? 600000000000ull : python ? 300000000000ull : https ? 170000000000ull : 90000000000ull);
    int negative_checked = 0;
    for (;;) {
        if (dns && !poll_wget_dns(&fixture)) {
            say(https ? https_label : "LINUX WGET DNS", https ? " FAIL DNS fixture" : " FAIL UDP fixture", "");
            ++g_failures;
            break;
        }
        if (https && !command_ran) {
            const int result = ytdlp ? ytdlp_case(attempt_no, tcp_before, &fixture)
                                     : https_case(attempt_no, tcp_before, &fixture, python);
            if (result < 0) { ++g_failures; break; }
            if (result > 0) {
                say(https_label, " CASE ", cycle_label);
                command_ran = 1;
            }
        }
        if (dns && !https && !negative_checked) {
            char value[8] = {0};
            const long n = read_file(GUEST "/tmp/sx-wget-negative", value, sizeof(value) - 1);
            if (n >= 2) {
                struct sxn_file_info unused;
                if (!same(value, "1\n") || !fixture.missing ||
                    !udp_port_released(fixture.negative_port) ||
                    sxn_query_path(GUEST "/tmp/sx-wget-missing", &unused) != -SAVANXP_ENOENT) {
                    say("LINUX WGET DNS FAIL negative name or DNS socket cleanup", "", "");
                    ++g_failures;
                    break;
                }
                negative_checked = 1;
                say("LINUX WGET DNS NXDOMAIN", "", "");
            }
        }
        if (wget && !https && !command_ran) {
            const char* status_path = attempt_no ? GUEST "/tmp/sx-wget-status-b" : GUEST "/tmp/sx-wget-status-a";
            const char* body_path = attempt_no ? GUEST "/tmp/sx-wget-b" : GUEST "/tmp/sx-wget-a";
            char status_text[8] = {0};
            const long status_size = read_file(status_path, status_text, sizeof(status_text) - 1);
            if (status_size >= 2) {
                // The host sends two fragments of a known binary pattern.
                char body[3073];
                const long size = read_file(body_path, body, sizeof(body));
                int good = same(status_text, "0\n") && size == 3072;
                for (long i = 0; good && i < size; ++i)
                    if ((unsigned char)body[i] != (unsigned char)(i * 17 + 3)) good = 0;
                if (!good) {
                    say("LINUX WGET FAIL exit or body: ", status_text, "");
                    ++g_failures;
                    break;
                }
                if (dns && (!negative_checked || !fixture.answered || !udp_port_released(fixture.positive_port))) {
                    say("LINUX WGET DNS FAIL positive lookup or DNS socket cleanup", "", "");
                    ++g_failures;
                    break;
                }
                if (attached_tcp_sockets() != tcp_before) {
                    say("LINUX WGET FAIL attached TCP socket after exit", "", "");
                    ++g_failures;
                    break;
                }
                command_ran = 1;
                say(dns ? "LINUX WGET DNS BODY " : "LINUX WGET BODY ", cycle_label, "");
            }
        }
        if (term && !wget && !command_ran) {
            char result[16] = {0};
            const long length = read_file(xterm_markers[attempt_no], result, sizeof(result));
            if (length == 6 && same(result, "Linux\n")) {
                command_ran = 1;
                say("LINUX XTERM COMMAND ", cycle_label, "");
            }
        }
        if (term && !wget && attempt_no == 1 && command_ran && !resized_terminal) {
            // The Linux observer first writes its two process IDs. It only
            // appends a window size after SIGWINCH and a changed TIOCGWINSZ.
            unsigned char result[17];
            const long length = read_file(GUEST "/work/xterm-terminal-observer",
                                          (char *)result, sizeof(result));
            if (!observing && length == 8) {
                observing = 1;
                say("LINUX XTERM OBSERVING", "", "");
            }
            if (observing && length == 16 && (result[8] || result[9]) && (result[10] || result[11])) {
                resized_terminal = 1;
                say("LINUX XTERM RESIZED", "", "");
            }
        }
        char byte;
        const long n = sxn_read(output[0], &byte, 1);
        if (!n) break;
        if (n < 0) {
            if (n != -SAVANXP_EAGAIN || sxn_clock_ns() >= deadline) { ++g_failures; break; }
            (void)sxn_wait_one(output[0], 100); continue;
        }
        if (byte != '\n') { if (used + 1 < sizeof(line)) line[used++] = byte; else ++g_failures; continue; }
        line[used] = 0; used = 0;
        say("linux-xclient: ", line, "");
        if (same(line, "window mapped")) ++mapped;
        if (same(line, "expose 200x150")) {
            if (!exposed) (void)sxn_log("LINUX XCLIENT READY");
            ++exposed;
        }
        if (same(line, "resize 260x180")) ++resized;
        if (same(line, "expose 260x180")) ++redrawn;
        if (same(line, "delete requested")) ++deleted;
        if (same(line, "closed")) ++closed;
    }
    (void)sxn_close(output[0]);
    struct sxn_process_query child_query;
    if (sxn_process_query(child, &child_query) == 0 && child_query.state != SXN_PROCESS_ENDED && g_failures)
        (void)sxn_terminate(child, 1);
    int status = -1; (void)sxn_waitpid(child, &status);
    if (status || (term ? (!command_ran || (!wget && attempt_no == 1 && !resized_terminal)) : used != 0) ||
        (mode == XCLIENT && (mapped != 1 || !exposed || resized != 1 || !redrawn || deleted != 1 || closed != 1))) {
        say("linux-xclient: FAIL exit status or client checks", "", "");
        ++g_failures;
    }
    // The worker releases its window on exit, the service reaps it, and the
    // idle service exits. Check the listener name, process count, desktop
    // handles and reclaimed memory after that asynchronous cleanup.
    int clean = 0;
    for (int attempt = 0; attempt < 100; ++attempt) {
        struct sxn_process_query wm_after, compositor_after;
        struct savanxp_system_info resources_after;
        if (sxn_system_info(&resources_after) == 0 && resources_after.sections_live == resources_before.sections_live &&
            resources_after.file_sections_live == resources_before.file_sections_live && live_processes() == before && sxn_process_query(wm, &wm_after) == 0 &&
            sxn_process_query(compositor, &compositor_after) == 0 &&
            wm_after.handle_count == wm_before.handle_count && compositor_after.handle_count == compositor_before.handle_count) {
            int32_t handles[2];
            long found = sxn_port_connect("x11d.0", handles);
            if (found == -SAVANXP_ENOENT) { clean = 1; break; }
            if (!found) { (void)sxn_close(handles[0]); (void)sxn_close(handles[1]); }
        }
        (void)sxn_wait_one(pause, 50);
    }
    const uint64_t memory_after = settled_free_memory();
    // yt-dlp's first run fills caches that have a ceiling (SxFS's metadata
    // blocks, up to 4 MiB a volume, and the VFS nodes of the directories it
    // reads), so its first cycle only reports the difference; the next two
    // start warm, and any memory they keep is a leak.
    const int memory_counts = !(ytdlp && attempt_no == 0);
    const int memory_kept = memory_after + (1u << 20) < memory;
    if (memory_kept || !memory_counts) {
        char before_text[24], after_text[24];
        say(memory_counts ? "linux-xclient: FAIL memory not returned, KiB free before/after: "
                          : "linux-xclient: first run, KiB free before/after: ",
            kib_text(memory, before_text), "");
        say("linux-xclient: ", kib_text(memory_after, after_text), "");
    }
    if (!clean || (memory_counts && memory_kept)) ++g_failures;
    say(clean ? "linux-xclient: process, port, sections and desktop handles returned" : "linux-xclient: FAIL leaked resources", "", "");
    (void)sxn_terminate(wm, 0); (void)sxn_terminate(compositor, 0);
    (void)sxn_waitpid(wm, &status); (void)sxn_waitpid(compositor, &status); (void)sxn_close(pause);
    if (dns) {
        (void)sxn_close(fixture.socket);
        if (https) say(https_label, g_failures ? " FAIL " : " CLEAN ", cycle_label);
        else say(g_failures ? "LINUX WGET DNS FAIL cycle " : "LINUX WGET DNS CLEAN ", cycle_label, "");
    } else if (wget) say(g_failures ? "LINUX WGET FAIL cycle " : "LINUX WGET CLEAN ", cycle_label, "");
    else if (term) say(g_failures ? "LINUX XTERM FAIL cycle " : "LINUX XTERM CLEAN ", cycle_label, "");
    else if (!eyes) say(g_failures ? "LINUX XCLIENT FAIL" : "LINUX XCLIENT PASS", "", "");
    else say(g_failures ? "LINUX XEYES FAIL resources or exit status" : "linux-xeyes: cycle clean", "", "");
    return g_failures != 0;
}

static int xeyes(void) {
    const char* marker = GUEST "/work/l6-restart";
    struct sxn_file_info info;
    const int restarted = sxn_query_path(marker, &info) == 0;
    if (xclient(XEYES, 0) || xclient(XEYES, 1)) return 1;
    if (!restarted) {
        if (sxn_write_file(marker, "restart", 7) != 0) { say("LINUX XEYES FAIL restart marker", "", ""); return 1; }
        say("LINUX XEYES RESTART READY", "", "");
        long pause = sxn_event_create(0);
        for (;;) (void)sxn_wait_one(pause, 1000);
    }
    say("LINUX XEYES PASS", "", ""); return 0;
}

/* Manual window gate: attach the unmodified Alpine xterm to a real PTY.
 * This demonstrates the graphical and byte-I/O paths, not fork/exec or job control. */
static int xterm_attached(void) {
    const unsigned access = SXN_DEVICE_READ | SXN_DEVICE_WRITE;
    const long master = sxn_open_device("ptmx", access);
    if (master < 0) return 1;
    long slave = -1, pause = -1, child = -1;
    int out = 1;
    uint32_t index = 0;
    int32_t unlock = 0;
    if (sxn_device_control(master, PTY_IOC_GET_NUMBER, (uint64_t)(uintptr_t)&index) ||
        sxn_device_control(master, PTY_IOC_SET_LOCK, (uint64_t)(uintptr_t)&unlock) || index > 99) goto done;
    char name[12] = "pts/";
    unsigned at = 4;
    if (index >= 10) name[at++] = '0' + index / 10;
    name[at++] = '0' + index % 10; name[at] = 0;
    char option[12] = "-S";
    join(option + 2, sizeof(option) - 2, name + 4, "0");
    slave = sxn_open_device(name, access);
    pause = sxn_event_create(0);
    if (slave < 0 || pause < 0 || sxn_set_nonblocking(slave, 1)) goto done;
    char* args[] = {LAUNCHER, "-e", "DISPLAY=:0", "-e", "TERM=xterm", "/usr/bin/xterm", option, "-ut", "-title", "xterm on SavanXP"};
    struct sxn_spawn_request req;
    sxn_spawn_request_init(&req, LAUNCHER, args, sizeof(args) / sizeof(*args));
    req.std_handles[0] = master;
    child = sxn_spawn_ex(&req);
    if (child <= 0) goto done;
    (void)sxn_close(master);
    uint64_t until = sxn_clock_ns() + 10000000000ull;
    int window = 0;
    while (sxn_clock_ns() < until && !window) {
        char ch;
        while (sxn_read(slave, &ch, 1) == 1) if (ch == '\n') { window = 1; break; }
        struct sxn_process_query info;
        if (sxn_process_query(child, &info) == 0 && info.state == SXN_PROCESS_ENDED) break;
        if (!window) (void)sxn_wait_one(pause, 20);
    }
    if (window) {
        static const char banner[] = "\r\nSavanXP / SSLX - PTY attached\r\nType to test the round trip. This is an echo fixture, not a shell.\r\n\r\n";
        if (sxn_write(slave, banner, sizeof(banner) - 1) == sizeof(banner) - 1) {
            say("LINUX XTERM ATTACHED READY", "", "");
            out = 0;
            for (;;) {
                char bytes[96];
                const long n = sxn_read(slave, bytes, sizeof(bytes));
                if (n > 0) (void)sxn_write(slave, bytes, n);
                else if (n == 0) break;
                else if (n != -SAVANXP_EAGAIN) { out = 1; break; }
                else (void)sxn_wait_one(pause, 20);
            }
        }
    }
done:
    if (slave >= 0) (void)sxn_close(slave);
    if (child <= 0) (void)sxn_close(master);
    else {
        struct sxn_process_query info;
        if (sxn_process_query(child, &info) == 0 && info.state == SXN_PROCESS_ENDED) {
            int status;
            if (sxn_waitpid(child, &status) != child || status) out = 1;
        }
    }
    if (pause >= 0) (void)sxn_close(pause);
    return out;
}

int main(int argc, char **argv) {
    if (argc > 1 && same(argv[1], "--xterm-attached")) return xterm_attached();
    if (argc > 1 && same(argv[1], "--xeyes")) return xeyes();
    if (argc > 1 && same(argv[1], "--xclient")) return xclient(XCLIENT, 0);
    if (argc > 1 && same(argv[1], "--wget-https")) {
        for (unsigned i = 0; i < 3; ++i) if (xclient(XWGET_HTTPS, i)) return 1;
        say("LINUX WGET HTTPS PASS", "", "");
        return 0;
    }
    if (argc > 1 && same(argv[1], "--python-https")) {
        for (unsigned i = 0; i < 3; ++i) if (xclient(XPYTHON_HTTPS, i)) return 1;
        say("LINUX PYTHON HTTPS PASS", "", "");
        return 0;
    }
    if (argc > 1 && same(argv[1], "--ytdlp")) {
        for (unsigned i = 0; i < 3; ++i) if (xclient(XYTDLP, i)) return 1;
        say("LINUX YTDLP PASS", "", "");
        return 0;
    }
    if (argc > 1 && same(argv[1], "--wget-dns")) {
        if (xclient(XWGET_DNS, 0)) return 1;
        say("LINUX WGET DNS PASS", "", "");
        return 0;
    }
    if (argc > 1 && same(argv[1], "--wget")) {
        if (xclient(XWGET, 0) || xclient(XWGET, 1)) return 1;
        say("LINUX WGET PASS", "", "");
        return 0;
    }
    if (argc > 1 && same(argv[1], "--xterm")) {
        if (xclient(XTERM, 0) || xclient(XTERM, 1)) {
            say("LINUX XTERM FAIL", "", "");
            return 1;
        }
        say("LINUX XTERM PASS", "", "");
        return 0;
    }
    if (argc > 1 && same(argv[1], "--dynamic")) return dynamic(argc > 2 ? argv[2] : "normal");
    if (argc > 1 && same(argv[1], "--tools")) return tools();
    if (argc > 1 && same(argv[1], "--restart")) {
        return restart();
    }

    char *hello[] = {"/fixtures/hello"};
    run("hello", hello, 1);
    char *startup[] = {"-e", "A=1", "-e", "B=two", "/fixtures/startup", "x", "y z"};
    run("startup", startup, 7);
    char *errors[] = {"/fixtures/errors"};
    run("errors", errors, 1);
    char *pty[] = {"/fixtures/pty"};
    run("pty", pty, 1);
    char *alarm[] = {"/fixtures/alarm"};
    run("alarm", alarm, 1);
    char *process[] = {"/fixtures/process"};
    run("process", process, 1);
    /* L7: IPv4 socket calls with no network, then ftruncate in /work. */
    char *inet[] = {"/fixtures/inet", "/work"};
    run("inet", inet, 2);
    /* L7: the full signal frame, siginfo, sigaltstack and SA_RESTART. */
    char *signals[] = {"/fixtures/signals"};
    run("signals", signals, 1);
    /* yt-dlp profile: vfork lends the memory until execve or exit. */
    char *vfork[] = {"/fixtures/vfork"};
    run("vfork", vfork, 1);
    /* yt-dlp profile: execve of a "#!" script runs its interpreter. */
    char *script[] = {"/fixtures/script"};
    run("script", script, 1);
    /* yt-dlp profile: the resource limits Python's subprocess reads. */
    char *limits[] = {"/fixtures/limits"};
    run("limits", limits, 1);

    /* L2: anonymous memory at its edges, libc-free, then static musl
     * programs. */
    char *regions[] = {"/fixtures/regions"};
    run("regions", regions, 1);
    if (have_fixture("args")) {
        char *args[] = {"-e", "A=1", "-e", "B=two", "/fixtures/args", "x", "y z"};
        run("args", args, 7);
    }
    if (have_fixture("tls")) {
        char *tls[] = {"/fixtures/tls"};
        run("tls", tls, 1);
    }
    if (have_fixture("clock")) {
        char *clock[] = {"/fixtures/clock"};
        run("clock", clock, 1);
    }
    if (have_fixture("files")) {
        char *write[] = {"/fixtures/files", "write", "/work"};
        run("files-write", write, 3);
        char *check[] = {"/fixtures/files", "check", "/work"};
        run("files-check", check, 3);
        char *remove[] = {"/fixtures/files", "remove", "/work"};
        run("files-remove", remove, 3);
        /* Symbolic links, an absolute one under the guest root too. */
        char *links[] = {"/fixtures/files", "links", "/work"};
        run("files-links", links, 3);
        /* O_CREAT | O_EXCL (VFS-D exclusive creation). */
        char *exclusive[] = {"/fixtures/files", "exclusive", "/work"};
        run("files-exclusive", exclusive, 3);
        /* O_APPEND: every write at the end (VFS-D append per write). */
        char *append[] = {"/fixtures/files", "append", "/work"};
        run("files-append", append, 3);
        /* pread and pwrite (VFS-D positioned I/O). */
        char *positioned[] = {"/fixtures/files", "positioned", "/work"};
        run("files-positioned", positioned, 3);
    }
    if (have_fixture("heap")) {
        /* heap maps and unmaps some 25 MiB of blocks. Each unmapped page
         * must go back: one lost in munmap or mremap would not come back
         * even when the program exits. */
        const uint64_t before = settled_free_memory();
        char *heap[] = {"/fixtures/heap"};
        run("heap", heap, 1);
        const uint64_t after = settled_free_memory();
        const int returned = before != 0 && after + (1u << 20) >= before;
        say(returned ? "linuxtest: ok   " : "linuxtest: FAIL ", "heap gave its memory back", "");
        if (!returned) {
            g_failures++;
        }
    }
    test_refusals();

    if (g_skipped != 0) {
        say("linuxtest: some fixtures were skipped", "", "");
    }
    say(g_failures == 0 ? "LINUX TEST PASS" : "LINUX TEST FAIL", "", "");
    return g_failures == 0 ? 0 : 1;
}
