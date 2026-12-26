#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Pure restart/backoff supervision policy for driverd (F3 of
 * docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md). */

#define DRIVERD_MAX_RAPID_FAILURES 5u
#define DRIVERD_RAPID_WINDOW_NS 300000000ull /* 300 ms */
#define DRIVERD_BASE_BACKOFF_MS 25L

struct driverd_restart_decision {
    bool give_up;
    long backoff_ms;
};

/* Updates `rapid_failures` after a host exits with `exit_status` after running
 * for `runtime_ns` nanoseconds, and returns whether driverd should give up or
 * wait `backoff_ms` (exponential backoff: 25 << rapid_failures) before restart. */
static inline struct driverd_restart_decision driverd_on_host_exit(
    uint32_t* rapid_failures, uint64_t runtime_ns, int exit_status) {
    struct driverd_restart_decision out = {false, 0L};
    if (runtime_ns < DRIVERD_RAPID_WINDOW_NS && exit_status != 0) {
        ++(*rapid_failures);
    } else {
        *rapid_failures = 0u;
    }
    if (*rapid_failures >= DRIVERD_MAX_RAPID_FAILURES) {
        out.give_up = true;
        out.backoff_ms = 0L;
        return out;
    }
    out.backoff_ms = DRIVERD_BASE_BACKOFF_MS << (*rapid_failures);
    return out;
}
