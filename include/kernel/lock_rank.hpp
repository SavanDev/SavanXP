#pragma once

#include <stdint.h>

/* The order of the kernel's locks.
 *
 * Every sync::SpinLock names its rank here when it is made, and a core may
 * take a lock only while every lock it already holds has a lower rank: the
 * kernel lock first, the leaf locks last. Two cores that keep to one written
 * order can never wait on each other in a cycle, so this is the rule that
 * keeps the split of the big kernel lock free of deadlocks
 * (docs/roadmaps/open/SMP_ROADMAP.md, "The rules every slice keeps").
 *
 * The check runs in every build, on each acquisition: the releases are built
 * the same way as a development tree, and the cost is one load, a mask and a
 * compare. A lock taken out of order panics and names both ranks, before it
 * spins, so an order that could deadlock is caught even when nobody contends.
 * Taking a rank again while holding it is out of order too: two locks of one
 * rank have no order between them.
 *
 * What is not ranked yet, and waits for the slice that gives its subsystem
 * locks of its own: SxFS's per-volume mutation guard (5.6), virtio-gpu's own
 * lock words (5.7), and uACPI's mutexes, whose order among themselves is
 * uACPI's and which never wait under the kernel lock.
 */
namespace lock_rank {

enum class Rank : uint8_t {
    // The big kernel lock (smp::lock_kernel).
    kernel = 0,
    // The scheduler's lock (process::, slice 5.4b): thread states, wait queues,
    // schedule cursor and per-CPU current/leaving/kicked state.
    scheduler = 1,
    // uACPI's spinlocks (uacpi_kernel_create_spinlock), taken inside kernel.
    // uACPI logs through the console with them held.
    acpi = 2,
    // The console and its serial queue (console::), slice 5.3. It feeds the
    // system log and draws through the display driver with it held.
    console = 3,
    // The system log (klog::), slice 5.3.
    klog = 4,
    // The kernel heap (heap::, operator new), slice 5.3. It takes pages from
    // the allocator below with it held.
    heap = 5,
    // The physical page allocator (memory::), a leaf (slice 5.3).
    physical_memory = 6,
    // The monotonic PM timer state (timer::monotonic_ns), the innermost leaf:
    // reached from klog, scheduler and unlocked clock syscalls.
    timer = 7,
    count,
};

static_assert(static_cast<uint32_t>(Rank::count) <= 32, "a core's held ranks fit one word");

constexpr uint32_t bit(Rank rank) {
    return 1u << static_cast<uint32_t>(rank);
}

// The highest rank in `held` that forbids taking `rank` (one equal to it or
// above it), or Rank::count when taking it keeps the order.
constexpr Rank conflict(uint32_t held, Rank rank) {
    const uint32_t lower = bit(rank) - 1u;
    const uint32_t blocking = held & ~lower;
    if (blocking == 0) {
        return Rank::count;
    }
    return static_cast<Rank>(31u - static_cast<uint32_t>(__builtin_clz(blocking)));
}

constexpr const char* name(Rank rank) {
    switch (rank) {
        case Rank::kernel:
            return "kernel";
        case Rank::scheduler:
            return "scheduler";
        case Rank::acpi:
            return "acpi";
        case Rank::console:
            return "console";
        case Rank::klog:
            return "klog";
        case Rank::heap:
            return "heap";
        case Rank::physical_memory:
            return "physical_memory";
        case Rank::timer:
            return "timer";
        case Rank::count:
            break;
    }
    return "unknown";
}

// Whether `held` already contains `rank`.
constexpr bool is_held(uint32_t held, Rank rank) {
    return (held & bit(rank)) != 0u;
}

// Called by sync::acquire before it spins: panics when this core holds a
// lock that `rank` may not be taken under.
void check_acquire(Rank rank);
// Called by sync::acquire once it holds the lock, and by sync::release.
void note_held(Rank rank);
void note_released(Rank rank);
// The ranks this core holds, one bit each.
uint32_t held_here();
// True when this core currently holds a lock of `rank`.
bool is_held_here(Rank rank);
// Panics naming `rank` and `where` when a lock-ownership assertion fails.
void report_unheld(Rank rank, const char* where = nullptr);
// Panics if this core does not currently hold a lock of `rank`.
void assert_held(Rank rank, const char* where = nullptr);

} // namespace lock_rank
