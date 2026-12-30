#pragma once

#include <stdint.h>

#include "arch/cpu.hpp"
#include "kernel/lock_rank.hpp"

/* Ticket spinlock.
 *
 * Each core that wants the lock takes a number (`next_ticket`) and spins until
 * `now_serving` reaches it. It is FIFO: with one big lock for the whole
 * kernel, a test-and-set spinlock would let the core that just released it
 * take it again before the one waiting, and a core could spin indefinitely
 * while the others pass it between them.
 *
 * It neither saves nor restores IF: whoever takes it already has interrupts
 * off, because every entry to the kernel is an interrupt gate. Taking it with
 * IF=1 is a bug, not a case to tolerate -- an interrupt on the same core that
 * wants the same lock would spin forever.
 *
 * It is not recursive. `owner` exists so a core can ask "do I hold it?" and so
 * re-entry is detected instead of hanging in silence.
 *
 * Every lock names its rank when it is made (kernel/lock_rank.hpp), and
 * acquire() checks the order before it spins.
 */
namespace sync {

constexpr uint32_t kNoOwner = 0xffffffffu;

// The fields are touched only through the __atomic_* builtins, which already
// force the real read and write in memory: `volatile` is not needed, and with
// it the type would stop being literal and could not be initialized at
// compile time.
struct SpinLock {
    constexpr explicit SpinLock(lock_rank::Rank lock_rank) : rank(lock_rank) {}

    uint32_t next_ticket = 0;
    uint32_t now_serving = 0;
    // Index of the core that holds it (arch::cpu_index()), or kNoOwner. Only
    // the holder writes it, so the only core that can read its own index here
    // is the owner: the unlocked read is valid to ask "do I hold it?", and
    // only for that.
    uint32_t owner = kNoOwner;
    lock_rank::Rank rank;
};

inline bool held_by_this_cpu(const SpinLock& lock) {
    return __atomic_load_n(&lock.owner, __ATOMIC_ACQUIRE) == arch::cpu_index();
}

// Panics if `lock` is not held by this core (both its own owner word and the
// core-local rank mask). Used inside lock-protected helpers so a caller that
// drops the BKL without taking the subsystem lock fails loudly even with zero
// contention.
inline void assert_held(const SpinLock& lock, const char* where = nullptr) {
    if (!held_by_this_cpu(lock)) {
        lock_rank::report_unheld(lock.rank, where);
        return;
    }
    lock_rank::assert_held(lock.rank, where);
}

// True when the lock was taken by someone else and this core had to wait:
// what the kernel lock's contention counters count (smp::Door).
inline bool acquire(SpinLock& lock) {
    lock_rank::check_acquire(lock.rank);
    const uint32_t ticket = __atomic_fetch_add(&lock.next_ticket, 1u, __ATOMIC_ACQ_REL);
    bool waited = false;
    while (__atomic_load_n(&lock.now_serving, __ATOMIC_ACQUIRE) != ticket) {
        waited = true;
        arch::lock_spin_hint();
    }
    __atomic_store_n(&lock.owner, arch::cpu_index(), __ATOMIC_RELEASE);
    lock_rank::note_held(lock.rank);
    return waited;
}

// Non-blocking ticket acquisition: succeeds only if no core holds or waits on
// `lock`. Still checks lock order so rank violations are caught even without
// contention.
inline bool try_acquire(SpinLock& lock) {
    lock_rank::check_acquire(lock.rank);
    uint32_t expected = __atomic_load_n(&lock.now_serving, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&lock.next_ticket, __ATOMIC_RELAXED) != expected) {
        return false;
    }
    if (!__atomic_compare_exchange_n(
            &lock.next_ticket, &expected, expected + 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return false;
    }
    __atomic_store_n(&lock.owner, arch::cpu_index(), __ATOMIC_RELEASE);
    lock_rank::note_held(lock.rank);
    return true;
}

inline void release(SpinLock& lock) {
    lock_rank::note_released(lock.rank);
    // The owner is cleared BEFORE the turn is passed on: afterwards, the next
    // core could take the lock and write its index, and this one would
    // overwrite it.
    __atomic_store_n(&lock.owner, kNoOwner, __ATOMIC_RELEASE);
    __atomic_add_fetch(&lock.now_serving, 1u, __ATOMIC_ACQ_REL);
}

// Holds `lock` for its scope with interrupts saved and turned off: for the
// leaf locks (slice 5.3), which boot code reaches with interrupts on and an
// interrupt handler on the same core could otherwise want while it spins.
class ScopedInterruptsOffLock {
public:
    explicit ScopedInterruptsOffLock(SpinLock& lock)
        : lock_(lock), flags_(arch::save_and_disable_interrupts()) {
        (void)acquire(lock_);
    }
    ~ScopedInterruptsOffLock() {
        release(lock_);
        arch::restore_interrupts(flags_);
    }
    ScopedInterruptsOffLock(const ScopedInterruptsOffLock&) = delete;
    ScopedInterruptsOffLock& operator=(const ScopedInterruptsOffLock&) = delete;

private:
    SpinLock& lock_;
    uint64_t flags_;
};

} // namespace sync
