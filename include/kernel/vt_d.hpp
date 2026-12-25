#pragma once

#include <stddef.h>
#include <stdint.h>

#include "boot/boot_info.hpp"
#include "kernel/amd_vi.hpp"
#include "kernel/iommu_tables.hpp"

/* Intel VT-d: phase M5 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md
 * (docs/kernel/IOMMU.md). Implements the same iommu:: contract as amd_vi::
 * over Intel DMAR units: shared identity domain, per-device domains with
 * blocked-domain teardown, fault recording drain, and interrupt remapping
 * (remappable format, compatibility format disabled).
 *
 * Everything here runs under the kernel lock. */
namespace vt_d {

using InterruptSources = amd_vi::InterruptSources;
using FaultHandler = amd_vi::FaultHandler;

constexpr int kIdentityDomain = amd_vi::kIdentityDomain;
constexpr int kBlockedDomain = amd_vi::kBlockedDomain;
constexpr size_t kMaxDomains = amd_vi::kMaxDomains;

bool start(const iommu_tables::Report& report, volatile uint8_t* const* registers,
    const boot::BootInfo& boot_info, const InterruptSources* interrupts);

bool running();
void drain_events();

uint64_t fault_count();
bool last_fault(uint16_t& device, uint64_t& address);
uint64_t overflow_count();
bool identity_maps(uint64_t address);

int create_domain(FaultHandler handler, void* context);
void destroy_domain(int domain);
bool attach(int domain, uint16_t requester);
void block(uint16_t requester);
int domain_of(uint16_t requester);
uint16_t domain_id(int domain);

bool map(int domain, uint64_t device_address, uint64_t physical, uint64_t bytes, uint64_t access);
bool unmap(int domain, uint64_t device_address, uint64_t bytes);
uint64_t table_pages();

bool remapping_interrupts();
bool allow_interrupt(uint16_t requester, uint8_t vector, uint32_t apic_id);
bool allow_ioapic_interrupt(uint8_t ioapic_id, uint8_t vector, uint32_t apic_id, bool level = false);
bool format_msi(uint16_t requester, uint8_t vector, uint32_t apic_id, uint64_t& address, uint32_t& data);
bool format_ioapic_rte(uint8_t ioapic_id, uint8_t vector, uint32_t apic_id, bool level,
    uint32_t& low_extra, uint32_t& high);
uint64_t refused_interrupt_count();

} // namespace vt_d
