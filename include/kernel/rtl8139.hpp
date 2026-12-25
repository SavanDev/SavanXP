#pragma once

// RTL8139 network driver, hosted through the SDF kernel host (F1 of
// docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md). The driver source lives in
// drivers/rtl8139/rtl8139_sdf.c.

#include "kernel/lifecycle_selftest.hpp"
#include "kernel/nic.hpp"
#include "kernel/sdf_host.hpp"

namespace rtl8139 {

inline const nic::Driver& driver() { return sdf_host::rtl8139_nic_driver(); }

inline void leave_transmit_buffer_unmapped(bool leave) {
    sdf_host::rtl8139_leave_transmit_buffer_unmapped(leave);
}

inline const lifecycle::Subject& lifecycle_subject() {
    return sdf_host::rtl8139_lifecycle_subject();
}

} // namespace rtl8139
