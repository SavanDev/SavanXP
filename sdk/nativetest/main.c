/* Standalone native ABI validation (no POSIX).
 *
 * Built as an external app and stamped EI_OSABI=0x53:
 *
 *     ./tools/build-user.sh --source sdk/nativetest --name nativetest --native
 *
 * Runs headless from init:
 *
 *     ./build.sh smoke native-test
 *
 * Speaks through include/sxn/sxn.h, the header-only native userland
 * surface, with one raw trap kept as a wire-format cross-check. Linking
 * the POSIX runtime objects is fine (dead code never runs), but calling
 * into them would prove nothing about the native dispatcher. Reporting
 * goes through sxn_log (kernel log) and the verdict through sxn_exit
 * (waitpid status). The runtime's own ways out are checked as well:
 * returning from main, exit() and __stack_chk_fail end a native process
 * with their status, through the native runtime's sx_process_exit.
 *
 * Covers: INFO handshake, LOG, ENOSYS for POSIX numbers and for unknown
 * native numbers, self-spawn plus WAITPID, cross-process event plus
 * shared section (parent writes a marker, child answers, parent waits on
 * the event, then reset plus a zero-timeout poll), and EXIT with the
 * failure count as status. Then the phase 3 calls: CLOCK, DUPLICATE and
 * CLOSE on an event, READ refusing a non-stream handle, OPEN_DEVICE refusing
 * paths and unknown names, DEVICE_CONTROL on gpu0 and WRITE to serial; and a
 * port: a second child ("portchild") connects by name, exchanges a message
 * each way and signals an event handed over its reply pipe; WAIT_MANY on
 * events and streams; and TERMINATE:
 * a third child ("sleeper") waits forever until the parent ends it, and
 * waitpid reports the status the parent chose; PROCESS_QUERY sees it running,
 * then ended with that status, then gone. MAP_VIEW_AT at a chosen low
 * address, with its refusals. 32-bit code: entered from 64-bit threads,
 * FS-relative reads, preempted beside 64-bit threads, int 0x80 refused, and a
 * fault in it ending only its process. And the heap
 * (docs/userland/NATIVE_HEAP.md): several MiB across arenas from the native
 * page source. And threads (docs/roadmaps/done/THREADS_ROADMAP.md): workers that
 * share memory and end with their own codes, joined through their handles; a
 * process killed with threads blocked and running; the last thread ending the
 * process; SXN_SYS_EXIT from a second thread ending them all. The first
 * child runs this same binary with
 * argv = ["nativetest", "child", ev, sec] and exits 42.
 *
 * And SUN sound (sxn/sxnaudio.h): with no daemon a stream writes to
 * /dev/audio0 directly; then the real audiod is started and a stream reaches
 * it through its native port, names itself, and finds that name in the
 * daemon's census.
 */

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "abi/savanxp_native_abi.h"
#include "savanxp/syscall.h"
#include "sxn/sxn.h"
#include "sxn/sxnclip.h"
#include "sxn/sxndns.h"
#include "sxn/sxnhttp.h"
#include "sxn/sxnwm.h"
#include "sxn/sxnaudio.h"
#include "sxn/sxncapture.h"
#include "sxn/sxnpointer.h"
#include "sxn/sxnprofile.h"
#include "savanxp/sxe.h"
#include "sxgfx/virgl_protocol.h"

#define SXN_CHILD_STATUS 42
#define SXN_PARENT_MARKER 0x5EED1u
#define SXN_CHILD_MARKER 0x5EED2u
#define SXN_RING_ROUNDS 50
#define SXN_RING_WAIT_MS 5000

static long raw_info(struct sxn_native_info* out) {
    long result;

    __asm__ volatile("int $0x80"
                     : "=a"(result)
                     : "a"((unsigned long)SXN_SYS_INFO), "D"((unsigned long)out), "S"(0ul), "d"(0ul)
                     : "rcx", "r11", "cc", "memory");
    return result;
}

static int g_failures = 0;

/* A failed check logs its line, so a FAIL says where. */
static void check_at(int ok, int line) {
    char text[40] = "nativetest: check failed at line ";
    char digits[12];
    int count = 0;
    int length = 33;

    if (ok) {
        return;
    }
    g_failures += 1;
    do {
        digits[count++] = (char)('0' + line % 10);
        line /= 10;
    } while (line > 0 && count < 11);
    while (count > 0 && length < (int)sizeof(text) - 1) {
        text[length++] = digits[--count];
    }
    text[length] = '\0';
    (void)sxn_log(text);
}

#define check(ok) check_at((ok), __LINE__)

/* 3D through virgl (docs/roadmaps/open/VIRGL_ROADMAP.md): on a device with
 * virgl, clear a render target on the host and read it back; without it, the
 * 3D ioctls must say there is no 3D instead of pretending. */
static void check_gpu_3d(long gpu, const struct savanxp_gpu_info* info)
{
    enum { size = 64, bytes = size * size * 4 };
    struct savanxp_gpu_3d_capset capset = {0};
    struct savanxp_gpu_3d_context context = {0};
    struct savanxp_gpu_3d_resource target = {0};
    struct savanxp_gpu_3d_resource_ref ref = {0};
    struct savanxp_gpu_3d_submit submit = {0};
    struct savanxp_gpu_3d_transfer transfer = {0};
    uint32_t caps[16];
    uint32_t commands[32];
    unsigned count = 0;
    union { float f; uint32_t u; } red = {1.0f}, green = {0.5f}, blue = {0.0f}, alpha = {1.0f};
    const uint32_t* pixels;
    long section;
    long view;
    int matches = 1;

    capset.data = (uint64_t)(uintptr_t)caps;
    capset.size = sizeof(caps);
    if ((info->flags & SAVANXP_GPU_INFO_FLAG_3D) == 0) {
        check(sxn_device_control(gpu, GPU_IOC_3D_GET_CAPSET, (unsigned long)&capset) == -SAVANXP_ENODEV);
        check(sxn_device_control(gpu, GPU_IOC_3D_CREATE_CONTEXT, (unsigned long)&context) == -SAVANXP_ENODEV);
        (void)sxn_log("nativetest: gpu 3d absent");
        return;
    }

    check(sxn_device_control(gpu, GPU_IOC_3D_GET_CAPSET, (unsigned long)&capset) == 0);
    check(capset.capset_id == 1u || capset.capset_id == 2u);
    check(capset.size > sizeof(caps));
    /* Another process's context id is not ours to use. */
    check(sxn_device_control(gpu, GPU_IOC_3D_DESTROY_CONTEXT, 16) == -SAVANXP_EINVAL);

    context.debug_name[0] = 'n';
    context.debug_name[1] = 't';
    check(sxn_device_control(gpu, GPU_IOC_3D_CREATE_CONTEXT, (unsigned long)&context) == 0);
    section = sxn_section_create(bytes, SXN_SECTION_READ | SXN_SECTION_WRITE);
    view = section >= 0 ? sxn_map_view(section, SXN_SECTION_READ | SXN_SECTION_WRITE) : -1;
    check(context.context_id != 0u && section >= 0 && view > 0);
    if (context.context_id == 0u || view <= 0) {
        return;
    }

    target.context_id = context.context_id;
    target.target = PIPE_TEXTURE_2D;
    target.format = VIRGL_FORMAT_B8G8R8A8_UNORM;
    target.bind = VIRGL_BIND_RENDER_TARGET;
    target.width = size;
    target.height = size;
    target.depth = 1u;
    target.array_size = 1u;
    target.section_handle = (int32_t)section;
    target.backing_size = bytes;
    check(sxn_device_control(gpu, GPU_IOC_3D_CREATE_RESOURCE, (unsigned long)&target) == 0);

    /* A surface on the resource, bound as colour buffer 0, cleared to orange. */
    commands[count++] = VIRGL_CMD_HEADER(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, VIRGL_OBJ_SURFACE_SIZE);
    commands[count++] = 1u;
    commands[count++] = target.resource_id;
    commands[count++] = VIRGL_FORMAT_B8G8R8A8_UNORM;
    commands[count++] = 0u;
    commands[count++] = 0u;
    commands[count++] = VIRGL_CMD_HEADER(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, VIRGL_SET_FRAMEBUFFER_STATE_SIZE(1u));
    commands[count++] = 1u;
    commands[count++] = 0u;
    commands[count++] = 1u;
    commands[count++] = VIRGL_CMD_HEADER(VIRGL_CCMD_CLEAR, 0, VIRGL_OBJ_CLEAR_SIZE);
    commands[count++] = PIPE_CLEAR_COLOR0;
    commands[count++] = red.u;
    commands[count++] = green.u;
    commands[count++] = blue.u;
    commands[count++] = alpha.u;
    commands[count++] = 0u;
    commands[count++] = 0u;
    commands[count++] = 0u;
    submit.context_id = context.context_id;
    submit.size = count * 4u;
    submit.commands = (uint64_t)(uintptr_t)commands;
    check(sxn_device_control(gpu, GPU_IOC_3D_SUBMIT, (unsigned long)&submit) == 0);

    transfer.context_id = context.context_id;
    transfer.resource_id = target.resource_id;
    transfer.direction = SAVANXP_GPU_3D_TRANSFER_FROM_HOST;
    transfer.width = size;
    transfer.height = size;
    transfer.depth = 1u;
    transfer.stride = size * 4u;
    check(sxn_device_control(gpu, GPU_IOC_3D_TRANSFER, (unsigned long)&transfer) == 0);

    /* B8G8R8A8 in memory is 0xAARRGGBB as a little-endian word; 0.5 rounds to
     * 0x80 or 0x7f depending on the host's GL. */
    pixels = (const uint32_t*)(uintptr_t)view;
    for (unsigned index = 0; index < size * size; ++index) {
        const uint32_t pixel = pixels[index];
        if ((pixel & 0xffff00ffu) != 0xffff0000u || ((pixel >> 8) & 0xffu) < 0x7fu ||
            ((pixel >> 8) & 0xffu) > 0x80u) {
            matches = 0;
            break;
        }
    }
    check(matches);

    ref.context_id = context.context_id;
    ref.resource_id = target.resource_id;
    check(sxn_device_control(gpu, GPU_IOC_3D_DESTROY_RESOURCE, (unsigned long)&ref) == 0);
    check(sxn_device_control(gpu, GPU_IOC_3D_DESTROY_RESOURCE, (unsigned long)&ref) == -SAVANXP_EINVAL);
    check(sxn_device_control(gpu, GPU_IOC_3D_DESTROY_CONTEXT, context.context_id) == 0);
    check(sxn_unmap_view((uint64_t)view) == 0);
    check(sxn_close(section) == 0);
    (void)sxn_log(matches ? "nativetest: gpu 3d clear read back" : "nativetest: gpu 3d clear mismatch");
}

/* SXN_SYS_MAP_VIEW_AT (docs/kernel/SECTIONS.md): a view at a chosen low
 * address, where the Win32 loader puts PE images; refused misaligned, outside
 * the user half and over an occupied range; and the same section mapped again
 * at the same base with a different access after unmapping it. Views the
 * kernel chooses land above 4 GiB, so they never collide with a 32-bit
 * guest's range. */
/* SXN_SYS_SYSTEM_TIME: the date, from the RTC QEMU sets to the host's.
 * Plausible (after 2024-01-01, before 2100) and never going backwards. */
static void test_system_time(void) {
    const uint64_t first = sxn_system_time();
    const uint64_t second = sxn_system_time();

    check(first > 1704067200ull && first < 4102444800ull);
    check(second >= first && second - first < 5u);
    check(sxn_log("nativetest: system time done") == 0);
}

/* SXN_SYS_CLOCK_STATUS: QEMU's RTC holds the host's date, which is after
 * this system's release, so the date can be believed and came from the
 * chip -- nothing in nativetest sets it. The status's date is the system
 * time's. A bad pointer is refused. */
static void test_clock_status(void) {
    struct sxn_clock_status status;
    const uint64_t now = sxn_system_time();

    memset(&status, 0xA5, sizeof(status));
    check(sxn_clock_status(&status) == 0);
    check(status.valid == 1 && status.reason == SXN_CLOCK_OK);
    check(status.source == SXN_CLOCK_SOURCE_RTC);
    check(status.floor == 1793491200ull);
    check(status.now >= status.floor && status.now >= now && status.now - now < 5u);
    check(sxn_clock_status((struct sxn_clock_status*)1) == -SAVANXP_EINVAL);
    check(sxn_log("nativetest: the date can be believed") == 0);
}

static void test_timezone(void) {
    struct sxn_timezone saved;
    struct sxn_timezone next;
    struct sxn_timezone current;
    uint64_t utc_before = 0;
    uint64_t utc_after = 0;
    long rc = 0;

    memset(&saved, 0xA5, sizeof(saved));
    check(sxn_timezone_get(&saved) == 0);
    check(saved.tz[0] != '\0');
    check(saved.rtc_mode == SXN_RTC_MODE_UTC || saved.rtc_mode == SXN_RTC_MODE_LOCAL);
    check(sxn_timezone_get((struct sxn_timezone*)1) == -SAVANXP_EINVAL);
    check(sxn_timezone_set((const struct sxn_timezone*)1) == -SAVANXP_EINVAL);

    /* A rule the parser refuses (month 13) changes nothing. */
    memset(&next, 0, sizeof(next));
    strcpy(next.tz, "EST5EDT,M13.2.0,M11.1.0");
    next.rtc_mode = SXN_RTC_MODE_UTC;
    check(sxn_timezone_set(&next) == -SAVANXP_EINVAL);
    memset(&current, 0, sizeof(current));
    check(sxn_timezone_get(&current) == 0);
    check(strcmp(current.tz, saved.tz) == 0);

    strcpy(next.tz, "UTC0");
    next.rtc_mode = 99u;
    check(sxn_timezone_set(&next) == -SAVANXP_EINVAL);

    /* Switch zone and mode if /system is writable, verifying UTC continuity,
     * then restore the original configuration. */
    strcpy(next.tz, "<-03>3");
    next.rtc_mode = SXN_RTC_MODE_UTC;
    rc = sxn_timezone_set(&next);
    if (rc == 0) {
        memset(&current, 0, sizeof(current));
        check(sxn_timezone_get(&current) == 0);
        check(strcmp(current.tz, "<-03>3") == 0);
        check(current.rtc_mode == SXN_RTC_MODE_UTC);
        check(current.offset_sec == -10800);

        /* A zone with DST rules is accepted; its offset is one of its two. */
        strcpy(next.tz, "EST5EDT,M3.2.0,M11.1.0");
        next.rtc_mode = SXN_RTC_MODE_UTC;
        check(sxn_timezone_set(&next) == 0);
        memset(&current, 0, sizeof(current));
        check(sxn_timezone_get(&current) == 0);
        check(strcmp(current.tz, "EST5EDT,M3.2.0,M11.1.0") == 0);
        check(current.offset_sec == -18000 || current.offset_sec == -14400);

        utc_before = sxn_system_time();
        strcpy(next.tz, "CET-1");
        next.rtc_mode = SXN_RTC_MODE_LOCAL;
        check(sxn_timezone_set(&next) == 0);
        utc_after = sxn_system_time();
        check(utc_after >= utc_before && utc_after - utc_before < 5u);

        memset(&current, 0, sizeof(current));
        check(sxn_timezone_get(&current) == 0);
        check(strcmp(current.tz, "CET-1") == 0);
        check(current.rtc_mode == SXN_RTC_MODE_LOCAL);
        check(current.offset_sec == 3600);

        check(sxn_timezone_set(&saved) == 0);
        memset(&current, 0, sizeof(current));
        check(sxn_timezone_get(&current) == 0);
        check(strcmp(current.tz, saved.tz) == 0);
        check(current.rtc_mode == saved.rtc_mode);
    } else {
        check(rc == -SAVANXP_EROFS || rc == -SAVANXP_EACCES);
    }

    check(sxn_log("nativetest: timezone get and set") == 0);
}

/* SXN_SYS_SET_SYSTEM_TIME: the date as a UTC instant. Runs after
 * test_clock_status, which expects a date nobody has set yet. */
static void test_set_system_time(void) {
    struct sxn_clock_status status;
    uint64_t now = 0;
    uint64_t after = 0;

    check(sxn_set_system_time(0) == -SAVANXP_EINVAL);           /* 1970 */
    check(sxn_set_system_time(4102444800ull) == -SAVANXP_EINVAL); /* 2100 */
    check(sxn_set_system_time(~0ull) == -SAVANXP_EINVAL);
    now = sxn_system_time();
    check(now != 0);
    check(sxn_set_system_time(now) == 0);
    after = sxn_system_time();
    check(after >= now && after - now < 3u);
    memset(&status, 0, sizeof(status));
    check(sxn_clock_status(&status) == 0 && status.source == SXN_CLOCK_SOURCE_SET);
    check(sxn_log("nativetest: set system time") == 0);
}

/* The C library's clocks, sleep, randomness and identity in a native
 * program: the runtime's hooks (system/runtime/sxn_runtime.c) put them on
 * the native calls, where POSIX's calls would be ENOSYS. */
static void test_libc_platform(void) {
    struct timeval tv;
    struct timespec ts;
    struct timespec nap = {0, 50 * 1000000L};
    struct sxn_native_info info;
    struct sxn_identity identity;
    unsigned char bytes[32];
    uint64_t before, after, date = sxn_system_time();
    unsigned i, nonzero = 0;

    check(date != 0);
    check((uint64_t)time(0) >= date && (uint64_t)time(0) - date < 3u);
    check(gettimeofday(&tv, 0) == 0 && (uint64_t)tv.tv_sec >= date && (uint64_t)tv.tv_sec - date < 3u);
    check(tv.tv_usec >= 0 && tv.tv_usec < 1000000L);
    check(clock_gettime(CLOCK_REALTIME, &ts) == 0 && (uint64_t)ts.tv_sec - date < 3u);
    before = sxn_clock_ns();
    check(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    after = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    check(after >= before && after - before < 1000000000ull);

    before = sxn_clock_ns();
    check(nanosleep(&nap, 0) == 0);
    after = sxn_clock_ns();
    check(after - before >= 45ull * 1000000ull && after - before < 2000ull * 1000000ull);

    memset(bytes, 0, sizeof(bytes));
    check(getentropy(bytes, sizeof(bytes)) == 0);
    for (i = 0; i < sizeof(bytes); ++i) nonzero += bytes[i] != 0;
    check(nonzero > 16u);
    check(getentropy(bytes, 257) == -1);

    check(sxn_info(&info) == 0 && getpid() == (pid_t)info.pid);
    check(sxn_query_identity(&identity) == 0 && getuid() == (uid_t)identity.uid &&
          geteuid() == (uid_t)identity.euid && getgid() == (gid_t)identity.gid);
    check(sxn_log("nativetest: libc clocks, sleep, entropy and identity") == 0);
}

/* SXN_SYS_SYSTEM_TIME_NS (slice 39): the date in nanoseconds, the same clock
 * as SXN_SYS_SYSTEM_TIME, and what the C library's date stands on. For a
 * little over a second, so the loop crosses a second's edge: the seconds
 * call is the nanoseconds divided by 10^9, and no reading of the kernel's
 * date, time(), gettimeofday() or CLOCK_REALTIME comes before an earlier
 * reading of another. */
static void test_system_time_ns(void) {
    const uint64_t begin = sxn_clock_ns();
    unsigned rounds = 0;
    int ordered = 1;

    do {
        struct timeval tv;
        struct timespec ts;
        const uint64_t seconds = sxn_system_time();
        const uint64_t nanoseconds = sxn_system_time_ns();
        const uint64_t c_time = (uint64_t)time(0);
        uint64_t last;

        gettimeofday(&tv, 0);
        clock_gettime(CLOCK_REALTIME, &ts);
        last = sxn_system_time();
        if (nanoseconds / 1000000000ull < seconds || c_time < nanoseconds / 1000000000ull ||
            (uint64_t)tv.tv_sec < c_time || (uint64_t)ts.tv_sec < (uint64_t)tv.tv_sec ||
            last < (uint64_t)ts.tv_sec || last - seconds > 1u) {
            ordered = 0;
        }
        ++rounds;
    } while (ordered && sxn_clock_ns() - begin < 1200ull * 1000000ull);
    check(ordered);
    check(rounds > 10u);
    check(sxn_log("nativetest: one date clock in seconds, nanoseconds and the C library") == 0);
}

/* The pointer speed (sxn/sxnpointer.h, docs/kernel/INPUT.md#pointer-speed):
 * read and set through /dev/pointer, refused out of range and without write
 * access, and left as it was found. */
static void test_pointer_speed(void) {
    const long original = sxn_pointer_speed();
    long device;

    check(original >= SAVANXP_POINTER_SPEED_MIN && original <= SAVANXP_POINTER_SPEED_MAX);
    check(sxn_set_pointer_speed(SAVANXP_POINTER_SPEED_MIN) == 0);
    check(sxn_pointer_speed() == SAVANXP_POINTER_SPEED_MIN);
    check(sxn_set_pointer_speed(SAVANXP_POINTER_SPEED_MAX) == 0);
    check(sxn_pointer_speed() == SAVANXP_POINTER_SPEED_MAX);
    check(sxn_set_pointer_speed(SAVANXP_POINTER_SPEED_MIN - 1) == -SAVANXP_EINVAL);
    check(sxn_set_pointer_speed(SAVANXP_POINTER_SPEED_MAX + 1) == -SAVANXP_EINVAL);
    device = sxn_open_device("pointer", SXN_DEVICE_READ | SXN_DEVICE_WRITE);
    check(device >= 0);
    if (device >= 0) {
        /* The kernel checks the range too, not only the wrapper. */
        check(sxn_device_control(device, INPUT_IOC_SET_POINTER_SPEED, SAVANXP_POINTER_SPEED_MAX + 1) == -SAVANXP_EINVAL);
        check(sxn_device_control(device, INPUT_IOC_SET_POINTER_SPEED, 0) == -SAVANXP_EINVAL);
        (void)sxn_close(device);
    }
    device = sxn_open_device("pointer", SXN_DEVICE_READ);
    check(device >= 0);
    if (device >= 0) {
        check(sxn_device_control(device, INPUT_IOC_SET_POINTER_SPEED, SAVANXP_POINTER_SPEED_DEFAULT) == -SAVANXP_EACCES);
        check(sxn_device_control(device, INPUT_IOC_GET_POINTER_SPEED, 0) == SAVANXP_POINTER_SPEED_MAX);
        (void)sxn_close(device);
    }
    if (original >= SAVANXP_POINTER_SPEED_MIN && original <= SAVANXP_POINTER_SPEED_MAX)
        check(sxn_set_pointer_speed((int)original) == 0 && sxn_pointer_speed() == original);
    check(sxn_log("nativetest: pointer speed done") == 0);
}

static void test_view_at(void) {
    const uint64_t base = 0x10000000ull;
    const long section = sxn_section_create(2u * 4096u, SXN_SECTION_READ | SXN_SECTION_WRITE);
    long view;

    check(section >= 0);
    if (section < 0) {
        return;
    }
    view = sxn_map_view_at(section, base, SXN_SECTION_READ | SXN_SECTION_WRITE);
    check(view == (long)base);
    if (view == (long)base) {
        volatile uint32_t* words = (volatile uint32_t*)(uintptr_t)base;

        words[0] = 0x5EC71011u;
        words[1024] = 0x77u;
        /* Over itself, and overlapping its second page: refused, not replaced. */
        check(sxn_map_view_at(section, base, SXN_SECTION_READ) == -SAVANXP_EEXIST);
        check(sxn_map_view_at(section, base + 4096u, SXN_SECTION_READ) == -SAVANXP_EEXIST);
        check(sxn_unmap_view(base) == 0);

        view = sxn_map_view_at(section, base, SXN_SECTION_READ);
        check(view == (long)base);
        if (view == (long)base) {
            check(words[0] == 0x5EC71011u && words[1024] == 0x77u);
            check(sxn_unmap_view(base) == 0);
        }
    }
    check(sxn_map_view_at(section, base + 8u, SXN_SECTION_READ) == -SAVANXP_EINVAL);
    /* Below the user floor (kUserFloor, 64 KiB), at it, and the process's
     * own image at 0x400000. */
    check(sxn_map_view_at(section, 0xf000u, SXN_SECTION_READ) == -SAVANXP_EINVAL);
    view = sxn_map_view_at(section, 0x10000u, SXN_SECTION_READ);
    check(view == 0x10000);
    if (view == 0x10000) {
        check(((volatile const uint32_t *)0x10000u)[0] == 0x5EC71011u);
        check(sxn_unmap_view(0x10000u) == 0);
    }
    check(sxn_map_view_at(section, 0x400000u, SXN_SECTION_READ) == -SAVANXP_EEXIST);

    view = sxn_map_view_at(section, 0, SXN_SECTION_READ);
    check(view > 0 && (uint64_t)view > 0xffffffffull);
    if (view > 0) {
        check(sxn_unmap_view((uint64_t)view) == 0);
    }
    check(sxn_close(section) == 0);
    check(sxn_log("nativetest: view at done") == 0);
}

/* A view whose access changes after its section's handle is closed: the
 * view holds the section and its grant (SXN_SYS_PROTECT_VIEW). */
static void test_protect_view(void) {
    const uint64_t base = 0x10000000ull;
    long section = sxn_section_create(2u * 4096u, SXN_SECTION_READ | SXN_SECTION_WRITE);
    char* fault_argv[2];
    int32_t status = 0;
    long child;

    check(section >= 0);
    if (section < 0) {
        return;
    }
    check(sxn_map_view_at(section, base, SXN_SECTION_READ | SXN_SECTION_WRITE) == (long)base);
    check(sxn_close(section) == 0);
    volatile uint32_t* words = (volatile uint32_t*)(uintptr_t)base;
    words[0] = 0x9207EC7u;
    words[1024] = 0x55u;
    check(sxn_protect_view(base, SXN_SECTION_READ) == 0);
    check(words[0] == 0x9207EC7u && words[1024] == 0x55u);
    /* More than the grant, writable and executable, no access, other bits,
     * and an address that is not a view's base. */
    check(sxn_protect_view(base, SXN_SECTION_READ | SXN_SECTION_EXEC) == -SAVANXP_EACCES);
    check(sxn_protect_view(base, SXN_SECTION_READ | SXN_SECTION_WRITE | SXN_SECTION_EXEC) == -SAVANXP_EINVAL);
    check(sxn_protect_view(base, 0) == -SAVANXP_EINVAL);
    check(sxn_protect_view(base, SXN_SECTION_READ | (1u << 8)) == -SAVANXP_EINVAL);
    check(sxn_protect_view(base + 4096u, SXN_SECTION_READ) == -SAVANXP_EINVAL);
    check(sxn_protect_view(base, SXN_SECTION_READ | SXN_SECTION_WRITE) == 0);
    words[1024] = 0x66u;
    check(words[1024] == 0x66u);
    check(sxn_unmap_view(base) == 0);

    /* A write to a view made read-only ends the process with a #PF. */
    fault_argv[0] = "/bin/nativetest.sxe";
    fault_argv[1] = "protect-fault";
    child = sxn_spawn("/bin/nativetest.sxe", fault_argv, 2);
    check(child > 0);
    if (child > 0) {
        check(sxn_waitpid(child, &status) == child && status == 128 + 14); /* a #PF */
    }
    check(sxn_log("nativetest: protect view done") == 0);
}

static void protect_fault_child(void) {
    const uint64_t base = 0x10000000ull;
    long section = sxn_section_create(4096u, SXN_SECTION_READ | SXN_SECTION_WRITE);
    if (section < 0 || sxn_map_view_at(section, base, SXN_SECTION_READ | SXN_SECTION_WRITE) != (long)base) {
        sxn_exit(1);
    }
    (void)sxn_close(section);
    *(volatile uint32_t*)(uintptr_t)base = 1u;
    if (sxn_protect_view(base, SXN_SECTION_READ) != 0) {
        sxn_exit(2);
    }
    *(volatile uint32_t*)(uintptr_t)base = 2u;
    sxn_exit(3);
}

static int streq(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        a += 1;
        b += 1;
    }
    return *a == *b;
}

/* Whether the system disk (the volume at "/") is SxFS v3. */
static int root_is_sxfs3(void) {
    struct sxn_storage_device device;
    unsigned long index;
    for (index = 0; sxn_storage_snapshot(index, &device) == 1; ++index) {
        if ((device.flags & SXN_STORAGE_MOUNTED) != 0u && device.mount_point[0] == '/' &&
            device.mount_point[1] == '\0') {
            return device.fs_name[0] == 's' && device.fs_name[4] == '3';
        }
    }
    return 0;
}

static void itoau(long value, char* buffer) {
    char reversed[24];
    int length = 0;

    if (value == 0) {
        buffer[0] = '0';
        buffer[1] = '\0';
        return;
    }
    while (value > 0 && length < 23) {
        reversed[length] = (char)('0' + (value % 10));
        value /= 10;
        length += 1;
    }
    for (int index = 0; index < length; index += 1) {
        buffer[index] = reversed[length - 1 - index];
    }
    buffer[length] = '\0';
}

static long atou(const char* text) {
    long value = 0;

    while (*text >= '0' && *text <= '9') {
        value = value * 10 + (*text - '0');
        text += 1;
    }
    return value;
}

static void run_child(int argc, char** argv) {
    struct sxn_native_info info;
    long event_handle;
    long section_handle;
    long ev_req;
    long base;

    check(argc == 5);
    check(sxn_info(&info) == 0);
    check(info.abi_version == SXN_ABI_VERSION);
    check(info.subsystem_id == 1u);
    check(info.pid != 0u);
    check(sxn_log("nativetest: child alive") == 0);

    event_handle = atou(argv[2]);
    section_handle = atou(argv[3]);
    ev_req = atou(argv[4]);
    base = sxn_map_view(section_handle, SXN_SECTION_READ | SXN_SECTION_WRITE);
    check(base > 0);
    if (base > 0) {
        volatile uint32_t* cell = (volatile uint32_t*)base;
        check(*cell == SXN_PARENT_MARKER);
        *cell = SXN_CHILD_MARKER;
    }
    check(sxn_log("nativetest: child mapped") == 0);
    check(sxn_event_set(event_handle) == 0);

    /* Ring ping-pong: strict alternation over the shared section, the same
     * shape as a WM submit/retire channel. Each side resets what it
     * consumed; any failure aborts the loop so a broken channel fails in
     * seconds, not at the smoke timeout. */
    if (base > 0) {
        volatile uint32_t* ring = (volatile uint32_t*)base + 16;
        int round;

        for (round = 1; round <= SXN_RING_ROUNDS; round += 1) {
            int round_failures = g_failures;

            check(sxn_wait_one(ev_req, SXN_RING_WAIT_MS) == 0);
            check(ring[0] == (uint32_t)round);
            check(ring[1] == (uint32_t)(round * 3 + 1));
            ring[2] = (uint32_t)(round * 5 + 2);
            ring[3] = (uint32_t)round;
            check(sxn_event_reset(ev_req) == 0);
            check(sxn_event_set(event_handle) == 0);
            if (g_failures != round_failures) {
                break;
            }
        }
        check(sxn_log("nativetest: child ring done") == 0);
    }

    sxn_exit(g_failures == 0 ? SXN_CHILD_STATUS : 1);
    __builtin_unreachable();
}

#define SXN_PORT_CHILD_STATUS 7
#define SXN_TERMINATE_STATUS 99

/* Sleeper child: blocks on an event nobody sets, so only TERMINATE ends it. */
static void run_sleeper(void) {
    long event = sxn_event_create(SXN_EVENT_MANUAL_RESET);

    for (;;) {
        (void)sxn_wait_one(event, 60000);
    }
}

/* TERMINATE as the user (uid 1000), which the parent started it as:
 * argv[2] is a sleeper of the system's that is not this child's descendant,
 * argv[3] one of the user's that is not either. kill's rule: the first is
 * -EPERM, the second, same owner, ends. Exits 0 when both held. */
static void run_user_terminate_child(int argc, char** argv) {
    long system_sleeper;
    long user_sleeper;

    if (argc < 4) {
        sxn_exit(2);
    }
    system_sleeper = atou(argv[2]);
    user_sleeper = atou(argv[3]);
    if (sxn_terminate(system_sleeper, 1) != -SAVANXP_EPERM) {
        sxn_exit(3);
    }
    if (sxn_terminate(user_sleeper, 1) != 0) {
        sxn_exit(4);
    }
    sxn_exit(0);
}

/* Storage child, run as the user: listing is open, sectors and rescans are
 * the system's. argv[2] is the id of the device mounted at "/". */
/* QUERY_IDENTITY and the settings path seen from the person's side: started
 * as uid 1000, acting as itself ("profileuser") or as the system
 * ("profileelevated"); the profile is the real uid's either way. Nothing is
 * written: a setting that does not exist is looked up, read and write. */
static void run_profile_user_child(int elevated) {
    struct sxn_identity identity;
    char path[96];

    if (sxn_query_identity(&identity) != 0 || identity.uid != 1000u ||
        identity.euid != (elevated ? 0u : 1000u) || identity.gid != 100u) {
        sxn_exit(2);
    }
    if (!streq(sxn_profile_directory(), "/users/user")) {
        sxn_exit(3);
    }
    if (sxn_settings_path("nativetest-none.cfg", 1, path, sizeof(path)) != 0 ||
        !streq(path, "/users/user/Settings/nativetest-none.cfg")) {
        sxn_exit(4);
    }
    if (sxn_settings_path("nativetest-none.cfg", 0, path, sizeof(path)) != 0 ||
        !streq(path, "/users/user/Settings/nativetest-none.cfg")) {
        sxn_exit(5);
    }
    if (sxn_settings_path("nativetest-none.cfg", 0, path, 20) != -SAVANXP_E2BIG) {
        sxn_exit(6);
    }
    sxn_exit(0);
}

static void run_storage_user_child(int argc, char** argv) {
    static uint8_t sector[512];
    struct sxn_storage_device device;
    uint32_t id;

    if (argc < 3) {
        sxn_exit(2);
    }
    id = (uint32_t)atou(argv[2]);
    if (sxn_storage_snapshot(0, &device) != 1) {
        sxn_exit(3);
    }
    if (sxn_storage_read(id, 0, 1, sector) != -SAVANXP_EPERM) {
        sxn_exit(4);
    }
    if (sxn_storage_write(id, 0, 1, sector) != -SAVANXP_EPERM) {
        sxn_exit(5);
    }
    if (sxn_storage_rescan(id) != -SAVANXP_EPERM) {
        sxn_exit(6);
    }
    if (sxn_storage_mount(id, "/mnt/user") != -SAVANXP_EPERM || sxn_storage_unmount("/") != -SAVANXP_EPERM) {
        sxn_exit(7);
    }
    sxn_exit(0);
}

/* Port child: connects to the parent's port by name, says ping, reads pong,
 * takes the event the parent handed over and signals it. Native calls only. */
static void run_port_child(void) {
    int32_t handles[2] = {-1, -1};
    char reply[4] = {0};
    long event = -1;

    if (sxn_port_connect("nativetest", handles) != 0 ||
        sxn_write(handles[0], "ping", 4) != 4 ||
        sxn_read(handles[1], reply, 4) != 4 || reply[0] != 'p' || reply[1] != 'o' ||
        (event = sxn_pipe_receive_handle(handles[1])) < 0 ||
        sxn_event_set(event) != 0) {
        sxn_exit(1);
    }
    sxn_exit(SXN_PORT_CHILD_STATUS);
}

/* SPAWN_EX child: owns exactly 0, 1, 2 and 3. Echoes the line read on 0 to
 * 1, says "err" on 2 and "x3" on 3, so the parent can tell every handle
 * landed where the request put it. */
static void run_stdio_child(void) {
    struct sxn_native_info self_info;
    struct sxn_process_query self;
    char line[16] = {0};
    long count = 0;

    if (sxn_info(&self_info) != 0 || sxn_process_query(self_info.pid, &self) != 0 ||
        self.handle_count != 4u) {
        sxn_exit(2);
    }
    count = sxn_read(0, line, sizeof(line));
    if (count <= 0 || sxn_write(1, line, (unsigned long)count) != count ||
        sxn_write(2, "err", 3) != 3 || sxn_write(3, "x3", 2) != 2) {
        sxn_exit(3);
    }
    sxn_exit(0);
}

/* TERMINATE across a generation: starts a sleeper, tells the parent its pid
 * on 1, and exits with whatever status the sleeper ends with. */
static void run_middle_child(void) {
    char* sleeper_argv[2];
    long sleeper = -1;
    int32_t pid_value = 0;
    int status = -1;

    sleeper_argv[0] = "/bin/nativetest.sxe";
    sleeper_argv[1] = "sleeper";
    sleeper = sxn_spawn_stdio("/bin/nativetest.sxe", sleeper_argv, 2);
    if (sleeper <= 0) {
        sxn_exit(2);
    }
    pid_value = (int32_t)sleeper;
    if (sxn_write(1, &pid_value, sizeof(pid_value)) != (long)sizeof(pid_value) ||
        sxn_waitpid(sleeper, &status) != sleeper) {
        sxn_exit(3);
    }
    sxn_exit(status);
}

/* --- threads (docs/roadmaps/done/THREADS_ROADMAP.md, phase 1) ------------------ */

#define SXN_THREAD_STACK_BYTES (64ul * 1024ul)
#define SXN_THREAD_WORKERS 3
#define SXN_THREAD_KILL_STATUS 77
#define SXN_THREAD_LAST_STATUS 55
#define SXN_THREAD_EXITALL_STATUS 66
#define SXN_SHOOTDOWN_STALE_STATUS 44
/* What a #PF ends a process with: 128 + the vector. */
#define SXN_PAGE_FAULT_STATUS (128 + 14)
#define SXN_SHOOTDOWN_WORD 0x5eedu

/* A thread's stack: a private section, mapped, its handle closed (the view
 * keeps it). Returns the top, or 0. */
static void* thread_stack(void) {
    long section = sxn_section_create(SXN_THREAD_STACK_BYTES, SXN_SECTION_READ | SXN_SECTION_WRITE);
    long base;

    if (section < 0) {
        return 0;
    }
    base = sxn_map_view(section, SXN_SECTION_READ | SXN_SECTION_WRITE);
    (void)sxn_close(section);
    return base > 0 ? (void*)(base + (long)SXN_THREAD_STACK_BYTES) : 0;
}

static volatile uint32_t g_thread_marks[SXN_THREAD_WORKERS];
static long g_thread_go = -1;

/* Waits for the go event, leaves its mark in memory the whole process sees,
 * and ends with a code of its own. */
static void thread_worker(void* argument) {
    long index = (long)argument;

    if (sxn_wait_one(g_thread_go, 5000) != 0) {
        sxn_thread_exit(1);
    }
    g_thread_marks[index] = 0x7700u + (uint32_t)index;
    sxn_thread_exit(100 + (int)index);
}

/* Blocked forever: only the end of its process ends it. */
static void thread_blocked(void* argument) {
    long event = (long)argument;

    for (;;) {
        (void)sxn_wait_one(event, 60000);
    }
}

/* Never enters the kernel: ready or running whenever it is looked at. */
static void thread_spinning(void* argument) {
    volatile unsigned long* counter = (volatile unsigned long*)argument;

    for (;;) {
        *counter += 1;
    }
}

/* Outlives the main thread a little, then ends the process as its last
 * thread. */
static void thread_last(void* argument) {
    long event = (long)argument;

    (void)sxn_wait_one(event, 50);
    sxn_thread_exit(SXN_THREAD_LAST_STATUS);
}

/* SXN_SYS_EXIT from a thread that is not the first ends every thread. */
static void thread_exit_all(void* argument) {
    (void)argument;
    sxn_exit(SXN_THREAD_EXITALL_STATUS);
}

/* Reads a view in a loop that never enters the kernel. Unmapping the view
 * under it has to fault it, even when it runs on another core, whose TLB
 * still holds the translation until the kernel makes it flush. */
static volatile unsigned long g_shootdown_reads = 0;

static void thread_reader(void* argument) {
    volatile uint32_t* word = (volatile uint32_t*)argument;

    for (;;) {
        if (*word != SXN_SHOOTDOWN_WORD) {
            sxn_exit(4);
        }
        g_shootdown_reads += 1;
    }
}

/* "shootdown" child: the main thread unmaps the view a reader is reading,
 * while the reader runs (on another core, when there is one). The view holds
 * the section's last reference, so its pages are freed too -- which must not
 * happen while that core can still reach them. The reader faulting ends the
 * process with SXN_PAGE_FAULT_STATUS; a reader that keeps going on a stale
 * translation leaves the main thread to end it with
 * SXN_SHOOTDOWN_STALE_STATUS. */
static void run_shootdown_child(void) {
    long section = sxn_section_create(4096, SXN_SECTION_READ | SXN_SECTION_WRITE);
    long event = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    void* stack = thread_stack();
    long base;
    unsigned long seen;

    if (section < 0 || event < 0 || stack == 0) {
        sxn_exit(2);
    }
    base = sxn_map_view(section, SXN_SECTION_READ | SXN_SECTION_WRITE);
    (void)sxn_close(section);
    if (base <= 0) {
        sxn_exit(2);
    }
    *(volatile uint32_t*)base = SXN_SHOOTDOWN_WORD;
    if (sxn_thread_create(thread_reader, (void*)base, stack, 0) < 0) {
        sxn_exit(2);
    }
    while (g_shootdown_reads < 1000u) {
        (void)sxn_wait_one(event, 1);
    }
    /* Running right now: the count moves while this thread stays in user
     * mode. */
    seen = g_shootdown_reads;
    while (g_shootdown_reads == seen) {
    }
    if (sxn_unmap_view((uint64_t)base) != 0) {
        sxn_exit(3);
    }
    (void)sxn_wait_one(event, 2000);
    sxn_exit(SXN_SHOOTDOWN_STALE_STATUS);
}

/* "threads" child: one thread blocked, two spinning (on two cores, when
 * there are), and the main thread blocked too, once it told the parent (on 1)
 * they all exist. */
static void run_threads_child(void) {
    static volatile unsigned long spins[2] = {0, 0};
    long event = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    void* blocked_stack = thread_stack();
    void* spinning_stack = thread_stack();
    void* second_spinning_stack = thread_stack();
    char ready = 'T';

    if (event < 0 || blocked_stack == 0 || spinning_stack == 0 || second_spinning_stack == 0 ||
        sxn_thread_create(thread_blocked, (void*)event, blocked_stack, 0) < 0 ||
        sxn_thread_create(thread_spinning, (void*)&spins[0], spinning_stack, 0) < 0 ||
        sxn_thread_create(thread_spinning, (void*)&spins[1], second_spinning_stack, 0) < 0) {
        sxn_exit(2);
    }
    while (spins[0] == 0 || spins[1] == 0) {
        (void)sxn_wait_one(event, 1);
    }
    if (sxn_write(1, &ready, 1) != 1) {
        sxn_exit(3);
    }
    for (;;) {
        (void)sxn_wait_one(event, 60000);
    }
}

/* "lastexit" child: the main thread ends first; the other one ends the
 * process. */
static void run_last_exit_child(void) {
    long event = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    void* stack = thread_stack();

    if (event < 0 || stack == 0 || sxn_thread_create(thread_last, (void*)event, stack, 0) < 0) {
        sxn_exit(2);
    }
    sxn_thread_exit(1);
}

/* "exitall" child: a second thread calls SXN_SYS_EXIT while the main thread
 * spins, on another core when there is one: the exit has to wait for that
 * core to stop it. */
static void run_exit_all_child(void) {
    static volatile unsigned long spins = 0;
    void* stack = thread_stack();

    if (stack == 0 || sxn_thread_create(thread_exit_all, 0, stack, 0) < 0) {
        sxn_exit(2);
    }
    for (;;) {
        spins += 1;
    }
}

/* Thread-local storage through the segment bases. Each thread points %fs and
 * %gs at blocks of its own and reads them back many times, giving its core
 * away now and then: whichever core it resumes on, and whoever ran there in
 * between, it must see its own values. */
#define SXN_TLS_THREADS 3
#define SXN_TLS_ROUNDS 2000

struct tls_block {
    struct tls_block* self;
    uint64_t value;
};

static struct tls_block g_tls_blocks[SXN_TLS_THREADS + 1][2];
static long g_tls_pause = -1;

static uint64_t fs_value(void) {
    uint64_t value;
    __asm__ volatile("movq %%fs:8, %0" : "=r"(value));
    return value;
}

static uint64_t gs_value(void) {
    uint64_t value;
    __asm__ volatile("movq %%gs:8, %0" : "=r"(value));
    return value;
}

static int tls_round_trips(long index) {
    struct tls_block* fs = &g_tls_blocks[index][0];
    struct tls_block* gs = &g_tls_blocks[index][1];
    long round;

    if (sxn_set_thread_base(SXN_THREAD_BASE_FS, fs) != 0 ||
        sxn_set_thread_base(SXN_THREAD_BASE_GS, gs) != 0) {
        return 0;
    }
    for (round = 0; round < SXN_TLS_ROUNDS; ++round) {
        if (fs_value() != fs->value || gs_value() != gs->value) {
            return 0;
        }
        if ((round % 64) == 0) {
            (void)sxn_wait_one(g_tls_pause, 1);
        }
    }
    return 1;
}

static void thread_tls(void* argument) {
    sxn_thread_exit(tls_round_trips((long)argument) ? 0 : 1);
}

static void test_thread_bases(void) {
    int32_t handles[SXN_TLS_THREADS];
    int32_t code = -1;
    long index;

    for (index = 0; index <= SXN_TLS_THREADS; ++index) {
        g_tls_blocks[index][0].self = &g_tls_blocks[index][0];
        g_tls_blocks[index][0].value = 0xf5000000u + (uint64_t)index;
        g_tls_blocks[index][1].self = &g_tls_blocks[index][1];
        g_tls_blocks[index][1].value = 0x65000000u + (uint64_t)index;
    }
    g_tls_pause = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    check(g_tls_pause >= 0);

    for (index = 0; index < SXN_TLS_THREADS; ++index) {
        void* stack = thread_stack();

        check(stack != 0);
        handles[index] = (int32_t)sxn_thread_create(thread_tls, (void*)index, stack, 0);
        check(handles[index] >= 0);
    }
    /* The main thread takes part too, with the last pair of blocks. */
    check(tls_round_trips(SXN_TLS_THREADS));
    for (index = 0; index < SXN_TLS_THREADS; ++index) {
        check(sxn_wait_one(handles[index], 10000) == 0);
        check(sxn_thread_exit_code(handles[index], &code) == 0 && code == 0);
        (void)sxn_close(handles[index]);
    }

    /* Refusals: an unknown base, a non-canonical address, a kernel one. */
    check(sxn_set_thread_base(0, &g_tls_blocks[0][0]) == -SAVANXP_EINVAL);
    check(sxn_set_thread_base(SXN_THREAD_BASE_FS, (void*)0x0000800000000000ul) == -SAVANXP_EINVAL);
    check(sxn_set_thread_base(SXN_THREAD_BASE_GS, (void*)0xffff800000000000ul) == -SAVANXP_EINVAL);
    /* Still its own after the refusals. */
    check(fs_value() == g_tls_blocks[SXN_TLS_THREADS][0].value);
    check(sxn_set_thread_base(SXN_THREAD_BASE_FS, 0) == 0 && sxn_set_thread_base(SXN_THREAD_BASE_GS, 0) == 0);
    (void)sxn_close(g_tls_pause);
    check(sxn_log("nativetest: thread bases done") == 0);
}

/* malloc from several threads at once (docs/userland/NATIVE_HEAP.md,
 * "Threads"). Each thread keeps a ring of live blocks, fills each with its own
 * byte and checks it before freeing it: a heap two threads walk at once hands
 * one block out twice or writes a free block's header into a live one, which
 * is what broke Web Viewer's computed styles. */
#define SXN_HEAP_THREADS 4
#define SXN_HEAP_ROUNDS 3000
#define SXN_HEAP_RING 16

static volatile uint32_t g_heap_errors[SXN_HEAP_THREADS];
static volatile uint32_t g_heap_tids[SXN_HEAP_THREADS];

static void heap_worker(void* argument) {
    const long index = (long)argument;
    const unsigned char fill = (unsigned char)(0x41 + index);
    unsigned char* ring[SXN_HEAP_RING] = {0};
    size_t sizes[SXN_HEAP_RING] = {0};
    uint32_t seed = 0x9e3779b9u * (uint32_t)(index + 1);
    uint32_t errors = 0;
    long round;
    long slot;

    g_heap_tids[index] = sxn_thread_current_id();
    for (round = 0; round < SXN_HEAP_ROUNDS; ++round) {
        slot = round % SXN_HEAP_RING;
        if (ring[slot] != 0) {
            size_t at;

            for (at = 0; at < sizes[slot]; ++at) {
                if (ring[slot][at] != fill) {
                    ++errors;
                    break;
                }
            }
            free(ring[slot]);
        }
        seed = seed * 1103515245u + 12345u;
        sizes[slot] = 16u + (seed >> 16) % 1000u;
        ring[slot] = (unsigned char*)malloc(sizes[slot]);
        if (ring[slot] == 0) {
            ++errors;
            continue;
        }
        memset(ring[slot], fill, sizes[slot]);
    }
    for (slot = 0; slot < SXN_HEAP_RING; ++slot) {
        free(ring[slot]);
    }
    g_heap_errors[index] = errors;
    sxn_thread_exit(errors == 0 ? 0 : 1);
}

static void test_thread_heap(const struct sxn_native_info* info) {
    int32_t handles[SXN_HEAP_THREADS];
    uint32_t tids[SXN_HEAP_THREADS];
    int32_t code = -1;
    long index;

    /* GetCurrentThreadId: the main thread's is the pid. */
    check(sxn_thread_current_id() == info->pid);
    for (index = 0; index < SXN_HEAP_THREADS; ++index) {
        void* stack = thread_stack();

        check(stack != 0);
        g_heap_errors[index] = 0xffffffffu;
        tids[index] = 0u;
        handles[index] = (int32_t)sxn_thread_create(heap_worker, (void*)index, stack, &tids[index]);
        check(handles[index] >= 0);
    }
    for (index = 0; index < SXN_HEAP_THREADS; ++index) {
        check(sxn_wait_one(handles[index], 120000) == 0);
        check(sxn_thread_exit_code(handles[index], &code) == 0 && code == 0);
        check(g_heap_errors[index] == 0u);
        /* Each thread read the id its creation reported. */
        check(tids[index] != 0u && g_heap_tids[index] == tids[index]);
        (void)sxn_close(handles[index]);
    }
    check(sxn_log("nativetest: threads share the heap") == 0);
}

/* Wait on an address (threads phase 4). Waiters parked on a word are
 * released by count, an address wait that times out or finds the word changed
 * comes straight back, and a three-state mutex built on the pair (the classic
 * futex mutex) keeps a counter exact while four threads hammer it. */
#define SXN_GATE_THREADS 3
#define SXN_LOCK_THREADS 4
#define SXN_LOCK_ROUNDS 5000

static volatile uint32_t g_gate;
static volatile uint32_t g_gate_ready;
static volatile long g_gate_results[SXN_GATE_THREADS];
static volatile uint32_t g_lock;
static volatile uint64_t g_locked_counter;
static volatile uint32_t g_lock_parks;
static volatile uint64_t g_wide = 0x1122334455667788ull;
static long g_address_pause = -1;

static void address_pause(long ms) {
    (void)sxn_wait_one(g_address_pause, ms);
}

static void gate_waiter(void* argument) {
    long index = (long)argument;

    __atomic_fetch_add(&g_gate_ready, 1u, __ATOMIC_SEQ_CST);
    g_gate_results[index] = sxn_wait_address(&g_gate, 0, sizeof(g_gate), 10000);
    sxn_thread_exit(0);
}

/* 0 free, 1 taken, 2 taken with waiters. */
static void futex_lock(volatile uint32_t* word) {
    uint32_t seen = 0;

    if (__atomic_compare_exchange_n(word, &seen, 1u, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        return;
    }
    if (seen != 2u) {
        seen = __atomic_exchange_n(word, 2u, __ATOMIC_SEQ_CST);
    }
    while (seen != 0u) {
        __atomic_fetch_add(&g_lock_parks, 1u, __ATOMIC_RELAXED);
        (void)sxn_wait_address(word, 2u, sizeof(*word), -1);
        seen = __atomic_exchange_n(word, 2u, __ATOMIC_SEQ_CST);
    }
}

static void futex_unlock(volatile uint32_t* word) {
    if (__atomic_fetch_sub(word, 1u, __ATOMIC_SEQ_CST) != 1u) {
        __atomic_store_n(word, 0u, __ATOMIC_SEQ_CST);
        (void)sxn_wake_address(word, 1);
    }
}

static void lock_worker(void* argument) {
    long round;
    int spin;

    (void)argument;
    for (round = 0; round < SXN_LOCK_ROUNDS; ++round) {
        uint64_t value;

        futex_lock(&g_lock);
        /* A read-modify-write wide enough to lose updates without the lock. */
        value = g_locked_counter;
        for (spin = 0; spin < 16; ++spin) {
            __asm__ volatile("pause");
        }
        g_locked_counter = value + 1u;
        /* Now and then sleep holding it, so the others park even on one core. */
        if ((round % 500) == 250) {
            address_pause(1);
        }
        futex_unlock(&g_lock);
    }
    sxn_thread_exit(0);
}

static void test_address_waits(void) {
    int32_t handles[SXN_LOCK_THREADS];
    volatile uint8_t* wide_bytes = (volatile uint8_t*)&g_wide;
    int32_t code = -1;
    uint64_t started;
    long woken = 0;
    long index;
    int tries;

    g_address_pause = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    check(g_address_pause >= 0);

    /* Straight back: the word differs, a zero timeout, a timeout that runs
     * out, the low `size` bytes compared and nothing else, bad requests. */
    g_gate = 5u;
    check(sxn_wait_address(&g_gate, 0, 4, -1) == -SAVANXP_EAGAIN);
    check(sxn_wait_address(&g_gate, 5, 4, 0) == -SAVANXP_ETIMEDOUT);
    started = sxn_clock_ns();
    check(sxn_wait_address(&g_gate, 5, 4, 30) == -SAVANXP_ETIMEDOUT);
    check(sxn_clock_ns() - started >= 25000000ull);
    check(sxn_wait_address(&g_wide, 0x1122334455667788ull, 8, 0) == -SAVANXP_ETIMEDOUT);
    check(sxn_wait_address(&g_wide, 0x1122334400000000ull, 8, 0) == -SAVANXP_EAGAIN);
    check(sxn_wait_address(wide_bytes, 0xff88u, 1, 0) == -SAVANXP_ETIMEDOUT);
    check(sxn_wait_address(wide_bytes, 0x0011u, 2, 0) == -SAVANXP_EAGAIN);
    check(sxn_wait_address(&g_gate, 5, 3, 0) == -SAVANXP_EINVAL);
    check(sxn_wait_address(wide_bytes + 1, 0, 4, 0) == -SAVANXP_EINVAL);
    check(sxn_wait_address((void*)0, 0, 4, 0) == -SAVANXP_EINVAL);
    check(sxn_wait_address((void*)0xffff800000000000ul, 0, 4, 0) == -SAVANXP_EINVAL);
    check(sxn_wake_address(&g_gate, SXN_WAKE_ALL) == 0);

    /* Three waiters on one word: one released alone, then the other two. The
     * word never changes, so only a wake lets a waiter go; a wake that finds
     * fewer parked than expected is retried after a pause. */
    g_gate = 0u;
    g_gate_ready = 0u;
    for (index = 0; index < SXN_GATE_THREADS; ++index) {
        void* stack = thread_stack();

        g_gate_results[index] = 1;
        check(stack != 0);
        handles[index] = (int32_t)sxn_thread_create(gate_waiter, (void*)index, stack, 0);
        check(handles[index] >= 0);
    }
    for (tries = 0; tries < 2000 && g_gate_ready != SXN_GATE_THREADS; ++tries) {
        address_pause(1);
    }
    check(g_gate_ready == SXN_GATE_THREADS);
    address_pause(20);
    for (tries = 0; tries < 500 && woken < 1; ++tries) {
        long step = sxn_wake_address(&g_gate, 1);

        check(step == 0 || step == 1);
        woken += step;
        if (step == 0) {
            address_pause(2);
        }
    }
    check(woken == 1);
    for (tries = 0; tries < 500 && woken < SXN_GATE_THREADS; ++tries) {
        long step = sxn_wake_address(&g_gate, SXN_WAKE_ALL);

        check(step >= 0 && step <= SXN_GATE_THREADS - woken);
        woken += step;
        if (woken < SXN_GATE_THREADS) {
            address_pause(2);
        }
    }
    check(woken == SXN_GATE_THREADS);
    for (index = 0; index < SXN_GATE_THREADS; ++index) {
        check(sxn_wait_one(handles[index], 10000) == 0);
        check(g_gate_results[index] == 0);
        (void)sxn_close(handles[index]);
    }

    /* The futex mutex. */
    g_lock = 0u;
    g_locked_counter = 0u;
    g_lock_parks = 0u;
    for (index = 0; index < SXN_LOCK_THREADS; ++index) {
        void* stack = thread_stack();

        check(stack != 0);
        handles[index] = (int32_t)sxn_thread_create(lock_worker, 0, stack, 0);
        check(handles[index] >= 0);
    }
    for (index = 0; index < SXN_LOCK_THREADS; ++index) {
        check(sxn_wait_one(handles[index], 60000) == 0);
        check(sxn_thread_exit_code(handles[index], &code) == 0 && code == 0);
        (void)sxn_close(handles[index]);
    }
    check(g_locked_counter == (uint64_t)SXN_LOCK_THREADS * SXN_LOCK_ROUNDS);
    check(g_lock == 0u);
    check(g_lock_parks != 0u);
    (void)sxn_close(g_address_pause);
    {
        /* How many times a locker parked: contention reached the kernel. */
        static const char prefix[] = "nativetest: address waits done, parks=";
        char line[sizeof(prefix) + 12];
        char digits[12];
        unsigned parks = g_lock_parks;
        unsigned count = 0;
        unsigned at;

        for (at = 0; at < sizeof(prefix) - 1u; ++at) {
            line[at] = prefix[at];
        }
        do {
            digits[count++] = (char)('0' + parks % 10u);
            parks /= 10u;
        } while (parks != 0u);
        while (count != 0u) {
            line[at++] = digits[--count];
        }
        line[at] = '\0';
        check(sxn_log(line) == 0);
    }
}

/* 32-bit code (K1 of the Win32 roadmap, docs/kernel/ARCH.md#segments).
 *
 * nt_call32(entry, stack_top) runs 32-bit code from this 64-bit thread and
 * returns its eax. Both addresses are below 4 GiB: this image loads at
 * 0x400000 and the stacks are in its BSS. The 32-bit stack's top holds the
 * thread's own 64-bit stack pointer and a far pointer back to 64-bit code, so
 * any number of threads can be in 32-bit code at once. DS and ES take the
 * user data selector, which 32-bit code needs non-null; FS is the caller's.
 *
 *     top - 8:  saved rsp           top - 16: far pointer {nt_back64, 0x23}
 *
 * The snippets end with `ljmp *(%esp)` through that far pointer. */
__asm__(
    "    .text\n"
    "    .globl nt_call32\n"
    "nt_call32:\n"
    "    push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
    "    mov %esi, %eax\n"
    "    mov %rsp, -8(%rax)\n"
    "    lea nt_back64(%rip), %rcx\n"
    "    mov %ecx, -16(%rax)\n"
    "    movw $0x23, -12(%rax)\n"
    "    lea -32(%rax), %rsp\n"
    "    mov %edi, %edi\n"
    "    mov %rdi, (%rsp)\n"
    "    movq $0x2b, 8(%rsp)\n"
    "    mov $0x1b, %ecx\n"
    "    mov %ecx, %ds\n"
    "    mov %ecx, %es\n"
    "    lretq\n"
    "nt_back64:\n"
    "    mov %esp, %esp\n"
    "    mov 8(%rsp), %rsp\n"
    "    pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n"
    "    ret\n"
    "    .code32\n"
    /* fs:0 is a marker, fs:4 an iteration count, fs:8 the address of a zero
     * word: mix the marker in that many times, adding the word through DS each
     * time, then read fs:0 again. A preemption that lost DS (a #GP), or FS's
     * selector or base, shows as a fault, a wrong result or 0xbad0bad0. */
    "    .globl nt_code32_compute\n"
    "nt_code32_compute:\n"
    "    mov %fs:0, %ecx\n"
    "    mov %fs:4, %edx\n"
    "    mov %fs:8, %ebx\n"
    "    xor %eax, %eax\n"
    "1:  add %ecx, %eax\n"
    "    add (%ebx), %eax\n"
    "    rol $3, %eax\n"
    "    dec %edx\n"
    "    jnz 1b\n"
    "    cmp %fs:0, %ecx\n"
    "    je 2f\n"
    "    mov $0xbad0bad0, %eax\n"
    "2:  ljmp *(%esp)\n"
    /* A system call from 32-bit code: refused with ENOSYS whatever eax asks. */
    "    .globl nt_code32_int80\n"
    "nt_code32_int80:\n"
    "    mov $0x1000, %eax\n" /* SXN_SYS_INFO */
    "    xor %edi, %edi\n"
    "    int $0x80\n"
    "    ljmp *(%esp)\n"
    "    .globl nt_code32_fault\n"
    "nt_code32_fault:\n"
    "    ud2\n"
    "    .code64\n");

extern uint32_t nt_call32(uint32_t entry, uint32_t stack_top);
extern char nt_code32_compute[];
extern char nt_code32_int80[];
extern char nt_code32_fault[];

#define K1_THREADS32 3
#define K1_THREADS64 2
/* Each worker runs for this long, many time slices, so the scheduler takes
 * it off its core in the middle of 32-bit code again and again. */
#define K1_RUN_NS 1000000000ull
#define K1_MIN_ROUNDS 100
#define K1_ITERATIONS 20000u
#define K1_STACK_BYTES 4096

static uint32_t g_k1_teb[K1_THREADS32 + 1][4];
static uint8_t g_k1_stacks[K1_THREADS32 + 1][K1_STACK_BYTES] __attribute__((aligned(16)));
static struct tls_block g_k1_blocks64[K1_THREADS64];

static uint32_t k1_address(const void* pointer) {
    return (uint32_t)(uintptr_t)pointer;
}

static uint32_t k1_stack_top(long index) {
    return k1_address(&g_k1_stacks[index][K1_STACK_BYTES]);
}

static uint32_t k1_expected(uint32_t marker, uint32_t iterations) {
    uint32_t value = 0;

    while (iterations-- != 0u) {
        value += marker;
        value = (value << 3) | (value >> 29);
    }
    return value;
}

/* FS takes the user data selector, then its base: loading a selector resets
 * the base, so the order matters here as it does in the scheduler. */
static int k1_use_teb(long index) {
    const uint16_t data = 0x1b;

    g_k1_teb[index][0] = 0x51000000u + (uint32_t)index * 0x01010101u;
    g_k1_teb[index][1] = K1_ITERATIONS;
    g_k1_teb[index][2] = k1_address(&g_k1_teb[index][3]);
    g_k1_teb[index][3] = 0;
    __asm__ volatile("movw %0, %%fs" : : "r"(data) : "memory");
    return sxn_set_thread_base(SXN_THREAD_BASE_FS, &g_k1_teb[index][0]) == 0;
}

static void k1_worker32(void* argument) {
    const long index = (long)(intptr_t)argument;
    const uint32_t expected = k1_expected(0x51000000u + (uint32_t)index * 0x01010101u, K1_ITERATIONS);
    long round;
    int wrong = 0;

    const uint64_t start = sxn_clock_ns();

    if (!k1_use_teb(index)) {
        sxn_thread_exit(2);
    }
    for (round = 0; round < K1_MIN_ROUNDS || sxn_clock_ns() - start < K1_RUN_NS; ++round) {
        if (nt_call32(k1_address(nt_code32_compute), k1_stack_top(index)) != expected) {
            wrong += 1;
        }
    }
    sxn_thread_exit(wrong == 0 ? 0 : 1);
}

/* 64-bit threads beside them. Every round each loads null DS, ES and FS,
 * which 64-bit code may, and puts its own FS base back: if the scheduler
 * handed those selectors to a 32-bit thread it would fault, and a 32-bit
 * thread's FS must not reach these threads either. */
static void k1_worker64(void* argument) {
    const long index = (long)(intptr_t)argument;
    struct tls_block* block = &g_k1_blocks64[index];
    long round;
    int wrong = 0;

    block->self = block;
    block->value = 0x6400000000000000ull + (uint64_t)index;
    if (sxn_set_thread_base(SXN_THREAD_BASE_FS, block) != 0) {
        sxn_thread_exit(2);
    }
    const uint64_t start = sxn_clock_ns();

    for (round = 0; round < K1_MIN_ROUNDS || sxn_clock_ns() - start < K1_RUN_NS; ++round) {
        const uint16_t null_selector = 0;
        volatile uint64_t spin = 0;
        int step;

        __asm__ volatile("movw %0, %%ds\n\tmovw %0, %%es\n\tmovw %0, %%fs" : : "r"(null_selector) : "memory");
        if (sxn_set_thread_base(SXN_THREAD_BASE_FS, block) != 0) {
            wrong += 1;
        }
        for (step = 0; step < 2000; ++step) {
            spin += (uint64_t)step;
        }
        if (fs_value() != block->value) {
            wrong += 1;
        }
    }
    sxn_thread_exit(wrong == 0 ? 0 : 1);
}

static void fault32_child(void) {
    if (k1_use_teb(0)) {
        (void)nt_call32(k1_address(nt_code32_fault), k1_stack_top(0));
    }
    sxn_exit(1);
}

/* The `syscall` instruction from a native process: EFER.SCE is clear on every
 * processor, so it raises #UD and ends the process, status 128 + 6. Linux
 * receives it through the same trap; a native or POSIX process has no trap
 * dispatcher. RAX holds 1, Linux's `write`, so a kernel that let it through
 * to some table would be visible as a survivor. */
static void syscall_trap_child(void) {
    static const char text[] = "syscall trap: not trapped\n";
    long result;

    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(1L), "D"(1L), "S"(text), "d"(sizeof(text) - 1)
                     : "rcx", "r11", "memory");
    (void)result;
    sxn_exit(1);
}

#define SYSCALL_TRAP_CHILDREN 8

/* Several at once, so on 2 and 4 vCPUs the traps land on more than one
 * processor: each one's EFER was set by that processor's start-up. */
static void test_syscall_trap(void) {
    long children[SYSCALL_TRAP_CHILDREN];
    char* trap_argv[2];
    int32_t status = 0;
    long index;

    trap_argv[0] = "/bin/nativetest.sxe";
    trap_argv[1] = "syscall-trap";
    for (index = 0; index < SYSCALL_TRAP_CHILDREN; ++index) {
        children[index] = sxn_spawn("/bin/nativetest.sxe", trap_argv, 2);
        check(children[index] > 0);
    }
    for (index = 0; index < SYSCALL_TRAP_CHILDREN; ++index) {
        if (children[index] <= 0) {
            continue;
        }
        status = 0;
        check(sxn_waitpid(children[index], &status) == children[index] && status == 128 + 6);
    }
    check(sxn_log("nativetest: syscall trap done") == 0);
}

/* atexit-order: the second handler registered runs first; the first then
 * ends the process with a status that says whether it did. */
static int g_atexit_second_ran;
static void atexit_second(void) { g_atexit_second_ran = 1; }
static void atexit_first(void) { sxn_exit(g_atexit_second_ran ? 24 : 25); }

/* The stack protector's failure path, called here directly. */
void __stack_chk_fail(void) __attribute__((noreturn));

/* The runtime ends a process through sx_process_exit, which the native
 * runtime (system/runtime/sxn_runtime.c) defines with SXN_SYS_EXIT. Each
 * child must end with its own status. POSIX EXIT is ENOSYS here: through it,
 * the call came back and the hlt after it ended every case with #GP,
 * 128 + 13. */
static void test_runtime_exit(void) {
    static const struct {
        const char* mode;
        int status;
    } cases[] = {
        {"return-main", 21},
        {"libc-exit", 22},
        {"stack-check", 134},
        /* atexit: newest first when main returns, and never on abort. */
        {"atexit-order", 24},
        {"atexit-abort", 1},
    };
    char* child_argv[2];
    long index;

    child_argv[0] = "/bin/nativetest.sxe";
    for (index = 0; index < (long)(sizeof(cases) / sizeof(cases[0])); ++index) {
        int status = -1;
        long child;

        child_argv[1] = (char*)cases[index].mode;
        child = sxn_spawn("/bin/nativetest.sxe", child_argv, 2);
        check(child > 0);
        if (child > 0) {
            check(sxn_waitpid(child, &status) == child && status == cases[index].status);
        }
    }
    check(sxn_log("nativetest: runtime exit done") == 0);
}

static void test_code32(void) {
    int32_t handles[K1_THREADS32 + K1_THREADS64];
    const uint16_t null_selector = 0;
    int32_t code = 0;
    long index;
    char* fault_argv[2];
    long child;
    int status = -1;

    /* Once from this thread, then the refused system call. */
    check(k1_use_teb(K1_THREADS32));
    check(nt_call32(k1_address(nt_code32_compute), k1_stack_top(K1_THREADS32)) ==
          k1_expected(g_k1_teb[K1_THREADS32][0], K1_ITERATIONS));
    check(nt_call32(k1_address(nt_code32_int80), k1_stack_top(K1_THREADS32)) == (uint32_t)-SAVANXP_ENOSYS);
    __asm__ volatile("movw %0, %%fs" : : "r"(null_selector) : "memory");
    check(sxn_set_thread_base(SXN_THREAD_BASE_FS, 0) == 0);

    /* 32-bit and 64-bit threads at once, preempted and migrated as the
     * scheduler likes. */
    for (index = 0; index < K1_THREADS32 + K1_THREADS64; ++index) {
        void* stack = thread_stack();

        check(stack != 0);
        handles[index] = (int32_t)sxn_thread_create(
            index < K1_THREADS32 ? k1_worker32 : k1_worker64,
            (void*)(intptr_t)(index < K1_THREADS32 ? index : index - K1_THREADS32), stack, 0);
        check(handles[index] >= 0);
    }
    for (index = 0; index < K1_THREADS32 + K1_THREADS64; ++index) {
        if (handles[index] < 0) {
            continue;
        }
        check(sxn_wait_one(handles[index], 120000) == 0);
        check(sxn_thread_exit_code(handles[index], &code) == 0 && code == 0);
        (void)sxn_close(handles[index]);
    }

    /* A fault in 32-bit code ends that process alone: #UD, status 128 + 6. */
    fault_argv[0] = "/bin/nativetest.sxe";
    fault_argv[1] = "fault32";
    child = sxn_spawn("/bin/nativetest.sxe", fault_argv, 2);
    check(child > 0);
    if (child > 0) {
        check(sxn_waitpid(child, &status) == child && status == 128 + 6);
    }
    check(sxn_log("nativetest: 32-bit code done") == 0);
}

static void test_threads(const struct sxn_native_info* info) {
    int32_t handles[SXN_THREAD_WORKERS] = {-1, -1, -1};
    uint32_t tids[SXN_THREAD_WORKERS] = {0, 0, 0};
    struct sxn_process_query before;
    struct sxn_process_query after;
    int32_t code = 0;
    long index;

    check(sxn_process_query(info->pid, &before) == 0);
    g_thread_go = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    check(g_thread_go >= 0);

    for (index = 0; index < SXN_THREAD_WORKERS; ++index) {
        void* stack = thread_stack();

        check(stack != 0);
        handles[index] = (int32_t)sxn_thread_create(thread_worker, (void*)index, stack, &tids[index]);
        check(handles[index] >= 0);
        check(tids[index] != 0u && tids[index] != info->pid);
    }
    check(tids[0] != tids[1] && tids[1] != tids[2] && tids[0] != tids[2]);

    /* Nothing ended yet: no exit code, and a zero-timeout wait times out. */
    check(sxn_thread_exit_code(handles[0], &code) == -SAVANXP_EAGAIN);
    check(sxn_wait_many(handles, SXN_THREAD_WORKERS, 0) == -SAVANXP_ETIMEDOUT);

    check(sxn_event_set(g_thread_go) == 0);
    for (index = 0; index < SXN_THREAD_WORKERS; ++index) {
        check(sxn_wait_one(handles[index], 5000) == 0);
        check(sxn_thread_exit_code(handles[index], &code) == 0 && code == 100 + (int32_t)index);
        check(g_thread_marks[index] == 0x7700u + (uint32_t)index);
        /* Manual reset: an ended thread stays signaled. */
        check(sxn_wait_one(handles[index], 0) == 0);
    }

    /* Refusals: no entry, no stack, a handle that is not a thread. */
    check(sxn_thread_create(0, 0, thread_stack(), 0) == -SAVANXP_EINVAL);
    check(sxn_thread_create(thread_worker, 0, 0, 0) == -SAVANXP_EINVAL);
    check(sxn_thread_exit_code(g_thread_go, &code) == -SAVANXP_EBADF);

    for (index = 0; index < SXN_THREAD_WORKERS; ++index) {
        (void)sxn_close(handles[index]);
    }
    (void)sxn_close(g_thread_go);
    check(sxn_process_query(info->pid, &after) == 0 && after.handle_count == before.handle_count);

    /* A process killed with a thread blocked, one spinning and the main one
     * blocked: TERMINATE ends them all and waitpid sees the status. */
    {
        char* child_argv[2];
        struct sxn_spawn_request request;
        int32_t report[2] = {-1, -1};
        char ready = 0;
        long child = -1;
        int status = -1;

        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "threads";
        check(sxn_pipe_create(report) == 0);
        sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 2);
        request.std_handles[1] = report[1];
        child = sxn_spawn_ex(&request);
        check(child > 0);
        (void)sxn_close(report[1]);
        if (child > 0) {
            check(sxn_read(report[0], &ready, 1) == 1 && ready == 'T');
            check(sxn_terminate(child, SXN_THREAD_KILL_STATUS) == 0);
            check(sxn_waitpid(child, &status) == child && status == SXN_THREAD_KILL_STATUS);
        }
        (void)sxn_close(report[0]);
    }

    /* The last live thread ends the process, with its own code. */
    {
        char* child_argv[2];
        long child;
        int status = -1;

        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "lastexit";
        child = sxn_spawn_stdio("/bin/nativetest.sxe", child_argv, 2);
        check(child > 0);
        check(child <= 0 || (sxn_waitpid(child, &status) == child && status == SXN_THREAD_LAST_STATUS));
    }

    /* SXN_SYS_EXIT from any thread ends them all. */
    {
        char* child_argv[2];
        long child;
        int status = -1;

        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "exitall";
        child = sxn_spawn_stdio("/bin/nativetest.sxe", child_argv, 2);
        check(child > 0);
        check(child <= 0 || (sxn_waitpid(child, &status) == child && status == SXN_THREAD_EXITALL_STATUS));
    }

    /* A view unmapped while a sibling reads it on another core: the reader
     * faults instead of reading on through a stale translation. */
    {
        char* child_argv[2];
        long child;
        int status = -1;

        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "shootdown";
        child = sxn_spawn_stdio("/bin/nativetest.sxe", child_argv, 2);
        check(child > 0);
        check(child <= 0 || (sxn_waitpid(child, &status) == child && status == SXN_PAGE_FAULT_STATUS));
    }

    check(sxn_log("nativetest: threads done") == 0);
}

/* SUN sound (sxn/sxnaudio.h, docs/media/AUDIO_DAEMON.md#sun-clients). The
 * smoke boots without a session, so there is no daemon at first: the stream
 * must go straight to the device. Then the real /system/audiod.sxe is started and a
 * second stream must reach it through the native port, under the name it
 * declared. Without an audio device the whole test is skipped: the machine
 * cannot say anything about sound. */
static void test_audio(void) {
    static int16_t frames[480 * 2]; /* more than one record's worth */
    struct sxnaudio_stream stream;
    char* const audiod_argv[] = {(char*)"/system/audiod.sxe", (char*)"--no-preferences", 0};
    long result = 0;
    long pid = 0;
    long pause = sxn_event_create(0);
    int attempt = 0;
    int found = 0;
    int status = 0;
    uint32_t index = 0;

    for (index = 0; index < 480u; index += 1) {
        int16_t value = (index / 40u) % 2u == 0 ? 1200 : -1200;
        frames[index * 2u] = value;
        frames[index * 2u + 1u] = value;
    }

    result = sxnaudio_open(&stream, "nativetest");
    if (result == -SAVANXP_ENOENT) {
        (void)sxn_log("nativetest: audio: no device, skipped");
        (void)sxn_close(pause);
        return;
    }
    check(result == 0);
    check(stream.mode == SXNAUDIO_MODE_DIRECT);
    {
        struct savanxp_audio_endpoint first, again;
        struct savanxp_audio_endpoint_selection selection;
        struct savanxp_audio_endpoint_query invalid = {0};
        long readonly = sxn_open_device("audio0",SXN_DEVICE_READ);
        check(sxnaudio_endpoint_get(stream.device,0,&first) == 0);
        check(sxnaudio_endpoint_get(stream.device,0,&again) == 0 && first.id == again.id &&
              first.device_id == again.device_id && first.name[0] && first.device_name[0]);
        check((first.flags & (SAVANXP_AUDIO_PLAYBACK|SAVANXP_AUDIO_AVAILABLE|SAVANXP_AUDIO_SELECTED)) ==
              (SAVANXP_AUDIO_PLAYBACK|SAVANXP_AUDIO_AVAILABLE|SAVANXP_AUDIO_SELECTED));
        check(sxnaudio_endpoint_get(stream.device,SAVANXP_AUDIO_MAX_ENDPOINTS,&again) == -SAVANXP_ENOENT);
        for (index = 0; index < SAVANXP_AUDIO_MAX_ENDPOINTS; ++index) {
            if (sxnaudio_endpoint_get(stream.device,index,&again) < 0) break;
            check(!(again.flags & SAVANXP_AUDIO_CONNECTED) ||
                  ((again.flags & (SAVANXP_AUDIO_PRESENCE_VALID|SAVANXP_AUDIO_PRESENCE_CAPABLE)) ==
                   (SAVANXP_AUDIO_PRESENCE_VALID|SAVANXP_AUDIO_PRESENCE_CAPABLE)));
            check(!(again.flags & SAVANXP_AUDIO_PRESENCE_VALID) ||
                  (again.flags & SAVANXP_AUDIO_PRESENCE_CAPABLE));
            check(!(again.flags & SAVANXP_AUDIO_PRESENCE_CAPABLE) || (again.flags & SAVANXP_AUDIO_JACK));
        }
        selection.id = first.id; selection.direction = SAVANXP_AUDIO_PLAYBACK; selection.reserved = 0;
        check(readonly >= 0 && sxn_device_control(readonly,AUDIO_IOC_SELECT_ENDPOINT,
              (unsigned long)(uintptr_t)&selection) == -SAVANXP_EACCES);
        if (readonly >= 0) (void)sxn_close(readonly);
        invalid.reserved = 1;
        check(sxn_device_control(stream.device,AUDIO_IOC_GET_ENDPOINT,
              (unsigned long)(uintptr_t)&invalid) == -SAVANXP_EINVAL);
        selection.direction = 3;
        check(sxn_device_control(stream.device,AUDIO_IOC_SELECT_ENDPOINT,
              (unsigned long)(uintptr_t)&selection) == -SAVANXP_EINVAL);
    }
    check(stream.rate_hz >= 8000u);
    check(sxnaudio_frames_due(&stream, 50) > 0);
    check(sxnaudio_write(&stream, frames, 480u) == 480);
    sxnaudio_close(&stream);
    check(stream.mode == SXNAUDIO_MODE_CLOSED);

    pid = sxn_spawn("/system/audiod.sxe", audiod_argv, 2);
    check(pid > 0);
    if (pid <= 0) {
        (void)sxn_close(pause);
        return;
    }
    /* The port appears once the daemon owns the device. */
    for (attempt = 0; attempt < 100; ++attempt) {
        int32_t probe[2] = {-1, -1};
        if (sxn_port_connect(SAVANXP_AUDIOD_PORT_NAME, probe) == 0) {
            (void)sxn_close(probe[0]);
            (void)sxn_close(probe[1]);
            break;
        }
        (void)sxn_wait_one(pause, 50);
    }
    check(attempt < 100);
    /* The native name enforces singleton startup even without UDP/NIC. */
    {
        long duplicate = sxn_spawn("/system/audiod.sxe", audiod_argv, 2);
        int duplicate_status = -1;
        check(duplicate > 0);
        if (duplicate > 0)
            check(sxn_waitpid(duplicate, &duplicate_status) == duplicate && duplicate_status == 0);
    }

    result = sxnaudio_open(&stream, "nativetest");
    check(result == 0 && stream.mode == SXNAUDIO_MODE_DAEMON);
    if (result == 0 && stream.mode == SXNAUDIO_MODE_DAEMON) {
        struct savanxp_audiod_list_query query;

        /* Four records: with the declaration and the census request, six of
         * the eight a pipe holds. */
        for (index = 0; index < 4u; index += 1) {
            check(sxnaudio_write(&stream, frames, SAVANXP_AUDIOD_RECORD_MAX_FRAMES) ==
                (long)SAVANXP_AUDIOD_RECORD_MAX_FRAMES);
        }
        query.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
        query.version = SAVANXP_AUDIOD_CONTROL_VERSION;
        query.kind = SAVANXP_AUDIOD_LIST;
        check(sxnaudio_send_record(&stream, &query, (uint32_t)sizeof(query)) == 0);
        for (attempt = 0; attempt < 40 && !found; ++attempt) {
            struct savanxp_audiod_record record;
            const struct savanxp_audiod_list_reply* reply =
                (const struct savanxp_audiod_list_reply*)record.payload;

            (void)sxn_wait_one(stream.from_daemon, 100);
            while (sxn_read(stream.from_daemon, &record, sizeof(record)) == (long)sizeof(record)) {
                if (record.magic == SAVANXP_AUDIOD_RECORD_MAGIC && record.length >= sizeof(*reply) &&
                    reply->kind == SAVANXP_AUDIOD_REPLY && streq(reply->name, "nativetest") &&
                    reply->port >= SAVANXP_AUDIOD_NATIVE_FIRST_PORT &&
                    reply->port < SAVANXP_AUDIOD_NATIVE_FIRST_PORT + SAVANXP_AUDIOD_NATIVE_SLOTS) {
                    found = 1;
                }
            }
        }
        check(found);
        /* SUN control is a separate, non-playing connection. It returns one
         * atomic census and changes a generation-identified stream only. */
        {
            struct sxnaudio_control control = {-1, -1};
            struct savanxp_audiod_snapshot snapshot;
            struct savanxp_audiod_stream_state target;
            uint32_t old_volume = 0, old_muted = 0;
            int have_target = 0;
            check(sxnaudio_master_get(stream.device, &old_volume, &old_muted) == 0);
            check(sxnaudio_master_volume(stream.device, 50) == 0);
            check(sxnaudio_master_muted(stream.device, 1) == 0);
            {
                uint32_t volume = 0, muted = 0;
                check(sxnaudio_master_get(stream.device, &volume, &muted) == 0 && volume == 50 && muted == 1);
            }
            check(sxnaudio_master_volume(stream.device, old_volume) == 0);
            check(sxnaudio_master_muted(stream.device, old_muted) == 0);
            check(sxnaudio_control_open(&control) == 0);
            {
                struct savanxp_audio_endpoint output;
                struct savanxp_audio_endpoint_selection direct = {0};
                uint32_t case_index;
                check(sxnaudio_endpoint_get(stream.device,0,&output) == 0);
                direct.id = output.id; direct.direction = SAVANXP_AUDIO_PLAYBACK;
                check(sxn_device_control(stream.device,AUDIO_IOC_SELECT_ENDPOINT,
                    (unsigned long)(uintptr_t)&direct) == -SAVANXP_EBUSY);
                for (case_index = 0; case_index < 2; ++case_index) {
                    struct savanxp_audiod_endpoint_reply reply;
                    int acknowledged = 0;
                    check(sxnaudio_endpoint_select(&control,500+case_index,
                        case_index ? UINT64_MAX : output.id,SAVANXP_AUDIO_PLAYBACK) == 0);
                    for (attempt = 0; attempt < 50 && !acknowledged; ++attempt) {
                        long received;
                        (void)sxn_wait_one(pause,20);
                        received = sxnaudio_control_receive(&control,&snapshot,&reply);
                        if (received == 2 && reply.request_id == 500+case_index) {
                            check(reply.result == (case_index ? -SAVANXP_ENOENT : 0));
                            check(reply.endpoint_id == output.id && reply.direction == SAVANXP_AUDIO_PLAYBACK);
                            acknowledged = 1;
                        }
                    }
                    check(acknowledged);
                }
                check(sxn_log("nativetest: stable endpoints, ownership and acknowledged selection") == 0);
            }
            {
                struct savanxp_audiod_jack_policy_reply policy;
                struct savanxp_audiod_endpoint_reply route_reply;
                uint32_t operation;
                int supported = 0;
                check(sxnaudio_jack_policy_set(&control,599,2) == -SAVANXP_EINVAL);
                for (operation = 0; operation < 4; ++operation) {
                    int acknowledged = 0;
                    long sent = operation == 0 || operation == 3 ?
                        sxnaudio_jack_policy_query(&control,600+operation) :
                        sxnaudio_jack_policy_set(&control,600+operation,operation == 1);
                    check(sent == 0);
                    for (attempt = 0; attempt < 50 && !acknowledged; ++attempt) {
                        long received;
                        (void)sxn_wait_one(pause,20);
                        received = sxnaudio_control_receive_ex(&control,&snapshot,&route_reply,&policy);
                        if (received == 3 && policy.request_id == 600+operation) {
                            if (!operation) supported = (int)policy.supported;
                            check(policy.supported == (uint32_t)supported);
                            check(policy.result == (operation == 1 && !supported ? -SAVANXP_ENODEV : 0));
                            check(policy.enabled == (uint32_t)(operation == 1 && supported));
                            acknowledged = 1;
                        }
                    }
                    check(acknowledged);
                }
                check(sxn_log("nativetest: jack policy query, enable support and explicit manual mode") == 0);
            }

            for (attempt = 0; attempt < 30 && !have_target; ++attempt) {
                uint32_t row;
                (void)sxnaudio_write(&stream, frames, 480);
                check(sxnaudio_control_query(&control, (uint32_t)attempt + 1) == 0);
                (void)sxn_wait_one(pause, 20);
                while (sxnaudio_control_read(&control, &snapshot) == 1) {
                    for (row = 0; row < snapshot.count; ++row) {
                        if (streq(snapshot.streams[row].name, "nativetest") &&
                            snapshot.streams[row].peak_left > 0) {
                            target = snapshot.streams[row]; have_target = 1;
                        }
                    }
                    check(snapshot.count == 1); /* the monitor is not a playback client */
                }
            }
            check(have_target);
            if (have_target) {
                /* The stream names its process, which is this program. */
                struct sxn_process_query owner;
                check(target.pid != 0);
                check(sxn_process_query((long)target.pid, &owner) == 0 && streq(owner.name, "nativetest.sxe"));
            }
            if (have_target) {
                int changed = 0;
                check(sxnaudio_control_change(&control, &target, SAVANXP_AUDIOD_STREAM_VOLUME, 25) == 0);
                check(sxnaudio_control_change(&control, &target, SAVANXP_AUDIOD_STREAM_MUTED, 1) == 0);
                for (attempt = 0; attempt < 20 && !changed; ++attempt) {
                    uint32_t row;
                    (void)sxnaudio_write(&stream, frames, 480);
                    check(sxnaudio_control_query(&control, 100 + attempt) == 0);
                    (void)sxn_wait_one(pause, 20);
                    while (sxnaudio_control_read(&control, &snapshot) == 1) {
                        for (row = 0; row < snapshot.count; ++row) {
                            const struct savanxp_audiod_stream_state* state = &snapshot.streams[row];
                            if (state->id == target.id && state->volume == 25 && state->muted == 1 &&
                                state->peak_left == 0 && state->peak_right == 0) changed = 1;
                        }
                    }
                }
                check(changed);
                check(sxnaudio_control_change(&control, &target, SAVANXP_AUDIOD_STREAM_VOLUME, 100) == 0);
                check(sxnaudio_control_change(&control, &target, SAVANXP_AUDIOD_STREAM_MUTED, 0) == 0);
            }
            sxnaudio_control_close(&control);
            check(sxn_log("nativetest: audio control snapshot, gain, mute and meters") == 0);
        }
        /* A full pipe ends a write early instead of blocking or dropping. */
        for (index = 0; index < 16u; index += 1) {
            result = sxnaudio_write(&stream, frames, 480u);
            check(result >= 0 && result <= 480);
        }
    }
    sxnaudio_close(&stream);
    check(sxn_terminate(pid, 0) == 0);
    check(sxn_waitpid(pid, &status) == pid);
    (void)sxn_close(pause);
    check(sxn_log("nativetest: audio: direct and through audiod's port") == 0);
}

static struct sxnaudio_stream* g_capture_test_output;
static struct sxnaudio_capture* g_capture_test_secondary;
static uint64_t g_capture_test_secondary_frames;
static uint32_t g_capture_test_phase;
static uint64_t g_capture_test_last_pump, g_capture_test_max_gap;
static void capture_test_pump(void) {
    int16_t pcm[480*2];
    uint32_t i, due;
    long written;
    if (!g_capture_test_output) return;
    {
        uint64_t now = sxn_clock_ns();
        if (g_capture_test_last_pump && now-g_capture_test_last_pump > g_capture_test_max_gap)
            g_capture_test_max_gap = now-g_capture_test_last_pump;
        g_capture_test_last_pump = now;
    }
    due = sxnaudio_frames_due(g_capture_test_output,30);
    if (due > 480) due = 480;
    for (i = 0; i < due; ++i) pcm[i*2] = pcm[i*2+1] =
        (g_capture_test_phase+i)%109 < 54 ? 3000 : -3000;
    written = sxnaudio_write(g_capture_test_output,pcm,due);
    if (written >= 0) g_capture_test_phase += (uint32_t)written;
    else check(0);
}
static int capture_test_samples(struct sxnaudio_capture* stream, int left, int right, int verify) {
    int16_t pcm[480*2];
    uint32_t total = 0, crossings_left = 0, crossings_right = 0;
    int max_left = 0, max_right = 0;
    int previous_left = 0, previous_right = 0, have_previous = 0, valid = 1;
    uint64_t deadline = sxn_clock_ns()+2000000000ull;
    long pause = sxn_event_create(0);
    const uint32_t target = verify ? 4800 : 9600;
    while (total < target && sxn_clock_ns() < deadline) {
        uint32_t want = target-total, i;
        long got;
        capture_test_pump();
        if (g_capture_test_secondary) {
            int16_t other[2048];
            long extra;
            while ((extra = sxnaudio_capture_read(g_capture_test_secondary,other,1024)) > 0) {
                uint32_t j;
                g_capture_test_secondary_frames += (uint32_t)extra;
                for (j = 0; verify && j < (uint32_t)extra; ++j) {
                    int l = other[j*2], r = other[j*2+1];
                    int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
                    if (al < left-2 || al > left+2 || ar < right-2 || ar > right+2) valid = 0;
                }
            }
            if (extra < 0) { check(0); (void)sxn_close(pause); return 0; }
        }
        if (want > 137) want = 137; /* exercises buffered partial-period reads */
        got = sxnaudio_capture_read(stream,pcm,want);
        if (got < 0) { check(0); (void)sxn_close(pause); return 0; }
        if (!got) { (void)sxn_wait_one(pause,2); continue; }
        for (i = 0; i < (uint32_t)got; ++i) {
            int l = pcm[i*2], r = pcm[i*2+1];
            int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
            if (al > max_left) max_left = al;
            if (ar > max_right) max_right = ar;
            if (verify && (al < left-2 || al > left+2 || ar < right-2 || ar > right+2)) valid = 0;
            if (have_previous && previous_left <= 0 && l > 0) ++crossings_left;
            if (have_previous && previous_right <= 0 && r > 0) ++crossings_right;
            previous_left = l; previous_right = r; have_previous = 1;
        }
        total += (uint32_t)got;
    }
    (void)sxn_close(pause);
    check(total == target);
    if (verify) {
        char diagnostic[160];
        (void)snprintf(diagnostic,sizeof(diagnostic),"nativetest: capture expected=%d/%d peak=%d/%d crossings=%u/%u frames=%u",
            left,right,max_left,max_right,crossings_left,crossings_right,total);
        (void)sxn_log(diagnostic);
        check(valid);
        if (left && right) check(crossings_left >= 39 && crossings_left <= 41 &&
                                 crossings_right >= 59 && crossings_right <= 61);
        else check(!crossings_left && !crossings_right);
    }
    return total == target && valid;
}
static void audio_busy_child(int capture) {
    long fd = sxn_open_device("audio0",capture ? SXN_DEVICE_READ : SXN_DEVICE_WRITE);
    int16_t pcm[2] = {1000,1000};
    long result = fd < 0 ? fd : capture ? sxn_device_control(fd,AUDIO_IOC_CAPTURE_START,0) : sxn_write(fd,pcm,sizeof(pcm));
    if (fd >= 0) (void)sxn_close(fd);
    sxn_exit(result == -SAVANXP_EBUSY ? 0 : 1);
}
static void capture_test_contender(int capture) {
    const char* argv[] = {"/bin/nativetest.sxe",capture ? "audio-capture-busy" : "audio-writer-busy",0};
    int status = -1;
    long pid = sxn_spawn(argv[0],(char* const*)argv,2);
    check(pid > 0);
    if (pid > 0) check(sxn_waitpid(pid,&status) == pid && status == 0);
}
static void capture_test_protocol(void) {
    int32_t pipe[2];
    struct sxnaudio_capture stream = {0};
    struct savanxp_audiod_record record = {0};
    struct savanxp_audiod_capture_pcm* header = (struct savanxp_audiod_capture_pcm*)record.payload;
    int16_t* data = (int16_t*)(record.payload+sizeof(*header));
    int16_t out[6];
    check(sxn_pipe_create(pipe) == 0);
    check(sxn_set_nonblocking(pipe[0],1) == 0);
    stream.mode = SXNAUDIO_MODE_DAEMON; stream.from_daemon = pipe[0];
    record.magic = SAVANXP_AUDIOD_RECORD_MAGIC; record.length = sizeof(*header)+8;
    header->magic = SAVANXP_AUDIOD_CONTROL_MAGIC; header->version = SAVANXP_AUDIOD_CONTROL_VERSION;
    header->kind = SAVANXP_AUDIOD_CAPTURE_PCM; header->frames = 2;
    data[0] = 100; data[1] = -200; data[2] = 300; data[3] = -400;
    check(sxn_write(pipe[1],&record,sizeof(record)) == sizeof(record));
    check(sxnaudio_capture_read(&stream,out,1) == 1 && out[0] == 100 && out[1] == -200);
    check(sxnaudio_capture_read(&stream,out,1) == 1 && out[0] == 300 && out[1] == -400);
    header->frame_index = 5;
    check(sxn_write(pipe[1],&record,sizeof(record)) == sizeof(record));
    check(sxnaudio_capture_read(&stream,out,2) == 2 && stream.dropped_frames == 3);
    header->frame_index = 1;
    check(sxn_write(pipe[1],&record,sizeof(record)) == sizeof(record));
    check(sxnaudio_capture_read(&stream,out,2) == -SAVANXP_EIO);
    stream.error = 0; /* Each malformed record must be parsed independently. */
    header->frame_index = UINT64_MAX;
    check(sxn_write(pipe[1],&record,sizeof(record)) == sizeof(record));
    check(sxnaudio_capture_read(&stream,out,2) == -SAVANXP_EIO);
    stream.error = 0;
    header->frame_index = 7; record.length = sizeof(*header);
    check(sxn_write(pipe[1],&record,sizeof(record)) == sizeof(record));
    check(sxnaudio_capture_read(&stream,out,2) == -SAVANXP_EIO);
    stream.error = 0;
    header->frame_index = 7; record.length = sizeof(*header)+8;
    check(sxn_write(pipe[1],&record,sizeof(record)) == sizeof(record));
    {
        struct savanxp_audiod_capture_reply* error = (struct savanxp_audiod_capture_reply*)record.payload;
        header->kind = SAVANXP_AUDIOD_CAPTURE_REPLY;
        record.length = sizeof(*error); error->request_id = 0;
        error->result = -SAVANXP_EAGAIN; error->reserved = 0;
        check(sxn_write(pipe[1],&record,sizeof(record)) == sizeof(record));
        check(sxnaudio_capture_read(&stream,out,3) == 2);
        check(sxnaudio_capture_read(&stream,out,1) == -SAVANXP_EAGAIN);
        check(sxnaudio_capture_read(&stream,out,1) == -SAVANXP_EAGAIN);
    }
    stream.error = 0;
    (void)sxn_close(pipe[1]);
    check(sxnaudio_capture_read(&stream,out,2) == -SAVANXP_EIO);
    (void)sxn_close(pipe[0]);
    check(sxn_log("nativetest: capture framing, partial reads, loss indices and malformed/EOF replies") == 0);
}

static void test_capture(void) {
    struct sxnaudio_capture input;
    struct sxnaudio_stream output;
    struct savanxp_audio_capture_state state;
    long control = sxn_open_device("audio0",SXN_DEVICE_READ|SXN_DEVICE_WRITE);
    long result;
    capture_test_protocol();
    check(control >= 0);
    if (control < 0) return;
    result = sxnaudio_capture_open(&input);
    check(result == 0); /* The fixture scenario must fail, never skip capture. */
    if (result < 0) { (void)sxn_close(control); return; }
    check(input.mode == SXNAUDIO_MODE_DIRECT && input.rate_hz == 48000);
    check(sxnaudio_capture_volume(input.device,50) == -SAVANXP_EACCES);
    check(sxnaudio_capture_volume(control,101) == -SAVANXP_EINVAL);
    check(sxnaudio_capture_volume(control,100) == 0 && sxnaudio_capture_muted(control,0) == 0);
    check(sxnaudio_master_volume(control,100) == 0 && sxnaudio_master_muted(control,0) == 0);
    check(sxnaudio_open(&output,"Duplex test") == 0 && output.mode == SXNAUDIO_MODE_DIRECT);
    g_capture_test_output = &output; g_capture_test_phase = 0;
    capture_test_pump();
    capture_test_contender(1);
    check(capture_test_samples(&input,0,0,0));
    check(capture_test_samples(&input,12000,6000,1));
    check(sxnaudio_capture_state(control,&state) == 0 && state.active && !state.muted && state.volume == 100 &&
          state.peak_left >= 11998 && state.peak_left <= 12002 && state.peak_right >= 5998 && state.peak_right <= 6002);
    check(sxnaudio_capture_volume(control,50) == 0);
    check(capture_test_samples(&input,0,0,0));
    check(capture_test_samples(&input,6000,3000,1));
    check(sxnaudio_capture_muted(control,1) == 0);
    check(capture_test_samples(&input,0,0,0));
    check(capture_test_samples(&input,0,0,1));
    check(sxnaudio_capture_state(control,&state) == 0 && state.muted && state.volume == 50 && !state.peak_left && !state.peak_right);
    check(sxnaudio_capture_muted(control,0) == 0);
    check(capture_test_samples(&input,0,0,0));
    check(capture_test_samples(&input,6000,3000,1));
    check(sxnaudio_capture_volume(control,100) == 0);
    {
        char diagnostic[160];
        (void)snprintf(diagnostic,sizeof(diagnostic),"nativetest: duplex sent=%llu source=%u elapsed=%llu max-pump-gap-us=%llu",
            (unsigned long long)output.frames_sent,g_capture_test_phase,
            (unsigned long long)((sxn_clock_ns()-output.started_ns)*48000/1000000000),
            (unsigned long long)(g_capture_test_max_gap/1000));
        (void)sxn_log(diagnostic);
    }
    g_capture_test_output = 0;
    sxnaudio_close(&output);
    check(sxnaudio_capture_state(control,&state) == 0 && state.active);
    check(capture_test_samples(&input,0,0,0));
    check(capture_test_samples(&input,12000,6000,1));
    check(sxnaudio_open(&output,"Duplex test") == 0);
    { int16_t pcm[2] = {1000,1000}; check(sxnaudio_write(&output,pcm,1) == 1); }
    sxnaudio_capture_close(&input);
    capture_test_contender(0);
    sxnaudio_close(&output);
    check(sxnaudio_capture_state(control,&state) == 0 && !state.active);
    {
        struct sxnaudio_capture second;
        char* const argv[] = {(char*)"/system/audiod.sxe",(char*)"--no-preferences",0};
        long daemon = sxn_spawn(argv[0],argv,2);
        long pause = sxn_event_create(0);
        int attempt, status = -1;
        check(daemon > 0);
        for (attempt = 0; attempt < 100; ++attempt) {
            int32_t handles[2];
            if (sxn_port_connect(SAVANXP_AUDIOD_PORT_NAME,handles) == 0) {
                (void)sxn_close(handles[0]); (void)sxn_close(handles[1]); break;
            }
            (void)sxn_wait_one(pause,10);
        }
        check(attempt < 100);
        check(sxnaudio_capture_open(&input) == 0 && input.mode == SXNAUDIO_MODE_DAEMON);
        check(sxnaudio_capture_open(&second) == 0 && second.mode == SXNAUDIO_MODE_DAEMON);
        check(sxnaudio_open(&output,"Duplex test") == 0 && output.mode == SXNAUDIO_MODE_DAEMON);
        check(sxnaudio_capture_volume(control,100) == 0 && sxnaudio_capture_muted(control,0) == 0);
        g_capture_test_output = &output; g_capture_test_phase = 0;
        g_capture_test_last_pump = g_capture_test_max_gap = 0;
        // A slow subscriber must neither stall the input nor conceal its loss.
        g_capture_test_secondary = 0;
        check(capture_test_samples(&input,0,0,0));
        g_capture_test_secondary = &second; g_capture_test_secondary_frames = 0;
        check(capture_test_samples(&input,0,0,0));
        check(capture_test_samples(&input,12000,6000,1));
        check(!input.pending && !input.dropped_frames && second.dropped_frames > 0 && g_capture_test_secondary_frames > 0);
        capture_test_contender(1);
        check(sxnaudio_capture_volume(control,50) == 0);
        check(capture_test_samples(&input,0,0,0)); check(capture_test_samples(&input,6000,3000,1));
        check(sxnaudio_capture_muted(control,1) == 0);
        check(capture_test_samples(&input,0,0,0)); check(capture_test_samples(&input,0,0,1));
        check(sxnaudio_capture_muted(control,0) == 0);
        check(capture_test_samples(&input,0,0,0)); check(capture_test_samples(&input,6000,3000,1));
        check(!input.dropped_frames);
        g_capture_test_secondary = 0;
        sxnaudio_capture_close(&input);
        check(capture_test_samples(&second,0,0,0)); check(capture_test_samples(&second,6000,3000,1));
        check(sxnaudio_capture_state(control,&state) == 0 && state.active);
        sxnaudio_capture_close(&second);
        for (attempt = 0; attempt < 100; ++attempt) {
            capture_test_pump();
            if (sxnaudio_capture_state(control,&state) == 0 && !state.active) break;
            (void)sxn_wait_one(pause,10);
        }
        check(attempt < 100);
        g_capture_test_output = 0; sxnaudio_close(&output);
        check(sxnaudio_capture_volume(control,100) == 0);
        check(sxn_terminate(daemon,0) == 0);
        check(sxn_waitpid(daemon,&status) == daemon && status == 0);
        (void)sxn_close(pause);
        check(sxn_log("nativetest: daemon capture fanout, counted loss, independent readers and duplex") == 0);
    }
    (void)sxn_close(control);
    check(sxn_log("nativetest: exact capture PCM, independent input gain/mute, duplex and close ownership") == 0);
}

static uint64_t audio_selected(long control, uint32_t direction) {
    struct savanxp_audio_endpoint e;
    uint64_t id = 0;
    uint32_t i;
    for (i = 0; sxnaudio_endpoint_get(control,i,&e) == 0; ++i) {
        if ((e.flags&(direction|SAVANXP_AUDIO_SELECTED)) != (direction|SAVANXP_AUDIO_SELECTED)) continue;
        check(!id); id = e.id;
    }
    return id;
}
static long audio_select_direct(long control, uint64_t id, uint32_t direction) {
    struct savanxp_audio_endpoint_selection selection = {id,direction,0};
    return sxn_device_control(control,AUDIO_IOC_SELECT_ENDPOINT,(unsigned long)(uintptr_t)&selection);
}
static int audio_select_remote(struct sxnaudio_control* control, uint64_t id, uint32_t direction, uint32_t request) {
    struct savanxp_audiod_snapshot snapshot;
    struct savanxp_audiod_endpoint_reply reply;
    struct savanxp_audiod_jack_policy_reply policy;
    long pause = sxn_event_create(0);
    uint64_t deadline = sxn_clock_ns()+1000000000ull;
    int done = 0;
    check(sxnaudio_endpoint_select(control,request,id,direction) == 0);
    while (!done && sxn_clock_ns() < deadline) {
        long result;
        capture_test_pump();
        result = sxnaudio_control_receive_ex(control,&snapshot,&reply,&policy);
        if (result == 2 && reply.request_id == request) {
            check(reply.result == 0 && reply.endpoint_id == id && reply.direction == direction); done = 1;
        } else if (result < 0) { check(0); break; }
        (void)sxn_wait_one(pause,2);
    }
    (void)sxn_close(pause); check(done); return done;
}
static void audio_device_samples(struct sxnaudio_capture* input, int left, int right, unsigned left_hz, unsigned right_hz) {
    int16_t samples[274];
    uint32_t total = 0, crossings[2] = {0,0};
    int previous[2] = {0,0}, valid = 1;
    uint64_t deadline = sxn_clock_ns()+4000000000ull;
    long pause = sxn_event_create(0);
    while (total < 96000 && sxn_clock_ns() < deadline) {
        uint32_t want = 96000-total, i;
        long got;
        capture_test_pump();
        if (want > 137) want = 137;
        got = sxnaudio_capture_read(input,samples,want);
        if (got < 0) { check(0); break; }
        if (!got) { (void)sxn_wait_one(pause,2); continue; }
        for (i = 0; i < (uint32_t)got; ++i) {
            unsigned channel;
            for (channel = 0; channel < 2; ++channel) {
                int sample = samples[i*2+channel], magnitude = sample < 0 ? -sample : sample;
                int expected = channel ? right : left;
                if (magnitude < expected-2 || magnitude > expected+2) valid = 0;
                if (total+i && previous[channel] <= 0 && sample > 0) ++crossings[channel];
                previous[channel] = sample;
            }
        }
        total += (uint32_t)got;
    }
    (void)sxn_close(pause);
    {
        char diagnostic[160];
        (void)snprintf(diagnostic,sizeof(diagnostic),"nativetest: device input expected=%d/%d %u/%uHz observed=%u/%u frames=%u valid=%d",
            left,right,left_hz,right_hz,crossings[0],crossings[1],total,valid);
        (void)sxn_log(diagnostic);
    }
    check(total == 96000 && valid);
    check(crossings[0]+1 >= left_hz*2 && crossings[0] <= left_hz*2+1 &&
          crossings[1]+1 >= right_hz*2 && crossings[1] <= right_hz*2+1);
}
static void test_audio_devices(void) {
    struct savanxp_audio_endpoint e;
    uint64_t outputs[3] = {0}, inputs[3] = {0}, devices[3] = {0};
    unsigned count = 0, i, j, have_ac97 = 0, have_virtio = 0;
    long control = sxn_open_device("audio0",SXN_DEVICE_READ|SXN_DEVICE_WRITE);
    struct sxnaudio_stream output;
    struct sxnaudio_capture input;
    check(control >= 0);
    if (control < 0) return;
    for (i = 0; sxnaudio_endpoint_get(control,i,&e) == 0; ++i) {
        if (e.backend == SAVANXP_AUDIO_BACKEND_AC97) ++have_ac97;
        if (e.backend == SAVANXP_AUDIO_BACKEND_VIRTIO) ++have_virtio;
        if (e.backend != SAVANXP_AUDIO_BACKEND_HDA) continue;
        for (j = 0; j < count && devices[j] != e.device_id; ++j) {}
        if (j == count) { check(count < 3); if (count == 3) break; devices[count++] = e.device_id; }
        if (e.flags&SAVANXP_AUDIO_PLAYBACK) outputs[j] = e.id;
        if (e.flags&SAVANXP_AUDIO_CAPTURE) inputs[j] = e.id;
    }
    check(count == 3 && have_ac97 == 1 && have_virtio == 2);
    if (count != 3) { (void)sxn_close(control); return; }
    check((devices[0]>>16) == (devices[1]>>16) && ((devices[1]>>8)&255) == 2 && (devices[0]>>16) != (devices[2]>>16));
    for (i = 0; i < count; ++i) check(outputs[i] && inputs[i]);
    check(audio_select_direct(control,outputs[0],SAVANXP_AUDIO_PLAYBACK) == 0);
    check(audio_select_direct(control,inputs[1],SAVANXP_AUDIO_CAPTURE) == 0);
    check(sxnaudio_master_volume(control,100) == 0 && sxnaudio_master_muted(control,0) == 0);
    check(sxnaudio_capture_volume(control,100) == 0 && sxnaudio_capture_muted(control,0) == 0);
    check(sxnaudio_open(&output,"Device isolation test") == 0 && output.mode == SXNAUDIO_MODE_DIRECT);
    check(sxnaudio_capture_open(&input) == 0 && input.mode == SXNAUDIO_MODE_DIRECT);
    g_capture_test_output = &output; g_capture_test_phase = 0;
    check(capture_test_samples(&input,0,0,0));
    audio_device_samples(&input,8000,4000,500,1000);
    check(audio_selected(control,SAVANXP_AUDIO_PLAYBACK) == outputs[0] && audio_selected(control,SAVANXP_AUDIO_CAPTURE) == inputs[1]);
    check(audio_select_direct(control,outputs[1],SAVANXP_AUDIO_PLAYBACK) == 0);
    audio_device_samples(&input,8000,4000,500,1000);
    check(audio_select_direct(control,outputs[2],SAVANXP_AUDIO_PLAYBACK) == 0);
    audio_device_samples(&input,8000,4000,500,1000);
    check(audio_select_direct(control,inputs[2],SAVANXP_AUDIO_CAPTURE) == 0);
    sxnaudio_capture_close(&input);
    check(sxnaudio_capture_open(&input) == 0);
    check(capture_test_samples(&input,0,0,0));
    audio_device_samples(&input,10000,2000,300,750);
    check(audio_select_direct(control,0xdeadbeef,SAVANXP_AUDIO_CAPTURE) == -SAVANXP_ENOENT);
    check(audio_selected(control,SAVANXP_AUDIO_CAPTURE) == inputs[2] && audio_selected(control,SAVANXP_AUDIO_PLAYBACK) == outputs[2]);
    audio_device_samples(&input,10000,2000,300,750);
    check(audio_select_direct(control,inputs[0],SAVANXP_AUDIO_CAPTURE) == 0);
    sxnaudio_capture_close(&input);
    check(sxnaudio_capture_open(&input) == 0);
    check(capture_test_samples(&input,0,0,0));
    audio_device_samples(&input,12000,6000,400,600);
    sxnaudio_capture_close(&input);
    g_capture_test_output = 0; sxnaudio_close(&output);
    {
        char* const argv[] = {(char*)"/system/audiod.sxe",(char*)"--no-preferences",0};
        long daemon = sxn_spawn(argv[0],argv,2), pause = sxn_event_create(0);
        struct sxnaudio_control remote = {-1,-1};
        int attempt, status = -1;
        long result = 0;
        check(daemon > 0);
        for (attempt = 0; attempt < 100 && sxnaudio_control_open(&remote) < 0; ++attempt)
            (void)sxn_wait_one(pause,10);
        check(attempt < 100);
        check(sxnaudio_open(&output,"Device isolation test") == 0 && output.mode == SXNAUDIO_MODE_DAEMON);
        check(sxnaudio_capture_open(&input) == 0 && input.mode == SXNAUDIO_MODE_DAEMON);
        g_capture_test_output = &output; g_capture_test_phase = 0;
        check(capture_test_samples(&input,0,0,0));
        audio_device_samples(&input,12000,6000,400,600);
        (void)audio_select_remote(&remote,inputs[1],SAVANXP_AUDIO_CAPTURE,2000);
        for (attempt = 0; attempt < 500 && result >= 0; ++attempt) {
            int16_t samples[274];
            capture_test_pump(); result = sxnaudio_capture_read(&input,samples,137);
            if (!result) (void)sxn_wait_one(pause,2);
        }
        check(result == -SAVANXP_EAGAIN);
        sxnaudio_capture_close(&input);
        check(sxnaudio_capture_open(&input) == 0);
        check(capture_test_samples(&input,0,0,0));
        audio_device_samples(&input,8000,4000,500,1000);
        check(audio_selected(control,SAVANXP_AUDIO_PLAYBACK) == outputs[2]);
        (void)audio_select_remote(&remote,outputs[0],SAVANXP_AUDIO_PLAYBACK,2001);
        audio_device_samples(&input,8000,4000,500,1000);
        check(!input.dropped_frames && audio_selected(control,SAVANXP_AUDIO_CAPTURE) == inputs[1]);
        sxnaudio_capture_close(&input);
        g_capture_test_output = 0; sxnaudio_close(&output); sxnaudio_control_close(&remote);
        check(sxn_terminate(daemon,0) == 0 && sxn_waitpid(daemon,&status) == daemon && status == 0);
        (void)sxn_close(pause);
        check(sxn_log("nativetest: acknowledged default changes, explicit old-source error, reopened native capture and uninterrupted opposite direction") == 0);
    }
    (void)sxn_close(control);
    check(sxn_log("nativetest: three analog codecs on two controllers, AC97/virtio inventory and independent live defaults") == 0);
}

static long preferences_start_daemon(struct sxnaudio_control* control) {
    char* const argv[] = {(char*)"/system/audiod.sxe",0};
    long pid = sxn_spawn(argv[0],argv,1), pause = sxn_event_create(0);
    unsigned attempt;
    check(pid > 0);
    for (attempt = 0; attempt < 200 && sxnaudio_control_open(control) < 0; ++attempt)
        (void)sxn_wait_one(pause,10);
    check(attempt < 200); (void)sxn_close(pause); return pid;
}
static struct savanxp_audiod_stream_state preferences_stream(struct sxnaudio_control* control, uint32_t id, const char* name) {
    struct savanxp_audiod_stream_state state = {0};
    struct savanxp_audiod_snapshot snapshot;
    struct savanxp_audiod_endpoint_reply endpoint;
    struct savanxp_audiod_jack_policy_reply policy;
    struct savanxp_audiod_preference_reply preferences;
    long pause = sxn_event_create(0);
    uint64_t deadline = sxn_clock_ns()+1000000000ull;
    check(sxnaudio_control_query(control,id) == 0);
    while (!state.id && sxn_clock_ns() < deadline) {
        long result;
        uint32_t i;
        capture_test_pump();
        result = sxnaudio_control_receive_full(control,&snapshot,&endpoint,&policy,&preferences);
        if (result == 1 && snapshot.request_id == id) {
            for (i = 0; i < snapshot.count; ++i) if (streq(snapshot.streams[i].name,name)) state = snapshot.streams[i];
            if (state.id) break;
            // DECLARE arrives on another connection. Wait for registration
            // rather than imposing ordering between the two client pipes.
            check(sxnaudio_control_query(control,id) == 0);
        }
        if (result < 0) { check(0); break; }
        (void)sxn_wait_one(pause,2);
    }
    check(state.id != 0); (void)sxn_close(pause); return state;
}
static void preferences_flush(struct sxnaudio_control* control, uint32_t id) {
    struct savanxp_audiod_snapshot snapshot;
    struct savanxp_audiod_endpoint_reply endpoint;
    struct savanxp_audiod_jack_policy_reply policy;
    struct savanxp_audiod_preference_reply preferences;
    long pause = sxn_event_create(0);
    /* Two files and three syncs: how long that takes is the host's disk. The
     * test asserts that the flush completes and what it saved; the limit only
     * ends a hang, and the time goes to the log. */
    const uint64_t start = sxn_clock_ns();
    const uint64_t deadline = start+60000000000ull;
    int done = 0;
    check(sxnaudio_preferences_flush(control,id) == 0);
    while (!done && sxn_clock_ns() < deadline) {
        long result;
        capture_test_pump();
        result = sxnaudio_control_receive_full(control,&snapshot,&endpoint,&policy,&preferences);
        if (result == 4 && preferences.request_id == id) {
            char log[128];
            (void)snprintf(log,sizeof(log),"nativetest: preference flush result=%d flags=%u generation=%llu saved=%llu error=%d ms=%u",
                preferences.result,preferences.flags,(unsigned long long)preferences.generation,
                (unsigned long long)preferences.saved_generation,preferences.last_error,
                (unsigned)((sxn_clock_ns()-start)/1000000ull));
            (void)sxn_log(log);
            check(!preferences.result && !preferences.last_error &&
                  preferences.flags == SAVANXP_AUDIOD_PREFERENCE_ENABLED && preferences.generation == preferences.saved_generation);
            done = 1;
        } else if (result < 0) { check(0); break; }
        (void)sxn_wait_one(pause,2);
    }
    check(done); (void)sxn_close(pause);
}
static void test_audio_preferences(void) {
    const char* role = "Preference restore test";
    char* const source_argv[] = {(char*)"/bin/nativetest.sxe",(char*)"audio-source",(char*)"Preference restore test",0};
    char* const posix_argv[] = {(char*)"/bin/audiotest",(char*)"--stream",0};
    struct sxnaudio_control remote = {-1,-1};
    struct sxnaudio_stream dummy[2];
    struct sxnaudio_capture capture;
    struct savanxp_audiod_stream_state before, after;
    struct savanxp_audiod_stream_state posix_before, posix_after;
    struct savanxp_audio_capture_state input;
    struct savanxp_audio_endpoint endpoint;
    uint64_t outputs[3] = {0}, inputs[3] = {0}, initial_output = 0, initial_input = 0;
    uint32_t i, out = 0, in = 0;
    int status = -1;
    long control = sxn_open_device("audio0",SXN_DEVICE_READ|SXN_DEVICE_WRITE), daemon, source, posix_source;
    check(control >= 0); if (control < 0) return;
    for (i = 0; sxnaudio_endpoint_get(control,i,&endpoint) == 0; ++i) {
        if (endpoint.flags&SAVANXP_AUDIO_SELECTED) {
            if (endpoint.flags&SAVANXP_AUDIO_PLAYBACK) initial_output = endpoint.id;
            if (endpoint.flags&SAVANXP_AUDIO_CAPTURE) initial_input = endpoint.id;
        }
        if (endpoint.backend != SAVANXP_AUDIO_BACKEND_HDA) continue;
        if ((endpoint.flags&SAVANXP_AUDIO_PLAYBACK) && out < 3) outputs[out++] = endpoint.id;
        if ((endpoint.flags&SAVANXP_AUDIO_CAPTURE) && in < 3) inputs[in++] = endpoint.id;
    }
    check(out == 3 && in == 3 && initial_output && initial_input);
    if (out != 3 || in != 3) { (void)sxn_close(control); return; }
    daemon = preferences_start_daemon(&remote);
    source = sxn_spawn(source_argv[0],source_argv,3); check(source > 0);
    before = preferences_stream(&remote,3000,role);
    posix_source = sxn_spawn(posix_argv[0],posix_argv,2); check(posix_source > 0);
    posix_before = preferences_stream(&remote,3010,"audiotest");
    check(posix_before.port >= SAVANXP_AUDIOD_NATIVE_FIRST_PORT &&
          posix_before.port < SAVANXP_AUDIOD_NATIVE_FIRST_PORT+SAVANXP_AUDIOD_NATIVE_SLOTS);
    check(sxnaudio_control_change(&remote,&posix_before,SAVANXP_AUDIOD_STREAM_VOLUME,37) == 0);
    check(sxnaudio_control_change(&remote,&posix_before,SAVANXP_AUDIOD_STREAM_MUTED,1) == 0);
    check(before.volume == 100 && !before.muted);
    check(sxnaudio_control_change(&remote,&before,SAVANXP_AUDIOD_STREAM_VOLUME,43) == 0);
    check(sxnaudio_control_change(&remote,&before,SAVANXP_AUDIOD_STREAM_MUTED,1) == 0);
    (void)audio_select_remote(&remote,outputs[1],SAVANXP_AUDIO_PLAYBACK,3001);
    (void)audio_select_remote(&remote,inputs[2],SAVANXP_AUDIO_CAPTURE,3002);
    check(sxnaudio_master_volume(control,62) == 0 && sxnaudio_master_muted(control,1) == 0);
    check(sxnaudio_capture_volume(control,50) == 0 && sxnaudio_capture_muted(control,1) == 0);
    preferences_flush(&remote,3003);
    check(sxn_terminate(posix_source,0) == 0 && sxn_waitpid(posix_source,&status) == posix_source && !status);
    check(sxn_terminate(source,0) == 0 && sxn_waitpid(source,&status) == source && !status);
    sxnaudio_control_close(&remote);
    check(sxn_terminate(daemon,0) == 0 && sxn_waitpid(daemon,&status) == daemon && !status);
    check(sxnaudio_master_volume(control,100) == 0 && sxnaudio_master_muted(control,0) == 0);
    check(sxnaudio_capture_volume(control,100) == 0 && sxnaudio_capture_muted(control,0) == 0);
    check(audio_select_direct(control,initial_output,SAVANXP_AUDIO_PLAYBACK) == 0);
    check(audio_select_direct(control,initial_input,SAVANXP_AUDIO_CAPTURE) == 0);
    daemon = preferences_start_daemon(&remote);
    // Occupy different ports/registration ids before reconnecting the same role.
    sxnaudio_control_close(&remote);
    for (i = 0; i < 2; ++i) {
        int16_t silence[2] = {0,0};
        check(sxnaudio_open(&dummy[i],i ? "Preference warmup B" : "Preference warmup A") == 0);
        check(sxnaudio_write(&dummy[i],silence,1) == 1);
    }
    check(sxnaudio_control_open(&remote) == 0);
    // A dedicated source keeps producing while this process changes controls
    // and waits for recording/flush acknowledgements.
    source = sxn_spawn(source_argv[0],source_argv,3); check(source > 0);
    after = preferences_stream(&remote,3004,role);
    check(after.id != before.id && after.port != before.port && after.volume == 43 && after.muted == 1);
    posix_source = sxn_spawn(posix_argv[0],posix_argv,2); check(posix_source > 0);
    posix_after = preferences_stream(&remote,3011,"audiotest");
    check(posix_after.id != posix_before.id && posix_after.port != posix_before.port &&
          posix_after.volume == 37 && posix_after.muted == 1 &&
          posix_after.port < SAVANXP_AUDIOD_NATIVE_FIRST_PORT+SAVANXP_AUDIOD_NATIVE_SLOTS);
    check(sxn_terminate(posix_source,0) == 0 && sxn_waitpid(posix_source,&status) == posix_source && !status);
    {
        uint32_t volume, muted;
        check(sxnaudio_master_get(control,&volume,&muted) == 0 && volume == 62 && muted == 1);
    }
    check(sxnaudio_capture_state(control,&input) == 0 && input.volume == 50 && input.muted == 1);
    check(audio_selected(control,SAVANXP_AUDIO_PLAYBACK) == outputs[1] && audio_selected(control,SAVANXP_AUDIO_CAPTURE) == inputs[2]);
    for (i = 0; i < 2; ++i) sxnaudio_close(&dummy[i]);
    check(sxnaudio_capture_open(&capture) == 0 && capture.mode == SXNAUDIO_MODE_DAEMON);
    // Complete the capture/DMA startup while output is still muted. The
    // measured continuous interval then covers live capture and autosaves,
    // without including queued silence from process loading/stream setup.
    check(capture_test_samples(&capture,0,0,0));
    check(sxnaudio_control_change(&remote,&after,SAVANXP_AUDIOD_STREAM_MUTED,0) == 0);
    check(sxnaudio_master_volume(control,100) == 0 && sxnaudio_master_muted(control,0) == 0);
    check(capture_test_samples(&capture,0,0,1));
    check(sxnaudio_capture_muted(control,0) == 0);
    check(capture_test_samples(&capture,0,0,0));
    audio_device_samples(&capture,5000,1000,300,750);
    check(!capture.dropped_frames);
    sxnaudio_capture_close(&capture);
    check(sxn_terminate(source,0) == 0 && sxn_waitpid(source,&status) == source && !status);
    preferences_flush(&remote,3005); // A second save must replace existing files.
    sxnaudio_control_close(&remote);
    check(sxn_terminate(daemon,0) == 0 && sxn_waitpid(daemon,&status) == daemon && !status);
    (void)sxn_close(control);
    check(sxn_log("nativetest: durable defaults/master/input/application controls restored with different stream ids and ports") == 0);
}

/* Sustained SUN source for the Sound panel's visual regression. Runs only
 * when explicitly requested; normal nativetest never enters this mode. */
static void audio_source(const char* name) {
    struct sxnaudio_stream stream;
    int16_t frames[2048 * 2];
    uint32_t phase = 0;
    uint64_t started;
    long pause = sxn_event_create(0);
    int amplitude = streq(name,"ToneB") ? 4000 : 12000;
    const uint32_t period = streq(name,"Preference restore test") ? 109 : 120;
    if (period == 109) amplitude = 3000;
    if (sxnaudio_open(&stream,name) < 0) sxn_exit(1);
    started = sxn_clock_ns();
    /* Ten minutes: the scenarios that use it ask the mixer between steps,
     * and a source that stops halfway would leave them nothing to read. */
    while (sxn_clock_ns() - started < 600000000000ull) {
        uint32_t due = sxnaudio_frames_due(&stream,30), i;
        long written;
        // Catch up the requested 30 ms lead in one turn after scheduling
        // delays; limiting each turn to 10 ms can starve a correctly paced
        // mixer while this source keeps sleeping between partial catch-ups.
        if (due > 2048) due = 2048;
        for (i = 0; i < due; ++i) {
            int16_t value = (phase + i) % period < period/2 ? amplitude : -amplitude;
            frames[i*2] = frames[i*2+1] = value;
        }
        written = sxnaudio_write(&stream,frames,due);
        if (written < 0) break;
        phase += (uint32_t)written;
        (void)sxn_wait_one(pause,5);
    }
    sxnaudio_close(&stream); (void)sxn_close(pause); sxn_exit(0);
}

static int file_bytes_equal(const char *a, const char *b, unsigned count) {
    unsigned i;
    for (i = 0; i < count; ++i) if (a[i] != b[i]) return 0;
    return 1;
}

static int file_names_equal(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static struct sxn_directory_entry g_entry;
static char g_big_file[6000];

/* QUERY_PATH, OPEN/READ_DIRECTORY, CREATE_FILE and FLUSH_FILE: what the
 * file dialog lists and Log Viewer saves with. */
/* Exclusive creation under contention (VFS-D): threads released at once
 * create one name with SXN_CREATE_NEW; exactly one gets a handle, every
 * other -EEXIST, in each round. */
#define SXN_EXCLUSIVE_THREADS 4
#define SXN_EXCLUSIVE_ROUNDS 4
static const char g_exclusive_path[] = "/users/native-exclusive-race";
static volatile uint32_t g_exclusive_go;
static long g_exclusive_results[SXN_EXCLUSIVE_THREADS];

/* Positioned I/O (slice 38): reads and writes at a position leave the
 * handle's own where it was, and threads sharing one handle each read their
 * own part of the file at once. */
#define SXN_AT_THREADS 4
#define SXN_AT_PART 1500
static long g_at_handle;
static char g_at_parts[SXN_AT_THREADS][SXN_AT_PART];
static long g_at_results[SXN_AT_THREADS];

static void at_reader(void* argument) {
    const long index = (long)argument;

    g_at_results[index] = sxn_read_at(g_at_handle, g_at_parts[index], SXN_AT_PART, (uint64_t)(index * SXN_AT_PART));
    sxn_thread_exit(0);
}

static void check_positioned_io(void) {
    static const char path[] = "/users/native-at-test";
    int32_t handles[SXN_AT_THREADS];
    int32_t pipe[2];
    char small[8];
    long handle;
    long index;

    handle = sxn_create_file(path, SXN_CREATE_ALWAYS | SXN_CREATE_READ);
    check(handle >= 0);
    if (handle < 0) {
        return;
    }
    check(sxn_write(handle, g_big_file, sizeof(g_big_file)) == (long)sizeof(g_big_file));
    check(sxn_seek_file(handle, 10, SXN_SEEK_START) == 10);
    check(sxn_write_at(handle, "XYZ", 3, 100) == 3);
    check(sxn_read_at(handle, small, 3, 100) == 3 && small[0] == 'X' && small[2] == 'Z');
    check(sxn_read_at(handle, small, 4, 0) == 4 && small[0] == 'a' && small[3] == 'd');
    check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == 10);
    check(sxn_read(handle, small, 1) == 1 && small[0] == g_big_file[10]);
    check(sxn_read_at(handle, small, 8, sizeof(g_big_file) - 2u) == 2);
    check(sxn_read_at(handle, small, 8, sizeof(g_big_file)) == 0);
    check(sxn_read_at(handle, small, 1, 0x8000000000000000ull) == -SAVANXP_EINVAL);
    check(sxn_write_at(handle, g_big_file + 100, 3, 100) == 3);
    check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == 11);
    check(sxn_close(handle) == 0);
    /* On an append handle a positioned write still goes where it asks
     * (sx::AppendHandle::write_at_position), and the file does not grow. */
    handle = sxn_open_file(path, SXN_FILE_WRITE | SXN_FILE_APPEND);
    check(handle >= 0);
    if (handle >= 0) {
        struct sxn_file_info info;

        check(sxn_write_at(handle, "QR", 2, 200) == 2);
        check(sxn_query_file(handle, &info) == 0 && info.size == sizeof(g_big_file));
        check(sxn_write_at(handle, g_big_file + 200, 2, 200) == 2);
        check(sxn_close(handle) == 0);
    }

    g_at_handle = sxn_open_file(path, SXN_FILE_READ);
    check(g_at_handle >= 0);
    check(sxn_write_at(g_at_handle, "no", 2, 0) == -SAVANXP_EBADF);
    for (index = 0; index < SXN_AT_THREADS; ++index) {
        void* stack = thread_stack();

        g_at_results[index] = -1;
        check(stack != 0);
        handles[index] = (int32_t)sxn_thread_create(at_reader, (void*)index, stack, 0);
        check(handles[index] >= 0);
    }
    for (index = 0; index < SXN_AT_THREADS; ++index) {
        if (handles[index] >= 0) {
            check(sxn_wait_one(handles[index], 10000) == 0);
            (void)sxn_close(handles[index]);
        }
        check(g_at_results[index] == SXN_AT_PART &&
              file_bytes_equal(g_at_parts[index], g_big_file + index * SXN_AT_PART, SXN_AT_PART));
    }
    check(sxn_seek_file(g_at_handle, 0, SXN_SEEK_CURRENT) == 0);
    (void)sxn_close(g_at_handle);
    check(sxn_delete_path(path) == 0);

    check(sxn_pipe_create(pipe) == 0);
    check(sxn_read_at(pipe[0], small, 1, 0) == -SAVANXP_ESPIPE);
    check(sxn_write_at(pipe[1], "x", 1, 0) == -SAVANXP_ESPIPE);
    (void)sxn_close(pipe[0]);
    (void)sxn_close(pipe[1]);
}

static void exclusive_creator(void* argument) {
    const long index = (long)argument;

    while (__atomic_load_n(&g_exclusive_go, __ATOMIC_ACQUIRE) == 0u) {
        __asm__ volatile("pause");
    }
    g_exclusive_results[index] = sxn_create_file(g_exclusive_path, SXN_CREATE_NEW);
    sxn_thread_exit(0);
}

static void check_exclusive_race(void) {
    int32_t handles[SXN_EXCLUSIVE_THREADS];
    long round;
    long index;

    for (round = 0; round < SXN_EXCLUSIVE_ROUNDS; ++round) {
        int winners = 0;
        int refused = 0;

        (void)sxn_delete_path(g_exclusive_path);
        __atomic_store_n(&g_exclusive_go, 0u, __ATOMIC_RELEASE);
        for (index = 0; index < SXN_EXCLUSIVE_THREADS; ++index) {
            void* stack = thread_stack();

            g_exclusive_results[index] = 0;
            check(stack != 0);
            handles[index] = (int32_t)sxn_thread_create(exclusive_creator, (void*)index, stack, 0);
            check(handles[index] >= 0);
        }
        __atomic_store_n(&g_exclusive_go, 1u, __ATOMIC_RELEASE);
        for (index = 0; index < SXN_EXCLUSIVE_THREADS; ++index) {
            if (handles[index] >= 0) {
                check(sxn_wait_one(handles[index], 10000) == 0);
                (void)sxn_close(handles[index]);
            }
            if (g_exclusive_results[index] >= 0) {
                ++winners;
                (void)sxn_close(g_exclusive_results[index]);
            } else if (g_exclusive_results[index] == -SAVANXP_EEXIST) {
                ++refused;
            }
        }
        check(winners == 1 && refused == SXN_EXCLUSIVE_THREADS - 1);
    }
    check(sxn_delete_path(g_exclusive_path) == 0);
}

/* Append per write (VFS-D): threads append through handles of their own,
 * opened with SXN_FILE_APPEND, released at once. Every call lands whole at
 * the end: no byte is lost or overwritten, and one call larger than the
 * kernel's 64 KiB write chunk is not split by the others. */
#define SXN_APPEND_THREADS 4
#define SXN_APPEND_WRITES 8
#define SXN_APPEND_RECORD 1000u
#define SXN_APPEND_BIG 70000u
#define SXN_APPEND_TOTAL (SXN_APPEND_THREADS * SXN_APPEND_WRITES * SXN_APPEND_RECORD + SXN_APPEND_BIG)
static const char g_append_path[] = "/users/native-append-race";
static volatile uint32_t g_append_go;
static long g_append_results[SXN_APPEND_THREADS];
static char g_append_records[SXN_APPEND_THREADS][SXN_APPEND_RECORD];
static char g_append_big[SXN_APPEND_BIG];
static char g_append_back[SXN_APPEND_TOTAL + 1];

static void append_writer(void* argument) {
    const long index = (long)argument;
    long handle;
    long result = 0;
    int i;

    while (__atomic_load_n(&g_append_go, __ATOMIC_ACQUIRE) == 0u) {
        __asm__ volatile("pause");
    }
    handle = sxn_open_file(g_append_path, SXN_FILE_WRITE | SXN_FILE_APPEND);
    if (handle < 0) {
        g_append_results[index] = handle;
        sxn_thread_exit(0);
    }
    for (i = 0; i < SXN_APPEND_WRITES && result >= 0; ++i) {
        result = sxn_write(handle, g_append_records[index], SXN_APPEND_RECORD);
        if (result >= 0 && result != (long)SXN_APPEND_RECORD) result = -SAVANXP_EIO;
        if (index == 0 && i == SXN_APPEND_WRITES / 2 && result >= 0) {
            result = sxn_write(handle, g_append_big, SXN_APPEND_BIG);
            if (result >= 0 && result != (long)SXN_APPEND_BIG) result = -SAVANXP_EIO;
        }
    }
    (void)sxn_close(handle);
    g_append_results[index] = result < 0 ? result : 1;
    sxn_thread_exit(0);
}

static void check_append(void) {
    int32_t threads[SXN_APPEND_THREADS];
    int seen[SXN_APPEND_THREADS] = {0};
    int big_seen = 0;
    long handle;
    long index;
    long total = 0;
    long result;
    unsigned long at;
    char byte;

    /* One handle: append is decided at each write, not at open. */
    handle = sxn_create_file(g_append_path, SXN_CREATE_ALWAYS);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_write(handle, "abc", 3) == 3);
        (void)sxn_close(handle);
    }
    check(sxn_open_file(g_append_path, SXN_FILE_APPEND) == -SAVANXP_EINVAL);
    check(sxn_open_file(g_append_path, SXN_FILE_READ | SXN_FILE_APPEND) == -SAVANXP_EINVAL);
    handle = sxn_open_file(g_append_path, SXN_FILE_READ | SXN_FILE_WRITE | SXN_FILE_APPEND);
    check(handle >= 0);
    if (handle >= 0) {
        long other = sxn_open_file(g_append_path, SXN_FILE_WRITE);
        long copy = sxn_duplicate(handle);
        char head[3];

        check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == 0);
        check(sxn_read(handle, head, 3) == 3 && file_bytes_equal(head, "abc", 3));
        check(other >= 0 && sxn_write(other, "XY", 2) == 2);         /* "XYc" */
        check(sxn_seek_file(handle, 0, SXN_SEEK_START) == 0);
        check(sxn_write(handle, "de", 2) == 2);                     /* "XYcde" */
        check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == 5);
        check(other >= 0 && sxn_seek_file(other, 0, SXN_SEEK_END) == 5 && sxn_write(other, "f", 1) == 1);
        check(copy >= 0 && sxn_write(copy, "g", 1) == 1);            /* the duplicate appends too */
        check(sxn_seek_file(handle, 0, SXN_SEEK_START) == 0 && sxn_read(handle, g_append_back, 16) == 7 &&
              file_bytes_equal(g_append_back, "XYcdefg", 7));
        if (copy >= 0) (void)sxn_close(copy);
        if (other >= 0) (void)sxn_close(other);
        (void)sxn_close(handle);
    }

    /* Several writers at once. */
    handle = sxn_create_file(g_append_path, SXN_CREATE_ALWAYS);
    check(handle >= 0);
    if (handle >= 0) (void)sxn_close(handle);
    for (index = 0; index < SXN_APPEND_THREADS; ++index) {
        for (at = 0; at < SXN_APPEND_RECORD; ++at) g_append_records[index][at] = (char)('A' + index);
    }
    for (at = 0; at < SXN_APPEND_BIG; ++at) g_append_big[at] = 'Z';
    __atomic_store_n(&g_append_go, 0u, __ATOMIC_RELEASE);
    for (index = 0; index < SXN_APPEND_THREADS; ++index) {
        void* stack = thread_stack();

        g_append_results[index] = 0;
        check(stack != 0);
        threads[index] = (int32_t)sxn_thread_create(append_writer, (void*)index, stack, 0);
        check(threads[index] >= 0);
    }
    __atomic_store_n(&g_append_go, 1u, __ATOMIC_RELEASE);
    for (index = 0; index < SXN_APPEND_THREADS; ++index) {
        if (threads[index] >= 0) {
            check(sxn_wait_one(threads[index], 30000) == 0);
            (void)sxn_close(threads[index]);
        }
        check(g_append_results[index] == 1);
    }
    handle = sxn_open_file(g_append_path, SXN_FILE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        while (total < (long)sizeof(g_append_back) &&
               (result = sxn_read(handle, g_append_back + total, sizeof(g_append_back) - (unsigned long)total)) > 0)
            total += result;
        (void)sxn_close(handle);
    }
    check(total == (long)SXN_APPEND_TOTAL);
    /* The file is whole runs: a record of one letter or the big write. */
    for (at = 0; total == (long)SXN_APPEND_TOTAL && at < SXN_APPEND_TOTAL;) {
        unsigned long length;
        unsigned long i;

        byte = g_append_back[at];
        if (byte == 'Z') {
            length = SXN_APPEND_BIG;
            ++big_seen;
        } else if (byte >= 'A' && byte < 'A' + SXN_APPEND_THREADS) {
            length = SXN_APPEND_RECORD;
            ++seen[byte - 'A'];
        } else {
            break;
        }
        if (at + length > SXN_APPEND_TOTAL) break;
        for (i = 0; i < length && g_append_back[at + i] == byte; ++i) {
        }
        if (i != length) break;
        at += length;
    }
    check(at == SXN_APPEND_TOTAL && big_seen == 1);
    for (index = 0; index < SXN_APPEND_THREADS; ++index) check(seen[index] == SXN_APPEND_WRITES);
    check(sxn_delete_path(g_append_path) == 0);
}

static void test_file_listing(void) {
    struct sxn_file_info info;
    long handle;
    long result;
    int found = 0;
    int dots = 0;
    unsigned i;

    check(sxn_query_path("/system/native-file-test.txt", &info) == 0);
    check(info.type == SXN_FILE_TYPE_FILE && info.size == 22u);
    check(sxn_query_path("/system", &info) == 0 && info.type == SXN_FILE_TYPE_DIRECTORY && info.size == 0u);
    check(sxn_query_path("/dev/serial", &info) == 0 && info.type == SXN_FILE_TYPE_DEVICE);
    /* /dev/null takes every write whole and reads as the end of the file. */
    check(sxn_query_path("/dev/null", &info) == 0 && info.type == SXN_FILE_TYPE_DEVICE);
    handle = sxn_open_device("null", SXN_DEVICE_READ | SXN_DEVICE_WRITE);
    check(handle >= 0);
    if (handle >= 0) {
        char scratch[4] = {0};
        check(sxn_write(handle, "gone!", 5) == 5);
        check(sxn_read(handle, scratch, sizeof(scratch)) == 0);
        check(sxn_close(handle) == 0);
    }
    check(sxn_query_path("/system/no-such-native-fixture", &info) == -SAVANXP_ENOENT);
    check(sxn_query_path("relative", &info) == -SAVANXP_EINVAL);
    check(sxn_query_path((const char*)1, &info) == -SAVANXP_EINVAL);
    check(sxn_trap(SXN_SYS_QUERY_PATH, (unsigned long)"/system", (unsigned long)&info,
                   SXN_FILE_INFO_V1_SIZE - 1u) == -SAVANXP_EINVAL);
    check(sxn_trap(SXN_SYS_QUERY_PATH, (unsigned long)"/system", 1, sizeof(info)) == -SAVANXP_EINVAL);

    handle = sxn_open_directory("/system");
    check(handle >= 0);
    if (handle >= 0) {
        while ((result = sxn_read_directory(handle, &g_entry)) == 1) {
            if (file_names_equal(g_entry.name, ".") || file_names_equal(g_entry.name, "..")) ++dots;
            if (file_names_equal(g_entry.name, "native-file-test.txt")) {
                found = g_entry.info.type == SXN_FILE_TYPE_FILE && g_entry.info.size == 22u;
            }
        }
        check(result == 0 && found && dots == 0);
        check(sxn_read_directory(handle, &g_entry) == 0);
        check(sxn_trap(SXN_SYS_READ_DIRECTORY, (unsigned long)handle, (unsigned long)&g_entry,
                       SXN_DIRECTORY_ENTRY_V1_SIZE - 1u) == -SAVANXP_EINVAL);
        check(sxn_read(handle, &g_entry, 1) == -SAVANXP_EBADF);
        check(sxn_close(handle) == 0);
    }
    check(sxn_open_directory("/system/native-file-test.txt") == -SAVANXP_ENOTDIR);
    check(sxn_open_directory("/dev/serial") == -SAVANXP_ENOTDIR);
    check(sxn_open_directory("/system/no-such-native-fixture") == -SAVANXP_ENOENT);
    check(sxn_open_directory("relative") == -SAVANXP_EINVAL);
    handle = sxn_open_file("/system/native-file-test.txt", SXN_FILE_READ);
    if (handle >= 0) {
        check(sxn_read_directory(handle, &g_entry) == -SAVANXP_EBADF);
        check(sxn_flush_file(handle) == -SAVANXP_EBADF);
        (void)sxn_close(handle);
    }

    /* Larger than SXN_WRITE_FILE_MAX, written in pieces. */
    for (i = 0; i < sizeof(g_big_file); ++i) g_big_file[i] = (char)('a' + i % 26u);
    handle = sxn_create_file("/users/native-create-test", SXN_CREATE_ALWAYS);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_write(handle, g_big_file, 4000) == 4000);
        check(sxn_write(handle, g_big_file + 4000, sizeof(g_big_file) - 4000) == (long)(sizeof(g_big_file) - 4000));
        check(sxn_read(handle, &g_entry, 1) == -SAVANXP_EBADF);
        check(sxn_flush_file(handle) == 0);
        check(sxn_close(handle) == 0);
    }
    check(sxn_query_path("/users/native-create-test", &info) == 0 && info.size == sizeof(g_big_file));
    handle = sxn_open_file("/users/native-create-test", SXN_FILE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        static char back[sizeof(g_big_file)];
        long total = 0;
        while (total < (long)sizeof(back) && (result = sxn_read(handle, back + total, sizeof(back) - (unsigned long)total)) > 0)
            total += result;
        check(total == (long)sizeof(back) && file_bytes_equal(back, g_big_file, sizeof(back)));
        (void)sxn_close(handle);
    }
    check(sxn_create_file("/users/native-create-test", SXN_CREATE_NEW) == -SAVANXP_EEXIST);
    check(sxn_query_path("/users/native-create-test", &info) == 0 && info.size == sizeof(g_big_file));
    handle = sxn_create_file("/users/native-create-test", SXN_CREATE_ALWAYS);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_write(handle, "abc", 3) == 3);
        check(sxn_close(handle) == 0);
    }
    check(sxn_query_path("/users/native-create-test", &info) == 0 && info.size == 3u);
    check(sxn_create_file("/system", SXN_CREATE_ALWAYS) == -SAVANXP_EISDIR);
    check(sxn_create_file("/dev/serial", SXN_CREATE_ALWAYS) == -SAVANXP_EINVAL);
    check(sxn_create_file("relative", SXN_CREATE_ALWAYS) == -SAVANXP_EINVAL);
    check(sxn_create_file("/users/native-create-test", 0) == -SAVANXP_EINVAL);
    check(sxn_create_file("/users/native-create-test", 3) == -SAVANXP_EINVAL);
    check(sxn_create_file("/no-such-native-parent/file", SXN_CREATE_NEW) == -SAVANXP_ENOENT);
    check(sxn_create_file("/users/native-create-test", SXN_CREATE_EXECUTABLE) == -SAVANXP_EINVAL);
    check(sxn_query_path("/users/native-create-test", &info) == 0 && (info.mode & 0777u) == 0600u);
    /* What Make EXE writes: a new file its owner can run. */
    handle = sxn_create_file("/users/native-create-exe", SXN_CREATE_ALWAYS | SXN_CREATE_EXECUTABLE);
    check(handle >= 0);
    if (handle >= 0) check(sxn_close(handle) == 0);
    check(sxn_query_path("/users/native-create-exe", &info) == 0 && (info.mode & 0777u) == 0700u);
    check_exclusive_race();
    check_append();
    check_positioned_io();

    /* A new folder, and a save made safe by a rename over the old file
     * (what SxBASIC's IDE does on New Project and Save). */
    result = sxn_make_directory("/users/native-dir-test");
    check(result == 0 || result == -SAVANXP_EEXIST);
    check(sxn_query_path("/users/native-dir-test", &info) == 0 && info.type == SXN_FILE_TYPE_DIRECTORY &&
          (info.mode & 0777u) == 0700u);
    check(sxn_make_directory("/users/native-dir-test") == -SAVANXP_EEXIST);
    check(sxn_make_directory("relative") == -SAVANXP_EINVAL);
    check(sxn_make_directory("/no-such-native-parent/dir") == -SAVANXP_ENOENT);
    check(sxn_write_file("/users/native-dir-test/old", "old file", 8) == 0);
    check(sxn_write_file("/users/native-dir-test/new.tmp", "new", 3) == 0);
    check(sxn_rename_noreplace("/users/native-dir-test/new.tmp", "/users/native-dir-test/old") == -SAVANXP_EEXIST);
    check(sxn_query_path("/users/native-dir-test/old", &info) == 0 && info.size == 8u);
    check(sxn_query_path("/users/native-dir-test/new.tmp", &info) == 0 && info.size == 3u);
    check(sxn_rename_noreplace("/users/native-dir-test/new.tmp", "/users/native-dir-test/free") == 0);
    check(sxn_rename_noreplace("/users/native-dir-test/free", "/users/native-dir-test/new.tmp") == 0);
    check(sxn_rename_path("/users/native-dir-test/new.tmp", "/users/native-dir-test/old") == 0);
    check(sxn_query_path("/users/native-dir-test/old", &info) == 0 && info.size == 3u);
    check(sxn_query_path("/users/native-dir-test/new.tmp", &info) == -SAVANXP_ENOENT);
    check(sxn_rename_path("/users/native-dir-test/new.tmp", "/users/native-dir-test/x") == -SAVANXP_ENOENT);
    check(sxn_rename_path("old", "/users/native-dir-test/x") == -SAVANXP_EINVAL);
    check(sxn_rename_path("/users/native-dir-test/old", "/users/native-dir-test") != 0);
    /* Deleting: a file goes, durably; a directory, a missing file and a
     * relative path do not. */
    check(sxn_write_file("/users/native-dir-test/gone", "x", 1) == 0);
    check(sxn_delete_path("/users/native-dir-test/gone") == 0);
    check(sxn_query_path("/users/native-dir-test/gone", &info) == -SAVANXP_ENOENT);
    check(sxn_delete_path("/users/native-dir-test/gone") == -SAVANXP_ENOENT);
    check(sxn_delete_path("/users/native-dir-test") == -SAVANXP_EISDIR);
    check(sxn_query_path("/users/native-dir-test", &info) == 0 && info.type == SXN_FILE_TYPE_DIRECTORY);
    check(sxn_delete_path("gone") == -SAVANXP_EINVAL);
    /* Giving a file away (SET_OWNER), what audiod does with the person's
     * saved preferences: both ids, then one kept; a relative path and a
     * missing file are refused. The user is refused in file-user. */
    check(sxn_set_owner("/users/native-dir-test/old", 1000u, 1000u) == 0);
    check(sxn_query_path("/users/native-dir-test/old", &info) == 0 && info.uid == 1000u && info.gid == 1000u);
    check(sxn_set_owner("/users/native-dir-test/old", 1001u, SXN_KEEP_ID) == 0);
    check(sxn_query_path("/users/native-dir-test/old", &info) == 0 && info.uid == 1001u && info.gid == 1000u);
    check(sxn_set_owner("/users/native-dir-test/old", 0u, 0u) == 0);
    check(sxn_set_owner("old", 0u, 0u) == -SAVANXP_EINVAL);
    check(sxn_set_owner("/users/native-dir-test/missing", 0u, 0u) == -SAVANXP_ENOENT);
}

/* Positions, sizes and directories (SEEK_FILE, SET_FILE_SIZE, QUERY_FILE,
 * DELETE_DIRECTORY, and OPEN_FILE/CREATE_FILE for reading and writing): what
 * winhost's CreateFile, SetFilePointer, SetEndOfFile, GetFileSize and
 * RemoveDirectory stand on. */
static void test_file_positions(void) {
    struct sxn_file_info info;
    char back[16];
    long handle;
    long result;

    handle = sxn_create_file("/users/native-seek-test", SXN_CREATE_ALWAYS | SXN_CREATE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_write(handle, "hello world", 11) == 11);
        check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == 11);
        check(sxn_seek_file(handle, 6, SXN_SEEK_START) == 6);
        check(sxn_read(handle, back, 5) == 5 && file_bytes_equal(back, "world", 5));
        check(sxn_read(handle, back, 5) == 0);
        check(sxn_seek_file(handle, -5, SXN_SEEK_END) == 6);
        check(sxn_write(handle, "WORLD", 5) == 5);
        check(sxn_seek_file(handle, -1, SXN_SEEK_START) == -SAVANXP_EINVAL);
        check(sxn_seek_file(handle, 0, 3) == -SAVANXP_EINVAL);
        check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == 11);
        /* Past the end: the gap a write leaves reads as zeros. */
        check(sxn_seek_file(handle, 20, SXN_SEEK_START) == 20);
        check(sxn_write(handle, "!", 1) == 1);
        check(sxn_query_file(handle, &info) == 0 && info.type == SXN_FILE_TYPE_FILE && info.size == 21u);
        check(sxn_seek_file(handle, 11, SXN_SEEK_START) == 11);
        check(sxn_read(handle, back, 10) == 10 && back[0] == 0 && back[8] == 0 && back[9] == '!');
        /* Growing and cutting leave the position where it was. */
        check(sxn_set_file_size(handle, 100) == 0);
        check(sxn_query_file(handle, &info) == 0 && info.size == 100u);
        check(sxn_set_file_size(handle, 4) == 0);
        check(sxn_query_file(handle, &info) == 0 && info.size == 4u);
        check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == 21);
        /* 64-bit positions (VFS-A step 2): past the signed 32-bit range they
         * round-trip, up to what the root's format stores (SxFS v2: 4 GiB - 1;
         * v3: 16 TiB); past it a seek is -EINVAL, a size -EFBIG and a write
         * -EFBIG, never narrowed. */
        {
            const long limit = root_is_sxfs3() ? (long)(1ull << 44) : 0xffffffffL;
            check(sxn_seek_file(handle, 0xC0000000L, SXN_SEEK_START) == 0xC0000000L);
            check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == 0xC0000000L);
            check(sxn_seek_file(handle, limit - 0xC0000000L, SXN_SEEK_CURRENT) == limit);
            check(sxn_seek_file(handle, 1, SXN_SEEK_CURRENT) == -SAVANXP_EINVAL);
            check(sxn_seek_file(handle, limit + 1, SXN_SEEK_START) == -SAVANXP_EINVAL);
            check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == limit);
            check(sxn_write(handle, "x", 1) == -SAVANXP_EFBIG);
            check(sxn_set_file_size(handle, (uint64_t)limit + 1u) == -SAVANXP_EFBIG);
        }
        check(sxn_query_file(handle, &info) == 0 && info.size == 4u);
        check(sxn_seek_file(handle, 21, SXN_SEEK_START) == 21);
        check(sxn_trap(SXN_SYS_QUERY_FILE, (unsigned long)handle, (unsigned long)&info,
                       SXN_FILE_INFO_V1_SIZE - 1u) == -SAVANXP_EINVAL);
        /* QUERY_VOLUME: SxFS keeps each file's owner and bits (FAT, which
         * does not, is checked on /boot with the storage calls). */
        {
            struct sxn_volume_info volume;

            memset(&volume, 0xff, sizeof(volume));
            check(sxn_query_volume(handle, &volume) == 0 &&
                  volume.flags == SXN_VOLUME_RECORDS_OWNERS && volume.reserved == 0u);
            check(sxn_trap(SXN_SYS_QUERY_VOLUME, (unsigned long)handle, (unsigned long)&volume,
                           SXN_VOLUME_INFO_V1_SIZE - 1u) == -SAVANXP_EINVAL);
            check(sxn_query_volume(0x7fff, &volume) == -SAVANXP_EBADF);
        }
        /* SET_FILE_MODE: what the copy engine gives a copy, its source's
         * bits; anything past 07777 is refused. */
        check(sxn_set_file_mode(handle, 0644u) == 0);
        check(sxn_query_path("/users/native-seek-test", &info) == 0 && info.mode == 0644u);
        check(sxn_set_file_mode(handle, 010644u) == -SAVANXP_EINVAL);
        check(sxn_set_file_mode(0x7fff, 0600u) == -SAVANXP_EBADF);
        /* QUERY_FILE_ID: two handles of one file share a node, another
         * file and a directory have their own. */
        {
            struct sxn_file_id id;
            struct sxn_file_id again;
            struct sxn_file_id other;
            long second = sxn_open_file("/users/native-seek-test", 0);
            long directory = sxn_open_directory("/users");

            memset(&id, 0xff, sizeof(id));
            check(sxn_query_file_id(handle, &id) == 0 && id.node != 0u && id.reserved == 0u);
            check(second >= 0 && sxn_query_file_id(second, &again) == 0 && again.node == id.node);
            check(directory >= 0 && sxn_query_file_id(directory, &other) == 0 && other.node != 0u &&
                  other.node != id.node);
            check(sxn_trap(SXN_SYS_QUERY_FILE_ID, (unsigned long)handle, (unsigned long)&id,
                           SXN_FILE_ID_V1_SIZE - 1u) == -SAVANXP_EINVAL);
            check(sxn_query_file_id(0x7fff, &id) == -SAVANXP_EBADF);
            if (second >= 0) (void)sxn_close(second);
            if (directory >= 0) (void)sxn_close(directory);
        }
        check(sxn_close(handle) == 0);
    }
    check(sxn_query_path("/users/native-seek-test", &info) == 0 && info.size == 4u);
    /* SET_FILE_TIME: the last-write time, stored by the volume (SxFS v2). */
    handle = sxn_open_file("/users/native-seek-test", 0);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_set_file_time(handle, 1234567890u) == 0);
        check(sxn_query_file(handle, &info) == 0 && info.mtime == 1234567890u);
        (void)sxn_close(handle);
    }
    check(sxn_query_path("/users/native-seek-test", &info) == 0 && info.mtime == 1234567890u);
    check(sxn_set_file_time(-1, 1u) == -SAVANXP_EBADF);
    /* An existing file opened to write keeps its bytes. */
    handle = sxn_open_file("/users/native-seek-test", SXN_FILE_READ | SXN_FILE_WRITE);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_seek_file(handle, 0, SXN_SEEK_END) == 4);
        check(sxn_write(handle, "o", 1) == 1);
        check(sxn_seek_file(handle, 0, SXN_SEEK_START) == 0);
        check(sxn_read(handle, back, 8) == 5 && file_bytes_equal(back, "hello", 5));
        check(sxn_close(handle) == 0);
    }
    /* A read handle cannot change the size; a query handle still answers. */
    handle = sxn_open_file("/users/native-seek-test", SXN_FILE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_set_file_size(handle, 0) == -SAVANXP_EBADF);
        check(sxn_write(handle, "x", 1) == -SAVANXP_EBADF);
        (void)sxn_close(handle);
    }
    handle = sxn_open_file("/users/native-seek-test", 0);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_query_file(handle, &info) == 0 && info.size == 5u);
        (void)sxn_close(handle);
    }
    /* The in-memory tree holds any 63-bit position: on the rescue system's
     * README a seek to 5 GiB comes back whole, and reading there is EOF. */
    handle = sxn_open_file("/rescue/README", SXN_FILE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_seek_file(handle, 0x140000000L, SXN_SEEK_START) == 0x140000000L);
        check(sxn_seek_file(handle, 0, SXN_SEEK_CURRENT) == 0x140000000L);
        check(sxn_read(handle, back, 1) == 0);
        check(sxn_seek_file(handle, -0x100000000L, SXN_SEEK_CURRENT) == 0x40000000L);
        check(sxn_seek_file(handle, 0x7fffffffffffffffL, SXN_SEEK_START) == 0x7fffffffffffffffL);
        check(sxn_seek_file(handle, 1, SXN_SEEK_CURRENT) == -SAVANXP_EINVAL);
        check(sxn_seek_file(handle, 0, SXN_SEEK_START) == 0);
        (void)sxn_close(handle);
    }
    check(sxn_open_file("/system", SXN_FILE_WRITE) == -SAVANXP_EISDIR);
    check(sxn_open_file("/users/native-seek-test", 4) == -SAVANXP_EINVAL);
    check(sxn_seek_file(1000, 0, SXN_SEEK_START) == -SAVANXP_EBADF);
    check(sxn_query_file(1000, &info) == -SAVANXP_EBADF);
    const char* source = "/users/native-seek-test";
    const char* copy = "/users/native-seek-witness";
    check(sxn_write_file(copy, "a", 1) == 0);
    long original = sxn_open_file(source, SXN_FILE_READ);
    long witness = sxn_open_file(copy, SXN_FILE_WRITE);
    check(original >= 0 && witness >= 0);
    uint64_t revisions[2] = {(uint64_t)sxn_file_revision(original), (uint64_t)sxn_file_revision(witness)};
    uint64_t old = revisions[1];
    check(sxn_write_if_unchanged(witness, "b", 1, &revisions[1]) == 1 && revisions[1] != old);
    check(sxn_write_if_unchanged(witness, "x", 1, &old) == -SAVANXP_EBUSY);
    check(sxn_delete_if_unchanged(source, copy, (uint64_t[]){revisions[0], old}) == -SAVANXP_EBUSY);
    check(sxn_delete_if_unchanged(source, source, (uint64_t[]){revisions[0], revisions[0]}) == -SAVANXP_EBUSY);
    check(sxn_delete_if_unchanged(source, copy, revisions) == 0);
    check(sxn_query_path(source, &info) == -SAVANXP_ENOENT);
    check(sxn_close(original) == 0 && sxn_close(witness) == 0);
    check(sxn_delete_path(copy) == 0);

    /* Directories: only an empty one goes. */
    result = sxn_make_directory("/users/native-rmdir-test");
    check(result == 0 || result == -SAVANXP_EEXIST);
    check(sxn_write_file("/users/native-rmdir-test/inside", "x", 1) == 0);
    check(sxn_delete_directory("/users/native-rmdir-test") == -SAVANXP_ENOTEMPTY);
    check(sxn_delete_directory("/users/native-rmdir-test/inside") == -SAVANXP_ENOTDIR);
    check(sxn_delete_path("/users/native-rmdir-test/inside") == 0);
    check(sxn_delete_directory("/users/native-rmdir-test") == 0);
    check(sxn_query_path("/users/native-rmdir-test", &info) == -SAVANXP_ENOENT);
    check(sxn_delete_directory("/users/native-rmdir-test") == -SAVANXP_ENOENT);
    check(sxn_delete_directory("relative") == -SAVANXP_EINVAL);
    check(sxn_delete_directory("/") == -SAVANXP_EINVAL);
}

/* SXN_SYS_LOCK_FILE and UNLOCK_FILE (docs/kernel/FILE_LOCKS.md). A lock belongs
 * to the open file, so two opens of one file are two owners inside this
 * process, and a duplicate is the same owner. A second thread waits on a held
 * range until the main thread unlocks it. */
static long g_lock_wait_handle = -1;
static volatile uint32_t g_lock_wait_state;

static void lock_waiter(void* argument) {
    long result;

    (void)argument;
    __atomic_store_n(&g_lock_wait_state, 1u, __ATOMIC_SEQ_CST);
    result = sxn_lock_file(g_lock_wait_handle, 0, 10, SXN_LOCK_EXCLUSIVE);
    __atomic_store_n(&g_lock_wait_state, result == 0 ? 2u : 3u, __ATOMIC_SEQ_CST);
    sxn_thread_exit(result == 0 ? 0 : 1);
}

static void test_file_locks(void) {
    const char* path = "/users/native-lock-test";
    long first = -1;
    long second = -1;
    long twin = -1;
    long pause = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    int32_t pipe_handles[2] = {-1, -1};
    long waiter;
    int32_t code = -1;
    int tries;

    check(sxn_write_file(path, "0123456789abcdefghij0123456789", 30) == 0);
    first = sxn_open_file(path, SXN_FILE_READ);
    second = sxn_open_file(path, SXN_FILE_READ);
    check(first >= 0 && second >= 0 && pause >= 0);
    if (first < 0 || second < 0 || pause < 0) {
        return;
    }

    /* An exclusive range blocks the other open file, and its own: locks are
     * not reentrant. */
    check(sxn_lock_file(first, 0, 10, SXN_LOCK_EXCLUSIVE) == 0);
    check(sxn_lock_file(second, 5, 1, SXN_LOCK_FAIL_IMMEDIATELY) == -SAVANXP_EAGAIN);
    check(sxn_lock_file(first, 5, 1, SXN_LOCK_EXCLUSIVE | SXN_LOCK_FAIL_IMMEDIATELY) == -SAVANXP_EAGAIN);
    /* Shared ranges share, the same open file's too. */
    check(sxn_lock_file(first, 20, 10, SXN_LOCK_FAIL_IMMEDIATELY) == 0);
    check(sxn_lock_file(second, 25, 10, SXN_LOCK_FAIL_IMMEDIATELY) == 0);
    check(sxn_lock_file(first, 25, 1, SXN_LOCK_FAIL_IMMEDIATELY) == 0);
    check(sxn_lock_file(second, 22, 1, SXN_LOCK_EXCLUSIVE | SXN_LOCK_FAIL_IMMEDIATELY) == -SAVANXP_EAGAIN);
    /* An unlock names exactly a range that was locked. */
    check(sxn_unlock_file(first, 0, 5) == -SAVANXP_ENOENT);
    check(sxn_unlock_file(second, 0, 10) == -SAVANXP_ENOENT);
    check(sxn_unlock_file(first, 0, 10) == 0);
    check(sxn_lock_file(second, 0, 10, SXN_LOCK_EXCLUSIVE | SXN_LOCK_FAIL_IMMEDIATELY) == 0);

    /* A duplicate is the same open file: it is blocked by the lock too, and
     * may unlock it. */
    twin = sxn_duplicate(second);
    check(twin >= 0);
    check(sxn_lock_file(twin, 0, 1, SXN_LOCK_FAIL_IMMEDIATELY) == -SAVANXP_EAGAIN);
    check(sxn_unlock_file(twin, 0, 10) == 0);
    check(sxn_lock_file(twin, 0, 10, SXN_LOCK_EXCLUSIVE | SXN_LOCK_FAIL_IMMEDIATELY) == 0);
    /* The lock outlives one handle and goes with the open file's last. */
    check(sxn_close(second) == 0);
    second = -1;
    check(sxn_lock_file(first, 0, 1, SXN_LOCK_FAIL_IMMEDIATELY) == -SAVANXP_EAGAIN);
    check(sxn_close(twin) == 0);
    twin = -1;
    check(sxn_lock_file(first, 0, 10, SXN_LOCK_EXCLUSIVE | SXN_LOCK_FAIL_IMMEDIATELY) == 0);

    /* Without FAIL_IMMEDIATELY the call waits until the range frees. */
    g_lock_wait_handle = sxn_open_file(path, SXN_FILE_READ);
    g_lock_wait_state = 0u;
    check(g_lock_wait_handle >= 0);
    waiter = g_lock_wait_handle >= 0 ? sxn_thread_create(lock_waiter, 0, thread_stack(), 0) : -1;
    check(waiter >= 0);
    if (waiter >= 0) {
        for (tries = 0; tries < 500 && __atomic_load_n(&g_lock_wait_state, __ATOMIC_SEQ_CST) == 0u; ++tries) {
            (void)sxn_wait_one(pause, 2);
        }
        (void)sxn_wait_one(pause, 300);
        check(__atomic_load_n(&g_lock_wait_state, __ATOMIC_SEQ_CST) == 1u);
        check(sxn_unlock_file(first, 0, 10) == 0);
        check(sxn_wait_one(waiter, 10000) == 0);
        check(sxn_thread_exit_code(waiter, &code) == 0 && code == 0);
        check(__atomic_load_n(&g_lock_wait_state, __ATOMIC_SEQ_CST) == 2u);
        (void)sxn_close(waiter);
    }

    /* Refusals. */
    check(sxn_lock_file(first, 40, 0, 0) == -SAVANXP_EINVAL);
    check(sxn_lock_file(first, ~0ULL, 2, 0) == -SAVANXP_EINVAL);
    check(sxn_lock_file(first, 0, 1, 4u) == -SAVANXP_EINVAL);
    check(sxn_lock_file(99, 0, 1, 0) == -SAVANXP_EBADF);
    check(sxn_unlock_file(first, 0, 0) == -SAVANXP_EINVAL);
    if (sxn_pipe_create(pipe_handles) == 0) {
        check(sxn_lock_file(pipe_handles[0], 0, 1, SXN_LOCK_FAIL_IMMEDIATELY) == -SAVANXP_EBADF);
        (void)sxn_close(pipe_handles[0]);
        (void)sxn_close(pipe_handles[1]);
    }

    (void)sxn_close(g_lock_wait_handle);
    g_lock_wait_handle = -1;
    (void)sxn_close(first);
    (void)sxn_close(pause);
    check(sxn_log("nativetest: file locks done") == 0);
}

/* SXN_SYS_SECTION_OPEN_RANGE (docs/kernel/SECTIONS.md): a section over a range
 * of a file, which is what a loader maps a library's text from. The fixture is
 * on the volume and nothing else maps it, so file_sections_live moves only
 * with what this test does. Sharing is the point and is asserted by count:
 * the whole file, asked for twice and spelled two ways, is one section; a
 * slice of it is another, because the range is part of the identity. */
static void test_file_sections(void) {
    static const char fixture[] = "SUN file read fixture\n";
    const uint64_t base = 0x10000000ull;
    struct savanxp_system_info before;
    struct savanxp_system_info info;
    long file = sxn_open_file("/system/native-file-test.txt", SXN_FILE_READ);
    long query = sxn_open_file("/system/native-file-test.txt", 0);
    long directory = sxn_open_directory("/system");
    long whole = -1;
    long spelled = -1;
    long slice = -1;
    long view;

    check(file >= 0 && query >= 0 && directory >= 0);
    check(sxn_system_info(&before) == 0);
    if (file >= 0) {
        whole = sxn_section_open_range(file, 0, 0, SXN_SECTION_READ | SXN_SECTION_EXEC);
        check(whole >= 0);
        check(sxn_system_info(&info) == 0 && info.file_sections_live == before.file_sections_live + 1u);
        spelled = sxn_section_open_range(file, 0, sizeof(fixture) - 1u, SXN_SECTION_READ);
        check(spelled >= 0);
        check(sxn_system_info(&info) == 0 && info.file_sections_live == before.file_sections_live + 1u);
        slice = sxn_section_open_range(file, 4, 4, SXN_SECTION_READ);
        check(slice >= 0);
        check(sxn_system_info(&info) == 0 && info.file_sections_live == before.file_sections_live + 2u);

        if (whole >= 0) {
            view = sxn_map_view(whole, SXN_SECTION_READ | SXN_SECTION_EXEC);
            check(view > 0);
            if (view > 0) {
                const char* bytes = (const char*)(uintptr_t)view;
                /* The file's bytes, then zeros to the end of the page. */
                check(file_bytes_equal(bytes, fixture, sizeof(fixture) - 1u) && bytes[sizeof(fixture) - 1u] == 0
                      && bytes[4095] == 0);
                check(sxn_unmap_view((uint64_t)view) == 0);
            }
        }
        if (slice >= 0) {
            /* Where a loader puts a segment: at the base its headers ask for. */
            view = sxn_map_view_at(slice, base, SXN_SECTION_READ);
            check(view == (long)base);
            if (view == (long)base) {
                check(file_bytes_equal((const char*)(uintptr_t)base, "file", 4));
                check(sxn_unmap_view(base) == 0);
            }
            /* A read-only backing never grants a writable view. */
            check(sxn_map_view(slice, SXN_SECTION_READ | SXN_SECTION_WRITE) == -SAVANXP_EACCES);
        }

        check(sxn_section_open_range(file, 0, 0, SXN_SECTION_READ | SXN_SECTION_WRITE) == -SAVANXP_EINVAL);
        check(sxn_section_open_range(file, sizeof(fixture), 0, SXN_SECTION_READ) == -SAVANXP_EINVAL);
        check(sxn_section_open_range(file, sizeof(fixture) - 1u, 0, SXN_SECTION_READ) == -SAVANXP_EINVAL);
        check(sxn_section_open_range(file, 20, 4, SXN_SECTION_READ) == -SAVANXP_EINVAL);
    }
    if (query >= 0) {
        check(sxn_section_open_range(query, 0, 0, SXN_SECTION_READ) == -SAVANXP_EBADF);
    }
    if (whole >= 0) {
        check(sxn_section_open_range(whole, 0, 0, SXN_SECTION_READ) == -SAVANXP_EBADF);
    }
    if (directory >= 0) {
        check(sxn_section_open_range(directory, 0, 0, SXN_SECTION_READ) == -SAVANXP_EINVAL);
    }

    if (whole >= 0) check(sxn_close(whole) == 0);
    if (spelled >= 0) check(sxn_close(spelled) == 0);
    if (slice >= 0) check(sxn_close(slice) == 0);
    check(sxn_system_info(&info) == 0 && info.file_sections_live == before.file_sections_live);
    if (directory >= 0) (void)sxn_close(directory);
    if (query >= 0) (void)sxn_close(query);
    if (file >= 0) (void)sxn_close(file);
    check(sxn_log("nativetest: file sections done") == 0);
}

/* The clipboard's formats through SUN (docs/desktop/CLIPBOARD.md): a set of
 * two formats written with one control call, each read back by name and
 * listed in the writer's order, plain read giving the text one, and a
 * read-only handle refused the write. */
static void test_clipboard(void) {
    static const char text[] = "native text";
    static const char uris[] = "file:///system/console.sxe\r\n";
    struct savanxp_clipboard_entry entries[2];
    struct savanxp_clipboard_set request = {0};
    struct savanxp_clipboard_get get = {0};
    struct savanxp_clipboard_format_info format = {0};
    struct savanxp_clipboard_info info = {0};
    char buffer[64];
    long device = sxn_open_device("clipboard", SXN_DEVICE_READ | SXN_DEVICE_WRITE);
    long read_only;
    unsigned index;

    check(device >= 0);
    if (device < 0) {
        return;
    }
    for (index = 0; index < sizeof(entries); ++index) {
        ((char*)entries)[index] = 0;
    }
    for (index = 0; index < sizeof(SAVANXP_CLIPBOARD_URI_LIST); ++index) {
        entries[0].name[index] = SAVANXP_CLIPBOARD_URI_LIST[index];
    }
    entries[0].data = (uint64_t)(uintptr_t)uris;
    entries[0].length = sizeof(uris) - 1;
    for (index = 0; index < sizeof(SAVANXP_CLIPBOARD_TEXT); ++index) {
        entries[1].name[index] = SAVANXP_CLIPBOARD_TEXT[index];
    }
    entries[1].data = (uint64_t)(uintptr_t)text;
    entries[1].length = sizeof(text) - 1;
    request.entries = (uint64_t)(uintptr_t)entries;
    request.count = 2;
    check(sxn_device_control(device, CLIP_IOC_SET_FORMATS, (unsigned long)&request) == 0);

    check(sxn_device_control(device, CLIP_IOC_GET_INFO, (unsigned long)&info) == 0);
    check(info.format == SAVANXP_CLIPBOARD_FORMAT_TEXT && info.format_count == 2u &&
          info.length == sizeof(text) - 1 && info.capacity == SAVANXP_CLIPBOARD_CAPACITY);

    for (index = 0; index < sizeof(SAVANXP_CLIPBOARD_URI_LIST); ++index) {
        get.name[index] = SAVANXP_CLIPBOARD_URI_LIST[index];
    }
    get.buffer = (uint64_t)(uintptr_t)buffer;
    get.capacity = sizeof(buffer);
    check(sxn_device_control(device, CLIP_IOC_GET_FORMAT, (unsigned long)&get) == (long)sizeof(uris) - 1);
    check(get.length == sizeof(uris) - 1 && buffer[0] == 'f' && buffer[sizeof(uris) - 2] == '\n');

    format.index = 1;
    check(sxn_device_control(device, CLIP_IOC_ENUM_FORMAT, (unsigned long)&format) == 0);
    check(format.length == sizeof(text) - 1 && format.name[0] == 't' && format.name[4] == '/');
    format.index = 2;
    check(sxn_device_control(device, CLIP_IOC_ENUM_FORMAT, (unsigned long)&format) == -SAVANXP_ENOENT);

    check(sxn_read(device, buffer, sizeof(buffer)) == (long)sizeof(text) - 1 && buffer[0] == 'n');

    read_only = sxn_open_device("clipboard", SXN_DEVICE_READ);
    check(read_only >= 0);
    if (read_only >= 0) {
        check(sxn_device_control(read_only, CLIP_IOC_SET_FORMATS, (unsigned long)&request) == -SAVANXP_EACCES);
        (void)sxn_close(read_only);
    }
    check(sxn_device_control(device, CLIP_IOC_CLEAR, 0) == 0);
    (void)sxn_close(device);
    check(sxn_log("nativetest: clipboard done") == 0);
}

/* The same set through sxnclip.h's typed calls (winhost's): set, info,
 * the formats in order, a format by name with its length when the buffer is
 * short, a missing one, and an empty set. */
static void test_clipboard_calls(void) {
    static const char rtf[] = "{\\rtf1 x}";
    static const char text[] = "typed";
    struct savanxp_clipboard_entry entries[2];
    struct savanxp_clipboard_info info = {0};
    char name[SAVANXP_CLIPBOARD_NAME_CAPACITY];
    char buffer[4];
    uint32_t length = 0;
    unsigned index;
    long handle = sxn_clipboard_open(1);

    check(handle >= 0);
    if (handle < 0) {
        return;
    }
    for (index = 0; index < sizeof(entries); ++index) {
        ((char*)entries)[index] = 0;
    }
    for (index = 0; index < sizeof("text/rtf"); ++index) {
        entries[0].name[index] = "text/rtf"[index];
    }
    entries[0].data = (uint64_t)(uintptr_t)rtf;
    entries[0].length = sizeof(rtf) - 1;
    for (index = 0; index < sizeof(SAVANXP_CLIPBOARD_TEXT); ++index) {
        entries[1].name[index] = SAVANXP_CLIPBOARD_TEXT[index];
    }
    entries[1].data = (uint64_t)(uintptr_t)text;
    entries[1].length = sizeof(text) - 1;
    check(sxn_clipboard_set(handle, entries, 2) == 0);
    check(sxn_clipboard_info(handle, &info) == 0 && info.format_count == 2u && info.length == sizeof(text) - 1);
    check(sxn_clipboard_format(handle, 0, name, &length) == 0 && name[5] == 'r' && length == sizeof(rtf) - 1);
    check(sxn_clipboard_format(handle, 2, name, &length) == -SAVANXP_ENOENT);
    length = 0;
    check(sxn_clipboard_get(handle, "text/rtf", buffer, sizeof(buffer), &length) == (long)sizeof(buffer));
    check(length == sizeof(rtf) - 1 && buffer[0] == '{');
    check(sxn_clipboard_get(handle, "image/png", buffer, sizeof(buffer), &length) == -SAVANXP_ENOENT);
    check(sxn_clipboard_set(handle, entries, 0) == 0);
    check(sxn_clipboard_info(handle, &info) == 0 && info.format_count == 0u);
    (void)sxn_close(handle);
    check(sxn_log("nativetest: clipboard calls done") == 0);
}

/* The drag's store, /dev/dragdata (docs/desktop/DRAG_AND_DROP.md): the
 * clipboard's calls on a set of its own, which a drag never shares with the
 * clipboard; and the drag requests' refusals without a window. */
static void test_drag_calls(void) {
    static const char uris[] = "file:///users/user/a.txt\r\n";
    struct savanxp_clipboard_entry entry;
    struct savanxp_clipboard_info before = {0};
    struct savanxp_clipboard_info info = {0};
    struct sxnwm_client nothing;
    char buffer[64];
    uint32_t length = 0;
    unsigned index;
    long clipboard = sxn_clipboard_open(0);
    long handle = sxn_dragdata_open(1);

    check(clipboard >= 0 && handle >= 0);
    if (clipboard < 0 || handle < 0) {
        return;
    }
    check(sxn_clipboard_info(clipboard, &before) == 0);
    for (index = 0; index < sizeof(entry); ++index) {
        ((char*)&entry)[index] = 0;
    }
    for (index = 0; index < sizeof(SAVANXP_CLIPBOARD_URI_LIST); ++index) {
        entry.name[index] = SAVANXP_CLIPBOARD_URI_LIST[index];
    }
    entry.data = (uint64_t)(uintptr_t)uris;
    entry.length = sizeof(uris) - 1;
    check(sxn_clipboard_set(handle, &entry, 1) == 0);
    check(sxn_clipboard_info(handle, &info) == 0 && info.format_count == 1u && info.length == 0u);
    check(sxn_clipboard_get(handle, SAVANXP_CLIPBOARD_URI_LIST, buffer, sizeof(buffer), &length) ==
          (long)sizeof(uris) - 1);
    check(length == sizeof(uris) - 1 && buffer[0] == 'f');
    check(sxn_clipboard_info(clipboard, &info) == 0 && info.sequence == before.sequence);
    check(sxn_clipboard_set(handle, &entry, 0) == 0);
    (void)sxn_close(handle);
    (void)sxn_close(clipboard);

    for (index = 0; index < sizeof(nothing); ++index) {
        ((char*)&nothing)[index] = 0;
    }
    check(sxnwm_drag_start(0, SAVANXP_DRAG_EFFECT_COPY) == -SAVANXP_EINVAL);
    check(sxnwm_drag_start(&nothing, SAVANXP_DRAG_EFFECT_COPY) == -SAVANXP_EINVAL);
    check(sxnwm_drag_reply(&nothing, 1, SAVANXP_DRAG_EFFECT_COPY) == -SAVANXP_EINVAL);
    check(sizeof(struct savanxp_wm_drag_event) == 24u && sizeof(struct savanxp_wm_event) == 32u);
    check(sxn_log("nativetest: drag calls done") == 0);
}

/* The child of test_clipboard_changes: copies after a pause, so the parent is
 * already asleep on its descriptor. */
static void clipboard_copy_child(void) {
    static const char text[] = "copied by the child";
    long pause = sxn_event_create(0);
    long device = sxn_open_device("clipboard", SXN_DEVICE_WRITE);
    if (pause >= 0) {
        (void)sxn_wait_one(pause, 50);
    }
    sxn_exit(device >= 0 && sxn_write(device, text, sizeof(text) - 1) == (long)sizeof(text) - 1 ? 0 : 1);
}

/* Following the clipboard through SUN: a descriptor waited on with
 * SXN_IO_READ sleeps until another process copies, and asking GET_INFO
 * clears the change. */
static void test_clipboard_changes(void) {
    struct savanxp_clipboard_info info = {0};
    struct sxn_io_interest interest;
    char* child_argv[2] = {"/bin/nativetest.sxe", "clipboard-copy"};
    long device = sxn_open_device("clipboard", SXN_DEVICE_READ);
    long child;
    int status = -1;

    check(device >= 0);
    if (device < 0) {
        return;
    }
    interest.handle = (int32_t)device;
    interest.interests = SXN_IO_READ;
    check(sxn_wait_io(&interest, 1, 0) == 0);
    check(sxn_device_control(device, CLIP_IOC_GET_INFO, (unsigned long)&info) == 0);
    check(sxn_wait_io(&interest, 1, 0) == -SAVANXP_ETIMEDOUT);

    child = sxn_spawn("/bin/nativetest.sxe", child_argv, 2);
    check(child > 0);
    if (child > 0) {
        check(sxn_wait_io(&interest, 1, 5000) == 0);
        check(sxn_waitpid(child, &status) == child && status == 0);
        check(sxn_device_control(device, CLIP_IOC_GET_INFO, (unsigned long)&info) == 0);
        check(info.format == SAVANXP_CLIPBOARD_FORMAT_TEXT && info.length == 19u);
        check(sxn_wait_io(&interest, 1, 0) == -SAVANXP_ETIMEDOUT);
    }
    (void)sxn_close(device);
    check(sxn_log("nativetest: clipboard changes done") == 0);
}

struct dir_watch_worker_state {
    long go_event;
    long done_event;
};

static void dir_watch_worker(void* argument) {
    struct dir_watch_worker_state* state = (struct dir_watch_worker_state*)argument;
    (void)sxn_wait_one(state->go_event, -1);
    (void)sxn_write_file("/users/native-watch-test/sub/child.txt", "sub", 3);
    (void)sxn_event_set(state->done_event);
    sxn_thread_exit(0);
}

static void test_dir_watch(void) {
    static const char* k_root = "/users/native-watch-test";
    static const char* k_sub = "/users/native-watch-test/sub";
    static const char* k_file = "/users/native-watch-test/a.txt";
    static const char* k_renamed = "/users/native-watch-test/b.txt";
    static const char* k_child = "/users/native-watch-test/sub/child.txt";
    static unsigned char worker_stack[32768];
    struct dir_watch_worker_state worker_state;
    int32_t handles[2];
    long watch;
    long sub_watch;
    long thread;
    long result;

    check(sxn_log("nativetest: dir_watch start") == 0);
    (void)sxn_delete_path(k_child);
    (void)sxn_delete_path(k_renamed);
    (void)sxn_delete_path(k_file);
    (void)sxn_delete_directory(k_sub);
    (void)sxn_delete_directory(k_root);

    check(sxn_make_directory(k_root) == 0);
    check(sxn_make_directory(k_sub) == 0);

    /* Validation errors. */
    check(sxn_dir_watch_open(k_root, 0, 0) == -SAVANXP_EINVAL);
    check(sxn_dir_watch_open(k_root, 0x100u, 0) == -SAVANXP_EINVAL);
    check(sxn_dir_watch_open(k_root, SXN_DIR_WATCH_FILE_NAME, 0x2u) == -SAVANXP_EINVAL);
    check(sxn_dir_watch_open("/users/native-watch-missing", SXN_DIR_WATCH_ALL, 0) == -SAVANXP_ENOENT);
    check(sxn_write_file(k_file, "init", 4) == 0);
    check(sxn_dir_watch_open(k_file, SXN_DIR_WATCH_ALL, 0) == -SAVANXP_ENOTDIR);
    check(sxn_delete_path(k_file) == 0);

    /* Exact directory watch: create, manual-reset persistence, reset mask,
     * write, rename, and delete. */
    watch = sxn_dir_watch_open(k_root, SXN_DIR_WATCH_ALL, 0);
    check(watch >= 0);
    check(sxn_wait_one(watch, 0) == -SAVANXP_ETIMEDOUT);
    check(sxn_dir_watch_reset(watch) == 0);

    check(sxn_write_file(k_file, "hello", 5) == 0);
    check(sxn_wait_one(watch, 0) == 0);
    check(sxn_wait_one(watch, 0) == 0); /* manual-reset until reset */
    result = sxn_dir_watch_reset(watch);
    check(result > 0 && (result & SXN_DIR_WATCH_FILE_NAME) != 0);
    check(sxn_wait_one(watch, 0) == -SAVANXP_ETIMEDOUT);

    check(sxn_write_file(k_file, "updated", 7) == 0);
    check(sxn_wait_one(watch, 0) == 0);
    result = sxn_dir_watch_reset(watch);
    check(result > 0 && (result & SXN_DIR_WATCH_WRITE) != 0);

    check(sxn_rename_path(k_file, k_renamed) == 0);
    check(sxn_wait_one(watch, 0) == 0);
    result = sxn_dir_watch_reset(watch);
    check(result > 0 && (result & SXN_DIR_WATCH_FILE_NAME) != 0);

    /* A change inside a subdirectory must not signal a non-subtree watch. */
    check(sxn_write_file(k_child, "no", 2) == 0);
    check(sxn_wait_one(watch, 0) == -SAVANXP_ETIMEDOUT);
    check(sxn_delete_path(k_child) == 0);
    check(sxn_wait_one(watch, 0) == -SAVANXP_ETIMEDOUT);

    check(sxn_delete_path(k_renamed) == 0);
    check(sxn_wait_one(watch, 0) == 0);
    result = sxn_dir_watch_reset(watch);
    check(result > 0 && (result & SXN_DIR_WATCH_FILE_NAME) != 0);
    check(sxn_close(watch) == 0);

    /* Subtree watch waking a blocked sxn_wait_many from a second SUN thread. */
    sub_watch = sxn_dir_watch_open(k_root, SXN_DIR_WATCH_FILE_NAME, SXN_DIR_WATCH_SUBTREE);
    check(sub_watch >= 0);
    worker_state.go_event = sxn_event_create(0);
    worker_state.done_event = sxn_event_create(0);
    check(worker_state.go_event >= 0 && worker_state.done_event >= 0);
    thread = sxn_thread_create(dir_watch_worker, &worker_state, worker_stack + sizeof(worker_stack), 0);
    check(thread >= 0);
    check(sxn_event_set(worker_state.go_event) == 0);
    handles[0] = (int32_t)sub_watch;
    handles[1] = (int32_t)sxn_event_create(0);
    check(handles[1] >= 0);
    check(sxn_wait_many(handles, 2, 5000) == 0);
    check(sxn_wait_one(worker_state.done_event, 5000) == 0);
    check(sxn_wait_one(thread, 5000) == 0);
    result = sxn_dir_watch_reset(sub_watch);
    check(result == (long)SXN_DIR_WATCH_FILE_NAME);
    check(sxn_wait_one(sub_watch, 0) == -SAVANXP_ETIMEDOUT);

    check(sxn_close(handles[1]) == 0);
    check(sxn_close(thread) == 0);
    check(sxn_close(worker_state.done_event) == 0);
    check(sxn_close(worker_state.go_event) == 0);
    check(sxn_close(sub_watch) == 0);

    check(sxn_delete_path(k_child) == 0);
    check(sxn_delete_directory(k_sub) == 0);
    check(sxn_delete_directory(k_root) == 0);
    check(sxn_log("nativetest: dir_watch ok") == 0);
}

static void test_files(void) {
    char bytes[64];
    long handle = sxn_open_file("/system/native-file-test.txt", SXN_FILE_READ);
    long duplicate;
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_read(handle, bytes, 4) == 4 && file_bytes_equal(bytes, "SUN ", 4));
        duplicate = sxn_duplicate(handle);
        check(duplicate >= 0);
        if (duplicate >= 0) {
            check(sxn_read(duplicate, bytes, 5) == 5 && file_bytes_equal(bytes, "file ", 5));
            check(sxn_close(duplicate) == 0);
        }
        check(sxn_read(handle, (void*)1, 1) == -SAVANXP_EINVAL);
        check(sxn_read(handle, bytes, sizeof(bytes)) == 13 && file_bytes_equal(bytes, "read fixture\n", 13));
        check(sxn_read(handle, bytes, 1) == 0);
        check(sxn_write(handle, bytes, 1) == -SAVANXP_EBADF);
        check(sxn_close(handle) == 0);
        check(sxn_read(handle, bytes, 1) == -SAVANXP_EBADF);
    }
    handle = sxn_open_file("/system/native-file-test.txt", 0);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_read(handle, bytes, 1) == -SAVANXP_EBADF);
        check(sxn_close(handle) == 0);
    }
    check(sxn_open_file("/system", SXN_FILE_READ) == -SAVANXP_EISDIR);
    check(sxn_open_file("/dev/serial", 0) == -SAVANXP_EINVAL);
    check(sxn_open_file("/system/no-such-native-fixture", SXN_FILE_READ) == -SAVANXP_ENOENT);
    check(sxn_open_file("relative", SXN_FILE_READ) == -SAVANXP_EINVAL);
    check(sxn_open_file((const char*)1, SXN_FILE_READ) == -SAVANXP_EINVAL);
    /* 2 is SXN_FILE_WRITE since the seek slice; 4 is no access flag. */
    check(sxn_open_file("/system/native-file-test.txt", 4) == -SAVANXP_EINVAL);
    {
        struct sxn_identity user = {1001u, 1001u, 100u, 0u};
        struct sxn_spawn_request request;
        char *args[] = {"/bin/nativetest.sxe", "file-user"};
        int status = -1;
        long child;
        sxn_spawn_request_init(&request, args[0], args, 2);
        child = sxn_spawn_ex_as(&request, &user);
        check(child > 0);
        if (child > 0) check(sxn_waitpid(child, &status) == child && status == 0);
    }
    check(sxn_write_file("relative", "x", 1) == -SAVANXP_EINVAL);
    check(sxn_write_file("/dev/serial", "x", 1) == -SAVANXP_EINVAL);
    check(sxn_write_file("/system", "x", 1) == -SAVANXP_EISDIR);
    check(sxn_write_file("/users/native-file-write-test", "long contents", 13) == 0);
    check(sxn_write_file("/users/native-file-write-test", (const void*)1, 1) == -SAVANXP_EINVAL);
    check(sxn_write_file("/users/native-file-write-test", "x", SXN_WRITE_FILE_MAX+1) == -SAVANXP_EINVAL);
    handle = sxn_open_file("/users/native-file-write-test", SXN_FILE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_read(handle, bytes, sizeof(bytes)) == 13 && file_bytes_equal(bytes, "long contents", 13));
        (void)sxn_close(handle);
    }
    check(sxn_write_file("/users/native-file-write-test", "new", 3) == 0);
    handle = sxn_open_file("/users/native-file-write-test", SXN_FILE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_read(handle, bytes, sizeof(bytes)) == 3 && file_bytes_equal(bytes, "new", 3));
        (void)sxn_close(handle);
    }
    check(sxn_write_file("/users/native-file-write-test", 0, 0) == 0);
    handle = sxn_open_file("/users/native-file-write-test", SXN_FILE_READ);
    check(handle >= 0);
    if (handle >= 0) { check(sxn_read(handle, bytes, 1) == 0); (void)sxn_close(handle); }
    test_file_listing();
    test_file_positions();
    check(sxn_log("nativetest: files done") == 0);
}

struct socket_cancel_test { long socket, cancel, delay; };
static unsigned char g_socket_cancel_stack[32768] __attribute__((aligned(16)));
static void socket_cancel_worker(void* argument) {
    struct socket_cancel_test* test = (struct socket_cancel_test*)argument;
    (void)sxn_wait_one(test->delay, 20);
    if (sxn_close(test->socket) != 0 || sxn_event_set(test->cancel) != 0) sxn_thread_exit(1);
    sxn_thread_exit(0);
}

/* An unanswered on-link ARP must not turn SUN calls into one-second sleeps.
 * Cancellation wins over transport readiness and a last close removes work. */
static void test_native_routes(void) {
    struct sxn_ipv4_endpoint missing = {0x0a0002feu, 80, 0};
    long socket = sxn_socket_create(SXN_SOCKET_TCP);
    long udp = sxn_socket_create(SXN_SOCKET_UDP);
    long cancel = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    struct sxn_io_interest waits[2] = {{(int32_t)cancel, 0}, {(int32_t)socket, SXN_IO_WRITE | SXN_IO_ERROR}};
    uint64_t started = sxn_clock_ns();
    char byte;
    check(socket >= 0 && udp >= 0 && cancel >= 0);
    check(sxn_socket_connect(socket, &missing) == -SAVANXP_EAGAIN);
    check(sxn_clock_ns() - started < 200000000ull);
    check(sxn_socket_status(socket) == -SAVANXP_EAGAIN);
    check(sxn_read(socket, &byte, 1) == -SAVANXP_EAGAIN);
    check(sxn_write(socket, "x", 1) == -SAVANXP_EAGAIN);
    check(sxn_wait_io(waits, 2, 20) == -SAVANXP_ETIMEDOUT);
    check(sxn_event_set(cancel) == 0);
    check(sxn_wait_io(waits, 2, 1000) == 0);
    check(sxn_socket_status(socket) == -SAVANXP_EAGAIN);
    check(sxn_close(socket) == 0);
    started = sxn_clock_ns();
    check(sxn_socket_sendto(udp, "x", 1, &missing) == -SAVANXP_EAGAIN);
    check(sxn_clock_ns() - started < 200000000ull);
    waits[1].handle = (int32_t)udp;
    check(sxn_event_reset(cancel) == 0);
    check(sxn_wait_io(waits, 2, 0) == -SAVANXP_ETIMEDOUT);
    waits[1].interests = SXN_IO_ERROR;
    check(sxn_wait_io(waits, 2, 7000) == 1);
    check(sxn_socket_sendto(udp, "x", 1, &missing) == -SAVANXP_ETIMEDOUT);
    check(sxn_socket_status(udp) == -SAVANXP_ETIMEDOUT);
    check(sxn_socket_recvfrom(udp, &byte, 1, 0) == -SAVANXP_ETIMEDOUT);
    check(sxn_close(udp) == 0 && sxn_close(cancel) == 0);
    socket = sxn_socket_create(SXN_SOCKET_TCP);
    check(sxn_socket_connect(socket, &missing) == -SAVANXP_EAGAIN);
    waits[1].handle = (int32_t)socket;
    check(sxn_wait_io(waits + 1, 1, 7000) == 0);
    check(sxn_socket_status(socket) == -SAVANXP_ETIMEDOUT);
    check(sxn_read(socket, &byte, 1) == -SAVANXP_ETIMEDOUT);
    check(sxn_write(socket, "x", 1) == -SAVANXP_ETIMEDOUT);
    check(sxn_close(socket) == 0);
    check(sxn_log("nativetest: asynchronous setup/ARP, cancellation and route timeout") == 0);
}

static void test_native_network_offline(void) {
    struct sxn_ipv4_endpoint peer = {0x0a000202u, 80, 0};
    long tcp = sxn_socket_create(SXN_SOCKET_TCP);
    long udp = sxn_socket_create(SXN_SOCKET_UDP);
    struct sxn_io_interest interest = {(int32_t)tcp, SXN_IO_ERROR};
    char byte;
    check(tcp >= 0 && udp >= 0);
    check(sxn_socket_connect(tcp, &peer) == -SAVANXP_ENODEV);
    check(sxn_socket_status(tcp) == -SAVANXP_ENODEV);
    check(sxn_wait_io(&interest, 1, 0) == 0);
    check(sxn_read(tcp, &byte, 1) == -SAVANXP_ENODEV);
    check(sxn_write(tcp, "x", 1) == -SAVANXP_ENODEV);
    check(sxn_socket_sendto(udp, "x", 1, &peer) == -SAVANXP_ENODEV);
    check(sxn_socket_recvfrom(udp, &byte, 1, 0) == -SAVANXP_ENODEV);
    check(sxn_close(tcp) == 0 && sxn_close(udp) == 0);
}

/* Socket checks use SUN traps exclusively, including cancellation waits. */
static void test_sockets(void) {
    uint32_t dns = 0;
    long net = sxn_open_device("net0", SXN_DEVICE_READ);
    check(net >= 0);
    if (net >= 0) {
        check(sxn_device_control(net, NET_IOC_GET_DNS, (unsigned long)&dns) == 0 && dns == 0x0a000203u);
        check(sxn_close(net) == 0);
    }
    long rx = sxn_socket_create(SXN_SOCKET_UDP);
    long tx = sxn_socket_create(SXN_SOCKET_UDP);
    long tcp = sxn_socket_create(SXN_SOCKET_TCP);
    long cancel = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    struct sxn_ipv4_endpoint local = {0x0a00020fu, 49123, 0}, source = {0};
    struct sxn_io_interest waits[2] = {{(int32_t)rx, SXN_IO_READ}, {(int32_t)cancel, 0}};
    char bytes[8] = {0};
    long duplicate;
    check(rx >= 0 && tx >= 0 && tcp >= 0 && cancel >= 0);
    check(sxn_socket_create(99) == -SAVANXP_EINVAL);
    check(sxn_socket_status(cancel) == -SAVANXP_EBADF);
    check(sxn_socket_connect(tcp, 0) == -SAVANXP_EINVAL);
    check(sxn_socket_status(tcp) == -SAVANXP_EINVAL);
    check(sxn_socket_bind(rx, &local) == 0);
    check(sxn_wait_io(waits, 2, 0) == -SAVANXP_ETIMEDOUT);
    check(sxn_socket_recvfrom(rx, bytes, sizeof(bytes), &source) == -SAVANXP_EAGAIN);
    check(sxn_socket_sendto(tx, "SUN", 3, &local) == 3);
    check(sxn_wait_io(waits, 2, 1000) == 0);
    check(sxn_socket_recvfrom(rx, bytes, sizeof(bytes), &source) == 3);
    check(bytes[0] == 'S' && bytes[1] == 'U' && bytes[2] == 'N');
    check(source.ipv4 == local.ipv4 && source.port != 0);
    check(sxn_event_set(cancel) == 0);
    check(sxn_wait_io(waits, 2, 1000) == 1);
    check(sxn_event_reset(cancel) == 0);
    check(sxn_wait_io(waits, 2, 10) == -SAVANXP_ETIMEDOUT);
    waits[0].interests = SXN_IO_WRITE;
    check(sxn_wait_io(waits, 2, 0) == 0);
    waits[0].interests = 8;
    check(sxn_wait_io(waits, 2, 0) == -SAVANXP_EINVAL);
    duplicate = sxn_duplicate(rx);
    check(duplicate >= 0 && sxn_close(rx) == 0);
    check(sxn_socket_sendto(tx, "x", 1, &local) == 1);
    check(sxn_socket_recvfrom(duplicate, bytes, sizeof(bytes), 0) == 1);
    check(sxn_close(duplicate) == 0);
    {
        struct socket_cancel_test test = {sxn_socket_create(SXN_SOCKET_UDP), cancel,
                                         sxn_event_create(0)};
        long worker;
        int32_t status = -1;
        check(sxn_event_reset(cancel) == 0);
        waits[0].handle = (int32_t)test.socket;
        waits[0].interests = SXN_IO_READ;
        worker = sxn_thread_create(socket_cancel_worker, &test,
                                   g_socket_cancel_stack + sizeof(g_socket_cancel_stack), 0);
        check(worker >= 0);
        if (worker >= 0) {
            check(sxn_wait_io(waits, 2, 1000) == 1);
            check(sxn_wait_one(worker, 1000) == 0);
            check(sxn_thread_exit_code(worker, &status) == 0 && status == 0);
            check(sxn_socket_status(test.socket) == -SAVANXP_EBADF);
            check(sxn_close(worker) == 0);
        } else (void)sxn_close(test.socket);
        check(sxn_close(test.delay) == 0);
    }
    check(sxn_close(tx) == 0 && sxn_close(tcp) == 0 && sxn_close(cancel) == 0);
    check(sxn_log("nativetest: native IPv4 sockets and cancellable readiness") == 0);
}

/* Readiness reports completion, not success. Status is retained across waits. */
static void check_connect_failure(long socket, long expected) {
    struct sxn_io_interest interest = {(int32_t)socket, SXN_IO_WRITE};
    char byte;
    check(sxn_wait_io(&interest, 1, 25000) == 0);
    check(sxn_socket_status(socket) == expected);
    check(sxn_socket_status(socket) == expected);
    interest.interests = SXN_IO_ERROR;
    check(sxn_wait_io(&interest, 1, 0) == 0);
    check(sxn_socket_status(socket) == expected);
    check(sxn_read(socket, &byte, 1) == expected);
    check(sxn_write(socket, "x", 1) == expected);
}

static void test_native_connect_failures(unsigned port) {
    long control = sxn_socket_create(SXN_SOCKET_TCP);
    long refused = sxn_socket_create(SXN_SOCKET_TCP);
    long stalled = sxn_socket_create(SXN_SOCKET_TCP);
    long device = sxn_open_device("net0", SXN_DEVICE_READ | SXN_DEVICE_WRITE);
    struct sxn_ipv4_endpoint peer = {0x0a000202u, (uint16_t)port, 0};
    struct sxn_io_interest interest = {(int32_t)control, SXN_IO_WRITE};
    struct savanxp_net_tcp_fault fault = {0};
    struct savanxp_net_tcp_stats before = {0}, after = {0};
    unsigned refused_port = 0, digits = 0;
    char byte = 0;
    long result;
    uint64_t started;
    check(control >= 0 && refused >= 0 && stalled >= 0 && device >= 0);
    if (control < 0 || refused < 0 || stalled < 0 || device < 0) goto cleanup;
    result = sxn_socket_connect(control, &peer);
    check(result == 0 || result == -SAVANXP_EAGAIN);
    check(sxn_wait_io(&interest, 1, 5000) == 0);
    check(sxn_socket_status(control) == 0);
    check(sxn_write(control, "REFUSE\n", 7) == 7);
    interest.interests = SXN_IO_READ;
    while (digits < 6) {
        if (sxn_wait_io(&interest, 1, 5000) != 0 || sxn_read(control, &byte, 1) != 1) break;
        if (byte == '\n') break;
        if (byte < '0' || byte > '9') break;
        refused_port = refused_port * 10u + (unsigned)(byte - '0');
        ++digits;
    }
    check(byte == '\n' && digits > 0 && refused_port > 0 && refused_port <= 65535);
    if (byte != '\n' || !refused_port || refused_port > 65535) goto cleanup;
    peer.port = (uint16_t)refused_port;
    result = sxn_socket_connect(refused, &peer);
    check(result == -SAVANXP_EAGAIN || result == -SAVANXP_ECONNREFUSED);
    check_connect_failure(refused, -SAVANXP_ECONNREFUSED);
    sxn_log("nativetest: pending connect: refusal retained after readiness");
    interest.handle = (int32_t)control;
    interest.interests = SXN_IO_WRITE;
    check(sxn_wait_io(&interest, 1, 5000) == 0);
    check(sxn_write(control, "RESET\n", 6) == 6);
    interest.interests = SXN_IO_READ | SXN_IO_ERROR;
    check(sxn_wait_io(&interest, 1, 5000) == 0);
    check(sxn_socket_status(control) == -SAVANXP_ECONNRESET);
    check(sxn_read(control, &byte, 1) == -SAVANXP_ECONNRESET);
    check(sxn_write(control, "x", 1) == -SAVANXP_ECONNRESET);
    sxn_log("nativetest: established reset retained in status and I/O");


    // Drop every outgoing SYN using the existing fault injector. No remote
    // blackhole or host firewall is needed, and the normal retry budget runs.
    check(sxn_device_control(device, NET_IOC_GET_TCP_STATS, (unsigned long)&before) == 0);
    fault.drop_tx_every = 1;
    if (sxn_device_control(device, NET_IOC_SET_TCP_FAULT, (unsigned long)&fault) != 0) {
        check(0);
        goto cleanup;
    }
    peer.port = (uint16_t)port;
    started = sxn_clock_ns();
    check(sxn_socket_connect(stalled, &peer) == -SAVANXP_EAGAIN);
    check(sxn_socket_status(stalled) == -SAVANXP_EAGAIN);
    check(sxn_socket_connect(stalled, &peer) == -SAVANXP_EBUSY);
    interest.handle = (int32_t)stalled;
    interest.interests = SXN_IO_WRITE | SXN_IO_ERROR;
    check(sxn_wait_io(&interest, 1, 0) == -SAVANXP_ETIMEDOUT);
    check(sxn_wait_io(&interest, 1, 20) == -SAVANXP_ETIMEDOUT);
    check(sxn_socket_status(stalled) == -SAVANXP_EAGAIN);
    check_connect_failure(stalled, -SAVANXP_ETIMEDOUT);
    check(sxn_clock_ns() - started < 25000000000ull);
    check(sxn_device_control(device, NET_IOC_GET_TCP_STATS, (unsigned long)&after) == 0);
    check(after.retransmits > before.retransmits && after.aborts > before.aborts);
    sxn_log("nativetest: pending connect: wait expiry preserves pending; retries expire as timeout");
    fault.drop_tx_every = 0;
    check(sxn_device_control(device, NET_IOC_SET_TCP_FAULT, (unsigned long)&fault) == 0);

    // A deliberate new connection replaces the retained failure.
    peer.port = (uint16_t)refused_port;
    result = sxn_socket_connect(stalled, &peer);
    check(result == -SAVANXP_EAGAIN || result == -SAVANXP_ECONNREFUSED);
    check_connect_failure(stalled, -SAVANXP_ECONNREFUSED);
cleanup:
    fault.drop_tx_every = 0;
    if (device >= 0) {
        check(sxn_device_control(device, NET_IOC_SET_TCP_FAULT, (unsigned long)&fault) == 0);
        check(sxn_close(device) == 0);
    }
    if (stalled >= 0) check(sxn_close(stalled) == 0);
    if (refused >= 0) check(sxn_close(refused) == 0);
    if (control >= 0) check(sxn_close(control) == 0);
}

static unsigned char g_tcp_worker_stacks[2][32768] __attribute__((aligned(16)));
struct tcp_worker_test { unsigned port, seed; };
static int native_tcp_wait(long socket, unsigned interests) {
    struct sxn_io_interest interest = {(int32_t)socket, interests | SXN_IO_ERROR};
    return sxn_wait_io(&interest, 1, 10000) == 0;
}
static void native_tcp_worker(void* argument) {
    struct tcp_worker_test* test = argument;
    struct sxn_ipv4_endpoint peer = {0x0a000202u, (uint16_t)test->port, 0};
    long socket = sxn_socket_create(SXN_SOCKET_TCP);
    long result;
    unsigned round, i;
    int ok = 0;
    unsigned char sent[64], received[64];
    if (socket < 0) goto done;
    result = sxn_socket_connect(socket, &peer);
    if ((result != 0 && result != -SAVANXP_EAGAIN) ||
        !native_tcp_wait(socket, SXN_IO_WRITE) || sxn_socket_status(socket) != 0) goto done;
    for (round = 0; round < 8; ++round) {
        unsigned total = 0;
        if (!native_tcp_wait(socket, SXN_IO_WRITE) || sxn_write(socket, "ECHO 64\n", 8) != 8) goto done;
        for (i = 0; i < 64; ++i) sent[i] = (unsigned char)(test->seed + round * 17u + i);
        if (!native_tcp_wait(socket, SXN_IO_WRITE) || sxn_write(socket, sent, 64) != 64) goto done;
        while (total < 64) {
            if (!native_tcp_wait(socket, SXN_IO_READ)) goto done;
            result = sxn_read(socket, received + total, 64 - total);
            if (result == -SAVANXP_EAGAIN) continue;
            if (result <= 0) goto done;
            total += (unsigned)result;
        }
        for (i = 0; i < 64; ++i) if (sent[i] != received[i]) goto done;
    }
    ok = 1;
done:
    if (socket >= 0) sxn_close(socket);
    sxn_thread_exit(ok ? 0 : 1);
}

static void test_native_tcp_progress(unsigned port) {
    long socket = sxn_socket_create(SXN_SOCKET_TCP);
    long pause = sxn_event_create(0);
    long device = sxn_open_device("net0", SXN_DEVICE_READ | SXN_DEVICE_WRITE);
    struct sxn_ipv4_endpoint peer = {0x0a000202u, (uint16_t)port, 0};
    struct savanxp_net_tcp_fault fault = {0};
    struct savanxp_net_tcp_stats before = {0}, after = {0};
    struct tcp_worker_test tests[2] = {{port, 19}, {port, 137}};
    long threads[2] = {-1, -1};
    unsigned i;
    check(socket >= 0 && pause >= 0 && device >= 0);
    if (socket < 0 || pause < 0 || device < 0) goto cleanup;
    fault.drop_tx_every = 1;
    check(sxn_device_control(device, NET_IOC_SET_TCP_FAULT, (unsigned long)&fault) == 0);
    check(sxn_socket_connect(socket, &peer) == -SAVANXP_EAGAIN);
    check(sxn_device_control(device, NET_IOC_GET_TCP_STATS, (unsigned long)&before) == 0);
    check(sxn_wait_one(pause, 500) == -SAVANXP_ETIMEDOUT);
    check(sxn_device_control(device, NET_IOC_GET_TCP_STATS, (unsigned long)&after) == 0);
    check(after.retransmits > before.retransmits);
    check(sxn_close(socket) == 0);
    socket = -1;
    check(sxn_device_control(device, NET_IOC_GET_TCP_STATS, (unsigned long)&before) == 0);
    check(sxn_wait_one(pause, 1000) == -SAVANXP_ETIMEDOUT);
    check(sxn_device_control(device, NET_IOC_GET_TCP_STATS, (unsigned long)&after) == 0);
    check(after.retransmits == before.retransmits);
    sxn_log("nativetest: independent SYN progress; last close cancels pending connect");
    fault.drop_tx_every = 3;
    check(sxn_device_control(device, NET_IOC_SET_TCP_FAULT, (unsigned long)&fault) == 0);
    for (i = 0; i < 2; ++i) {
        threads[i] = sxn_thread_create(native_tcp_worker, &tests[i],
                    g_tcp_worker_stacks[i] + sizeof(g_tcp_worker_stacks[i]), 0);
        check(threads[i] >= 0);
    }
    for (i = 0; i < 2; ++i) if (threads[i] >= 0) {
        int32_t status = -1;
        check(sxn_wait_one(threads[i], 60000) == 0);
        check(sxn_thread_exit_code(threads[i], &status) == 0 && status == 0);
        check(sxn_close(threads[i]) == 0);
    }
    sxn_log("nativetest: concurrent native TCP workers preserve distinct streams under loss");
    fault.drop_tx_every = 0;
    check(sxn_device_control(device, NET_IOC_SET_TCP_FAULT, (unsigned long)&fault) == 0);
    socket = sxn_socket_create(SXN_SOCKET_TCP);
    {
        long result = sxn_socket_connect(socket, &peer);
        check(result == 0 || result == -SAVANXP_EAGAIN);
    }
    check(native_tcp_wait(socket, SXN_IO_WRITE) && sxn_socket_status(socket) == 0);
    fault.drop_tx_every = 1;
    check(sxn_device_control(device, NET_IOC_SET_TCP_FAULT, (unsigned long)&fault) == 0);
    check(sxn_write(socket, "z", 1) == 1);
    check(sxn_wait_one(pause, 18000) == -SAVANXP_ETIMEDOUT);
    check(sxn_socket_status(socket) == -SAVANXP_ETIMEDOUT);
    {
        char byte;
        check(sxn_read(socket, &byte, 1) == -SAVANXP_ETIMEDOUT);
        check(sxn_write(socket, "z", 1) == -SAVANXP_ETIMEDOUT);
    }
    check(sxn_close(socket) == 0);
    fault.drop_tx_every = 0;
    check(sxn_device_control(device, NET_IOC_SET_TCP_FAULT, (unsigned long)&fault) == 0);
    sxn_log("nativetest: accepted data timeout retained without consumer polling");
    socket = sxn_socket_create(SXN_SOCKET_TCP);
    {
        long result = sxn_socket_connect(socket, &peer);
        check(result == 0 || result == -SAVANXP_EAGAIN);
    }
    check(native_tcp_wait(socket, SXN_IO_WRITE) && sxn_socket_status(socket) == 0);
    // Cancel a live stream wait while another thread releases its handle.
    {
        struct socket_cancel_test test = {socket, sxn_event_create(0), pause};
        struct sxn_io_interest waits[2] = {{(int32_t)socket, SXN_IO_READ}, {(int32_t)test.cancel, 0}};
        long worker = sxn_thread_create(socket_cancel_worker, &test,
                g_socket_cancel_stack + sizeof(g_socket_cancel_stack), 0);
        int32_t status = -1;
        check(worker >= 0);
        if (worker >= 0) {
            check(sxn_wait_io(waits, 2, 5000) == 1);
            check(sxn_wait_one(worker, 5000) == 0);
            check(sxn_thread_exit_code(worker, &status) == 0 && status == 0);
            check(sxn_close(worker) == 0);
            socket = -1;
        }
        check(sxn_close(test.cancel) == 0);
    }
    sxn_log("nativetest: close during TCP wait retains lifetime until cancellation");
cleanup:
    if (device >= 0) {
        fault.drop_tx_every = 0;
        check(sxn_device_control(device, NET_IOC_SET_TCP_FAULT, (unsigned long)&fault) == 0);
        check(sxn_close(device) == 0);
    }
    if (socket >= 0) check(sxn_close(socket) == 0);
    if (pause >= 0) check(sxn_close(pause) == 0);
}

static void test_native_tcp(unsigned port) {
    long socket = sxn_socket_create(SXN_SOCKET_TCP);
    struct sxn_ipv4_endpoint peer = {0x0a000202u, (uint16_t)port, 0};
    struct sxn_io_interest interest = {(int32_t)socket, SXN_IO_WRITE | SXN_IO_ERROR};
    const char request[] = "BULK 2048\nQUIT\n";
    unsigned char bytes[257];
    unsigned total = 0;
    long result;
    check(socket >= 0);
    result = sxn_socket_connect(socket, &peer);
    check(result == 0 || result == -SAVANXP_EAGAIN);
    check(sxn_wait_io(&interest, 1, 5000) == 0);
    check(sxn_socket_status(socket) == 0);
    check(sxn_socket_status(socket) == 0);
    check(sxn_socket_connect(socket, &peer) == -SAVANXP_EBUSY);
    check(sxn_read(socket, bytes, sizeof(bytes)) == -SAVANXP_EAGAIN);
    check(sxn_read(socket, (void*)1, 1) == -SAVANXP_EINVAL);
    check(sxn_write(socket, (const void*)1, 1) == -SAVANXP_EINVAL);
    interest.interests = SXN_IO_ERROR;
    check(sxn_wait_io(&interest, 1, 0) == -SAVANXP_ETIMEDOUT);
    check(sxn_write(socket, request, sizeof(request) - 1) == sizeof(request) - 1);
    interest.interests = SXN_IO_READ | SXN_IO_ERROR;
    while (total < 2048) {
        unsigned i;
        if (sxn_wait_io(&interest, 1, 5000) != 0) { check(0); break; }
        result = sxn_read(socket, bytes, sizeof(bytes));
        if (result == -SAVANXP_EAGAIN) continue;
        if (result <= 0) { check(0); break; }
        for (i = 0; i < (unsigned)result; ++i)
            check(bytes[i] == (unsigned char)(((total + i) * 31u + 7u) & 255u));
        total += (unsigned)result;
    }
    check(total == 2048);
    check(sxn_wait_io(&interest, 1, 5000) == 0);
    check(sxn_read(socket, bytes, sizeof(bytes)) == 0);
    check(sxn_close(socket) == 0);
}

/* sxndns (include/sxn/sxndns.h) against tools/dns_fixture.py, which the echo
 * server starts: its DNS command gives the port, DNSCOUNT <name> how many
 * questions about a name reached it, which tells a cached answer apart. */
static unsigned dns_control_number(long control, const char* command) {
    struct sxn_io_interest interest = {(int32_t)control, SXN_IO_WRITE | SXN_IO_ERROR};
    unsigned long length = 0;
    unsigned value = 0, digits = 0;
    char byte = 0;
    while (command[length] != '\0') length += 1;
    if (sxn_wait_io(&interest, 1, 5000) != 0 || sxn_write(control, command, length) != (long)length) return 0xFFFFFFFFu;
    interest.interests = SXN_IO_READ | SXN_IO_ERROR;
    while (digits < 8) {
        if (sxn_wait_io(&interest, 1, 5000) != 0 || sxn_read(control, &byte, 1) != 1) return 0xFFFFFFFFu;
        if (byte == '\n') break;
        if (byte < '0' || byte > '9') return 0xFFFFFFFFu;
        value = value * 10u + (unsigned)(byte - '0');
        ++digits;
    }
    return byte == '\n' && digits > 0 ? value : 0xFFFFFFFFu;
}

struct dns_cancel_test { long cancel, delay; };
static unsigned char g_dns_cancel_stack[16384] __attribute__((aligned(16)));
static void dns_cancel_worker(void* argument) {
    struct dns_cancel_test* test = (struct dns_cancel_test*)argument;
    (void)sxn_wait_one(test->delay, 300);
    sxn_thread_exit(sxn_event_set(test->cancel) == 0 ? 0 : 1);
}

static struct sxndns_resolver g_dns_resolver;

static void test_native_dns(unsigned port) {
    struct sxn_ipv4_endpoint peer = {0x0a000202u, (uint16_t)port, 0};
    struct sxn_ipv4_endpoint server, other;
    struct sxndns_resolver* resolver = &g_dns_resolver;
    long control = sxn_socket_create(SXN_SOCKET_TCP);
    long cancel = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    long delay = sxn_event_create(0);
    struct sxn_io_interest interest = {(int32_t)control, SXN_IO_WRITE | SXN_IO_ERROR};
    unsigned dns_port;
    uint32_t ipv4 = 0;
    uint64_t started;
    long result;

    /* Parsing, no network. */
    check(sxndns_parse_ipv4("10.0.2.15", &ipv4) == 0 && ipv4 == 0x0a00020fu);
    check(sxndns_parse_ipv4("10.0.2.256", &ipv4) == -SAVANXP_EINVAL);
    check(sxndns_parse_ipv4("10.0.2", &ipv4) == -SAVANXP_EINVAL);
    check(sxndns_parse_ipv4("10.0.2.1.", &ipv4) == -SAVANXP_EINVAL);
    check(sxndns_parse_server("10.0.2.3", &server) == 0 && server.ipv4 == 0x0a000203u && server.port == 53);
    check(sxndns_parse_server("10.0.2.2:5353", &server) == 0 && server.port == 5353);
    check(sxndns_parse_server("10.0.2.2:0", &server) == -SAVANXP_EINVAL);
    check(sxndns_parse_server("10.0.2.2:65536", &server) == -SAVANXP_EINVAL);
    check(sxndns_parse_server(":53", &server) == -SAVANXP_EINVAL);
    check(sxndns_parse_server("name:53", &server) == -SAVANXP_EINVAL);

    check(control >= 0 && cancel >= 0 && delay >= 0);
    if (control < 0 || cancel < 0 || delay < 0) goto cleanup;
    result = sxn_socket_connect(control, &peer);
    check(result == 0 || result == -SAVANXP_EAGAIN);
    check(sxn_wait_io(&interest, 1, 5000) == 0 && sxn_socket_status(control) == 0);
    dns_port = dns_control_number(control, "DNS\n");
    check(dns_port > 0 && dns_port <= 65535);
    if (dns_port == 0 || dns_port > 65535) goto cleanup;

    sxndns_init(resolver);
    check(resolver->use_system_server && resolver->server.ipv4 == SXNDNS_DEFAULT_SERVER &&
        resolver->server.port == SXNDNS_DEFAULT_PORT);
    server.ipv4 = 0x0a000202u;
    server.port = (uint16_t)dns_port;
    server.reserved = 0;
    sxndns_set_server(resolver, &server);

    /* Numeric addresses and bad names never reach the server. */
    check(sxndns_resolve(resolver, "10.1.2.3", -1, &ipv4) == 0 && ipv4 == 0x0a010203u);
    check(sxndns_resolve(resolver, "a..savanxp", -1, &ipv4) == SXNDNS_ERROR_BAD_NAME);
    check(sxndns_resolve(resolver, "a b.savanxp", -1, &ipv4) == SXNDNS_ERROR_BAD_NAME);

    /* An answer, then the same name from the cache in another spelling. */
    ipv4 = 0;
    check(sxndns_resolve(resolver, "test.savanxp", -1, &ipv4) == 0 && ipv4 == 0x0a000202u);
    check(dns_control_number(control, "DNSCOUNT test.savanxp\n") == 1);
    ipv4 = 0;
    check(sxndns_resolve(resolver, "TEST.SavanXP.", -1, &ipv4) == 0 && ipv4 == 0x0a000202u);
    check(dns_control_number(control, "DNSCOUNT test.savanxp\n") == 1);
    sxn_log("nativetest: sxndns answers and caches by normalized name");

    /* Aliases: in one reply, across two questions, and a loop. */
    ipv4 = 0;
    check(sxndns_resolve(resolver, "alias.savanxp", -1, &ipv4) == 0 && ipv4 == 0x0a000202u);
    ipv4 = 0;
    check(sxndns_resolve(resolver, "chain.savanxp", -1, &ipv4) == 0 && ipv4 == 0x0a000202u);
    check(dns_control_number(control, "DNSCOUNT chain.savanxp\n") == 1);
    check(sxndns_resolve(resolver, "loop1.savanxp", -1, &ipv4) == SXNDNS_ERROR_BAD_REPLY);
    sxn_log("nativetest: sxndns follows CNAME chains and refuses loops");

    /* Truncated over UDP, assembled over TCP from pieces. */
    ipv4 = 0;
    check(sxndns_resolve(resolver, "big.savanxp", -1, &ipv4) == 0 && ipv4 == 0x0a00020au);
    check(dns_control_number(control, "DNSCOUNT big.savanxp\n") == 2);
    sxn_log("nativetest: sxndns falls back to TCP for a truncated reply");

    /* A forged reply from another port loses to the server's own. */
    ipv4 = 0;
    check(sxndns_resolve(resolver, "spoof.savanxp", -1, &ipv4) == 0 && ipv4 == 0x0a00020bu);
    sxn_log("nativetest: sxndns believes only the server's address and port");

    /* Each failure says what it is. */
    check(sxndns_resolve(resolver, "nosuch.savanxp", -1, &ipv4) == SXNDNS_ERROR_NO_SUCH_NAME);
    check(sxndns_resolve(resolver, "servfail.savanxp", -1, &ipv4) == SXNDNS_ERROR_SERVER_FAILURE);
    check(sxndns_resolve(resolver, "empty.savanxp", -1, &ipv4) == SXNDNS_ERROR_NO_ADDRESS);
    check(sxndns_resolve(resolver, "garbage.savanxp", -1, &ipv4) == SXNDNS_ERROR_BAD_REPLY);
    started = sxn_clock_ns();
    check(sxndns_resolve(resolver, "silent.savanxp", -1, &ipv4) == SXNDNS_ERROR_TIMEOUT);
    check(sxn_clock_ns() - started >= 3500000000ull && sxn_clock_ns() - started < 6000000000ull);
    check(dns_control_number(control, "DNSCOUNT silent.savanxp\n") == 2);
    sxn_log("nativetest: sxndns reports NXDOMAIN, SERVFAIL, no address, bad replies and timeouts");

    /* A one-second TTL expires; an answer kept until then is not asked again. */
    check(sxndns_resolve(resolver, "short.savanxp", -1, &ipv4) == 0 && ipv4 == 0x0a000209u);
    check(sxndns_resolve(resolver, "short.savanxp", -1, &ipv4) == 0);
    check(dns_control_number(control, "DNSCOUNT short.savanxp\n") == 1);
    check(sxn_wait_one(delay, 1500) == -SAVANXP_ETIMEDOUT);
    check(sxndns_resolve(resolver, "short.savanxp", -1, &ipv4) == 0 && ipv4 == 0x0a000209u);
    check(dns_control_number(control, "DNSCOUNT short.savanxp\n") == 2);

    /* The same server keeps the cache; another one empties it. */
    sxndns_set_server(resolver, &server);
    check(sxndns_resolve(resolver, "test.savanxp", -1, &ipv4) == 0);
    check(dns_control_number(control, "DNSCOUNT test.savanxp\n") == 1);
    other = server;
    other.port = (uint16_t)(dns_port == 65535 ? 65534 : dns_port + 1);
    sxndns_set_server(resolver, &other);
    sxndns_set_server(resolver, &server);
    check(sxndns_resolve(resolver, "test.savanxp", -1, &ipv4) == 0 && ipv4 == 0x0a000202u);
    check(dns_control_number(control, "DNSCOUNT test.savanxp\n") == 2);
    sxn_log("nativetest: sxndns honours TTLs and empties its cache for a new server");

    /* Cancellation: a set event stops a question before it is sent, still
     * lets a cached answer through, and interrupts one already waiting. */
    check(sxn_event_set(cancel) == 0);
    check(sxndns_resolve(resolver, "test.savanxp", cancel, &ipv4) == 0);
    check(sxndns_resolve(resolver, "nosuch2.savanxp", cancel, &ipv4) == SXNDNS_ERROR_CANCELLED);
    check(dns_control_number(control, "DNSCOUNT nosuch2.savanxp\n") == 0);
    check(sxn_event_reset(cancel) == 0);
    {
        struct dns_cancel_test test = {cancel, delay};
        long worker = sxn_thread_create(dns_cancel_worker, &test,
                g_dns_cancel_stack + sizeof(g_dns_cancel_stack), 0);
        int32_t status = -1;
        check(worker >= 0);
        if (worker >= 0) {
            started = sxn_clock_ns();
            check(sxndns_resolve(resolver, "silent.savanxp", cancel, &ipv4) == SXNDNS_ERROR_CANCELLED);
            check(sxn_clock_ns() - started < 1500000000ull);
            check(sxn_wait_one(worker, 5000) == 0);
            check(sxn_thread_exit_code(worker, &status) == 0 && status == 0);
            check(sxn_close(worker) == 0);
        }
    }
    sxn_log("nativetest: sxndns cancels through a manual-reset event");

    /* A zero endpoint restores automatic DNS and drops the override's answers. */
    struct sxn_ipv4_endpoint automatic = {0};
    sxndns_set_server(resolver, &automatic);
    check(resolver->use_system_server && resolver->server.port == SXNDNS_DEFAULT_PORT &&
        resolver->cache[0].name[0] == '\0');
    sxndns_set_server(resolver, &server);
    check(!resolver->use_system_server && resolver->server.ipv4 == server.ipv4 &&
        resolver->server.port == server.port);
cleanup:
    if (control >= 0) check(sxn_close(control) == 0);
    if (cancel >= 0) check(sxn_close(cancel) == 0);
    if (delay >= 0) check(sxn_close(delay) == 0);
}

/* sxnhttp (include/sxn/sxnhttp.h) against tools/http_fixture.py, which the
 * echo server starts: one path per case, every response sent in pieces. */
static struct sxnhttp_client g_http_client;
static unsigned char g_http_body[4096];
static struct sxnhttp_response g_http_response;
static unsigned g_http_phases;

static void http_progress(void* user, enum sxnhttp_phase phase, const char* host, uint64_t received,
                          uint64_t expected) {
    (void)user;
    (void)host;
    (void)received;
    (void)expected;
    g_http_phases |= 1u << phase;
}

static long http_fetch(unsigned port, const char* host, const char* path, long cancel,
                       uint32_t total_ms, uint32_t idle_ms) {
    char url[SXNHTTP_URL_CAP];
    struct sxnhttp_request request;
    long result;
    snprintf(url, sizeof(url), "http://%s:%u%s", host, port, path);
    memset(&request, 0, sizeof(request));
    request.url = url;
    request.cancel = cancel;
    request.total_ms = total_ms;
    request.idle_ms = idle_ms;
    request.progress = http_progress;
    memset(&g_http_response, 0, sizeof(g_http_response));
    g_http_response.body = g_http_body;
    g_http_response.body_capacity = sizeof(g_http_body) - 1;
    result = sxnhttp_get(&g_http_client, &request, &g_http_response);
    g_http_body[g_http_response.body_length] = 0;
    return result;
}

static int http_body_is(const char* text) {
    return g_http_response.body_length == strlen(text) &&
           memcmp(g_http_body, text, g_http_response.body_length) == 0;
}

static int http_body_has(const char* text) {
    return strstr((const char*)g_http_body, text) != 0;
}

/* Downloads: a body of several megabytes through a sink, byte-exact against
 * the SHA-256 the host computed (tools/http_fixture.py's blob). The digest
 * is here because nativetest links no OpenSSL. */
struct sha256 {
    uint32_t state[8];
    uint64_t length;
    unsigned char block[64];
    size_t used;
};

static const uint32_t g_sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t sha256_rotr(uint32_t value, unsigned count) { return (value >> count) | (value << (32 - count)); }

static void sha256_block(struct sha256* sha, const unsigned char* block) {
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t)block[i * 4] << 24 | (uint32_t)block[i * 4 + 1] << 16 | (uint32_t)block[i * 4 + 2] << 8 |
               block[i * 4 + 3];
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = sha256_rotr(w[i - 15], 7) ^ sha256_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = sha256_rotr(w[i - 2], 17) ^ sha256_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(v, sha->state, sizeof(v));
    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = v[7] + (sha256_rotr(v[4], 6) ^ sha256_rotr(v[4], 11) ^ sha256_rotr(v[4], 25)) +
                      ((v[4] & v[5]) ^ (~v[4] & v[6])) + g_sha256_k[i] + w[i];
        uint32_t t2 = (sha256_rotr(v[0], 2) ^ sha256_rotr(v[0], 13) ^ sha256_rotr(v[0], 22)) +
                      ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof(v[0]));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; ++i) sha->state[i] += v[i];
}

static void sha256_init(struct sha256* sha) {
    static const uint32_t initial[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memset(sha, 0, sizeof(*sha));
    memcpy(sha->state, initial, sizeof(initial));
}

static void sha256_update(struct sha256* sha, const unsigned char* bytes, size_t length) {
    sha->length += length;
    while (length > 0) {
        size_t take = 64 - sha->used < length ? 64 - sha->used : length;
        memcpy(sha->block + sha->used, bytes, take);
        sha->used += take;
        bytes += take;
        length -= take;
        if (sha->used == 64) {
            sha256_block(sha, sha->block);
            sha->used = 0;
        }
    }
}

/* The digest as 64 lowercase hex digits. */
static void sha256_hex(struct sha256* sha, char out[65]) {
    const uint64_t bits = sha->length * 8u;
    unsigned char pad = 0x80, zero = 0, size[8];
    for (int i = 0; i < 8; ++i) size[i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_update(sha, &pad, 1);
    while (sha->used != 56) sha256_update(sha, &zero, 1);
    sha256_update(sha, size, 8);
    for (int i = 0; i < 8; ++i) snprintf(out + i * 8, 9, "%08x", (unsigned)sha->state[i]);
}

#define DOWNLOAD_BLOB_SIZE (3u * 1024u * 1024u + 517u) /* tools/http_fixture.py BLOB_SIZE */
#define DOWNLOAD_SLOW_SIZE (256u * 1024u)

struct download_test {
    struct sha256 sha;
    uint64_t taken;
    unsigned sink_calls;
    unsigned heads;
    int stop_at_head;
    long fail_after; /* the sink fails once it has taken this many bytes; 0 never */
    int head_status;
    uint64_t head_length;
    unsigned head_flags;
    int head_attachment;
    char head_filename[SXNHTTP_FILENAME_CAP];
    char head_url[SXNHTTP_URL_CAP];
    uint64_t expected_seen;
};

static struct download_test g_download;
static unsigned char g_slow_body[DOWNLOAD_SLOW_SIZE + 1];

static long download_sink(void* user, const unsigned char* bytes, size_t length) {
    struct download_test* test = user;
    test->sink_calls += 1;
    if (test->fail_after != 0 && test->taken >= (uint64_t)test->fail_after) return -1;
    sha256_update(&test->sha, bytes, length);
    test->taken += length;
    return 0;
}

static int download_head(void* user, const struct sxnhttp_response* response) {
    struct download_test* test = user;
    test->heads += 1;
    test->head_status = response->status;
    test->head_length = response->content_length;
    test->head_flags = response->flags;
    test->head_attachment = response->attachment;
    memcpy(test->head_filename, response->filename, sizeof(test->head_filename));
    memcpy(test->head_url, response->url, sizeof(test->head_url));
    return test->stop_at_head;
}

static void download_progress(void* user, enum sxnhttp_phase phase, const char* host, uint64_t received,
                              uint64_t expected) {
    struct download_test* test = user;
    (void)host;
    (void)received;
    if (phase == SXNHTTP_PHASE_RECEIVING && expected != 0) test->expected_seen = expected;
}

/* GETs `path` into the sink, or with `buffered` into g_http_body (2: into
 * g_slow_body, which holds /blob-slow whole), with the head callback; the
 * digest of what the sink took goes into `hex`. */
static long download(unsigned port, const char* path, int buffered, uint32_t total_ms, char hex[65]) {
    char url[SXNHTTP_URL_CAP];
    struct sxnhttp_request request;
    long result;
    struct download_test keep = g_download;

    memset(&g_download, 0, sizeof(g_download));
    g_download.stop_at_head = keep.stop_at_head;
    g_download.fail_after = keep.fail_after;
    sha256_init(&g_download.sha);
    snprintf(url, sizeof(url), "http://10.0.2.2:%u%s", port, path);
    memset(&request, 0, sizeof(request));
    request.url = url;
    request.cancel = -1;
    request.total_ms = total_ms;
    request.user = &g_download;
    request.head = download_head;
    request.progress = download_progress;
    if (!buffered) request.sink = download_sink;
    memset(&g_http_response, 0, sizeof(g_http_response));
    if (buffered) {
        g_http_response.body = buffered == 2 ? g_slow_body : g_http_body;
        g_http_response.body_capacity = buffered == 2 ? sizeof(g_slow_body) : sizeof(g_http_body) - 1;
    }
    result = sxnhttp_get(&g_http_client, &request, &g_http_response);
    sha256_hex(&g_download.sha, hex);
    return result;
}

static void test_native_download(unsigned port) {
    char expected[65], hex[65];
    uint64_t started;

    /* The host's word for what the blob is. */
    check(http_fetch(port, "10.0.2.2", "/blob.sha256", -1, 0, 0) == 0 && g_http_response.body_length == 64);
    memcpy(expected, g_http_body, 64);
    expected[64] = 0;
    {
        struct sha256 empty;
        sha256_init(&empty);
        sha256_hex(&empty, hex);
        check(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    }

    /* Every framing, past any buffer, byte-exact. */
    check(download(port, "/blob", 0, 0, hex) == 0 && strcmp(hex, expected) == 0);
    check(g_download.taken == DOWNLOAD_BLOB_SIZE && g_http_response.body_length == DOWNLOAD_BLOB_SIZE);
    check(g_download.heads == 1 && g_download.head_status == 200 && g_download.head_length == DOWNLOAD_BLOB_SIZE);
    check((g_download.head_flags & SXNHTTP_RESPONSE_LENGTH) != 0 && !g_download.head_attachment);
    check((g_http_response.flags & (SXNHTTP_RESPONSE_CUT | SXNHTTP_RESPONSE_HEAD_ONLY)) == 0);
    check(strcmp(g_http_response.content_type, "application/octet-stream") == 0);
    check(g_download.expected_seen == DOWNLOAD_BLOB_SIZE && g_download.sink_calls > 1);
    check(download(port, "/blob-close", 0, 0, hex) == 0 && strcmp(hex, expected) == 0);
    check(g_download.taken == DOWNLOAD_BLOB_SIZE && (g_download.head_flags & SXNHTTP_RESPONSE_LENGTH) == 0);
    check(g_download.expected_seen == 0);
    check(download(port, "/blob-chunked", 0, 0, hex) == 0 && strcmp(hex, expected) == 0);
    check(g_download.taken == DOWNLOAD_BLOB_SIZE && (g_download.head_flags & SXNHTTP_RESPONSE_LENGTH) == 0);
    check(download(port, "/blob-attachment", 0, 0, hex) == 0 && strcmp(hex, expected) == 0);
    check(g_download.head_attachment && strcmp(g_download.head_filename, "savanxp blob.bin") == 0);
    check(g_http_response.attachment && strcmp(g_http_response.filename, "savanxp blob.bin") == 0);
    check(strcmp(g_http_response.content_type, "text/plain") == 0);
    sxn_log("nativetest: sxnhttp streams a multi-megabyte body byte-exact: length, close, chunked, attachment");

    /* Cut short: the sink saw half, and the load says it was truncated. */
    check(download(port, "/blob-short", 0, 0, hex) == SXNHTTP_ERROR_TRUNCATED);
    check(g_download.taken == DOWNLOAD_BLOB_SIZE / 2);
    /* The sink's refusal stops the load. */
    g_download.fail_after = 100000;
    check(download(port, "/blob", 0, 0, hex) == SXNHTTP_ERROR_SINK && g_download.taken >= 100000 &&
          g_download.taken < DOWNLOAD_BLOB_SIZE);
    g_download.fail_after = 0;
    /* The head callback stops before any of the body: a page or a file? */
    g_download.stop_at_head = 1;
    started = sxn_clock_ns();
    check(download(port, "/blob", 0, 0, hex) == 0 && g_download.heads == 1 && g_download.sink_calls == 0);
    check((g_http_response.flags & SXNHTTP_RESPONSE_HEAD_ONLY) != 0 && g_http_response.body_length == 0);
    check(g_http_response.content_length == DOWNLOAD_BLOB_SIZE && g_http_response.status == 200);
    check(sxn_clock_ns() - started < 3000000000ull);
    g_download.stop_at_head = 0;
    /* Through redirects, the head is the last hop's, once. */
    check(download(port, "/redirect-relative", 1, 0, hex) == 0 && g_download.heads == 1);
    check(g_download.head_status == 200 && strstr(g_download.head_url, "/length?from=redirect") != 0);
    check(g_http_response.body_length == 11 && memcmp(g_http_body, "length body", 11) == 0);
    /* An error page has a head; a redirect that leads nowhere has none. */
    check(download(port, "/redirect-none", 1, 0, hex) == SXNHTTP_ERROR_BAD_REDIRECT && g_download.heads == 0);
    check(download(port, "/notfound", 1, 0, hex) == 0 && g_download.heads == 1 && g_download.head_status == 404);
    sxn_log("nativetest: sxnhttp's head callback and sink: truncation, refusal, stop at the head, redirects");

    /* The navigation total holds a page, not a download's body. */
    check(download(port, "/blob-slow", 0, 1500, hex) == 0 && g_download.taken == DOWNLOAD_SLOW_SIZE);
    started = sxn_clock_ns();
    check(download(port, "/blob-slow", 2, 1500, hex) == SXNHTTP_ERROR_TIMEOUT);
    check(sxn_clock_ns() - started < 3000000000ull);
    sxn_log("nativetest: sxnhttp holds a page to the total budget and a download only to the idle one");
}

static void test_native_http(unsigned port) {
    struct sxn_ipv4_endpoint peer = {0x0a000202u, (uint16_t)port, 0};
    struct sxn_ipv4_endpoint dns = {0x0a000202u, 0, 0};
    long control = sxn_socket_create(SXN_SOCKET_TCP);
    long cancel = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    long delay = sxn_event_create(0);
    struct sxn_io_interest interest = {(int32_t)control, SXN_IO_WRITE | SXN_IO_ERROR};
    char expected[96];
    unsigned http_port, refused_port;
    uint64_t started;
    long result;

    check(control >= 0 && cancel >= 0 && delay >= 0);
    if (control < 0 || cancel < 0 || delay < 0) goto cleanup;
    result = sxn_socket_connect(control, &peer);
    check(result == 0 || result == -SAVANXP_EAGAIN);
    check(sxn_wait_io(&interest, 1, 5000) == 0 && sxn_socket_status(control) == 0);
    http_port = dns_control_number(control, "HTTP\n");
    dns.port = (uint16_t)dns_control_number(control, "DNS\n");
    refused_port = dns_control_number(control, "REFUSE\n");
    check(http_port > 0 && http_port <= 65535 && dns.port != 0 && refused_port > 0 && refused_port <= 65535);
    if (http_port == 0 || http_port > 65535 || dns.port == 0) goto cleanup;
    sxndns_init(&g_dns_resolver);
    sxndns_set_server(&g_dns_resolver, &dns);
    sxnhttp_client_init(&g_http_client, &g_dns_resolver);

    /* Bodies framed every way, sent in pieces. */
    g_http_phases = 0;
    check(http_fetch(http_port, "10.0.2.2", "/length", -1, 0, 0) == 0);
    check(g_http_response.status == 200 && http_body_is("length body"));
    check(strcmp(g_http_response.content_type, "text/html") == 0);
    snprintf(expected, sizeof(expected), "http://10.0.2.2:%u/length", http_port);
    check(strcmp(g_http_response.url, expected) == 0 && g_http_response.redirects == 0);
    check(g_http_phases == ((1u << SXNHTTP_PHASE_RESOLVING) | (1u << SXNHTTP_PHASE_CONNECTING) |
                            (1u << SXNHTTP_PHASE_WAITING) | (1u << SXNHTTP_PHASE_RECEIVING)));
    check(http_fetch(http_port, "10.0.2.2", "/chunked", -1, 0, 0) == 0 && http_body_is("chunked body"));
    check(http_fetch(http_port, "10.0.2.2", "/close", -1, 0, 0) == 0 && http_body_is("close-delimited body"));
    check(http_fetch(http_port, "10.0.2.2", "/interim", -1, 0, 0) == 0 && http_body_is("interim"));
    check(http_fetch(http_port, "10.0.2.2", "/type", -1, 0, 0) == 0 &&
          strcmp(g_http_response.content_type, "text/plain; charset=utf-8") == 0);
    check(http_fetch(http_port, "10.0.2.2", "/notfound", -1, 0, 0) == 0 &&
          g_http_response.status == 404 && http_body_is("missing"));
    sxn_log("nativetest: sxnhttp reads length, chunked and close-delimited bodies in pieces");

    /* The request this client sends. */
    check(http_fetch(http_port, "10.0.2.2", "/echo", -1, 0, 0) == 0);
    check(http_body_has("GET /echo HTTP/1.1\r\n") && http_body_has("Accept-Encoding: identity\r\n") &&
          http_body_has("Connection: close\r\n"));
    snprintf(expected, sizeof(expected), "Host: 10.0.2.2:%u\r\n", http_port);
    check(http_body_has(expected));

    /* The body cap: what fits is kept, and the response says it was cut. */
    check(http_fetch(http_port, "10.0.2.2", "/big", -1, 0, 0) == 0);
    check(g_http_response.body_length == sizeof(g_http_body) - 1 &&
          (g_http_response.flags & SXNHTTP_RESPONSE_CUT) != 0);
    {
        size_t i;
        for (i = 0; i < g_http_response.body_length; ++i)
            if (g_http_body[i] != (unsigned char)((i * 31u + 7u) & 255u)) break;
        check(i == g_http_response.body_length);
    }
    sxn_log("nativetest: sxnhttp sends Host, identity and close, and cuts at its capacity");

    /* Responses that are wrong fail, each its own way. */
    check(http_fetch(http_port, "10.0.2.2", "/both", -1, 0, 0) == SXNHTTP_ERROR_BAD_FRAMING);
    check(http_fetch(http_port, "10.0.2.2", "/twolengths", -1, 0, 0) == SXNHTTP_ERROR_BAD_FRAMING);
    check(http_fetch(http_port, "10.0.2.2", "/short", -1, 0, 0) == SXNHTTP_ERROR_TRUNCATED);
    check(http_fetch(http_port, "10.0.2.2", "/chunk-short", -1, 0, 0) == SXNHTTP_ERROR_TRUNCATED);
    check(http_fetch(http_port, "10.0.2.2", "/reset", -1, 0, 0) == SXNHTTP_ERROR_TRUNCATED);
    check(http_fetch(http_port, "10.0.2.2", "/badchunk", -1, 0, 0) == SXNHTTP_ERROR_BAD_RESPONSE);
    check(http_fetch(http_port, "10.0.2.2", "/bigheader", -1, 0, 0) == SXNHTTP_ERROR_HEADERS_TOO_LARGE);
    check(http_fetch(http_port, "10.0.2.2", "/gzip", -1, 0, 0) == SXNHTTP_ERROR_UNSUPPORTED_ENCODING);
    sxn_log("nativetest: sxnhttp refuses contradictory, truncated and malformed responses");

    /* Redirects: relative, five allowed, the sixth refused; never to a file,
     * never to https in a program without TLS (nativetest links no
     * sxnhttp_tls.c; httpstest covers https), never without a Location. */
    check(http_fetch(http_port, "10.0.2.2", "/redirect-relative", -1, 0, 0) == 0);
    snprintf(expected, sizeof(expected), "http://10.0.2.2:%u/length?from=redirect", http_port);
    check(strcmp(g_http_response.url, expected) == 0 && g_http_response.redirects == 1 &&
          http_body_is("length body"));
    check(http_fetch(http_port, "10.0.2.2", "/redirect-chain/5", -1, 0, 0) == 0 &&
          g_http_response.redirects == 5 && http_body_is("chain end"));
    check(http_fetch(http_port, "10.0.2.2", "/redirect-chain/6", -1, 0, 0) == SXNHTTP_ERROR_TOO_MANY_REDIRECTS);
    check(http_fetch(http_port, "10.0.2.2", "/redirect-file", -1, 0, 0) == SXNHTTP_ERROR_BAD_REDIRECT);
    check(http_fetch(http_port, "10.0.2.2", "/redirect-https", -1, 0, 0) == SXNHTTP_ERROR_UNSUPPORTED_SCHEME);
    check(http_fetch(http_port, "10.0.2.2", "/redirect-none", -1, 0, 0) == SXNHTTP_ERROR_BAD_REDIRECT);
    sxn_log("nativetest: sxnhttp follows relative redirects up to five and refuses the rest");

    /* Names, refusals and URLs that are not http. */
    check(http_fetch(http_port, "test.savanxp", "/length", -1, 0, 0) == 0 && http_body_is("length body"));
    check(http_fetch(http_port, "nosuch.savanxp", "/", -1, 0, 0) == SXNHTTP_ERROR_DNS &&
          g_http_response.dns_error == SXNDNS_ERROR_NO_SUCH_NAME);
    check(http_fetch(refused_port, "10.0.2.2", "/", -1, 0, 0) == SXNHTTP_ERROR_CONNECT);
    {
        struct sxnhttp_request request;
        memset(&request, 0, sizeof(request));
        request.cancel = -1;
        g_http_response.body = g_http_body;
        g_http_response.body_capacity = sizeof(g_http_body) - 1;
        request.url = "https://test.savanxp/";
        check(sxnhttp_get(&g_http_client, &request, &g_http_response) == SXNHTTP_ERROR_UNSUPPORTED_SCHEME);
        request.url = "ftp://test.savanxp/";
        check(sxnhttp_get(&g_http_client, &request, &g_http_response) == SXNHTTP_ERROR_BAD_URL);
    }

    /* Budgets: the whole navigation, and the silence between two reads. */
    started = sxn_clock_ns();
    check(http_fetch(http_port, "10.0.2.2", "/trickle", -1, 2000, 0) == SXNHTTP_ERROR_TIMEOUT);
    check(sxn_clock_ns() - started >= 1900000000ull && sxn_clock_ns() - started < 4000000000ull);
    started = sxn_clock_ns();
    check(http_fetch(http_port, "10.0.2.2", "/silent", -1, 0, 1500) == SXNHTTP_ERROR_TIMEOUT);
    check(sxn_clock_ns() - started >= 1400000000ull && sxn_clock_ns() - started < 3500000000ull);
    sxn_log("nativetest: sxnhttp keeps its total and idle budgets");

    /* Cancellation from another thread, in the middle of a body. */
    {
        struct dns_cancel_test test = {cancel, delay};
        long worker = sxn_thread_create(dns_cancel_worker, &test,
                g_dns_cancel_stack + sizeof(g_dns_cancel_stack), 0);
        int32_t status = -1;
        check(worker >= 0);
        if (worker >= 0) {
            started = sxn_clock_ns();
            check(http_fetch(http_port, "10.0.2.2", "/trickle", cancel, 0, 0) == SXNHTTP_ERROR_CANCELLED);
            check(sxn_clock_ns() - started < 1500000000ull);
            check(sxn_wait_one(worker, 5000) == 0);
            check(sxn_thread_exit_code(worker, &status) == 0 && status == 0);
            check(sxn_close(worker) == 0);
        }
    }
    sxn_log("nativetest: sxnhttp cancels through a manual-reset event");
    test_native_download(http_port);
cleanup:
    if (control >= 0) check(sxn_close(control) == 0);
    if (cancel >= 0) check(sxn_close(cancel) == 0);
    if (delay >= 0) check(sxn_close(delay) == 0);
}

/* The kernel generator (docs/kernel/RANDOM.md) on a machine with virtio-rng:
 * seeded, its limits, and output that looks like noise. A statistical check
 * proves little about a CSPRNG; it catches an output stuck on a pattern, a
 * zeroed buffer or a copy that skipped bytes. */
static unsigned char g_random_bytes[SXN_RANDOM_MAX + 1];

static void test_random(void) {
    struct sxn_random_status status;
    unsigned counts[256];
    unsigned char first[32], second[32];
    unsigned i, round, zero = 0;

    memset(&status, 0, sizeof(status));
    check(sxn_random_status(&status) == 0);
    check(status.seeded == 1 && (status.sources & SXN_RANDOM_SOURCE_VIRTIO_RNG) != 0);
    check(status.reseeds >= 1);
    check(sxn_random_status((struct sxn_random_status*)1) == -SAVANXP_EINVAL);

    check(sxn_random_bytes(g_random_bytes, 0) == 0);
    check(sxn_random_bytes(g_random_bytes, SXN_RANDOM_MAX) == (long)SXN_RANDOM_MAX);
    check(sxn_random_bytes(g_random_bytes, SXN_RANDOM_MAX + 1) == -SAVANXP_EINVAL);
    check(sxn_random_bytes((void*)1, 16) == -SAVANXP_EINVAL);
    check(sxn_trap(SXN_SYS_RANDOM_BYTES, (unsigned long)g_random_bytes, 16, 1) == -SAVANXP_EINVAL);

    check(sxn_random_bytes(first, sizeof(first)) == (long)sizeof(first));
    check(sxn_random_bytes(second, sizeof(second)) == (long)sizeof(second));
    check(memcmp(first, second, sizeof(first)) != 0);

    /* 64 KiB: every byte value about 256 times. */
    memset(counts, 0, sizeof(counts));
    for (round = 0; round < 16; ++round) {
        memset(g_random_bytes, 0, SXN_RANDOM_MAX);
        check(sxn_random_bytes(g_random_bytes, SXN_RANDOM_MAX) == (long)SXN_RANDOM_MAX);
        for (i = 0; i < SXN_RANDOM_MAX; ++i) counts[g_random_bytes[i]] += 1;
    }
    for (i = 0; i < 256; ++i) {
        if (counts[i] < 150 || counts[i] > 370) zero += 1;
    }
    check(zero == 0);
    sxn_log("nativetest: random bytes from a seeded generator");
}

/* `nativetest random-unseeded`: a machine with no entropy source at all. The
 * generator must say so and hand out nothing. */
/* DEVICE_SNAPSHOT (D1 of docs/roadmaps/open/DRIVERS_ROADMAP.md): the
 * hardware inventory Device Manager lists. The scenario boots from a disk, so
 * some storage controller is started, and since D3 it lists the range its
 * driver claimed, with its length, and the system disk's controller is held
 * by block:: (a session, since the references); whatever else QEMU attached
 * only has to keep the inventory's rules. */
static struct sxn_device_info g_devices[512];

static void test_device_snapshot(void) {
    long count = sxn_device_snapshot(0, 0);
    long total;
    long index;
    long other;
    int storage_started = 0;
    int storage_claimed = 0;
    int storage_held = 0;
    int pci_seen = 0;

    check(count >= 2);
    if (count < 2 || count > 512) {
        return;
    }
    memset(g_devices, 0xa5, sizeof(g_devices));
    total = sxn_device_snapshot(g_devices, 512);
    check(total == count);
    if (total != count) {
        return;
    }
    check(g_devices[0].bus == SXN_DEVICE_BUS_ROOT && g_devices[0].device_class == SXN_DEVICE_CLASS_COMPUTER &&
        g_devices[0].parent_id == 0u && g_devices[0].state == SXN_DEVICE_STARTED);
    for (index = 0; index < total; ++index) {
        const struct sxn_device_info* device = &g_devices[index];
        int parent_before = index == 0;

        check(device->id != 0u && device->generation == g_devices[0].generation);
        for (other = 0; other < total; ++other) {
            if (other != index) {
                check(g_devices[other].id != device->id);
            }
            if (other < index && g_devices[other].id == device->parent_id) {
                parent_before = 1;
            }
        }
        check(parent_before);
        check(device->state == SXN_DEVICE_UNBOUND || device->state == SXN_DEVICE_STARTED ||
            device->state == SXN_DEVICE_FAILED);
        /* Everything started has a driver but the computer itself. */
        check(device->state != SXN_DEVICE_STARTED || (device->reason == SXN_DEVICE_REASON_NONE &&
            (device->driver[0] != '\0' || device->bus == SXN_DEVICE_BUS_ROOT)));
        check(device->state != SXN_DEVICE_FAILED || device->reason == SXN_DEVICE_REASON_START_FAILED);
        check(device->state != SXN_DEVICE_UNBOUND || device->reason != SXN_DEVICE_REASON_NONE);
        check(device->resource_count <= SXN_DEVICE_MAX_RESOURCES);
        /* Holders are counted on started PCI functions alone. */
        check((device->handles | device->sessions | device->requests | device->callbacks) == 0u ||
            (device->bus == SXN_DEVICE_BUS_PCI && device->state == SXN_DEVICE_STARTED));
        for (other = 0; other < (long)device->resource_count && other < (long)SXN_DEVICE_MAX_RESOURCES; ++other) {
            const struct sxn_device_resource* resource = &device->resources[other];

            /* A claimed range has the length its driver measured. */
            check((resource->flags & SXN_DEVICE_RESOURCE_CLAIMED) == 0u || resource->length != 0u);
            if (device->device_class == SXN_DEVICE_CLASS_STORAGE && device->state == SXN_DEVICE_STARTED &&
                (resource->flags & SXN_DEVICE_RESOURCE_CLAIMED) != 0u &&
                resource->kind != SXN_DEVICE_RESOURCE_IRQ) {
                storage_claimed = 1;
            }
        }
        check(memchr(device->name, '\0', sizeof(device->name)) != 0 &&
            memchr(device->driver, '\0', sizeof(device->driver)) != 0 &&
            memchr(device->location, '\0', sizeof(device->location)) != 0);
        if (device->bus == SXN_DEVICE_BUS_PCI) {
            static const char digits[] = "0123456789abcdef";
            char location[16];

            pci_seen = 1;
            check(device->vendor_id != 0xffffu && device->vendor_id != 0u);
            memcpy(location, "PCI 00:00.0", 12);
            location[4] = digits[device->bus_number >> 4];
            location[5] = digits[device->bus_number & 15];
            location[7] = digits[device->device_number >> 4];
            location[8] = digits[device->device_number & 15];
            location[10] = digits[device->function_number & 15];
            check(streq(device->location, location));
            if (device->device_class == SXN_DEVICE_CLASS_STORAGE && device->state == SXN_DEVICE_STARTED) {
                storage_started = 1;
                storage_held |= device->sessions != 0u;
            }
        }
    }
    check(pci_seen && storage_started && storage_claimed && storage_held);

    /* A caller built before the holders passes the v1 size: each record is
     * cut there, so the holders it has no room for are never written. */
    memset(g_devices, 0xa5, sizeof(g_devices));
    check(sxn_trap(SXN_SYS_DEVICE_SNAPSHOT, (unsigned long)g_devices, 1, SXN_DEVICE_INFO_V1_SIZE) == count);
    check(g_devices[0].bus == SXN_DEVICE_BUS_ROOT && g_devices[0].handles == 0xa5a5a5a5u &&
        g_devices[0].callbacks == 0xa5a5a5a5u);
    check(SXN_DEVICE_INFO_V2_SIZE == sizeof(g_devices[0]) && SXN_DEVICE_INFO_V2_SIZE > SXN_DEVICE_INFO_V1_SIZE);

    /* Short of room: the count, and only what fits. */
    memset(g_devices, 0xa5, sizeof(g_devices));
    check(sxn_device_snapshot(g_devices, 1) == count);
    check(g_devices[0].bus == SXN_DEVICE_BUS_ROOT && g_devices[1].id == 0xa5a5a5a5u);
    check(sxn_trap(SXN_SYS_DEVICE_SNAPSHOT, (unsigned long)g_devices, 1, SXN_DEVICE_INFO_V1_SIZE - 1u) ==
        -SAVANXP_EINVAL);
    check(sxn_trap(SXN_SYS_DEVICE_SNAPSHOT, 16ul, 1, sizeof(g_devices[0])) == -SAVANXP_EINVAL);
    check(sxn_trap(SXN_SYS_DEVICE_SNAPSHOT, 16ul, 0, sizeof(g_devices[0])) == count);

    /* F2 IUD device surface validation: policy query, invalid claim id, and
     * bad handle checks. */
    {
        long pol = sxn_device_policy(SXN_DEVICE_POLICY_GET_CONFINEMENT, 0);
        check(pol == 0 || pol == 1);
        check(sxn_device_policy(99, 0) == -SAVANXP_EINVAL);

        struct sxn_device_claim_request bad_req;
        struct sxn_device_claim_info info;
        memset(&bad_req, 0, sizeof(bad_req));
        bad_req.instance_id = 0xdeadbeefu;
        bad_req.driver_name[0] = 'x';
        long res = sxn_device_claim(&bad_req, &info);
        check(res == -SAVANXP_ENOENT || res == -SAVANXP_EPERM);

        struct sxn_device_bar_info bar_info;
        check(sxn_device_bar_map(99, 0, &bar_info) == -SAVANXP_EBADF);
        check(sxn_device_irq_rearm(99) == -SAVANXP_EBADF);
        check(sxn_device_dma_free(99, 0) == -SAVANXP_EBADF);
        check(sxn_device_nic_notify(99, 0) == -SAVANXP_EBADF);
    }

    /* D5 Holder::handle tracking: opening a file on a PCI-backed volume and
     * opening /dev/audio0 must increment and release PCI handle counts. */
    {
        uint32_t storage_before = 0;
        uint32_t audio_before = 0;
        long n = sxn_device_snapshot(g_devices, 512);
        check(n > 0 && n <= 512);
        for (long i = 0; i < n; ++i) {
            if (g_devices[i].bus == SXN_DEVICE_BUS_PCI) {
                if (g_devices[i].device_class == SXN_DEVICE_CLASS_STORAGE) {
                    storage_before += g_devices[i].handles;
                } else if (g_devices[i].device_class == SXN_DEVICE_CLASS_SOUND) {
                    audio_before += g_devices[i].handles;
                }
            }
        }
        long fd = sxn_open_file("/bin/init", SXN_FILE_READ);
        check(fd >= 0);
        uint32_t storage_during = 0;
        n = sxn_device_snapshot(g_devices, 512);
        for (long i = 0; i < n; ++i) {
            if (g_devices[i].bus == SXN_DEVICE_BUS_PCI &&
                g_devices[i].device_class == SXN_DEVICE_CLASS_STORAGE) {
                storage_during += g_devices[i].handles;
            }
        }
        check(storage_during == storage_before + 1u);
        check(sxn_close(fd) == 0);
        uint32_t storage_after = 0;
        n = sxn_device_snapshot(g_devices, 512);
        for (long i = 0; i < n; ++i) {
            if (g_devices[i].bus == SXN_DEVICE_BUS_PCI &&
                g_devices[i].device_class == SXN_DEVICE_CLASS_STORAGE) {
                storage_after += g_devices[i].handles;
            }
        }
        check(storage_after == storage_before);

        long afd = sxn_open_device("audio0", SXN_DEVICE_READ);
        if (afd >= 0) {
            uint32_t audio_during = 0;
            n = sxn_device_snapshot(g_devices, 512);
            for (long i = 0; i < n; ++i) {
                if (g_devices[i].bus == SXN_DEVICE_BUS_PCI &&
                    g_devices[i].device_class == SXN_DEVICE_CLASS_SOUND) {
                    audio_during += g_devices[i].handles;
                }
            }
            check(audio_during == audio_before + 1u);
            check(sxn_close(afd) == 0);
            uint32_t audio_after = 0;
            n = sxn_device_snapshot(g_devices, 512);
            for (long i = 0; i < n; ++i) {
                if (g_devices[i].bus == SXN_DEVICE_BUS_PCI &&
                    g_devices[i].device_class == SXN_DEVICE_CLASS_SOUND) {
                    audio_after += g_devices[i].handles;
                }
            }
            check(audio_after == audio_before);
        }
    }

    check(sxn_log("nativetest: device snapshot done") == 0);
}

static void test_random_unseeded(void) {
    struct sxn_random_status status;
    unsigned char bytes[16];

    memset(&status, 0, sizeof(status));
    check(sxn_random_status(&status) == 0);
    check(status.seeded == 0);
    check((status.sources & (SXN_RANDOM_SOURCE_VIRTIO_RNG | SXN_RANDOM_SOURCE_RDSEED)) == 0);
    check(status.pool_bits < 256);
    memset(bytes, 0xA5, sizeof(bytes));
    check(sxn_random_bytes(bytes, sizeof(bytes)) == -SAVANXP_EAGAIN);
    for (unsigned i = 0; i < sizeof(bytes); ++i) check(bytes[i] == 0xA5);
    check(sxn_random_bytes(bytes, 0) == 0);
    sxn_log("nativetest: an unseeded generator refuses");
}

/* LOG_READ: walks the whole system log this process may read. Finds the
 * record whose text contains `marker`, checks the sequences only grow and
 * says whether a kernel line was seen. */
static int text_contains(const char* text, const char* marker) {
    unsigned long index;
    unsigned long length = 0;
    while (marker[length] != '\0') length += 1;
    for (; *text != '\0'; ++text) {
        for (index = 0; index < length && text[index] == marker[index]; ++index) {
        }
        if (index == length) return 1;
    }
    return 0;
}

static struct sxn_log_record g_log_records[64];

static int log_scan(const char* marker, struct sxn_log_record* found, int* saw_kernel, int* ordered) {
    uint64_t next = 1;
    uint64_t previous = 0;
    long count;
    long index;
    int hit = 0;

    *saw_kernel = 0;
    *ordered = 1;
    while ((count = sxn_log_read(next, g_log_records, 64)) > 0) {
        for (index = 0; index < count; ++index) {
            const struct sxn_log_record* record = &g_log_records[index];
            if (record->sequence <= previous) *ordered = 0;
            previous = record->sequence;
            if (record->pid == 0u && streq(record->source, "kernel")) *saw_kernel = 1;
            if (text_contains(record->text, marker)) {
                *found = *record;
                hit = 1;
            }
        }
        next = g_log_records[count - 1].sequence + 1u;
    }
    return count == 0 && hit;
}

static void test_usb_iud(void) {
    static struct sxn_device_info devs[128];
    const long total = sxn_device_snapshot(devs, 128);
    const long count = total > 128 ? 128 : total;
    uint32_t target_id = 0u;
    for (long i = 0; i < count; ++i) {
        if (devs[i].bus == SXN_DEVICE_BUS_USB_INTERFACE &&
            devs[i].vendor_id == 0x0403u &&
            devs[i].product_id == 0x6001u &&
            devs[i].state == SXN_DEVICE_UNBOUND) {
            target_id = devs[i].id;
            break;
        }
    }
    check(target_id != 0u);
    if (target_id == 0u) {
        return;
    }

    /* 1. Claim unclaimed USB interface (confined) and refuse double-claim. */
    struct sxn_device_claim_request creq;
    struct sxn_device_claim_info cinfo;
    memset(&creq, 0, sizeof(creq));
    creq.instance_id = target_id;
    creq.flags = SXN_DEVICE_CLAIM_USB;
    memcpy(creq.driver_name, "usb_iud_test", 13);
    const long claim_fd = sxn_device_claim(&creq, &cinfo);
    check(claim_fd >= 0);
    if (claim_fd < 0) {
        return;
    }
    check(cinfo.isolation_mode == SXN_DEVICE_MODE_CONFINED);
    check(sxn_device_claim(&creq, &cinfo) == -SX_EBUSY);

    /* 2. Cross-type confusion: every PCI IUD syscall must reject a USB claim with -ENODEV. */
    {
        uint32_t cfg_val = 0u;
        struct sxn_device_bar_info binfo;
        struct sxn_device_port_io pio = {0u, SXN_DEVICE_PORT_READ8, 0u, 0u, 0u};
        struct sxn_device_dma_alloc dreq;
        struct sxn_device_nic_attach natt;
        memset(&binfo, 0, sizeof(binfo));
        memset(&dreq, 0, sizeof(dreq));
        dreq.bytes = 4096u;
        dreq.address_mask = 0xffffffffull;
        dreq.alignment = 4096u;
        dreq.access = 3u;
        memset(&natt, 0, sizeof(natt));

        check(sxn_device_config((int)claim_fd, SXN_DEVICE_CFG_READ32, 0u, (unsigned long)&cfg_val) == -SX_ENODEV);
        check(sxn_device_config((int)claim_fd, SXN_DEVICE_CFG_GET_BDF, 0u, (unsigned long)&cfg_val) == -SX_ENODEV);
        check(sxn_device_bar_map((int)claim_fd, 0u, &binfo) == -SX_ENODEV);
        check(sxn_device_port_io((int)claim_fd, &pio) == -SX_ENODEV);
        check(sxn_device_irq_create((int)claim_fd, 1u) == -SX_ENODEV);
        check(sxn_device_irq_rearm((int)claim_fd) == -SX_ENODEV);
        check(sxn_device_dma_alloc((int)claim_fd, &dreq) == -SX_ENODEV);
        check(sxn_device_dma_free((int)claim_fd, 0u) == -SX_ENODEV);
        check(sxn_device_nic_attach((int)claim_fd, &natt) == -SX_ENODEV);
        check(sxn_device_nic_notify((int)claim_fd, 0u) == -SX_ENODEV);
    }

    /* 3. GET_INFO buffer length validation + full descriptor readout. */
    struct sxn_device_usb_info uinfo;
    memset(&uinfo, 0, sizeof(uinfo));
    {
        struct sxn_device_usb_op op;
        memset(&op, 0, sizeof(op));
        op.op = SXN_DEVICE_USB_GET_INFO;
        op.buffer = (uint64_t)(uintptr_t)&uinfo;
        op.length = (uint32_t)(sizeof(uinfo) - 1u);
        check(sxn_device_usb_op((int)claim_fd, &op) == -SX_EINVAL);

        op.length = (uint32_t)sizeof(uinfo);
        check(sxn_device_usb_op((int)claim_fd, &op) == 0);
        check(op.actual == (uint32_t)sizeof(uinfo));
        check(uinfo.vendor_id == 0x0403u && uinfo.product_id == 0x6001u);
        check(uinfo.interface_number == 0u && uinfo.endpoint_count >= 2u);
    }

    /* Locate a claimed bulk-OUT endpoint for clear_halt and bulk transfer tests. */
    uint8_t bulk_out_ep = 0u;
    for (uint8_t i = 0u; i < uinfo.endpoint_count && i < SXN_USB_MAX_ENDPOINTS; ++i) {
        if ((uinfo.endpoints[i].attributes & 3u) == 2u && (uinfo.endpoints[i].address & 0x80u) == 0u) {
            bulk_out_ep = uinfo.endpoints[i].address;
            break;
        }
    }
    check(bulk_out_ep != 0u);

    /* 4. Control transfer confinement: refuse device-wide, foreign interface/endpoint, OTHER. */
    {
        uint8_t ctrl_buf[18];
        memset(ctrl_buf, 0, sizeof(ctrl_buf));
        struct sxn_device_usb_op op;

        /* Device-wide GET_DESCRIPTOR (recipient = 0: TO_DEVICE) -> -EPERM. */
        memset(&op, 0, sizeof(op));
        op.op = SXN_DEVICE_USB_CONTROL;
        op.request_type = 0x80u;
        op.request = 0x06u;
        op.value = 0x0100u;
        op.index = 0u;
        op.length = 18u;
        op.buffer = (uint64_t)(uintptr_t)ctrl_buf;
        check(sxn_device_usb_op((int)claim_fd, &op) == -SX_EPERM);

        /* Device-wide SET_CONFIGURATION (recipient = 0: TO_DEVICE) -> -EPERM. */
        memset(&op, 0, sizeof(op));
        op.op = SXN_DEVICE_USB_CONTROL;
        op.request_type = 0x00u;
        op.request = 0x09u;
        op.value = 1u;
        check(sxn_device_usb_op((int)claim_fd, &op) == -SX_EPERM);

        /* Foreign interface (recipient = 1: TO_INTERFACE, index = 1 != 0) -> -EPERM. */
        memset(&op, 0, sizeof(op));
        op.op = SXN_DEVICE_USB_CONTROL;
        op.request_type = 0x81u;
        op.request = 0x00u;
        op.index = 1u;
        op.length = 2u;
        op.buffer = (uint64_t)(uintptr_t)ctrl_buf;
        check(sxn_device_usb_op((int)claim_fd, &op) == -SX_EPERM);

        /* Foreign endpoint (recipient = 2: TO_ENDPOINT, ep = 0x85) -> -EPERM. */
        memset(&op, 0, sizeof(op));
        op.op = SXN_DEVICE_USB_CONTROL;
        op.request_type = 0x82u;
        op.request = 0x00u;
        op.index = 0x85u;
        op.length = 2u;
        op.buffer = (uint64_t)(uintptr_t)ctrl_buf;
        check(sxn_device_usb_op((int)claim_fd, &op) == -SX_EPERM);

        /* Recipient OTHER (3) -> -EPERM. */
        memset(&op, 0, sizeof(op));
        op.op = SXN_DEVICE_USB_CONTROL;
        op.request_type = 0x83u;
        op.request = 0x00u;
        op.index = 0u;
        op.length = 2u;
        op.buffer = (uint64_t)(uintptr_t)ctrl_buf;
        check(sxn_device_usb_op((int)claim_fd, &op) == -SX_EPERM);

        /* Valid claimed interface GET_INTERFACE (recipient = 1, index = 0) -> 0. */
        memset(&op, 0, sizeof(op));
        op.op = SXN_DEVICE_USB_CONTROL;
        op.request_type = 0x81u;
        op.request = 0x0Au;
        op.index = 0u;
        op.length = 1u;
        op.buffer = (uint64_t)(uintptr_t)ctrl_buf;
        check(sxn_device_usb_op((int)claim_fd, &op) == 0);
        check(op.actual == 1u);
    }

    /* 5. CLEAR_HALT confinement: refuse foreign endpoint, allow claimed endpoint. */
    {
        struct sxn_device_usb_op op;
        memset(&op, 0, sizeof(op));
        op.op = SXN_DEVICE_USB_CLEAR_HALT;
        op.endpoint = 0x85u;
        check(sxn_device_usb_op((int)claim_fd, &op) == -SX_EPERM);

        if (bulk_out_ep != 0u) {
            op.endpoint = bulk_out_ep;
            check(sxn_device_usb_op((int)claim_fd, &op) == 0);
        }
    }

    /* 6. Bulk transfer: foreign endpoint rejected, claimed bulk-OUT succeeds. */
    if (bulk_out_ep != 0u) {
        uint8_t tx[4] = {'S', 'X', 'P', '!'};
        struct sxn_device_usb_op op;
        memset(&op, 0, sizeof(op));
        op.op = SXN_DEVICE_USB_BULK;
        op.endpoint = 0x05u;
        op.length = sizeof(tx);
        op.timeout_ms = 500u;
        op.buffer = (uint64_t)(uintptr_t)tx;
        check(sxn_device_usb_op((int)claim_fd, &op) == -SX_ENOENT);

        op.endpoint = bulk_out_ep;
        check(sxn_device_usb_op((int)claim_fd, &op) == 0);
        check(op.actual == sizeof(tx));
    }

    /* 7. Release claim on close and verify clean re-claimability. */
    check(sxn_close((int)claim_fd) == 0);
    const long total2 = sxn_device_snapshot(devs, 128);
    const long count2 = total2 > 128 ? 128 : total2;
    int unbound_again = 0;
    for (long i = 0; i < count2; ++i) {
        if (devs[i].id == target_id && devs[i].state == SXN_DEVICE_UNBOUND) {
            unbound_again = 1;
            break;
        }
    }
    check(unbound_again);
    const long claim_fd2 = sxn_device_claim(&creq, &cinfo);
    check(claim_fd2 >= 0);
    if (claim_fd2 >= 0) {
        check(sxn_close((int)claim_fd2) == 0);
    }
}

/* As unprivileged user 65534 (same identity as IUD hosts): RESCAN and read-only
 * policy queries are allowed; all device claims, policy mutations, and
 * state-mutating manage actions are refused with -SX_EPERM. */
static void device_user_child(void) {
    struct sxn_identity me;
    struct sxn_device_claim_request req;
    struct sxn_device_claim_info info;

    memset(&me, 0, sizeof(me));
    if (sxn_query_identity(&me) != 0) sxn_exit(1);
    if (me.uid != 65534u || me.euid != 65534u || me.gid != 65534u) sxn_exit(2);

    /* D6: normal users may rescan; non-zero flags are still -EINVAL. */
    if (sxn_device_manage(0u, SXN_DEVICE_CTL_RESCAN, 1u) != -SX_EINVAL) sxn_exit(3);
    if (sxn_device_manage(0u, SXN_DEVICE_CTL_RESCAN, 0u) != 0) sxn_exit(4);

    /* D6: all state-mutating control ops require system credentials. */
    if (sxn_device_manage(0x7fffffffu, SXN_DEVICE_CTL_DISABLE, 0u) != -SX_EPERM) sxn_exit(5);
    if (sxn_device_manage(0x7fffffffu, SXN_DEVICE_CTL_ENABLE, 0u) != -SX_EPERM) sxn_exit(6);
    if (sxn_device_manage(0x7fffffffu, SXN_DEVICE_CTL_RESTART, 0u) != -SX_EPERM) sxn_exit(7);
    if (sxn_device_manage(0x7fffffffu, SXN_DEVICE_CTL_EJECT, 0u) != -SX_EPERM) sxn_exit(8);

    /* F2/F4: claiming any PCI or USB device requires system credentials. */
    memset(&req, 0, sizeof(req));
    req.instance_id = 0x7fffffffu;
    memcpy(req.driver_name, "unprivtest", 11);
    if (sxn_device_claim(&req, &info) != -SX_EPERM) sxn_exit(9);
    req.flags = SXN_DEVICE_CLAIM_USB;
    if (sxn_device_claim(&req, &info) != -SX_EPERM) sxn_exit(10);
    req.flags = 0x80000000u;
    if (sxn_device_claim(&req, &info) != -SX_EPERM) sxn_exit(11);

    /* F2/F3: read-only policy queries succeed; mutations fail with -EPERM. */
    if (sxn_device_policy(SXN_DEVICE_POLICY_GET_CONFINEMENT, 0u) < 0) sxn_exit(12);
    if (sxn_device_policy(SXN_DEVICE_POLICY_GET_LIVE_CLAIMS, 0u) < 0) sxn_exit(13);
    if (sxn_device_policy(SXN_DEVICE_POLICY_SET_CONFINEMENT, 1u) != -SX_EPERM) sxn_exit(14);
    if (sxn_device_policy(SXN_DEVICE_POLICY_MARK_GAVE_UP, 0u) != -SX_EPERM) sxn_exit(15);

    sxn_exit(0);
}

/* As user 1001: its own line and the system's are readable. */
static void log_user_child(void) {
    struct sxn_native_info self;
    struct sxn_log_record found;
    int saw_kernel;
    int ordered;

    if (sxn_info(&self) != 0) sxn_exit(1);
    if (sxn_log("nativetest: log-user own line") != 0) sxn_exit(2);
    if (!log_scan("log-user own line", &found, &saw_kernel, &ordered)) sxn_exit(3);
    if (found.pid != self.pid || !saw_kernel || !ordered) sxn_exit(4);
    if (!log_scan("log-read system marker", &found, &saw_kernel, &ordered)) sxn_exit(5);
    sxn_exit(0);
}

/* As user 1002: user 1001's line is not its to read. */
static void log_other_child(void) {
    struct sxn_log_record found;
    int saw_kernel;
    int ordered;

    if (!log_scan("log-read system marker", &found, &saw_kernel, &ordered) || !saw_kernel) sxn_exit(1);
    if (log_scan("log-user own line", &found, &saw_kernel, &ordered)) sxn_exit(2);
    sxn_exit(0);
}

/* power-smoke (docs/kernel/POWER.md#the-test): the guest half. On the first
 * boot it writes a payload it never flushes, says READY and keeps writing, so
 * the writeback queue is not empty when the host presses the power button.
 * The host checks the volume came down clean and boots the machine again;
 * this time the payload exists and has to read back whole. */
#define POWER_PAYLOAD_PATH "/system/native-power-payload.dat"
#define POWER_CHURN_PATH "/system/native-power-churn.dat"
#define POWER_PAYLOAD_BYTES (512ul * 1024ul)
#define POWER_CHUNK_BYTES 4096ul

static unsigned char g_power_chunk[POWER_CHUNK_BYTES];

static unsigned char power_payload_byte(unsigned long offset) {
    return (unsigned char)(offset * 131ul + (offset >> 12));
}

static int power_write_file(const char* path, unsigned long bytes, int payload) {
    unsigned long offset;
    long handle = sxn_create_file(path, SXN_CREATE_ALWAYS);

    if (handle < 0) {
        return 0;
    }
    for (offset = 0; offset < bytes; offset += POWER_CHUNK_BYTES) {
        unsigned long index;
        for (index = 0; index < POWER_CHUNK_BYTES; ++index) {
            g_power_chunk[index] = payload ? power_payload_byte(offset + index) : (unsigned char)(offset >> 12);
        }
        if (sxn_write(handle, g_power_chunk, POWER_CHUNK_BYTES) != (long)POWER_CHUNK_BYTES) {
            (void)sxn_close(handle);
            return 0;
        }
    }
    return sxn_close(handle) == 0;
}

/* session-end-smoke (docs/kernel/POWER.md#ending-the-session). init runs the
 * real session and starts this driver in it. A window ("session-end-client")
 * turns down the first close it is asked for and takes the second: the first
 * shutdown request has to come back cancelled with the window alive, the
 * second has to end the session with the window gone. Meanwhile a request
 * that arrives during a shutdown is refused. init powers the machine off
 * once the driver hangs up after the last reply. */
#define SESSION_END_CLIENT_PORT "sessionendclient"

static int session_end_wait_port(const char* name, unsigned long limit_ms) {
    long sleeper = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    unsigned long waited;
    int found = 0;

    for (waited = 0; waited < limit_ms; waited += 100ul) {
        int32_t handles[2] = {-1, -1};
        if (sxn_port_connect(name, handles) == 0) {
            (void)sxn_close(handles[0]);
            (void)sxn_close(handles[1]);
            found = 1;
            break;
        }
        (void)sxn_wait_one(sleeper, 100);
    }
    (void)sxn_close(sleeper);
    return found;
}

/* Connects to init's port and asks for a power-off; reads the first reply. */
static int session_end_request(int32_t handles[2], struct savanxp_shutdown_reply* accepted) {
    struct savanxp_shutdown_request request;

    handles[0] = handles[1] = -1;
    if (sxn_port_connect(SAVANXP_SHUTDOWN_PORT_NAME, handles) < 0) {
        return 0;
    }
    request.magic = SAVANXP_SHUTDOWN_MAGIC;
    request.action = SAVANXP_SHUTDOWN_POWER_OFF;
    request.reserved[0] = request.reserved[1] = 0;
    return sxn_write(handles[0], &request, sizeof(request)) == (long)sizeof(request) &&
        sxn_read(handles[1], accepted, sizeof(*accepted)) == (long)sizeof(*accepted);
}

/* power-button-smoke's mark that the client took its close: written when the
 * session ends, never flushed, read back on the next boot. */
#define POWER_BUTTON_ARMED_PATH "/system/native-button-armed.dat"
#define POWER_BUTTON_CLOSED_PATH "/system/native-button-closed.dat"
/* The master volume the client sets as it closes, moments before the
 * services stop: audiod has to save it when init asks it to stop, since its
 * own 250 ms debounce has not run yet (docs/kernel/POWER.md#services). */
#define POWER_BUTTON_VOLUME 37u

static void run_session_end_client(int mark) {
    struct sxnwm_client window;
    long sleeper = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    int declined = 0;
    uint32_t declined_request = 0;

    /* The shell role is the session's to give, to a process sessiond
     * started: this one is nativetest's child, so windowd refuses it and the
     * window it then asks for as an ordinary client is still granted. */
    {
        struct sxnwm_client refused;
        struct sxnwm_shell shell;
        if (sxnwm_connect_shell(&refused, &shell) != -SAVANXP_EACCES || shell.windows != 0 || shell.request_fd != -1) {
            (void)sxn_log("nativetest: session-end: the shell role was not refused");
            sxn_exit(1);
        }
        (void)sxn_log("nativetest: session-end: the shell role is refused to a process the session did not start");
    }
    if (sxnwm_connect(&window) < 0) {
        (void)sxn_log("nativetest: session-end: the client got no window");
        sxn_exit(1);
    }
    (void)sxnwm_submit_full(&window);
    if (sxn_port_create(SESSION_END_CLIENT_PORT) < 0) {
        sxn_exit(1);
    }
    for (;;) {
        if (sxnwm_close_requested(&window)) {
            uint32_t request = sxnwm_close_request(&window);
            if (request == 0u) {
                (void)sxn_log("nativetest: session-end: the close request carries no number");
                sxn_exit(1);
            }
            /* The request this client turned down stands until windowd drops
             * it; the next one carries a new number, which is how it is told
             * apart when windowd drops the flag and sets it again before this
             * loop looks. */
            if (declined && request == declined_request) {
                (void)sxn_wait_one(sleeper, 20);
                continue;
            }
            if (declined) {
                (void)sxn_log("nativetest: session-end: the client closes");
                if (mark) {
                    long audio = sxn_open_device("audio0", SXN_DEVICE_WRITE);
                    if (audio < 0 || sxnaudio_master_volume(audio, POWER_BUTTON_VOLUME) != 0) {
                        (void)sxn_log("nativetest: power-button: the volume could not be set");
                    }
                    if (!power_write_file(POWER_BUTTON_CLOSED_PATH, POWER_CHUNK_BYTES, 1)) {
                        (void)sxn_log("nativetest: power-button: the mark could not be written");
                    }
                }
                sxn_exit(0);
            }
            declined = 1;
            declined_request = request;
            (void)sxn_log("nativetest: session-end: the client turns the close down");
            (void)sxnwm_decline_close(&window);
        }
        (void)sxn_wait_one(sleeper, 20);
    }
}

static void run_session_end(void) {
    char* client_argv[] = {"/bin/nativetest.sxe", "session-end-client", 0};
    struct sxn_process_query query;
    struct savanxp_shutdown_reply first;
    struct savanxp_shutdown_reply done;
    struct savanxp_shutdown_reply busy;
    int32_t handles[2];
    int32_t second[2];
    long client;

    check(session_end_wait_port(SAVANXP_WM_PORT_NAME, 60000ul));
    client = sxn_spawn_stdio(client_argv[0], client_argv, 2);
    check(client > 0);
    check(session_end_wait_port(SESSION_END_CLIENT_PORT, 20000ul));

    /* This driver has no window, and still reads the task list
     * (sxnwm_task_list_snapshot, what tasklist prints): the client's window
     * is on it, by its pid, and no window of the driver's own appeared. */
    {
        static struct savanxp_wm_window_list tasks;
        uint32_t index;
        int listed = 0;
        check(sxnwm_task_list_snapshot(&tasks) == 0);
        for (index = 0; index < tasks.count; ++index) {
            listed += tasks.windows[index].window_id == (uint32_t)client;
        }
        check(listed == 1);
        (void)sxn_log("nativetest: session-end: a program with no window reads the client's task");
    }

    /* Cancelled: the window turns its close down. */
    check(session_end_request(handles, &first));
    check(first.stage == SAVANXP_SHUTDOWN_STAGE_ACCEPTED && first.status == 0);
    check(sxn_read(handles[1], &done, sizeof(done)) == (long)sizeof(done));
    check(done.stage == SAVANXP_SHUTDOWN_STAGE_DONE && done.status == -SAVANXP_ECANCELED);
    (void)sxn_close(handles[0]);
    (void)sxn_close(handles[1]);
    check(sxn_process_query(client, &query) == 0 && query.state == SXN_PROCESS_RUNNING);
    (void)sxn_log("nativetest: session-end: a declined close cancelled the shutdown");

    /* Through: the window closes, the session ends. A second request
     * meanwhile is refused. */
    check(session_end_request(handles, &first));
    check(first.stage == SAVANXP_SHUTDOWN_STAGE_ACCEPTED && first.status == 0);
    check(session_end_request(second, &busy));
    check(busy.stage == SAVANXP_SHUTDOWN_STAGE_ACCEPTED && busy.status == -SAVANXP_EBUSY);
    (void)sxn_close(second[0]);
    (void)sxn_close(second[1]);
    check(sxn_read(handles[1], &done, sizeof(done)) == (long)sizeof(done));
    check(done.stage == SAVANXP_SHUTDOWN_STAGE_DONE && done.status == 0);
    check(sxn_process_query(client, &query) != 0 || query.state == SXN_PROCESS_ENDED);
    (void)sxn_log(g_failures ? "NATIVE SESSION END FAIL" : "NATIVE SESSION END PASS");
    /* Hanging up lets init cut the power. */
    (void)sxn_close(handles[0]);
    (void)sxn_close(handles[1]);
    sxn_exit(g_failures ? 1 : 0);
}

/* power-button-smoke (docs/kernel/POWER.md#the-power-button). init runs the
 * real session and starts this driver in it, on both boots. On the first, the
 * session-end client (which turns down its first close and takes the second)
 * is started and the host presses the power button twice: the first press has
 * to be cancelled by the client, the second has to end the session, the
 * client's mark included, before the power goes. On the second boot the mark
 * has to be there. */
/* The SxFS v3 driver (docs/fs/SXFS3_DRIVER.md), on the v3 disk the
 * sxfs3-smoke scenario attaches: what the host put there reads back, and
 * every change a program can make goes through and is there after a
 * read-only remount. The host checks the image with sxfs-cli afterwards. */
static int sxfs3_read_all(const char* path, char* out, long capacity) {
    long handle = sxn_open_file(path, SXN_FILE_READ);
    long total = 0;
    if (handle < 0) {
        return (int)handle;
    }
    for (;;) {
        long got = sxn_read(handle, out + total, (unsigned long)(capacity - total));
        if (got <= 0) {
            break;
        }
        total += got;
    }
    (void)sxn_close(handle);
    return (int)total;
}

/* VFS-C slice 7: two directories of 1000 files, each listed in full and with
 * names looked up in both. Together they are almost the whole node pool
 * (2048 slots, with the system disk's entries already in it), so they only
 * pass when a listing and a lookup do not publish the whole directory. */
enum { kBigDirectoryFiles = 1000 };

static void sxfs3_big_name(char* out, const char* directory, unsigned long n) {
    const size_t length = strlen(directory);
    memcpy(out, directory, length);
    out[length] = '/';
    out[length + 1] = 'f';
    out[length + 2] = (char)('0' + n / 1000u % 10u);
    out[length + 3] = (char)('0' + n / 100u % 10u);
    out[length + 4] = (char)('0' + n / 10u % 10u);
    out[length + 5] = (char)('0' + n % 10u);
    out[length + 6] = '\0';
}

/* The number in an "fNNNN" name, or -1. */
static long sxfs3_big_number(const char* name) {
    long n = 0;
    if (name[0] != 'f') return -1;
    for (int i = 1; i <= 4; ++i) {
        if (name[i] < '0' || name[i] > '9') return -1;
        n = n * 10 + (name[i] - '0');
    }
    return name[5] == '\0' ? n : -1;
}

static void sxfs3_big_directories(void) {
    static const char* const directories[2] = {"/mnt/v3/big-a", "/mnt/v3/big-b"};
    static unsigned char seen[kBigDirectoryFiles];
    struct sxn_file_info info;
    char path[64];
    unsigned long n;
    int made = 1;

    for (int d = 0; d < 2; ++d) {
        check(sxn_make_directory(directories[d]) == 0);
        for (n = 0; n < kBigDirectoryFiles && made; ++n) {
            sxfs3_big_name(path, directories[d], n);
            made = sxn_write_file(path, "big", 3) == 0;
        }
        check(made);
    }
    check(sxn_log("nativetest: sxfs3 big directories made") == 0);
    for (int d = 0; d < 2; ++d) {
        long handle = sxn_open_directory(directories[d]);
        long result = 0;
        unsigned long listed = 0;
        int once = 1;
        check(handle >= 0);
        if (handle < 0) continue;
        memset(seen, 0, sizeof(seen));
        while ((result = sxn_read_directory(handle, &g_entry)) == 1) {
            const long number = sxfs3_big_number(g_entry.name);
            if (number < 0 || number >= kBigDirectoryFiles || seen[number] ||
                g_entry.info.type != SXN_FILE_TYPE_FILE || g_entry.info.size != 3u) {
                once = 0;
            } else {
                seen[number] = 1;
            }
            ++listed;
        }
        check(result == 0);
        check(once && listed == kBigDirectoryFiles);
        (void)sxn_close(handle);
    }
    for (n = 0; n < kBigDirectoryFiles; n += 7u) {
        for (int d = 0; d < 2; ++d) {
            sxfs3_big_name(path, directories[d], n);
            check(sxn_query_path(path, &info) == 0 && info.type == SXN_FILE_TYPE_FILE && info.size == 3u);
        }
    }
    sxfs3_big_name(path, directories[1], kBigDirectoryFiles);
    check(sxn_query_path(path, &info) == -SAVANXP_ENOENT);
    check(sxn_delete_directory(directories[0]) == -SAVANXP_ENOTEMPTY);
    for (int d = 0; d < 2; ++d) {
        for (n = 0; n < kBigDirectoryFiles; ++n) {
            sxfs3_big_name(path, directories[d], n);
            if (sxn_delete_path(path) != 0) {
                check(0);
                break;
            }
        }
        check(sxn_delete_directory(directories[d]) == 0);
    }
    check(sxn_log("nativetest: sxfs3 big directories done") == 0);
}

static void run_sxfs3(void) {
    static char buffer[256 * 1024];
    static char pattern[200 * 1024];
    struct sxn_storage_device device;
    struct sxn_file_info info;
    uint32_t id = 0;
    int found = 0;
    unsigned long index;
    long handle;
    long held;
    char small[64];
    const uint64_t far = (5ull << 30) + 17u;

    for (index = 0; sxn_storage_snapshot(index, &device) == 1; ++index) {
        if (streq(device.fs_name, "sxfs3") && (device.flags & SXN_STORAGE_MOUNTED) == 0u) {
            id = device.id;
            found = 1;
        }
    }
    check(found);
    if (!found) {
        sxn_log("NATIVE SXFS3 FAIL");
        sxn_exit(1);
    }
    check(sxn_storage_mount(id, "/mnt/v3") == 0);

    /* What sxfs-cli put on the image. */
    check(sxfs3_read_all("/mnt/v3/hello.txt", buffer, (long)sizeof(buffer)) == 12 &&
          memcmp(buffer, "sxfs3-hello\n", 12) == 0);
    check(sxn_query_path("/mnt/v3/dir", &info) == 0 && info.type == SXN_FILE_TYPE_DIRECTORY);
    check(sxfs3_read_all("/mnt/v3/dir/digits.txt", buffer, (long)sizeof(buffer)) == 100000);
    for (index = 0; index < 100000u; ++index) {
        if (buffer[index] != (char)('0' + index % 10u)) {
            check(0);
            break;
        }
    }
    check(sxn_query_path("/mnt/v3/dir/digits.txt", &info) == 0 && info.uid == 1000u && info.mode == 0640u);
    /* Hard links (VFS-B): three names, one file. */
    {
        struct sxn_file_id first;
        struct sxn_file_id second;
        long one = sxn_open_file("/mnt/v3/hello.txt", 0);
        long two = sxn_open_file("/mnt/v3/dir/hard.txt", SXN_FILE_READ | SXN_FILE_WRITE);
        check(one >= 0 && two >= 0);
        if (one >= 0 && two >= 0) {
            check(sxn_query_file_id(one, &first) == 0 && sxn_query_file_id(two, &second) == 0 &&
                  first.node == second.node);
            check(sxn_seek_file(two, 0, SXN_SEEK_END) == 12 && sxn_write(two, "+", 1) == 1);
        }
        if (one >= 0) (void)sxn_close(one);
        if (two >= 0) (void)sxn_close(two);
        check(sxfs3_read_all("/mnt/v3/other-hard.txt", buffer, (long)sizeof(buffer)) == 13 &&
              memcmp(buffer, "sxfs3-hello\n+", 13) == 0);
        check(sxn_delete_path("/mnt/v3/hello.txt") == 0);
        check(sxn_query_path("/mnt/v3/hello.txt", &info) == -SAVANXP_ENOENT);
        check(sxfs3_read_all("/mnt/v3/dir/hard.txt", buffer, (long)sizeof(buffer)) == 13);
    }
    /* Symbolic links: the one sxfs-cli made, then new ones. */
    {
        long length;
        check(sxn_query_link("/mnt/v3/dir/link", &info) == 0 && info.type == SXN_FILE_TYPE_LINK &&
              info.size == 10u);
        check(sxn_query_path("/mnt/v3/dir/link", &info) == 0 && info.type == SXN_FILE_TYPE_FILE &&
              info.size == 100000u);
        length = sxn_read_link("/mnt/v3/dir/link", small, sizeof(small));
        check(length == 10 && memcmp(small, "digits.txt", 10) == 0);
        check(sxn_read_link("/mnt/v3/dir/digits.txt", small, sizeof(small)) == -SAVANXP_EINVAL);
        check(sxfs3_read_all("/mnt/v3/dir/link", buffer, (long)sizeof(buffer)) == 100000 && buffer[0] == '0' &&
              buffer[99999] == '9');
        /* An absolute link to the directory, used mid-path. */
        check(sxn_make_link("/mnt/v3/dir", "/mnt/v3/dirlink") == 0);
        check(sxn_make_link("x", "/mnt/v3/dirlink") == -SAVANXP_EEXIST);
        check(sxn_query_link("/mnt/v3/dirlink", &info) == 0 && info.type == SXN_FILE_TYPE_LINK);
        check(sxn_query_path("/mnt/v3/dirlink", &info) == 0 && info.type == SXN_FILE_TYPE_DIRECTORY);
        check(sxfs3_read_all("/mnt/v3/dirlink/link", buffer, (long)sizeof(buffer)) == 100000);
        /* A listing shows a link as what it leads to, a dangling one as a link. */
        check(sxn_make_link("nowhere", "/mnt/v3/dir/broken") == 0);
        {
            struct sxn_directory_entry entry;
            int seen = 0;
            long folder = sxn_open_directory("/mnt/v3/dir");
            check(folder >= 0);
            while (folder >= 0 && sxn_read_directory(folder, &entry) == 1) {
                if (streq(entry.name, "link") && entry.info.type == SXN_FILE_TYPE_FILE && entry.info.size == 100000u) {
                    seen |= 1;
                } else if (streq(entry.name, "broken") && entry.info.type == SXN_FILE_TYPE_LINK) {
                    seen |= 2;
                }
            }
            if (folder >= 0) (void)sxn_close(folder);
            check(seen == 3);
        }
        check(sxn_delete_path("/mnt/v3/dir/broken") == 0);
        /* A dangling one and a loop. */
        check(sxn_make_link("missing.txt", "/mnt/v3/dangling") == 0);
        check(sxn_open_file("/mnt/v3/dangling", SXN_FILE_READ) == -SAVANXP_ENOENT);
        check(sxn_query_link("/mnt/v3/dangling", &info) == 0 && info.type == SXN_FILE_TYPE_LINK);
        check(sxn_make_link("loop", "/mnt/v3/loop") == 0);
        check(sxn_open_file("/mnt/v3/loop", SXN_FILE_READ) == -SAVANXP_ELOOP);
        /* Removing and renaming a link leaves its target alone. */
        check(sxn_rename_path("/mnt/v3/dangling", "/mnt/v3/dir/dangling") == 0);
        check(sxn_query_link("/mnt/v3/dangling", &info) == -SAVANXP_ENOENT);
        check(sxn_query_link("/mnt/v3/dir/dangling", &info) == 0 && info.type == SXN_FILE_TYPE_LINK);
        check(sxn_delete_path("/mnt/v3/dir/dangling") == 0 && sxn_delete_path("/mnt/v3/loop") == 0);
        check(sxn_delete_directory("/mnt/v3/dirlink") == -SAVANXP_ENOTDIR);
        check(sxn_delete_path("/mnt/v3/dirlink") == 0);
        check(sxn_query_link("/mnt/v3/dirlink", &info) == -SAVANXP_ENOENT);
        check(sxn_query_path("/mnt/v3/dir/digits.txt", &info) == 0 && info.size == 100000u);
        check(sxn_make_link("../a.txt", "/mnt/v3/dir/up") == 0);
    }
    {
        struct sxn_volume_info volume;
        long folder = sxn_open_directory("/mnt/v3");
        check(folder >= 0);
        if (folder >= 0) {
            check(sxn_query_volume(folder, &volume) == 0 && (volume.flags & SXN_VOLUME_RECORDS_OWNERS) != 0u);
            (void)sxn_close(folder);
        }
    }

    /* A new file: 200 KiB, then a byte past 5 GiB. */
    for (index = 0; index < sizeof(pattern); ++index) {
        pattern[index] = (char)(index * 7u + (index >> 9));
    }
    handle = sxn_create_file("/mnt/v3/new.bin", SXN_CREATE_NEW | SXN_CREATE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_write(handle, pattern, sizeof(pattern)) == (long)sizeof(pattern));
        check(sxn_seek_file(handle, (int64_t)far, SXN_SEEK_START) == (long)far);
        check(sxn_write(handle, "far", 3) == 3);
        check(sxn_query_file(handle, &info) == 0 && info.size == far + 3u);
        check(sxn_seek_file(handle, 0, SXN_SEEK_START) == 0);
        check(sxn_read(handle, buffer, sizeof(pattern)) == (long)sizeof(pattern) &&
              memcmp(buffer, pattern, sizeof(pattern)) == 0);
        check(sxn_seek_file(handle, (int64_t)(4ull << 30), SXN_SEEK_START) == (long)(4ull << 30));
        check(sxn_read(handle, small, 8) == 8 && small[0] == 0 && small[7] == 0);
        check(sxn_set_file_mode(handle, 0600u) == 0);
        check(sxn_set_file_time(handle, 1700000000u) == 0);
        check(sxn_flush_file(handle) == 0);
        check(sxn_close(handle) == 0);
    }
    check(sxn_create_file("/mnt/v3/new.bin", SXN_CREATE_NEW) == -SAVANXP_EEXIST);
    check(sxn_query_path("/mnt/v3/new.bin", &info) == 0 && info.mtime == 1700000000u);
    check(sxn_query_path("/mnt/v3/new.bin", &info) == 0 && info.mode == 0600u);

    /* A rename over a file someone holds: the holder keeps the old one. */
    check(sxn_write_file("/mnt/v3/a.txt", "first", 5) == 0);
    check(sxn_write_file("/mnt/v3/b.txt", "second", 6) == 0);
    held = sxn_open_file("/mnt/v3/a.txt", SXN_FILE_READ);
    check(held >= 0);
    check(sxn_rename_path("/mnt/v3/b.txt", "/mnt/v3/a.txt") == 0);
    check(sxn_query_path("/mnt/v3/b.txt", &info) == -SAVANXP_ENOENT);
    check(sxfs3_read_all("/mnt/v3/a.txt", small, (long)sizeof(small)) == 6 && memcmp(small, "second", 6) == 0);
    if (held >= 0) {
        check(sxn_read(held, small, sizeof(small)) == 5 && memcmp(small, "first", 5) == 0);
        check(sxn_close(held) == 0);
    }

    /* Unlinked while open: still readable and writable through the handle. */
    check(sxn_write_file("/mnt/v3/held.txt", "kept", 4) == 0);
    held = sxn_open_file("/mnt/v3/held.txt", SXN_FILE_READ | SXN_FILE_WRITE);
    check(held >= 0);
    check(sxn_delete_path("/mnt/v3/held.txt") == 0);
    check(sxn_query_path("/mnt/v3/held.txt", &info) == -SAVANXP_ENOENT);
    if (held >= 0) {
        check(sxn_seek_file(held, 0, SXN_SEEK_END) == 4);
        check(sxn_write(held, "!", 1) == 1);
        check(sxn_seek_file(held, 0, SXN_SEEK_START) == 0);
        check(sxn_read(held, small, sizeof(small)) == 5 && memcmp(small, "kept!", 5) == 0);
        check(sxn_close(held) == 0);
    }

    /* Directories: made, filled, renamed with what is inside, emptied. */
    check(sxn_make_directory("/mnt/v3/sub") == 0);
    check(sxn_write_file("/mnt/v3/sub/inner.txt", "inner", 5) == 0);
    check(sxn_delete_directory("/mnt/v3/sub") == -SAVANXP_ENOTEMPTY);
    check(sxn_rename_path("/mnt/v3/sub", "/mnt/v3/moved") == 0);
    check(sxfs3_read_all("/mnt/v3/moved/inner.txt", small, (long)sizeof(small)) == 5 &&
          memcmp(small, "inner", 5) == 0);
    check(sxn_delete_path("/mnt/v3/moved/inner.txt") == 0);
    check(sxn_delete_directory("/mnt/v3/moved") == 0);
    check(sxn_query_path("/mnt/v3/moved", &info) == -SAVANXP_ENOENT);
    sxfs3_big_directories();
    check(sxn_log("nativetest: sxfs3 changes done") == 0);
    check(sxn_storage_unmount("/mnt/v3") == 0);

    /* Read-only, after the unmount synced it: everything is on the disk. */
    check(sxn_storage_mount_flags(id, "/mnt/v3ro", SXN_STORAGE_MOUNT_READ_ONLY) == 0);
    check(sxn_query_path("/mnt/v3ro/new.bin", &info) == 0 && info.size == far + 3u && info.mtime == 1700000000u);
    check(sxfs3_read_all("/mnt/v3ro/a.txt", small, (long)sizeof(small)) == 6 && memcmp(small, "second", 6) == 0);
    check(sxn_query_path("/mnt/v3ro/held.txt", &info) == -SAVANXP_ENOENT);
    check(sxn_query_path("/mnt/v3ro/hello.txt", &info) == -SAVANXP_ENOENT);
    check(sxn_query_path("/mnt/v3ro/other-hard.txt", &info) == 0 && info.size == 13u);
    check(sxn_read_link("/mnt/v3ro/dir/up", small, sizeof(small)) == 8 && memcmp(small, "../a.txt", 8) == 0);
    check(sxfs3_read_all("/mnt/v3ro/dir/up", small, (long)sizeof(small)) == 6 && memcmp(small, "second", 6) == 0);
    check(sxn_make_link("x", "/mnt/v3ro/nope-link") == -SAVANXP_EROFS);
    handle = sxn_open_file("/mnt/v3ro/new.bin", SXN_FILE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_seek_file(handle, (int64_t)far, SXN_SEEK_START) == (long)far);
        check(sxn_read(handle, small, 8) == 3 && memcmp(small, "far", 3) == 0);
        check(sxn_seek_file(handle, 100000, SXN_SEEK_START) == 100000);
        check(sxn_read(handle, buffer, 1000) == 1000 && memcmp(buffer, pattern + 100000, 1000) == 0);
        (void)sxn_close(handle);
    }
    check(sxn_create_file("/mnt/v3ro/nope", SXN_CREATE_NEW) == -SAVANXP_EROFS);
    handle = sxn_open_file("/mnt/v3ro/a.txt", 0);
    check(handle >= 0);
    if (handle >= 0) {
        check(sxn_set_file_time(handle, 5u) == -SAVANXP_EROFS);
        (void)sxn_close(handle);
    }
    check(sxn_delete_path("/mnt/v3ro/a.txt") == -SAVANXP_EROFS);
    check(sxn_storage_unmount("/mnt/v3ro") == 0);
    sxn_log(g_failures ? "NATIVE SXFS3 FAIL" : "NATIVE SXFS3 PASS");
    sxn_exit(g_failures ? 1 : 0);
}

/* sxfs3-cut-smoke: a workload the host cuts by freezing and resetting the
 * machine (tools/sxfs3_cut_smoke.py), then, on the boot after, what the
 * mount recovered must be a state the workload went through. */
static uint8_t sxfs3_cut_byte(unsigned long n, unsigned long i) {
    return (uint8_t)(n * 131u + i * 7u + (i >> 11));
}

static unsigned long sxfs3_cut_size(unsigned long n) {
    return 1000u + (n * 7919u) % 250000u;
}

static void sxfs3_cut_name(char* out, const char* prefix, unsigned long n) {
    char digits[24];
    size_t length = strlen(prefix);
    memcpy(out, prefix, length);
    itoau((long)n, digits);
    memcpy(out + length, digits, strlen(digits) + 1);
}

static void run_sxfs3_cut(void) {
    static uint8_t data[260 * 1024];
    struct sxn_storage_device device;
    struct sxn_file_info info;
    uint32_t id = 0;
    int found = 0;
    unsigned long index;
    unsigned long n;
    char path[96];
    char previous[96];
    long handle;

    for (index = 0; sxn_storage_snapshot(index, &device) == 1; ++index) {
        if (streq(device.fs_name, "sxfs3") && (device.flags & SXN_STORAGE_MOUNTED) == 0u) {
            id = device.id;
            found = 1;
        }
    }
    check(found && sxn_storage_mount(id, "/mnt/v3") == 0);
    if (!found || g_failures) {
        sxn_log("NATIVE SXFS3 CUT FAIL");
        sxn_exit(1);
    }

    if (sxn_query_path("/mnt/v3/w", &info) == 0) {
        /* The boot after the cut: the mount replayed the journal and freed
         * the orphans. Every file holds a prefix of what was written to it,
         * and `current`, replaced by write, flush, rename, is whole. */
        struct sxn_directory_entry entry;
        unsigned long files = 0;
        long folder = sxn_open_directory("/mnt/v3/w");
        check(folder >= 0);
        while (folder >= 0 && sxn_read_directory(folder, &entry) == 1) {
            unsigned long number = 0;
            const char* c = entry.name;
            long got;
            unsigned long at = 0;
            while (*c >= '0' && *c <= '9') {
                number = number * 10u + (unsigned long)(*c++ - '0');
            }
            check(*c == '\0' && entry.info.size <= sxfs3_cut_size(number));
            sxfs3_cut_name(path, "/mnt/v3/w/", number);
            handle = sxn_open_file(path, SXN_FILE_READ);
            check(handle >= 0);
            while (handle >= 0 && (got = sxn_read(handle, data, sizeof(data))) > 0) {
                long i;
                for (i = 0; i < got; ++i) {
                    if (data[i] != sxfs3_cut_byte(number, at + (unsigned long)i)) {
                        check(0);
                        break;
                    }
                }
                at += (unsigned long)got;
            }
            check(at == entry.info.size);
            if (handle >= 0) {
                (void)sxn_close(handle);
            }
            ++files;
        }
        if (folder >= 0) {
            (void)sxn_close(folder);
        }
        check(files > 0);
        if (sxn_query_path("/mnt/v3/current", &info) == 0) {
            unsigned long k;
            check(info.size == 4096u);
            check(sxfs3_read_all("/mnt/v3/current", (char*)data, 8192) == 4096);
            k = (unsigned long)data[0] | ((unsigned long)data[1] << 8) | ((unsigned long)data[2] << 16);
            for (index = 4; index < 4096u; ++index) {
                if (data[index] != sxfs3_cut_byte(k, index)) {
                    check(0);
                    break;
                }
            }
        }
        /* And the volume takes changes again. */
        check(sxn_write_file("/mnt/v3/after-cut.txt", "after", 5) == 0);
        check(sxn_storage_unmount("/mnt/v3") == 0);
        sxn_log(g_failures ? "NATIVE SXFS3 CUT FAIL" : "NATIVE SXFS3 CUT PASS");
        sxn_exit(g_failures ? 1 : 0);
    }

    check(sxn_make_directory("/mnt/v3/w") == 0);
    for (n = 1; n < 200000u && !g_failures; ++n) {
        unsigned long size = sxfs3_cut_size(n);
        for (index = 0; index < size; ++index) {
            data[index] = sxfs3_cut_byte(n, index);
        }
        sxfs3_cut_name(path, "/mnt/v3/w/", n);
        handle = sxn_create_file(path, SXN_CREATE_NEW);
        check(handle >= 0);
        if (handle >= 0) {
            check(sxn_write(handle, data, size) == (long)size);
            (void)sxn_close(handle);
        }
        if (n > 4) {
            sxfs3_cut_name(previous, "/mnt/v3/w/", n - 4);
            check(sxn_delete_path(previous) == 0);
        }
        data[0] = (uint8_t)n;
        data[1] = (uint8_t)(n >> 8);
        data[2] = (uint8_t)(n >> 16);
        data[3] = 0;
        for (index = 4; index < 4096u; ++index) {
            data[index] = sxfs3_cut_byte(n, index);
        }
        handle = sxn_create_file("/mnt/v3/tmp", SXN_CREATE_ALWAYS);
        check(handle >= 0);
        if (handle >= 0) {
            check(sxn_write(handle, data, 4096) == 4096);
            check(sxn_flush_file(handle) == 0);
            (void)sxn_close(handle);
        }
        check(sxn_rename_path("/mnt/v3/tmp", "/mnt/v3/current") == 0);
        if (n % 5u == 0) {
            sxfs3_cut_name(path, "/mnt/v3/d", n);
            check(sxn_make_directory(path) == 0);
            if (n > 5) {
                sxfs3_cut_name(previous, "/mnt/v3/d", n - 5);
                check(sxn_delete_directory(previous) == 0);
            }
        }
        if (n == 20) {
            sxn_log("NATIVE SXFS3 CUT READY");
        }
    }
    /* The host cuts long before this. */
    sxn_log("NATIVE SXFS3 CUT FAIL");
    sxn_exit(1);
}

static void run_power_button(void) {
    char* client_argv[] = {"/bin/nativetest.sxe", "session-end-client", "mark", 0};
    struct sxn_file_info info;
    long sleeper;

    if (sxn_query_path(POWER_BUTTON_ARMED_PATH, &info) == 0) {
        long audio = sxn_open_device("audio0", SXN_DEVICE_WRITE);
        uint32_t volume = 0, muted = 0;
        unsigned waited;

        check(sxn_query_path(POWER_BUTTON_CLOSED_PATH, &info) == 0 && info.size == POWER_CHUNK_BYTES);
        /* audiod applies the saved volume once it has loaded its preferences. */
        sleeper = sxn_event_create(SXN_EVENT_MANUAL_RESET);
        for (waited = 0; waited < 20000u; waited += 100u) {
            if (audio >= 0 && sxnaudio_master_get(audio, &volume, &muted) == 0 && volume == POWER_BUTTON_VOLUME) {
                break;
            }
            (void)sxn_wait_one(sleeper, 100);
        }
        if (volume != POWER_BUTTON_VOLUME) {
            (void)sxn_log("nativetest: power-button: the volume set before the shutdown was not kept");
        }
        check(volume == POWER_BUTTON_VOLUME);
        (void)sxn_log(g_failures ? "NATIVE BUTTON FAIL" : "NATIVE BUTTON PASS");
        sxn_exit(g_failures ? 1 : 0);
    }
    check(session_end_wait_port(SAVANXP_WM_PORT_NAME, 60000ul));
    check(sxn_spawn_stdio(client_argv[0], client_argv, 3) > 0);
    check(session_end_wait_port(SESSION_END_CLIENT_PORT, 20000ul));
    check(power_write_file(POWER_BUTTON_ARMED_PATH, POWER_CHUNK_BYTES, 0));
    if (g_failures) {
        (void)sxn_log("NATIVE BUTTON FAIL");
        sxn_exit(1);
    }
    (void)sxn_log("NATIVE BUTTON READY");
    /* The rest happens to the session around this. */
    sleeper = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    for (;;) {
        (void)sxn_wait_one(sleeper, -1);
    }
}

static void run_power(void) {
    struct sxn_file_info info;
    long handle;
    unsigned long offset;

    if (sxn_query_path(POWER_PAYLOAD_PATH, &info) == -SAVANXP_ENOENT) {
        /* First boot. No sxn_flush_file anywhere: durability is the power-off's job. */
        if (!power_write_file(POWER_PAYLOAD_PATH, POWER_PAYLOAD_BYTES, 1)) {
            (void)sxn_log("nativetest: power: payload write failed");
            sxn_exit(1);
        }
        (void)sxn_log("NATIVE POWER READY");
        for (;;) {
            if (!power_write_file(POWER_CHURN_PATH, 256ul * 1024ul, 0)) {
                (void)sxn_log("nativetest: power: churn write failed");
                sxn_exit(1);
            }
        }
    }

    /* Second boot: the payload, every byte. */
    check(sxn_query_path(POWER_PAYLOAD_PATH, &info) == 0 && info.size == POWER_PAYLOAD_BYTES);
    handle = sxn_open_file(POWER_PAYLOAD_PATH, SXN_FILE_READ);
    check(handle >= 0);
    if (handle >= 0) {
        int intact = 1;
        for (offset = 0; offset < POWER_PAYLOAD_BYTES; offset += POWER_CHUNK_BYTES) {
            unsigned long index;
            if (sxn_read(handle, g_power_chunk, POWER_CHUNK_BYTES) != (long)POWER_CHUNK_BYTES) {
                intact = 0;
                break;
            }
            for (index = 0; index < POWER_CHUNK_BYTES; ++index) {
                if (g_power_chunk[index] != power_payload_byte(offset + index)) {
                    intact = 0;
                }
            }
        }
        check(intact);
        check(sxn_close(handle) == 0);
    }
    (void)sxn_log(g_failures ? "nativetest: power: payload damaged after power-off"
                             : "nativetest: power: payload read back after power-off");
    sxn_exit(g_failures ? 1 : 0);
}

static void test_pty_allocation(void) {
    const unsigned access = SXN_DEVICE_READ | SXN_DEVICE_WRITE;
    const long master = sxn_open_device("ptmx", access);
    const long other = sxn_open_device("ptmx", access);
    check(master >= 0 && other >= 0);
    if (master < 0 || other < 0) {
        if (master >= 0) sxn_close(master);
        if (other >= 0) sxn_close(other);
        return;
    }
    uint32_t index = 0, other_index = 0;
    check(sxn_device_control(master, PTY_IOC_GET_NUMBER, (unsigned long)&index) == 0);
    check(sxn_device_control(other, PTY_IOC_GET_NUMBER, (unsigned long)&other_index) == 0);
    check(other_index != index);
    check(sxn_device_control(master, PTY_IOC_GET_NUMBER, 16) == -SAVANXP_EINVAL);
    char name[20];
    snprintf(name, sizeof(name), "pts/%u", index);
    check(sxn_open_device(name, access) == -SAVANXP_EIO);
    check(sxn_open_device("pts/../ptmx", access) == -SAVANXP_EINVAL);
    int32_t unlock = 0;
    check(sxn_device_control(master, PTY_IOC_SET_LOCK, (unsigned long)&unlock) == 0);
    const long slave = sxn_open_device(name, access);
    const long alias = sxn_duplicate(master);
    check(slave >= 0 && alias >= 0);
    if (slave >= 0 && alias >= 0) {
        struct savanxp_pty_size desired = {24, 80, 480, 312}, actual = {0};
        check(sxn_device_control(slave, PTY_IOC_SET_SIZE, (unsigned long)&desired) == 0);
        check(sxn_close(master) == 0);
        check(sxn_device_control(alias, PTY_IOC_GET_SIZE, (unsigned long)&actual) == 0);
        check(actual.rows == 24 && actual.columns == 80 && actual.xpixel == 480 && actual.ypixel == 312);
        const long reopened = sxn_open_device(name, access);
        check(reopened >= 0);
        if (reopened >= 0) sxn_close(reopened);
        char bytes[5] = {0};
        check(sxn_set_nonblocking(alias, 1) == 0);
        check(sxn_read(alias, bytes, 1) == -SAVANXP_EAGAIN);
        check(sxn_write(slave, "hello", 5) == 5);
        check(sxn_read(alias, bytes, 5) == 5 && memcmp(bytes, "hello", 5) == 0);
        check(sxn_write(alias, "last", 4) == 4);
        check(sxn_close(alias) == 0);
        check(sxn_open_device(name, access) == -SAVANXP_ENOENT);
        check(sxn_read(slave, bytes, 5) == 4 && memcmp(bytes, "last", 4) == 0);
        check(sxn_read(slave, bytes, 5) == 0);
        const long third = sxn_open_device("ptmx", access);
        uint32_t third_index = index;
        check(third >= 0 && sxn_device_control(third, PTY_IOC_GET_NUMBER, (unsigned long)&third_index) == 0);
        check(third_index != index);
        if (third >= 0) check(sxn_close(third) == 0);
        check(sxn_close(slave) == 0);
        const long again = sxn_open_device("ptmx", access);
        third_index = other_index;
        check(again >= 0 && sxn_device_control(again, PTY_IOC_GET_NUMBER, (unsigned long)&third_index) == 0);
        check(third_index == index);
        if (again >= 0) check(sxn_close(again) == 0);
    } else {
        if (slave >= 0) sxn_close(slave);
        if (alias >= 0) sxn_close(alias);
        sxn_close(master);
    }
    check(sxn_close(other) == 0);
    const long wrong = sxn_open_device("pts/00", access);
    check(wrong == -SAVANXP_EINVAL);
}

static void leak_append_text(char* buf, size_t cap, size_t* pos, const char* text) {
    while (*text != '\0' && *pos + 1 < cap) {
        buf[(*pos)++] = *text++;
    }
    buf[*pos] = '\0';
}

static void leak_append_u64(char* buf, size_t cap, size_t* pos, uint64_t value) {
    char tmp[24];
    size_t n = 0;
    if (value == 0) {
        tmp[n++] = '0';
    } else {
        while (value > 0 && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (value % 10u));
            value /= 10u;
        }
    }
    while (n > 0 && *pos + 1 < cap) {
        buf[(*pos)++] = tmp[--n];
    }
    buf[*pos] = '\0';
}

/* Reclaims handles, views, anonymous/file sections, ports, and exited/killed
 * child processes across repeated rounds so leaks surface immediately. */
static void test_resource_reclamation(uint32_t self_pid) {
    static const uint64_t kAnonBytes = 2u * 1024u * 1024u;
    static const uint64_t kMemSlackBytes = 256u * 1024u;
    static const int kRounds = 8;
    struct savanxp_system_info before_sys;
    struct savanxp_system_info after_sys;
    struct sxn_process_query before_self;
    struct sxn_process_query after_self;
    char* exit_args[] = {"/bin/nativetest.sxe", "leak-child-exit"};
    char* kill_args[] = {"/bin/nativetest.sxe", "leak-child-kill"};
    struct timespec nap = {0, 10000000L};

    /* One warm-up round so lazy kernel allocator/cache growth settles. */
    {
        const long sec = sxn_section_create(1u << 20, SXN_SECTION_READ | SXN_SECTION_WRITE);
        const long view = sec >= 0 ? sxn_map_view(sec, SXN_SECTION_READ | SXN_SECTION_WRITE) : -1;
        if (view > 0) {
            volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)view;
            for (uint64_t off = 0; off < (1u << 20); off += 4096u) {
                p[off] = 0x5au;
            }
            (void)sxn_unmap_view((uint64_t)view);
        }
        if (sec >= 0) (void)sxn_close(sec);
        const long f = sxn_open_file("/system/native-file-test.txt", SXN_FILE_READ);
        if (f >= 0) {
            const long fsec = sxn_section_open_range(f, 0, 0, SXN_SECTION_READ);
            if (fsec >= 0) (void)sxn_close(fsec);
            (void)sxn_close(f);
        }
        const long ev = sxn_event_create(0);
        if (ev >= 0) (void)sxn_close(ev);
        int32_t pfds[2] = {-1, -1};
        if (sxn_pipe_create(pfds) == 0) {
            (void)sxn_close(pfds[0]);
            (void)sxn_close(pfds[1]);
        }
        const long port = sxn_port_create("nativetest-leak-port");
        if (port >= 0) (void)sxn_close(port);
        const long kid = sxn_spawn("/bin/nativetest.sxe", exit_args, 2);
        if (kid > 0) {
            int status = -1;
            (void)sxn_waitpid(kid, &status);
        }
    }

    check(sxn_system_info(&before_sys) == 0);
    check(sxn_process_query(self_pid, &before_self) == 0);

    for (int round = 0; round < kRounds; ++round) {
        const long sec = sxn_section_create(kAnonBytes, SXN_SECTION_READ | SXN_SECTION_WRITE);
        check(sec >= 0);
        if (sec >= 0) {
            const long view = sxn_map_view(sec, SXN_SECTION_READ | SXN_SECTION_WRITE);
            check(view > 0);
            if (view > 0) {
                volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)view;
                for (uint64_t off = 0; off < kAnonBytes; off += 4096u) {
                    p[off] = (uint8_t)(round + 1);
                }
                check(sxn_unmap_view((uint64_t)view) == 0);
            }
            check(sxn_close(sec) == 0);
        }

        const long f = sxn_open_file("/system/native-file-test.txt", SXN_FILE_READ);
        check(f >= 0);
        if (f >= 0) {
            const long fsec = sxn_section_open_range(f, 0, 0, SXN_SECTION_READ);
            check(fsec >= 0);
            if (fsec >= 0) {
                const long view = sxn_map_view(fsec, SXN_SECTION_READ);
                check(view > 0);
                if (view > 0) {
                    volatile const uint8_t* p = (volatile const uint8_t*)(uintptr_t)view;
                    (void)p[0];
                    check(sxn_unmap_view((uint64_t)view) == 0);
                }
                check(sxn_close(fsec) == 0);
            }
            check(sxn_close(f) == 0);
        }

        const long ev = sxn_event_create(0);
        check(ev >= 0);
        if (ev >= 0) {
            check(sxn_event_set(ev) == 0);
            check(sxn_wait_one(ev, 0) == 0);
            check(sxn_close(ev) == 0);
        }

        int32_t pfds[2] = {-1, -1};
        check(sxn_pipe_create(pfds) == 0);
        if (pfds[0] >= 0 && pfds[1] >= 0) {
            uint8_t msg[4] = {1, 2, 3, (uint8_t)round};
            uint8_t got[4] = {0, 0, 0, 0};
            check(sxn_write(pfds[1], msg, sizeof(msg)) == (long)sizeof(msg));
            check(sxn_read(pfds[0], got, sizeof(got)) == (long)sizeof(got));
            check(sxn_close(pfds[0]) == 0);
            check(sxn_close(pfds[1]) == 0);
        }

        const long port = sxn_port_create("nativetest-leak-port");
        check(port >= 0);
        if (port >= 0) {
            check(sxn_close(port) == 0);
        }

        const long exit_kid = sxn_spawn("/bin/nativetest.sxe", exit_args, 2);
        check(exit_kid > 0);
        if (exit_kid > 0) {
            int status = -1;
            check(sxn_waitpid(exit_kid, &status) == exit_kid && status == 0);
        }

        const long kill_kid = sxn_spawn("/bin/nativetest.sxe", kill_args, 2);
        check(kill_kid > 0);
        if (kill_kid > 0) {
            int ready = 0;
            for (int attempt = 0; attempt < 200; ++attempt) {
                const long probe = sxn_port_create("nativetest-leak-ready");
                if (probe == -SAVANXP_EEXIST) {
                    ready = 1;
                    break;
                }
                if (probe >= 0) {
                    (void)sxn_close(probe);
                }
                (void)nanosleep(&nap, 0);
            }
            check(ready);
            int status = -1;
            check(sxn_terminate(kill_kid, 77) == 0);
            check(sxn_waitpid(kill_kid, &status) == kill_kid && status == 77);
        }
    }

    check(sxn_system_info(&after_sys) == 0);
    check(sxn_process_query(self_pid, &after_self) == 0);

    {
        char line[192];
        size_t pos = 0;
        line[0] = '\0';
        leak_append_text(line, sizeof(line), &pos, "nativetest: reclaim mem_before=");
        leak_append_u64(line, sizeof(line), &pos, before_sys.memory_free_bytes);
        leak_append_text(line, sizeof(line), &pos, " mem_after=");
        leak_append_u64(line, sizeof(line), &pos, after_sys.memory_free_bytes);
        leak_append_text(line, sizeof(line), &pos, " sections=");
        leak_append_u64(line, sizeof(line), &pos, before_sys.sections_live);
        leak_append_text(line, sizeof(line), &pos, "->");
        leak_append_u64(line, sizeof(line), &pos, after_sys.sections_live);
        leak_append_text(line, sizeof(line), &pos, " procs=");
        leak_append_u64(line, sizeof(line), &pos, before_sys.process_count);
        leak_append_text(line, sizeof(line), &pos, "->");
        leak_append_u64(line, sizeof(line), &pos, after_sys.process_count);
        leak_append_text(line, sizeof(line), &pos, " handles=");
        leak_append_u64(line, sizeof(line), &pos, before_self.handle_count);
        leak_append_text(line, sizeof(line), &pos, "->");
        leak_append_u64(line, sizeof(line), &pos, after_self.handle_count);
        (void)sxn_log(line);
    }

    check(after_self.handle_count == before_self.handle_count);
    check(after_sys.sections_live == before_sys.sections_live);
    check(after_sys.file_sections_live == before_sys.file_sections_live);
    check(after_sys.process_count == before_sys.process_count);
    check(after_sys.memory_free_bytes + kMemSlackBytes >= before_sys.memory_free_bytes);
    check(sxn_log("nativetest: resource reclamation done") == 0);
}

int main(int argc, char** argv) {
    struct sxn_native_info info;
    struct sxn_native_info raw;
    long event_handle;
    long section_handle;
    long base;

    if (argc > 1 && streq(argv[1], "timezone-boot")) {
        const char expected[] = "tz=EST5EDT,M3.2.0,M11.1.0\nrtc=local\nrtc_offset=-14400\n";
        char config[sizeof(expected)] = {0};
        const long file = sxn_open_file("/system/time.cfg", SXN_FILE_READ);
        check(file >= 0 && sxn_read(file, config, sizeof(config)) == sizeof(expected) - 1);
        check(strcmp(config, expected) == 0);
        if (file >= 0) sxn_close(file);
        const uint64_t now = sxn_system_time();
        /* The chip started at noon EST (17:00 UTC) on July 1, 2026. */
        check(now >= 1782925200 && now < 1782925200 + 180);
        sxn_log(g_failures ? "TZ SMOKE FAIL" : "TZ SMOKE PASS");
        return g_failures ? 1 : 0;
    }
    if (argc > 1 && streq(argv[1], "timezone-transition")) {
        /* The chip starts at 01:55 EST on 8 March 2026, local mode with the
         * EST offset recorded: nothing to correct at boot. Spring forward is
         * 02:00 EST, 07:00 UTC, crossed while the system runs, so the chip
         * and the file can only move through rtc::run_deferred(). */
        const uint64_t transition = 1772953200u;
        const char expected[] = "tz=EST5EDT,M3.2.0,M11.1.0\nrtc=local\nrtc_offset=-14400\n";
        char config[sizeof(expected) + 8];
        struct sxn_timezone tz;
        struct timespec nap = {1, 0};
        const uint64_t start = sxn_system_time();
        uint64_t before = start;
        uint64_t after = 0;
        int moved = 0;

        check(start != 0 && start < transition);
        if (start != 0 && start < transition) {
            while (before < transition + 2u && before < start + 600u) {
                (void)nanosleep(&nap, 0);
                before = sxn_system_time();
            }
            check(before >= transition + 2u);
            /* A transition marks the rewrite due; the next safe point does
             * it, so the file holds the new offset within a few ticks. */
            for (int attempt = 0; attempt < 30 && !moved; ++attempt) {
                const long file = sxn_open_file("/system/time.cfg", SXN_FILE_READ);
                memset(config, 0, sizeof(config));
                if (file >= 0) {
                    const long got = sxn_read(file, config, sizeof(config) - 1);
                    sxn_close(file);
                    moved = got == (long)(sizeof(expected) - 1) && strcmp(config, expected) == 0;
                }
                if (!moved) {
                    (void)nanosleep(&nap, 0);
                }
            }
            check(moved);
            /* The rewrite drops the epoch cache, so this read comes from the
             * chip: it only stays continuous if chip and offset moved together. */
            after = sxn_system_time();
            check(after >= before && after - before < 40u);
            memset(&tz, 0, sizeof(tz));
            check(sxn_timezone_get(&tz) == 0 && tz.offset_sec == -14400);
        }
        sxn_log(g_failures ? "TZ TRANSITION FAIL" : "TZ TRANSITION PASS");
        return g_failures ? 1 : 0;
    }
    if (argc > 1 && streq(argv[1], "pty-allocation")) {
        test_pty_allocation();
        sxn_log(g_failures ? "NATIVE PTY FAIL" : "NATIVE PTY PASS");
        sxn_exit(g_failures ? 1 : 0);
    }
    if (argc > 1 && streq(argv[1], "random-unseeded")) {
        test_random_unseeded();
        sxn_log(g_failures ? "NATIVE RANDOM UNSEEDED FAIL" : "NATIVE RANDOM UNSEEDED PASS");
        sxn_exit(g_failures ? 1 : 0);
    }
    if (argc > 1 && streq(argv[1], "usb-iud")) {
        test_usb_iud();
        sxn_log(g_failures ? "USB IUD SMOKE FAIL" : "USB IUD SMOKE PASS");
        sxn_exit(g_failures ? 1 : 0);
    }
    if (argc > 2 && streq(argv[1], "network") && streq(argv[2], "offline")) {
        test_native_network_offline();
        sxn_log(g_failures ? "NATIVE NETWORK OFFLINE FAIL" : "NATIVE NETWORK OFFLINE PASS");
        sxn_exit(g_failures ? 1 : 0);
    }
    if (argc > 1 && streq(argv[1], "network")) {
        test_native_routes();
        test_sockets();
        if (argc > 2) {
            unsigned port = 0;
            const char* digit = argv[2];
            while (*digit >= '0' && *digit <= '9') port = port * 10u + (unsigned)(*digit++ - '0');
            check(port > 0 && port <= 65535 && *digit == 0);
            if (port && port <= 65535 && *digit == 0) {
                test_native_tcp(port);
                test_native_dns(port);
                test_native_http(port);
                test_native_tcp_progress(port);
                test_native_connect_failures(port);
            }
        }
        sxn_log(g_failures ? "NATIVE NETWORK FAIL" : "NATIVE NETWORK PASS");
        sxn_exit(g_failures ? 1 : 0);
    }
    if (argc > 1 && streq(argv[1], "power")) {
        run_power();
    }
    if (argc > 1 && streq(argv[1], "sxfs3")) {
        run_sxfs3();
    }
    if (argc > 1 && streq(argv[1], "sxfs3-cut")) {
        run_sxfs3_cut();
    }
    if (argc > 1 && streq(argv[1], "session-end")) {
        run_session_end();
    }
    if (argc > 1 && streq(argv[1], "session-end-client")) {
        run_session_end_client(argc > 2 && streq(argv[2], "mark"));
    }
    if (argc > 1 && streq(argv[1], "power-button")) {
        run_power_button();
    }
    if (argc > 1 && streq(argv[1], "file-user")) {
        char byte;
        long handle;
        if (sxn_open_file("/users/native-file-private.txt", SXN_FILE_READ) != -SAVANXP_EACCES) sxn_exit(1);
        handle = sxn_open_file("/users/native-file-private.txt", 0);
        if (handle < 0 || sxn_read(handle, &byte, 1) != -SAVANXP_EBADF) sxn_exit(2);
        (void)sxn_close(handle);
        if (sxn_open_file("/users/native-file-private/readable.txt", 0) != -SAVANXP_EACCES) sxn_exit(3);
        if (sxn_write_file("/users/native-file-private.txt", "x", 1) != -SAVANXP_EACCES) sxn_exit(4);
        if (sxn_write_file("/system/native-file-test.txt", "x", 1) != -SAVANXP_EACCES) sxn_exit(5);
        {
            struct sxn_file_info info;
            if (sxn_query_path("/users/native-file-private/readable.txt", &info) != -SAVANXP_EACCES) sxn_exit(6);
            /* Refused before anything is emptied: the fixture keeps its size. */
            if (sxn_create_file("/system/native-file-test.txt", SXN_CREATE_ALWAYS) != -SAVANXP_EACCES) sxn_exit(7);
            if (sxn_query_path("/system/native-file-test.txt", &info) != 0 || info.size != 22u) sxn_exit(8);
            /* Only the system gives a file away. */
            if (sxn_set_owner("/system/native-file-test.txt", 1001u, SXN_KEEP_ID) != -SAVANXP_EPERM) sxn_exit(9);
            /* Only the owner changes the bits, through a query handle too. */
            handle = sxn_open_file("/system/native-file-test.txt", 0);
            if (handle < 0 || sxn_set_file_mode(handle, 0777u) != -SAVANXP_EPERM) sxn_exit(10);
            (void)sxn_close(handle);
        }
        sxn_exit(0);
    }
    if (argc > 1 && streq(argv[1], "log-user")) {
        log_user_child();
    }
    if (argc > 1 && streq(argv[1], "device-user")) {
        device_user_child();
    }
    if (argc > 1 && streq(argv[1], "storage-kill-victim")) {
        unsigned char buf[4096];
        for (;;) {
            const long fh = sxn_open_file("/bin/nativetest.sxe", 0);
            if (fh >= 0) {
                (void)sxn_read(fh, buf, sizeof(buf));
                (void)sxn_close(fh);
            }
        }
    }
    if (argc > 1 && streq(argv[1], "leak-child-exit")) {
        /* Deliberately leave every handle, view, and section open so exit()
         * teardown must reclaim all of them. */
        const long file = sxn_open_file("/system/native-file-test.txt", SXN_FILE_READ);
        const long sec = sxn_section_create(1u << 20, SXN_SECTION_READ | SXN_SECTION_WRITE);
        const long view = sec >= 0 ? sxn_map_view(sec, SXN_SECTION_READ | SXN_SECTION_WRITE) : -1;
        if (view > 0) {
            volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)view;
            for (uint64_t off = 0; off < (1u << 20); off += 4096u) {
                p[off] = 0xa5u;
            }
        }
        if (file >= 0) {
            (void)sxn_section_open_range(file, 0, 0, SXN_SECTION_READ);
        }
        (void)sxn_event_create(0);
        int32_t pfds[2] = {-1, -1};
        (void)sxn_pipe_create(pfds);
        sxn_exit(0);
    }
    if (argc > 1 && streq(argv[1], "leak-child-kill")) {
        /* Allocate resources, advertise readiness through a named port, and
         * wait to be terminated so kill teardown must reclaim everything. */
        const long sec = sxn_section_create(1u << 20, SXN_SECTION_READ | SXN_SECTION_WRITE);
        const long view = sec >= 0 ? sxn_map_view(sec, SXN_SECTION_READ | SXN_SECTION_WRITE) : -1;
        if (view > 0) {
            volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)view;
            for (uint64_t off = 0; off < (1u << 20); off += 4096u) {
                p[off] = 0x3cu;
            }
        }
        (void)sxn_event_create(0);
        int32_t pfds[2] = {-1, -1};
        (void)sxn_pipe_create(pfds);
        (void)sxn_port_create("nativetest-leak-ready");
        struct timespec nap = {0, 50000000L};
        for (;;) {
            (void)nanosleep(&nap, 0);
        }
    }
    if (argc > 1 && streq(argv[1], "log-other")) {
        log_other_child();
    }
    if (argc > 1 && streq(argv[1], "clipboard-copy")) {
        clipboard_copy_child();
    }
    if (argc > 1 && streq(argv[1], "child")) {
        run_child(argc, argv);
    }
    if (argc > 1 && streq(argv[1], "fault32")) {
        fault32_child();
    }
    if (argc > 1 && streq(argv[1], "protect-fault")) {
        protect_fault_child();
    }
    if (argc > 1 && streq(argv[1], "syscall-trap")) {
        syscall_trap_child();
    }
    if (argc > 1 && streq(argv[1], "return-main")) {
        return 21;
    }
    if (argc > 1 && streq(argv[1], "libc-exit")) {
        exit(22);
    }
    if (argc > 1 && streq(argv[1], "stack-check")) {
        __stack_chk_fail();
    }
    if (argc > 1 && streq(argv[1], "atexit-order")) {
        check(atexit(atexit_first) == 0 && atexit(atexit_second) == 0);
        return 23;
    }
    if (argc > 1 && streq(argv[1], "atexit-abort")) {
        (void)atexit(atexit_first);
        abort();
    }
    if (argc > 1 && streq(argv[1],"audio-writer-busy")) audio_busy_child(0);
    if (argc > 1 && streq(argv[1],"audio-capture-busy")) audio_busy_child(1);
    if (argc > 1 && streq(argv[1],"audio-preferences")) {
        test_audio_preferences();
        (void)sxn_log(g_failures ? "NATIVE PREFERENCES FAIL" : "NATIVE PREFERENCES PASS");
        sxn_exit(g_failures ? 1 : 0);
    }
    if (argc > 1 && streq(argv[1],"audio-devices")) {
        test_audio_devices();
        (void)sxn_log(g_failures ? "NATIVE DEVICES FAIL" : "NATIVE DEVICES PASS");
        sxn_exit(g_failures ? 1 : 0);
    }
    if (argc > 1 && streq(argv[1],"audio-capture")) {
        test_capture();
        (void)sxn_log(g_failures ? "NATIVE CAPTURE FAIL" : "NATIVE CAPTURE PASS");
        sxn_exit(g_failures ? 1 : 0);
    }
    if (argc > 2 && streq(argv[1], "audio-source")) audio_source(argv[2]);
    if (argc > 1 && streq(argv[1], "portchild")) {
        run_port_child();
    }
    if (argc > 1 && streq(argv[1], "sleeper")) {
        run_sleeper();
    }
    if (argc > 1 && streq(argv[1], "stdiochild")) {
        run_stdio_child();
    }
    if (argc > 1 && streq(argv[1], "middle")) {
        run_middle_child();
    }
    if (argc > 1 && streq(argv[1], "threads")) {
        run_threads_child();
    }
    if (argc > 1 && streq(argv[1], "lastexit")) {
        run_last_exit_child();
    }
    if (argc > 1 && streq(argv[1], "exitall")) {
        run_exit_all_child();
    }
    if (argc > 1 && streq(argv[1], "shootdown")) {
        run_shootdown_child();
    }
    if (argc > 1 && streq(argv[1], "userterm")) {
        run_user_terminate_child(argc, argv);
    }
    if (argc > 1 && streq(argv[1], "storageuser")) {
        run_storage_user_child(argc, argv);
    }
    if (argc > 1 && (streq(argv[1], "profileuser") || streq(argv[1], "profileelevated"))) {
        run_profile_user_child(streq(argv[1], "profileelevated"));
    }

    /* A SUN program reads another program's resources with the runtime's .sxe
     * reader, over SXN (system/runtime/sxn_sxe.c): the Command Prompt's name
     * and its icons, and nothing from a file that is not there. */
    {
        static uint8_t blob[16384];
        struct sxe_file file;
        struct sxe_meta meta;
        struct sxe_icons icons;
        char name[64];
        check(sxe_file_open(&file, "/system/console.sxe") == SXE_OK);
        check(sxe_file_load_meta(&file, blob, sizeof(blob), &meta) == SXE_OK &&
              sxe_meta_string(&meta, SXE_TAG_NAME, name, sizeof(name)) > 0 && streq(name, "Command Prompt"));
        check(sxe_file_load_icons(&file, blob, sizeof(blob), &icons) == SXE_OK && icons.image_count > 0);
        sxe_file_close(&file);
        check(file.fd == -1);
        check(sxe_file_open(&file, "/system/no-such-program.sxe") == SXE_ABSENT && file.fd == -1);
        check(sxe_load_meta("/system/console.sxe", blob, sizeof(blob), &meta) == SXE_OK);
    }

    /* In native-test, init starts this program with the text console as its
     * standard output, as a shell starts sysinfo. A native write to that tty
     * handle prints the whole count; it used to be EBADF. */
    {
        static const char line[] = "nativetest: standard output on the text console\n";
        check(sxn_write(1, line, sizeof(line) - 1) == (long)(sizeof(line) - 1));
    }

    /* P1's snapshot contract also works while the pointer is outside the
     * client. Real windowd publication is exercised by linux-xclient. */
    {
        static struct savanxp_gpu_client_surface_header header;
        struct savanxp_wm_desktop_pointer pointer;
        struct sxnwm_client window = {0};
        check(sxnwm_task_list_snapshot(0) == -SAVANXP_EINVAL);
        check(sxnwm_query_pointer(0, &pointer) == -SAVANXP_EINVAL);
        check(sxnwm_query_pointer(&window, &pointer) == -SAVANXP_EINVAL);
        window.header = &header;
        check(sxnwm_query_pointer(&window, &pointer) == -SAVANXP_ENOSYS);
        header.reserved1 = SAVANXP_WM_DESKTOP_POINTER_MAGIC;
        header.desktop_pointer.sequence = 1;
        check(sxnwm_query_pointer(&window, &pointer) == -SAVANXP_EAGAIN);
        header.desktop_pointer.x = 900; header.desktop_pointer.y = 600;
        header.desktop_pointer.origin_x = 20; header.desktop_pointer.origin_y = 30;
        header.desktop_pointer.width = 1280; header.desktop_pointer.height = 800;
        header.desktop_pointer.sequence = 2;
        check(sxnwm_query_pointer(&window, &pointer) == 0 && pointer.x == 900 && pointer.y == 600 &&
            pointer.origin_x == 20 && pointer.origin_y == 30 && pointer.width == 1280 && pointer.height == 800);
    }

    /* Fullscreen launch policy rejects bad arguments before contacting windowd. */
    {
        struct sxnwm_client window = {0};
        check(sxnwm_set_fullscreen(0, 1) == -SAVANXP_EINVAL);
        check(sxnwm_set_fullscreen(&window, 1) == -SAVANXP_EINVAL);
        check(sxnwm_connect_with_launch_flags(0, SAVANXP_DESKTOP_LAUNCH_FLAG_FULLSCREEN) == -SAVANXP_EINVAL);
        check(sxnwm_connect_with_launch_flags(&window, ~SAVANXP_DESKTOP_LAUNCH_FLAG_FULLSCREEN) == -SAVANXP_EINVAL);
    }

    /* A display mode is a window request: bad arguments never reach windowd,
     * and the request carries the mode and hands back windowd's answer. The
     * reply is staged in a header of our own, so the session's mode is left
     * alone; the resolution scenario of tools/shoot.sh drives the real one. */
    {
        static struct savanxp_gpu_client_surface_header header;
        struct sxnwm_client window = {0};
        check(sxnwm_set_display_mode(0, 1024, 768) == -SAVANXP_EINVAL);
        check(sxnwm_set_display_mode(&window, 1024, 768) == -SAVANXP_EINVAL);
        window.header = &header;
        window.request_fd = -1;
        check(sxnwm_set_display_mode(&window, 0, 768) == -SAVANXP_EINVAL);
        check(sxnwm_set_display_mode(&window, 1024, 0) == -SAVANXP_EINVAL);
        check(header.requests.window_sequence == 0u);
        header.requests.window_reply_sequence = 2u;
        header.requests.window_reply_status = -SAVANXP_EIO;
        check(sxnwm_set_display_mode(&window, 1024, 768) == -SAVANXP_EIO);
        check(header.requests.window_sequence == 2u &&
            header.requests.window.action == SAVANXP_WM_WINDOW_ACTION_SET_DISPLAY_MODE &&
            header.requests.window.window_id == 0u && header.requests.window.width == 1024u &&
            header.requests.window.height == 768u);
    }

    /* A settings change is a window request the same way: an empty mask
     * never reaches windowd, and the request carries the mask. Staged in a
     * header of our own, so no window is told; appearance-smoke drives the
     * real one (docs/desktop/DISPLAY_PROPERTIES.md#appearance). */
    {
        static struct savanxp_gpu_client_surface_header header;
        struct sxnwm_client window = {0};
        check(sxnwm_settings_changed(0, SAVANXP_WM_SETTINGS_FONTS) == -SAVANXP_EINVAL);
        check(sxnwm_settings_changed(&window, SAVANXP_WM_SETTINGS_FONTS) == -SAVANXP_EINVAL);
        window.header = &header;
        window.request_fd = -1;
        check(sxnwm_settings_changed(&window, 0) == -SAVANXP_EINVAL);
        check(header.requests.window_sequence == 0u);
        header.requests.window_reply_sequence = 2u;
        header.requests.window_reply_status = 0;
        check(sxnwm_settings_changed(&window, SAVANXP_WM_SETTINGS_FONTS) == 0);
        check(header.requests.window_sequence == 2u &&
            header.requests.window.action == SAVANXP_WM_WINDOW_ACTION_SETTINGS_CHANGED &&
            header.requests.window.window_id == 0u && header.requests.window.width == SAVANXP_WM_SETTINGS_FONTS);
    }
    check(sxn_info(&info) == 0);
    check(info.abi_version == SXN_ABI_VERSION);
    check(info.subsystem_id == 1u);
    check(info.pid != 0u);

    /* Wire-format cross-check: the header must match the trap. */
    check(raw_info(&raw) == 0);
    check(raw.pid == info.pid);

    check(sxn_log("nativetest: standalone SXN alive") == 0);

    /* POSIX numbers from a native process: ENOSYS, no delegation. */
    check(sxn_trap(SAVANXP_SYS_WRITE, 1, (unsigned long)"x", 1) == -SAVANXP_ENOSYS);
    check(sxn_trap(SAVANXP_SYS_GETPID, 0, 0, 0) == -SAVANXP_ENOSYS);

    /* Unknown native number: ENOSYS as well. */
    check(sxn_trap(0x1FFF, 0, 0, 0) == -SAVANXP_ENOSYS);

    /* Waiting on an unrelated pid is ECHILD, like the POSIX path. */
    {
        int status = 0;
        check(sxn_waitpid(0x7fffffffL, &status) == -SAVANXP_ECHILD);
    }

    /* Shared event plus section with the child (handles are inherited). */
    event_handle = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    check(event_handle >= 0);
    section_handle = sxn_section_create(4096, SXN_SECTION_READ | SXN_SECTION_WRITE);
    check(section_handle >= 0);
    base = sxn_map_view(section_handle, SXN_SECTION_READ | SXN_SECTION_WRITE);
    check(base > 0);
    check(sxn_log("nativetest: parent mapped") == 0);
    if (base > 0) {
        *(volatile uint32_t*)base = SXN_PARENT_MARKER;
    }

    /* Self-spawn: the child maps the same section, answers, signals. */
    if (event_handle >= 0 && section_handle >= 0 && base > 0) {
        char event_text[24];
        char section_text[24];
        char request_text[24];
        char* child_argv[5];
        int status = -1;
        long ev_req = -1;
        long child;
        long reaped;
        int round;

        itoau(event_handle, event_text);
        itoau(section_handle, section_text);
        ev_req = sxn_event_create(SXN_EVENT_MANUAL_RESET);
        check(ev_req >= 0);
        itoau(ev_req, request_text);
        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "child";
        child_argv[2] = event_text;
        child_argv[3] = section_text;
        child_argv[4] = request_text;
        child = sxn_spawn("/bin/nativetest.sxe", child_argv, 5);
        check(child > 0);
        if (child > 0) {
            volatile uint32_t* ring = (volatile uint32_t*)base + 16;

            check(sxn_wait_one(event_handle, 5000) == 0);
            check(sxn_log("nativetest: parent woke") == 0);
            check(*(volatile uint32_t*)base == SXN_CHILD_MARKER);
            /* The marker handshake leaves ev signaled; clear it so round 1
             * really waits for the child's first reply. */
            check(sxn_event_reset(event_handle) == 0);
            for (round = 1; round <= SXN_RING_ROUNDS; round += 1) {
                int round_failures = g_failures;

                ring[0] = (uint32_t)round;
                ring[1] = (uint32_t)(round * 3 + 1);
                check(sxn_event_set(ev_req) == 0);
                check(sxn_wait_one(event_handle, SXN_RING_WAIT_MS) == 0);
                check(ring[2] == (uint32_t)(round * 5 + 2));
                check(ring[3] == (uint32_t)round);
                check(sxn_event_reset(event_handle) == 0);
                if (g_failures != round_failures) {
                    break;
                }
            }
            check(sxn_log("nativetest: parent ring done") == 0);
            check(sxn_wait_one(event_handle, 0) == -SAVANXP_ETIMEDOUT);
            reaped = sxn_waitpid(child, &status);
            check(reaped == child);
            check(status == SXN_CHILD_STATUS);
        }
    } else {
        check(0);
    }

    if (base > 0) {
        check(sxn_unmap_view((uint64_t)base) == 0);
    }

    /* Handles, devices and the clock (phase 3 of
     * docs/desktop/DESKTOP_ARCHITECTURE.md). */
    {
        uint64_t first = sxn_clock_ns();
        uint64_t second = sxn_clock_ns();
        long duplicate = -1;
        long gpu = -1;
        long serial = -1;
        struct savanxp_gpu_info gpu_info;
        static const char k_serial_line[] = "nativetest: serial device\n";

        check(first != 0u && second >= first);

        duplicate = sxn_duplicate(event_handle);
        check(duplicate >= 0 && duplicate != event_handle);
        check(sxn_event_set(duplicate) == 0);
        check(sxn_wait_one(event_handle, 0) == 0);
        check(sxn_close(duplicate) == 0);
        check(sxn_close(duplicate) == -SAVANXP_EBADF);
        check(sxn_event_set(duplicate) == -SAVANXP_EBADF);
        /* An event is not a stream. */
        check(sxn_read(event_handle, &gpu_info, sizeof(gpu_info)) == -SAVANXP_EBADF);

        check(sxn_open_device("../disk", SXN_DEVICE_READ) == -SAVANXP_EINVAL);
        check(sxn_open_device("gpu0", 0) == -SAVANXP_EINVAL);
        check(sxn_open_device("nosuchdevice", SXN_DEVICE_READ) == -SAVANXP_ENOENT);
        gpu = sxn_open_device("gpu0", SXN_DEVICE_READ | SXN_DEVICE_WRITE);
        check(gpu >= 0);
        if (gpu >= 0) {
            gpu_info.width = 0;
            check(sxn_device_control(gpu, GPU_IOC_GET_INFO, (unsigned long)&gpu_info) == 0);
            check(gpu_info.width != 0u && gpu_info.height != 0u);
            check_gpu_3d(gpu, &gpu_info);
            check(sxn_close(gpu) == 0);
        }
        serial = sxn_open_device("serial", SXN_DEVICE_WRITE);
        check(serial >= 0);
        if (serial >= 0) {
            check(sxn_write(serial, k_serial_line, sizeof(k_serial_line) - 1u) ==
                (long)(sizeof(k_serial_line) - 1u));
            check(sxn_close(serial) == 0);
        }
        check(sxn_log("nativetest: handles, devices and clock done") == 0);
    }

    /* Ports: a service found by name instead of an inherited channel. */
    {
        struct sxn_port_connection connection;
        char* child_argv[2];
        char request[4] = {0};
        long port = sxn_port_create("nativetest");
        long event = sxn_event_create(SXN_EVENT_MANUAL_RESET);
        long child = -1;
        int status = -1;

        check(port >= 0 && event >= 0);
        check(sxn_port_create("nativetest") == -SAVANXP_EEXIST);
        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "portchild";
        child = sxn_spawn("/bin/nativetest.sxe", child_argv, 2);
        check(child > 0);
        if (port >= 0 && event >= 0 && child > 0) {
            check(sxn_wait_one(port, 5000) == 0);
            check(sxn_port_accept(port, &connection) == 0);
            check(connection.client_pid == (uint32_t)child);
            /* WAIT_MANY on an event and a stream: the child's "ping" makes the
             * pipe readable, which is index 1 (and may still be on its way:
             * this also exercises waking a parked wait from a pipe write). */
            {
                int32_t targets[2];

                targets[0] = (int32_t)event;
                targets[1] = connection.read_handle;
                check(sxn_wait_many(targets, 2, 5000) == 1);
            }
            check(sxn_read(connection.read_handle, request, 4) == 4 && request[0] == 'p' && request[1] == 'i');
            /* A port does not travel: queued on a pipe of its own pending
             * connection it would keep itself alive forever. */
            check(sxn_pipe_send_handle(connection.write_handle, port) == -SAVANXP_EINVAL);
            check(sxn_pipe_send_handle(connection.write_handle, event) == 0);
            check(sxn_write(connection.write_handle, "pong", 4) == 4);
            check(sxn_wait_one(event, 5000) == 0);
            check(sxn_waitpid(child, &status) == child && status == SXN_PORT_CHILD_STATUS);
            check(sxn_close(connection.read_handle) == 0 && sxn_close(connection.write_handle) == 0);
            check(sxn_close(port) == 0);
            {
                int32_t none[2] = {-1, -1};
                check(sxn_port_connect("nativetest", none) == -SAVANXP_ENOENT);
            }
        }
        check(sxn_log("nativetest: ports done") == 0);
    }

    /* WAIT_MANY without a second process: the index of what is signaled, a
     * timeout when nothing is, and a stream that is readable or at its end.
     * The port connects to itself to get a pipe. */
    {
        struct sxn_port_connection self;
        int32_t pipes[2] = {-1, -1};
        int32_t targets[3];
        long port = sxn_port_create("nativetest-wait");
        long quiet = sxn_event_create(SXN_EVENT_MANUAL_RESET);
        long loud = sxn_event_create(SXN_EVENT_MANUAL_RESET);

        check(port >= 0 && quiet >= 0 && loud >= 0);
        check(sxn_port_connect("nativetest-wait", pipes) == 0);
        check(sxn_port_accept(port, &self) == 0);
        targets[0] = (int32_t)quiet;
        targets[1] = (int32_t)loud;
        targets[2] = self.read_handle;
        check(sxn_wait_many(targets, 3, 0) == -SAVANXP_ETIMEDOUT);
        check(sxn_wait_many(targets, 3, 20) == -SAVANXP_ETIMEDOUT);
        check(sxn_event_set(loud) == 0);
        check(sxn_wait_many(targets, 3, 0) == 1);
        check(sxn_event_reset(loud) == 0);
        check(sxn_write(pipes[0], "x", 1) == 1);
        check(sxn_wait_many(targets, 3, 0) == 2);
        /* Level-triggered: still readable until read. */
        check(sxn_wait_many(targets, 3, 0) == 2);
        {
            char byte = 0;
            check(sxn_read(self.read_handle, &byte, 1) == 1 && byte == 'x');
        }
        check(sxn_wait_many(targets, 3, 0) == -SAVANXP_ETIMEDOUT);
        /* The writer gone: end of stream is readable too. */
        check(sxn_close(pipes[0]) == 0);
        check(sxn_wait_many(targets, 3, 0) == 2);
        /* A write end cannot be waited on; neither can nothing. */
        targets[0] = self.write_handle;
        check(sxn_wait_many(targets, 1, 0) == -SAVANXP_EINVAL);
        check(sxn_wait_many(targets, 0, 0) == -SAVANXP_EINVAL);
        /* SET_NONBLOCKING: an empty read and a write with no room say EAGAIN
         * instead of parking the only thread of this process. */
        {
            static char fill[8192];
            char byte = 0;

            /* The reply direction: its writer is alive, so empty is EAGAIN
             * (the request direction already reads as ended). */
            check(sxn_set_nonblocking(pipes[1], 1) == 0);
            check(sxn_read(pipes[1], &byte, 1) == -SAVANXP_EAGAIN);
            check(sxn_set_nonblocking(self.write_handle, 1) == 0);
            check(sxn_write(self.write_handle, fill, sizeof(fill)) == (long)sizeof(fill));
            check(sxn_write(self.write_handle, fill, 1) == -SAVANXP_EAGAIN);
            check(sxn_set_nonblocking(quiet, 1) == -SAVANXP_EBADF);
        }
        check(sxn_close(pipes[1]) == 0 && sxn_close(self.read_handle) == 0 && sxn_close(self.write_handle) == 0);
        check(sxn_close(quiet) == 0 && sxn_close(loud) == 0 && sxn_close(port) == 0);
        check(sxn_log("nativetest: wait many done") == 0);
    }

    /* SPAWN_STDIO: the child gets stdio and nothing else this process holds;
     * SPAWN clones the whole table. */
    {
        char* child_argv[2];
        struct sxn_process_query whole;
        struct sxn_process_query bare;
        long cloned = -1;
        long isolated = -1;
        int status = 0;

        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "sleeper";
        cloned = sxn_spawn("/bin/nativetest.sxe", child_argv, 2);
        isolated = sxn_spawn_stdio("/bin/nativetest.sxe", child_argv, 2);
        check(cloned > 0 && isolated > 0);
        if (cloned > 0 && isolated > 0) {
            check(sxn_process_query(cloned, &whole) == 0 && sxn_process_query(isolated, &bare) == 0);
            /* stdio, plus the event a sleeper creates as soon as it runs: on
             * several cores it may already be running here. */
            check(bare.handle_count <= 4u && whole.handle_count > bare.handle_count);
            check(sxn_terminate(cloned, 0) == 0 && sxn_waitpid(cloned, &status) == cloned);
            check(sxn_terminate(isolated, 0) == 0 && sxn_waitpid(isolated, &status) == isolated);
        }
        check(sxn_log("nativetest: spawn stdio done") == 0);
    }

    /* TERMINATE: a parent ends its child; anybody else's process is refused. */
    {
        char* child_argv[2];
        long child = -1;
        int status = -1;

        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "sleeper";
        child = sxn_spawn("/bin/nativetest.sxe", child_argv, 2);
        check(child > 0);
        if (child > 0) {
            struct sxn_process_query query;

            check(sxn_process_query(child, &query) == 0);
            check(query.pid == (uint32_t)child && query.parent_pid == info.pid &&
                query.state == SXN_PROCESS_RUNNING && streq(query.name, "nativetest.sxe"));
            check(sxn_terminate(child, SXN_TERMINATE_STATUS) == 0);
            /* Ended but not reaped: still there, with its status. */
            check(sxn_process_query(child, &query) == 0);
            check(query.state == SXN_PROCESS_ENDED && query.exit_code == SXN_TERMINATE_STATUS);
            check(sxn_waitpid(child, &status) == child && status == SXN_TERMINATE_STATUS);
            /* Reaped: the pid names nothing any more. */
            check(sxn_terminate(child, 1) == -SAVANXP_ENOENT);
            check(sxn_process_query(child, &query) == -SAVANXP_ENOENT);
        }
        {
            struct sxn_process_query self;

            check(sxn_process_query(info.pid, &self) == 0);
            check(self.pid == info.pid && self.state == SXN_PROCESS_RUNNING && self.handle_count >= 3u);
            check(sxn_process_query(0, &self) == -SAVANXP_ENOENT);
        }
        /* pid 1 is the idle task, which nobody ends; the caller ends itself
         * with EXIT, not TERMINATE. */
        check(sxn_terminate(1, 1) == -SAVANXP_EACCES);
        check(sxn_terminate(info.pid, 1) == -SAVANXP_EINVAL);
        check(sxn_terminate(0, 1) == -SAVANXP_ENOENT);
        check(sxn_log("nativetest: terminate and query done") == 0);
    }

    /* TERMINATE outside the tree: kill's rule (USERS_AND_PERMISSIONS.md). Two
     * sleepers, one the system's and one the user's, and a child started as
     * the user that is the parent of neither. */
    {
        struct sxn_identity user = {1000u, 1000u, 100u, 0u};
        struct sxn_spawn_request request;
        char* sleeper_argv[2];
        char* child_argv[4];
        char system_text[16];
        char user_text[16];
        long system_sleeper;
        long user_sleeper = -1;
        long child = -1;
        int status = -1;

        sleeper_argv[0] = "/bin/nativetest.sxe";
        sleeper_argv[1] = "sleeper";
        system_sleeper = sxn_spawn_stdio("/bin/nativetest.sxe", sleeper_argv, 2);
        sxn_spawn_request_init(&request, "/bin/nativetest.sxe", sleeper_argv, 2);
        user_sleeper = sxn_spawn_ex_as(&request, &user);
        check(system_sleeper > 0 && user_sleeper > 0);
        if (system_sleeper > 0 && user_sleeper > 0) {
            itoau(system_sleeper, system_text);
            itoau(user_sleeper, user_text);
            child_argv[0] = "/bin/nativetest.sxe";
            child_argv[1] = "userterm";
            child_argv[2] = system_text;
            child_argv[3] = user_text;
            sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 4);
            child = sxn_spawn_ex_as(&request, &user);
            check(child > 0);
            check(child > 0 && sxn_waitpid(child, &status) == child && status == 0);
            /* The user's sleeper was ended by the child; reap it. */
            check(sxn_waitpid(user_sleeper, &status) == user_sleeper && status == 1);
        }
        if (system_sleeper > 0) {
            (void)sxn_terminate(system_sleeper, 0);
            (void)sxn_waitpid(system_sleeper, &status);
        }
        check(sxn_log("nativetest: terminate by owner done") == 0);
    }

    /* PROCESS_SNAPSHOT and SYSTEM_INFO: the task list's two reads. */
    {
        struct savanxp_process_info entry;
        struct savanxp_system_info system;
        unsigned long index = 0;
        int found_self = 0;
        int found_idle = 0;
        long result;

        while ((result = sxn_process_snapshot(index, &entry)) == 1) {
            if (entry.pid == info.pid) {
                found_self = streq(entry.name, "nativetest.sxe") && entry.thread_count >= 1u &&
                    entry.uid == 0u && (entry.flags & SAVANXP_PROC_FLAG_SYSTEM) != 0u &&
                    entry.handle_count >= 3u && entry.kernel_ticks <= entry.cpu_ticks;
            }
            if ((entry.flags & SAVANXP_PROC_FLAG_IDLE) != 0u) {
                found_idle = 1;
            }
            index += 1;
        }
        check(result == 0 && found_self && found_idle);
        check(sxn_trap(SXN_SYS_PROCESS_SNAPSHOT, 0, (unsigned long)&entry, SAVANXP_PROCESS_INFO_V1_SIZE - 1u) ==
            -SAVANXP_EINVAL);
        check(sxn_system_info(&system) == 0);
        check(system.cpu_online >= 1u && system.memory_free_bytes > 0u && system.cpu_ticks_total > 0u &&
            system.process_count >= 1u);
        check(sxn_log("nativetest: process snapshot and system info done") == 0);
    }

    /* LOG_READ: the system log Log Viewer shows. A line this process logs
     * comes back under its pid and name, after the kernel's; the sequences
     * only grow; reading past the end is 0. A user sees the kernel's lines,
     * the system's and its own, never another user's. */
    {
        struct sxn_log_record found;
        struct sxn_identity user = {1001u, 1001u, 100u, 0u};
        struct sxn_spawn_request request;
        char* args[] = {"/bin/nativetest.sxe", "log-user"};
        int saw_kernel = 0;
        int ordered = 0;
        int status = -1;
        long child;

        check(sxn_log("nativetest: log-read system marker") == 0);
        check(log_scan("log-read system marker", &found, &saw_kernel, &ordered));
        check(found.pid == info.pid && streq(found.source, "nativetest.sxe") && saw_kernel && ordered);
        check(found.flags == 0u && found.time_ns > 0u);
        check(sxn_log_read(found.sequence + 1000000u, g_log_records, 64) == 0);
        check(sxn_log_read(1, g_log_records, 0) == -SAVANXP_EINVAL);
        check(sxn_trap4(SXN_SYS_LOG_READ, 1, (unsigned long)g_log_records, 1, SXN_LOG_RECORD_V1_SIZE - 1u) ==
            -SAVANXP_EINVAL);
        check(sxn_log_read(1, (struct sxn_log_record*)1, 1) == -SAVANXP_EINVAL);
        sxn_spawn_request_init(&request, args[0], args, 2);
        child = sxn_spawn_ex_as(&request, &user);
        check(child > 0);
        if (child > 0) check(sxn_waitpid(child, &status) == child && status == 0);
        args[1] = "log-other";
        user.uid = user.euid = 1002u;
        status = -1;
        sxn_spawn_request_init(&request, args[0], args, 2);
        child = sxn_spawn_ex_as(&request, &user);
        check(child > 0);
        if (child > 0) check(sxn_waitpid(child, &status) == child && status == 0);
        check(sxn_log_read(found.sequence, g_log_records, 1) == 1 && g_log_records[0].sequence == found.sequence);
        check(sxn_log("nativetest: log read done") == 0);
    }

    test_device_snapshot();

    /* STORAGE_SNAPSHOT (slice 28): the devices Disk Management lists. The
     * scenario boots from a disk, so something is mounted at "/" and holds
     * SxFS, and every partition's parent is a listed disk. */
    {
        struct sxn_storage_device device;
        struct sxn_storage_device devices[32];
        unsigned long index = 0;
        int root = -1;
        long result;
        unsigned long count;
        unsigned long other;

        while (index < 32ul && (result = sxn_storage_snapshot(index, &devices[index])) == 1) {
            if (streq(devices[index].mount_point, "/")) {
                root = (int)index;
            }
            index += 1;
        }
        count = index;
        check(count >= 1ul && (count == 32ul || result == 0));
        check(root >= 0);
        if (root >= 0) {
            check(streq(devices[root].fs_name, "sxfs") || streq(devices[root].fs_name, "sxfs3"));
            check((devices[root].flags & (SXN_STORAGE_MOUNTED | SXN_STORAGE_SYSTEM)) ==
                (SXN_STORAGE_MOUNTED | SXN_STORAGE_SYSTEM));
            check(devices[root].total_bytes > 0u &&
                devices[root].used_bytes + devices[root].free_bytes == devices[root].total_bytes);
        }
        for (index = 0; index < count; ++index) {
            int parent_found = devices[index].kind != SXN_STORAGE_PARTITION;

            check(devices[index].id != 0u && devices[index].generation == devices[0].generation);
            for (other = 0; other < count; ++other) {
                if (other != index) {
                    check(devices[other].id != devices[index].id);
                }
                if (devices[index].kind == SXN_STORAGE_PARTITION && devices[other].id == devices[index].parent_id &&
                    devices[other].kind != SXN_STORAGE_PARTITION) {
                    parent_found = 1;
                }
            }
            check(parent_found);
        }
        check(sxn_storage_snapshot(count, &device) == 0);
        check(sxn_trap(SXN_SYS_STORAGE_SNAPSHOT, 0, (unsigned long)&device, SXN_STORAGE_DEVICE_V1_SIZE - 1u) ==
            -SAVANXP_EINVAL);
        check(sxn_trap(SXN_SYS_STORAGE_SNAPSHOT, 0, 16ul, sizeof(device)) == -SAVANXP_EINVAL);
        check(sxn_log("nativetest: storage snapshot done") == 0);

        /* STORAGE_READ, WRITE and RESCAN. The root's first sector is its SxFS
         * superblock; writing it back is refused while it is mounted, so the
         * image is never touched even if the check were broken: the bytes are
         * the ones just read. */
        if (root >= 0) {
            static uint8_t sector[512];
            struct sxn_identity user = {1000u, 1000u, 100u, 0u};
            struct sxn_spawn_request request;
            char* child_argv[3];
            char id_text[16];
            uint32_t root_id = devices[root].id;
            uint32_t disk_id = devices[root].kind == SXN_STORAGE_PARTITION ? devices[root].parent_id : root_id;
            int status = -1;
            long child;

            check(sxn_storage_read(root_id, 0, 1, sector) == 0);
            check(sector[0] == 'S' && sector[1] == 'X' && sector[2] == 'F' && sector[3] == 'S');
            check(sxn_storage_write(root_id, 0, 1, sector) == -SAVANXP_EBUSY);
            check(sxn_storage_write(disk_id, 0, 1, sector) == -SAVANXP_EBUSY || disk_id == root_id);
            check(sxn_storage_rescan(disk_id) == -SAVANXP_EBUSY);
            check(sxn_storage_read(root_id, 0, 0, sector) == -SAVANXP_EINVAL);
            check(sxn_storage_read(root_id, 0, SXN_STORAGE_MAX_TRANSFER + 1u, sector) == -SAVANXP_EINVAL);
            check(sxn_storage_read(root_id, devices[root].sector_count, 1, sector) == -SAVANXP_EINVAL);
            check(sxn_storage_read(0xfffffff0u, 0, 1, sector) == -SAVANXP_ENODEV);
            for (index = 0; index < count; ++index) {
                if (devices[index].kind == SXN_STORAGE_PARTITION) {
                    check(sxn_storage_rescan(devices[index].id) == -SAVANXP_EINVAL);
                    break;
                }
            }

            /* MOUNT and UNMOUNT: what they refuse. The root is mounted, so
             * mounting it again is busy; mount points live under /mnt only. */
            check(sxn_storage_mount(root_id, "/mnt/again") == -SAVANXP_EBUSY);
            check(sxn_storage_mount(root_id, "/tmp/x") == -SAVANXP_EINVAL);
            check(sxn_storage_mount(root_id, "/mnt/") == -SAVANXP_EINVAL);
            check(sxn_storage_mount(root_id, "/mnt/a/b") == -SAVANXP_EINVAL);
            check(sxn_storage_mount(root_id, "/mnt/..") == -SAVANXP_EINVAL);
            /* READ_ONLY is a flag the call knows (it gets as far as "busy");
             * any other bit is refused. */
            check(sxn_storage_mount_flags(root_id, "/mnt/x", SXN_STORAGE_MOUNT_READ_ONLY) == -SAVANXP_EBUSY);
            check(sxn_storage_mount_flags(root_id, "/mnt/x", 2u) == -SAVANXP_EINVAL);
            check(sxn_storage_mount(0xfffffff0u, "/mnt/x") == -SAVANXP_ENODEV);
            check(sxn_storage_unmount("/") == -SAVANXP_EINVAL);
            check(sxn_storage_unmount("/mnt/nothing") == -SAVANXP_EINVAL);
            /* The boot volume: the development boot drive's FAT partition,
             * mounted at /boot by the kernel and never unmounted. */
            {
                int boot = -1;

                for (index = 0; index < count; ++index) {
                    if ((devices[index].flags & SXN_STORAGE_MOUNTED) != 0u && streq(devices[index].mount_point, "/boot")) {
                        boot = (int)index;
                    }
                }
                check(boot >= 0 && streq(devices[boot].fs_name, "fat"));
                check(boot >= 0 && devices[boot].kind == SXN_STORAGE_PARTITION);
                check(sxn_storage_unmount("/boot") == -SAVANXP_EINVAL);
                /* FAT records no owners: its 0755 and 0644 are made up, and
                 * QUERY_VOLUME says so for a folder on it. */
                {
                    struct sxn_volume_info volume;
                    long folder = sxn_open_directory("/boot");

                    check(folder >= 0);
                    if (folder >= 0) {
                        memset(&volume, 0xff, sizeof(volume));
                        check(sxn_query_volume(folder, &volume) == 0 && volume.flags == 0u);
                        (void)sxn_close(folder);
                    }
                }
            }
            for (index = 0; index < count; ++index) {
                if (devices[index].kind == SXN_STORAGE_DISK && devices[index].scheme != SXN_STORAGE_SCHEME_NONE &&
                    (devices[index].flags & (SXN_STORAGE_MOUNTED | SXN_STORAGE_CHILD_MOUNTED)) == 0u) {
                    /* A partitioned disk's first sector is its table. */
                    check(sxn_storage_mount(devices[index].id, "/mnt/table") == -SAVANXP_EINVAL);
                    break;
                }
            }

            itoau((long)root_id, id_text);
            child_argv[0] = "/bin/nativetest.sxe";
            child_argv[1] = "storageuser";
            child_argv[2] = id_text;
            sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 3);
            child = sxn_spawn_ex_as(&request, &user);
            check(child > 0 && sxn_waitpid(child, &status) == child && status == 0);
            check(sxn_log("nativetest: storage read, write, rescan, mount and unmount done") == 0);
        }
    }

    /* QUERY_IDENTITY and the settings path (sxnprofile.h). This process acts
     * as the system or as the user, depending on how the scenario starts it;
     * its profile follows its real uid. Two children run as the user, one of
     * them elevated, and see /users/user either way. */
    {
        struct sxn_identity identity;
        struct sxn_identity user = {1000u, 1000u, 100u, 0u};
        struct sxn_identity elevated = {1000u, 0u, 100u, 0u};
        struct sxn_spawn_request request;
        char* child_argv[3] = {"/bin/nativetest.sxe", "profileuser", 0};
        char path[96];
        long child;
        int status = -1;

        check(sxn_query_identity(0) == -SAVANXP_EINVAL);
        check(sxn_query_identity((struct sxn_identity*)8) == -SAVANXP_EINVAL);
        check(sxn_query_identity(&identity) == 0);
        check(streq(sxn_profile_directory(), identity.uid == 1000u ? "/users/user" : "/"));
        check(sxn_settings_path(0, 0, path, sizeof(path)) == -SAVANXP_EINVAL);
        check(sxn_settings_path("", 0, path, sizeof(path)) == -SAVANXP_EINVAL);
        check(sxn_settings_path("/abs.cfg", 0, path, sizeof(path)) == -SAVANXP_EINVAL);
        check(sxn_settings_path("x.cfg", 0, 0, sizeof(path)) == -SAVANXP_EINVAL);
        check(sxn_settings_path("x.cfg", 0, path, 0) == -SAVANXP_EINVAL);
        if (identity.uid == 0u) {
            check(sxn_settings_path("nativetest-none.cfg", 1, path, sizeof(path)) == 0 &&
                streq(path, "/nativetest-none.cfg"));
            check(sxn_settings_path("nativetest-none.cfg", 0, path, 4) == -SAVANXP_E2BIG);

            sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 2);
            child = sxn_spawn_ex_as(&request, &user);
            check(child > 0 && sxn_waitpid(child, &status) == child && status == 0);
            child_argv[1] = "profileelevated";
            status = -1;
            sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 2);
            child = sxn_spawn_ex_as(&request, &elevated);
            check(child > 0 && sxn_waitpid(child, &status) == child && status == 0);
        }
        check(sxn_log("nativetest: identity and settings path done") == 0);
    }

    /* PIPE_CREATE: a pipe made by a native process, both ends in its table.
     * Data crosses, the read end is a wait target, and closing the write end
     * is end of stream. */
    {
        int32_t pipe_handles[2] = {-1, -1};
        char buffer[8] = {0};

        check(sxn_pipe_create(pipe_handles) == 0);
        check(pipe_handles[0] >= 0 && pipe_handles[1] >= 0 && pipe_handles[0] != pipe_handles[1]);
        check(sxn_wait_one(pipe_handles[0], 0) == -SAVANXP_ETIMEDOUT);
        check(sxn_write(pipe_handles[1], "abc", 3) == 3);
        check(sxn_wait_many(&pipe_handles[0], 1, 100) == 0);
        check(sxn_read(pipe_handles[0], buffer, sizeof(buffer)) == 3 && buffer[0] == 'a' && buffer[2] == 'c');
        check(sxn_write(pipe_handles[0], "z", 1) < 0);
        check(sxn_close(pipe_handles[1]) == 0);
        check(sxn_read(pipe_handles[0], buffer, sizeof(buffer)) == 0);
        check(sxn_close(pipe_handles[0]) == 0);
        check(sxn_pipe_create(0) == -SAVANXP_EINVAL);
        check(sxn_log("nativetest: pipe create done") == 0);
    }

    /* SPAWN_EX: the child's 0, 1, 2 and 3 are exactly the handles named, and
     * it holds nothing else. Two pipes for stdio (stderr shares stdout, as a
     * console host does) and a third as handle 3. */
    {
        char* child_argv[2];
        struct sxn_spawn_request request;
        int32_t input[2] = {-1, -1};
        int32_t output[2] = {-1, -1};
        int32_t extra[2] = {-1, -1};
        char buffer[16] = {0};
        long child = -1;
        long total = 0;
        int status = -1;

        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "stdiochild";
        check(sxn_pipe_create(input) == 0 && sxn_pipe_create(output) == 0 && sxn_pipe_create(extra) == 0);
        sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 2);
        request.std_handles[0] = input[0];
        request.std_handles[1] = output[1];
        request.std_handles[2] = output[1];
        request.handles[0] = extra[1];
        request.handle_count = 1;
        child = sxn_spawn_ex(&request);
        check(child > 0);
        /* The child holds its own references: the parent's copies of the ends
         * it gave away go, so end of stream reaches the parent. */
        (void)sxn_close(input[0]);
        (void)sxn_close(output[1]);
        (void)sxn_close(extra[1]);
        if (child > 0) {
            check(sxn_write(input[1], "hi\n", 3) == 3);
            for (;;) {
                long count = sxn_read(output[0], buffer + total, sizeof(buffer) - 1u - (unsigned long)total);
                if (count <= 0) {
                    break;
                }
                total += count;
            }
            buffer[total] = '\0';
            check(streq(buffer, "hi\nerr"));
            check(sxn_read(extra[0], buffer, sizeof(buffer)) == 2 && buffer[0] == 'x' && buffer[1] == '3');
            check(sxn_waitpid(child, &status) == child && status == 0);
        }
        (void)sxn_close(input[1]);
        (void)sxn_close(output[0]);
        (void)sxn_close(extra[0]);

        /* Refusals: a handle that is not open, a flag that does not exist,
         * more extra handles than fit. */
        sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 2);
        request.std_handles[1] = 60;
        check(sxn_spawn_ex(&request) == -SAVANXP_EBADF);
        sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 2);
        request.flags = 1;
        check(sxn_spawn_ex(&request) == -SAVANXP_EINVAL);
        sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 2);
        request.handle_count = SXN_SPAWN_MAX_HANDLES + 1u;
        check(sxn_spawn_ex(&request) == -SAVANXP_EINVAL);
        check(sxn_log("nativetest: spawn ex done") == 0);
    }

    /* SPAWN_EX in a directory: a POSIX child starts where the flag says (its
     * shell's pwd answers it) and, without the flag, at "/", since a native
     * parent has no current directory to pass on. A directory that is not
     * one fails the spawn before any child exists. */
    {
        char* pwd_argv[3];
        struct sxn_spawn_request request;
        const char* const directories[2] = {"/system", 0};
        const char* const expected[2] = {"/system\n", "/\n"};

        pwd_argv[0] = "/bin/sh";
        pwd_argv[1] = "-c";
        pwd_argv[2] = "pwd";
        for (int run = 0; run < 2; ++run) {
            int32_t output[2] = {-1, -1};
            char buffer[32] = {0};
            long total = 0;
            long child;
            int status = -1;

            check(sxn_pipe_create(output) == 0);
            sxn_spawn_request_init(&request, "/bin/sh", pwd_argv, 3);
            request.std_handles[1] = output[1];
            child = directories[run] != 0 ? sxn_spawn_ex_in(&request, directories[run]) : sxn_spawn_ex(&request);
            check(child > 0);
            (void)sxn_close(output[1]);
            if (child > 0) {
                for (;;) {
                    long count = sxn_read(output[0], buffer + total, sizeof(buffer) - 1u - (unsigned long)total);
                    if (count <= 0) {
                        break;
                    }
                    total += count;
                }
                buffer[total] = '\0';
                check(streq(buffer, expected[run]));
                check(sxn_waitpid(child, &status) == child && status == 0);
            }
            (void)sxn_close(output[0]);
        }

        sxn_spawn_request_init(&request, "/bin/sh", pwd_argv, 3);
        check(sxn_spawn_ex_in(&request, "system") == -SAVANXP_EINVAL);
        sxn_spawn_request_init(&request, "/bin/sh", pwd_argv, 3);
        check(sxn_spawn_ex_in(&request, "/no/such/directory") == -SAVANXP_ENOENT);
        sxn_spawn_request_init(&request, "/bin/sh", pwd_argv, 3);
        check(sxn_spawn_ex_in(&request, "/bin/sh") == -SAVANXP_ENOTDIR);
        check(sxn_log("nativetest: spawn in directory done") == 0);
    }

    /* TERMINATE reaches a grandchild: the middle child reports its sleeper's
     * pid, this process ends the sleeper, and the middle child exits with the
     * status its waitpid saw. */
    {
        char* child_argv[2];
        struct sxn_spawn_request request;
        int32_t report[2] = {-1, -1};
        int32_t grandchild = 0;
        long middle = -1;
        int status = -1;

        child_argv[0] = "/bin/nativetest.sxe";
        child_argv[1] = "middle";
        check(sxn_pipe_create(report) == 0);
        sxn_spawn_request_init(&request, "/bin/nativetest.sxe", child_argv, 2);
        request.std_handles[1] = report[1];
        middle = sxn_spawn_ex(&request);
        check(middle > 0);
        (void)sxn_close(report[1]);
        if (middle > 0) {
            check(sxn_read(report[0], &grandchild, sizeof(grandchild)) == (long)sizeof(grandchild));
            check(grandchild > 0 && grandchild != (int32_t)middle);
            if (grandchild > 0) {
                struct sxn_process_query query;

                check(sxn_process_query(grandchild, &query) == 0 && query.parent_pid == (uint32_t)middle);
                check(sxn_terminate(grandchild, SXN_TERMINATE_STATUS) == 0);
            }
            check(sxn_waitpid(middle, &status) == middle && status == SXN_TERMINATE_STATUS);
        }
        (void)sxn_close(report[0]);
        check(sxn_log("nativetest: terminate descendant done") == 0);
    }

    test_files();
    test_file_locks();
    test_dir_watch();
    test_pty_allocation();
    test_random();
    test_clock_status();
    test_timezone();
    test_set_system_time();
    test_libc_platform();
    test_system_time_ns();
    test_clipboard();
    test_clipboard_calls();
    test_drag_calls();
    test_clipboard_changes();
    test_view_at();
    test_protect_view();
    test_file_sections();
    test_system_time();
    test_pointer_speed();
    test_code32();
    test_syscall_trap();
    test_runtime_exit();
    test_threads(&info);
    test_thread_bases();
    test_thread_heap(&info);
    test_address_waits();
    test_audio();

    /* The heap (docs/userland/NATIVE_HEAP.md). The bootstrap arena is BSS and
     * needs no system call; the arenas past it come from the native page
     * source (system/runtime/sxn_runtime.c): sections, mapped and their
     * handles closed. Several MiB held at once, each block its own pattern so
     * an overlap shows; no descriptor left behind; then allocate-and-free
     * round after round, where every free empties an arena and gives it back
     * (sx_arena_release) and the next allocation maps one again. A refused
     * 1 MiB here would mean the runtime's weak POSIX page source is the one
     * linked: ENOSYS. */
    {
        enum { HEAP_BLOCKS = 4 };
        static const unsigned long sizes[HEAP_BLOCKS] = {
            64ul * 1024ul, 1024ul * 1024ul, 3ul * 1024ul * 1024ul, 6ul * 1024ul * 1024ul};
        unsigned char* blocks[HEAP_BLOCKS] = {0, 0, 0, 0};
        struct sxn_process_query before;
        struct sxn_process_query after;
        unsigned long index;
        unsigned long offset;
        int round;
        int intact = 1;

        check(sxn_process_query(info.pid, &before) == 0);
        for (index = 0; index < HEAP_BLOCKS; ++index) {
            blocks[index] = (unsigned char*)malloc(sizes[index]);
            check(blocks[index] != 0);
        }
        for (index = 0; index < HEAP_BLOCKS; ++index) {
            if (blocks[index] == 0) {
                continue;
            }
            for (offset = 0; offset < sizes[index]; offset += 4096ul) {
                blocks[index][offset] = (unsigned char)(index * 37u + (offset >> 12));
            }
            blocks[index][sizes[index] - 1u] = (unsigned char)(0xA0u + index);
        }
        for (index = 0; index < HEAP_BLOCKS; ++index) {
            if (blocks[index] == 0) {
                continue;
            }
            for (offset = 0; offset < sizes[index]; offset += 4096ul) {
                if (blocks[index][offset] != (unsigned char)(index * 37u + (offset >> 12))) {
                    intact = 0;
                }
            }
            if (blocks[index][sizes[index] - 1u] != (unsigned char)(0xA0u + index)) {
                intact = 0;
            }
        }
        check(intact);
        for (index = 0; index < HEAP_BLOCKS; ++index) {
            free(blocks[index]);
        }
        check(sxn_process_query(info.pid, &after) == 0 && after.handle_count == before.handle_count);

        for (round = 0; round < 24; ++round) {
            unsigned long size = 2ul * 1024ul * 1024ul + (unsigned long)round * 4096ul;
            unsigned char* block = (unsigned char*)malloc(size);

            check(block != 0);
            if (block == 0) {
                break;
            }
            block[0] = (unsigned char)round;
            block[size - 1u] = (unsigned char)~round;
            check(block[0] == (unsigned char)round && block[size - 1u] == (unsigned char)~round);
            free(block);
        }
        check(sxn_log("nativetest: heap: arenas from the native page source") == 0);
    }

    /* F4: USB client syscall validation (bad handle rejected with -EBADF,
     * unknown USB interface claim rejected with -ENOENT, unknown flags with -EINVAL). */
    {
        struct sxn_device_usb_op uop;
        struct sxn_device_claim_request ureq;
        struct sxn_device_claim_info uinfo;
        struct sxn_identity me;
        int is_sys = 0;
        memset(&me, 0, sizeof(me));
        if (sxn_query_identity(&me) == 0 && me.euid == 0u) {
            is_sys = 1;
        }
        memset(&uop, 0, sizeof(uop));
        uop.op = SXN_DEVICE_USB_GET_INFO;
        check(sxn_device_usb_op(-1, &uop) == -SX_EBADF);
        memset(&ureq, 0, sizeof(ureq));
        ureq.instance_id = 0x7fffffffu;
        ureq.flags = SXN_DEVICE_CLAIM_USB;
        memcpy(ureq.driver_name, "nativetest", 11);
        const long rc = sxn_device_claim(&ureq, &uinfo);
        check(is_sys ? (rc == -SX_ENOENT) : (rc == -SX_EPERM));
        /* Unknown claim flags are rejected with -EINVAL for system, -EPERM for normal user. */
        ureq.flags = 0x80000000u;
        const long rc_flags = sxn_device_claim(&ureq, &uinfo);
        check(is_sys ? (rc_flags == -SX_EINVAL) : (rc_flags == -SX_EPERM));
    }

    /* D5: generation-based device change notifications (1-to-1 generation/event invariant). */
    {
        struct sxn_device_event evs[8];
        struct sxn_device_events_status st;
        memset(&st, 0, sizeof(st));
        const long n = sxn_device_events(0, evs, 8, &st);
        check(n >= 0 && st.current_generation >= 1u);
        const uint64_t gen_before = st.current_generation;
        const long n2 = sxn_device_events(gen_before, evs, 8, &st);
        check(n2 == 0 && st.overflow == 0u);
        /* RESCAN must bump generation by 1 and emit exactly 1 event per increment. */
        check(sxn_device_manage(0, SXN_DEVICE_CTL_RESCAN, 0) == 0);
        const long n3 = sxn_device_events(gen_before, evs, 8, &st);
        check(st.current_generation >= gen_before + 1u);
        check(st.overflow == 0u);
        check((uint64_t)n3 == (st.current_generation - gen_before));
        check(n3 >= 1 && evs[n3 - 1].generation == st.current_generation);
    }

    /* D6: device management control actions (privileged vs unprivileged checks). */
    {
        struct sxn_identity me;
        int is_sys = 0;
        memset(&me, 0, sizeof(me));
        if (sxn_query_identity(&me) == 0 && me.euid == 0u) {
            is_sys = 1;
        }
        const long r_bad_flags = sxn_device_manage(0, SXN_DEVICE_CTL_RESCAN, 1);
        check(r_bad_flags == -SX_EINVAL);
        const long r_rescan = sxn_device_manage(0, SXN_DEVICE_CTL_RESCAN, 0);
        check(r_rescan == 0);
        const long r_stale = sxn_device_manage(0x7fffffffu, SXN_DEVICE_CTL_DISABLE, 0);
        check(is_sys ? (r_stale == -SX_ENOENT) : (r_stale == -SX_EPERM));
        const long r_eject = sxn_device_manage(0x7fffffffu, SXN_DEVICE_CTL_EJECT, 0);
        check(is_sys ? (r_eject == -SX_EINVAL) : (r_eject == -SX_EPERM));
        const long r_bad_op = sxn_device_manage(0, 99u, 0);
        check(is_sys ? (r_bad_op == -SX_EINVAL) : (r_bad_op == -SX_EPERM));
        check(sxn_device_policy(99u, 0) == -SX_EINVAL);

        if (is_sys) {
            /* Spawn an unprivileged child (uid=euid=gid=65534, matching IUD host
             * identity) to assert exact permission boundaries without ambiguity. */
            struct sxn_identity unpriv = {65534u, 65534u, 65534u, 0u};
            struct sxn_spawn_request request;
            char* args[] = {"/bin/nativetest.sxe", "device-user"};
            int status = -1;
            sxn_spawn_request_init(&request, args[0], args, 2);
            const long child = sxn_spawn_ex_as(&request, &unpriv);
            check(child > 0);
            if (child > 0) {
                check(sxn_waitpid(child, &status) == child && status == 0);
            }

            /* Verify holder protection on held PCI devices (-EBUSY while class
             * cores/services hold sessions). Full unheld DISABLE -> DISABLE ->
             * ENABLE -> RESTART is exercised by lifecycle-rtl8139. */
            static struct sxn_device_info devs[64];
            const long total = sxn_device_snapshot(devs, 64);
            const long count = total > 64 ? 64 : total;
            for (long i = 0; i < count; ++i) {
                if (devs[i].bus == SXN_DEVICE_BUS_PCI &&
                    devs[i].state == SXN_DEVICE_STARTED &&
                    streq(devs[i].driver, "virtio-rng")) {
                    check(sxn_device_manage(devs[i].id, SXN_DEVICE_CTL_DISABLE, 0) == -SX_EBUSY);
                    break;
                }
            }
        }
    }

    /* K-2 (POLISH_ROADMAP): fair storage turn under read contention plus
     * kill-while-parked safety so a killed storage waiter never leaves the
     * reserved turn stuck. */
    {
        char* victim_args[] = {"/bin/nativetest.sxe", "storage-kill-victim"};
        long victims[2];
        victims[0] = sxn_spawn("/bin/nativetest.sxe", victim_args, 2);
        victims[1] = sxn_spawn("/bin/nativetest.sxe", victim_args, 2);
        check(victims[0] > 0 && victims[1] > 0);
        int ok_opens = 0;
        for (int iter = 0; iter < 80; ++iter) {
            const long fh = sxn_open_file("/bin/nativetest.sxe", 0);
            if (fh >= 0) {
                ok_opens += 1;
                (void)sxn_close(fh);
            }
        }
        check(ok_opens == 80);
        for (int i = 0; i < 2; ++i) {
            if (victims[i] > 0) {
                int32_t vstatus = 0;
                check(sxn_terminate(victims[i], 99) == 0);
                check(sxn_waitpid(victims[i], &vstatus) == victims[i] && vstatus == 99);
            }
        }
        /* Storage must remain immediately acquirable after killing parked waiters. */
        int post_kill_opens = 0;
        for (int iter = 0; iter < 40; ++iter) {
            const long fh = sxn_open_file("/bin/nativetest.sxe", 0);
            if (fh >= 0) {
                post_kill_opens += 1;
                (void)sxn_close(fh);
            }
        }
        check(post_kill_opens == 40);
    }

    test_resource_reclamation(info.pid);
    sxn_exit(g_failures == 0 ? 0 : 1);
    __builtin_unreachable();
}
