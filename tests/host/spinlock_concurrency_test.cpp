/*
 * spinlock_concurrency_test.cpp -- multi-threaded host stress test for
 * sync::SpinLock, lock_rank, kernel/physical_memory.cpp and kernel/klog.cpp.
 *
 * Compiled with -fsanitize=thread (TSan) when the host toolchain supports it,
 * exercising real multi-core contention and memory ordering on the kernel's
 * leaf locks and ticket spinlock implementation.
 */

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "boot/boot_info.hpp"
#include "kernel/fs_volume_lock.hpp"
#include "kernel/klog.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/smp.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/timer.hpp"

namespace {

thread_local uint32_t tl_cpu_index = 0;
thread_local uint32_t tl_held_ranks = 0;
std::atomic<uint64_t> g_monotonic_ns{1000};
std::atomic<int> g_failures{0};

void fail(const char* why) {
    g_failures.fetch_add(1, std::memory_order_relaxed);
    std::fprintf(stderr, "spinlock-concurrency-test: FAIL %s (cpu %u)\n", why, tl_cpu_index);
    std::exit(1);
}

void check(bool condition, const char* why) {
    if (!condition) {
        fail(why);
    }
}

} // namespace

namespace arch {

bool g_lock_spin_pause = true;

uint32_t cpu_index() {
    return tl_cpu_index;
}

uint64_t save_and_disable_interrupts() {
    return 0;
}

void restore_interrupts(uint64_t) {}

} // namespace arch

namespace smp {

bool stopping() {
    return false;
}

} // namespace smp

namespace timer {

uint64_t monotonic_ns() {
    return g_monotonic_ns.fetch_add(100, std::memory_order_relaxed);
}

} // namespace timer

namespace lock_rank {

void check_acquire(Rank rank) {
    if (conflict(tl_held_ranks, rank) != Rank::count) {
        fail("lock order violated");
    }
}

void note_held(Rank rank) {
    tl_held_ranks |= bit(rank);
}

void note_released(Rank rank) {
    tl_held_ranks &= ~bit(rank);
}

uint32_t held_here() {
    return tl_held_ranks;
}

bool is_held_here(Rank rank) {
    return is_held(tl_held_ranks, rank);
}

void report_unheld(Rank, const char* where) {
    fail(where != nullptr ? where : "lock ownership violated");
}

void assert_held(Rank rank, const char* where) {
    if (!is_held_here(rank)) {
        report_unheld(rank, where);
    }
}

} // namespace lock_rank

namespace {

constexpr uint32_t kThreads = 6;

void test_ticket_spinlock_and_nested_ranks() {
    sync::SpinLock outer{lock_rank::Rank::heap};
    sync::SpinLock inner{lock_rank::Rank::physical_memory};
    uint64_t shared_a = 0;
    uint64_t shared_b = 0;
    constexpr uint32_t kIterations = 8000;
    std::atomic<uint32_t> ready{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t cpu = 0; cpu < kThreads; ++cpu) {
        workers.emplace_back([&, cpu]() {
            tl_cpu_index = cpu;
            tl_held_ranks = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0; i < kIterations; ++i) {
                sync::ScopedInterruptsOffLock outer_guard(outer);
                sync::assert_held(outer, "test_outer");
                ++shared_a;
                {
                    sync::ScopedInterruptsOffLock inner_guard(inner);
                    sync::assert_held(outer, "test_outer_nested");
                    sync::assert_held(inner, "test_inner");
                    shared_b += 2;
                }
            }
            check(tl_held_ranks == 0, "ranks cleared after nested release");
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    check(shared_a == static_cast<uint64_t>(kThreads) * kIterations, "outer lock mutual exclusion");
    check(shared_b == static_cast<uint64_t>(kThreads) * kIterations * 2u, "inner lock mutual exclusion");
}

void test_physical_memory_concurrent() {
    constexpr uint64_t kPages = 4096;
    constexpr uint64_t kBase = 0x10000000;
    void* ram = std::aligned_alloc(memory::kPageSize, kPages * memory::kPageSize);
    check(ram != nullptr, "pmm host buffer");

    boot::MemoryRegion map[1] = {{kBase, kPages * memory::kPageSize, boot::MemoryRegionType::usable}};
    boot::BootInfo info = {};
    info.hhdm_offset = reinterpret_cast<uint64_t>(ram) - kBase;
    info.memory_map = map;
    info.memory_map_entries = 1;
    tl_cpu_index = 0;
    tl_held_ranks = 0;
    memory::initialize(info);
    check(memory::ready() && memory::free_page_count() == kPages, "pmm initialized");

    // Atomic ownership bitmap: 0 = free, 1 = owned by one thread.
    // A double allocation fails immediately even without TSan.
    std::vector<std::atomic<uint8_t>> page_in_use(kPages);
    for (auto& slot : page_in_use) {
        slot.store(0, std::memory_order_relaxed);
    }

    constexpr uint32_t kRounds = 1500;
    constexpr size_t kBatch = 8;
    std::atomic<uint32_t> ready{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t cpu = 0; cpu < kThreads; ++cpu) {
        workers.emplace_back([&, cpu]() {
            tl_cpu_index = cpu;
            tl_held_ranks = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }

            std::vector<memory::PageAllocation> held;
            held.reserve(kBatch);
            for (uint32_t round = 0; round < kRounds; ++round) {
                const uint64_t want = ((round + cpu) % 7 == 0) ? 4 : 1;
                for (size_t b = 0; b < kBatch; ++b) {
                    memory::PageAllocation alloc = {};
                    const bool ok = want == 1
                        ? memory::allocate_page(alloc)
                        : memory::allocate_contiguous_pages(want, alloc);
                    if (!ok) {
                        continue;
                    }
                    check(alloc.physical_address >= kBase, "page below base");
                    const uint64_t first = (alloc.physical_address - kBase) / memory::kPageSize;
                    check(first + alloc.page_count <= kPages, "page above end");
                    for (uint64_t p = 0; p < alloc.page_count; ++p) {
                        const uint8_t prev = page_in_use[first + p].exchange(1, std::memory_order_acq_rel);
                        check(prev == 0, "physical page handed out twice");
                        // Touch the page payload while owned to verify no concurrent overwrite under TSan.
                        uint64_t* words = reinterpret_cast<uint64_t*>(
                            static_cast<uint8_t*>(alloc.virtual_address) + p * memory::kPageSize);
                        words[0] = (static_cast<uint64_t>(cpu) << 32) | round;
                    }
                    held.push_back(alloc);
                }

                if ((round % 16) == 0) {
                    const uint64_t free_now = memory::free_page_count();
                    check(free_now <= kPages, "free_page_count within bounds");
                }

                // Free in alternating order to create fragmentation and exercise merging + spill.
                for (size_t idx = 0; idx < held.size(); idx += 2) {
                    const auto& alloc = held[idx];
                    const uint64_t first = (alloc.physical_address - kBase) / memory::kPageSize;
                    for (uint64_t p = 0; p < alloc.page_count; ++p) {
                        const uint8_t prev = page_in_use[first + p].exchange(0, std::memory_order_acq_rel);
                        check(prev == 1, "page released without ownership");
                    }
                    check(memory::free_allocation(alloc), "free_allocation even");
                }
                for (size_t idx = 1; idx < held.size(); idx += 2) {
                    const auto& alloc = held[idx];
                    const uint64_t first = (alloc.physical_address - kBase) / memory::kPageSize;
                    for (uint64_t p = 0; p < alloc.page_count; ++p) {
                        const uint8_t prev = page_in_use[first + p].exchange(0, std::memory_order_acq_rel);
                        check(prev == 1, "page released without ownership");
                    }
                    check(memory::free_allocation(alloc), "free_allocation odd");
                }
                held.clear();
            }
            check(tl_held_ranks == 0, "pmm ranks cleared");
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    tl_cpu_index = 0;
    check(memory::free_page_count() == kPages, "all pages returned after concurrent stress");
    std::free(ram);
}

void test_klog_concurrent() {
    constexpr uint32_t kWriterThreads = 4;
    constexpr uint32_t kReaderThreads = 2;
    constexpr uint32_t kLinesPerWriter = 600;
    std::atomic<uint32_t> ready{0};
    std::atomic<uint32_t> writers_done{0};
    std::atomic<uint64_t> total_read{0};

    std::vector<std::thread> workers;
    workers.reserve(kWriterThreads + kReaderThreads);

    for (uint32_t w = 0; w < kWriterThreads; ++w) {
        workers.emplace_back([&, w]() {
            tl_cpu_index = w;
            tl_held_ranks = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kWriterThreads + kReaderThreads) {
                std::this_thread::yield();
            }
            char line[64];
            for (uint32_t i = 0; i < kLinesPerWriter; ++i) {
                const int len = std::snprintf(line, sizeof(line), "cpu%u line %u\n", w, i);
                check(len > 0, "snprintf");
                klog::write(line, static_cast<size_t>(len));
            }
            writers_done.fetch_add(1, std::memory_order_release);
            check(tl_held_ranks == 0, "klog writer ranks cleared");
        });
    }

    for (uint32_t r = 0; r < kReaderThreads; ++r) {
        workers.emplace_back([&, r]() {
            tl_cpu_index = kWriterThreads + r;
            tl_held_ranks = 0;
            cred::Credentials sys = {};
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kWriterThreads + kReaderThreads) {
                std::this_thread::yield();
            }
            uint64_t seq = 1;
            uint64_t seen = 0;
            while (writers_done.load(std::memory_order_acquire) < kWriterThreads) {
                sxn_log_record rec = {};
                if (klog::next(sys, seq, rec)) {
                    check(rec.sequence >= seq, "klog sequence monotonic");
                    seq = rec.sequence + 1;
                    ++seen;
                } else {
                    std::this_thread::yield();
                }
            }
            // Drain remaining lines.
            sxn_log_record rec = {};
            while (klog::next(sys, seq, rec)) {
                check(rec.sequence >= seq, "klog drain sequence monotonic");
                seq = rec.sequence + 1;
                ++seen;
            }
            total_read.fetch_add(seen, std::memory_order_relaxed);
            check(tl_held_ranks == 0, "klog reader ranks cleared");
        });
    }

    for (auto& worker : workers) {
        worker.join();
    }
    check(total_read.load(std::memory_order_relaxed) > 0, "klog readers observed records");
}

// Slice 5.5/5.5b hierarchy: handle_table -> object -> scheduler ->
// address_space -> tlb in strict rank order, while other threads take shorter
// suffixes of the chain (object -> scheduler, scheduler -> address_space,
// address_space -> tlb, and tlb alone as reclaim_deferred_views does).
// Each lock guards one counter; the totals prove mutual exclusion, and the
// rank hooks fail the test on any out-of-order acquisition.
void test_object_lock_hierarchy() {
    sync::SpinLock handles{lock_rank::Rank::handle_table};
    sync::SpinLock object{lock_rank::Rank::object};
    sync::SpinLock scheduler{lock_rank::Rank::scheduler};
    sync::SpinLock space{lock_rank::Rank::address_space};
    sync::SpinLock tlb{lock_rank::Rank::tlb};
    uint64_t handle_count = 0;
    uint64_t object_count = 0;
    uint64_t scheduler_count = 0;
    uint64_t space_count = 0;
    uint64_t tlb_count = 0;
    std::atomic<uint32_t> refcount{1};
    constexpr uint32_t kIterations = 6000;
    std::atomic<uint32_t> ready{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t cpu = 0; cpu < kThreads; ++cpu) {
        workers.emplace_back([&, cpu]() {
            tl_cpu_index = cpu;
            tl_held_ranks = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0; i < kIterations; ++i) {
                switch ((cpu + i) % 5u) {
                    case 0: {
                        sync::ScopedInterruptsOffLock h(handles);
                        ++handle_count;
                        refcount.fetch_add(1, std::memory_order_relaxed);
                        sync::ScopedInterruptsOffLock o(object);
                        ++object_count;
                        sync::ScopedInterruptsOffLock s(scheduler);
                        ++scheduler_count;
                        sync::ScopedInterruptsOffLock a(space);
                        ++space_count;
                        sync::ScopedInterruptsOffLock t(tlb);
                        ++tlb_count;
                        break;
                    }
                    case 1: {
                        sync::ScopedInterruptsOffLock o(object);
                        ++object_count;
                        sync::ScopedInterruptsOffLock s(scheduler);
                        ++scheduler_count;
                        break;
                    }
                    case 2: {
                        sync::ScopedInterruptsOffLock s(scheduler);
                        ++scheduler_count;
                        sync::ScopedInterruptsOffLock a(space);
                        ++space_count;
                        break;
                    }
                    case 3: {
                        sync::ScopedInterruptsOffLock a(space);
                        ++space_count;
                        sync::ScopedInterruptsOffLock t(tlb);
                        ++tlb_count;
                        break;
                    }
                    default: {
                        sync::ScopedInterruptsOffLock t(tlb);
                        ++tlb_count;
                        // The last reference is dropped outside every lock,
                        // as reclaim_deferred_views releases sections after unlocking.
                        break;
                    }
                }
                if ((cpu + i) % 5u == 0u) {
                    const uint32_t before = refcount.fetch_sub(1, std::memory_order_acq_rel);
                    check(before > 1u, "refcount never drops the creator reference");
                }
            }
            check(tl_held_ranks == 0, "hierarchy ranks cleared");
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    const uint64_t per_kind = static_cast<uint64_t>(kThreads) * kIterations / 5u;
    check(handle_count == per_kind, "handle_table lock mutual exclusion");
    check(object_count == per_kind * 2u, "object lock mutual exclusion");
    check(scheduler_count == per_kind * 3u, "scheduler lock mutual exclusion");
    check(space_count == per_kind * 3u, "address_space lock mutual exclusion");
    check(tlb_count == per_kind * 3u, "tlb lock mutual exclusion");
    check(refcount.load(std::memory_order_relaxed) == 1u, "refcount balanced");
}

void test_storage_and_rtc_ranks() {
    sync::SpinLock block_lock{lock_rank::Rank::block};
    sync::SpinLock heap_lock{lock_rank::Rank::heap};
    sync::SpinLock rtc_lock{lock_rank::Rank::rtc};
    sync::SpinLock timer_lock{lock_rank::Rank::timer};
    uint64_t block_count = 0;
    uint64_t rtc_count = 0;
    constexpr uint32_t kIterations = 4000;
    std::atomic<uint32_t> ready{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t cpu = 0; cpu < kThreads; ++cpu) {
        workers.emplace_back([&, cpu]() {
            tl_cpu_index = cpu;
            tl_held_ranks = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0; i < kIterations; ++i) {
                if (((cpu + i) & 1u) == 0u) {
                    sync::ScopedInterruptsOffLock b(block_lock);
                    sync::ScopedInterruptsOffLock h(heap_lock);
                    ++block_count;
                } else {
                    sync::ScopedInterruptsOffLock r(rtc_lock);
                    sync::ScopedInterruptsOffLock t(timer_lock);
                    ++rtc_count;
                }
            }
            check(tl_held_ranks == 0, "storage/rtc ranks cleared");
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    const uint64_t half = (static_cast<uint64_t>(kThreads) * kIterations) / 2u;
    check(block_count == half, "block lock mutual exclusion");
    check(rtc_count == half, "rtc lock mutual exclusion");
}

void test_gpu_rank_and_try_acquire() {
    sync::SpinLock gpu_lock{lock_rank::Rank::gpu};
    sync::SpinLock handle_lock{lock_rank::Rank::handle_table};
    sync::SpinLock console_lock{lock_rank::Rank::console};
    uint64_t acquired_count = 0;
    uint64_t try_success = 0;
    uint64_t try_busy = 0;
    constexpr uint32_t kIterations = 4000;
    std::atomic<uint32_t> ready{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t cpu = 0; cpu < kThreads; ++cpu) {
        workers.emplace_back([&, cpu]() {
            tl_cpu_index = cpu;
            tl_held_ranks = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0; i < kIterations; ++i) {
                if ((cpu & 1u) == 0u) {
                    sync::ScopedInterruptsOffLock g(gpu_lock);
                    {
                        sync::ScopedInterruptsOffLock h(handle_lock);
                        ++acquired_count;
                    }
                    {
                        sync::ScopedInterruptsOffLock c(console_lock);
                        ++acquired_count;
                    }
                } else {
                    if (sync::try_acquire(gpu_lock)) {
                        ++try_success;
                        sync::release(gpu_lock);
                    } else {
                        __atomic_fetch_add(&try_busy, 1u, __ATOMIC_RELAXED);
                    }
                }
            }
            check(tl_held_ranks == 0, "gpu ranks cleared");
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    const uint64_t expected_even = (static_cast<uint64_t>(kThreads / 2u) * kIterations) * 2u;
    const uint64_t expected_odd = static_cast<uint64_t>(kThreads - (kThreads / 2u)) * kIterations;
    check(acquired_count == expected_even, "gpu lock mutual exclusion");
    check(try_success + try_busy == expected_odd, "try_acquire accounting");
}

void test_audio_and_input_ranks() {
    sync::SpinLock gpu_lock{lock_rank::Rank::gpu};
    sync::SpinLock audio_lock{lock_rank::Rank::audio};
    sync::SpinLock input_lock{lock_rank::Rank::input};
    sync::SpinLock sched_lock{lock_rank::Rank::scheduler};
    sync::SpinLock space_lock{lock_rank::Rank::address_space};
    uint64_t audio_ops = 0;
    uint64_t input_ops = 0;
    uint64_t try_audio_ok = 0;
    uint64_t try_audio_busy = 0;
    uint64_t try_input_ok = 0;
    uint64_t try_input_busy = 0;
    constexpr uint32_t kIterations = 3000;
    std::atomic<uint32_t> ready{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t cpu = 0; cpu < kThreads; ++cpu) {
        workers.emplace_back([&, cpu]() {
            tl_cpu_index = cpu;
            tl_held_ranks = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0; i < kIterations; ++i) {
                switch (cpu % 3u) {
                    case 0u: {
                        sync::ScopedInterruptsOffLock a(audio_lock);
                        sync::ScopedInterruptsOffLock sp(space_lock);
                        ++audio_ops;
                        break;
                    }
                    case 1u: {
                        if ((i & 7u) == 0u) {
                            sync::ScopedInterruptsOffLock g(gpu_lock);
                            sync::ScopedInterruptsOffLock in(input_lock);
                            ++input_ops;
                        } else {
                            sync::ScopedInterruptsOffLock in(input_lock);
                            sync::ScopedInterruptsOffLock sc(sched_lock);
                            sync::ScopedInterruptsOffLock sp(space_lock);
                            ++input_ops;
                        }
                        break;
                    }
                    default: {
                        if (sync::try_acquire(audio_lock)) {
                            ++try_audio_ok;
                            sync::release(audio_lock);
                        } else {
                            __atomic_fetch_add(&try_audio_busy, 1u, __ATOMIC_RELAXED);
                        }
                        if (sync::try_acquire(input_lock)) {
                            ++try_input_ok;
                            sync::release(input_lock);
                        } else {
                            __atomic_fetch_add(&try_input_busy, 1u, __ATOMIC_RELAXED);
                        }
                        break;
                    }
                }
            }
            check(tl_held_ranks == 0, "audio/input ranks cleared");
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    uint32_t c0 = 0, c1 = 0, c2 = 0;
    for (uint32_t cpu = 0; cpu < kThreads; ++cpu) {
        if (cpu % 3u == 0u) ++c0;
        else if (cpu % 3u == 1u) ++c1;
        else ++c2;
    }
    check(audio_ops == static_cast<uint64_t>(c0) * kIterations, "audio lock mutual exclusion");
    check(input_ops == static_cast<uint64_t>(c1) * kIterations, "input lock mutual exclusion");
    check(try_audio_ok + try_audio_busy == static_cast<uint64_t>(c2) * kIterations, "audio try_acquire accounting");
    check(try_input_ok + try_input_busy == static_cast<uint64_t>(c2) * kIterations, "input try_acquire accounting");
}

void test_net_rank_and_try_acquire() {
    sync::SpinLock net_lock{lock_rank::Rank::net};
    sync::SpinLock space_lock{lock_rank::Rank::address_space};
    sync::SpinLock console_lock{lock_rank::Rank::console};
    uint64_t net_ops = 0;
    uint64_t try_net_ok = 0;
    uint64_t try_net_busy = 0;
    constexpr uint32_t kIterations = 3000;
    std::atomic<uint32_t> ready{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t cpu = 0; cpu < kThreads; ++cpu) {
        workers.emplace_back([&, cpu]() {
            tl_cpu_index = cpu;
            tl_held_ranks = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0; i < kIterations; ++i) {
                if ((cpu & 1u) == 0u) {
                    sync::ScopedInterruptsOffLock n(net_lock);
                    {
                        sync::ScopedInterruptsOffLock sp(space_lock);
                        ++net_ops;
                    }
                    {
                        sync::ScopedInterruptsOffLock c(console_lock);
                        ++net_ops;
                    }
                } else {
                    if (sync::try_acquire(net_lock)) {
                        ++try_net_ok;
                        sync::release(net_lock);
                    } else {
                        __atomic_fetch_add(&try_net_busy, 1u, __ATOMIC_RELAXED);
                    }
                }
            }
            check(tl_held_ranks == 0, "net ranks cleared");
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    const uint64_t expected_even = (static_cast<uint64_t>(kThreads / 2u) * kIterations) * 2u;
    const uint64_t expected_odd = static_cast<uint64_t>(kThreads - (kThreads / 2u)) * kIterations;
    check(net_ops == expected_even, "net lock mutual exclusion");
    check(try_net_ok + try_net_busy == expected_odd, "net try_acquire accounting");
}

void test_fs_volume_gate_parallel_and_contended() {
    fs::VolumeGate vol_a;
    fs::VolumeGate vol_b;
    uint64_t count_a = 0;
    uint64_t count_b = 0;
    constexpr uint32_t kIterations = 4000;
    std::atomic<uint32_t> ready{0};

    // Part 1: distinct volumes run in parallel (barrier inside both gates
    // would deadlock if they shared a single lock).
    {
        std::atomic<uint32_t> both_inside{0};
        std::thread t1([&]() {
            fs::ScopedVolumeGate g(vol_a);
            both_inside.fetch_add(1, std::memory_order_acq_rel);
            while (both_inside.load(std::memory_order_acquire) < 2u) {
                std::this_thread::yield();
            }
            ++count_a;
        });
        std::thread t2([&]() {
            fs::ScopedVolumeGate g(vol_b);
            both_inside.fetch_add(1, std::memory_order_acq_rel);
            while (both_inside.load(std::memory_order_acquire) < 2u) {
                std::this_thread::yield();
            }
            ++count_b;
        });
        t1.join();
        t2.join();
        check(count_a == 1u && count_b == 1u, "distinct volume gates run concurrently");
        check(!vol_a.is_held() && !vol_b.is_held(), "volume gates released after parallel run");
    }

    // Part 2: all threads contend on two volume gates (even -> A, odd -> B,
    // plus cross-volume try_acquire) verifying mutual exclusion under TSan.
    count_a = 0;
    count_b = 0;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t cpu = 0; cpu < kThreads; ++cpu) {
        workers.emplace_back([&, cpu]() {
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < kThreads) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0; i < kIterations; ++i) {
                if ((cpu & 1u) == 0u) {
                    fs::ScopedVolumeGate g(vol_a);
                    ++count_a;
                } else {
                    fs::ScopedVolumeGate g(vol_b);
                    ++count_b;
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    const uint64_t expected_a = static_cast<uint64_t>(kThreads / 2u) * kIterations;
    const uint64_t expected_b = static_cast<uint64_t>(kThreads - (kThreads / 2u)) * kIterations;
    check(count_a == expected_a, "volume gate A mutual exclusion");
    check(count_b == expected_b, "volume gate B mutual exclusion");
    check(vol_a.acquisitions == expected_a + 1u, "volume gate A acquisition count");
    check(vol_b.acquisitions == expected_b + 1u, "volume gate B acquisition count");
}

} // namespace

int main() {
    test_ticket_spinlock_and_nested_ranks();
    test_physical_memory_concurrent();
    test_klog_concurrent();
    test_object_lock_hierarchy();
    test_storage_and_rtc_ranks();
    test_gpu_rank_and_try_acquire();
    test_audio_and_input_ranks();
    test_net_rank_and_try_acquire();
    test_fs_volume_gate_parallel_and_contended();
    if (g_failures.load(std::memory_order_relaxed) != 0) {
        return 1;
    }
    std::puts("spinlock-concurrency-test: PASS");
    return 0;
}
