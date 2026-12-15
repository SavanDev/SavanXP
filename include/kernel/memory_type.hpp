#pragma once

// What memory type an x86 mapping really gets: the PAT entry its page bits
// select, the MTRR type of its physical range, and the two combined (FB2 in
// docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md). Everything here is pure: the
// registers are read elsewhere (arch::read_memory_type_registers) and handed
// over, so the host test can feed any firmware's layout.
//
// The rules follow the Intel SDM, volume 3A, chapter "Memory Cache Control"
// (PAT, MTRRs and their combination), cross-checked against sandpile.org's
// MTRR-vs-PAT table. Combinations the manuals leave reserved are reported as
// such instead of guessed.

#include <stddef.h>
#include <stdint.h>

namespace memory_type {

// The architectural encodings, shared by PAT entries and MTRR types. UC- exists
// only in PAT; 2 and 3 are reserved in both.
enum class Type : uint8_t {
    uc = 0,
    wc = 1,
    wt = 4,
    wp = 5,
    wb = 6,
    uc_minus = 7,
    // A reserved encoding, or a PAT/MTRR combination the manuals reserve.
    reserved = 0xFF,
};

// IA32_MTRRCAP.VCNT is 8 bits wide; real processors report 8 to 10.
constexpr size_t kMaxVariableRanges = 32;
constexpr size_t kFixedRangeRegisters = 11;

// The raw registers of one processor. `variable_count` is what was read,
// at most kMaxVariableRanges.
struct Registers {
    bool pat_supported;
    uint64_t pat;
    bool mtrr_supported;
    uint64_t mtrr_cap;
    uint64_t mtrr_def_type;
    // IA32_MTRR_FIX64K_00000, FIX16K_80000, FIX16K_A0000, FIX4K_C0000..F8000.
    uint64_t fixed[kFixedRangeRegisters];
    uint32_t variable_count;
    uint64_t variable_base[kMaxVariableRanges];
    uint64_t variable_mask[kMaxVariableRanges];
    // CPUID.80000008h:EAX[7:0], or 36 when that leaf does not exist.
    uint8_t physical_address_bits;
};

// The PAT index (0..7) a 4 KiB-encoded leaf selects: PWT is bit 0 of the
// index, PCD bit 1, PAT bit 2. `cache_flags` is what vm::kernel_page_cache_flags
// returns, already translated from a large page's bit 12.
uint8_t pat_index(uint64_t cache_flags);

// The type IA32_PAT holds at `index`. Without PAT support the processor uses
// the power-on layout (WB, WT, UC-, UC repeated), which is what this returns.
Type pat_entry(const Registers& registers, uint8_t index);

enum class MtrrKind : uint8_t {
    // CPUID says there are no MTRRs.
    unsupported,
    // IA32_MTRR_DEF_TYPE.E is clear: all memory is UC.
    disabled,
    // One type over the whole range.
    uniform,
    // Different types in different parts of the range; `type` is the first
    // and `other` the first one that differs.
    mixed,
    // Overlapping variable ranges whose combination the manuals reserve.
    conflict,
};

struct MtrrResult {
    MtrrKind kind;
    Type type;
    Type other;
    // No variable or fixed range matched the first address: the default type.
    bool from_default;
    // How many variable ranges matched the first address.
    uint32_t matches;
};

// The MTRR type of [physical, physical + length). Ranges below 1 MiB use the
// fixed-range registers when they are enabled.
MtrrResult mtrr_range(const Registers& registers, uint64_t physical, uint64_t length);

// What the processor uses for a page with this PAT type in a range with this
// MTRR type, MTRRs enabled. `reserved` for the combinations the manuals leave
// reserved (WT with WP either way, and an MTRR WP range under PAT UC-).
Type effective(Type pat, Type mtrr);

// The same for a whole range: without MTRRs the PAT type alone decides (UC-
// is UC); with MTRRs disabled everything is UC, a PAT WC page included; a
// mixed range or a conflict has no single answer and gives `reserved`.
Type effective(Type pat, const MtrrResult& mtrr);

// Everything that decides a memory type, folded into one value: IA32_PAT and,
// when MTRRs exist, the default type and every enabled range. Two processors
// with the same fingerprint map memory alike.
uint64_t fingerprint(const Registers& registers);

// "UC", "WC", "WT", "WP", "WB", "UC-" or "reserved".
const char* name(Type type);

} // namespace memory_type

// The audit of a live kernel mapping, kernel only (kernel/memory_type_audit.cpp;
// the host test does not link it). It walks every page of the range, so it
// sees a mapping that changes PAT entry part way, and combines what it found
// with this core's MTRRs.
namespace memory_type {

struct Audit {
    // Pages walked and pages with no present translation.
    uint64_t pages;
    uint64_t unmapped_pages;
    // The PAT index of the first present page, and the first one that differs
    // (equal to `pat_index` when every page agrees).
    uint8_t pat_index;
    uint8_t other_pat_index;
    Type pat;
    // Whether `physical` was known: without it the MTRRs cannot be consulted.
    bool physical_known;
    MtrrResult mtrr;
    // `reserved` when there is no single answer (PAT or MTRR mixed, a reserved
    // combination, or the physical address unknown).
    Type effective;
};

// `physical` is ignored when `physical_known` is false.
Audit audit_kernel_range(uint64_t virtual_base, uint64_t bytes, bool physical_known, uint64_t physical);

// One line, "<prefix> cache PAT 1 (WT) on 2048 pages, MTRR UC (default), effective UC".
void log_audit(const char* prefix, const Audit& audit);

} // namespace memory_type
