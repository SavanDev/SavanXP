/*
 * smpstress: multi-core SUN concurrency and race stress test.
 *
 * Built as an external SUN program (EI_OSABI=0x53):
 *   ./tools/build-user.sh --source sdk/smpstress --name smpstress --native
 *
 * Runs headless from init:
 *   ./build.sh smoke smp-stress
 *   ./build.sh smoke --accel kvm --smp 4 --scenario smp-stress
 *
 * Exercises concurrent multi-core kernel paths as the big kernel lock is
 * dismantled (docs/roadmaps/open/SMP_ROADMAP.md, phase 5):
 *   1. Slice 5.2 storage: concurrent 64 KiB unlocked disk reads, writeback
 *      writes/flushes, sibling handle close-while-reading, and spawn-with-cwd
 *      lookups while reads own storage.
 *   2. Slice 5.4a TLB & views: concurrent section creation, mapping,
 *      protection changes, unmapping and deferred view reclamation across
 *      threads sharing an address space.
 *   3. Slice 5.4b/5.5 wait/wake: tight wait_address/wake_address ping-pong
 *      to catch lost wakes across cores.
 *   4. Slice 5.5 IPC objects: concurrent multi-pair pipe streaming with
 *      integrity and EOF checks alongside event/wait_many storms.
 *   5. Scheduler & leaf locks: rapid thread create/join churn combined with
 *      concurrent heap allocations and klog reads.
 *   6. Unlocked clock/TLS/wake syscalls racing a BKL holder.
 *   7. Slice 5.5 round trips: pipe + event wait_many echo racing handle
 *      duplicate/close and view map/unmap in the same process.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/savanxp_native_abi.h"
#include "sxn/sxn.h"

#define SMP_STACK_BYTES (64u * 1024u)
#define SMP_CHILD_NOOP_EXIT 77

static volatile int32_t g_failures = 0;

static void log_line(const char* text) {
    (void)sxn_log(text);
}

static void check_at(int ok, int line, const char* what) {
    char message[160];

    if (ok) {
        return;
    }
    __atomic_fetch_add(&g_failures, 1, __ATOMIC_SEQ_CST);
    snprintf(message, sizeof(message), "smpstress: FAIL line %d: %s", line, what);
    log_line(message);
}

#define CHECK(cond, what) check_at((cond) != 0, __LINE__, (what))

static void* alloc_thread_stack(uint64_t* base_out) {
    long section = sxn_section_create(SMP_STACK_BYTES, SXN_SECTION_READ | SXN_SECTION_WRITE);
    long base;

    if (section < 0) {
        return 0;
    }
    base = sxn_map_view(section, SXN_SECTION_READ | SXN_SECTION_WRITE);
    (void)sxn_close(section);
    if (base <= 0) {
        return 0;
    }
    *base_out = (uint64_t)base;
    return (void*)(base + (long)SMP_STACK_BYTES);
}

static void free_thread_stack(uint64_t base) {
    if (base != 0) {
        (void)sxn_unmap_view(base);
    }
}

static void spin_wait_go(volatile uint32_t* go) {
    while (__atomic_load_n(go, __ATOMIC_ACQUIRE) == 0u) {
        __asm__ volatile("pause" ::: "memory");
    }
}

/* --- Phase 1: 5.2 storage unlocked-read, writeback, close-race, spawn-in -- */

#define STORAGE_SRC_PATH "/tmp/smpstress_src.bin"
#define STORAGE_SRC_SIZE (256u * 1024u)
#define STORAGE_CHUNK_SIZE (64u * 1024u)
#define STORAGE_READ_ROUNDS 24u
#define STORAGE_WRITE_ROUNDS 12u
#define STORAGE_CLOSE_ROUNDS 80u
#define STORAGE_SPAWN_ROUNDS 10u

static uint8_t g_storage_expected[STORAGE_CHUNK_SIZE];
static uint8_t g_storage_read_buf[STORAGE_CHUNK_SIZE];
static uint8_t g_storage_write_buf[32u * 1024u];
static uint8_t g_storage_verify_buf[32u * 1024u];
static uint8_t g_close_race_buf[4096];

static volatile uint32_t g_storage_go = 0;
static volatile uint32_t g_storage_stop = 0;
static volatile int32_t g_raced_handle = -1;
static volatile uint32_t g_close_racer_reads = 0;

static uint8_t storage_pattern_byte(uint32_t offset) {
    return (uint8_t)(((offset * 31u) ^ (offset >> 7) ^ 0x5au) & 0xffu);
}

static int verify_storage_range(const uint8_t* data, uint32_t offset, uint32_t length) {
    uint32_t i;

    for (i = 0; i < length; ++i) {
        if (data[i] != storage_pattern_byte(offset + i)) {
            return 0;
        }
    }
    return 1;
}

static void storage_reader_thread(void* arg) {
    long handle;
    uint32_t round;

    (void)arg;
    spin_wait_go(&g_storage_go);
    handle = sxn_open_file(STORAGE_SRC_PATH, SXN_FILE_READ);
    CHECK(handle >= 0, "storage reader open");
    if (handle >= 0) {
        for (round = 0; round < STORAGE_READ_ROUNDS; ++round) {
            uint32_t off;
            for (off = 0; off < STORAGE_SRC_SIZE; off += STORAGE_CHUNK_SIZE) {
                long got = sxn_read_at(handle, g_storage_read_buf, STORAGE_CHUNK_SIZE, off);
                CHECK(got == (long)STORAGE_CHUNK_SIZE, "storage bulk read_at length");
                if (got == (long)STORAGE_CHUNK_SIZE) {
                    CHECK(verify_storage_range(g_storage_read_buf, off, STORAGE_CHUNK_SIZE),
                          "storage bulk read_at content");
                }
            }
        }
        (void)sxn_close(handle);
    }
    sxn_thread_exit(0);
}

static void storage_writer_thread(void* arg) {
    uint32_t round;
    char path[64];

    (void)arg;
    spin_wait_go(&g_storage_go);
    for (round = 0; round < STORAGE_WRITE_ROUNDS; ++round) {
        uint32_t slot = round & 3u;
        uint8_t tag = (uint8_t)(0x30u + round);
        long fd;
        long got;
        uint32_t i;

        snprintf(path, sizeof(path), "/tmp/smpstress_w%u.bin", (unsigned)slot);
        memset(g_storage_write_buf, tag, sizeof(g_storage_write_buf));
        fd = sxn_create_file(path, SXN_CREATE_ALWAYS);
        CHECK(fd >= 0, "storage writer create");
        if (fd < 0) {
            continue;
        }
        CHECK(sxn_write(fd, g_storage_write_buf, sizeof(g_storage_write_buf)) == (long)sizeof(g_storage_write_buf),
              "storage writer write");
        CHECK(sxn_flush_file(fd) == 0, "storage writer flush");
        (void)sxn_close(fd);

        fd = sxn_open_file(path, SXN_FILE_READ);
        CHECK(fd >= 0, "storage writer reopen");
        if (fd >= 0) {
            got = sxn_read_at(fd, g_storage_verify_buf, sizeof(g_storage_verify_buf), 0);
            CHECK(got == (long)sizeof(g_storage_verify_buf), "storage writer verify read");
            if (got == (long)sizeof(g_storage_verify_buf)) {
                int ok = 1;
                for (i = 0; i < sizeof(g_storage_verify_buf); i += 64u) {
                    if (g_storage_verify_buf[i] != tag) {
                        ok = 0;
                        break;
                    }
                }
                CHECK(ok, "storage writer verify bytes");
            }
            (void)sxn_close(fd);
        }
    }
    sxn_thread_exit(0);
}

static void storage_closer_thread(void* arg) {
    uint32_t round;

    (void)arg;
    spin_wait_go(&g_storage_go);
    for (round = 0; round < STORAGE_CLOSE_ROUNDS; ++round) {
        long fd = sxn_open_file(STORAGE_SRC_PATH, SXN_FILE_READ);
        long dup;
        int32_t old;
        uint32_t spin;

        CHECK(fd >= 0, "close racer open");
        if (fd < 0) {
            continue;
        }
        dup = sxn_duplicate(fd);
        CHECK(dup >= 0, "close racer duplicate");
        (void)sxn_close(fd);
        if (dup < 0) {
            continue;
        }
        __atomic_store_n(&g_raced_handle, (int32_t)dup, __ATOMIC_RELEASE);
        for (spin = 0; spin < 200u; ++spin) {
            __asm__ volatile("pause" ::: "memory");
        }
        old = __atomic_exchange_n(&g_raced_handle, -1, __ATOMIC_ACQ_REL);
        if (old >= 0) {
            (void)sxn_close(old);
        }
    }
    __atomic_store_n(&g_storage_stop, 1u, __ATOMIC_RELEASE);
    sxn_thread_exit(0);
}

static void storage_close_reader_thread(void* arg) {
    (void)arg;
    spin_wait_go(&g_storage_go);
    while (__atomic_load_n(&g_storage_stop, __ATOMIC_ACQUIRE) == 0u) {
        int32_t fd = __atomic_load_n(&g_raced_handle, __ATOMIC_ACQUIRE);
        long got;

        if (fd < 0) {
            __asm__ volatile("pause" ::: "memory");
            continue;
        }
        got = sxn_read_at(fd, g_close_race_buf, sizeof(g_close_race_buf), 0);
        if (got > 0) {
            CHECK(got == (long)sizeof(g_close_race_buf), "close racer read full chunk");
            CHECK(verify_storage_range(g_close_race_buf, 0, (uint32_t)got), "close racer read integrity");
            __atomic_fetch_add(&g_close_racer_reads, 1u, __ATOMIC_RELAXED);
        } else {
            /* Concurrent close may invalidate the handle or recycle it while
             * the sibling closes it; EBADF (or ESPIPE if reused briefly by a
             * pipe in another phase) is expected, never a crash or corruption. */
            CHECK(got == -SAVANXP_EBADF, "close racer expected EBADF on closed handle");
        }
    }
    sxn_thread_exit(0);
}

static void test_storage_5_2(const char* self_path) {
    long fd;
    uint32_t off;
    uint32_t i;
    uint64_t stacks[4] = {0, 0, 0, 0};
    int32_t threads[4] = {-1, -1, -1, -1};
    void (*entries[4])(void*) = {
        storage_reader_thread,
        storage_writer_thread,
        storage_closer_thread,
        storage_close_reader_thread,
    };

    log_line("smpstress: phase 1 (storage 5.2 concurrency)");

    /* Create the 256 KiB read fixture. */
    fd = sxn_create_file(STORAGE_SRC_PATH, SXN_CREATE_ALWAYS);
    CHECK(fd >= 0, "create storage source");
    if (fd < 0) {
        return;
    }
    for (off = 0; off < STORAGE_SRC_SIZE; off += STORAGE_CHUNK_SIZE) {
        for (i = 0; i < STORAGE_CHUNK_SIZE; ++i) {
            g_storage_expected[i] = storage_pattern_byte(off + i);
        }
        CHECK(sxn_write(fd, g_storage_expected, STORAGE_CHUNK_SIZE) == (long)STORAGE_CHUNK_SIZE,
              "write storage source chunk");
    }
    CHECK(sxn_flush_file(fd) == 0, "flush storage source");
    (void)sxn_close(fd);

    __atomic_store_n(&g_storage_go, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_storage_stop, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_raced_handle, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_close_racer_reads, 0u, __ATOMIC_RELAXED);

    for (i = 0; i < 4u; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "storage thread stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(entries[i], 0, sp, 0);
            CHECK(threads[i] >= 0, "storage thread create");
        }
    }
    __atomic_store_n(&g_storage_go, 1u, __ATOMIC_RELEASE);

    /* Main thread concurrently exercises sxn_spawn_ex_in while unlocked reads run. */
    for (i = 0; i < STORAGE_SPAWN_ROUNDS; ++i) {
        char* child_argv[3];
        struct sxn_spawn_request req;
        long pid;
        int status = -1;

        child_argv[0] = (char*)self_path;
        child_argv[1] = (char*)"child-noop";
        child_argv[2] = 0;
        sxn_spawn_request_init(&req, self_path, child_argv, 2);
        pid = sxn_spawn_ex_in(&req, "/tmp");
        CHECK(pid > 0, "storage spawn_ex_in");
        if (pid > 0) {
            CHECK(sxn_waitpid(pid, &status) == pid, "storage spawn waitpid");
            CHECK(status == SMP_CHILD_NOOP_EXIT, "storage spawn child status");
        }
    }

    for (i = 0; i < 4u; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 60000) == 0, "storage thread join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }

    (void)sxn_delete_path(STORAGE_SRC_PATH);
    for (i = 0; i < 4u; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/tmp/smpstress_w%u.bin", (unsigned)i);
        (void)sxn_delete_path(path);
    }
}

/* --- Phase 2: 5.4a TLB & section view concurrency ------------------------- */

#define TLB_THREADS 4u
#define TLB_ROUNDS 60u
#define TLB_VIEW_BYTES 8192u

static volatile uint32_t g_tlb_go = 0;

static void tlb_worker_thread(void* arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;
    uint32_t round;

    spin_wait_go(&g_tlb_go);
    for (round = 0; round < TLB_ROUNDS; ++round) {
        long sec = sxn_section_create(TLB_VIEW_BYTES, SXN_SECTION_READ | SXN_SECTION_WRITE);
        long base;
        volatile uint64_t* words;
        uint64_t seed = ((uint64_t)(id + 1u) << 40) | ((uint64_t)round << 16) | 0x9e37u;
        uint32_t w;

        CHECK(sec >= 0, "tlb section create");
        if (sec < 0) {
            continue;
        }
        base = sxn_map_view(sec, SXN_SECTION_READ | SXN_SECTION_WRITE);
        CHECK(base > 0, "tlb map view");
        if (base <= 0) {
            (void)sxn_close(sec);
            continue;
        }
        words = (volatile uint64_t*)(uintptr_t)base;
        for (w = 0; w < TLB_VIEW_BYTES / sizeof(uint64_t); ++w) {
            words[w] = seed ^ (uint64_t)w;
        }
        CHECK(sxn_protect_view((uint64_t)base, SXN_SECTION_READ) == 0, "tlb protect read-only");
        for (w = 0; w < TLB_VIEW_BYTES / sizeof(uint64_t); w += 16u) {
            if (words[w] != (seed ^ (uint64_t)w)) {
                CHECK(0, "tlb read-only verify mismatch");
                break;
            }
        }
        CHECK(sxn_protect_view((uint64_t)base, SXN_SECTION_READ | SXN_SECTION_WRITE) == 0,
              "tlb protect read-write");
        for (w = 0; w < TLB_VIEW_BYTES / sizeof(uint64_t); w += 16u) {
            words[w] = ~(seed ^ (uint64_t)w);
        }
        for (w = 0; w < TLB_VIEW_BYTES / sizeof(uint64_t); w += 16u) {
            if (words[w] != ~(seed ^ (uint64_t)w)) {
                CHECK(0, "tlb inverted verify mismatch");
                break;
            }
        }
        CHECK(sxn_unmap_view((uint64_t)base) == 0, "tlb unmap view");
        CHECK(sxn_close(sec) == 0, "tlb close section");
    }
    sxn_thread_exit(0);
}

static void test_tlb_sections_5_4(void) {
    uint64_t stacks[TLB_THREADS] = {0};
    int32_t threads[TLB_THREADS] = {-1, -1, -1, -1};
    uint32_t i;

    log_line("smpstress: phase 2 (TLB & section views)");
    __atomic_store_n(&g_tlb_go, 0u, __ATOMIC_RELAXED);
    for (i = 0; i < TLB_THREADS; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "tlb thread stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(tlb_worker_thread, (void*)(uintptr_t)i, sp, 0);
            CHECK(threads[i] >= 0, "tlb thread create");
        }
    }
    __atomic_store_n(&g_tlb_go, 1u, __ATOMIC_RELEASE);
    for (i = 0; i < TLB_THREADS; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 60000) == 0, "tlb thread join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
}

/* --- Phase 3: wait_address / wake_address lost-wake stress ---------------- */

#define WA_PAIRS 2u
#define WA_ROUNDS 1000u

struct WaitAddressPair {
    volatile uint32_t turn;
    volatile uint32_t go;
};

static struct WaitAddressPair g_wa_pairs[WA_PAIRS];

static void wa_producer_thread(void* arg) {
    struct WaitAddressPair* pair = (struct WaitAddressPair*)arg;
    uint32_t round;

    spin_wait_go(&pair->go);
    for (round = 0; round < WA_ROUNDS; ++round) {
        uint32_t odd = round * 2u + 1u;
        uint32_t next_even = odd + 1u;

        __atomic_store_n(&pair->turn, odd, __ATOMIC_SEQ_CST);
        (void)sxn_wake_address(&pair->turn, 1u);
        while (__atomic_load_n(&pair->turn, __ATOMIC_SEQ_CST) == odd) {
            long r = sxn_wait_address(&pair->turn, odd, sizeof(uint32_t), 10000);
            if (r == -SAVANXP_ETIMEDOUT) {
                CHECK(0, "wait_address producer lost wake");
                sxn_thread_exit(1);
            }
            CHECK(r == 0 || r == -SAVANXP_EAGAIN, "wait_address producer result");
        }
        CHECK(__atomic_load_n(&pair->turn, __ATOMIC_SEQ_CST) == next_even, "wait_address producer turn value");
    }
    sxn_thread_exit(0);
}

static void wa_consumer_thread(void* arg) {
    struct WaitAddressPair* pair = (struct WaitAddressPair*)arg;
    uint32_t round;

    spin_wait_go(&pair->go);
    for (round = 0; round < WA_ROUNDS; ++round) {
        uint32_t even = round * 2u;
        uint32_t odd = even + 1u;
        uint32_t next_even = even + 2u;

        while (__atomic_load_n(&pair->turn, __ATOMIC_SEQ_CST) == even) {
            long r = sxn_wait_address(&pair->turn, even, sizeof(uint32_t), 10000);
            if (r == -SAVANXP_ETIMEDOUT) {
                CHECK(0, "wait_address consumer lost wake");
                sxn_thread_exit(1);
            }
            CHECK(r == 0 || r == -SAVANXP_EAGAIN, "wait_address consumer result");
        }
        CHECK(__atomic_load_n(&pair->turn, __ATOMIC_SEQ_CST) == odd, "wait_address consumer turn value");
        __atomic_store_n(&pair->turn, next_even, __ATOMIC_SEQ_CST);
        (void)sxn_wake_address(&pair->turn, 1u);
    }
    sxn_thread_exit(0);
}

static void test_wait_address_lost_wake(void) {
    uint64_t stacks[WA_PAIRS * 2u] = {0};
    int32_t threads[WA_PAIRS * 2u] = {-1, -1, -1, -1};
    uint32_t p;
    uint32_t i;

    log_line("smpstress: phase 3 (wait_address lost-wake)");
    for (p = 0; p < WA_PAIRS; ++p) {
        void* sp0 = alloc_thread_stack(&stacks[p * 2u]);
        void* sp1 = alloc_thread_stack(&stacks[p * 2u + 1u]);
        g_wa_pairs[p].turn = 0;
        g_wa_pairs[p].go = 0;
        CHECK(sp0 != 0 && sp1 != 0, "wa thread stacks");
        if (sp0 != 0 && sp1 != 0) {
            threads[p * 2u] = (int32_t)sxn_thread_create(wa_producer_thread, &g_wa_pairs[p], sp0, 0);
            threads[p * 2u + 1u] = (int32_t)sxn_thread_create(wa_consumer_thread, &g_wa_pairs[p], sp1, 0);
            CHECK(threads[p * 2u] >= 0 && threads[p * 2u + 1u] >= 0, "wa thread create");
        }
    }
    for (p = 0; p < WA_PAIRS; ++p) {
        __atomic_store_n(&g_wa_pairs[p].go, 1u, __ATOMIC_RELEASE);
    }
    for (i = 0; i < WA_PAIRS * 2u; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 60000) == 0, "wa thread join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
}

/* --- Phase 4: pipes + events + wait_many concurrency ---------------------- */

#define PIPE_PAIRS 2u
#define PIPE_PACKETS 200u
#define PIPE_PACKET_WORDS 32u /* 128 bytes */
#define EVENT_ROUNDS 250u

struct PipeStressPair {
    int32_t read_fd;
    int32_t write_fd;
    uint32_t id;
    volatile uint32_t go;
};

static struct PipeStressPair g_pipe_pairs[PIPE_PAIRS];
static int32_t g_stress_events[4] = {-1, -1, -1, -1};
static volatile uint32_t g_event_go = 0;

static void pipe_writer_thread(void* arg) {
    struct PipeStressPair* pair = (struct PipeStressPair*)arg;
    uint32_t packet[PIPE_PACKET_WORDS];
    uint32_t seq;

    spin_wait_go(&pair->go);
    for (seq = 0; seq < PIPE_PACKETS; ++seq) {
        uint32_t x = 0;
        uint32_t w;
        const uint8_t* ptr = (const uint8_t*)packet;
        size_t sent = 0;

        packet[0] = (pair->id << 24) | seq;
        for (w = 1; w + 1u < PIPE_PACKET_WORDS; ++w) {
            packet[w] = (seq * 2654435761u) ^ (w * 0x9e3779b9u) ^ pair->id;
            x ^= packet[w];
        }
        packet[PIPE_PACKET_WORDS - 1u] = x ^ packet[0];

        while (sent < sizeof(packet)) {
            long r = sxn_write(pair->write_fd, ptr + sent, sizeof(packet) - sent);
            CHECK(r > 0, "pipe writer write");
            if (r <= 0) {
                break;
            }
            sent += (size_t)r;
        }
    }
    CHECK(sxn_close(pair->write_fd) == 0, "pipe writer close");
    sxn_thread_exit(0);
}

static void pipe_reader_thread(void* arg) {
    struct PipeStressPair* pair = (struct PipeStressPair*)arg;
    uint32_t packet[PIPE_PACKET_WORDS];
    uint32_t seq;

    spin_wait_go(&pair->go);
    for (seq = 0; seq < PIPE_PACKETS; ++seq) {
        uint8_t* ptr = (uint8_t*)packet;
        size_t got = 0;
        uint32_t x = 0;
        uint32_t w;

        while (got < sizeof(packet)) {
            long r = sxn_read(pair->read_fd, ptr + got, sizeof(packet) - got);
            CHECK(r > 0, "pipe reader read");
            if (r <= 0) {
                sxn_thread_exit(1);
            }
            got += (size_t)r;
        }
        CHECK(packet[0] == ((pair->id << 24) | seq), "pipe reader packet sequence");
        for (w = 1; w + 1u < PIPE_PACKET_WORDS; ++w) {
            x ^= packet[w];
        }
        CHECK(packet[PIPE_PACKET_WORDS - 1u] == (x ^ packet[0]), "pipe reader packet checksum");
    }
    {
        uint8_t extra = 0;
        CHECK(sxn_read(pair->read_fd, &extra, 1) == 0, "pipe reader EOF after writer close");
    }
    CHECK(sxn_close(pair->read_fd) == 0, "pipe reader close");
    sxn_thread_exit(0);
}

static void event_signaler_thread(void* arg) {
    uint32_t round;

    (void)arg;
    spin_wait_go(&g_event_go);
    for (round = 0; round < EVENT_ROUNDS; ++round) {
        uint32_t idx = round & 3u;
        CHECK(sxn_event_set(g_stress_events[idx]) == 0, "event signaler set");
        /* Hand off briefly so the waiter consumes auto-reset signals. */
        if ((round & 7u) == 0u) {
            (void)sxn_wait_one(g_stress_events[idx], 0);
        }
    }
    sxn_thread_exit(0);
}

static void event_waiter_thread(void* arg) {
    uint32_t seen = 0;
    uint32_t round;

    (void)arg;
    spin_wait_go(&g_event_go);
    for (round = 0; round < EVENT_ROUNDS / 2u; ++round) {
        long idx = sxn_wait_many(g_stress_events, 4u, 5000);
        if (idx >= 0 && idx < 4) {
            ++seen;
        } else if (idx == -SAVANXP_ETIMEDOUT) {
            break;
        } else {
            CHECK(0, "event waiter wait_many error");
            break;
        }
    }
    CHECK(seen > 0u, "event waiter observed signaled events");
    sxn_thread_exit(0);
}

static void test_pipes_and_events_5_5(void) {
    uint64_t stacks[6] = {0};
    int32_t threads[6] = {-1, -1, -1, -1, -1, -1};
    uint32_t p;
    uint32_t i;

    log_line("smpstress: phase 4 (pipes & events)");
    for (p = 0; p < PIPE_PAIRS; ++p) {
        int32_t fds[2] = {-1, -1};
        void* sp0 = alloc_thread_stack(&stacks[p * 2u]);
        void* sp1 = alloc_thread_stack(&stacks[p * 2u + 1u]);

        CHECK(sxn_pipe_create(fds) == 0, "pipe create");
        g_pipe_pairs[p].read_fd = fds[0];
        g_pipe_pairs[p].write_fd = fds[1];
        g_pipe_pairs[p].id = p + 1u;
        g_pipe_pairs[p].go = 0;
        CHECK(sp0 != 0 && sp1 != 0, "pipe thread stacks");
        if (fds[0] >= 0 && fds[1] >= 0 && sp0 != 0 && sp1 != 0) {
            threads[p * 2u] = (int32_t)sxn_thread_create(pipe_writer_thread, &g_pipe_pairs[p], sp0, 0);
            threads[p * 2u + 1u] = (int32_t)sxn_thread_create(pipe_reader_thread, &g_pipe_pairs[p], sp1, 0);
            CHECK(threads[p * 2u] >= 0 && threads[p * 2u + 1u] >= 0, "pipe thread create");
        }
    }

    __atomic_store_n(&g_event_go, 0u, __ATOMIC_RELAXED);
    for (i = 0; i < 4u; ++i) {
        g_stress_events[i] = (int32_t)sxn_event_create(0u);
        CHECK(g_stress_events[i] >= 0, "event create");
    }
    {
        void* sp4 = alloc_thread_stack(&stacks[4]);
        void* sp5 = alloc_thread_stack(&stacks[5]);
        CHECK(sp4 != 0 && sp5 != 0, "event thread stacks");
        if (sp4 != 0 && sp5 != 0) {
            threads[4] = (int32_t)sxn_thread_create(event_signaler_thread, 0, sp4, 0);
            threads[5] = (int32_t)sxn_thread_create(event_waiter_thread, 0, sp5, 0);
            CHECK(threads[4] >= 0 && threads[5] >= 0, "event thread create");
        }
    }

    for (p = 0; p < PIPE_PAIRS; ++p) {
        __atomic_store_n(&g_pipe_pairs[p].go, 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_event_go, 1u, __ATOMIC_RELEASE);

    for (i = 0; i < 6u; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 60000) == 0, "pipe/event thread join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
    for (i = 0; i < 4u; ++i) {
        if (g_stress_events[i] >= 0) {
            (void)sxn_close(g_stress_events[i]);
            g_stress_events[i] = -1;
        }
    }
}

/* --- Phase 5: thread lifecycle churn + heap + klog ------------------------ */

#define CHURN_WAVES 12u
#define CHURN_THREADS 4u

static void churn_worker_thread(void* arg) {
    uint32_t code = (uint32_t)(uintptr_t)arg;
    uint32_t tid = sxn_thread_current_id();
    struct sxn_log_record rec;
    uint32_t i;

    CHECK(tid != 0u, "churn thread id nonzero");
    for (i = 0; i < 16u; ++i) {
        size_t sz = 64u + ((code + i) & 15u) * 128u;
        uint8_t* p = (uint8_t*)malloc(sz);
        CHECK(p != 0, "churn malloc");
        if (p != 0) {
            memset(p, (int)(code & 0xffu), sz);
            CHECK(p[0] == (uint8_t)(code & 0xffu) && p[sz - 1u] == (uint8_t)(code & 0xffu),
                  "churn malloc bytes");
            free(p);
        }
    }
    CHECK(sxn_log_read(1u, &rec, 1u) >= 0, "churn klog read");
    sxn_thread_exit((int)code);
}

static void test_thread_churn_and_klog(void) {
    uint32_t wave;

    log_line("smpstress: phase 5 (thread churn & klog)");
    for (wave = 0; wave < CHURN_WAVES; ++wave) {
        uint64_t stacks[CHURN_THREADS] = {0};
        int32_t threads[CHURN_THREADS] = {-1, -1, -1, -1};
        uint32_t i;

        for (i = 0; i < CHURN_THREADS; ++i) {
            uint32_t code = 50u + wave * CHURN_THREADS + i;
            void* sp = alloc_thread_stack(&stacks[i]);
            CHECK(sp != 0, "churn thread stack");
            if (sp != 0) {
                threads[i] = (int32_t)sxn_thread_create(churn_worker_thread, (void*)(uintptr_t)code, sp, 0);
                CHECK(threads[i] >= 0, "churn thread create");
            }
        }
        for (i = 0; i < CHURN_THREADS; ++i) {
            int32_t got_code = -1;
            uint32_t expected = 50u + wave * CHURN_THREADS + i;
            if (threads[i] >= 0) {
                CHECK(sxn_wait_one(threads[i], 30000) == 0, "churn thread join");
                CHECK(sxn_thread_exit_code(threads[i], &got_code) == 0 && got_code == (int32_t)expected,
                      "churn thread exit code");
                (void)sxn_close(threads[i]);
            }
            free_thread_stack(stacks[i]);
        }
    }
}

/* --- Phase 6: unlocked syscalls racing against BKL holders ---------------- */

#define UNLOCKED_THREADS 4u
#define UNLOCKED_ROUNDS 4000u

static volatile uint32_t g_unlocked_go = 0;
static volatile uint32_t g_unlocked_stop = 0;
static volatile uint32_t g_unlocked_futex_word = 0;
static uint64_t g_unlocked_fs_blocks[UNLOCKED_THREADS];

static void unlocked_clock_tls_worker(void* arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;
    uint32_t tid = sxn_thread_current_id();
    uint64_t prev_ns = sxn_clock_ns();
    uint32_t r;

    g_unlocked_fs_blocks[id] = 0xfeed000000000000ull | (uint64_t)tid;
    CHECK(sxn_set_thread_base(SXN_THREAD_BASE_FS, &g_unlocked_fs_blocks[id]) == 0,
          "unlocked set_thread_base");

    spin_wait_go(&g_unlocked_go);
    for (r = 0; r < UNLOCKED_ROUNDS; ++r) {
        uint64_t now_ns = sxn_clock_ns();
        uint64_t fs_val = 0;
        CHECK(now_ns >= prev_ns, "unlocked clock monotonic");
        prev_ns = now_ns;
        CHECK(sxn_thread_current_id() == tid, "unlocked thread_id stable");
        __asm__ volatile("movq %%fs:0, %0" : "=r"(fs_val));
        CHECK(fs_val == (0xfeed000000000000ull | (uint64_t)tid), "unlocked fs_base preserved");
        if ((r & 15u) == 0u) {
            (void)sxn_wake_address(&g_unlocked_futex_word, 1u);
        }
    }
    sxn_thread_exit(0);
}

static void unlocked_bkl_contender_thread(void* arg) {
    (void)arg;
    spin_wait_go(&g_unlocked_go);
    while (__atomic_load_n(&g_unlocked_stop, __ATOMIC_ACQUIRE) == 0u) {
        long sec = sxn_section_create(4096u, SXN_SECTION_READ | SXN_SECTION_WRITE);
        if (sec >= 0) {
            long base = sxn_map_view(sec, SXN_SECTION_READ | SXN_SECTION_WRITE);
            if (base > 0) {
                *(volatile uint32_t*)(uintptr_t)base = 0x12345678u;
                (void)sxn_unmap_view((uint64_t)base);
            }
            (void)sxn_close(sec);
        }
    }
    sxn_thread_exit(0);
}

static void test_unlocked_syscalls_5_5a(void) {
    uint64_t stacks[UNLOCKED_THREADS + 1u] = {0};
    int32_t threads[UNLOCKED_THREADS + 1u] = {-1, -1, -1, -1, -1};
    uint32_t i;

    log_line("smpstress: phase 6 (unlocked syscalls vs BKL)");
    __atomic_store_n(&g_unlocked_go, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_unlocked_stop, 0u, __ATOMIC_RELAXED);
    for (i = 0; i < UNLOCKED_THREADS; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "unlocked thread stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(unlocked_clock_tls_worker, (void*)(uintptr_t)i, sp, 0);
            CHECK(threads[i] >= 0, "unlocked thread create");
        }
    }
    {
        void* sp = alloc_thread_stack(&stacks[UNLOCKED_THREADS]);
        CHECK(sp != 0, "unlocked contender stack");
        if (sp != 0) {
            threads[UNLOCKED_THREADS] = (int32_t)sxn_thread_create(unlocked_bkl_contender_thread, 0, sp, 0);
            CHECK(threads[UNLOCKED_THREADS] >= 0, "unlocked contender create");
        }
    }
    __atomic_store_n(&g_unlocked_go, 1u, __ATOMIC_RELEASE);
    for (i = 0; i < UNLOCKED_THREADS; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 60000) == 0, "unlocked thread join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
    __atomic_store_n(&g_unlocked_stop, 1u, __ATOMIC_RELEASE);
    if (threads[UNLOCKED_THREADS] >= 0) {
        CHECK(sxn_wait_one(threads[UNLOCKED_THREADS], 60000) == 0, "unlocked contender join");
        (void)sxn_close(threads[UNLOCKED_THREADS]);
    }
    free_thread_stack(stacks[UNLOCKED_THREADS]);
}

/* --- Phase 7: BKL-free round trips racing handle and view churn ----------- */

/*
 * The desktop round trip of slice 5.5: an echo thread parks in wait_many on a
 * mixed set (stop event, noise event, request pipe) and answers each request
 * on a reply pipe the pinger reads with a blocking read. Alongside, a churn
 * thread maps and unmaps views in the same address space (pipe wakers copy
 * into the sleeper's buffer under its space lock) and opens, duplicates and
 * closes handles in the same handle table, including duplicates of the pipe
 * ends the other two threads are blocked on. A noise thread flips a manual
 * event with event_set/event_reset.
 */

#define RT_ROUNDS 3000u

static int32_t g_rt_request[2] = {-1, -1};
static int32_t g_rt_reply[2] = {-1, -1};
static int32_t g_rt_stop_event = -1;
static int32_t g_rt_noise_event = -1;
static volatile uint32_t g_rt_go = 0;
static volatile uint32_t g_rt_stop = 0;
static volatile uint32_t g_rt_noise_wakes = 0;

static void rt_echo_thread(void* arg) {
    int32_t set[3];
    uint32_t answered = 0;

    (void)arg;
    set[0] = g_rt_stop_event;
    set[1] = g_rt_noise_event;
    set[2] = g_rt_request[0];
    spin_wait_go(&g_rt_go);
    for (;;) {
        long idx = sxn_wait_many(set, 3u, 10000);
        uint32_t value = 0;
        long got;

        if (idx == 0) {
            break;
        }
        if (idx == 1) {
            __atomic_fetch_add(&g_rt_noise_wakes, 1u, __ATOMIC_RELAXED);
            (void)sxn_event_reset(g_rt_noise_event);
            continue;
        }
        CHECK(idx == 2, "round trip echo wait_many result");
        if (idx != 2) {
            break;
        }
        got = sxn_read(g_rt_request[0], &value, sizeof(value));
        CHECK(got == (long)sizeof(value), "round trip echo read");
        if (got != (long)sizeof(value)) {
            break;
        }
        value = ~value;
        CHECK(sxn_write(g_rt_reply[1], &value, sizeof(value)) == (long)sizeof(value), "round trip echo write");
        ++answered;
    }
    CHECK(answered == RT_ROUNDS, "round trip echo answered every request");
    sxn_thread_exit(0);
}

static void rt_pinger_thread(void* arg) {
    uint32_t round;

    (void)arg;
    spin_wait_go(&g_rt_go);
    for (round = 0; round < RT_ROUNDS; ++round) {
        uint32_t value = 0x5a000000u | round;
        uint32_t reply = 0;
        long got;

        CHECK(sxn_write(g_rt_request[1], &value, sizeof(value)) == (long)sizeof(value), "round trip ping write");
        got = sxn_read(g_rt_reply[0], &reply, sizeof(reply));
        CHECK(got == (long)sizeof(reply), "round trip ping read");
        if (got != (long)sizeof(reply)) {
            break;
        }
        CHECK(reply == ~value, "round trip reply value");
    }
    __atomic_store_n(&g_rt_stop, 1u, __ATOMIC_RELEASE);
    CHECK(sxn_event_set(g_rt_stop_event) == 0, "round trip stop event set");
    sxn_thread_exit(0);
}

static void rt_noise_thread(void* arg) {
    uint32_t round = 0;

    (void)arg;
    spin_wait_go(&g_rt_go);
    while (__atomic_load_n(&g_rt_stop, __ATOMIC_ACQUIRE) == 0u) {
        CHECK(sxn_event_set(g_rt_noise_event) == 0, "round trip noise set");
        if ((round++ & 1u) != 0u) {
            CHECK(sxn_event_reset(g_rt_noise_event) == 0, "round trip noise reset");
        }
        (void)sxn_wait_one(g_rt_stop_event, 1);
    }
    sxn_thread_exit(0);
}

static void rt_churn_thread(void* arg) {
    (void)arg;
    spin_wait_go(&g_rt_go);
    while (__atomic_load_n(&g_rt_stop, __ATOMIC_ACQUIRE) == 0u) {
        long sec = sxn_section_create(8192u, SXN_SECTION_READ | SXN_SECTION_WRITE);
        long ev = sxn_event_create(0u);
        long dup_req = sxn_duplicate(g_rt_request[0]);
        long dup_reply = sxn_duplicate(g_rt_reply[0]);

        if (sec >= 0) {
            long base = sxn_map_view(sec, SXN_SECTION_READ | SXN_SECTION_WRITE);
            if (base > 0) {
                volatile uint32_t* word = (volatile uint32_t*)(uintptr_t)base;
                *word = 0xa5a5a5a5u;
                CHECK(*word == 0xa5a5a5a5u, "round trip churn view write");
                CHECK(sxn_unmap_view((uint64_t)base) == 0, "round trip churn unmap");
            }
            (void)sxn_close(sec);
        }
        if (ev >= 0) {
            (void)sxn_event_set(ev);
            CHECK(sxn_wait_one(ev, 0) == 0, "round trip churn event wait");
            (void)sxn_close(ev);
        }
        CHECK(dup_req >= 0 && dup_reply >= 0, "round trip churn duplicate pipe end");
        if (dup_req >= 0) {
            (void)sxn_close(dup_req);
        }
        if (dup_reply >= 0) {
            (void)sxn_close(dup_reply);
        }
    }
    sxn_thread_exit(0);
}

static void test_round_trips_5_5(void) {
    void (*entries[4])(void*) = {rt_echo_thread, rt_pinger_thread, rt_noise_thread, rt_churn_thread};
    uint64_t stacks[4] = {0, 0, 0, 0};
    int32_t threads[4] = {-1, -1, -1, -1};
    uint64_t start_ns;
    char line[128];
    uint32_t i;

    log_line("smpstress: phase 7 (BKL-free round trips vs handle/view churn)");
    __atomic_store_n(&g_rt_go, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_rt_stop, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_rt_noise_wakes, 0u, __ATOMIC_RELAXED);
    CHECK(sxn_pipe_create(g_rt_request) == 0, "round trip request pipe");
    CHECK(sxn_pipe_create(g_rt_reply) == 0, "round trip reply pipe");
    g_rt_stop_event = (int32_t)sxn_event_create(SXN_EVENT_MANUAL_RESET);
    g_rt_noise_event = (int32_t)sxn_event_create(SXN_EVENT_MANUAL_RESET);
    CHECK(g_rt_stop_event >= 0 && g_rt_noise_event >= 0, "round trip events");
    if (g_rt_request[0] < 0 || g_rt_reply[0] < 0 || g_rt_stop_event < 0 || g_rt_noise_event < 0) {
        return;
    }
    for (i = 0; i < 4u; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "round trip thread stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(entries[i], 0, sp, 0);
            CHECK(threads[i] >= 0, "round trip thread create");
        }
    }
    start_ns = sxn_clock_ns();
    __atomic_store_n(&g_rt_go, 1u, __ATOMIC_RELEASE);
    for (i = 0; i < 4u; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 60000) == 0, "round trip thread join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
    snprintf(line, sizeof(line), "smpstress: phase 7 %u round trips in %llu ms, %u noise wakes",
             (unsigned)RT_ROUNDS, (unsigned long long)((sxn_clock_ns() - start_ns) / 1000000ull),
             (unsigned)__atomic_load_n(&g_rt_noise_wakes, __ATOMIC_RELAXED));
    log_line(line);
    for (i = 0; i < 2u; ++i) {
        (void)sxn_close(g_rt_request[i]);
        (void)sxn_close(g_rt_reply[i]);
        g_rt_request[i] = -1;
        g_rt_reply[i] = -1;
    }
    (void)sxn_close(g_rt_stop_event);
    (void)sxn_close(g_rt_noise_event);
    g_rt_stop_event = -1;
    g_rt_noise_event = -1;
}

/* --- Phase 8: BKL-free sections, views, protect_view and shootdowns ------- */

#define SEC_STRESS_THREADS 4u
#define SEC_STRESS_ROUNDS 120u
#define SEC_STRESS_PAGES 4u
#define SEC_STRESS_BYTES (SEC_STRESS_PAGES * 4096u)

static volatile uint32_t g_sec_go = 0;
static int32_t g_sec_shared = -1;
static volatile uint32_t g_sec_ops = 0;

static void sec_stress_worker(void* arg) {
    uint32_t worker_id = (uint32_t)(uintptr_t)arg;
    uint32_t round;

    spin_wait_go(&g_sec_go);
    for (round = 0; round < SEC_STRESS_ROUNDS; ++round) {
        long sec = sxn_section_create(SEC_STRESS_BYTES, SXN_SECTION_READ | SXN_SECTION_WRITE);
        CHECK(sec >= 0, "sec stress create");
        if (sec >= 0) {
            long base = sxn_map_view(sec, SXN_SECTION_READ | SXN_SECTION_WRITE);
            CHECK(base > 0, "sec stress map");
            /* Close handle while view holds the section (heap arena pattern). */
            CHECK(sxn_close(sec) == 0, "sec stress close handle");
            if (base > 0) {
                uint32_t page;
                uint32_t tag = (worker_id << 16) ^ (round * 2654435761u) ^ 0x5c5c0001u;
                for (page = 0; page < SEC_STRESS_PAGES; ++page) {
                    volatile uint32_t* word = (volatile uint32_t*)(uintptr_t)(base + page * 4096u);
                    *word = tag ^ page;
                }
                CHECK(sxn_protect_view((uint64_t)base, SXN_SECTION_READ) == 0, "sec stress protect ro");
                for (page = 0; page < SEC_STRESS_PAGES; ++page) {
                    volatile uint32_t* word = (volatile uint32_t*)(uintptr_t)(base + page * 4096u);
                    CHECK(*word == (tag ^ page), "sec stress verify ro");
                }
                CHECK(sxn_protect_view((uint64_t)base, SXN_SECTION_READ | SXN_SECTION_WRITE) == 0,
                      "sec stress protect rw");
                CHECK(sxn_unmap_view((uint64_t)base) == 0, "sec stress unmap private");
            }
        }

        /* Concurrently map/unmap a shared section to stress deferred_views
         * accumulation and multi-core TLB shootdown sequences on one object. */
        if (g_sec_shared >= 0) {
            long shared_base = sxn_map_view(g_sec_shared, SXN_SECTION_READ | SXN_SECTION_WRITE);
            CHECK(shared_base > 0, "sec stress map shared");
            if (shared_base > 0) {
                volatile uint32_t* slot = (volatile uint32_t*)(uintptr_t)shared_base + worker_id;
                uint32_t expected = (worker_id << 24) | round;
                *slot = expected;
                CHECK(*slot == expected, "sec stress shared slot");
                CHECK(sxn_unmap_view((uint64_t)shared_base) == 0, "sec stress unmap shared");
            }
        }
        __atomic_fetch_add(&g_sec_ops, 1u, __ATOMIC_RELAXED);
    }
    sxn_thread_exit(0);
}

static void test_sections_and_views_5_5b(void) {
    uint64_t stacks[SEC_STRESS_THREADS] = {0, 0, 0, 0};
    int32_t threads[SEC_STRESS_THREADS] = {-1, -1, -1, -1};
    uint64_t start_ns;
    char line[128];
    uint32_t i;

    log_line("smpstress: phase 8 (BKL-free sections, views, protect & shootdowns)");
    __atomic_store_n(&g_sec_go, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_sec_ops, 0u, __ATOMIC_RELAXED);
    g_sec_shared = (int32_t)sxn_section_create(4096u, SXN_SECTION_READ | SXN_SECTION_WRITE);
    CHECK(g_sec_shared >= 0, "sec stress shared create");

    for (i = 0; i < SEC_STRESS_THREADS; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "sec stress stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(sec_stress_worker, (void*)(uintptr_t)i, sp, 0);
            CHECK(threads[i] >= 0, "sec stress thread create");
        }
    }
    start_ns = sxn_clock_ns();
    __atomic_store_n(&g_sec_go, 1u, __ATOMIC_RELEASE);
    for (i = 0; i < SEC_STRESS_THREADS; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 60000) == 0, "sec stress join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
    if (g_sec_shared >= 0) {
        CHECK(sxn_close(g_sec_shared) == 0, "sec stress close shared");
        g_sec_shared = -1;
    }
    CHECK(__atomic_load_n(&g_sec_ops, __ATOMIC_ACQUIRE) == SEC_STRESS_THREADS * SEC_STRESS_ROUNDS,
          "sec stress total ops");
    snprintf(line, sizeof(line), "smpstress: phase 8 %u section/view cycles in %llu ms",
             (unsigned)__atomic_load_n(&g_sec_ops, __ATOMIC_RELAXED),
             (unsigned long long)((sxn_clock_ns() - start_ns) / 1000000ull));
    log_line(line);
}

/* --- Phase 9: BKL-free files under storage owner gate (slice 5.6a) -------- */

#define FILE_STRESS_THREADS 4u
#define FILE_STRESS_ROUNDS 20u

static volatile uint32_t g_file_go = 0;
static volatile uint32_t g_file_done = 0;

static void file_stress_worker(void* arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;
    char path_a[96];
    char path_b[96];
    char payload[128];
    char readback[128];
    uint32_t round;

    snprintf(path_a, sizeof(path_a), "/tmp/smp56_%u_a.tmp", (unsigned)id);
    snprintf(path_b, sizeof(path_b), "/tmp/smp56_%u_b.tmp", (unsigned)id);

    spin_wait_go(&g_file_go);
    for (round = 0; round < FILE_STRESS_ROUNDS; ++round) {
        struct sxn_file_info info;
        uint64_t t0 = sxn_system_time_ns();
        int len = snprintf(payload, sizeof(payload), "smp56-w%u-r%u-t%llu",
                           (unsigned)id, (unsigned)round, (unsigned long long)t0);
        long fd;
        long got;

        CHECK(len > 0, "file stress payload");
        CHECK(sxn_write_file(path_a, payload, (size_t)len) == 0, "file stress write_file");
        memset(&info, 0, sizeof(info));
        CHECK(sxn_query_path(path_a, &info) == 0 && info.size == (uint64_t)len,
              "file stress query_path");
        CHECK(sxn_rename_path(path_a, path_b) == 0, "file stress rename_path");

        fd = sxn_open_file(path_b, SXN_FILE_READ);
        CHECK(fd >= 0, "file stress open_file");
        if (fd >= 0) {
            memset(readback, 0, sizeof(readback));
            got = sxn_read(fd, readback, sizeof(readback));
            CHECK(got == len && memcmp(readback, payload, (size_t)len) == 0, "file stress readback");
            CHECK(sxn_close(fd) == 0, "file stress close");
        }
        CHECK(sxn_delete_path(path_b) == 0, "file stress delete_path");
    }
    __atomic_fetch_add(&g_file_done, 1u, __ATOMIC_RELEASE);
    sxn_thread_exit(0);
}

static void file_stress_bkl_contender(void* arg) {
    struct savanxp_system_info info;
    uint32_t iters = 0;

    (void)arg;
    spin_wait_go(&g_file_go);
    while (__atomic_load_n(&g_file_done, __ATOMIC_ACQUIRE) < FILE_STRESS_THREADS) {
        memset(&info, 0, sizeof(info));
        (void)sxn_system_info(&info);
        (void)sxn_system_time_ns();
        ++iters;
    }
    CHECK(iters > 0u, "file stress BKL/clock contender ran");
    sxn_thread_exit(0);
}

static void test_files_and_storage_gate_5_6a(void) {
    uint64_t stacks[FILE_STRESS_THREADS + 1u] = {0};
    int32_t threads[FILE_STRESS_THREADS + 1u] = {-1, -1, -1, -1, -1};
    uint64_t start_ns;
    char line[128];
    uint32_t i;

    log_line("smpstress: phase 9 (BKL-free file syscalls & storage gate)");
    __atomic_store_n(&g_file_go, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_file_done, 0u, __ATOMIC_RELAXED);
    (void)sxn_make_directory("/tmp");

    for (i = 0; i < FILE_STRESS_THREADS; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "file stress worker stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(file_stress_worker, (void*)(uintptr_t)i, sp, 0);
            CHECK(threads[i] >= 0, "file stress worker create");
        }
    }
    {
        void* sp = alloc_thread_stack(&stacks[FILE_STRESS_THREADS]);
        CHECK(sp != 0, "file stress contender stack");
        if (sp != 0) {
            threads[FILE_STRESS_THREADS] = (int32_t)sxn_thread_create(file_stress_bkl_contender, 0, sp, 0);
            CHECK(threads[FILE_STRESS_THREADS] >= 0, "file stress contender create");
        }
    }

    start_ns = sxn_clock_ns();
    __atomic_store_n(&g_file_go, 1u, __ATOMIC_RELEASE);
    for (i = 0; i <= FILE_STRESS_THREADS; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 60000) == 0, "file stress join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
    snprintf(line, sizeof(line), "smpstress: phase 9 %u file cycles in %llu ms",
             (unsigned)(FILE_STRESS_THREADS * FILE_STRESS_ROUNDS),
             (unsigned long long)((sxn_clock_ns() - start_ns) / 1000000ull));
    log_line(line);
}

/* --- Phase 10: Slice 5.7a BKL-free GPU control + gfx_info ---------------- */

#define GPU_STRESS_THREADS 4u
#define GPU_STRESS_ROUNDS 300u

static volatile uint32_t g_gpu_go = 0;
static volatile uint32_t g_gpu_done = 0;
static long g_gpu_handle = -1;

static void gpu_stress_worker(void* arg) {
    uint32_t round;
    uint32_t expected_width = (uint32_t)(uintptr_t)arg;

    spin_wait_go(&g_gpu_go);
    for (round = 0; round < GPU_STRESS_ROUNDS; ++round) {
        struct savanxp_gpu_info gpu_info;
        struct savanxp_gpu_stats stats;
        struct savanxp_gpu_present_timeline timeline;
        struct savanxp_gpu_scanout_state scanouts;
        struct sxn_gfx_info gfx;

        memset(&gpu_info, 0, sizeof(gpu_info));
        CHECK(sxn_device_control(g_gpu_handle, GPU_IOC_GET_INFO, (unsigned long)(uintptr_t)&gpu_info) == 0 &&
              gpu_info.width == expected_width && gpu_info.bpp == 32u,
              "gpu stress GET_INFO");

        memset(&stats, 0, sizeof(stats));
        CHECK(sxn_device_control(g_gpu_handle, GPU_IOC_GET_STATS, (unsigned long)(uintptr_t)&stats) == 0,
              "gpu stress GET_STATS");

        memset(&timeline, 0, sizeof(timeline));
        CHECK(sxn_device_control(g_gpu_handle, GPU_IOC_GET_PRESENT_TIMELINE,
                                 (unsigned long)(uintptr_t)&timeline) == 0 &&
              timeline.retired_sequence <= timeline.submitted_sequence,
              "gpu stress GET_PRESENT_TIMELINE");

        memset(&scanouts, 0, sizeof(scanouts));
        CHECK(sxn_device_control(g_gpu_handle, GPU_IOC_GET_SCANOUTS,
                                 (unsigned long)(uintptr_t)&scanouts) == 0 &&
              scanouts.count >= 1u,
              "gpu stress GET_SCANOUTS");

        memset(&gfx, 0, sizeof(gfx));
        CHECK(sxn_gfx_info(&gfx) == 0 && gfx.width == expected_width && gfx.bpp == 32u,
              "gpu stress sxn_gfx_info");
    }
    __atomic_fetch_add(&g_gpu_done, 1u, __ATOMIC_RELEASE);
    sxn_thread_exit(0);
}

static void gpu_stress_bkl_contender(void* arg) {
    struct savanxp_system_info info;
    uint32_t iters = 0;

    (void)arg;
    spin_wait_go(&g_gpu_go);
    while (__atomic_load_n(&g_gpu_done, __ATOMIC_ACQUIRE) < GPU_STRESS_THREADS) {
        memset(&info, 0, sizeof(info));
        (void)sxn_system_info(&info);
        ++iters;
    }
    CHECK(iters > 0u, "gpu stress BKL contender ran");
    sxn_thread_exit(0);
}

static void test_gpu_lock_5_7a(void) {
    uint64_t stacks[GPU_STRESS_THREADS + 1u] = {0};
    int32_t threads[GPU_STRESS_THREADS + 1u] = {-1, -1, -1, -1, -1};
    struct savanxp_gpu_info initial_info;
    uint64_t start_ns;
    char line[128];
    uint32_t i;

    log_line("smpstress: phase 10 (BKL-free /dev/gpu0 control & Rank::gpu)");
    g_gpu_handle = sxn_open_device("gpu0", SXN_DEVICE_READ);
    CHECK(g_gpu_handle >= 0, "gpu stress open gpu0");
    if (g_gpu_handle < 0) {
        return;
    }
    memset(&initial_info, 0, sizeof(initial_info));
    CHECK(sxn_device_control(g_gpu_handle, GPU_IOC_GET_INFO, (unsigned long)(uintptr_t)&initial_info) == 0 &&
          initial_info.width > 0u && initial_info.height > 0u,
          "gpu stress initial GET_INFO");

    __atomic_store_n(&g_gpu_go, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_gpu_done, 0u, __ATOMIC_RELAXED);
    for (i = 0; i < GPU_STRESS_THREADS; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "gpu stress worker stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(
                gpu_stress_worker, (void*)(uintptr_t)initial_info.width, sp, 0);
            CHECK(threads[i] >= 0, "gpu stress worker create");
        }
    }
    {
        void* sp = alloc_thread_stack(&stacks[GPU_STRESS_THREADS]);
        CHECK(sp != 0, "gpu stress contender stack");
        if (sp != 0) {
            threads[GPU_STRESS_THREADS] = (int32_t)sxn_thread_create(gpu_stress_bkl_contender, 0, sp, 0);
            CHECK(threads[GPU_STRESS_THREADS] >= 0, "gpu stress contender create");
        }
    }

    start_ns = sxn_clock_ns();
    __atomic_store_n(&g_gpu_go, 1u, __ATOMIC_RELEASE);
    for (i = 0; i <= GPU_STRESS_THREADS; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 30000) == 0, "gpu stress join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
    (void)sxn_close(g_gpu_handle);
    g_gpu_handle = -1;
    snprintf(line, sizeof(line), "smpstress: phase 10 %u gpu queries in %llu ms",
             (unsigned)(GPU_STRESS_THREADS * GPU_STRESS_ROUNDS * 5u),
             (unsigned long long)((sxn_clock_ns() - start_ns) / 1000000ull));
    log_line(line);
}

/* --- Phase 11: Slice 5.7b BKL-free audio & input locks ------------------- */

#define DEV_STRESS_THREADS 4u
#define DEV_STRESS_ROUNDS 250u

static volatile uint32_t g_dev_go = 0;
static volatile uint32_t g_dev_done = 0;
static long g_audio_handle = -1;
static long g_kbd_handle = -1;
static long g_ptr_handle = -1;

static void audio_input_stress_worker(void* arg) {
    uint32_t round;

    (void)arg;
    spin_wait_go(&g_dev_go);
    for (round = 0; round < DEV_STRESS_ROUNDS; ++round) {
        if (g_audio_handle >= 0) {
            struct savanxp_audio_info audio_info;
            long vol;
            long muted;

            memset(&audio_info, 0, sizeof(audio_info));
            CHECK(sxn_device_control(g_audio_handle, AUDIO_IOC_GET_INFO,
                                     (unsigned long)(uintptr_t)&audio_info) == 0 &&
                  audio_info.sample_rate_hz > 0u,
                  "audio stress GET_INFO");
            vol = sxn_device_control(g_audio_handle, AUDIO_IOC_GET_VOLUME, 0);
            CHECK(vol >= 0 && vol <= 100, "audio stress GET_VOLUME");
            muted = sxn_device_control(g_audio_handle, AUDIO_IOC_GET_MUTED, 0);
            CHECK(muted == 0 || muted == 1, "audio stress GET_MUTED");
        }
        if (g_kbd_handle >= 0) {
            long layout = sxn_device_control(g_kbd_handle, INPUT_IOC_GET_LAYOUT, 0);
            CHECK(layout >= 0 && layout < SAVANXP_KEYBOARD_LAYOUT_COUNT,
                  "input stress GET_LAYOUT");
        }
        if (g_ptr_handle >= 0) {
            long speed = sxn_device_control(g_ptr_handle, INPUT_IOC_GET_POINTER_SPEED, 0);
            CHECK(speed >= SAVANXP_POINTER_SPEED_MIN && speed <= SAVANXP_POINTER_SPEED_MAX,
                  "input stress GET_POINTER_SPEED");
        }
    }
    __atomic_fetch_add(&g_dev_done, 1u, __ATOMIC_RELEASE);
    sxn_thread_exit(0);
}

static void audio_input_bkl_contender(void* arg) {
    struct savanxp_system_info info;
    uint32_t iters = 0;

    (void)arg;
    spin_wait_go(&g_dev_go);
    while (__atomic_load_n(&g_dev_done, __ATOMIC_ACQUIRE) < DEV_STRESS_THREADS) {
        memset(&info, 0, sizeof(info));
        (void)sxn_system_info(&info);
        ++iters;
    }
    CHECK(iters > 0u, "audio/input stress BKL contender ran");
    sxn_thread_exit(0);
}

static void test_audio_input_locks_5_7b(void) {
    uint64_t stacks[DEV_STRESS_THREADS + 1u] = {0};
    int32_t threads[DEV_STRESS_THREADS + 1u] = {-1, -1, -1, -1, -1};
    uint64_t start_ns;
    char line[128];
    uint32_t i;

    log_line("smpstress: phase 11 (BKL-free /dev/audio0 & input devices, Rank::audio/input)");
    g_audio_handle = sxn_open_device("audio0", SXN_DEVICE_READ);
    g_kbd_handle = sxn_open_device("keyboard", SXN_DEVICE_READ);
    g_ptr_handle = sxn_open_device("pointer", SXN_DEVICE_READ);
    CHECK(g_kbd_handle >= 0, "input stress open keyboard");
    CHECK(g_ptr_handle >= 0, "input stress open pointer");
    CHECK(g_audio_handle >= 0, "audio stress open audio0");

    __atomic_store_n(&g_dev_go, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_dev_done, 0u, __ATOMIC_RELAXED);
    for (i = 0; i < DEV_STRESS_THREADS; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "audio/input stress worker stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(audio_input_stress_worker, 0, sp, 0);
            CHECK(threads[i] >= 0, "audio/input stress worker create");
        }
    }
    {
        void* sp = alloc_thread_stack(&stacks[DEV_STRESS_THREADS]);
        CHECK(sp != 0, "audio/input stress contender stack");
        if (sp != 0) {
            threads[DEV_STRESS_THREADS] = (int32_t)sxn_thread_create(audio_input_bkl_contender, 0, sp, 0);
            CHECK(threads[DEV_STRESS_THREADS] >= 0, "audio/input stress contender create");
        }
    }

    start_ns = sxn_clock_ns();
    __atomic_store_n(&g_dev_go, 1u, __ATOMIC_RELEASE);
    for (i = 0; i <= DEV_STRESS_THREADS; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 30000) == 0, "audio/input stress join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
    if (g_audio_handle >= 0) {
        (void)sxn_close(g_audio_handle);
        g_audio_handle = -1;
    }
    if (g_kbd_handle >= 0) {
        (void)sxn_close(g_kbd_handle);
        g_kbd_handle = -1;
    }
    if (g_ptr_handle >= 0) {
        (void)sxn_close(g_ptr_handle);
        g_ptr_handle = -1;
    }
    snprintf(line, sizeof(line), "smpstress: phase 11 %u audio/input queries in %llu ms",
             (unsigned)(DEV_STRESS_THREADS * DEV_STRESS_ROUNDS * 5u),
             (unsigned long long)((sxn_clock_ns() - start_ns) / 1000000ull));
    log_line(line);
}

/* --- Phase 12: Slice 5.7c BKL-free network & socket locks ---------------- */

#define NET_STRESS_THREADS 4u
#define NET_STRESS_ROUNDS 150u

static volatile uint32_t g_net_go = 0;
static volatile uint32_t g_net_done = 0;
static long g_net_handle = -1;

static void net_stress_worker(void* arg) {
    uint32_t worker_id = (uint32_t)(uintptr_t)arg;
    uint32_t round;

    spin_wait_go(&g_net_go);
    for (round = 0; round < NET_STRESS_ROUNDS; ++round) {
        struct savanxp_net_info net_info;
        struct savanxp_net_tcp_stats tcp_stats;
        struct savanxp_net_tcp_lifetimes lifetimes;
        long sock;

        if (g_net_handle >= 0) {
            memset(&net_info, 0, sizeof(net_info));
            CHECK(sxn_device_control(g_net_handle, NET_IOC_GET_INFO,
                                     (unsigned long)(uintptr_t)&net_info) == 0,
                  "net stress GET_INFO");
            memset(&tcp_stats, 0, sizeof(tcp_stats));
            CHECK(sxn_device_control(g_net_handle, NET_IOC_GET_TCP_STATS,
                                     (unsigned long)(uintptr_t)&tcp_stats) == 0,
                  "net stress GET_TCP_STATS");
            memset(&lifetimes, 0, sizeof(lifetimes));
            CHECK(sxn_device_control(g_net_handle, NET_IOC_GET_TCP_LIFETIMES,
                                     (unsigned long)(uintptr_t)&lifetimes) == 0,
                  "net stress GET_TCP_LIFETIMES");
        }

        sock = sxn_socket_create(SXN_SOCKET_UDP);
        CHECK(sock >= 0, "net stress socket create");
        if (sock >= 0) {
            struct sxn_ipv4_endpoint ep;
            uint8_t buf[32];
            long got;

            memset(&ep, 0, sizeof(ep));
            ep.port = (uint16_t)(41000u + worker_id * 100u + (round & 31u));
            CHECK(sxn_socket_bind(sock, &ep) == 0, "net stress socket bind");
            got = sxn_socket_recvfrom(sock, buf, sizeof(buf), &ep);
            CHECK(got == -SAVANXP_EAGAIN || got >= 0, "net stress socket recvfrom");
            CHECK(sxn_close(sock) == 0, "net stress socket close");
        }
    }
    __atomic_fetch_add(&g_net_done, 1u, __ATOMIC_RELEASE);
    sxn_thread_exit(0);
}

static void net_stress_bkl_contender(void* arg) {
    struct savanxp_system_info info;
    uint32_t iters = 0;

    (void)arg;
    spin_wait_go(&g_net_go);
    while (__atomic_load_n(&g_net_done, __ATOMIC_ACQUIRE) < NET_STRESS_THREADS) {
        memset(&info, 0, sizeof(info));
        (void)sxn_system_info(&info);
        ++iters;
    }
    CHECK(iters > 0u, "net stress BKL contender ran");
    sxn_thread_exit(0);
}

static void test_net_lock_5_7c(void) {
    uint64_t stacks[NET_STRESS_THREADS + 1u] = {0};
    int32_t threads[NET_STRESS_THREADS + 1u] = {-1, -1, -1, -1, -1};
    uint64_t start_ns;
    char line[128];
    uint32_t i;

    log_line("smpstress: phase 12 (BKL-free /dev/net0 & sockets, Rank::net)");
    g_net_handle = sxn_open_device("net0", SXN_DEVICE_READ);
    CHECK(g_net_handle >= 0, "net stress open net0");

    __atomic_store_n(&g_net_go, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_net_done, 0u, __ATOMIC_RELAXED);
    for (i = 0; i < NET_STRESS_THREADS; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "net stress worker stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(net_stress_worker, (void*)(uintptr_t)i, sp, 0);
            CHECK(threads[i] >= 0, "net stress worker create");
        }
    }
    {
        void* sp = alloc_thread_stack(&stacks[NET_STRESS_THREADS]);
        CHECK(sp != 0, "net stress contender stack");
        if (sp != 0) {
            threads[NET_STRESS_THREADS] = (int32_t)sxn_thread_create(net_stress_bkl_contender, 0, sp, 0);
            CHECK(threads[NET_STRESS_THREADS] >= 0, "net stress contender create");
        }
    }

    start_ns = sxn_clock_ns();
    __atomic_store_n(&g_net_go, 1u, __ATOMIC_RELEASE);
    for (i = 0; i <= NET_STRESS_THREADS; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 30000) == 0, "net stress join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
    if (g_net_handle >= 0) {
        (void)sxn_close(g_net_handle);
        g_net_handle = -1;
    }
    snprintf(line, sizeof(line), "smpstress: phase 12 %u net/socket cycles in %llu ms",
             (unsigned)(NET_STRESS_THREADS * NET_STRESS_ROUNDS),
             (unsigned long long)((sxn_clock_ns() - start_ns) / 1000000ull));
    log_line(line);
}

/* --- Phase 13: self-reap active kernel stack / CR3 vs BKL-free page alloc - */

#define SELF_REAP_ROUNDS 16u
#define SELF_REAP_MT_ROUNDS 8u
#define SELF_REAP_ALLOC_THREADS 2u

static volatile uint32_t g_self_reap_go = 0;
static volatile uint32_t g_self_reap_stop = 0;
static volatile uint32_t g_self_reap_allocs = 0;
static volatile uint32_t g_child_mt_ready = 0;

static void child_mt_sibling(void* arg) {
    (void)arg;
    __atomic_store_n(&g_child_mt_ready, 1u, __ATOMIC_RELEASE);
    for (;;) {
        long sec = sxn_section_create(4096u, SXN_SECTION_READ | SXN_SECTION_WRITE);
        if (sec >= 0) {
            (void)sxn_close(sec);
        }
    }
}

static void run_child_mt_exit(void) {
    uint64_t stack_base = 0;
    void* sp = alloc_thread_stack(&stack_base);

    if (sp != 0) {
        long tid = sxn_thread_create(child_mt_sibling, 0, sp, 0);
        if (tid >= 0) {
            uint32_t spins = 0;
            while (__atomic_load_n(&g_child_mt_ready, __ATOMIC_ACQUIRE) == 0u && spins < 1000000u) {
                __asm__ volatile("pause" ::: "memory");
                ++spins;
            }
        }
    }
    sxn_exit(SMP_CHILD_NOOP_EXIT);
}

static void self_reap_page_allocator(void* arg) {
    (void)arg;
    spin_wait_go(&g_self_reap_go);
    while (__atomic_load_n(&g_self_reap_stop, __ATOMIC_ACQUIRE) == 0u) {
        long sec = sxn_section_create(4096u, SXN_SECTION_READ | SXN_SECTION_WRITE);
        if (sec >= 0) {
            long base = sxn_map_view(sec, SXN_SECTION_READ | SXN_SECTION_WRITE);
            if (base > 0) {
                volatile uint64_t* word = (volatile uint64_t*)(uintptr_t)base;
                *word = 0x55aa55aa55aa55aaull;
                (void)sxn_unmap_view((uint64_t)base);
            }
            (void)sxn_close(sec);
            __atomic_fetch_add(&g_self_reap_allocs, 1u, __ATOMIC_RELAXED);
        }
    }
    sxn_thread_exit(0);
}

static void test_self_reap_stack_and_cr3(const char* self_path) {
    uint64_t stacks[SELF_REAP_ALLOC_THREADS] = {0};
    int32_t threads[SELF_REAP_ALLOC_THREADS] = {-1, -1};
    uint64_t start_ns;
    char line[160];
    uint32_t i;

    log_line("smpstress: phase 13 (self-reap active stack/CR3 vs BKL-free page alloc)");
    __atomic_store_n(&g_self_reap_go, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_self_reap_stop, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_self_reap_allocs, 0u, __ATOMIC_RELAXED);

    for (i = 0; i < SELF_REAP_ALLOC_THREADS; ++i) {
        void* sp = alloc_thread_stack(&stacks[i]);
        CHECK(sp != 0, "self-reap allocator stack");
        if (sp != 0) {
            threads[i] = (int32_t)sxn_thread_create(self_reap_page_allocator, 0, sp, 0);
            CHECK(threads[i] >= 0, "self-reap allocator thread");
        }
    }

    start_ns = sxn_clock_ns();
    __atomic_store_n(&g_self_reap_go, 1u, __ATOMIC_RELEASE);

    for (i = 0; i < SELF_REAP_ROUNDS + SELF_REAP_MT_ROUNDS; ++i) {
        const char* mode = i < SELF_REAP_ROUNDS ? "child-noop" : "child-mt-exit";
        char* child_argv[3] = {(char*)self_path, (char*)mode, 0};
        int status = 0;
        long pid = sxn_spawn_stdio(self_path, child_argv, 2);

        CHECK(pid > 0, "self-reap spawn child");
        if (pid > 0) {
            long reaped = sxn_waitpid((int)pid, &status);
            CHECK(reaped == pid, "self-reap waitpid pid");
            CHECK(status == SMP_CHILD_NOOP_EXIT, "self-reap waitpid status");
        }
    }

    __atomic_store_n(&g_self_reap_stop, 1u, __ATOMIC_RELEASE);
    for (i = 0; i < SELF_REAP_ALLOC_THREADS; ++i) {
        if (threads[i] >= 0) {
            CHECK(sxn_wait_one(threads[i], 30000) == 0, "self-reap allocator join");
            (void)sxn_close(threads[i]);
        }
        free_thread_stack(stacks[i]);
    }
    CHECK(__atomic_load_n(&g_self_reap_allocs, __ATOMIC_RELAXED) > 0u,
          "self-reap concurrent BKL-free allocations ran");
    snprintf(line, sizeof(line), "smpstress: phase 13 %u self-reaps vs %u BKL-free allocs in %llu ms",
             (unsigned)(SELF_REAP_ROUNDS + SELF_REAP_MT_ROUNDS),
             (unsigned)__atomic_load_n(&g_self_reap_allocs, __ATOMIC_RELAXED),
             (unsigned long long)((sxn_clock_ns() - start_ns) / 1000000ull));
    log_line(line);
}

int main(int argc, char** argv) {
    struct savanxp_system_info info;
    const char* self_path = (argc > 0 && argv != 0 && argv[0] != 0) ? argv[0] : "/bin/smpstress.sxe";
    uint64_t start_ns;
    uint64_t elapsed_ms;
    char summary[160];

    if (argc >= 2 && strcmp(argv[1], "child-noop") == 0) {
        sxn_exit(SMP_CHILD_NOOP_EXIT);
    }
    if (argc >= 2 && strcmp(argv[1], "child-mt-exit") == 0) {
        run_child_mt_exit();
    }

    memset(&info, 0, sizeof(info));
    (void)sxn_system_info(&info);
    snprintf(summary, sizeof(summary), "smpstress: starting on %u core(s)",
             (unsigned)(info.cpu_online != 0u ? info.cpu_online : 1u));
    log_line(summary);

    start_ns = sxn_clock_ns();
    test_storage_5_2(self_path);
    test_tlb_sections_5_4();
    test_wait_address_lost_wake();
    test_pipes_and_events_5_5();
    test_thread_churn_and_klog();
    test_unlocked_syscalls_5_5a();
    test_round_trips_5_5();
    test_sections_and_views_5_5b();
    test_files_and_storage_gate_5_6a();
    test_gpu_lock_5_7a();
    test_audio_input_locks_5_7b();
    test_net_lock_5_7c();
    test_self_reap_stack_and_cr3(self_path);
    elapsed_ms = (sxn_clock_ns() - start_ns) / 1000000ull;

    if (__atomic_load_n(&g_failures, __ATOMIC_SEQ_CST) == 0) {
        snprintf(summary, sizeof(summary), "SMP STRESS PASS (%llu ms, %u cores)",
                 (unsigned long long)elapsed_ms,
                 (unsigned)(info.cpu_online != 0u ? info.cpu_online : 1u));
        log_line(summary);
        sxn_exit(0);
    }

    snprintf(summary, sizeof(summary), "SMP STRESS FAIL (%d failures, %llu ms)",
             (int)__atomic_load_n(&g_failures, __ATOMIC_SEQ_CST),
             (unsigned long long)elapsed_ms);
    log_line(summary);
    sxn_exit(1);
    return 1;
}
