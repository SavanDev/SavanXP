#pragma once

#include "kernel/block.hpp"

namespace lifecycle {
struct Subject;
}

namespace ata {

// The four ATA PIO slots (primary/secondary IDE, master/slave). Its enumerate
// starts the PCI IDE function that owns the legacy ports, when there is one,
// probes the slots with IDENTIFY and registers with block:: those that answer.
const block::Driver& driver();
// Its polling diagnostics go through block::Driver::report_health.
/* Its start and stop, for `lifecycle-selftest=ata`, on the PCI IDE function
 * (docs/kernel/DRIVER_LIFECYCLE.md). */
const lifecycle::Subject& lifecycle_subject();

} // namespace ata
