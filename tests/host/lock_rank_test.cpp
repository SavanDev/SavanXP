/*
 * lock_rank_test.cpp -- the lock order rule (kernel/lock_rank.hpp).
 *
 * A core may take a lock only while every lock it holds has a lower rank.
 * conflict() is the whole rule; the kernel calls it on every acquisition and
 * panics on what it returns, so each case here is one a core can be in.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "kernel/lock_rank.hpp"

namespace {

using lock_rank::bit;
using lock_rank::conflict;
using lock_rank::is_held;
using lock_rank::Rank;

int g_failures = 0;

#define CHECK(condition)                                                    \
    do {                                                                    \
        if (!(condition)) {                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                   \
        }                                                                   \
    } while (0)

// The kernel lock comes first and the leaves after it.
static_assert(static_cast<uint32_t>(Rank::kernel) == 0, "the kernel lock is the lowest rank");
static_assert(conflict(0, Rank::kernel) == Rank::count, "the rule is constexpr");

void nothing_held_allows_every_rank() {
    CHECK(conflict(0, Rank::kernel) == Rank::count);
    CHECK(conflict(0, Rank::acpi) == Rank::count);
}

void a_higher_rank_inside_a_lower_one_is_allowed() {
    CHECK(conflict(bit(Rank::kernel), Rank::acpi) == Rank::count);
}

void a_lower_rank_inside_a_higher_one_is_refused() {
    CHECK(conflict(bit(Rank::acpi), Rank::kernel) == Rank::acpi);
    CHECK(conflict(bit(Rank::kernel) | bit(Rank::acpi), Rank::kernel) == Rank::acpi);
}

void the_same_rank_twice_is_refused() {
    // Two locks of one rank have no order between them, and the kernel lock
    // taken again on its own core would never come undone.
    CHECK(conflict(bit(Rank::kernel), Rank::kernel) == Rank::kernel);
    CHECK(conflict(bit(Rank::kernel) | bit(Rank::acpi), Rank::acpi) == Rank::acpi);
}

void the_highest_blocking_rank_is_named() {
    // Ranks above the ones defined today: what the report names is the top
    // one held, whichever rank is being taken.
    const uint32_t held = bit(Rank::kernel) | (1u << 20) | (1u << 24);
    CHECK(static_cast<uint32_t>(conflict(held, Rank::acpi)) == 24u);
    CHECK(static_cast<uint32_t>(conflict(1u << 31, Rank::kernel)) == 31u);
}

void every_rank_has_a_name() {
    for (uint32_t index = 0; index < static_cast<uint32_t>(Rank::count); ++index) {
        CHECK(std::strcmp(lock_rank::name(static_cast<Rank>(index)), "unknown") != 0);
    }
    CHECK(std::strcmp(lock_rank::name(Rank::kernel), "kernel") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::gpu), "gpu") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::audio), "audio") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::input), "input") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::net), "net") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::handle_table), "handle_table") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::object), "object") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::scheduler), "scheduler") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::address_space), "address_space") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::tlb), "tlb") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::block), "block") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::acpi), "acpi") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::rtc), "rtc") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::ioapic), "ioapic") == 0);
    CHECK(std::strcmp(lock_rank::name(Rank::timer), "timer") == 0);
    CHECK(conflict(bit(Rank::kernel), Rank::gpu) == Rank::count);
    CHECK(conflict(bit(Rank::gpu), Rank::audio) == Rank::count);
    CHECK(conflict(bit(Rank::gpu), Rank::input) == Rank::count);
    CHECK(conflict(bit(Rank::audio), Rank::address_space) == Rank::count);
    CHECK(conflict(bit(Rank::audio), Rank::console) == Rank::count);
    CHECK(conflict(bit(Rank::audio), Rank::gpu) == Rank::audio);
    CHECK(conflict(bit(Rank::input), Rank::scheduler) == Rank::count);
    CHECK(conflict(bit(Rank::input), Rank::address_space) == Rank::count);
    CHECK(conflict(bit(Rank::input), Rank::console) == Rank::count);
    CHECK(conflict(bit(Rank::input), Rank::gpu) == Rank::input);
    CHECK(conflict(bit(Rank::console), Rank::audio) == Rank::console);
    CHECK(conflict(bit(Rank::console), Rank::input) == Rank::console);
    CHECK(conflict(bit(Rank::net), Rank::address_space) == Rank::count);
    CHECK(conflict(bit(Rank::net), Rank::console) == Rank::count);
    CHECK(conflict(bit(Rank::net), Rank::kernel) == Rank::net);
    CHECK(conflict(bit(Rank::scheduler), Rank::net) == Rank::scheduler);
    CHECK(conflict(bit(Rank::console), Rank::net) == Rank::console);
    CHECK(conflict(bit(Rank::gpu), Rank::handle_table) == Rank::count);
    CHECK(conflict(bit(Rank::gpu), Rank::console) == Rank::count);
    CHECK(conflict(bit(Rank::gpu), Rank::kernel) == Rank::gpu);
    CHECK(conflict(bit(Rank::console), Rank::gpu) == Rank::console);
    CHECK(conflict(bit(Rank::handle_table), Rank::gpu) == Rank::handle_table);
    CHECK(conflict(bit(Rank::kernel), Rank::handle_table) == Rank::count);
    CHECK(conflict(bit(Rank::handle_table), Rank::object) == Rank::count);
    CHECK(conflict(bit(Rank::object), Rank::scheduler) == Rank::count);
    CHECK(conflict(bit(Rank::scheduler), Rank::address_space) == Rank::count);
    CHECK(conflict(bit(Rank::address_space), Rank::tlb) == Rank::count);
    CHECK(conflict(bit(Rank::tlb), Rank::block) == Rank::count);
    CHECK(conflict(bit(Rank::block), Rank::console) == Rank::count);
    CHECK(conflict(bit(Rank::block), Rank::heap) == Rank::count);
    CHECK(conflict(bit(Rank::block), Rank::tlb) == Rank::block);
    CHECK(conflict(bit(Rank::tlb), Rank::heap) == Rank::count);
    CHECK(conflict(bit(Rank::tlb), Rank::physical_memory) == Rank::count);
    CHECK(conflict(bit(Rank::tlb), Rank::address_space) == Rank::tlb);
    CHECK(conflict(bit(Rank::physical_memory), Rank::rtc) == Rank::count);
    CHECK(conflict(bit(Rank::rtc), Rank::ioapic) == Rank::count);
    CHECK(conflict(bit(Rank::ioapic), Rank::timer) == Rank::count);
    CHECK(conflict(bit(Rank::timer), Rank::ioapic) == Rank::timer);
    CHECK(conflict(bit(Rank::rtc), Rank::timer) == Rank::count);
    CHECK(conflict(bit(Rank::timer), Rank::rtc) == Rank::timer);
    CHECK(conflict(bit(Rank::address_space), Rank::physical_memory) == Rank::count);
    CHECK(conflict(bit(Rank::address_space), Rank::scheduler) == Rank::address_space);
    CHECK(conflict(bit(Rank::scheduler), Rank::object) == Rank::scheduler);
    CHECK(conflict(bit(Rank::object), Rank::handle_table) == Rank::object);
    CHECK(conflict(bit(Rank::scheduler), Rank::kernel) == Rank::scheduler);
    CHECK(conflict(bit(Rank::klog), Rank::timer) == Rank::count);
    CHECK(conflict(bit(Rank::timer), Rank::klog) == Rank::timer);
}

void held_check_matches_rank_bits() {
    const uint32_t held = bit(Rank::kernel) | bit(Rank::heap);
    CHECK(is_held(held, Rank::kernel));
    CHECK(is_held(held, Rank::heap));
    CHECK(!is_held(held, Rank::acpi));
    CHECK(!is_held(held, Rank::physical_memory));
    CHECK(!is_held(0, Rank::kernel));
}

} // namespace

int main() {
    nothing_held_allows_every_rank();
    a_higher_rank_inside_a_lower_one_is_allowed();
    a_lower_rank_inside_a_higher_one_is_refused();
    the_same_rank_twice_is_refused();
    the_highest_blocking_rank_is_named();
    every_rank_has_a_name();
    held_check_matches_rank_bits();
    if (g_failures != 0) {
        std::printf("lock-rank-test: %d failures\n", g_failures);
        return 1;
    }
    std::printf("lock-rank-test: ok\n");
    return 0;
}
