/* driverd: SUN Isolated Userland Driver (IUD) supervisor service
 * (F2 + F3 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
 *
 * Scans the hardware inventory for unclaimed PCI instances matching installed
 * IUDs, claims each via SXN_SYS_DEVICE_CLAIM (confined with IOMMU + interrupt
 * remapping when available, unconfined otherwise, or refused when confinement
 * is required), spawns one host process per instance with only its claim
 * handle at fd 3, and supervises restarts with backoff and a give-up limit. */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/savanxp_native_abi.h"
#include "sxn/sxn.h"

#define MAX_MANAGED_IUDS 8u
#define MAX_RAPID_FAILURES 5u
#define RAPID_WINDOW_NS 300000000ull /* 300 ms */

struct iud_entry {
    uint16_t vendor_id;
    uint16_t product_id;
    uint32_t device_class;
    const char* driver_name;
    const char* host_image;
};

static const struct iud_entry k_iud_table[] = {
    {0x10ecu, 0x8139u, SXN_DEVICE_CLASS_NETWORK, "rtl8139", "/system/iud_rtl8139.sxe"},
};

struct managed_iud {
    bool active;
    bool gave_up;
    uint32_t instance_id;
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    const struct iud_entry* entry;
    long pid;
    uint32_t restart_count;
    uint32_t rapid_failures;
    uint64_t last_start_ns;
    bool used_once_arg;
};

static struct sxn_device_info g_devices[256];
static struct managed_iud g_managed[MAX_MANAGED_IUDS];
static const char* g_host_arg_always = NULL;
static const char* g_host_arg_once = NULL;
static unsigned g_soak_restarts = 0;

static void sleep_ms_native(long ms) {
    const long ev = sxn_event_create(0);
    if (ev >= 0) {
        (void)sxn_wait_one(ev, ms);
        sxn_close(ev);
    }
}

static long spawn_managed_host(struct managed_iud* m) {
    struct sxn_device_claim_request req;
    struct sxn_device_claim_info info;
    memset(&req, 0, sizeof(req));
    memset(&info, 0, sizeof(info));

    req.instance_id = m->instance_id;
    req.device_class = m->entry->device_class;
    strncpy(req.driver_name, m->entry->driver_name, sizeof(req.driver_name) - 1);

    const long claim_fd = sxn_device_claim(&req, &info);
    char line[180];
    if (claim_fd < 0) {
        if (claim_fd == -SAVANXP_ENODEV) {
            snprintf(line, sizeof(line), "driverd: refused %s on %x:%x.%u (confinement required)",
                m->entry->driver_name, (unsigned)m->bus, (unsigned)m->slot, (unsigned)m->function);
            (void)sxn_log(line);
        } else {
            snprintf(line, sizeof(line), "driverd: claim %s on %x:%x.%u failed (%ld)",
                m->entry->driver_name, (unsigned)m->bus, (unsigned)m->slot, (unsigned)m->function, claim_fd);
            (void)sxn_log(line);
        }
        return claim_fd;
    }

    const char* extra_arg = NULL;
    if (g_host_arg_always != NULL) {
        extra_arg = g_host_arg_always;
    } else if (g_host_arg_once != NULL && !m->used_once_arg) {
        extra_arg = g_host_arg_once;
        m->used_once_arg = true;
    }

    const char* argv_buf[3] = {m->entry->host_image, extra_arg, NULL};
    struct sxn_spawn_request spawn;
    memset(&spawn, 0, sizeof(spawn));
    spawn.path = (uint64_t)(uintptr_t)m->entry->host_image;
    spawn.argv = (uint64_t)(uintptr_t)argv_buf;
    spawn.argc = extra_arg != NULL ? 2 : 1;
    spawn.std_handles[0] = -1;
    spawn.std_handles[1] = -1;
    spawn.std_handles[2] = -1;
    spawn.handles[0] = (int32_t)claim_fd;
    spawn.handle_count = 1u;

    /* Run each IUD host under a dedicated unprivileged identity so it does not
     * inherit uid=0 (acts_as_system) from driverd; its only authority is the
     * pre-opened device_claim handle at fd 3. */
    struct sxn_identity iud_identity;
    memset(&iud_identity, 0, sizeof(iud_identity));
    iud_identity.uid = 65534u;
    iud_identity.euid = 65534u;
    iud_identity.gid = 65534u;

    const long pid = sxn_spawn_ex_as(&spawn, &iud_identity);
    /* Close our copy so closing the host's last handle triggers kernel teardown. */
    sxn_close(claim_fd);

    if (pid < 0) {
        snprintf(line, sizeof(line), "driverd: failed to spawn %s (%ld)", m->entry->host_image, pid);
        (void)sxn_log(line);
        return pid;
    }

    m->pid = pid;
    m->last_start_ns = sxn_clock_ns();
    snprintf(line, sizeof(line), "driverd: started %s on %x:%x.%u (%s, pid=%ld, restarts=%u)",
        m->entry->driver_name, (unsigned)info.bus, (unsigned)info.slot, (unsigned)info.function,
        info.isolation_mode == SXN_DEVICE_MODE_CONFINED ? "confined" : "unconfined",
        pid, (unsigned)m->restart_count);
    (void)sxn_log(line);
    return pid;
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--host-arg-always") == 0 && i + 1 < argc) {
            g_host_arg_always = argv[++i];
        } else if (strcmp(argv[i], "--host-arg-once") == 0 && i + 1 < argc) {
            g_host_arg_once = argv[++i];
        } else if (strcmp(argv[i], "--soak-restarts") == 0 && i + 1 < argc) {
            g_soak_restarts = (unsigned)atoi(argv[++i]);
        }
    }

    const long total = sxn_device_snapshot(g_devices, 256);
    const long count = total > 256 ? 256 : total;
    size_t managed_count = 0;

    for (long i = 0; i < count && managed_count < MAX_MANAGED_IUDS; ++i) {
        const struct sxn_device_info* dev = &g_devices[i];
        if (dev->bus != SXN_DEVICE_BUS_PCI || dev->state != SXN_DEVICE_UNBOUND) {
            continue;
        }
        for (size_t k = 0; k < sizeof(k_iud_table) / sizeof(k_iud_table[0]); ++k) {
            const struct iud_entry* entry = &k_iud_table[k];
            if (dev->vendor_id == entry->vendor_id && dev->product_id == entry->product_id) {
                struct managed_iud* m = &g_managed[managed_count];
                memset(m, 0, sizeof(*m));
                m->active = true;
                m->instance_id = dev->id;
                m->bus = dev->bus_number;
                m->slot = dev->device_number;
                m->function = dev->function_number;
                m->entry = entry;
                if (spawn_managed_host(m) > 0) {
                    ++managed_count;
                } else {
                    m->active = false;
                }
                break;
            }
        }
    }

    if (managed_count == 0) {
        (void)sxn_log("driverd: ready (no unclaimed IUD devices)");
        sxn_exit(0);
    }

    /* Optional F3 soak test: kill and restart the first managed host N times,
     * verifying zero leaked claims across all cycles. */
    if (g_soak_restarts > 0 && g_managed[0].active) {
        struct managed_iud* m = &g_managed[0];
        for (unsigned r = 0; r < g_soak_restarts; ++r) {
            sleep_ms_native(25);
            (void)sxn_terminate(m->pid, 9);
            int st = 0;
            (void)sxn_waitpid(m->pid, &st);
            const long live_after_kill = sxn_device_policy(SXN_DEVICE_POLICY_GET_LIVE_CLAIMS, 0);
            if (live_after_kill != 0) {
                char err[128];
                snprintf(err, sizeof(err), "driverd: soak FAIL leaked claim after kill #%u (live=%ld)",
                    r + 1u, live_after_kill);
                (void)sxn_log(err);
                sxn_exit(1);
            }
            ++m->restart_count;
            if (spawn_managed_host(m) <= 0) {
                (void)sxn_log("driverd: soak FAIL respawn failed");
                sxn_exit(1);
            }
        }
        const long live_final = sxn_device_policy(SXN_DEVICE_POLICY_GET_LIVE_CLAIMS, 0);
        char msg[128];
        snprintf(msg, sizeof(msg), "driverd: soak %u restarts passed (live_claims=%ld)",
            g_soak_restarts, live_final);
        (void)sxn_log(msg);
    }

    /* Signal readiness after initial launch (and any requested soak cycles). */
    (void)sxn_port_create("sys.driverd");

    /* Supervision loop: reap exited/killed hosts and restart with backoff. */
    for (;;) {
        bool any_alive = false;
        for (size_t i = 0; i < managed_count; ++i) {
            struct managed_iud* m = &g_managed[i];
            if (!m->active || m->gave_up) {
                continue;
            }
            any_alive = true;
            int status = 0;
            const long reaped = sxn_waitpid(m->pid, &status);
            if (reaped != m->pid) {
                continue;
            }

            const uint64_t runtime_ns = sxn_clock_ns() - m->last_start_ns;
            if (runtime_ns < RAPID_WINDOW_NS && status != 0) {
                ++m->rapid_failures;
            } else {
                m->rapid_failures = 0;
            }

            char line[180];
            if (m->rapid_failures >= MAX_RAPID_FAILURES) {
                m->gave_up = true;
                (void)sxn_device_policy(SXN_DEVICE_POLICY_MARK_GAVE_UP, m->instance_id);
                snprintf(line, sizeof(line),
                    "driverd: giving up on %s on %x:%x.%u after %u rapid failures",
                    m->entry->driver_name, (unsigned)m->bus, (unsigned)m->slot,
                    (unsigned)m->function, (unsigned)m->rapid_failures);
                (void)sxn_log(line);
                continue;
            }

            const long backoff_ms = 25L << m->rapid_failures;
            ++m->restart_count;
            snprintf(line, sizeof(line),
                "driverd: %s (pid=%ld) exited (%d); restarting #%u in %ld ms",
                m->entry->driver_name, m->pid, status, (unsigned)m->restart_count, backoff_ms);
            (void)sxn_log(line);
            sleep_ms_native(backoff_ms);
            if (spawn_managed_host(m) <= 0) {
                m->gave_up = true;
                (void)sxn_device_policy(SXN_DEVICE_POLICY_MARK_GAVE_UP, m->instance_id);
            }
        }
        if (!any_alive) {
            sxn_exit(0);
        }
    }
}
