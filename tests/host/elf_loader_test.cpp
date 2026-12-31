// Host tests for the ELF64 kernel loader (kernel/elf.cpp) over real 4-level
// page tables backed by kernel/physical_memory.cpp: valid native/PIE/Linux
// static+dynamic images, malformed header/segment/PT_INTERP corpus (including
// wrap-around regressions), and mid-load OOM with zero leaked physical pages.
// Avoid glibc's ::random() clashing with SavanXP's namespace random.
#define random glibc_random
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#undef random

#include "boot/boot_info.hpp"
#include "kernel/elf.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/random.hpp"
#include "kernel/region_list.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/vmm.hpp"

namespace {

int g_checks = 0;
uint64_t g_hhdm = 0;

void check(bool ok, const char* why) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "elf-loader-test: FAIL %s\n", why);
        std::exit(1);
    }
}

constexpr uint64_t kAddrMask = 0x000ffffffffff000ULL;

uint64_t* next_table(uint64_t* table, size_t idx, bool create) {
    if ((table[idx] & vm::kPagePresent) == 0) {
        if (!create) {
            return nullptr;
        }
        memory::PageAllocation page = {};
        if (!memory::allocate_page(page)) {
            return nullptr;
        }
        std::memset(page.virtual_address, 0, memory::kPageSize);
        table[idx] = page.physical_address | vm::kPagePresent | vm::kPageWrite | vm::kPageUser;
    }
    return vm::physical_to_virtual(table[idx] & kAddrMask);
}

void free_table_recursive(uint64_t* table, uint64_t phys, int level) {
    if (level == 1) {
        for (size_t i = 0; i < 512; ++i) {
            if ((table[i] & vm::kPagePresent) != 0) {
                (void)memory::free_pages(table[i] & kAddrMask, 1);
            }
        }
    } else {
        for (size_t i = 0; i < 512; ++i) {
            if ((table[i] & vm::kPagePresent) != 0) {
                const uint64_t child_phys = table[i] & kAddrMask;
                free_table_recursive(vm::physical_to_virtual(child_phys), child_phys, level - 1);
            }
        }
    }
    (void)memory::free_pages(phys, 1);
}

struct SpaceFixture {
    vm::VmSpace space = {};
    region::Region region_buf[64] = {};
    region::List regions = {};

    explicit SpaceFixture(bool with_regions = false) {
        memory::PageAllocation pml4 = {};
        check(memory::allocate_page(pml4), "allocate PML4");
        std::memset(pml4.virtual_address, 0, memory::kPageSize);
        space.pml4_physical = pml4.physical_address;
        space.pml4_virtual = static_cast<uint64_t*>(pml4.virtual_address);
        if (with_regions) {
            regions = region::List{region_buf, 0, 64};
            space.regions = &regions;
        }
    }

    ~SpaceFixture() {
        if (space.pml4_virtual != nullptr) {
            free_table_recursive(space.pml4_virtual, space.pml4_physical, 4);
            space.pml4_virtual = nullptr;
            space.pml4_physical = 0;
        }
    }
};

uint64_t lookup_pte(const vm::VmSpace& space, uint64_t vaddr) {
    const uint64_t* pml4 = space.pml4_virtual;
    const uint64_t e4 = pml4[(vaddr >> 39) & 0x1ff];
    if ((e4 & vm::kPagePresent) == 0) return 0;
    const uint64_t* pdpt = vm::physical_to_virtual(e4 & kAddrMask);
    const uint64_t e3 = pdpt[(vaddr >> 30) & 0x1ff];
    if ((e3 & vm::kPagePresent) == 0) return 0;
    const uint64_t* pd = vm::physical_to_virtual(e3 & kAddrMask);
    const uint64_t e2 = pd[(vaddr >> 21) & 0x1ff];
    if ((e2 & vm::kPagePresent) == 0) return 0;
    const uint64_t* pt = vm::physical_to_virtual(e2 & kAddrMask);
    return pt[(vaddr >> 12) & 0x1ff];
}

uint8_t read_user_byte(const vm::VmSpace& space, uint64_t vaddr) {
    const uint64_t pte = lookup_pte(space, vaddr);
    check((pte & vm::kPagePresent) != 0, "user page mapped when reading byte");
    const auto* page = reinterpret_cast<const uint8_t*>(vm::hhdm_offset() + (pte & kAddrMask));
    return page[vaddr & (memory::kPageSize - 1)];
}

uint64_t read_user_u64(const vm::VmSpace& space, uint64_t vaddr) {
    uint64_t val = 0;
    for (size_t i = 0; i < 8; ++i) {
        val |= static_cast<uint64_t>(read_user_byte(space, vaddr + i)) << (i * 8);
    }
    return val;
}

} // namespace

namespace arch {
bool g_lock_spin_pause = false;
uint64_t save_and_disable_interrupts() { return 0; }
void restore_interrupts(uint64_t) {}
uint64_t random_u64() {
    return 0x1122334455667788ULL;
}
} // namespace arch

namespace lock_rank {
void check_acquire(Rank) {}
void note_held(Rank) {}
void note_released(Rank) {}
void report_unheld(Rank, const char*) { std::exit(1); }
void assert_held(Rank, const char*) {}
} // namespace lock_rank

namespace random {
bool fill(void* destination, size_t count) {
    auto* bytes = static_cast<uint8_t*>(destination);
    for (size_t i = 0; i < count; ++i) {
        bytes[i] = static_cast<uint8_t>(0xa0 + i);
    }
    return true;
}
} // namespace random

namespace vm {
uint64_t hhdm_offset() { return g_hhdm; }
uint64_t* physical_to_virtual(uint64_t physical_address) {
    return reinterpret_cast<uint64_t*>(physical_address + g_hhdm);
}
bool map_page(VmSpace& space, uint64_t virtual_address, uint64_t physical_address, uint64_t flags) {
    uint64_t* pdpt = next_table(space.pml4_virtual, (virtual_address >> 39) & 0x1ff, true);
    if (!pdpt) return false;
    uint64_t* pd = next_table(pdpt, (virtual_address >> 30) & 0x1ff, true);
    if (!pd) return false;
    uint64_t* pt = next_table(pd, (virtual_address >> 21) & 0x1ff, true);
    if (!pt) return false;
    const size_t idx = (virtual_address >> 12) & 0x1ff;
    if ((pt[idx] & kPagePresent) != 0) return false;
    pt[idx] = (physical_address & kAddrMask) | kPagePresent | (flags & (kPageWrite | kPageUser | kPageNoExecute));
    return true;
}
bool add_user_page_flags(VmSpace& space, uint64_t address, uint64_t flags) {
    uint64_t* pdpt = next_table(space.pml4_virtual, (address >> 39) & 0x1ff, false);
    if (!pdpt) return false;
    uint64_t* pd = next_table(pdpt, (address >> 30) & 0x1ff, false);
    if (!pd) return false;
    uint64_t* pt = next_table(pd, (address >> 21) & 0x1ff, false);
    if (!pt) return false;
    const size_t idx = (address >> 12) & 0x1ff;
    if ((pt[idx] & kPagePresent) == 0) return false;
    if ((flags & kPageNoExecute) == 0) {
        pt[idx] &= ~kPageNoExecute;
    }
    pt[idx] |= (flags & (kPageWrite | kPageUser | kPageNoExecute));
    return true;
}
RegionStatus map_region(VmSpace& space, uint64_t& address, uint64_t size, uint8_t access,
                        RegionPlacement) {
    if (!space.regions) return RegionStatus::invalid;
    if (!region::insert(*space.regions, address, address + size, access, true)) {
        return RegionStatus::occupied;
    }
    return RegionStatus::ok;
}
} // namespace vm

namespace {

struct [[gnu::packed]] Eh {
    uint32_t magic = 0x464c457fU;
    uint8_t elf_class = 2;
    uint8_t data = 1;
    uint8_t version = 1;
    uint8_t os_abi = elf::kOsAbiNative;
    uint8_t abi_version = 0;
    uint8_t pad[7] = {};
    uint16_t type = 2; // ET_EXEC
    uint16_t machine = 62; // EM_X86_64
    uint32_t version2 = 1;
    uint64_t entry = 0x400000;
    uint64_t phoff = 64;
    uint64_t shoff = 0;
    uint32_t flags = 0;
    uint16_t ehsize = 64;
    uint16_t phentsize = 56;
    uint16_t phnum = 0;
    uint16_t shentsize = 0;
    uint16_t shnum = 0;
    uint16_t shstrndx = 0;
};

struct [[gnu::packed]] Ph {
    uint32_t type = 1; // PT_LOAD
    uint32_t flags = 5; // PF_R | PF_X
    uint64_t offset = 0;
    uint64_t vaddr = 0x400000;
    uint64_t paddr = 0;
    uint64_t filesz = 0;
    uint64_t memsz = 0;
    uint64_t align = 4096;
};

static_assert(sizeof(Eh) == 64 && sizeof(Ph) == 56, "ELF64 header sizes");

struct BufferReader {
    const uint8_t* data;
    size_t size;
    size_t fail_after_offset = ~size_t(0);
};

bool read_buf(void* ctx, uint64_t offset, void* dst, size_t count) {
    auto* r = static_cast<BufferReader*>(ctx);
    if (offset > r->fail_after_offset || count > r->size || offset > r->size - count) {
        return false;
    }
    std::memcpy(dst, r->data + offset, count);
    return true;
}

std::vector<uint8_t> build_elf(const Eh& eh_in, const std::vector<Ph>& phs,
                               size_t extra_offset = 0, const std::vector<uint8_t>& payload = {}) {
    Eh eh = eh_in;
    eh.phnum = static_cast<uint16_t>(phs.size());
    size_t total = 64 + phs.size() * 56;
    if (!payload.empty() && extra_offset + payload.size() > total) {
        total = extra_offset + payload.size();
    }
    std::vector<uint8_t> img(total, 0);
    std::memcpy(img.data(), &eh, sizeof(eh));
    for (size_t i = 0; i < phs.size(); ++i) {
        std::memcpy(img.data() + 64 + i * 56, &phs[i], sizeof(Ph));
    }
    if (!payload.empty()) {
        std::memcpy(img.data() + extra_offset, payload.data(), payload.size());
    }
    return img;
}

bool try_load(const std::vector<uint8_t>& img, elf::LoadResult& res, elf::LoadFailure& fail,
              const elf::LinuxStartup* linux_startup = nullptr, bool with_regions = false,
              size_t fail_read_after = ~size_t(0), uint64_t* out_pages_delta = nullptr) {
    const uint64_t before = memory::free_page_count();
    bool ok = false;
    {
        SpaceFixture fx(with_regions);
        BufferReader reader{img.data(), img.size(), fail_read_after};
        const char* argv[] = {"testprog", "arg1"};
        ok = elf::load_user_image(read_buf, &reader, img.size(), fx.space, 2, argv, res, fail, linux_startup);
    }
    const uint64_t after = memory::free_page_count();
    if (out_pages_delta != nullptr) {
        *out_pages_delta = before - after;
    } else {
        check(after == before, "zero leaked physical pages after load/failure");
    }
    return ok;
}

void test_valid_native_and_pie() {
    // Valid native ET_EXEC with RX text + RW data + zeroed .bss.
    std::vector<uint8_t> payload(0x2000, 0);
    payload[0] = 0xc3; // ret
    payload[0x1000] = 0x5a;
    payload[0x1001] = 0xa5;
    Eh eh;
    eh.entry = 0x400000;
    std::vector<Ph> phs = {
        {1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000},   // RX
        {1, 6, 0x2000, 0x401000, 0, 0x10, 0x1800, 0x1000},   // RW + .bss
    };
    auto img = build_elf(eh, phs, 0x1000, payload);
    const uint64_t before = memory::free_page_count();
    {
        SpaceFixture fx;
        BufferReader reader{img.data(), img.size()};
        const char* argv[] = {"app", "hi"};
        elf::LoadResult res = {};
        elf::LoadFailure fail = elf::LoadFailure::none;
        check(elf::load_user_image(read_buf, &reader, img.size(), fx.space, 2, argv, res, fail),
              "valid native ET_EXEC loads");
        check(res.entry_point == 0x400000 && res.image_base == 0x400000 && res.accepted_argc == 2,
              "native ET_EXEC metadata matches");
        check(read_user_byte(fx.space, 0x400000) == 0xc3, "text byte loaded");
        check(read_user_byte(fx.space, 0x401000) == 0x5a && read_user_byte(fx.space, 0x401001) == 0xa5,
              "data bytes loaded");
        check(read_user_byte(fx.space, 0x402700) == 0x00, ".bss page zeroed");
        check((lookup_pte(fx.space, 0x400000) & vm::kPageNoExecute) == 0 &&
                  (lookup_pte(fx.space, 0x400000) & vm::kPageWrite) == 0,
              "text page is RX");
        check((lookup_pte(fx.space, 0x401000) & vm::kPageNoExecute) != 0 &&
                  (lookup_pte(fx.space, 0x401000) & vm::kPageWrite) != 0,
              "data page is RW NX");
    }
    check(memory::free_page_count() == before, "native ET_EXEC frees all pages");

    // Valid PIE ET_DYN where RX text and RO data share one page (union flags stay RX, no W).
    Eh pie;
    pie.type = 3; // ET_DYN
    pie.entry = 0x100;
    std::vector<Ph> pie_phs = {
        {1, 5, 0x1100, 0x100, 0, 0x100, 0x100, 0x1000}, // RX
        {1, 4, 0x1300, 0x300, 0, 0x100, 0x100, 0x1000}, // RO same page
    };
    auto pie_img = build_elf(pie, pie_phs, 0x1000, payload);
    const uint64_t pie_before = memory::free_page_count();
    {
        SpaceFixture fx;
        BufferReader reader{pie_img.data(), pie_img.size()};
        elf::LoadResult res = {};
        elf::LoadFailure fail = elf::LoadFailure::none;
        check(elf::load_user_image(read_buf, &reader, pie_img.size(), fx.space, 0, nullptr, res, fail),
              "valid PIE ET_DYN with shared RX+RO page loads");
        check(res.load_bias == vm::kUserBase && res.entry_point == vm::kUserBase + 0x100,
              "PIE load_bias and entry_point");
        const uint64_t pte = lookup_pte(fx.space, vm::kUserBase);
        check((pte & vm::kPagePresent) != 0 && (pte & vm::kPageNoExecute) == 0 && (pte & vm::kPageWrite) == 0,
              "shared RX+RO page stays executable and read-only");
    }
    check(memory::free_page_count() == pie_before, "PIE ET_DYN frees all pages");
}

struct InterpCtx {
    std::vector<uint8_t> image;
    bool called = false;
    bool return_bad = false;
};

bool interp_provider(void* ctx, const char* path, elf::InterpreterSource& out, elf::LoadFailure& fail) {
    auto* ic = static_cast<InterpCtx*>(ctx);
    ic->called = true;
    if (std::strcmp(path, "/lib/ld.so") != 0 || ic->return_bad) {
        fail = elf::LoadFailure::missing_interpreter;
        return false;
    }
    static BufferReader interp_reader;
    interp_reader = BufferReader{ic->image.data(), ic->image.size()};
    out = {read_buf, &interp_reader, ic->image.size()};
    return true;
}

void test_valid_linux_static_and_dynamic() {
    // Build a minimal interpreter ET_DYN image.
    std::vector<uint8_t> code(0x1000, 0x90);
    Eh interp_eh;
    interp_eh.os_abi = 0; // System V
    interp_eh.type = 3;   // ET_DYN
    interp_eh.entry = 0x100;
    std::vector<Ph> interp_phs = {
        {1, 5, 0x1000, 0x0, 0, 0x200, 0x200, 0x1000},
    };
    InterpCtx ic;
    ic.image = build_elf(interp_eh, interp_phs, 0x1000, code);

    // Main Linux ET_EXEC with PT_PHDR and PT_INTERP.
    const char interp_path[] = "/lib/ld.so";
    std::vector<uint8_t> main_payload(0x1000, 0);
    std::memcpy(main_payload.data(), interp_path, sizeof(interp_path));
    main_payload[0x100] = 0xc3;

    Eh main_eh;
    main_eh.os_abi = 3; // GNU
    main_eh.type = 2;   // ET_EXEC
    main_eh.entry = 0x400100;
    std::vector<Ph> main_phs = {
        {6, 4, 64, 0x400040, 0, 224, 224, 8},                              // PT_PHDR
        {3, 4, 0x1000, 0x400000, 0, sizeof(interp_path), sizeof(interp_path), 1}, // PT_INTERP
        {1, 5, 0x1000, 0x400000, 0, 0x200, 0x200, 0x1000},                 // RX
    };
    auto main_img = build_elf(main_eh, main_phs, 0x1000, main_payload);
    const char* envp[] = {"FOO=bar"};
    elf::LinuxStartup ls = {envp, 1, "/bin/dyn", 0, 0, 0, 0, interp_provider, &ic};

    const uint64_t before = memory::free_page_count();
    {
        SpaceFixture fx(true);
        BufferReader reader{main_img.data(), main_img.size()};
        const char* argv[] = {"dyn"};
        elf::LoadResult res = {};
        elf::LoadFailure fail = elf::LoadFailure::none;
        check(elf::load_user_image(read_buf, &reader, main_img.size(), fx.space, 1, argv, res, fail, &ls),
              "valid Linux dynamic ELF loads");
        check(ic.called && res.entry_point == 0x40000100ULL, "starts at interpreter entry");
        // Walk auxv from stack: argc, argv[0], NULL, envp[0], NULL, then (type, val) pairs.
        uint64_t sp = res.stack_pointer;
        check(read_user_u64(fx.space, sp) == 1, "Linux stack argc == 1");
        sp += 8 + 8 + 8 + 8 + 8;
        bool saw_phdr = false, saw_base = false, saw_entry = false, saw_random = false;
        for (int i = 0; i < 32; ++i) {
            const uint64_t tag = read_user_u64(fx.space, sp + i * 16);
            const uint64_t val = read_user_u64(fx.space, sp + i * 16 + 8);
            if (tag == 0) break;
            if (tag == 3) saw_phdr = (val == 0x400040);
            if (tag == 7) saw_base = (val == 0x40000000ULL);
            if (tag == 9) saw_entry = (val == 0x400100);
            if (tag == 25) saw_random = (val != 0);
        }
        check(saw_phdr && saw_base && saw_entry && saw_random, "Linux auxv carries PHDR/BASE/ENTRY/RANDOM");
    }
    check(memory::free_page_count() == before, "Linux dynamic ELF frees all pages");

    // Static Linux ELF (no PT_INTERP).
    std::vector<Ph> static_phs = {{1, 5, 0x1000, 0x400000, 0, 0x200, 0x200, 0x1000}};
    auto static_img = build_elf(main_eh, static_phs, 0x1000, main_payload);
    elf::LoadResult res = {};
    elf::LoadFailure fail = elf::LoadFailure::none;
    elf::LinuxStartup ls_static = {envp, 1, "/bin/stat", 0, 0, 0, 0, nullptr, nullptr};
    check(try_load(static_img, res, fail, &ls_static, true), "valid Linux static ELF loads");
    check(res.entry_point == 0x400100, "static Linux ELF starts at main entry");
}

void test_malformed_corpus() {
    elf::LoadResult res = {};
    elf::LoadFailure fail = elf::LoadFailure::none;
    std::vector<uint8_t> code(0x1000, 0);

    // Malformed headers.
    auto bad_case = [&](const Eh& eh, const std::vector<Ph>& phs, const char* why,
                        elf::LoadFailure expect_fail = elf::LoadFailure::bad_header) {
        auto img = build_elf(eh, phs, 0x1000, code);
        fail = elf::LoadFailure::none;
        check(!try_load(img, res, fail), why);
        check(fail == expect_fail, why);
    };

    Eh e;
    std::vector<Ph> ok_ph = {{1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000}};
    { Eh b = e; b.magic = 0x12345678; bad_case(b, ok_ph, "bad magic"); }
    { Eh b = e; b.elf_class = 1; bad_case(b, ok_ph, "32-bit class"); }
    { Eh b = e; b.data = 2; bad_case(b, ok_ph, "big-endian"); }
    { Eh b = e; b.machine = 3; bad_case(b, ok_ph, "wrong e_machine"); }
    { Eh b = e; b.type = 1; bad_case(b, ok_ph, "wrong e_type"); }
    { Eh b = e; b.phentsize = 32; bad_case(b, ok_ph, "bad e_phentsize"); }
    { Eh b = e; b.phoff = 0xffffffff00ULL; bad_case(b, ok_ph, "phoff past EOF"); }
    {
        auto img = build_elf(e, {}, 0, {});
        check(!try_load(img, res, fail) && fail == elf::LoadFailure::bad_header, "phnum == 0");
    }
    {
        Eh b = e;
        b.phnum = 65;
        std::vector<uint8_t> small(64, 0);
        std::memcpy(small.data(), &b, sizeof(b));
        check(!try_load(small, res, fail) && fail == elf::LoadFailure::bad_header, "phnum > 64");
    }

    // Truncated reader.
    {
        auto img = build_elf(e, ok_ph, 0x1000, code);
        check(!try_load(img, res, fail, nullptr, false, 32) && fail == elf::LoadFailure::truncated,
              "truncated header read");
    }

    // Malformed segments.
    auto bad_seg = [&](const Eh& eh, const std::vector<Ph>& phs, const char* why) {
        auto img = build_elf(eh, phs, 0x1000, code);
        fail = elf::LoadFailure::none;
        check(!try_load(img, res, fail) && fail == elf::LoadFailure::bad_segment, why);
    };
    bad_seg(e, {{1, 5, 0x1000, 0x400000, 0, 0x200, 0x100, 0x1000}}, "filesz > memsz");
    bad_seg(e, {{1, 5, 0x1000, 0x400000, 0, 0, 0, 0x1000}}, "memsz == 0");
    bad_seg(e, {{1, 5, 0x1000, 0x400000, 0, 0x100, ~uint64_t(0) - 0x100, 0x1000}}, "vaddr + memsz wrap");
    {
        Eh pie = e;
        pie.type = 3;
        pie.entry = 0x100;
        bad_seg(pie, {{1, 5, 0x1000, ~uint64_t(0) - 0x100, 0, 0x100, 0x100, 0x1000}},
                "ET_DYN vaddr + load_bias wrap");
        pie.entry = ~uint64_t(0) - 0x100;
        bad_seg(pie, {{1, 5, 0x1000, 0x0, 0, 0x200, 0x200, 0x1000}},
                "ET_DYN entry + load_bias wrap");
    }
    bad_seg(e, {{1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 3000}}, "non-power-of-two align");
    bad_seg(e, {{1, 5, 0x1100, 0x400000, 0, 0x100, 0x100, 0x1000}}, "offset/vaddr align mismatch");
    bad_seg(e, {{1, 7, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000}}, "W^X single segment");
    bad_seg(e, {{1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000},
                {1, 6, 0x1200, 0x400200, 0, 0x100, 0x100, 0x1000}},
            "W^X union across overlapping segments");
    bad_seg(e, {{1, 5, 0x1000, 0x1000, 0, 0x100, 0x100, 0x1000}}, "below kUserFloor");
    bad_seg(e, {{1, 5, 0x1000, vm::kUserStackGuardBottom, 0, 0x100, 0x100, 0x1000}},
            "above kUserStackGuardBottom");
    {
        Eh ne = e;
        ne.entry = 0x500000;
        bad_seg(ne, {{1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000}}, "entry outside executable segment");
    }

    // Native PT_INTERP offset + file_size wrap-around regression (must not read or crash).
    {
        std::vector<Ph> phs = {
            {3, 4, ~uint64_t(0) - 4, 0, 0, 16, 16, 1},
            {1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000},
        };
        auto img = build_elf(e, phs, 0x1000, code);
        check(try_load(img, res, fail) && res.interpreter_address == 0,
              "native PT_INTERP offset wrap ignored safely");
    }

    // Malformed Linux PT_INTERP cases.
    Eh le = e;
    le.os_abi = 3;
    elf::LinuxStartup ls = {nullptr, 0, "/bin/bad", 0, 0, 0, 0, nullptr, nullptr};
    auto bad_linux = [&](const std::vector<Ph>& phs, const std::vector<uint8_t>& pay, const char* why) {
        auto img = build_elf(le, phs, 0x1000, pay);
        fail = elf::LoadFailure::none;
        check(!try_load(img, res, fail, &ls, true), why);
    };
    {
        std::vector<uint8_t> no_nul(0x1000, 'a');
        no_nul[0] = '/';
        bad_linux({{3, 4, 0x1000, 0, 0, 8, 8, 1}, {1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000}},
                  no_nul, "Linux PT_INTERP missing NUL");
    }
    {
        std::vector<uint8_t> rel(0x1000, 0);
        std::memcpy(rel.data(), "lib/ld.so", 10);
        bad_linux({{3, 4, 0x1000, 0, 0, 10, 10, 1}, {1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000}},
                  rel, "Linux PT_INTERP relative path");
    }
    {
        std::vector<uint8_t> ok_i(0x1000, 0);
        std::memcpy(ok_i.data(), "/lib/ld.so", 11);
        bad_linux({{3, 4, 0x1000, 0, 0, 600, 600, 1}, {1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000}},
                  ok_i, "Linux PT_INTERP > 512");
        bad_linux({{3, 4, 0x1000, 0, 0, 11, 11, 1}, {3, 4, 0x1000, 0, 0, 11, 11, 1},
                   {1, 5, 0x1000, 0x400000, 0, 0x100, 0x100, 0x1000}},
                  ok_i, "Linux duplicate PT_INTERP");
    }
}

void test_mid_load_oom_zero_leak() {
    // Re-initialize physical memory with a tiny pool so multi-page PT_LOAD runs out mid-load.
    constexpr uint64_t kTinyPages = 8;
    constexpr uint64_t kBase = 0x10000000;
    void* tiny_ram = std::aligned_alloc(memory::kPageSize, kTinyPages * memory::kPageSize);
    check(tiny_ram != nullptr, "tiny RAM allocated");
    boot::MemoryRegion map[1] = {{kBase, kTinyPages * memory::kPageSize, boot::MemoryRegionType::usable}};
    boot::BootInfo info = {};
    info.hhdm_offset = reinterpret_cast<uint64_t>(tiny_ram) - kBase;
    info.memory_map = map;
    info.memory_map_entries = 1;
    g_hhdm = info.hhdm_offset;
    memory::initialize(info);
    check(memory::free_page_count() == kTinyPages, "tiny RAM ready");

    std::vector<uint8_t> big(0x1000, 0);
    Eh eh;
    eh.entry = 0x400000;
    std::vector<Ph> phs = {{1, 5, 0x1000, 0x400000, 0, 0x100, 16 * 0x1000, 0x1000}};
    auto img = build_elf(eh, phs, 0x1000, big);
    elf::LoadResult res = {};
    elf::LoadFailure fail = elf::LoadFailure::none;
    check(!try_load(img, res, fail) && fail == elf::LoadFailure::out_of_memory,
          "mid-load OOM reports out_of_memory and leaks zero pages");
    std::free(tiny_ram);
}

} // namespace

int main() {
    constexpr uint64_t kPages = 256;
    constexpr uint64_t kBase = 0x10000000;
    void* ram = std::aligned_alloc(memory::kPageSize, kPages * memory::kPageSize);
    check(ram != nullptr, "host RAM allocated");
    boot::MemoryRegion map[1] = {{kBase, kPages * memory::kPageSize, boot::MemoryRegionType::usable}};
    boot::BootInfo info = {};
    info.hhdm_offset = reinterpret_cast<uint64_t>(ram) - kBase;
    info.memory_map = map;
    info.memory_map_entries = 1;
    g_hhdm = info.hhdm_offset;
    memory::initialize(info);
    check(memory::ready(), "physical memory ready");

    test_valid_native_and_pie();
    test_valid_linux_static_and_dynamic();
    test_malformed_corpus();
    test_mid_load_oom_zero_leak();

    std::free(ram);
    std::printf("elf-loader-test: PASS (%d checks)\n", g_checks);
    return 0;
}
