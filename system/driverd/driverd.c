/* driverd: SUN Isolated Userland Driver (IUD) supervisor service
 * (F2 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
 *
 * Scans the hardware inventory for unclaimed PCI instances matching installed
 * IUDs, claims each via SXN_SYS_DEVICE_CLAIM (confined with IOMMU + interrupt
 * remapping when available, unconfined otherwise, or refused when confinement
 * is required), and spawns one host process per instance with only its claim
 * handle at fd 3. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "abi/savanxp_native_abi.h"
#include "sxn/sxn.h"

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

static struct sxn_device_info g_devices[256];

static int launch_iud_for(const struct sxn_device_info* dev, const struct iud_entry* entry) {
    struct sxn_device_claim_request req;
    struct sxn_device_claim_info info;
    memset(&req, 0, sizeof(req));
    memset(&info, 0, sizeof(info));

    req.instance_id = dev->id;
    req.device_class = entry->device_class;
    strncpy(req.driver_name, entry->driver_name, sizeof(req.driver_name) - 1);

    const long claim_fd = sxn_device_claim(&req, &info);
    char line[160];
    if (claim_fd < 0) {
        if (claim_fd == -SAVANXP_ENODEV) {
            snprintf(line, sizeof(line), "driverd: refused %s on %x:%x.%u (confinement required)",
                entry->driver_name, (unsigned)dev->bus_number, (unsigned)dev->device_number,
                (unsigned)dev->function_number);
            (void)sxn_log(line);
        } else {
            snprintf(line, sizeof(line), "driverd: claim %s on %x:%x.%u failed (%ld)",
                entry->driver_name, (unsigned)dev->bus_number, (unsigned)dev->device_number,
                (unsigned)dev->function_number, claim_fd);
            (void)sxn_log(line);
        }
        return -1;
    }

    const char* argv_buf[2] = {entry->host_image, NULL};
    struct sxn_spawn_request spawn;
    memset(&spawn, 0, sizeof(spawn));
    spawn.path = (uint64_t)(uintptr_t)entry->host_image;
    spawn.argv = (uint64_t)(uintptr_t)argv_buf;
    spawn.argc = 1;
    spawn.std_handles[0] = -1;
    spawn.std_handles[1] = -1;
    spawn.std_handles[2] = -1;
    spawn.handles[0] = (int32_t)claim_fd;
    spawn.handle_count = 1u;

    const long pid = sxn_spawn_ex(&spawn);
    /* Close our copy so closing the host's last handle triggers kernel teardown. */
    sxn_close(claim_fd);

    if (pid < 0) {
        snprintf(line, sizeof(line), "driverd: failed to spawn %s (%ld)", entry->host_image, pid);
        (void)sxn_log(line);
        return -1;
    }

    snprintf(line, sizeof(line), "driverd: started %s on %x:%x.%u (%s, pid=%ld)",
        entry->driver_name, (unsigned)info.bus, (unsigned)info.slot, (unsigned)info.function,
        info.isolation_mode == SXN_DEVICE_MODE_CONFINED ? "confined" : "unconfined", pid);
    (void)sxn_log(line);
    return (int)pid;
}

int main(void) {
    const long port_fd = sxn_port_create("sys.driverd");

    const long total = sxn_device_snapshot(g_devices, 256);
    const long count = total > 256 ? 256 : total;
    int launched = 0;

    for (long i = 0; i < count; ++i) {
        const struct sxn_device_info* dev = &g_devices[i];
        if (dev->bus != SXN_DEVICE_BUS_PCI || dev->state != SXN_DEVICE_UNBOUND) {
            continue;
        }
        for (size_t k = 0; k < sizeof(k_iud_table) / sizeof(k_iud_table[0]); ++k) {
            const struct iud_entry* entry = &k_iud_table[k];
            if (dev->vendor_id == entry->vendor_id && dev->product_id == entry->product_id) {
                if (launch_iud_for(dev, entry) > 0) {
                    ++launched;
                }
                break;
            }
        }
    }

    if (launched == 0) {
        (void)sxn_log("driverd: ready (no unclaimed IUD devices)");
        sxn_exit(0);
    }

    /* Stay alive as supervisor while IUD hosts run. */
    const long wait_fd = port_fd >= 0 ? port_fd : sxn_event_create(0);
    for (;;) {
        if (wait_fd >= 0) {
            (void)sxn_wait_one(wait_fd, 1000);
        }
    }
}
