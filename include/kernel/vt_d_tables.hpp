#pragma once

#include <stddef.h>
#include <stdint.h>

/* The in-memory formats Intel VT-d reads and writes (Intel Virtualization
 * Technology for Directed I/O Architecture Specification): second-level I/O
 * page tables (3-level 39-bit and 4-level 48-bit), root/context table entries,
 * interrupt remapping table entries, remappable MSI/IOAPIC message encodings,
 * queued invalidation descriptors, and fault recording register decoding.
 *
 * Phase M5 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md; docs/kernel/IOMMU.md.
 * Nothing here touches hardware or knows where memory comes from, so the host
 * tests build the same tables and walk them back. */
namespace vt_d {

// Second-level page table entry bits (VT-d spec, chapter 9).
constexpr uint64_t kRead = 1ull << 0;
constexpr uint64_t kWrite = 1ull << 1;
constexpr uint64_t kSuperPage = 1ull << 7;
constexpr uint64_t kAddressMask = 0x000ffffffffff000ull;
constexpr uint64_t kPageSize = 4096;

// Supported second-level table depths: 3 levels (39-bit AGAW, AW=001b) and
// 4 levels (48-bit AGAW, AW=010b).
constexpr unsigned kLevels39 = 3;
constexpr unsigned kLevels48 = 4;

// Where page tables come from. `allocate` returns the physical address of a
// zeroed 4 KiB table, or 0 when memory ran out; `access` turns a physical
// address the allocator returned into a pointer; `release` gives a table back
// (free_tables only).
struct TableMemory {
    uint64_t (*allocate)(void* context);
    uint64_t* (*access)(uint64_t physical, void* context);
    void (*release)(uint64_t physical, void* context);
    void* context;
};

// Maximum exclusive device address for `levels` (3 -> 2^39, 4 -> 2^48).
uint64_t address_limit(unsigned levels);

/* Maps [base, end), both page aligned, to itself under the `levels`-level
 * second-level table at `root`: 2 MiB superpages when `allow_2m` is true and
 * a whole aligned 2 MiB lies inside, 4 KiB leaves elsewhere, readable and
 * writable. Ranges may overlap or touch; what is already mapped stays. False
 * only when `allocate` failed or parameters are invalid. */
bool map_identity(const TableMemory& memory, uint64_t root, unsigned levels,
    uint64_t base, uint64_t end, bool allow_2m);

/* Maps `bytes` of device addresses from `device_address` to `physical`, 4 KiB
 * leaves only, with `access` (kRead, kWrite, or both). Refused with nothing
 * changed if any page in the range is already mapped or out of bounds. */
bool map_pages(const TableMemory& memory, uint64_t root, unsigned levels,
    uint64_t device_address, uint64_t physical, uint64_t bytes, uint64_t access);

/* Clears the 4 KiB leaves of [device_address, device_address + bytes); returns
 * how many were mapped. Tables stay until free_tables. */
uint64_t unmap_pages(const TableMemory& memory, uint64_t root, unsigned levels,
    uint64_t device_address, uint64_t bytes);

// Releases every table under `root` and `root` itself; never a leaf's page.
void free_tables(const TableMemory& memory, uint64_t root, unsigned levels);

/* The walk the unit does for an access at `address` that needs `access`
 * (kRead, kWrite, or both): true with the physical address when allowed, false
 * when it would fault. */
bool translate(const TableMemory& memory, uint64_t root, unsigned levels,
    uint64_t address, uint64_t& physical, uint64_t access = kRead | kWrite);

// Root table entry (128 bits): Present=1, Context-table pointer.
void root_entry(uint64_t context_table_physical, uint64_t (&entry)[2]);

// Context table entry (128 bits): Present=1, legacy translation (T=00),
// second-level page table pointer, domain ID, and address width for `levels`.
void context_entry(uint64_t slpt_root, uint16_t domain_id, unsigned levels, uint64_t (&entry)[2]);

// Interrupt Remapping Table Entry (128 bits, xAPIC physical mode, Fixed
// delivery, source ID validation SVT=01 / SQ=00).
void irte_entry(uint8_t vector, uint8_t dest_apic, uint16_t source_id, bool level, uint64_t (&entry)[2]);

// Remappable MSI message address (low 32 bits) and data (SHV=0).
uint32_t remappable_msi_address(uint16_t handle);
constexpr uint32_t remappable_msi_data() { return 0; }

// Remappable I/O APIC redirection table entry high dword and extra low-dword bits.
uint32_t remappable_ioapic_high(uint16_t handle);
uint32_t remappable_ioapic_low_extra(uint16_t handle);

// Queued invalidation descriptor (128 bits).
struct QiDescriptor {
    uint64_t low;
    uint64_t high;
};

QiDescriptor qi_context_global();
QiDescriptor qi_context_domain(uint16_t domain_id);
QiDescriptor qi_context_device(uint16_t domain_id, uint16_t source_id);
QiDescriptor qi_iotlb_global();
QiDescriptor qi_iotlb_domain(uint16_t domain_id);
QiDescriptor qi_iec_global();
QiDescriptor qi_iec_index(uint16_t index);
QiDescriptor qi_wait(uint64_t status_physical, uint32_t status_data);

// Decoded fault recording register (128 bits).
struct FaultRecord {
    bool valid;
    bool write;
    uint8_t reason;
    uint16_t source_id;
    uint64_t address;
    bool is_interrupt;
};

FaultRecord decode_fault(uint64_t low, uint64_t high);
const char* fault_reason_name(uint8_t reason);

// Multi-unit VT-d hardware capability negotiation (CAP.SAGAW, CAP.ND,
// CAP.SLLPS, CAP.FRO, ECAP.QI and PCI segment). Pure so host tests exercise
// the exact logic kernel/vt_d.cpp runs at start().
struct UnitCaps {
    uint16_t segment;
    uint64_t cap;
    uint64_t ecap;
};

struct NegotiatedConfig {
    unsigned levels;
    size_t max_domains;
    bool allow_2m;
};

enum class NegotiateStatus {
    ok,
    no_units,
    bad_segment,
    no_qi,
    no_common_sagaw,
    too_few_domains,
    bad_fro,
};

NegotiateStatus negotiate_units(const UnitCaps* units, size_t count, size_t max_domains_cap,
    size_t first_own_domain, uint32_t mmio_window_bytes, NegotiatedConfig& out, size_t* failed_unit = nullptr);

} // namespace vt_d
