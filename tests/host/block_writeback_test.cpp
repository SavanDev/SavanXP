/*
 * block_writeback_test.cpp -- the block layer's writeback queue
 * (kernel/block.cpp), run on the host against fake disks that log every
 * command they receive.
 *
 * What the queue promises, and what each case pins:
 *   - a cached write returns without touching the disk, and reads see it;
 *   - writes reach the disk in issue order, with a device flush at every
 *     ordering point and never a write of a later epoch before that flush;
 *   - a step is bounded, adjacent writes merge, and big writes split;
 *   - sync() drains and flushes; write() is durable;
 *   - the queue never holds more than its budget;
 *   - a failed background write stops the queue instead of skipping ahead;
 *   - partitions and memory devices are written through;
 *   - a written-through disk with unlocked_reads (a USB stick) is read
 *     without the kernel lock, naming itself while it waits.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "kernel/block.hpp"
#include "kernel/console.hpp"
#include "kernel/heap.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/spinlock.hpp"

extern "C" int memcmp(const void*, const void*, size_t);
extern "C" void* memset(void*, int, size_t);
extern "C" void* memcpy(void*, const void*, size_t);

// --- Kernel services the block layer uses -----------------------------------

namespace heap {
void* allocate(size_t size, size_t) { return malloc(size); }
void free(void* address) { ::free(address); }
} // namespace heap

namespace console {
void printf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    ::vprintf(format, args);
    va_end(args);
}
} // namespace console

namespace arch {
bool g_lock_spin_pause = true;
uint32_t cpu_index() { return 0; }
uint64_t save_and_disable_interrupts() { return 0; }
void restore_interrupts(uint64_t) {}
} // namespace arch

namespace lock_rank {
static uint32_t g_held_ranks = 0;
void check_acquire(Rank rank) {
    if (conflict(g_held_ranks, rank) != Rank::count) {
        fprintf(stderr, "block-writeback-test: lock order violation\n");
        abort();
    }
}
void note_held(Rank rank) { g_held_ranks |= bit(rank); }
void note_released(Rank rank) { g_held_ranks &= ~bit(rank); }
uint32_t held_here() { return g_held_ranks; }
bool is_held_here(Rank rank) { return is_held(g_held_ranks, rank); }
void report_unheld(Rank, const char*) {
    fprintf(stderr, "block-writeback-test: lock not held\n");
    abort();
}
void assert_held(Rank rank, const char*) {
    if (!is_held(g_held_ranks, rank)) {
        fprintf(stderr, "block-writeback-test: lock not held\n");
        abort();
    }
}
} // namespace lock_rank

namespace {

int g_failures = 0;
int g_checks = 0;

bool check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        printf("  FAIL %s\n", what);
    } else {
        printf("  ok   %s\n", what);
    }
    return ok;
}

// --- Fake disks -------------------------------------------------------------

constexpr uint32_t kSectors = 8192;
constexpr size_t kSectorSize = block::kSectorSize;
constexpr size_t kMaxEvents = 4096;

struct Event {
    char kind; // 'W' write, 'F' flush
    uint32_t lba;
    uint32_t count;
};

struct FakeDisk {
    uint8_t* image;
    Event events[kMaxEvents];
    size_t event_count;
    bool fail_writes;
    size_t reads; // read requests that reached the device
};

FakeDisk g_disk = {};   // device 0: a physical disk, deferred
FakeDisk g_memory = {}; // device 1: memory, written through

void log_event(FakeDisk& disk, char kind, uint32_t lba, uint32_t count) {
    if (disk.event_count < kMaxEvents) {
        disk.events[disk.event_count++] = {kind, lba, count};
    }
}

bool fake_read(void* context, uint32_t lba, uint32_t count, void* buffer) {
    FakeDisk& disk = *static_cast<FakeDisk*>(context);
    ++disk.reads;
    memcpy(buffer, disk.image + lba * kSectorSize, count * kSectorSize);
    return true;
}

bool fake_write(void* context, uint32_t lba, uint32_t count, const void* buffer) {
    FakeDisk& disk = *static_cast<FakeDisk*>(context);
    if (disk.fail_writes) {
        return false;
    }
    memcpy(disk.image + lba * kSectorSize, buffer, count * kSectorSize);
    log_event(disk, 'W', lba, count);
    return true;
}

bool fake_flush(void* context) {
    log_event(*static_cast<FakeDisk*>(context), 'F', 0, 0);
    return true;
}

const block::DeviceOps kDiskOps = {&fake_read, &fake_write, &fake_flush, /*deferred_writes=*/true};
const block::DeviceOps kMemoryOps = {&fake_read, &fake_write, nullptr, /*deferred_writes=*/false};

// Device 2: a partition of device 0 starting at sector 1000, forwarding the
// way kernel/partition.cpp does.
constexpr uint32_t kPartitionStart = 1000;
bool part_read(void*, uint32_t lba, uint32_t count, void* buffer) {
    return block::read(0, kPartitionStart + lba, count, buffer);
}
bool part_write(void*, uint32_t lba, uint32_t count, const void* buffer) {
    return block::write_cached(0, kPartitionStart + lba, count, buffer);
}
bool part_flush(void*) {
    return block::flush(0);
}
const block::DeviceOps kPartitionOps = {&part_read, &part_write, &part_flush, /*deferred_writes=*/false,
                                          /*unlocked_reads=*/false, /*unlocked_writes=*/false};

void enumerate() {
    (void)block::register_device(kDiskOps, &g_disk, kSectors, true, "disk");
    (void)block::register_device(kMemoryOps, &g_memory, kSectors, true, "mem");
    (void)block::register_device(kPartitionOps, nullptr, 1000, true, "diskp1");
}

const block::Driver kDriver = {"fake", 1, &enumerate, /*report_health=*/nullptr, /*shutdown=*/nullptr};

// Fresh disks and a fresh device table. The queue must already be empty: every
// case ends with a sync.
void reset() {
    memset(g_disk.image, 0, kSectors * kSectorSize);
    memset(g_memory.image, 0, kSectors * kSectorSize);
    g_disk.event_count = 0;
    g_memory.event_count = 0;
    g_disk.fail_writes = false;
    g_disk.reads = 0;
    g_memory.reads = 0;
    (void)block::probe_all();
}

void fill(uint8_t* sector, uint8_t value, uint32_t count = 1) {
    memset(sector, value, count * kSectorSize);
}

bool sector_is(const uint8_t* image, uint32_t lba, uint8_t value) {
    for (size_t index = 0; index < kSectorSize; ++index) {
        if (image[lba * kSectorSize + index] != value) {
            return false;
        }
    }
    return true;
}

size_t drain() {
    size_t steps = 0;
    while (block::writeback_step()) {
        ++steps;
    }
    return steps;
}

// --- Cases ------------------------------------------------------------------

void case_cached_write_is_deferred_and_visible() {
    printf("case: a cached write waits in the queue and reads see it\n");
    reset();
    uint8_t data[kSectorSize];
    uint8_t back[kSectorSize];
    fill(data, 0xa1);
    check(block::write_cached(0, 10, 1, data), "write_cached accepted");
    check(g_disk.event_count == 0, "the disk received nothing");
    check(sector_is(g_disk.image, 10, 0), "the disk still holds the old sector");
    check(block::writeback_pending(), "the queue has work");
    check(block::read(0, 10, 1, back) && memcmp(back, data, kSectorSize) == 0,
          "a read returns the queued data");

    fill(data, 0xa2);
    check(block::write_cached(0, 10, 1, data), "a second write to the same sector");
    check(block::read(0, 10, 1, back) && memcmp(back, data, kSectorSize) == 0,
          "the newest queued copy wins");
    check(block::sync(0), "sync");
    check(sector_is(g_disk.image, 10, 0xa2), "the disk ends with the newest copy");
    check(!block::writeback_pending(), "the queue is empty after sync");
}

void case_order_and_ordering_points() {
    printf("case: writes reach the disk in order, a flush at every ordering point\n");
    reset();
    uint8_t data[kSectorSize];
    fill(data, 1);
    block::write_cached(0, 100, 1, data);
    block::write_cached(0, 200, 1, data);
    block::flush(0);
    block::flush(0); // two in a row are one
    block::write_cached(0, 300, 1, data);
    block::flush(0);
    block::write_cached(0, 400, 1, data);
    check(g_disk.event_count == 0, "nothing reached the disk while queuing");
    drain();
    const char* expected = "WWFWFW";
    bool shape = g_disk.event_count == 6;
    for (size_t index = 0; shape && index < 6; ++index) {
        shape = g_disk.events[index].kind == expected[index];
    }
    check(shape, "the disk saw W W F W F W");
    check(g_disk.events[0].lba == 100 && g_disk.events[1].lba == 200 &&
          g_disk.events[3].lba == 300 && g_disk.events[5].lba == 400, "in issue order");
    check(block::sync(0), "sync");
    check(g_disk.event_count == 7 && g_disk.events[6].kind == 'F', "sync flushes the last write");

    const size_t before = g_disk.event_count;
    check(block::flush(0) && !block::writeback_pending(), "an ordering point with nothing written is free");
    check(block::sync(0) && g_disk.event_count == before, "and costs the disk nothing");
}

void case_steps_merge_and_split() {
    printf("case: a step merges adjacent writes and splits a big one\n");
    reset();
    uint8_t* data = static_cast<uint8_t*>(malloc(300 * kSectorSize));
    for (uint32_t index = 0; index < 4; ++index) {
        fill(data, static_cast<uint8_t>(10 + index));
        block::write_cached(0, 50 + index, 1, data);
    }
    check(block::writeback_step(), "one step");
    check(g_disk.event_count == 1 && g_disk.events[0].lba == 50 && g_disk.events[0].count == 4,
          "four adjacent one-sector writes went out as one 4-sector write");
    check(sector_is(g_disk.image, 53, 13), "with each sector's own data");
    check(!block::writeback_pending(), "and the queue is empty");

    fill(data, 0x77, 300);
    block::write_cached(0, 1000, 300, data);
    check(drain() == 3, "a 300-sector write takes three steps");
    check(g_disk.event_count == 4 && g_disk.events[1].count == 128 && g_disk.events[2].count == 128 &&
          g_disk.events[3].count == 44 && g_disk.events[3].lba == 1256, "128 + 128 + 44 sectors, in place");
    check(sector_is(g_disk.image, 1299, 0x77), "the last sector landed");
    check(block::sync(0), "sync");

    // Adjacent on disk but on both sides of an ordering point: merging them
    // would let the second land with (or before) the first's flush.
    const size_t before = g_disk.event_count;
    fill(data, 0x21);
    block::write_cached(0, 2000, 1, data);
    block::flush(0);
    block::write_cached(0, 2001, 1, data);
    drain();
    check(g_disk.event_count == before + 3 && g_disk.events[before].kind == 'W' &&
          g_disk.events[before].count == 1 && g_disk.events[before + 1].kind == 'F' &&
          g_disk.events[before + 2].lba == 2001,
          "adjacent writes across an ordering point are not merged");
    check(block::sync(0), "sync");
    free(data);
}

void case_write_is_durable() {
    printf("case: block::write is on the disk when it returns\n");
    reset();
    uint8_t data[kSectorSize];
    fill(data, 0x5a);
    block::write_cached(0, 7, 1, data);
    check(block::write(0, 8, 1, data), "write");
    check(sector_is(g_disk.image, 7, 0x5a) && sector_is(g_disk.image, 8, 0x5a),
          "it and everything queued before it are on the disk");
    check(g_disk.event_count >= 2 && g_disk.events[g_disk.event_count - 1].kind == 'F',
          "and flushed");
    check(!block::writeback_pending(), "nothing left queued");
}

void case_queue_has_a_budget() {
    printf("case: the queue never holds more than its budget\n");
    reset();
    uint8_t* data = static_cast<uint8_t*>(malloc(128 * kSectorSize));
    fill(data, 0x33, 128);
    const block::WritebackStats before = block::writeback_stats();
    // 160 writes of 64 KiB: 10 MiB, more than the 8 MiB budget.
    bool ok = true;
    for (uint32_t index = 0; index < 160 && ok; ++index) {
        ok = block::write_cached(0, (index * 128) % (kSectors - 128), 128, data);
    }
    const block::WritebackStats after = block::writeback_stats();
    check(ok, "every write accepted");
    check(after.forced_drains > before.forced_drains, "writers waited for room");
    check(after.peak_queued_bytes <= 8u * 1024u * 1024u, "the queue stayed within 8 MiB");
    check(g_disk.event_count > 0, "and the disk received the overflow");
    check(block::sync(0), "sync");
    free(data);
}

void case_door_throttle_has_two_marks() {
    printf("case: callers park past 4 MiB queued and resume under 2 MiB\n");
    reset();
    uint8_t* data = static_cast<uint8_t*>(malloc(128 * kSectorSize));
    fill(data, 0x2c, 128);
    const block::WritebackStats before = block::writeback_stats();
    check(!block::storage_callers_should_wait() && block::storage_callers_may_resume(),
          "an empty queue holds back nobody");
    // 64 writes of 64 KiB: exactly 4 MiB, at the park mark and under the budget.
    bool ok = true;
    for (uint32_t index = 0; index < 63 && ok; ++index) {
        ok = block::write_cached(0, index * 128, 128, data);
    }
    check(ok && !block::storage_callers_should_wait(), "just under 4 MiB, callers still run");
    check(block::write_cached(0, 63 * 128, 128, data), "the write that reaches 4 MiB");
    const block::WritebackStats queued = block::writeback_stats();
    check(queued.forced_drains == before.forced_drains && block::storage_callers_should_wait(),
          "at 4 MiB callers park, before any writer drained the queue itself");
    check(!block::storage_callers_may_resume(), "and they may not resume yet");
    // Each step moves one 64 KiB record; 32 steps leave 2 MiB.
    for (uint32_t index = 0; index < 31; ++index) {
        (void)block::writeback_step();
    }
    check(!block::storage_callers_may_resume(), "above 2 MiB they still wait");
    check(block::writeback_step() && block::storage_callers_may_resume(),
          "at 2 MiB they resume");
    check(!block::storage_callers_should_wait(), "and nobody new parks");
    // A queue that cannot move holds back nobody, or they would park for ever.
    for (uint32_t index = 0; index < 40 && ok; ++index) {
        ok = block::write_cached(0, index * 128, 128, data);
    }
    check(ok && block::storage_callers_should_wait(), "past the mark again");
    g_disk.fail_writes = true;
    (void)block::writeback_step();
    check(!block::storage_callers_should_wait() && block::storage_callers_may_resume(),
          "a failed device's queue parks nobody and releases the parked");
    g_disk.fail_writes = false;
    (void)block::probe_all();
    check(block::sync(0), "after recovery the kept writes drain");
    free(data);
}

void case_failure_stops_the_queue() {
    printf("case: a failed background write stops the queue\n");
    reset();
    uint8_t data[kSectorSize];
    fill(data, 1);
    block::write_cached(0, 1, 1, data);
    block::flush(0);
    block::write_cached(0, 2, 1, data);
    g_disk.fail_writes = true;
    check(!block::writeback_step(), "the step reports no progress");
    check(!block::writeback_pending(), "and the idle loop is told there is nothing to do");
    check(!block::write_cached(0, 3, 1, data), "new writes to that disk are refused");
    check(!block::sync(0), "sync reports the failure");
    check(sector_is(g_disk.image, 2, 0), "the write after the failed one never landed");
    // Bring the device back for the cases that follow: a fresh probe clears
    // `failed`, and the healthy disk drains what was kept.
    g_disk.fail_writes = false;
    (void)block::probe_all();
    check(block::sync(0), "after recovery the kept writes drain");
    check(sector_is(g_disk.image, 1, 1) && sector_is(g_disk.image, 2, 1), "in order, none skipped");
}

void case_memory_and_partitions_write_through() {
    printf("case: memory devices and partitions are written through\n");
    reset();
    uint8_t data[kSectorSize];
    uint8_t back[kSectorSize];
    fill(data, 0x44);
    check(block::write_cached(1, 5, 1, data), "write to the memory device");
    check(sector_is(g_memory.image, 5, 0x44) && !block::writeback_pending(),
          "it landed at once, nothing queued");

    fill(data, 0x55);
    check(block::write_cached(2, 5, 1, data), "write through the partition");
    check(block::writeback_pending() && sector_is(g_disk.image, kPartitionStart + 5, 0),
          "the partition's disk queued it");
    check(block::read(2, 5, 1, back) && memcmp(back, data, kSectorSize) == 0,
          "a read through the partition sees it");
    check(block::sync(2), "sync through the partition");
    check(sector_is(g_disk.image, kPartitionStart + 5, 0x55), "it reached the disk at the offset");
}

// The read cache: small reads of a physical disk are answered from memory,
// and never with bytes older than the device and the queue would give.
void case_read_cache_is_coherent() {
    printf("case: the read cache answers repeated reads and sees every write\n");
    reset();
    uint8_t data[16 * kSectorSize];
    uint8_t back[16 * kSectorSize];
    memset(g_disk.image + 20 * kSectorSize, 0x11, 4 * kSectorSize);

    check(block::read(0, 20, 2, back) && sector_is(back, 0, 0x11) && g_disk.reads == 1, "a first read goes to the disk");
    check(block::read(0, 20, 2, back) && block::read(0, 21, 1, back) && sector_is(back, 0, 0x11) && g_disk.reads == 1,
          "the same sectors again do not");
    check(block::read(0, 21, 2, back) && g_disk.reads == 2, "a read reaching past what is held does");

    // A queued write is what a cached read returns, before and after it lands.
    fill(data, 0x22);
    check(block::write_cached(0, 20, 1, data) && g_disk.event_count == 0, "a write is queued");
    check(block::read(0, 20, 1, back) && sector_is(back, 0, 0x22) && g_disk.reads == 2,
          "the cached read returns the queued bytes, without the disk");
    check(block::sync(0) && block::read(0, 20, 1, back) && sector_is(back, 0, 0x22) && g_disk.reads == 2,
          "and the same once it has landed");

    // A large write refreshes the slots it covers and takes no new ones.
    fill(data, 0x33, 16);
    check(block::write_cached(0, 16, 16, data), "a 16-sector write over cached sectors");
    check(block::read(0, 21, 1, back) && sector_is(back, 0, 0x33) && g_disk.reads == 2,
          "a sector that was cached now reads the new bytes");
    check(block::read(0, 30, 1, back) && sector_is(back, 0, 0x33) && g_disk.reads == 3,
          "one that was not is read through, with the queue over it");
    check(block::sync(0), "sync");

    // Bulk reads bypass the cache both ways.
    const size_t before = g_disk.reads;
    check(block::read(0, 16, 16, back) && block::read(0, 16, 16, back) && g_disk.reads == before + 2 &&
              sector_is(back, 15, 0x33),
          "a 16-sector read always goes to the disk");

    // One sector, one copy: the partition and its disk share the slots.
    fill(data, 0x44);
    check(block::read(2, 7, 1, back) && block::write_cached(0, kPartitionStart + 7, 1, data) &&
              block::read(2, 7, 1, back) && sector_is(back, 0, 0x44),
          "a write to the disk is seen by a read through its partition");
    fill(data, 0x55);
    check(block::write_cached(2, 7, 1, data) && block::read(0, kPartitionStart + 7, 1, back) && sector_is(back, 0, 0x55),
          "and a write through the partition by a read of the disk");
    check(block::sync(0), "sync");

    // Memory devices are not cached: their reads are already memory.
    const size_t memory_reads = g_memory.reads;
    check(block::read(1, 3, 1, back) && block::read(1, 3, 1, back) && g_memory.reads == memory_reads + 2,
          "a memory device is read every time");

    // A device that leaves takes its sectors with it.
    check(block::read(0, 40, 1, back), "a sector of the disk is cached");
    reset();
    memset(g_disk.image + 40 * kSectorSize, 0x77, kSectorSize);
    check(block::read(0, 40, 1, back) && sector_is(back, 0, 0x77), "a new device at the same index starts cold");
    const block::ReadCacheStats stats = block::read_cache_stats();
    check(stats.hits != 0 && stats.misses != 0, "hits and misses are counted");
}

void case_aging_drains_without_idle() {
    printf("case: the timer drains a queue no idle core empties\n");
    reset();
    uint8_t data[kSectorSize];
    fill(data, 9);
    block::writeback_tick(10000);
    block::write_cached(0, 1, 1, data);
    block::write_cached(0, 3, 1, data);
    check(!block::writeback_overdue(), "freshly queued write is not overdue");
    block::writeback_tick(10500);
    check(g_disk.event_count == 0, "half a second old: left alone by tick");
    check(block::writeback_overdue(), "half a second old: overdue for AP BKL-free step");
    block::writeback_tick(11000);
    check(g_disk.event_count == 1, "one second old: one step");
    block::writeback_tick(11050);
    check(g_disk.event_count == 1, "not again within 100 ms");
    block::writeback_tick(11100);
    check(g_disk.event_count == 2, "then the next step");
    check(block::sync(0), "sync");
    check(!block::writeback_overdue(), "empty queue is not overdue");
}

void case_slow_disk_is_not_starvation() {
    printf("case: the timer leaves a slow but moving queue to the idle core\n");
    reset();
    uint64_t command = 0;
    uint8_t data[kSectorSize];
    fill(data, 0x5a);
    block::writeback_tick(20000);
    for (uint32_t lba = 0; lba < 16; lba += 2) {
        block::write_cached(0, lba, 1, data);
    }
    // An idle core takes one command every 400 ms: the oldest record grows
    // old, but the queue moves.
    for (uint64_t now = 20400; now <= 21600; now += 400) {
        block::writeback_tick(now);
        check(block::begin_writeback_step(command) == block::BackgroundStep::in_flight, "an idle core takes a command");
        block::run_writeback_step();
        block::finish_writeback_step(command);
    }
    const size_t by_idle = g_disk.event_count;
    for (uint64_t now = 21650; now <= 22500; now += 50) {
        block::writeback_tick(now);
    }
    check(g_disk.event_count == by_idle, "old records, but moving: the timer forces nothing");
    block::writeback_tick(22600);
    check(g_disk.event_count == by_idle + 1, "a second with no step: the timer forces one");
    block::writeback_tick(22700);
    check(g_disk.event_count == by_idle + 2, "and goes on every 100 ms, its own steps not counting as progress");
    check(block::sync(0), "sync");
}

void case_step_outside_the_lock() {
    printf("case: a step whose device wait runs outside the kernel lock\n");
    reset();
    uint64_t command = 0;
    uint8_t data[kSectorSize];
    uint8_t back[kSectorSize];
    fill(data, 0x51);
    block::write_cached(0, 20, 1, data);
    block::flush(0);
    check(block::begin_writeback_step(command) == block::BackgroundStep::in_flight, "begin: a write in flight");
    check(g_disk.event_count == 0, "nothing reached the disk before it runs");
    uint64_t other = 0;
    check(block::begin_writeback_step(other) == block::BackgroundStep::none && g_disk.event_count == 0,
          "a second idle core leaves it running instead of waiting for it");
    fill(data, 0x52);
    check(block::write_cached(0, 21, 1, data), "a write is queued while the command is in flight");
    block::writeback_tick(50000);
    block::writeback_tick(52000);
    check(g_disk.event_count == 0, "the tick leaves a command in flight alone");
    block::run_writeback_step();
    check(g_disk.event_count == 1 && g_disk.events[0].lba == 20, "run: the device took the write");
    block::finish_writeback_step(command);
    check(block::begin_writeback_step(command) == block::BackgroundStep::in_flight, "the ordering point is the next command");
    block::run_writeback_step();
    block::finish_writeback_step(command);
    check(g_disk.event_count == 2 && g_disk.events[1].kind == 'F', "then its flush");

    printf("case: a reader settles a command another core finished\n");
    check(block::begin_writeback_step(command) == block::BackgroundStep::in_flight, "the write queued meanwhile is in flight");
    block::run_writeback_step();
    const size_t reads_before = g_disk.reads;
    check(block::read(0, 300, 1, back), "a read that needs the device");
    check(g_disk.reads == reads_before + 1, "it reached the device after the command");
    check(!block::writeback_pending(), "it completed the command: the queue is empty");
    block::finish_writeback_step(command);
    check(!block::writeback_pending() && sector_is(g_disk.image, 21, 0x52),
          "finishing a command someone else completed changes nothing");

    printf("case: a late finish leaves another core's command alone\n");
    fill(data, 0x54);
    block::write_cached(0, 40, 1, data);
    block::write_cached(0, 50, 1, data);
    uint64_t first = 0, second = 0;
    check(block::begin_writeback_step(first) == block::BackgroundStep::in_flight, "core 1 begins the first write");
    block::run_writeback_step();
    check(block::read(0, 301, 1, back), "a reader on another core settles it");
    check(block::begin_writeback_step(second) == block::BackgroundStep::in_flight && second != first,
          "core 2 begins the second write");
    const size_t events_before = g_disk.event_count;
    block::finish_writeback_step(first);
    check(block::writeback_pending() && g_disk.event_count == events_before,
          "core 1's late finish does not complete core 2's command");
    block::run_writeback_step();
    block::finish_writeback_step(second);
    check(!block::writeback_pending() && sector_is(g_disk.image, 50, 0x54), "core 2 finishes its own");

    printf("case: an ordering point with nothing to flush needs no device\n");
    check(block::begin_writeback_step(command) == block::BackgroundStep::none, "an empty queue: nothing to begin");

    printf("case: a command that fails outside the lock stops the queue\n");
    fill(data, 0x53);
    block::write_cached(0, 30, 1, data);
    g_disk.fail_writes = true;
    check(block::begin_writeback_step(command) == block::BackgroundStep::in_flight, "begin");
    block::run_writeback_step();
    block::finish_writeback_step(command);
    check(!block::writeback_pending(), "the device is failed and the queue stuck");
    check(block::begin_writeback_step(command) == block::BackgroundStep::none, "nothing more is begun for it");
    g_disk.fail_writes = false;
    (void)block::probe_all();
    check(block::sync_all() && sector_is(g_disk.image, 30, 0x53), "kept and written once the device recovers");
}

// The kernel's wait without the lock, as a test can see it: it runs the work
// at once, after whatever a test wants the "other cores" to do meanwhile.
struct FakeUnlockedWait {
    bool allow = true;
    size_t calls = 0;
    bool saw_owner = false;
    bool step_refused = false;
    bool finish_other_command = false;
} g_fake_wait;

bool fake_unlocked_wait(void (*work)(void*), void* context) {
    if (!g_fake_wait.allow) {
        return false;
    }
    ++g_fake_wait.calls;
    g_fake_wait.saw_owner = block::waiting_unlocked();
    uint64_t ignored = 0;
    g_fake_wait.step_refused = block::begin_writeback_step(ignored) == block::BackgroundStep::none;
    if (g_fake_wait.finish_other_command) {
        // The core running a writeback command ends it while the read waits.
        block::run_writeback_step();
    }
    work(context);
    return true;
}

void case_read_outside_the_lock() {
    printf("case: a read waits for its disk without the kernel lock\n");
    reset();
    block::set_unlocked_wait(&fake_unlocked_wait);
    g_fake_wait = {};
    uint8_t data[kSectorSize];
    uint8_t back[16 * kSectorSize];
    fill(data, 0x61);
    check(block::write_cached(0, 70, 1, data), "a write is queued");
    check(block::read(0, 64, 16, back) && g_fake_wait.calls == 1, "a bulk read goes through the kernel's wait");
    check(g_fake_wait.saw_owner, "the read owns storage while it waits");
    check(g_fake_wait.step_refused, "no writeback command begins while it waits");
    check(!block::waiting_unlocked(), "and gives storage back when it returns");
    check(sector_is(back, 6, 0x61), "the queued write is laid over what the device returned");

    printf("case: a read waits for the command another core is running\n");
    (void)drain();
    uint64_t command = 0;
    fill(data, 0x62);
    check(block::write_cached(0, 90, 1, data), "another write is queued");
    check(block::begin_writeback_step(command) == block::BackgroundStep::in_flight, "an idle core begins it");
    g_fake_wait = {};
    g_fake_wait.finish_other_command = true;
    const size_t reads_before = g_disk.reads;
    check(block::read(0, 80, 16, back) && sector_is(back, 10, 0x62), "the read sees the write");
    check(g_disk.reads == reads_before + 1 && sector_is(g_disk.image, 90, 0x62),
          "it read the device after the write landed");
    check(!block::writeback_pending(), "and completed the command once it had the lock again");
    const size_t events_before = g_disk.event_count;
    block::finish_writeback_step(command);
    check(g_disk.event_count == events_before && !block::writeback_pending(),
          "the late finish of a command the read completed changes nothing");

    printf("case: a read carries a writeback command when a sync waits\n");
    fill(data, 0x63);
    uint64_t ticket = 0;
    check(block::write_cached(0, 100, 1, data), "a write is queued");
    g_fake_wait = {};
    size_t carried = g_disk.event_count;
    check(block::read(0, 96, 16, back) && g_disk.event_count == carried, "nobody waits for it: the read carries nothing");
    check(block::writeback_checkpoint(ticket), "a sync asks for the frontier");
    carried = g_disk.event_count;
    g_fake_wait = {};
    g_fake_wait.allow = false;
    check(block::read(0, 96, 16, back) && g_disk.event_count == carried && sector_is(back, 4, 0x63),
          "under the lock it carries nothing, and still sees the write");
    g_fake_wait = {};
    check(block::read(0, 96, 16, back) && g_disk.event_count == carried + 1 && sector_is(back, 4, 0x63),
          "without it, the read carries the write");
    check(block::writeback_completion(ticket) == block::WritebackCompletion::pending, "which is not durable yet");
    check(block::read(0, 96, 16, back) && g_disk.event_count == carried + 2 &&
              g_disk.events[carried + 1].kind == 'F' &&
              block::writeback_completion(ticket) == block::WritebackCompletion::complete,
          "the next read carries the flush, and the sync is over");
    check(block::read(0, 96, 16, back) && g_disk.event_count == carried + 2, "then reads carry nothing again");

    printf("case: outside a system call the read waits under the lock\n");
    g_fake_wait = {};
    g_fake_wait.allow = false;
    check(block::read(0, 200, 16, back) && g_fake_wait.calls == 0, "the kernel said no: the read went ahead");
    block::set_unlocked_wait(nullptr);
    (void)drain();
}

// A USB stick: written through, read/written/flushed without the kernel lock.
FakeDisk g_stick = {};
const void* g_context_seen = nullptr;
const block::DeviceOps kStickOps = {&fake_read, &fake_write, &fake_flush, /*deferred_writes=*/false,
                                    /*unlocked_reads=*/true, /*unlocked_writes=*/true};

bool stick_wait(void (*work)(void*), void* context) {
    if (!g_fake_wait.allow) {
        return false;
    }
    ++g_fake_wait.calls;
    g_fake_wait.saw_owner = block::waiting_unlocked();
    g_context_seen = block::unlocked_read_context();
    work(context);
    return true;
}

void case_stick_reads_outside_the_lock() {
    printf("case: a written-through stick is read, written and flushed without the kernel lock\n");
    reset();
    g_stick.image = static_cast<uint8_t*>(calloc(kSectors, kSectorSize));
    const size_t stick = block::register_device(kStickOps, &g_stick, kSectors, true, "usb0");
    check(stick != block::kInvalidDevice, "the stick is registered");
    block::set_unlocked_wait(&stick_wait);
    g_fake_wait = {};
    uint8_t data[kSectorSize];
    uint8_t back[kSectorSize];
    fill(data, 0x71);
    check(block::write_cached(stick, 5, 1, data) && g_stick.event_count == 1 && sector_is(g_stick.image, 5, 0x71) &&
              !block::writeback_pending(),
          "its write goes straight to the device, nothing queued");
    check(g_fake_wait.calls == 1 && g_fake_wait.saw_owner && g_context_seen == &g_stick,
          "its write goes through the kernel's unlocked wait naming the stick");
    check(!block::waiting_unlocked() && block::unlocked_read_context() == nullptr,
          "and clears unlocked state after write");
    g_fake_wait = {};
    g_context_seen = nullptr;
    check(block::flush(stick) && g_fake_wait.calls == 1 && g_fake_wait.saw_owner && g_context_seen == &g_stick,
          "its flush also goes through the kernel's unlocked wait naming the stick");
    check(!block::waiting_unlocked() && block::unlocked_read_context() == nullptr,
          "and clears unlocked state after flush");
    g_fake_wait = {};
    g_context_seen = nullptr;
    check(block::read(stick, 5, 1, back) && g_fake_wait.calls == 1 && sector_is(back, 0, 0x71),
          "a read goes through the kernel's wait");
    check(g_fake_wait.saw_owner && g_context_seen == &g_stick, "owning storage, and naming the stick it waits for");
    check(!block::waiting_unlocked() && block::unlocked_read_context() == nullptr, "and gives both back");
    const size_t reads = g_stick.reads;
    check(block::read(stick, 5, 1, back) && g_stick.reads == reads + 1, "a small read is not cached: a stick can go");
    g_fake_wait = {};
    g_fake_wait.allow = false;
    check(block::read(stick, 5, 1, back) && g_fake_wait.calls == 0 && sector_is(back, 0, 0x71),
          "where the kernel says no, it reads under the lock");
    check(block::write_cached(stick, 6, 1, data) && g_fake_wait.calls == 0 && sector_is(g_stick.image, 6, 0x71),
          "where the kernel says no, it writes under the lock");
    g_fake_wait = {};
    check(block::read(1, 0, 1, back) && g_fake_wait.calls == 0, "memory is still read directly");
    block::set_unlocked_wait(nullptr);
    free(g_stick.image);
    g_stick = {};
}

} // namespace

int main() {
    printf("BLOCK WRITEBACK TEST START\n");
    g_disk.image = static_cast<uint8_t*>(calloc(kSectors, kSectorSize));
    g_memory.image = static_cast<uint8_t*>(calloc(kSectors, kSectorSize));
    block::register_driver(kDriver);

    case_cached_write_is_deferred_and_visible();
    case_order_and_ordering_points();
    case_steps_merge_and_split();
    case_write_is_durable();
    case_queue_has_a_budget();
    case_door_throttle_has_two_marks();
    case_failure_stops_the_queue();
    case_memory_and_partitions_write_through();
    case_aging_drains_without_idle();
    case_slow_disk_is_not_starvation();
    case_read_cache_is_coherent();
    case_step_outside_the_lock();
    case_read_outside_the_lock();
    case_stick_reads_outside_the_lock();
    {
        reset();
        uint8_t data[256*kSectorSize]; fill(data,0x39,256);
        uint64_t first = 0, second = 0;
        check(block::write_cached(0,10,256,data),"queue a multi-step durability frontier");
        check(block::writeback_checkpoint(first) && g_disk.event_count == 0,
              "requesting durability queues flushes without draining the device");
        check(block::writeback_completion(first) == block::WritebackCompletion::pending,"a queued frontier is not durable");
        check(block::write_cached(0,400,1,data) && block::writeback_checkpoint(second) && second > first,
              "a concurrent later writer gets a distinct frontier");
        check(block::writeback_step() && block::writeback_completion(first) == block::WritebackCompletion::pending,
              "part of a split write is insufficient for completion");
        check(block::writeback_step() && block::writeback_completion(first) == block::WritebackCompletion::pending,
              "written data remains pending until the device flush");
        check(block::writeback_step() && block::writeback_completion(first) == block::WritebackCompletion::complete &&
              block::writeback_completion(second) == block::WritebackCompletion::pending,
              "the first sync completes without waiting for later writes");
        check(g_disk.event_count == 3 && g_disk.events[2].kind == 'F',"completion follows an actual device flush");
        check(block::writeback_completion(second+1) == block::WritebackCompletion::invalid,"reject a future durability ticket");
        g_disk.fail_writes = true;
        check(!block::writeback_step() && block::writeback_completion(second) == block::WritebackCompletion::failed &&
              block::writeback_completion(first) == block::WritebackCompletion::complete,
              "a later disk failure preserves an already durable frontier and fails its own waiters");
        g_disk.fail_writes = false;
        (void)block::probe_all();
        check(block::sync_all(),"retain and drain failed-frontier writes after device recovery");
    }

    // Exercise the real block registry beyond its former 32-device limit.
    reset();
    for (size_t index = block::device_count(); index < 40; ++index) {
        check(block::register_device(kMemoryOps, &g_memory, kSectors, true, "extra") == index,
              "register a device beyond the former table capacity");
    }
    uint8_t sector[kSectorSize] = {};
    check(block::device_count() == 40 && block::read(39, 0, 1, sector),
          "the last of 40 registered devices can be read");

    // Storage owner gate (slice 5.6a): excludes concurrent owners and pauses
    // background writeback steps while owned.
    reset();
    uint8_t gate_data[kSectorSize];
    fill(gate_data, 0x7a, 1);
    check(block::write_cached(0, 5, 1, gate_data), "storage gate: queue a sector");
    check(!block::storage_busy() && !block::storage_owned_here(), "storage gate starts free");
    check(block::try_acquire_storage_owner(), "storage gate acquires when free");
    check(block::storage_busy() && block::storage_owned_here() && !block::storage_owned_by_other_cpu(),
          "storage gate reports owned here");
    check(!block::try_acquire_storage_owner(), "storage gate refuses second owner");
    uint64_t gate_cmd = 0;
    check(block::begin_writeback_step(gate_cmd) == block::BackgroundStep::none,
          "background writeback skips while storage gate is held");
    block::release_storage_owner();
    check(!block::storage_busy() && !block::storage_owned_here(), "storage gate clears on release");
    check(block::begin_writeback_step(gate_cmd) == block::BackgroundStep::in_flight,
          "background writeback resumes once storage gate is released");
    block::run_writeback_step();
    block::finish_writeback_step(gate_cmd);

    printf("%s (%d checks, %d failures)\n",
           g_failures == 0 ? "BLOCK WRITEBACK TEST PASS" : "BLOCK WRITEBACK TEST FAIL",
           g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
