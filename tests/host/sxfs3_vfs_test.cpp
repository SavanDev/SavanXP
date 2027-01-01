/*
 * sxfs3_vfs_test.cpp -- the real VFS over the real SxFS v3 driver
 * (kernel/sxfs3.cpp, which runs libsxfs3) on the host.
 *
 * A volume made with libsxfs3 carries a file with three names: two in one
 * directory, one in another. The VFS must show them as one object (VFS-B):
 * every name resolves to the same vnode, a write through one is seen through
 * the others, enumeration lists each name, unlink and rename take away one
 * name and leave the file to the rest, and the last name of a held file
 * keeps it until the holder lets go.
 *
 * It also carries symbolic links: relative and absolute ones, one to a
 * directory, one dangling and two that point at each other. Lookups follow
 * them (a link to a directory mid-path too), the dangling one is ENOENT, the
 * loop ELOOP; readlink, lookup_nofollow, unlink and rename act on the link
 * itself, and vfs::symlink makes new ones. At the end the validator must
 * accept the image with nothing leaked, orphaned or unreachable.
 *
 * And two directories of 1000 files (VFS-C slice 7): listed in full and
 * with names in both looked up while 600 other files are held open, they
 * must not fill the node pool; a listing publishes nothing, keeps its
 * rules while entries are deleted and created, and the root lists /rescue
 * once although the disk has a directory of that name too.
 */
#include <initializer_list>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/savanxp_abi.h"
#include "kernel/block.hpp"
#include "kernel/credentials.hpp"
#include "kernel/fs.hpp"
#include "kernel/sxfs3.hpp"
#include "kernel/vfs.hpp"
#include "sxfs3.h"
#include "sxfs3_validator.h"
#include "sxfs_host_stubs.hpp"

namespace console {
void vprintf(const char* format, va_list args) { ::vprintf(format, args); }
void printf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    ::vprintf(format, args);
    va_end(args);
}
} // namespace console

namespace block {
// One device: draining it is flushing it.
bool sync(size_t index) { return flush(index); }
} // namespace block

namespace {

constexpr uint64_t kBlocks = SXFS3_MIN_TOTAL_BLOCKS;
constexpr unsigned kBigFiles = 1000;
constexpr unsigned kHeldFiles = 600;
// The bounded cache's low-water mark (kMaxNodes / 8 in kernel/vfs.cpp).
constexpr size_t kLowWater = 256;
constexpr uint32_t kSectors = static_cast<uint32_t>(kBlocks * (SXFS3_BLOCK_SIZE / 512u));
const cred::Credentials kSystem = cred::system();

int g_failures = 0;

bool check(bool ok, const char* what) {
    if (!ok) {
        ++g_failures;
        printf("  FAIL %s\n", what);
    } else {
        printf("  ok   %s\n", what);
    }
    return ok;
}

uint8_t* g_image = nullptr;

int mem_read(void*, uint64_t block, uint32_t count, void* buffer) {
    memcpy(buffer, g_image + block * SXFS3_BLOCK_SIZE, static_cast<size_t>(count) * SXFS3_BLOCK_SIZE);
    return 0;
}

int mem_write(void*, uint64_t block, uint32_t count, const void* buffer) {
    memcpy(g_image + block * SXFS3_BLOCK_SIZE, buffer, static_cast<size_t>(count) * SXFS3_BLOCK_SIZE);
    return 0;
}

bool build_image() {
    sxfs3_backend backend = {nullptr, mem_read, mem_write, nullptr, nullptr};
    sxfs3_mkfs_options options = {};
    options.total_blocks = kBlocks;
    for (int i = 0; i < 16; ++i) {
        options.uuid[i] = static_cast<uint8_t>(i + 1);
        options.hash_seed[i] = static_cast<uint8_t>(0x40 + i);
    }
    if (sxfs3_mkfs(&backend, &options) != SXFS3_OK) {
        return false;
    }
    sxfs3_volume* volume = nullptr;
    if (sxfs3_open(&backend, SXFS3_OPEN_WRITE, &volume, nullptr) != SXFS3_OK) {
        return false;
    }
    uint64_t ino = 0;
    bool ok = sxfs3_mkdir(volume, "docs", 0755, 0, 0, nullptr) == SXFS3_OK &&
              sxfs3_mkdir(volume, "other", 0755, 0, 0, nullptr) == SXFS3_OK &&
              sxfs3_mkdir(volume, "empty", 0755, 0, 0, nullptr) == SXFS3_OK &&
              sxfs3_create(volume, "docs/a.txt", 0644, 0, 0, &ino) == SXFS3_OK &&
              sxfs3_write(volume, ino, 0, "alpha", 5) == SXFS3_OK &&
              sxfs3_link(volume, "docs/a.txt", "docs/b.txt") == SXFS3_OK &&
              sxfs3_link(volume, "docs/a.txt", "other/c.txt") == SXFS3_OK &&
              sxfs3_create(volume, "docs/solo.txt", 0644, 0, 0, &ino) == SXFS3_OK &&
              sxfs3_write(volume, ino, 0, "solo", 4) == SXFS3_OK &&
              sxfs3_create(volume, "docs/held.txt", 0644, 0, 0, &ino) == SXFS3_OK &&
              sxfs3_write(volume, ino, 0, "held", 4) == SXFS3_OK &&
              sxfs3_link(volume, "docs/held.txt", "other/held-too.txt") == SXFS3_OK &&
              sxfs3_create(volume, "docs/target.txt", 0644, 0, 0, &ino) == SXFS3_OK &&
              sxfs3_write(volume, ino, 0, "target", 6) == SXFS3_OK;
    // Symbolic links: relative, absolute, to a directory, dangling, a loop.
    const struct {
        const char* path;
        const char* target;
    } links[] = {
        {"docs/rel", "target.txt"},
        {"other/abs", "/docs/target.txt"},
        {"other/up", "../docs/target.txt"},
        {"dirlink", "docs"},
        {"docs/dangling", "missing.txt"},
        {"loop-a", "loop-b"},
        {"loop-b", "loop-a"},
    };
    for (const auto& link : links) {
        ok = ok && sxfs3_symlink(volume, link.path, link.target, strlen(link.target), 0, 0, nullptr) == SXFS3_OK;
    }
    // Two large directories, the files held open beside them, and a
    // directory the in-memory /rescue hides.
    ok = ok && sxfs3_mkdir(volume, "rescue", 0755, 0, 0, nullptr) == SXFS3_OK &&
         sxfs3_mkdir(volume, "pair", 0755, 0, 0, nullptr) == SXFS3_OK &&
         sxfs3_create(volume, "pair/one", 0644, 0, 0, nullptr) == SXFS3_OK &&
         sxfs3_link(volume, "pair/one", "pair/two") == SXFS3_OK && sxfs3_batch_begin(volume) == SXFS3_OK;
    const char* const big[] = {"big-a", "big-b", "held"};
    const unsigned counts[] = {kBigFiles, kBigFiles, kHeldFiles};
    for (int d = 0; d < 3 && ok; ++d) {
        ok = sxfs3_mkdir(volume, big[d], 0755, 0, 0, nullptr) == SXFS3_OK;
        for (unsigned n = 0; n < counts[d] && ok; ++n) {
            char path[32];
            snprintf(path, sizeof(path), "%s/f%04u", big[d], n);
            ok = sxfs3_create(volume, path, 0644, 0, 0, &ino) == SXFS3_OK &&
                 sxfs3_write(volume, ino, 0, "big", 3) == SXFS3_OK;
        }
    }
    ok = ok && sxfs3_batch_end(volume) == SXFS3_OK;
    return sxfs3_close(volume) == SXFS3_OK && ok;
}

const char kEmptyArchive[] =
    "070701" "00000000" "00000000" "00000000" "00000000" "00000001" "00000000"
    "00000000" "00000000" "00000000" "00000000" "00000000" "0000000B" "00000000"
    "TRAILER!!!\0\0\0\0";

size_t g_mount = fs::kInvalidMount;

bool mount_image() {
    hoststub::attach_device(g_image, kSectors, true);
    vfs::initialize(kEmptyArchive, sizeof(kEmptyArchive) - 1u);
    fs::initialize();
    (void)fs::register_driver(sxfs3::driver());
    g_mount = fs::mount_any(fs::kRootMountPoint);
    return vfs::ready() && g_mount != fs::kInvalidMount && fs::attach(g_mount);
}

vfs::Vnode* open_path(const char* path, uint32_t flags = SAVANXP_OPEN_READ) {
    return vfs::open(kSystem, path, flags, 0);
}

bool reads(vfs::Vnode* node, const char* expected) {
    char buffer[64] = {};
    const size_t length = strlen(expected);
    return node != nullptr && node->size == length && vfs::read(*node, 0, buffer, sizeof(buffer)).length == length &&
           memcmp(buffer, expected, length) == 0;
}

// The names `directory` lists, comma-separated in listing order.
void names_of(const char* directory, char* out, size_t capacity) {
    out[0] = 0;
    vfs::Vnode* dir = open_path(directory);
    if (dir == nullptr) {
        return;
    }
    vfs::DirCursor cursor = {};
    vfs::open_cursor(cursor, *dir);
    const vfs::Vnode* node = nullptr;
    const char* name = nullptr;
    while (vfs::next_entry(cursor, node, name) == 0 && node != nullptr) {
        if (out[0] != 0) {
            strncat(out, ",", capacity - strlen(out) - 1);
        }
        strncat(out, name, capacity - strlen(out) - 1);
    }
    vfs::close_cursor(cursor);
}

bool lists(const char* directory, const char* name) {
    char names[512];
    names_of(directory, names, sizeof(names));
    const size_t length = strlen(name);
    for (const char* at = names; (at = strstr(at, name)) != nullptr; at += length) {
        const bool starts = at == names || at[-1] == ',';
        const bool ends = at[length] == 0 || at[length] == ',';
        if (starts && ends) {
            return true;
        }
    }
    return false;
}

// Whether readlink gives `expected` for `path`.
bool link_reads(const char* path, const char* expected) {
    char target[256] = {};
    size_t length = 0;
    const int read = vfs::readlink(kSystem, path, target, sizeof(target) - 1, length);
    return read == 0 && length == strlen(expected) && memcmp(target, expected, length) == 0;
}

void run_symlinks() {
    printf("symbolic links through the VFS\n");
    vfs::Vnode* target = open_path("/docs/target.txt");
    check(target != nullptr && open_path("/docs/rel") == target && reads(open_path("/docs/rel"), "target"),
          "a relative link opens its target");
    check(open_path("/other/abs") == target, "an absolute link opens its target");
    check(open_path("/other/up") == target, "a relative link with .. opens its target");
    check(open_path("/dirlink/target.txt") == target, "a link to a directory works mid-path");
    check(open_path("/dirlink/rel") == target, "a link reached through a link is followed");
    check(lists("/", "dirlink") && lists("/docs", "rel"), "enumeration lists the links");

    const vfs::Vnode* looked = nullptr;
    check(vfs::lookup("/docs/rel", looked) == 0 && looked == target, "lookup follows the link");
    check(vfs::lookup_nofollow("/docs/rel", looked) == 0 && looked != nullptr &&
              looked->type == vfs::NodeType::symlink && looked->size == strlen("target.txt"),
          "lookup_nofollow gives the link itself, sized as its target");
    check(vfs::lookup_nofollow("/dirlink/target.txt", looked) == 0 && looked == target,
          "lookup_nofollow still follows links before the last component");
    check(vfs::ownership_of(*looked).mode != 0, "the link has an owner and mode");
    check(link_reads("/docs/rel", "target.txt") && link_reads("/other/abs", "/docs/target.txt") &&
              link_reads("/dirlink", "docs"),
          "readlink gives each target as stored");
    char small[4] = {};
    size_t length = 0;
    check(vfs::readlink(kSystem, "/other/abs", small, sizeof(small), length) == 0 && length == 4 &&
              memcmp(small, "/doc", 4) == 0,
          "readlink truncates to the buffer");
    check(vfs::readlink(kSystem, "/docs/target.txt", small, sizeof(small), length) == SX_EINVAL,
          "readlink of a file is EINVAL");
    check(vfs::readlink(kSystem, "/docs/nothing", small, sizeof(small), length) == SX_ENOENT,
          "readlink of nothing is ENOENT");

    // A dangling link: the name is there, the target is not.
    vfs::Vnode* opened = nullptr;
    check(vfs::open(kSystem, "/docs/dangling", SAVANXP_OPEN_READ, 0, opened) == SX_ENOENT && opened == nullptr,
          "opening a dangling link is ENOENT");
    check(vfs::lookup("/docs/dangling", looked) == SX_ENOENT, "lookup of a dangling link is ENOENT");
    check(vfs::lookup_nofollow("/docs/dangling", looked) == 0 && looked->type == vfs::NodeType::symlink,
          "lstat still sees the dangling link");
    check(vfs::open(kSystem, "/docs/dangling", SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE | SAVANXP_OPEN_EXCLUSIVE,
                    0644, opened) == SX_EEXIST,
          "O_CREAT|O_EXCL on a dangling link is EEXIST");
    check(vfs::open(kSystem, "/docs/dangling", SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE, 0644, opened) ==
                  SX_ENOENT &&
              vfs::resolve("/docs/missing.txt") == nullptr,
          "O_CREAT on a dangling link makes nothing");
    vfs::Vnode* made = nullptr;
    check(vfs::mkdir(kSystem, "/docs/dangling", 0755, made) == SX_EEXIST, "mkdir over a dangling link is EEXIST");

    // A loop.
    check(vfs::open(kSystem, "/loop-a", SAVANXP_OPEN_READ, 0, opened) == SX_ELOOP, "opening a loop is ELOOP");
    check(vfs::lookup("/loop-b/x", looked) == SX_ELOOP, "a loop mid-path is ELOOP");
    check(vfs::open(kSystem, "/loop-a", SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE, 0644, opened) == SX_ELOOP,
          "O_CREAT on a loop is ELOOP");
    check(link_reads("/loop-a", "loop-b"), "readlink of a loop still reads it");

    // vfs::symlink.
    vfs::Vnode* created = nullptr;
    check(vfs::symlink(kSystem, "../docs/target.txt", "/other/made", created) == 0 && created != nullptr &&
              created->type == vfs::NodeType::symlink,
          "vfs::symlink makes a link");
    check(open_path("/other/made") == target && link_reads("/other/made", "../docs/target.txt"),
          "the new link opens its target and reads back");
    check(vfs::symlink(kSystem, "x", "/other/made", created) == SX_EEXIST, "a taken name is EEXIST");
    check(vfs::symlink(kSystem, "x", "/docs/dangling", created) == SX_EEXIST, "a dangling link's name is taken");
    check(vfs::symlink(kSystem, "x", "/nowhere/link", created) == SX_ENOENT, "a missing parent is ENOENT");
    check(vfs::symlink(kSystem, "", "/other/empty-target", created) == SX_ENOENT, "an empty target is ENOENT");
    check(vfs::symlink(kSystem, "/docs/target.txt", "/dirlink/through", created) == 0 &&
              open_path("/docs/through") == target,
          "a link made through a link to a directory lands in the directory");

    // Rename and unlink act on the link, not on its target.
    check(vfs::rename(kSystem, "/docs/rel", "/other/rel-moved") == 0, "rename of a link");
    check(vfs::resolve("/docs/rel") == nullptr && link_reads("/other/rel-moved", "target.txt"),
          "the link moved with its target text unchanged");
    check(vfs::resolve("/other/rel-moved") == nullptr, "moved elsewhere, the relative link now dangles");
    check(open_path("/docs/target.txt") == target && reads(target, "target"), "the target did not move");
    check(vfs::rename(kSystem, "/other/made", "/docs/through") == 0 && link_reads("/docs/through", "../docs/target.txt"),
          "a link renamed over another link replaces it");
    check(vfs::rmdir(kSystem, "/dirlink") == SX_ENOTDIR && open_path("/docs/target.txt") == target,
          "rmdir of a link to a directory is ENOTDIR and leaves the directory");
    check(vfs::rename(kSystem, "/dirlink/through", "/dirlink/through2") == 0 &&
              link_reads("/docs/through2", "../docs/target.txt") && vfs::resolve("/docs/through") == nullptr,
          "a rename through a link to a directory renames in the directory");
    check(vfs::unlink(kSystem, "/dirlink/through2") == 0 && vfs::lookup_nofollow("/docs/through2", looked) == SX_ENOENT,
          "an unlink through a link to a directory");
    check(vfs::unlink(kSystem, "/dirlink") == 0, "unlink of a link to a directory");
    check(vfs::lookup_nofollow("/dirlink", looked) == SX_ENOENT && open_path("/docs/target.txt") == target,
          "the link went, the directory stays");
    check(vfs::unlink(kSystem, "/other/abs") == 0 && vfs::unlink(kSystem, "/docs/dangling") == 0 &&
              vfs::unlink(kSystem, "/loop-a") == 0,
          "unlink of a file link, a dangling link and a loop");
    check(open_path("/docs/target.txt") == target && reads(target, "target"), "the target survives them all");
    check(!lists("/other", "abs") && !lists("/docs", "dangling") && !lists("/", "loop-a") && lists("/", "loop-b"),
          "the listings show only what is left");

    // After a trim the links come back from the disk.
    (void)vfs::trim(1u << 20);
    check(open_path("/other/up") == open_path("/docs/target.txt") && link_reads("/other/up", "../docs/target.txt"),
          "a link reloaded from the volume still works");
}

// A transfer that stops part of the way (VFS-A): a write larger than the
// space left moves what fits and reports it with no error; the next one moves
// nothing and returns ENOSPC itself, with no last_error() to read.
void run_short_write() {
    printf("a write cut short by a full volume\n");
    const size_t size = static_cast<size_t>(kBlocks) * SXFS3_BLOCK_SIZE;
    uint8_t* bytes = static_cast<uint8_t*>(calloc(size, 1));
    vfs::Vnode* big = open_path("/big.bin", SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE);
    if (!check(bytes != nullptr && big != nullptr, "a file to fill the volume")) {
        free(bytes);
        return;
    }
    const vfs::Transfer first = vfs::write(*big, 0, bytes, size, false);
    check(first.length != 0 && first.length < size && first.error == 0 && big->size == first.length,
          "the write moves what fits, with no error");
    const vfs::Transfer second = vfs::write(*big, first.length, bytes, size, false);
    check(second.length == 0 && second.error == SX_ENOSPC, "the next one moves nothing: ENOSPC");
    char head[4] = {};
    const vfs::Transfer read = vfs::read(*big, first.length - 2u, head, sizeof(head));
    check(read.length == 2 && read.error == 0, "a read across the end returns the bytes that are there");
    check(vfs::unlink(kSystem, "/big.bin") == 0, "the file that filled it can be deleted");
    free(bytes);
}

// The number in an "fNNNN" name, or -1.
int big_number(const char* name) {
    if (name == nullptr || name[0] != 'f' || strlen(name) != 5) {
        return -1;
    }
    int n = 0;
    for (int i = 1; i < 5; ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return -1;
        }
        n = n * 10 + (name[i] - '0');
    }
    return n;
}

// Lists `path` through read_entry, a system call's entry (trim_if_low)
// before every step, as getdents64 would. `seen` counts each fNNNN name;
// `other` the rest. `each` runs on every entry listed. False on an error.
bool list_big(const char* path, unsigned* seen, unsigned& other, void (*each)(const char* directory, int n) = nullptr) {
    vfs::Vnode* directory = open_path(path);
    if (directory == nullptr) {
        return false;
    }
    vfs::retain(*directory);
    vfs::DirCursor cursor = {};
    vfs::open_cursor(cursor, *directory);
    vfs::release(*directory);
    bool ok = true;
    for (;;) {
        vfs::trim_if_low();
        vfs::DirEntry entry = {};
        const int listed = vfs::read_entry(cursor, entry);
        if (listed != 0) {
            printf("    read_entry: %d\n", listed);
            ok = false;
            break;
        }
        if (entry.name == nullptr) {
            break;
        }
        const int n = big_number(entry.name);
        if (n >= 0 && n < static_cast<int>(kBigFiles)) {
            ++seen[n];
            if (each != nullptr) {
                each(path, n);
            }
        } else {
            ++other;
        }
    }
    vfs::close_cursor(cursor);
    return ok;
}

bool all_once(const unsigned* seen, unsigned count) {
    for (unsigned n = 0; n < count; ++n) {
        if (seen[n] != 1) {
            printf("    f%04u listed %u times\n", n, seen[n]);
            return false;
        }
    }
    return true;
}

void delete_listed(const char* directory, int n) {
    char path[48];
    snprintf(path, sizeof(path), "%s/f%04d", directory, n);
    vfs::trim_if_low();
    if (vfs::unlink(kSystem, path) != 0) {
        printf("    unlink %s failed\n", path);
    }
}

unsigned g_created = 0;

void create_while_listing(const char* directory, int n) {
    if (n % 10 != 0) {
        return;
    }
    char path[48];
    snprintf(path, sizeof(path), "%s/new-%04u", directory, g_created++);
    vfs::Vnode* made = nullptr;
    vfs::trim_if_low();
    if (vfs::open(kSystem, path, SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE, 0644, made) != 0) {
        printf("    create %s failed\n", path);
    }
}

void run_big_directories() {
    printf("large directories through the VFS (VFS-C slice 7)\n");
    static unsigned seen[kBigFiles];
    // What the system holds besides: 600 open files.
    static vfs::Vnode* held[kHeldFiles];
    unsigned holding = 0;
    for (unsigned n = 0; n < kHeldFiles; ++n) {
        char path[32];
        snprintf(path, sizeof(path), "/held/f%04u", n);
        vfs::trim_if_low();
        held[n] = open_path(path);
        if (held[n] != nullptr) {
            vfs::retain(*held[n]);
            ++holding;
        }
    }
    check(holding == kHeldFiles, "600 files held open");
    vfs::trim_if_low();
    const size_t before = vfs::free_slots();
    unsigned other = 0;
    bool listed = true;
    for (const char* path : {"/big-a", "/big-b"}) {
        memset(seen, 0, sizeof(seen));
        other = 0;
        listed = list_big(path, seen, other) && listed;
        check(listed && all_once(seen, kBigFiles) && other == 0, path[5] == 'a' ? "/big-a lists its 1000 names once"
                                                                                  : "/big-b lists its 1000 names once");
    }
    check(vfs::free_slots() + 8 >= before, "listing them published nothing");
    bool found = true;
    for (unsigned n = 0; n < kBigFiles && found; n += 7) {
        for (const char* directory : {"/big-a", "/big-b"}) {
            char path[32];
            snprintf(path, sizeof(path), "%s/f%04u", directory, n);
            vfs::trim_if_low();
            const vfs::Vnode* node = nullptr;
            found = vfs::lookup(path, node) == 0 && node != nullptr && node->size == 3;
        }
    }
    check(found, "names in both are looked up");
    const vfs::Vnode* missing = nullptr;
    check(vfs::lookup("/big-b/f1000", missing) == SX_ENOENT && vfs::lookup("/big-b/f0001x", missing) == SX_ENOENT,
          "a name not there is ENOENT, and stays so");
    vfs::trim_if_low();
    check(vfs::free_slots() >= kLowWater, "the pool is above its low-water mark after them");
    for (unsigned n = 0; n < kHeldFiles; ++n) {
        if (held[n] != nullptr) {
            vfs::release(*held[n]);
        }
    }

    // The number a listing gives is the file's, through every name.
    {
        (void)vfs::trim(1u << 20);
        vfs::Vnode* pair = open_path("/pair");
        vfs::DirCursor cursor = {};
        vfs::open_cursor(cursor, *pair);
        uint64_t one = 0;
        uint64_t two = 0;
        vfs::DirEntry entry = {};
        while (vfs::read_entry(cursor, entry) == 0 && entry.name != nullptr) {
            if (strcmp(entry.name, "one") == 0) one = entry.number;
            if (strcmp(entry.name, "two") == 0) two = entry.number;
        }
        vfs::close_cursor(cursor);
        vfs::Vnode* file = open_path("/pair/two");
        check(one != 0 && one == two && file != nullptr && vfs::file_number(*file) == one,
              "d_ino and st_ino agree, for both names of a file");
        (void)vfs::trim(1u << 20);
        check(open_path("/pair/one") != nullptr && vfs::file_number(*open_path("/pair/one")) == one,
              "and survive the entry being given back and published again");
    }

    // An entry given back, and the step after it.
    {
        vfs::Vnode* docs = open_path("/docs");
        vfs::DirCursor cursor = {};
        vfs::open_cursor(cursor, *docs);
        vfs::DirEntry first = {};
        vfs::DirEntry again = {};
        char name[64] = {};
        check(vfs::read_entry(cursor, first) == 0 && first.name != nullptr, "a first entry");
        if (first.name != nullptr) {
            strncpy(name, first.name, sizeof(name) - 1);
        }
        vfs::unread_entry(cursor);
        check(vfs::read_entry(cursor, again) == 0 && again.name != nullptr && strcmp(again.name, name) == 0,
              "unread_entry gives it again");
        check(vfs::read_entry(cursor, again) == 0 && again.name != nullptr && strcmp(again.name, name) != 0,
              "and the listing goes on after it");
        vfs::rewind_cursor(cursor);
        check(vfs::read_entry(cursor, again) == 0 && again.name != nullptr && strcmp(again.name, name) == 0,
              "rewind starts over");
        vfs::close_cursor(cursor);
    }

    // The root: /rescue once, though the disk has one too.
    {
        unsigned rescue = 0;
        unsigned docs = 0;
        vfs::Vnode* root = open_path("/");
        vfs::DirCursor cursor = {};
        vfs::open_cursor(cursor, *root);
        vfs::DirEntry entry = {};
        while (vfs::read_entry(cursor, entry) == 0 && entry.name != nullptr) {
            rescue += strcmp(entry.name, "rescue") == 0;
            docs += strcmp(entry.name, "docs") == 0;
        }
        vfs::close_cursor(cursor);
        check(rescue == 1 && docs == 1, "the root lists /rescue and /docs once each");
    }

    // A directory with nothing published is not taken for empty.
    (void)vfs::trim(1u << 20);
    check(vfs::rmdir(kSystem, "/big-b") == SX_ENOTEMPTY, "rmdir of an unpublished, full directory is ENOTEMPTY");

    // Changes while listing: every name read is deleted (rm -r), and
    // names are created in the other while it is listed.
    memset(seen, 0, sizeof(seen));
    other = 0;
    check(list_big("/big-a", seen, other, delete_listed) && all_once(seen, kBigFiles) && other == 0,
          "deleting each name as it is listed skips none");
    check(vfs::rmdir(kSystem, "/big-a") == 0, "and leaves the directory empty");
    memset(seen, 0, sizeof(seen));
    other = 0;
    g_created = 0;
    check(list_big("/big-b", seen, other, create_while_listing) && all_once(seen, kBigFiles) && other <= g_created &&
              g_created == 100,
          "creating names while listing skips and repeats none of the others");
    for (unsigned n = 0; n < kBigFiles; ++n) {
        char path[32];
        snprintf(path, sizeof(path), "/big-b/f%04u", n);
        vfs::trim_if_low();
        (void)vfs::unlink(kSystem, path);
    }
    for (unsigned n = 0; n < g_created; ++n) {
        char path[32];
        snprintf(path, sizeof(path), "/big-b/new-%04u", n);
        vfs::trim_if_low();
        (void)vfs::unlink(kSystem, path);
    }
    check(vfs::rmdir(kSystem, "/big-b") == 0, "/big-b emptied and removed");
}

void run() {
    printf("hard links through the VFS\n");
    vfs::Vnode* a = open_path("/docs/a.txt");
    vfs::Vnode* b = open_path("/docs/b.txt");
    vfs::Vnode* c = open_path("/other/c.txt");
    check(a != nullptr && a == b && a == c, "three names, one object");
    check(reads(c, "alpha"), "the file reads through every name");
    check(lists("/docs", "a.txt") && lists("/docs", "b.txt") && lists("/other", "c.txt"),
          "enumeration lists each name");
    const vfs::Vnode* looked = nullptr;
    check(vfs::lookup("/docs/b.txt", looked) == 0 && looked == a, "lookup finds the object");

    vfs::Vnode* writer = open_path("/docs/b.txt", SAVANXP_OPEN_WRITE);
    check(writer == a && vfs::write(*writer, 0, "ALPHA-LONGER", 12, true).length == 12, "a write through one name");
    check(reads(open_path("/other/c.txt"), "ALPHA-LONGER"), "is seen through another");

    // A rename over one name of the file: the file keeps its others.
    check(vfs::rename(kSystem, "/docs/solo.txt", "/docs/b.txt") == 0, "rename over one name");
    check(reads(open_path("/docs/b.txt"), "solo"), "the new file has that name");
    check(open_path("/docs/a.txt") == a && open_path("/other/c.txt") == a && reads(a, "ALPHA-LONGER"),
          "the old file keeps its other names");
    check(vfs::rename(kSystem, "/docs/a.txt", "/other/c.txt") == 0 && open_path("/docs/a.txt") == a,
          "a rename between two names of one file changes nothing");

    // Unlink takes one name at a time.
    check(vfs::unlink(kSystem, "/docs/a.txt") == 0, "unlink of one name");
    check(vfs::resolve("/docs/a.txt") == nullptr && !lists("/docs", "a.txt"), "that name is gone");
    check(open_path("/other/c.txt") == a && reads(a, "ALPHA-LONGER"), "the file lives under the last");
    check(vfs::unlink(kSystem, "/other/c.txt") == 0 && vfs::resolve("/other/c.txt") == nullptr,
          "unlink of the last name");

    // The last name of a held file: the holder keeps it.
    vfs::Vnode* held = open_path("/docs/held.txt");
    check(held != nullptr && held == open_path("/other/held-too.txt"), "a second file with two names");
    vfs::retain(*held);
    check(vfs::unlink(kSystem, "/docs/held.txt") == 0 && !held->unlinked, "one name goes, the file is not unlinked");
    check(vfs::unlink(kSystem, "/other/held-too.txt") == 0 && held->unlinked, "the last one goes while held");
    check(reads(held, "held"), "the holder still reads it");
    vfs::release(*held);

    // Trim the cache: a file with several names never goes with only one.
    vfs::Vnode* d = open_path("/docs/b.txt");
    (void)vfs::trim(1u << 20);
    check(open_path("/docs/b.txt") != nullptr && reads(open_path("/docs/b.txt"), "solo") && d != nullptr,
          "the tree still answers after a trim");

    // Per-node VFS pinning (slice 5.6b): a pinned node with references == 0
    // survives vfs::trim(), and becomes evictable again once unpinned.
    {
        vfs::Vnode* pinned = open_path("/docs/b.txt");
        check(pinned != nullptr && !vfs::is_held(*pinned) && !vfs::is_pinned(*pinned),
              "freshly looked-up node starts unheld and unpinned");
        {
            vfs::ScopedPin pin_guard(pinned);
            check(vfs::is_pinned(*pinned) && !vfs::is_held(*pinned),
                  "ScopedPin marks node pinned without raising references");
            (void)vfs::trim(1u << 20);
            check(pinned->type == vfs::NodeType::file && vfs::is_pinned(*pinned),
                  "vfs::trim() never evicts a pinned node");
            check(reads(pinned, "solo"), "pinned node stays readable across trim");
        }
        check(!vfs::is_pinned(*pinned), "ScopedPin clears pin on scope exit");
        (void)vfs::trim(1u << 20);
        check(pinned->type == vfs::NodeType::invalid, "unpinned node becomes trimmable again");
        check(reads(open_path("/docs/b.txt"), "solo"), "re-lookup repopulates trimmed node");
    }

    run_symlinks();
    run_big_directories();
    run_short_write();

    // Directory change observer notifications (WF5 / SUN dir-watch slice).
    {
        struct Event {
            const vfs::Vnode* dir;
            uint32_t mask;
        };
        static Event events[32];
        static size_t event_count = 0;
        event_count = 0;
        auto observer = [](const vfs::Vnode& dir, uint32_t mask) {
            if (event_count < 32) {
                events[event_count++] = {&dir, mask};
            }
        };
        const cred::Credentials sys = {};
        vfs::set_change_observer(observer);

        vfs::Vnode* watch_a = nullptr;
        vfs::Vnode* watch_b = nullptr;
        check(vfs::mkdir(sys, "/watch_a", 0755, watch_a) == 0 && watch_a != nullptr, "mkdir watch_a");
        check(event_count == 1 && events[0].dir == vfs::root() && events[0].mask == vfs::kChangeDirName,
              "mkdir notifies root with kChangeDirName");
        check(vfs::mkdir(sys, "/watch_b", 0755, watch_b) == 0 && watch_b != nullptr, "mkdir watch_b");
        check(vfs::parent_of(*watch_a) == vfs::root() && vfs::parent_of(*vfs::root()) == nullptr,
              "parent_of returns parent directory or nullptr at root");

        event_count = 0;
        vfs::Vnode* f = nullptr;
        check(vfs::open(sys, "/watch_a/item.txt", SAVANXP_OPEN_CREATE | SAVANXP_OPEN_WRITE, 0644, f) == 0 && f != nullptr,
              "create watch_a/item.txt");
        check(event_count == 1 && events[0].dir == watch_a && events[0].mask == vfs::kChangeFileName,
              "create notifies parent with kChangeFileName");

        event_count = 0;
        check(vfs::write(*f, 0, "hello", 5, false).error == 0, "write watch_a/item.txt");
        check(event_count == 1 && events[0].dir == watch_a &&
                  events[0].mask == (vfs::kChangeWrite | vfs::kChangeSize),
              "growing write notifies kChangeWrite | kChangeSize");

        event_count = 0;
        check(vfs::write(*f, 0, "HELLO", 5, false).error == 0, "overwrite watch_a/item.txt");
        check(event_count == 1 && events[0].dir == watch_a && events[0].mask == vfs::kChangeWrite,
              "same-size overwrite notifies kChangeWrite");

        event_count = 0;
        check(vfs::truncate(sys, "/watch_a/item.txt", 2) == 0, "truncate watch_a/item.txt");
        check(event_count == 1 && events[0].dir == watch_a &&
                  events[0].mask == (vfs::kChangeWrite | vfs::kChangeSize),
              "truncate notifies kChangeWrite | kChangeSize");

        event_count = 0;
        check(vfs::chmod(sys, "/watch_a/item.txt", 0600) == 0, "chmod watch_a/item.txt");
        check(event_count == 1 && events[0].dir == watch_a && events[0].mask == vfs::kChangeAttrib,
              "chmod notifies kChangeAttrib");

        event_count = 0;
        check(vfs::rename(sys, "/watch_a/item.txt", "/watch_a/renamed.txt") == 0, "rename same dir");
        check(event_count == 1 && events[0].dir == watch_a && events[0].mask == vfs::kChangeFileName,
              "same-dir rename notifies parent once");

        event_count = 0;
        check(vfs::rename(sys, "/watch_a/renamed.txt", "/watch_b/moved.txt") == 0, "rename cross dir");
        check(event_count == 2 && events[0].dir == watch_a && events[0].mask == vfs::kChangeFileName &&
                  events[1].dir == watch_b && events[1].mask == vfs::kChangeFileName,
              "cross-dir rename notifies old and new parents");

        event_count = 0;
        check(vfs::unlink(sys, "/watch_b/moved.txt") == 0, "unlink watch_b/moved.txt");
        check(event_count == 1 && events[0].dir == watch_b && events[0].mask == vfs::kChangeFileName,
              "unlink notifies parent with kChangeFileName");

        event_count = 0;
        check(vfs::rmdir(sys, "/watch_a") == 0 && vfs::rmdir(sys, "/watch_b") == 0, "rmdir watch dirs");
        check(event_count == 2 && events[0].dir == vfs::root() && events[0].mask == vfs::kChangeDirName &&
                  events[1].dir == vfs::root() && events[1].mask == vfs::kChangeDirName,
              "rmdir notifies parent with kChangeDirName");

        vfs::set_change_observer(nullptr);
    }

    // Phase 5.1: a truncating rewrite of an existing extent file through the
    // VFS commits once (2 flushes) instead of truncating and writing in two
    // separate commits (4 flushes).
    {
        vfs::Vnode* rw = open_path("/docs/b.txt", SAVANXP_OPEN_WRITE);
        uint8_t first_buf[SXFS3_BLOCK_SIZE * 2];
        uint8_t second_buf[SXFS3_BLOCK_SIZE * 2];
        memset(first_buf, 'A', sizeof(first_buf));
        memset(second_buf, 'B', sizeof(second_buf));
        check(rw != nullptr && vfs::write(*rw, 0, first_buf, sizeof(first_buf), true).length == sizeof(first_buf),
              "grow /docs/b.txt to 2 extent blocks");
        const size_t flushes_before = hoststub::flushes();
        check(vfs::write(*rw, 0, second_buf, sizeof(second_buf), true).length == sizeof(second_buf),
              "truncating rewrite of 2-block extent file");
        const size_t flushes_after = hoststub::flushes();
        check(flushes_after - flushes_before == 2u,
              "truncating rewrite on SxFS v3 commits once (2 flushes, not 4)");
        uint8_t verify_buf[SXFS3_BLOCK_SIZE * 2];
        check(vfs::read(*rw, 0, verify_buf, sizeof(verify_buf)).length == sizeof(verify_buf) &&
                  memcmp(verify_buf, second_buf, sizeof(verify_buf)) == 0,
              "truncating rewrite content matches");
    }

    check(fs::sync(g_mount), "sync");
    sxfs3_text report = {};
    const char* why = nullptr;
    sxfs3_validate(g_image, kBlocks, &report, &why);
    const char* wanted[] = {"verdict ok", nullptr, "orphans 0", "unreachable 0", "leaked 0"};
    bool valid = report.count >= 5;
    for (size_t i = 0; valid && i < 5; ++i) {
        valid = wanted[i] == nullptr || strcmp(report.lines[i], wanted[i]) == 0;
    }
    check(valid, "the validator accepts the image: nothing leaked, orphaned or unreachable");
    if (!valid) {
        for (size_t i = 0; i < report.count && i < 8; ++i) {
            printf("    %s\n", report.lines[i]);
        }
        printf("    (%s)\n", why != nullptr ? why : "-");
    }
    sxfs3_text_free(&report);
}

} // namespace

int main() {
    g_image = static_cast<uint8_t*>(calloc(kBlocks, SXFS3_BLOCK_SIZE));
    if (g_image == nullptr || !build_image()) {
        printf("sxfs3-vfs-test: could not build the image\n");
        return 1;
    }
    if (!mount_image()) {
        printf("sxfs3-vfs-test: the volume did not mount\n");
        return 1;
    }
    run();
    printf("sxfs3-vfs-test: %s\n", g_failures == 0 ? "ok" : "FAILED");
    return g_failures == 0 ? 0 : 1;
}
