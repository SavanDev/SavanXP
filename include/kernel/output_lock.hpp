#pragma once

#include <stdint.h>

#include "arch/cpu.hpp"
#include "kernel/smp.hpp"
#include "kernel/spinlock.hpp"

namespace sync {

/* Holds the lock of the console or the system log for a scope, with
 * interrupts saved and off (SMP_ROADMAP.md, slice 5.3).
 *
 * The output path is the one a failure reaches again on the core already
 * inside it: a fault while the console draws, or a panic raised by code that
 * holds it, prints through the console. So a core that already holds the lock
 * goes on without taking it again, and so does every core once a panic has
 * stopped the others (smp::stopping): one of them may have been halted while
 * it held the lock, and the panic's message must still come out. Both cases
 * end the machine or return to code that holds the lock anyway.
 */
class ScopedOutputLock {
public:
    explicit ScopedOutputLock(SpinLock& lock)
        : lock_(lock), flags_(arch::save_and_disable_interrupts()),
          taken_(!held_by_this_cpu(lock) && !smp::stopping()) {
        if (taken_) {
            (void)acquire(lock_);
        }
    }
    ~ScopedOutputLock() {
        if (taken_) {
            release(lock_);
        }
        arch::restore_interrupts(flags_);
    }
    ScopedOutputLock(const ScopedOutputLock&) = delete;
    ScopedOutputLock& operator=(const ScopedOutputLock&) = delete;

private:
    SpinLock& lock_;
    uint64_t flags_;
    bool taken_;
};

} // namespace sync
