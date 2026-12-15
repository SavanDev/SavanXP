#include "kernel/memory_type.hpp"

namespace memory_type {
namespace {

constexpr uint64_t kPageWriteThrough = 1ull << 3;
constexpr uint64_t kPageCacheDisable = 1ull << 4;
constexpr uint64_t kPagePat = 1ull << 7;

constexpr uint64_t kMtrrCapFixed = 1ull << 8;
constexpr uint64_t kMtrrDefTypeFixedEnable = 1ull << 10;
constexpr uint64_t kMtrrDefTypeEnable = 1ull << 11;
constexpr uint64_t kMtrrMaskValid = 1ull << 11;
constexpr uint64_t kPageMask = ~0xFFFull;
constexpr uint64_t kOneMiB = 0x100000ull;

Type decode(uint64_t value) {
    switch (value & 0xFFu) {
    case 0: return Type::uc;
    case 1: return Type::wc;
    case 4: return Type::wt;
    case 5: return Type::wp;
    case 6: return Type::wb;
    case 7: return Type::uc_minus;
    default: return Type::reserved;
    }
}

// An MTRR type: UC- is not one, so it is reserved there too.
Type decode_mtrr(uint64_t value) {
    const Type type = decode(value);
    return type == Type::uc_minus ? Type::reserved : type;
}

uint64_t physical_mask(const Registers& registers) {
    const uint8_t bits = registers.physical_address_bits;
    if (bits == 0 || bits >= 64) {
        return kPageMask;
    }
    return ((1ull << bits) - 1u) & kPageMask;
}

// Which fixed-range register and byte hold `address`, below 1 MiB.
Type fixed_type(const Registers& registers, uint64_t address) {
    size_t reg = 0;
    uint64_t byte = 0;
    if (address < 0x80000u) {
        reg = 0;
        byte = address / 0x10000u;
    } else if (address < 0xC0000u) {
        const uint64_t offset = address - 0x80000u;
        reg = 1 + offset / 0x20000u;
        byte = (offset % 0x20000u) / 0x4000u;
    } else {
        const uint64_t offset = address - 0xC0000u;
        reg = 3 + offset / 0x8000u;
        byte = (offset % 0x8000u) / 0x1000u;
    }
    return decode_mtrr(registers.fixed[reg] >> (byte * 8u));
}

bool fixed_ranges_enabled(const Registers& registers) {
    return (registers.mtrr_cap & kMtrrCapFixed) != 0 &&
           (registers.mtrr_def_type & kMtrrDefTypeFixedEnable) != 0;
}

uint32_t variable_count(const Registers& registers) {
    return registers.variable_count < kMaxVariableRanges ? registers.variable_count
                                                         : static_cast<uint32_t>(kMaxVariableRanges);
}

// The type of one address, MTRRs enabled. Overlapping variable ranges: UC wins,
// WT over WB, and anything else that differs is reserved.
struct PointType {
    Type type;
    bool from_default;
    bool conflict;
    uint32_t matches;
};

PointType point_type(const Registers& registers, uint64_t address) {
    if (address < kOneMiB && fixed_ranges_enabled(registers)) {
        return {fixed_type(registers, address), false, false, 0};
    }
    const uint64_t mask_bits = physical_mask(registers);
    bool any = false;
    bool has_uc = false;
    bool has_wt = false;
    bool has_wb = false;
    bool has_other = false;
    bool differ = false;
    Type first = Type::reserved;
    uint32_t matches = 0;
    for (uint32_t index = 0; index < variable_count(registers); ++index) {
        const uint64_t mask = registers.variable_mask[index];
        if ((mask & kMtrrMaskValid) == 0) {
            continue;
        }
        const uint64_t range_mask = mask & mask_bits;
        if ((address & range_mask) != (registers.variable_base[index] & range_mask)) {
            continue;
        }
        const Type type = decode_mtrr(registers.variable_base[index]);
        ++matches;
        if (!any) {
            first = type;
            any = true;
        }
        differ = differ || type != first;
        has_uc = has_uc || type == Type::uc;
        has_wt = has_wt || type == Type::wt;
        has_wb = has_wb || type == Type::wb;
        has_other = has_other || (type != Type::uc && type != Type::wt && type != Type::wb);
    }
    if (!any) {
        return {decode_mtrr(registers.mtrr_def_type), true, false, 0};
    }
    if (has_uc) {
        return {Type::uc, false, false, matches};
    }
    if (!differ) {
        return {first, false, false, matches};
    }
    // Only WT and WB among the matches: WT. Every other mix is reserved.
    if (has_wt && has_wb && !has_other) {
        return {Type::wt, false, false, matches};
    }
    return {Type::reserved, false, true, matches};
}

// The step at which a type can change over [physical, end): the finest
// granularity of any enabled variable range, 4 KiB below 1 MiB.
uint64_t step_for(const Registers& registers, uint64_t physical) {
    uint64_t step = 0;
    const uint64_t mask_bits = physical_mask(registers);
    for (uint32_t index = 0; index < variable_count(registers); ++index) {
        const uint64_t mask = registers.variable_mask[index];
        if ((mask & kMtrrMaskValid) == 0) {
            continue;
        }
        const uint64_t range_mask = mask & mask_bits;
        if (range_mask == 0) {
            continue;
        }
        const uint64_t granularity = range_mask & (~range_mask + 1u);
        if (step == 0 || granularity < step) {
            step = granularity;
        }
    }
    if (physical < kOneMiB && fixed_ranges_enabled(registers)) {
        step = 0x1000u;
    }
    return step;
}

} // namespace

uint8_t pat_index(uint64_t cache_flags) {
    uint8_t index = 0;
    if ((cache_flags & kPageWriteThrough) != 0) {
        index |= 1u;
    }
    if ((cache_flags & kPageCacheDisable) != 0) {
        index |= 2u;
    }
    if ((cache_flags & kPagePat) != 0) {
        index |= 4u;
    }
    return index;
}

Type pat_entry(const Registers& registers, uint8_t index) {
    // Power-on IA32_PAT: WB, WT, UC-, UC, and the same again.
    constexpr uint64_t kPowerOnPat = 0x0007040600070406ull;
    const uint64_t pat = registers.pat_supported ? registers.pat : kPowerOnPat;
    return decode(pat >> ((index & 7u) * 8u));
}

MtrrResult mtrr_range(const Registers& registers, uint64_t physical, uint64_t length) {
    if (!registers.mtrr_supported) {
        return {MtrrKind::unsupported, Type::reserved, Type::reserved, false, 0};
    }
    if ((registers.mtrr_def_type & kMtrrDefTypeEnable) == 0) {
        return {MtrrKind::disabled, Type::uc, Type::uc, false, 0};
    }

    const PointType first = point_type(registers, physical);
    MtrrResult result = {first.conflict ? MtrrKind::conflict : MtrrKind::uniform,
        first.type, first.type, first.from_default, first.matches};
    if (length == 0 || first.conflict) {
        return result;
    }

    const uint64_t last = (physical + length - 1u < physical) ? ~0ull : physical + length - 1u;
    uint64_t address = physical;
    for (;;) {
        uint64_t step = step_for(registers, address);
        if (step == 0) {
            // No enabled variable range and above the fixed ones: one type.
            break;
        }
        const uint64_t next = (address & ~(step - 1u)) + step;
        if (next == 0 || next > last) {
            break;
        }
        address = next;
        const PointType here = point_type(registers, address);
        if (here.conflict) {
            result.kind = MtrrKind::conflict;
            result.other = Type::reserved;
            return result;
        }
        if (here.type != result.type) {
            result.kind = MtrrKind::mixed;
            result.other = here.type;
            return result;
        }
    }
    return result;
}

Type effective(Type pat, Type mtrr) {
    if (pat == Type::reserved || mtrr == Type::reserved || mtrr == Type::uc_minus) {
        return Type::reserved;
    }
    switch (pat) {
    case Type::uc:
        return Type::uc;
    case Type::wc:
        return Type::wc;
    case Type::uc_minus:
        if (mtrr == Type::wc) {
            return Type::wc;
        }
        return mtrr == Type::wp ? Type::reserved : Type::uc;
    case Type::wb:
        return mtrr;
    case Type::wt:
        if (mtrr == Type::uc || mtrr == Type::wc) {
            return Type::uc;
        }
        return mtrr == Type::wp ? Type::reserved : Type::wt;
    case Type::wp:
        if (mtrr == Type::uc || mtrr == Type::wc) {
            return Type::uc;
        }
        return mtrr == Type::wt ? Type::reserved : Type::wp;
    default:
        return Type::reserved;
    }
}

Type effective(Type pat, const MtrrResult& mtrr) {
    switch (mtrr.kind) {
    case MtrrKind::unsupported:
        return pat == Type::uc_minus ? Type::uc : pat;
    case MtrrKind::disabled:
        return pat == Type::reserved ? Type::reserved : Type::uc;
    case MtrrKind::uniform:
        return effective(pat, mtrr.type);
    default:
        return Type::reserved;
    }
}

uint64_t fingerprint(const Registers& registers) {
    uint64_t hash = 0xcbf29ce484222325ull;
    auto mix = [&hash](uint64_t value) {
        for (int byte = 0; byte < 8; ++byte) {
            hash ^= (value >> (byte * 8)) & 0xFFu;
            hash *= 0x100000001b3ull;
        }
    };
    mix(registers.pat_supported ? registers.pat : 0);
    if (!registers.mtrr_supported) {
        return hash;
    }
    mix(registers.mtrr_def_type);
    if (fixed_ranges_enabled(registers)) {
        for (size_t index = 0; index < kFixedRangeRegisters; ++index) {
            mix(registers.fixed[index]);
        }
    }
    for (uint32_t index = 0; index < variable_count(registers); ++index) {
        if ((registers.variable_mask[index] & kMtrrMaskValid) == 0) {
            continue;
        }
        mix(registers.variable_base[index]);
        mix(registers.variable_mask[index]);
    }
    return hash;
}

const char* name(Type type) {
    switch (type) {
    case Type::uc: return "UC";
    case Type::wc: return "WC";
    case Type::wt: return "WT";
    case Type::wp: return "WP";
    case Type::wb: return "WB";
    case Type::uc_minus: return "UC-";
    default: return "reserved";
    }
}

} // namespace memory_type
