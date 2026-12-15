// Host tests of the memory type decoder (include/kernel/memory_type.hpp), FB2
// in docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md: PAT index selection from 4 KiB
// and large-page leaves, PAT entries, MTRR ranges (variable, fixed, overlapping,
// mixed, disabled), the PAT/MTRR combination and the per-core fingerprint.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#include "kernel/memory_type.hpp"

namespace {

using memory_type::MtrrKind;
using memory_type::Registers;
using memory_type::Type;

int g_checks = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "memory-type-test: FAIL %s\n", what);
        std::exit(1);
    }
}

constexpr uint64_t kPwt = 1ull << 3;
constexpr uint64_t kPcd = 1ull << 4;
constexpr uint64_t kPat = 1ull << 7;
constexpr uint64_t kValid = 1ull << 11;
constexpr uint64_t kEnable = 1ull << 11;
constexpr uint64_t kFixedEnable = 1ull << 10;

// The layout Limine programs: WB, WT, UC-, UC, WP, WC, then UC-, UC.
constexpr uint64_t kLiminePat = 0x0007010500070406ull;

// A mask MSR for a naturally aligned range of `size` bytes, 36 address bits.
uint64_t mask_for(uint64_t size, uint8_t bits = 36) {
    const uint64_t physical = (1ull << bits) - 1u;
    return (~(size - 1u) & physical & ~0xFFFull) | kValid;
}

// A desktop with 4 GiB below the hole as WB, the PCI hole UC by default.
Registers desktop() {
    Registers registers = {};
    registers.pat_supported = true;
    registers.pat = kLiminePat;
    registers.mtrr_supported = true;
    registers.mtrr_cap = 0x508;  // WC supported, fixed ranges, 8 variable
    registers.mtrr_def_type = kEnable | 0;  // default UC
    registers.variable_count = 8;
    registers.physical_address_bits = 36;
    // 0..2 GiB WB, 2..3 GiB WB.
    registers.variable_base[0] = 0x0 | 6;
    registers.variable_mask[0] = mask_for(2ull << 30);
    registers.variable_base[1] = (2ull << 30) | 6;
    registers.variable_mask[1] = mask_for(1ull << 30);
    return registers;
}

void pat_index_follows_the_leaf_bits() {
    check(memory_type::pat_index(0) == 0, "no bits: index 0");
    check(memory_type::pat_index(kPwt) == 1, "PWT: index 1");
    check(memory_type::pat_index(kPcd) == 2, "PCD: index 2");
    check(memory_type::pat_index(kPwt | kPcd) == 3, "PWT|PCD: index 3");
    check(memory_type::pat_index(kPat) == 4, "PAT: index 4");
    check(memory_type::pat_index(kPat | kPwt) == 5, "PAT|PWT: index 5");
    check(memory_type::pat_index(kPat | kPwt | kPcd) == 7, "all: index 7");
    // Bits outside the three that select an entry do not count (present, write,
    // NX, a large page's PS at bit 7 is already translated by the caller).
    check(memory_type::pat_index(0x8000000000000003ull) == 0, "other bits ignored");
}

void pat_entries_decode() {
    Registers registers = desktop();
    check(memory_type::pat_entry(registers, 0) == Type::wb, "Limine PAT0 WB");
    check(memory_type::pat_entry(registers, 1) == Type::wt, "Limine PAT1 WT");
    check(memory_type::pat_entry(registers, 2) == Type::uc_minus, "Limine PAT2 UC-");
    check(memory_type::pat_entry(registers, 3) == Type::uc, "Limine PAT3 UC");
    check(memory_type::pat_entry(registers, 4) == Type::wp, "Limine PAT4 WP");
    check(memory_type::pat_entry(registers, 5) == Type::wc, "Limine PAT5 WC");
    registers.pat = 0x0000000000000002ull;
    check(memory_type::pat_entry(registers, 0) == Type::reserved, "encoding 2 reserved");
    registers.pat_supported = false;
    check(memory_type::pat_entry(registers, 1) == Type::wt, "no PAT: power-on WT");
    check(memory_type::pat_entry(registers, 6) == Type::uc_minus, "no PAT: power-on UC-");
}

void a_framebuffer_in_the_pci_hole_takes_the_default() {
    const Registers registers = desktop();
    const auto result = memory_type::mtrr_range(registers, 0xE0000000ull, 8u << 20);
    check(result.kind == MtrrKind::uniform, "hole: uniform");
    check(result.type == Type::uc && result.from_default, "hole: default UC");
    check(result.matches == 0, "hole: no range matched");
}

void a_wc_range_covers_the_aperture() {
    Registers registers = desktop();
    registers.variable_base[2] = 0xE0000000ull | 1;
    registers.variable_mask[2] = mask_for(256u << 20);
    const auto result = memory_type::mtrr_range(registers, 0xE0000000ull, 16u << 20);
    check(result.kind == MtrrKind::uniform && result.type == Type::wc, "aperture WC");
    check(!result.from_default && result.matches == 1, "aperture: one range");
}

void a_range_that_ends_inside_the_span_is_mixed() {
    Registers registers = desktop();
    registers.variable_base[2] = 0xE0000000ull | 1;
    registers.variable_mask[2] = mask_for(4u << 20);
    const auto result = memory_type::mtrr_range(registers, 0xE0000000ull, 8u << 20);
    check(result.kind == MtrrKind::mixed, "half WC: mixed");
    check(result.type == Type::wc && result.other == Type::uc, "half WC: WC then UC");
    // The span that stays inside the range is uniform.
    const auto inside = memory_type::mtrr_range(registers, 0xE0000000ull, 4u << 20);
    check(inside.kind == MtrrKind::uniform, "inside WC: uniform");
}

void an_unaligned_start_still_sees_the_boundary() {
    Registers registers = desktop();
    registers.variable_base[2] = 0xE0400000ull | 1;
    registers.variable_mask[2] = mask_for(4u << 20);
    const auto result = memory_type::mtrr_range(registers, 0xE03FF000ull, 0x2000u);
    check(result.kind == MtrrKind::mixed, "unaligned: mixed");
    check(result.type == Type::uc && result.other == Type::wc, "unaligned: UC then WC");
}

void overlapping_ranges_follow_the_rules() {
    Registers registers = desktop();
    // WT over WB: WT.
    registers.variable_base[2] = 0x40000000ull | 4;
    registers.variable_mask[2] = mask_for(16u << 20);
    auto result = memory_type::mtrr_range(registers, 0x40000000ull, 4096);
    check(result.kind == MtrrKind::uniform && result.type == Type::wt, "WT+WB: WT");
    check(result.matches == 2, "WT+WB: two matches");
    // UC over anything: UC.
    registers.variable_base[3] = 0x40000000ull | 0;
    registers.variable_mask[3] = mask_for(4096);
    result = memory_type::mtrr_range(registers, 0x40000000ull, 4096);
    check(result.type == Type::uc, "UC wins");
    // WC over WB: reserved.
    registers.variable_mask[3] = 0;
    registers.variable_base[2] = 0x40000000ull | 1;
    result = memory_type::mtrr_range(registers, 0x40000000ull, 4096);
    check(result.kind == MtrrKind::conflict && result.type == Type::reserved, "WC+WB: conflict");
}

void an_invalid_range_is_ignored() {
    Registers registers = desktop();
    registers.variable_base[2] = 0xE0000000ull | 1;
    registers.variable_mask[2] = mask_for(256u << 20) & ~kValid;
    const auto result = memory_type::mtrr_range(registers, 0xE0000000ull, 4096);
    check(result.type == Type::uc && result.from_default, "invalid range ignored");
}

void the_physical_width_limits_the_mask() {
    // A mask with bits above MAXPHYADDR (as some firmware writes) still matches.
    Registers registers = desktop();
    registers.variable_base[2] = 0xE0000000ull | 1;
    registers.variable_mask[2] = mask_for(256u << 20, 48);
    const auto result = memory_type::mtrr_range(registers, 0xE0000000ull, 4096);
    check(result.type == Type::wc, "mask beyond MAXPHYADDR");
}

void fixed_ranges_cover_the_first_mebibyte() {
    Registers registers = desktop();
    registers.mtrr_def_type |= kFixedEnable;
    // 0..512 KiB WB, A0000..BFFFF UC, C0000.. WP.
    registers.fixed[0] = 0x0606060606060606ull;
    registers.fixed[1] = 0x0606060606060606ull;
    registers.fixed[2] = 0x0000000000000000ull;
    for (size_t index = 3; index < memory_type::kFixedRangeRegisters; ++index) {
        registers.fixed[index] = 0x0505050505050505ull;
    }
    check(memory_type::mtrr_range(registers, 0x1000, 4096).type == Type::wb, "fixed: low WB");
    const auto vga = memory_type::mtrr_range(registers, 0xA0000, 0x20000);
    check(vga.kind == MtrrKind::uniform && vga.type == Type::uc, "fixed: VGA window UC");
    check(memory_type::mtrr_range(registers, 0xF0000, 4096).type == Type::wp, "fixed: BIOS WP");
    const auto across = memory_type::mtrr_range(registers, 0x9F000, 0x2000);
    check(across.kind == MtrrKind::mixed && across.type == Type::wb && across.other == Type::uc,
        "fixed: WB to UC at A0000");
    // Fixed ranges off: the variable ranges decide below 1 MiB too.
    registers.mtrr_def_type &= ~kFixedEnable;
    check(memory_type::mtrr_range(registers, 0xA0000, 4096).type == Type::wb, "fixed off: WB");
}

void disabled_and_missing_mtrrs() {
    Registers registers = desktop();
    registers.mtrr_def_type &= ~kEnable;
    const auto off = memory_type::mtrr_range(registers, 0xE0000000ull, 4096);
    check(off.kind == MtrrKind::disabled && off.type == Type::uc, "disabled: UC");
    check(memory_type::effective(Type::wc, off) == Type::uc, "disabled: PAT WC is UC");
    registers.mtrr_supported = false;
    const auto none = memory_type::mtrr_range(registers, 0xE0000000ull, 4096);
    check(none.kind == MtrrKind::unsupported, "no MTRRs");
    check(memory_type::effective(Type::wt, none) == Type::wt, "no MTRRs: PAT decides");
    check(memory_type::effective(Type::uc_minus, none) == Type::uc, "no MTRRs: UC- is UC");
}

void the_combination_table() {
    // PAT UC and WC decide alone.
    for (Type mtrr : {Type::uc, Type::wc, Type::wt, Type::wp, Type::wb}) {
        check(memory_type::effective(Type::uc, mtrr) == Type::uc, "PAT UC");
        check(memory_type::effective(Type::wc, mtrr) == Type::wc, "PAT WC");
        check(memory_type::effective(Type::wb, mtrr) == mtrr, "PAT WB follows MTRR");
    }
    check(memory_type::effective(Type::uc_minus, Type::wc) == Type::wc, "UC- over WC: WC");
    check(memory_type::effective(Type::uc_minus, Type::wb) == Type::uc, "UC- over WB: UC");
    check(memory_type::effective(Type::uc_minus, Type::uc) == Type::uc, "UC- over UC: UC");
    check(memory_type::effective(Type::uc_minus, Type::wp) == Type::reserved, "UC- over WP: reserved");
    // Limine's framebuffer mapping, WT, under the usual MTRR types.
    check(memory_type::effective(Type::wt, Type::uc) == Type::uc, "WT over UC: UC");
    check(memory_type::effective(Type::wt, Type::wc) == Type::uc, "WT over WC: UC");
    check(memory_type::effective(Type::wt, Type::wb) == Type::wt, "WT over WB: WT");
    check(memory_type::effective(Type::wt, Type::wt) == Type::wt, "WT over WT: WT");
    check(memory_type::effective(Type::wt, Type::wp) == Type::reserved, "WT over WP: reserved");
    check(memory_type::effective(Type::wp, Type::wt) == Type::reserved, "WP over WT: reserved");
    check(memory_type::effective(Type::wp, Type::wc) == Type::uc, "WP over WC: UC");
    check(memory_type::effective(Type::wp, Type::wb) == Type::wp, "WP over WB: WP");
    check(memory_type::effective(Type::reserved, Type::wb) == Type::reserved, "reserved PAT");
    // A mixed range has no single answer.
    memory_type::MtrrResult mixed = {MtrrKind::mixed, Type::wc, Type::uc, false, 1};
    check(memory_type::effective(Type::wb, mixed) == Type::reserved, "mixed: no answer");
}

void the_fingerprint_sees_what_matters() {
    const Registers base = desktop();
    const uint64_t reference = memory_type::fingerprint(base);
    check(memory_type::fingerprint(base) == reference, "fingerprint is stable");

    Registers other = base;
    other.pat = 0x0007040600070406ull;
    check(memory_type::fingerprint(other) != reference, "PAT changes it");

    other = base;
    other.variable_base[1] = (2ull << 30) | 0;
    check(memory_type::fingerprint(other) != reference, "a range type changes it");

    other = base;
    other.mtrr_def_type = kEnable | 6;
    check(memory_type::fingerprint(other) != reference, "default type changes it");

    // An invalid range's leftover base is not part of the state.
    other = base;
    other.variable_base[5] = 0x12345000ull | 6;
    check(memory_type::fingerprint(other) == reference, "invalid range ignored");

    // Fixed ranges count only when enabled.
    other = base;
    other.fixed[0] = 0x0606060606060606ull;
    check(memory_type::fingerprint(other) == reference, "disabled fixed ranges ignored");
    other.mtrr_def_type |= kFixedEnable;
    Registers enabled = base;
    enabled.mtrr_def_type |= kFixedEnable;
    check(memory_type::fingerprint(other) != memory_type::fingerprint(enabled), "enabled fixed ranges count");
}

void names() {
    check(memory_type::name(Type::wc)[0] == 'W', "name WC");
    check(memory_type::name(Type::uc_minus)[2] == '-', "name UC-");
    check(memory_type::name(Type::reserved)[0] == 'r', "name reserved");
}

} // namespace

int main() {
    pat_index_follows_the_leaf_bits();
    pat_entries_decode();
    a_framebuffer_in_the_pci_hole_takes_the_default();
    a_wc_range_covers_the_aperture();
    a_range_that_ends_inside_the_span_is_mixed();
    an_unaligned_start_still_sees_the_boundary();
    overlapping_ranges_follow_the_rules();
    an_invalid_range_is_ignored();
    the_physical_width_limits_the_mask();
    fixed_ranges_cover_the_first_mebibyte();
    disabled_and_missing_mtrrs();
    the_combination_table();
    the_fingerprint_sees_what_matters();
    names();
    std::printf("memory-type-test: %d checks passed\n", g_checks);
    return 0;
}
