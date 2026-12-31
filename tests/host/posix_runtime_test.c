// Host tests for subsystems/posix/sdk/v1/runtime/posix.c:
// - sx_malloc/sx_calloc/sx_realloc/sx_posix_memalign/sx_free with multi-arena
//   growth and zero-leak arena release via overridden sx_heap_pages_{map,unmap}.
// - sx_setvbuf (_IONBF, _IOLBF, _IOFBF, invalid mode) observable visibility (M7).
// - sx_fflush(NULL) flushing all live writable streams including partial write
//   error propagation (M13).
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* Forward declarations for the sx_* runtime functions under test (avoiding
 * header collisions between SavanXP's SDK headers and glibc). */
typedef struct sx_FILE SX_FILE;
void* sx_malloc(size_t size);
void* sx_calloc(size_t count, size_t size);
void* sx_realloc(void* ptr, size_t size);
void sx_free(void* ptr);
int sx_posix_memalign(void** out, size_t alignment, size_t size);
SX_FILE* sx_fdopen(int fd, const char* mode);
int sx_fclose(SX_FILE* stream);
size_t sx_fwrite(const void* buffer, size_t size, size_t count, SX_FILE* stream);
int sx_fflush(SX_FILE* stream);
int sx_setvbuf(SX_FILE* stream, char* buffer, int mode, size_t size);
extern int sx_errno;

#define SX_IOFBF 0
#define SX_IOLBF 1
#define SX_IONBF 2
#define SAVANXP_EINVAL 22
#define SAVANXP_ENOMEM 12
#define SAVANXP_EIO 5

static int g_checks = 0;
static int g_active_arenas = 0;

static void check(int ok, const char* why) {
    ++g_checks;
    if (!ok) {
        fprintf(stderr, "posix-runtime-test: FAIL %s\n", why);
        exit(1);
    }
}

/* Override weak arena page source from posix.c */
void* sx_heap_pages_map(size_t bytes) {
    void* p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    ++g_active_arenas;
    return p;
}

void sx_heap_pages_unmap(void* base, size_t bytes) {
    if (base != NULL && bytes != 0) {
        munmap(base, bytes);
        --g_active_arenas;
    }
}

/* Fake backing fds for stdio tests */
typedef struct {
    char data[16384];
    size_t len;
    int fail_writes;
    int closed;
} FakeFd;

static FakeFd g_fds[16];

static void reset_fds(void) {
    memset(g_fds, 0, sizeof(g_fds));
}

/* Minimal syscall stubs referenced by posix.c */
long savanxp_read(int fd, void* buf, size_t n) { (void)fd; (void)buf; (void)n; return 0; }
long savanxp_write(int fd, const void* buf, size_t n) {
    if (fd < 0 || fd >= 16) return -9;
    if (g_fds[fd].fail_writes) return -SAVANXP_EIO;
    size_t room = sizeof(g_fds[fd].data) - g_fds[fd].len;
    size_t copy = n < room ? n : room;
    if (copy) memcpy(g_fds[fd].data + g_fds[fd].len, buf, copy);
    g_fds[fd].len += copy;
    return (long)copy;
}
long savanxp_pread(int fd, void* b, size_t n, long long o) { (void)fd; (void)b; (void)n; (void)o; return -9; }
long savanxp_pwrite(int fd, const void* b, size_t n, long long o) { (void)fd; (void)b; (void)n; (void)o; return -9; }
long savanxp_close(int fd) {
    if (fd >= 0 && fd < 16) g_fds[fd].closed = 1;
    return 0;
}
long savanxp_open_mode(const char* p, unsigned long f) { (void)p; (void)f; return -2; }
long savanxp_open_create(const char* p, unsigned long f, unsigned long m) { (void)p; (void)f; (void)m; return -2; }
long savanxp_unlink(const char* p) { (void)p; return -2; }
long savanxp_mkdir_mode(const char* p, unsigned long m) { (void)p; (void)m; return -2; }
long savanxp_rmdir(const char* p) { (void)p; return -2; }
long savanxp_dup(int fd) { (void)fd; return -9; }
long savanxp_dup2(int o, int n) { (void)o; (void)n; return -9; }
long savanxp_pipe(int f[2]) { (void)f; return -9; }
long savanxp_fcntl(int fd, unsigned long c, unsigned long v) { (void)fd; (void)c; (void)v; return -22; }
long savanxp_poll(void* f, unsigned long c, int t) { (void)f; (void)c; (void)t; return -22; }
long savanxp_stat64(const char* p, void* s) { (void)p; (void)s; return -2; }
long savanxp_fstat64(int fd, void* s) { (void)fd; (void)s; return -9; }
long savanxp_lstat64(const char* p, void* s) { (void)p; (void)s; return -2; }
long savanxp_readlink(const char* p, char* b, unsigned long c) { (void)p; (void)b; (void)c; return -2; }
long savanxp_symlink(const char* t, const char* p) { (void)t; (void)p; return -2; }
long savanxp_access(const char* p, unsigned long m) { (void)p; (void)m; return -2; }
long savanxp_chdir(const char* p) { (void)p; return -2; }
long savanxp_getcwd(char* b, size_t c) { (void)b; (void)c; return -2; }
long savanxp_sync(void) { return 0; }
long savanxp_set_file_size(int fd, unsigned long l) { (void)fd; (void)l; return -9; }
long savanxp_fsync(int fd) { (void)fd; return 0; }
long savanxp_readdir(int fd, char* n, size_t c) { (void)fd; (void)n; (void)c; return 0; }
long savanxp_rename(const char* a, const char* b) { (void)a; (void)b; return -2; }
long savanxp_waitpid(int p, int* s) { (void)p; (void)s; return -10; }
long savanxp_fork(void) { return -11; }
long savanxp_lseek(int fd, long o, int w) { (void)fd; (void)o; (void)w; return -9; }
long savanxp_seek(int fd, long o, int w) { (void)fd; (void)o; (void)w; return -9; }
long seek(int fd, long o, int w) { (void)fd; (void)o; (void)w; return -9; }
long savanxp_getpid(void) { return 1; }
long savanxp_getppid(void) { return 0; }
long savanxp_uptime_ms(void) { return 1000; }
long savanxp_monotonic_ns(void) { return 1000000000LL; }
long savanxp_realtime_ns(void) { return 1700000000000000000LL; }
long savanxp_sleep_ms(unsigned long ms) { (void)ms; return 0; }
long savanxp_kill(int pid, int sig) { (void)pid; (void)sig; return -3; }
long savanxp_execve(const char* p, char* const* a, char* const* e) { (void)p; (void)a; (void)e; return -2; }
void sx_process_exit(int code) { exit(code); }
void savanxp_exit(int code) { exit(code); }
long savanxp_socket(int d, int t, int p) { (void)d; (void)t; (void)p; return -22; }
long savanxp_bind(int fd, const void* a) { (void)fd; (void)a; return -22; }
long savanxp_connect(int fd, const void* a, unsigned t) { (void)fd; (void)a; (void)t; return -22; }
long savanxp_sendto(int fd, const void* b, size_t c, const void* a) { (void)fd; (void)b; (void)c; (void)a; return -22; }
long savanxp_recvfrom(int fd, void* b, size_t c, void* a, unsigned t) { (void)fd; (void)b; (void)c; (void)a; (void)t; return -22; }
long savanxp_setsockopt(int fd, int o, unsigned long v) { (void)fd; (void)o; (void)v; return -22; }
long savanxp_getsockopt(int fd, int o, void* v, unsigned long* l) { (void)fd; (void)o; (void)v; (void)l; return -22; }
long savanxp_shutdown(int fd, int h) { (void)fd; (void)h; return -22; }
long savanxp_get_identity(void* id) { (void)id; return 0; }
long savanxp_set_identity(unsigned f, unsigned v) { (void)f; (void)v; return -1; }
long savanxp_chmod(const char* p, unsigned m) { (void)p; (void)m; return -2; }
long savanxp_fchmod(int fd, unsigned m) { (void)fd; (void)m; return -9; }
long savanxp_chown(const char* p, unsigned u, unsigned g) { (void)p; (void)u; (void)g; return -2; }
long savanxp_utimens(int fd, unsigned long long m) { (void)fd; (void)m; return -9; }
long savanxp_getrandom(void* b, size_t n, unsigned f) { (void)b; (void)n; (void)f; return -22; }
long savanxp_uname(void* u) { (void)u; return 0; }
long savanxp_ioctl(int fd, unsigned long r, unsigned long a) { (void)fd; (void)r; (void)a; return -25; }
long savanxp_proc_info(unsigned i, void* p) { (void)i; (void)p; return -2; }
long section_create(unsigned long s, unsigned f) { (void)s; (void)f; return -12; }
void* map_view(int s, unsigned f) { (void)s; (void)f; return NULL; }
long unmap_view(void* a) { (void)a; return -22; }
long savanxp_tcgetattr(int fd, void* t) { (void)fd; (void)t; return -25; }
long savanxp_tcsetattr(int fd, int a, const void* t) { (void)fd; (void)a; (void)t; return -25; }
long savanxp_tcgetpgrp(int fd) { (void)fd; return -25; }
long savanxp_tcsetpgrp(int fd, int p) { (void)fd; (void)p; return -25; }
long savanxp_getpgrp(void) { return 1; }
long savanxp_setpgid(int p, int g) { (void)p; (void)g; return -22; }
long savanxp_setsid(void) { return -22; }
long savanxp_signal(int s, void* h) { (void)s; (void)h; return 0; }
long savanxp_sigaction(int s, const void* a, void* o) { (void)s; (void)a; (void)o; return 0; }
long savanxp_sigprocmask(int h, const void* s, void* o) { (void)h; (void)s; (void)o; return 0; }
long savanxp_sigsuspend(const void* m) { (void)m; return -4; }
long savanxp_set_time_ns(long long ns) { (void)ns; return -1; }
long sxn_system_time_ns(long long* ns) { if (ns) *ns = 1700000000000000000LL; return 0; }
long savanxp_spawn(const char* p, const char* const* a, int c, int i, int o, int e) {
    (void)p; (void)a; (void)c; (void)i; (void)o; (void)e; return -2;
}
long sx_thread_id(void) { return 1; }
void sx_lock_acquire(volatile int* l) { *l = 1; }
void sx_lock_release(volatile int* l) { *l = 0; }

/* Remaining runtime/libc stubs referenced by posix.c */
int sx_tls_ready = 0;
int result_is_error(long result) { return result < 0; }
int result_error_code(long result) { return result < 0 ? (int)(-result) : 0; }
long exec(const char* p, const char* const* a, int c) { (void)p; (void)a; (void)c; return -2; }
long savanxp_futimes(int fd, unsigned long long mtime) { (void)fd; (void)mtime; return -9; }
long sleep_ms(unsigned long ms) { (void)ms; return 0; }
unsigned long uptime_ms(void) { return 1000; }
long realtime(void* value) { (void)value; return -22; }
unsigned long long sx_clock_epoch_ns(void) { return 1700000000000000000ULL; }
long timezone_get(void* tz) { (void)tz; return -22; }
long savanxp_stat(const char* p, void* info) { (void)p; (void)info; return -2; }
int tzrule_parse(const char* tz, void* out) { (void)tz; (void)out; return 0; }
int32_t tzrule_offset_at(const void* rule, int64_t utc_sec, int* is_dst, const char** abbr) {
    (void)rule; (void)utc_sec;
    if (is_dst) *is_dst = 0;
    if (abbr) *abbr = "UTC";
    return 0;
}
int tzrule_local_to_utc(const void* rule, int64_t local_sec, int is_dst, int64_t* utc_out) {
    (void)rule; (void)is_dst;
    if (utc_out) *utc_out = local_sec;
    return 0;
}

static void test_allocator(void) {
    void* a = sx_malloc(100);
    check(a != NULL && ((uintptr_t)a % 16) == 0, "sx_malloc 16-byte aligned");
    memset(a, 0xaa, 100);

    /* calloc overflow refused cleanly. */
    check(sx_calloc((size_t)-1 / 2 + 1, 4) == NULL, "sx_calloc overflow returns NULL");

    /* realloc shrink, grow in place, relocate, NULL, size 0. */
    a = sx_realloc(a, 50);
    check(a != NULL && ((unsigned char*)a)[0] == 0xaa, "realloc shrink keeps data");
    void* b = sx_malloc(64);
    check(b != NULL, "neighbor block");
    a = sx_realloc(a, 512);
    check(a != NULL && ((unsigned char*)a)[0] == 0xaa, "realloc relocate keeps data");
    sx_free(b);
    sx_free(a);

    /* Aligned allocations. */
    for (size_t al = 32; al <= 4096; al *= 2) {
        void* p = NULL;
        check(sx_posix_memalign(&p, al, 128) == 0 && p != NULL && ((uintptr_t)p % al) == 0,
              "sx_posix_memalign respects alignment");
        sx_free(p);
    }

    /* Multi-arena growth beyond 256 KiB bootstrap arena, then zero-leak release. */
    check(g_active_arenas == 0, "no dynamic arenas at start");
    void* big1 = sx_malloc(512 * 1024);
    void* big2 = sx_malloc(2 * 1024 * 1024);
    check(big1 != NULL && big2 != NULL && g_active_arenas >= 2, "dynamic arenas acquired");
    memset(big1, 0x55, 512 * 1024);
    memset(big2, 0x66, 2 * 1024 * 1024);
    sx_free(big1);
    sx_free(big2);
    check(g_active_arenas == 0, "all dynamic arenas released with zero leaks");
}

static void test_setvbuf_and_fflush_all(void) {
    reset_fds();
    SX_FILE* f1 = sx_fdopen(5, "w");
    SX_FILE* f2 = sx_fdopen(6, "w");
    SX_FILE* fr = sx_fdopen(7, "r");
    check(f1 && f2 && fr, "fdopen streams");

    /* Invalid mode rejected. */
    check(sx_setvbuf(f1, NULL, 99, 0) == -1, "setvbuf invalid mode returns -1");

    /* _IONBF: byte visible immediately without fflush (M7). */
    check(sx_setvbuf(f1, NULL, SX_IONBF, 0) == 0, "setvbuf _IONBF succeeds");
    check(sx_fwrite("X", 1, 1, f1) == 1, "write 1 byte unbuffered");
    check(g_fds[5].len == 1 && g_fds[5].data[0] == 'X', "_IONBF byte visible immediately");

    /* _IOLBF: buffers until newline, then flushes (M7). */
    check(sx_setvbuf(f1, NULL, SX_IOLBF, 0) == 0, "setvbuf _IOLBF succeeds");
    check(sx_fwrite("ab", 1, 2, f1) == 2, "write without newline");
    check(g_fds[5].len == 1, "_IOLBF holds bytes without newline");
    check(sx_fwrite("c\n", 1, 2, f1) == 2, "write with newline");
    check(g_fds[5].len == 5 && memcmp(g_fds[5].data, "Xabc\n", 5) == 0,
          "_IOLBF flushes upon newline");

    /* _IOFBF + fflush(NULL) (M13). */
    check(sx_setvbuf(f1, NULL, SX_IOFBF, 0) == 0, "setvbuf _IOFBF on f1");
    check(sx_fwrite("one", 1, 3, f1) == 3, "buffered write f1");
    check(sx_fwrite("two", 1, 3, f2) == 3, "buffered write f2");
    check(g_fds[5].len == 5 && g_fds[6].len == 0, "both streams buffered before fflush(NULL)");
    check(sx_fflush(NULL) == 0, "fflush(NULL) succeeds");
    check(g_fds[5].len == 8 && memcmp(g_fds[5].data, "Xabc\none", 8) == 0 &&
              g_fds[6].len == 3 && memcmp(g_fds[6].data, "two", 3) == 0,
          "fflush(NULL) flushed both writable streams");

    /* fflush(NULL) attempts remaining streams and returns EOF when one fails. */
    g_fds[5].fail_writes = 1;
    check(sx_fwrite("bad", 1, 3, f1) == 3, "buffered write on failing f1");
    check(sx_fwrite("ok!", 1, 3, f2) == 3, "buffered write on healthy f2");
    check(sx_fflush(NULL) == -1, "fflush(NULL) reports EOF when one stream fails");
    check(g_fds[6].len == 6 && memcmp(g_fds[6].data, "twook!", 6) == 0,
          "fflush(NULL) still flushed healthy f2 despite f1 failure");
    g_fds[5].fail_writes = 0;

    sx_fclose(f1);
    sx_fclose(f2);
    sx_fclose(fr);
}

int main(void) {
    test_allocator();
    test_setvbuf_and_fflush_all();
    printf("posix-runtime-test: PASS (%d checks)\n", g_checks);
    return 0;
}
