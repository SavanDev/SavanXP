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
 * What is intentionally outside sync::SpinLock: per-volume filesystem gates
 * (fs::VolumeGate, slice 5.6b), which are held across synchronous disk I/O
 * and BKL-dropping waits, and uACPI's mutexes, whose order among themselves
 * is uACPI's and which never wait under the kernel lock.
 */
namespace lock_rank {

enum class Rank : uint8_t {
    // The big kernel lock (smp::lock_kernel).
    kernel = 0,
    // Display/GPU backend lock (display::, fb_gpu::, virtio_gpu::, slice 5.7a).
    // Held across GPU commands, surface imports/presents and driver event
    // signals (which may take input, handle_table, object, scheduler,
    // address_space, tlb, console, heap, physical_memory and timer).
    gpu = 1,
    // Audio subsystem and device lock (audio_device::, audio::, azalia::,
    // ac97::, virtio_sound::, slice 5.7b). Held across PCM period submission,
    // capture reads and mixer/endpoint ioctls (which may take address_space,
    // console, heap, physical_memory and timer).
    audio = 2,
    // Input layer, PS/2 raw queue, virtio-input and /dev/input0|/dev/mouse0
    // queues (input::, ui::, ps2::, virtio_input::, slice 5.7b). Taken by
    // BKL-free PS/2 IRQ1/IRQ12 handlers, input polling and unlocked device
    // reads/ioctls; may take scheduler (tty line wake), address_space and
    // console.
    input = 3,
    // Network stack, NIC dispatcher and network driver lock (net::, nic::,
    // rtl8139/rtl8168/virtio_net/iud-nic, slice 5.7c). Held across socket
    // operations, RX/TX packet processing and BKL-free NIC IRQs (which may
    // take address_space, console, heap, physical_memory and timer; IUD host
    // event signals are deferred until right after Rank::net is released).
    net = 4,
    // Per-process handle table (Process::handles[], slice 5.5).
    handle_table = 5,
    // Per-object locks (pipes, ports, sections, object pools, slice 5.5).
    // A pipe waker holds this across g_scheduler_lock and the target's
    // address_space lock.
    object = 6,
    // The scheduler's lock (process::, slice 5.4b/5.5): thread states, wait
    // queues, waitable object signals, pipe readiness summaries, schedule
    // cursor and per-CPU current/leaving/kicked state.
    scheduler = 7,
    // Per-process user address space lock (vm::VmSpace::lock, slice 5.5):
    // page tables, section views, anonymous regions, and cross-process
    // user memory copies.
    address_space = 8,
    // User-half TLB shootdown sequence, flush requests and deferred view/page
    // lists (vm::, slice 5.5b). Taken inside address_space by finish_shootdown
    // and release_mapped_pages, and standalone by reclaim_deferred_views.
    tlb = 9,
    // Block layer writeback queue, read cache and device registry (block::,
    // slice 5.6a). Never held across disk I/O or unlocked device waits; may
    // allocate from heap and log errors via console.
    block = 10,
    // uACPI's spinlocks (uacpi_kernel_create_spinlock), taken inside kernel.
    // uACPI logs through the console with them held.
    acpi = 11,
    // The console and its serial queue (console::), slice 5.3. It feeds the
    // system log with it held; framebuffer flushes run after releasing it.
    console = 12,
    // The system log (klog::), slice 5.3.
    klog = 13,
    // The kernel heap (heap::, operator new), slice 5.3. It takes pages from
    // the allocator below with it held.
    heap = 14,
    // The physical page allocator (memory::), a leaf (slice 5.3).
    physical_memory = 15,
    // CMOS RTC wall-clock cache and timezone rule state (rtc::, slice 5.6a).
    // Calls timer::monotonic_ns() with it held; never calls into VFS/storage.
    rtc = 16,
    // IOAPIC indexed register window (IOREGSEL/IOWIN in ioapic.cpp, slice
    // 5.7c). Leaf hardware lock guarding MMIO redirection updates and
    // level-triggered EOI fallback on IOAPICs without an EOI register.
    ioapic = 17,
    // The monotonic PM timer state (timer::monotonic_ns), the innermost leaf:
    // reached from klog, scheduler, rtc and unlocked clock syscalls.
    timer = 18,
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
        case Rank::gpu:
            return "gpu";
        case Rank::audio:
            return "audio";
        case Rank::input:
            return "input";
        case Rank::net:
            return "net";
        case Rank::handle_table:
            return "handle_table";
        case Rank::object:
            return "object";
        case Rank::scheduler:
            return "scheduler";
        case Rank::address_space:
            return "address_space";
        case Rank::tlb:
            return "tlb";
        case Rank::block:
            return "block";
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
        case Rank::rtc:
            return "rtc";
        case Rank::ioapic:
            return "ioapic";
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
