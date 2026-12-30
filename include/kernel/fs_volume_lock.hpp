#pragma once

#include <stdint.h>

namespace fs {

// Per-volume ownership gate for filesystem drivers (SxFS v2, SxFS v3, FatFs
// FF_FS_REENTRANT; SMP_ROADMAP.md, slice 5.6b).
//
// Filesystem calls hold per-volume exclusion across synchronous disk I/O and
// block::'s BKL-dropping read waits, so a volume gate is intentionally not a
// sync::SpinLock (which forbids dropping the BKL and requires IF=0). Each
// mounted volume carries an atomic busy word acquired with ACQ_REL, released
// with RELEASE, and backed by the architecture pause hint while contended.
struct VolumeGate {
    uint32_t locked = 0;
    uint64_t acquisitions = 0;
    uint64_t contended = 0;

    static inline void spin_hint() {
#if defined(__x86_64__) || defined(__i386__)
        asm volatile("pause" : : : "memory");
#endif
    }

    bool try_acquire() {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&locked, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return false;
        }
        __atomic_fetch_add(&acquisitions, 1u, __ATOMIC_RELAXED);
        return true;
    }

    void acquire() {
        bool waited = false;
        for (;;) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&locked, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                break;
            }
            waited = true;
            while (__atomic_load_n(&locked, __ATOMIC_RELAXED) != 0u) {
                spin_hint();
            }
        }
        __atomic_fetch_add(&acquisitions, 1u, __ATOMIC_RELAXED);
        if (waited) {
            __atomic_fetch_add(&contended, 1u, __ATOMIC_RELAXED);
        }
    }

    void release() {
        __atomic_store_n(&locked, 0u, __ATOMIC_RELEASE);
    }

    bool is_held() const {
        return __atomic_load_n(&locked, __ATOMIC_ACQUIRE) != 0u;
    }
};

class ScopedVolumeGate {
public:
    explicit ScopedVolumeGate(VolumeGate& gate) : gate_(gate) {
        gate_.acquire();
    }
    ~ScopedVolumeGate() {
        gate_.release();
    }
    ScopedVolumeGate(const ScopedVolumeGate&) = delete;
    ScopedVolumeGate& operator=(const ScopedVolumeGate&) = delete;

private:
    VolumeGate& gate_;
};

} // namespace fs
