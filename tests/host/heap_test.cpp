// Host tests for the kernel heap (kernel/heap.cpp) over kernel/physical_memory.cpp:
// alignment, leading/trailing splits, bidirectional coalescing, arena growth and
// zero-leak release, overflow/OOM refusals, and panic on double/invalid free.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
// Avoid <unistd.h>/<sys/wait.h>: POSIX ::sync() conflicts with SavanXP's namespace sync.
extern "C" {
int fork(void);
int waitpid(int pid, int* status, int options);
void _exit(int status) __attribute__((__noreturn__));
}

#include "boot/boot_info.hpp"
#include "kernel/heap.hpp"
#include "kernel/panic.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/spinlock.hpp"

namespace {
bool g_expect_panic = false;
int g_checks = 0;

void check(bool ok, const char* why) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "heap-test: FAIL %s\n", why);
        std::exit(1);
    }
}
} // namespace

namespace arch {
bool g_lock_spin_pause = false;
uint64_t save_and_disable_interrupts() { return 0; }
void restore_interrupts(uint64_t) {}
} // namespace arch

namespace lock_rank {
void check_acquire(Rank) {}
void note_held(Rank) {}
void note_released(Rank) {}
void report_unheld(Rank, const char*) {
    std::fprintf(stderr, "heap-test: FAIL lock not held\n");
    std::exit(1);
}
void assert_held(Rank, const char*) {}
} // namespace lock_rank

[[noreturn]] void panic(const char* message) {
    if (g_expect_panic && message != nullptr && std::strcmp(message, "heap: invalid free") == 0) {
        _exit(42);
    }
    std::fprintf(stderr, "heap-test: unexpected panic: %s\n", message ? message : "(null)");
    _exit(99);
}

namespace {

bool run_expecting_panic(void (*fn)()) {
    std::fflush(nullptr);
    int pid = fork();
    check(pid >= 0, "fork for panic check");
    if (pid == 0) {
        g_expect_panic = true;
        fn();
        _exit(1);
    }
    int status = 0;
    check(waitpid(pid, &status, 0) == pid, "waitpid for panic check");
    return (status & 0x7f) == 0 && ((status >> 8) & 0xff) == 42;
}

void* g_panic_target = nullptr;

void trigger_double_free() {
    heap::free(g_panic_target);
}

void trigger_misaligned_free() {
    heap::free(static_cast<uint8_t*>(g_panic_target) + 1);
}

void trigger_corrupted_magic_free() {
    auto* bytes = static_cast<uint8_t*>(g_panic_target);
    bytes[-16] ^= 0xff;
    heap::free(g_panic_target);
}

void test_basics_and_alignment() {
    check(heap::ready(), "heap ready after initialize");
    const uint64_t initial_total = heap::total_bytes();
    const uint64_t initial_free = heap::free_bytes();
    check(initial_total > 0 && initial_free == initial_total && heap::used_bytes() == 0,
          "initial arena empty and accounting consistent");

    check(heap::allocate(0) == nullptr, "allocate(0) returns nullptr");
    heap::free(nullptr);
    check(heap::used_bytes() == 0, "free(nullptr) is a no-op");

    // Non-power-of-two and sub-16 alignments normalize to 16 bytes.
    void* p1 = heap::allocate(13, 3);
    void* p2 = heap::allocate(29, 8);
    void* p3 = heap::allocate(100, 1);
    check(p1 && p2 && p3, "basic allocations succeed");
    check((reinterpret_cast<uintptr_t>(p1) % 16) == 0, "sub-16 non-pow2 aligned to 16");
    check((reinterpret_cast<uintptr_t>(p2) % 16) == 0, "8-byte alignment normalized to 16");
    check((reinterpret_cast<uintptr_t>(p3) % 16) == 0, "1-byte alignment normalized to 16");
    std::memset(p1, 0x11, 13);
    std::memset(p2, 0x22, 29);
    std::memset(p3, 0x33, 100);
    check(static_cast<uint8_t*>(p1)[0] == 0x11 && static_cast<uint8_t*>(p1)[12] == 0x11, "p1 intact");
    check(static_cast<uint8_t*>(p2)[0] == 0x22 && static_cast<uint8_t*>(p2)[28] == 0x22, "p2 intact");
    check(static_cast<uint8_t*>(p3)[0] == 0x33 && static_cast<uint8_t*>(p3)[99] == 0x33, "p3 intact");
    check(heap::used_bytes() + heap::free_bytes() == heap::total_bytes(), "accounting adds up while allocated");
    heap::free(p2);
    heap::free(p1);
    heap::free(p3);
    check(heap::used_bytes() == 0 && heap::free_bytes() == initial_total,
          "all basic allocations coalesced back");

    const size_t alignments[] = {32, 64, 256, 4096, 8192};
    void* aligned_ptrs[5] = {};
    for (size_t i = 0; i < 5; ++i) {
        aligned_ptrs[i] = heap::allocate(64 + i * 17, alignments[i]);
        check(aligned_ptrs[i] != nullptr, "aligned allocation succeeds");
        check((reinterpret_cast<uintptr_t>(aligned_ptrs[i]) % alignments[i]) == 0,
              "aligned allocation respects alignment");
        std::memset(aligned_ptrs[i], static_cast<int>(0x40 + i), 64 + i * 17);
    }
    for (size_t i = 0; i < 5; ++i) {
        check(static_cast<uint8_t*>(aligned_ptrs[i])[0] == static_cast<uint8_t>(0x40 + i),
              "aligned payload intact");
        heap::free(aligned_ptrs[i]);
    }
    check(heap::used_bytes() == 0 && heap::free_bytes() == initial_total,
          "leading and trailing splits coalesce back to initial size");
}

void test_bidirectional_coalescing_and_arenas() {
    const uint64_t pages_after_init = memory::free_page_count();
    const uint64_t initial_total = heap::total_bytes();

    // Allocate A, B, C; free A, free C, then free B to exercise both merges.
    void* a = heap::allocate(4096);
    void* b = heap::allocate(4096);
    void* c = heap::allocate(4096);
    check(a && b && c, "coalesce setup allocations");
    heap::free(a);
    heap::free(c);
    heap::free(b);
    check(heap::used_bytes() == 0 && heap::free_bytes() == initial_total,
          "bidirectional coalescing restores full free bytes");
    void* big = heap::allocate(3 * 4096);
    check(big != nullptr, "merged block serves combined allocation");
    check(memory::free_page_count() == pages_after_init,
          "merged allocation stays in initial arena without new pages");
    heap::free(big);

    // Force multiple extra arenas, then free them all and verify zero leaked pages.
    void* huge1 = heap::allocate(128 * 1024);
    void* huge2 = heap::allocate(256 * 1024);
    void* huge3 = heap::allocate(512 * 1024, 4096);
    check(huge1 && huge2 && huge3, "multi-arena allocations succeed");
    check(memory::free_page_count() < pages_after_init, "extra arenas consumed physical pages");
    std::memset(huge1, 0xaa, 128 * 1024);
    std::memset(huge2, 0xbb, 256 * 1024);
    std::memset(huge3, 0xcc, 512 * 1024);
    heap::free(huge2);
    heap::free(huge1);
    heap::free(huge3);
    check(heap::used_bytes() == 0, "used_bytes is zero after freeing multi-arena blocks");
    check(memory::free_page_count() == pages_after_init,
          "all extra arenas released back to physical_memory with zero leaked pages");
}

void test_overflow_and_oom() {
    void* sentinel = heap::allocate(128);
    check(sentinel != nullptr, "sentinel allocation succeeds");
    std::memset(sentinel, 0x5a, 128);

    const uint64_t pages_before = memory::free_page_count();
    check(heap::allocate(SIZE_MAX) == nullptr, "SIZE_MAX refused");
    check(heap::allocate(SIZE_MAX - 8) == nullptr, "SIZE_MAX - 8 refused");
    check(heap::allocate(size_t(1) << 60, 4096) == nullptr, "1<<60 size refused");
    check(heap::allocate(64, size_t(1) << 62) == nullptr, "1<<62 alignment refused");
    check(heap::allocate(64, size_t(1) << 31) == nullptr, "1<<31 alignment refused");
    check(heap::allocate(64 * 1024 * 1024) == nullptr, "allocation larger than RAM returns nullptr");
    check(memory::free_page_count() == pages_before, "refused allocations leak no physical pages");
    for (size_t i = 0; i < 128; ++i) {
        check(static_cast<uint8_t*>(sentinel)[i] == 0x5a, "sentinel intact after overflow/OOM refusals");
    }
    heap::free(sentinel);
    check(heap::used_bytes() == 0, "sentinel freed cleanly");
}

void test_invalid_frees() {
    void* p = heap::allocate(64);
    check(p != nullptr, "invalid-free fixture allocated");
    g_panic_target = p;
    check(run_expecting_panic(trigger_misaligned_free), "misaligned free panics");
    check(run_expecting_panic(trigger_corrupted_magic_free), "corrupted magic free panics");
    heap::free(p);
    check(run_expecting_panic(trigger_double_free), "double free panics");
}

} // namespace

int main() {
    constexpr uint64_t kPages = 512; // 2 MiB host backing buffer
    constexpr uint64_t kBase = 0x10000000;
    void* ram = std::aligned_alloc(memory::kPageSize, kPages * memory::kPageSize);
    check(ram != nullptr, "host RAM buffer allocated");

    boot::MemoryRegion map[1] = {{kBase, kPages * memory::kPageSize, boot::MemoryRegionType::usable}};
    boot::BootInfo info = {};
    info.hhdm_offset = reinterpret_cast<uint64_t>(ram) - kBase;
    info.memory_map = map;
    info.memory_map_entries = 1;
    memory::initialize(info);
    check(memory::ready(), "physical memory ready");

    heap::initialize();
    test_basics_and_alignment();
    test_bidirectional_coalescing_and_arenas();
    test_overflow_and_oom();
    test_invalid_frees();

    std::free(ram);
    std::printf("heap-test: PASS (%d checks)\n", g_checks);
    return 0;
}
