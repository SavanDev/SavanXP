// Host tests for the shared-library loader (system/loader/ldso.c) over an
// in-memory VFS and mmap-backed SXN mock tracking open fds, sections, and views:
// DT_NEEDED loading, R_X86_64_{RELATIVE,64,GLOB_DAT,JUMP_SLOT} relocations
// against DT_HASH and DT_GNU_HASH, STB_WEAK vs strong precedence, diamond
// deduplication, missing library / unresolved symbol / malformed ELF rollbacks
// with zero leaks, and sx_loader_open (dlopen RTLD_LOCAL) isolation.
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "loader/loader.h"
#include "savanxp/ldso.h"
#include "sxn/sxn.h"

/* Satisfied by ldso.c */
unsigned long sx_image_base = 0;

static int g_checks = 0;
static char g_last_report[2048];
static size_t g_last_report_len = 0;

static void check(int ok, const char* why) {
    ++g_checks;
    if (!ok) {
        fprintf(stderr, "ldso-test: FAIL %s\n", why);
        exit(1);
    }
}

static void clear_report(void) {
    g_last_report[0] = '\0';
    g_last_report_len = 0;
}

void sx_loader_report(const char* text, unsigned long length) {
    size_t copy = length;
    if (g_last_report_len + copy >= sizeof(g_last_report)) {
        copy = sizeof(g_last_report) - 1 - g_last_report_len;
    }
    if (copy > 0) {
        memcpy(g_last_report + g_last_report_len, text, copy);
        g_last_report_len += copy;
        g_last_report[g_last_report_len] = '\0';
    }
}

/* ---- In-memory VFS + SXN mock with strict leak tracking ----------------- */

typedef struct {
    char path[128];
    uint8_t* data;
    size_t size;
} FakeFile;

#define MAX_FILES 32
static FakeFile g_files[MAX_FILES];
static int g_file_count = 0;

typedef struct {
    int in_use;
    int is_dir;
    int file_idx;
    size_t offset;
    int dir_cursor;
} FakeFd;

#define MAX_FDS 64
static FakeFd g_fds[MAX_FDS];
static int g_open_fds = 0;

typedef struct {
    int in_use;
    int is_file;
    int file_idx;
    size_t offset;
    size_t length;
} FakeSection;

#define MAX_SECTIONS 128
static FakeSection g_sections[MAX_SECTIONS];
static int g_open_sections = 0;

typedef struct {
    int in_use;
    uint8_t* addr;
    size_t length;
} FakeView;

#define MAX_VIEWS 128
static FakeView g_views[MAX_VIEWS];
static int g_mapped_views = 0;

/* Reserve a contiguous 64 MiB virtual arena per loaded library slot so segment
 * requests with explicit bias-relative addresses land contiguously without
 * colliding with anything else in the host address space. */
static uint8_t* g_arena = NULL;
static size_t g_arena_size = 64u * 1024u * 1024u;
static size_t g_arena_next = 0;

static void init_arena(void) {
    if (g_arena == NULL) {
        g_arena = (uint8_t*)mmap(NULL, g_arena_size, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        check(g_arena != MAP_FAILED, "reserve loader arena");
    }
    g_arena_next = 0;
}

static void add_file(const char* path, const uint8_t* data, size_t size) {
    check(g_file_count < MAX_FILES, "file table room");
    FakeFile* f = &g_files[g_file_count++];
    strncpy(f->path, path, sizeof(f->path) - 1);
    f->data = (uint8_t*)malloc(size ? size : 1);
    check(f->data != NULL, "alloc fake file");
    if (size) memcpy(f->data, data, size);
    f->size = size;
}

static void free_files(void) {
    for (int i = 0; i < g_file_count; ++i) {
        free(g_files[i].data);
        g_files[i].data = NULL;
    }
    g_file_count = 0;
}

static int find_file_idx(const char* path) {
    for (int i = 0; i < g_file_count; ++i) {
        if (strcmp(g_files[i].path, path) == 0) return i;
    }
    return -1;
}

static long mock_sxn_open_file(const char* path, unsigned flags) {
    (void)flags;
    int idx = find_file_idx(path);
    if (idx < 0) return -SAVANXP_ENOENT;
    for (int i = 3; i < MAX_FDS; ++i) {
        if (!g_fds[i].in_use) {
            g_fds[i] = (FakeFd){.in_use = 1, .is_dir = 0, .file_idx = idx, .offset = 0};
            ++g_open_fds;
            return i;
        }
    }
    return -SAVANXP_ENOMEM;
}

static long mock_sxn_open_directory(const char* path) {
    if (strcmp(path, "/lib") != 0) return -SAVANXP_ENOENT;
    for (int i = 3; i < MAX_FDS; ++i) {
        if (!g_fds[i].in_use) {
            g_fds[i] = (FakeFd){.in_use = 1, .is_dir = 1, .file_idx = -1, .dir_cursor = 0};
            ++g_open_fds;
            return i;
        }
    }
    return -SAVANXP_ENOMEM;
}

static long mock_sxn_read_directory(long fd, struct sxn_directory_entry* entry) {
    if (fd < 3 || fd >= MAX_FDS || !g_fds[fd].in_use || !g_fds[fd].is_dir) return -SAVANXP_EBADF;
    while (g_fds[fd].dir_cursor < g_file_count) {
        const char* path = g_files[g_fds[fd].dir_cursor++].path;
        if (strncmp(path, "/lib/", 5) == 0) {
            memset(entry, 0, sizeof(*entry));
            strncpy(entry->name, path + 5, sizeof(entry->name) - 1);
            entry->info.type = SXN_FILE_TYPE_FILE;
            return 1;
        }
    }
    return 0;
}

static long mock_sxn_read(long fd, void* buffer, unsigned long count) {
    if (fd < 3 || fd >= MAX_FDS || !g_fds[fd].in_use || g_fds[fd].is_dir) return -SAVANXP_EBADF;
    FakeFd* f = &g_fds[fd];
    FakeFile* file = &g_files[f->file_idx];
    if (f->offset >= file->size) return 0;
    size_t avail = file->size - f->offset;
    size_t n = count < avail ? count : avail;
    memcpy(buffer, file->data + f->offset, n);
    f->offset += n;
    return (long)n;
}

static long mock_sxn_close(long handle) {
    if (handle >= 1000 && handle < 1000 + MAX_SECTIONS) {
        int s = (int)(handle - 1000);
        if (!g_sections[s].in_use) return -SAVANXP_EBADF;
        g_sections[s].in_use = 0;
        --g_open_sections;
        return 0;
    }
    if (handle >= 3 && handle < MAX_FDS && g_fds[handle].in_use) {
        g_fds[handle].in_use = 0;
        --g_open_fds;
        return 0;
    }
    return -SAVANXP_EBADF;
}

static long mock_sxn_section_open_range(long fd, unsigned long offset, unsigned long length, unsigned flags) {
    (void)flags;
    if (fd < 3 || fd >= MAX_FDS || !g_fds[fd].in_use || g_fds[fd].is_dir) return -SAVANXP_EBADF;
    FakeFile* file = &g_files[g_fds[fd].file_idx];
    size_t span = length ? length : file->size;
    if (offset > file->size || span > file->size - offset) return -SAVANXP_EINVAL;
    for (int i = 0; i < MAX_SECTIONS; ++i) {
        if (!g_sections[i].in_use) {
            g_sections[i] = (FakeSection){.in_use = 1, .is_file = 1, .file_idx = g_fds[fd].file_idx,
                                          .offset = offset, .length = span};
            ++g_open_sections;
            return 1000 + i;
        }
    }
    return -SAVANXP_ENOMEM;
}

static long mock_sxn_section_create(unsigned long size, unsigned flags) {
    (void)flags;
    if (size == 0) return -SAVANXP_EINVAL;
    size_t rounded = (size + 4095u) & ~4095u;
    for (int i = 0; i < MAX_SECTIONS; ++i) {
        if (!g_sections[i].in_use) {
            g_sections[i] = (FakeSection){.in_use = 1, .is_file = 0, .file_idx = -1,
                                          .offset = 0, .length = rounded};
            ++g_open_sections;
            return 1000 + i;
        }
    }
    return -SAVANXP_ENOMEM;
}

static long mock_sxn_map_view_at(long section, unsigned long base, unsigned flags) {
    (void)flags;
    if (section < 1000 || section >= 1000 + MAX_SECTIONS) return -SAVANXP_EBADF;
    FakeSection* s = &g_sections[section - 1000];
    if (!s->in_use) return -SAVANXP_EBADF;
    size_t map_len = (s->length + 4095u) & ~4095u;
    if (map_len == 0) map_len = 4096u;
    uint8_t* addr = NULL;
    if (base == 0) {
        size_t stride = 0x100000u; /* 1 MiB slot per library bias */
        if (map_len > stride) stride = (map_len + 0xfffffu) & ~0xfffffu;
        check(g_arena_next + stride <= g_arena_size, "arena capacity");
        addr = g_arena + g_arena_next;
        g_arena_next += stride;
    } else {
        addr = (uint8_t*)(uintptr_t)base;
    }
    memset(addr, 0, map_len);
    if (s->is_file) {
        FakeFile* file = &g_files[s->file_idx];
        memcpy(addr, file->data + s->offset, s->length);
    }
    for (int i = 0; i < MAX_VIEWS; ++i) {
        if (!g_views[i].in_use) {
            g_views[i] = (FakeView){.in_use = 1, .addr = addr, .length = map_len};
            ++g_mapped_views;
            return (long)(uintptr_t)addr;
        }
    }
    return -SAVANXP_ENOMEM;
}

static long mock_sxn_unmap_view(unsigned long base) {
    uint8_t* addr = (uint8_t*)(uintptr_t)base;
    for (int i = 0; i < MAX_VIEWS; ++i) {
        if (g_views[i].in_use && g_views[i].addr == addr) {
            g_views[i].in_use = 0;
            --g_mapped_views;
            return 0;
        }
    }
    return -SAVANXP_EINVAL;
}

long sxn_trap4(unsigned long num, unsigned long a1, unsigned long a2, unsigned long a3, unsigned long a4) {
    switch (num) {
    case SXN_SYS_SECTION_OPEN_RANGE:
        return mock_sxn_section_open_range((long)a1, a2, a3, (unsigned)a4);
    default:
        return -SAVANXP_ENOSYS;
    }
}

long sxn_trap(unsigned long num, unsigned long a1, unsigned long a2, unsigned long a3) {
    switch (num) {
    case SXN_SYS_OPEN_FILE: return mock_sxn_open_file((const char*)(uintptr_t)a1, (unsigned)a2);
    case SXN_SYS_OPEN_DIRECTORY: return mock_sxn_open_directory((const char*)(uintptr_t)a1);
    case SXN_SYS_READ_DIRECTORY: return mock_sxn_read_directory((long)a1, (struct sxn_directory_entry*)(uintptr_t)a2);
    case SXN_SYS_READ: return mock_sxn_read((long)a1, (void*)(uintptr_t)a2, a3);
    case SXN_SYS_CLOSE: return mock_sxn_close((long)a1);
    case SXN_SYS_SECTION_CREATE: return mock_sxn_section_create(a1, (unsigned)a2);
    case SXN_SYS_MAP_VIEW_AT: return mock_sxn_map_view_at((long)a1, a2, (unsigned)a3);
    case SXN_SYS_UNMAP_VIEW: return mock_sxn_unmap_view(a1);
    default: return -SAVANXP_ENOSYS;
    }
}

/* ---- Minimal ELF64 shared-object builder -------------------------------- */

typedef struct {
    unsigned char e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Ehdr;

typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Phdr;

typedef struct {
    uint32_t st_name;
    unsigned char st_info, st_other;
    uint16_t st_shndx;
    uint64_t st_value, st_size;
} Sym;

typedef struct {
    uint64_t r_offset, r_info;
    int64_t r_addend;
} Rela;

typedef struct {
    int64_t d_tag;
    uint64_t d_val;
} Dyn;

typedef struct {
    const char* name;
    uint64_t value;
    uint8_t bind;  /* 1=STB_GLOBAL, 2=STB_WEAK */
    uint16_t shndx; /* 0=SHN_UNDEF, 1=defined */
} SymSpec;

typedef struct {
    uint64_t offset; /* vaddr inside RW segment (relative to 0x1000) */
    uint32_t sym_idx;
    uint32_t type;
    int64_t addend;
} RelSpec;

static size_t build_so(uint8_t* out, size_t cap,
                       const char** needed, int n_needed,
                       const SymSpec* syms, int n_syms,
                       const RelSpec* relas, int n_relas,
                       int use_gnu_hash) {
    memset(out, 0, cap);
    /* Page 0 (0x0000): ELF headers + PT_LOAD RX + strtab + symtab + hash + rela + dyn
     * Page 1 (0x1000): PT_LOAD RW (target of relocations) */
    size_t pos = 0x200;
    uint64_t strtab_off = pos;
    out[pos++] = '\0';
    uint32_t needed_off[8] = {};
    for (int i = 0; i < n_needed; ++i) {
        needed_off[i] = (uint32_t)(pos - strtab_off);
        size_t l = strlen(needed[i]) + 1;
        memcpy(out + pos, needed[i], l);
        pos += l;
    }
    uint32_t sym_name_off[16] = {};
    for (int i = 0; i < n_syms; ++i) {
        sym_name_off[i] = (uint32_t)(pos - strtab_off);
        size_t l = strlen(syms[i].name) + 1;
        memcpy(out + pos, syms[i].name, l);
        pos += l;
    }
    uint64_t strsz = pos - strtab_off;
    pos = (pos + 7u) & ~7u;

    uint64_t symtab_off = pos;
    /* Symbol 0: STN_UNDEF */
    pos += sizeof(Sym);
    for (int i = 0; i < n_syms; ++i) {
        Sym s = {
            .st_name = sym_name_off[i],
            .st_info = (unsigned char)((syms[i].bind << 4) | 2u), /* STT_FUNC */
            .st_shndx = syms[i].shndx,
            .st_value = syms[i].value,
            .st_size = 8,
        };
        memcpy(out + pos, &s, sizeof(s));
        pos += sizeof(s);
    }
    pos = (pos + 7u) & ~7u;

    uint64_t hash_off = pos;
    uint32_t total_syms = (uint32_t)(n_syms + 1);
    if (!use_gnu_hash) {
        /* DT_HASH: nbucket=1, nchain=total_syms */
        uint32_t hdr[2] = {1u, total_syms};
        memcpy(out + pos, hdr, sizeof(hdr));
        pos += 8 + (1 + total_syms) * 4;
    } else {
        /* DT_GNU_HASH: nbuckets=1, symoffset=1, bloom_size=1, bloom_shift=0 */
        uint32_t hdr[4] = {1u, 1u, 1u, 0u};
        memcpy(out + pos, hdr, sizeof(hdr));
        pos += 16;
        uint64_t bloom = ~0ULL;
        memcpy(out + pos, &bloom, 8);
        pos += 8;
        uint32_t bucket = n_syms > 0 ? 1u : 0u;
        memcpy(out + pos, &bucket, 4);
        pos += 4;
        for (int i = 0; i < n_syms; ++i) {
            uint32_t chain = (i == n_syms - 1) ? 1u : 0u; /* bit 0 stops chain */
            memcpy(out + pos, &chain, 4);
            pos += 4;
        }
    }
    pos = (pos + 7u) & ~7u;

    uint64_t rela_off = pos;
    for (int i = 0; i < n_relas; ++i) {
        Rela r = {
            .r_offset = relas[i].offset,
            .r_info = ((uint64_t)relas[i].sym_idx << 32) | relas[i].type,
            .r_addend = relas[i].addend,
        };
        memcpy(out + pos, &r, sizeof(r));
        pos += sizeof(r);
    }
    uint64_t relasz = (uint64_t)n_relas * sizeof(Rela);
    pos = (pos + 7u) & ~7u;

    uint64_t dyn_off = pos;
    Dyn dyns[32];
    int nd = 0;
    for (int i = 0; i < n_needed; ++i) dyns[nd++] = (Dyn){1, needed_off[i]}; /* DT_NEEDED */
    dyns[nd++] = (Dyn){5, strtab_off};
    dyns[nd++] = (Dyn){10, strsz};
    dyns[nd++] = (Dyn){6, symtab_off};
    dyns[nd++] = (Dyn){use_gnu_hash ? 0x6ffffef5 : 4, hash_off};
    if (relasz > 0) {
        dyns[nd++] = (Dyn){7, rela_off};
        dyns[nd++] = (Dyn){8, relasz};
    }
    dyns[nd++] = (Dyn){0, 0};
    memcpy(out + dyn_off, dyns, (size_t)nd * sizeof(Dyn));
    pos += (size_t)nd * sizeof(Dyn);
    check(pos <= 0x1000, "headers fit in page 0");

    Ehdr eh = {
        .e_ident = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0},
        .e_type = 3, /* ET_DYN */
        .e_machine = 62,
        .e_version = 1,
        .e_phoff = 64,
        .e_ehsize = 64,
        .e_phentsize = 56,
        .e_phnum = 3,
    };
    Phdr ph[3] = {
        {.p_type = 1, .p_flags = 5, .p_offset = 0, .p_vaddr = 0, .p_filesz = 0x1000, .p_memsz = 0x1000, .p_align = 0x1000},
        {.p_type = 1, .p_flags = 6, .p_offset = 0x1000, .p_vaddr = 0x1000, .p_filesz = 0x100, .p_memsz = 0x1000, .p_align = 0x1000},
        {.p_type = 2, .p_flags = 6, .p_offset = dyn_off, .p_vaddr = dyn_off, .p_filesz = (uint64_t)nd * sizeof(Dyn), .p_memsz = (uint64_t)nd * sizeof(Dyn), .p_align = 8},
    };
    memcpy(out, &eh, sizeof(eh));
    memcpy(out + 64, ph, sizeof(ph));
    return 0x1100;
}

int main(void) {
    init_arena();
    uint8_t buf[0x2000];
    char err[256];

    /* Adopt a minimal executable into slot 0 so runtime loads start at slot 1,
     * matching crt0's startup sequence (slot 0 stands for the global scope). */
    uint8_t* exe_page = (uint8_t*)mmap(NULL, 0x2000, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(exe_page != MAP_FAILED, "alloc dummy executable image");
    build_so(exe_page, 0x2000, NULL, 0, NULL, 0, NULL, 0, 0);
    sx_image_base = (unsigned long)(uintptr_t)exe_page;
    check(ldso_start() == 0, "ldso_start registers executable in slot 0");

    /* 1. Diamond: top -> left, right; left -> leaf (DT_GNU_HASH); right -> leaf.
     * Also tests STB_WEAK vs strong precedence and RELATIVE/64/GLOB_DAT/JUMP_SLOT. */
    SymSpec leaf_syms[] = {
        {"shared_val", 0x123, 1, 1},
        {"weak_fn", 0x111, 2, 1}, /* weak */
    };
    size_t n = build_so(buf, sizeof(buf), NULL, 0, leaf_syms, 2, NULL, 0, 1);
    add_file("/lib/libleaf.so.0.4", buf, n);

    const char* left_need[] = {"libleaf.so.0.4"};
    SymSpec left_syms[] = {
        {"left_fn", 0x222, 1, 1},
        {"weak_fn", 0x999, 1, 1}, /* strong overrides leaf's weak */
    };
    n = build_so(buf, sizeof(buf), left_need, 1, left_syms, 2, NULL, 0, 0);
    add_file("/lib/libleft.so.0.4", buf, n);

    const char* right_need[] = {"libleaf.so.0.4"};
    SymSpec right_syms[] = {
        {"shared_val", 0, 1, 0},
        {"right_fn", 0x333, 1, 1},
    };
    RelSpec right_rels[] = {
        {0x1000, 0, 8, 0x42},    /* R_X86_64_RELATIVE */
        {0x1008, 1, 1, 0x10},    /* R_X86_64_64 */
        {0x1010, 1, 6, 0},       /* R_X86_64_GLOB_DAT */
        {0x1018, 1, 7, 0},       /* R_X86_64_JUMP_SLOT */
    };
    n = build_so(buf, sizeof(buf), right_need, 1, right_syms, 2, right_rels, 4, 0);
    add_file("/lib/libright.so.0.4", buf, n);

    const char* top_need[] = {"libleft.so.0.4", "libright.so.0.4"};
    SymSpec top_syms[] = {
        {"shared_val", 0, 1, 0},
        {"weak_fn", 0, 1, 0},
        {"top_sym", 0x444, 1, 1},
    };
    n = build_so(buf, sizeof(buf), top_need, 2, top_syms, 3, NULL, 0, 0);
    add_file("/lib/libtop.so.0.4", buf, n);

    /* 2. Missing dependency library -> fails cleanly with zero leaked fds/sections/views. */
    const char* miss_need[] = {"libghost.so.0.4"};
    n = build_so(buf, sizeof(buf), miss_need, 1, NULL, 0, NULL, 0, 0);
    add_file("/lib/libmiss.so.0.4", buf, n);

    /* 3. Unresolved symbol library -> fails cleanly with zero leaked handles. */
    SymSpec bad_syms[] = {{"no_such_symbol", 0, 1, 0}};
    RelSpec bad_rels[] = {{0x1000, 1, 6, 0}};
    n = build_so(buf, sizeof(buf), NULL, 0, bad_syms, 1, bad_rels, 1, 0);
    add_file("/lib/libunresolved.so.0.4", buf, n);

    /* 4. Malformed ELF file. */
    const uint8_t junk[] = {0xde, 0xad, 0xbe, 0xef, 0, 0, 0, 0};
    add_file("/lib/libbad.so.0.4", junk, sizeof(junk));

    /* Test failure rollbacks FIRST (before loading valid diamond). */
    clear_report();
    void* h = sx_loader_open("/lib/libbad.so.0.4", 0, err, sizeof(err));
    check(h == NULL, "malformed .so rejected");
    check(g_open_fds == 0 && g_open_sections == 0 && g_mapped_views == 0,
          "malformed .so leaks zero fds/sections/views");

    clear_report();
    h = sx_loader_open("/lib/libmiss.so.0.4", 0, err, sizeof(err));
    check(h == NULL && strstr(err, "libghost") != NULL, "missing dependency names libghost");
    check(g_open_fds == 0 && g_open_sections == 0 && g_mapped_views == 0,
          "missing dep leaks zero fds/sections/views");

    clear_report();
    h = sx_loader_open("/lib/libunresolved.so.0.4", 0, err, sizeof(err));
    check(h == NULL && strstr(err, "no_such_symbol") != NULL, "unresolved symbol names symbol");
    check(g_open_fds == 0 && g_open_sections == 0 && g_mapped_views == 0,
          "unresolved symbol leaks zero fds/sections/views");

    /* Test valid diamond load (RTLD_LOCAL). */
    clear_report();
    void* top = sx_loader_open("/lib/libtop.so.0.4", 0, err, sizeof(err));
    check(top != NULL, "diamond libtop loads");
    check(g_open_fds == 0 && g_open_sections == 0, "valid load closes all temporary fds/sections");
    void* leaf = sx_loader_find("/lib/libleaf.so.0.4");
    void* left = sx_loader_find("/lib/libleft.so.0.4");
    void* right = sx_loader_find("/lib/libright.so.0.4");
    check(leaf != NULL && left != NULL && right != NULL, "diamond loads leaf, left, right");

    void* addr_val = NULL;
    void* addr_weak = NULL;
    void* addr_global = NULL;
    check(sx_loader_symbol(top, "shared_val", &addr_val) == 0 && addr_val != NULL,
          "shared_val resolved from DT_GNU_HASH leaf");
    check(sx_loader_symbol(top, "weak_fn", &addr_weak) == 0 && addr_weak != NULL,
          "weak_fn resolved in diamond");
    /* Verify strong definition in left won over weak in leaf. */
    void* left_weak = NULL;
    check(sx_loader_symbol(left, "weak_fn", &left_weak) == 0 && addr_weak == left_weak,
          "strong symbol overrides STB_WEAK");
    /* RTLD_LOCAL: global scope must NOT see top_sym. */
    check(sx_loader_symbol(NULL, "top_sym", &addr_global) == -2,
          "RTLD_LOCAL keeps top_sym out of global scope");
    sx_loader_make_global(top);
    check(sx_loader_symbol(NULL, "top_sym", &addr_global) == 0 && addr_global != NULL,
          "sx_loader_make_global publishes top_sym");

    /* Verify relocations written into libright's RW segment. */
    void* right_sym = NULL;
    check(sx_loader_symbol(right, "right_fn", &right_sym) == 0, "right_fn resolved");
    uintptr_t right_bias = (uintptr_t)right_sym - 0x333u;
    uint64_t* rw = (uint64_t*)(right_bias + 0x1000u);
    check(rw[0] == right_bias + 0x42u, "R_X86_64_RELATIVE applied");
    check(rw[1] == (uint64_t)(uintptr_t)addr_val + 0x10u, "R_X86_64_64 applied");
    check(rw[2] == (uint64_t)(uintptr_t)addr_val, "R_X86_64_GLOB_DAT applied");
    check(rw[3] == (uint64_t)(uintptr_t)addr_val, "R_X86_64_JUMP_SLOT applied");

    check(sx_loader_release(top) == 0, "sx_loader_release succeeds");

    free_files();
    munmap(exe_page, 0x2000);
    munmap(g_arena, g_arena_size);
    printf("ldso-test: PASS (%d checks)\n", g_checks);
    return 0;
}
