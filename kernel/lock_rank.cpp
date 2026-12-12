#include "kernel/lock_rank.hpp"

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/panic.hpp"

namespace lock_rank {
namespace {

// The ranks each core holds, by arch::cpu_index(). Only that core writes or
// reads its word, always with interrupts off (every lock is taken with IF=0),
// so nothing else can run on the core in between.
uint32_t g_held[arch::kMaxCpus] = {};

// Set once a violation is reported: the panic that follows must not find
// another one on its way down.
bool g_failed = false;

uint32_t* held_word() {
    const uint32_t index = arch::cpu_index();
    return index < arch::kMaxCpus ? &g_held[index] : nullptr;
}

} // namespace

void check_acquire(Rank rank) {
    if (__atomic_load_n(&g_failed, __ATOMIC_ACQUIRE)) {
        return;
    }
    const uint32_t* held = held_word();
    if (held == nullptr) {
        return;
    }
    const Rank blocking = conflict(*held, rank);
    if (blocking == Rank::count) {
        return;
    }
    __atomic_store_n(&g_failed, true, __ATOMIC_RELEASE);
    console::printf(
        "lock order: %s taken while holding %s on cpu %u\n",
        name(rank),
        name(blocking),
        static_cast<unsigned>(arch::cpu_index()));
    panic("lock order: a lock was taken out of rank order");
}

void note_held(Rank rank) {
    if (uint32_t* held = held_word()) {
        *held |= bit(rank);
    }
}

void note_released(Rank rank) {
    if (uint32_t* held = held_word()) {
        *held &= ~bit(rank);
    }
}

uint32_t held_here() {
    const uint32_t* held = held_word();
    return held != nullptr ? *held : 0;
}

} // namespace lock_rank
