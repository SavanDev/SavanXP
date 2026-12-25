#pragma once

// SDF Kernel Host (F1 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
// Hosts drivers written against include/sdf/sdf.h as Trusted Kernel Drivers
// (TKDs) over D3 lifecycle/inventory claims and D4 bus-DMA.

#include "kernel/lifecycle_selftest.hpp"
#include "kernel/nic.hpp"
#include "sdf/sdf.h"

namespace sdf_host {

// Validates that `driver` is compatible with the kernel host (SDF version and
// capabilities: refuses SDF_CAP_BLOCKING and SDF_CAP_USERLAND_ONLY).
bool driver_supported(const sdf_driver_t* driver);

// Registers the SDF RTL8139 driver with the kernel host and exposes its
// nic::Driver and lifecycle::Subject views (replacing legacy kernel/rtl8139.cpp).
const nic::Driver& rtl8139_nic_driver();
const lifecycle::Subject& rtl8139_lifecycle_subject();

// Boot option `rtl8139-unmapped-tx`: leaves the first TX DMA buffer out of
// the card's IOMMU domain so the first transmit faults (iommu-rtl8139-fault).
void rtl8139_leave_transmit_buffer_unmapped(bool leave);

} // namespace sdf_host
