#pragma once

// Kernel central Plug and Play PCI driver binding registry (D5 of
// docs/roadmaps/open/DRIVERS_ROADMAP.md).
//
// Every kernel PCI driver registers its match rules once during boot; probes
// query pci_matches_driver() / find_pci_device() so match specificity and tie
// refusal are decided centrally rather than by ad-hoc per-driver loops.

#include <stddef.h>

#include "kernel/pci.hpp"
#include "kernel/pnp_rules.hpp"

namespace pnp {

// Populates the central PCI driver match registry. Runs right after
// inventory::initialize() and before any driver probes hardware.
void initialize();

bool ready();

// Converts a scanned PCI function to a PciIdentity for rule evaluation.
PciIdentity identity_of(const pci::DeviceInfo& device);

// True when the central registry unambiguously selects `driver_name` as the
// best match for `device`. Ties and unknown devices return false.
bool pci_matches_driver(const pci::DeviceInfo& device, const char* driver_name);

// Finds the first scanned PCI function at or after `from_index` that the
// central registry binds to `driver_name` and that inventory::pci_available()
// grants to `driver_name`.
bool find_pci_device(const char* driver_name, size_t from_index, pci::DeviceInfo& out, size_t& out_index);

// Read-only access to the central registry for diagnostics and self-tests.
const DriverRegistry& registry();

} // namespace pnp
