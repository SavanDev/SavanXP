#include "kernel/sxfs3.hpp"

#include "kernel/block.hpp"
#include "kernel/console.hpp"
#include "kernel/fs.hpp"
#include "kernel/heap.hpp"
#include "kernel/rtc.hpp"
#include "kernel/string.hpp"
#include "kernel/vfs.hpp"

#include "sxfs3.h"

/* The SxFS v3 driver (docs/fs/SXFS3_DRIVER.md). libsxfs3 does the format:
 * transactions, the journal, replay, the orphan list, allocation and
 * directories. This file maps it onto fs::Driver, the way fat.cpp maps
 * FatFs: probe opens the volume read-only, attach reopens it writable unless
 * told otherwise and publishes the mount point, each directory's entries are
 * published the first time it is looked into (populate), and every operation
 * reaches the library by the path or the inode number the record keeps.
 *
 * The library runs under the kernel lock. A read that waits for its disk
 * without the lock owns storage until it ends (docs/kernel/BLOCK_WRITEBACK.md,
 * "Reads outside the kernel lock"), so no second call enters the library
 * while one is halfway through; `busy` checks that it stays so. */

/* --- What libsxfs3 calls for memory ---------------------------------------
 *
 * Every block of the library's cache is a 4 KiB allocation. A size header in
 * front of each one is what realloc needs to copy. */

namespace {

constexpr size_t kAllocationHeader = 16;

void* allocate_with_size(size_t size) {
    if (size > static_cast<size_t>(-1) - kAllocationHeader) {
        return nullptr;
    }
    uint8_t* memory = static_cast<uint8_t*>(heap::allocate(size + kAllocationHeader));
    if (memory == nullptr) {
        return nullptr;
    }
    *reinterpret_cast<size_t*>(memory) = size;
    return memory + kAllocationHeader;
}

size_t allocation_size(void* memory) {
    return *reinterpret_cast<size_t*>(static_cast<uint8_t*>(memory) - kAllocationHeader);
}

} // namespace

extern "C" void* sxfs3_kernel_malloc(size_t size) {
    return allocate_with_size(size == 0 ? 1 : size);
}

extern "C" void* sxfs3_kernel_calloc(size_t count, size_t size) {
    if (size != 0 && count > static_cast<size_t>(-1) / size) {
        return nullptr;
    }
    const size_t bytes = count * size == 0 ? 1 : count * size;
    void* memory = allocate_with_size(bytes);
    if (memory != nullptr) {
        memset(memory, 0, bytes);
    }
    return memory;
}

extern "C" void sxfs3_kernel_free(void* memory) {
    if (memory != nullptr) {
        heap::free(static_cast<uint8_t*>(memory) - kAllocationHeader);
    }
}

extern "C" void* sxfs3_kernel_realloc(void* memory, size_t size) {
    if (memory == nullptr) {
        return sxfs3_kernel_malloc(size);
    }
    const size_t old_size = allocation_size(memory);
    if (size <= old_size) {
        return memory;
    }
    void* grown = allocate_with_size(size);
    if (grown == nullptr) {
        return nullptr;
    }
    memcpy(grown, memory, old_size);
    sxfs3_kernel_free(memory);
    return grown;
}

// Heap sort: no recursion and no scratch, for the kernel stack.
extern "C" void sxfs3_kernel_qsort(void* base, size_t count, size_t size,
                                   int (*compare)(const void*, const void*)) {
    uint8_t* items = static_cast<uint8_t*>(base);
    auto swap = [&](size_t a, size_t b) {
        uint8_t* left = items + a * size;
        uint8_t* right = items + b * size;
        for (size_t i = 0; i < size; ++i) {
            const uint8_t t = left[i];
            left[i] = right[i];
            right[i] = t;
        }
    };
    auto sift = [&](size_t root, size_t end) {
        for (;;) {
            size_t child = root * 2 + 1;
            if (child >= end) {
                return;
            }
            if (child + 1 < end && compare(items + child * size, items + (child + 1) * size) < 0) {
                ++child;
            }
            if (compare(items + root * size, items + child * size) >= 0) {
                return;
            }
            swap(root, child);
            root = child;
        }
    };
    if (count < 2) {
        return;
    }
    for (size_t start = count / 2; start-- > 0;) {
        sift(start, count);
    }
    for (size_t end = count - 1; end > 0; --end) {
        swap(0, end);
        sift(0, end);
    }
}

namespace {

using fs::Status;

constexpr size_t kMaxVolumes = 3;
constexpr uint32_t kSectorsPerBlock = SXFS3_BLOCK_SIZE / block::kSectorSize;
// Clean metadata blocks each volume's cache keeps between operations: 4 MiB.
// An operation can hold more while it runs, up to its transaction.
constexpr size_t kCacheBudget = 1024;
// A write is handed to the library in pieces this large, so a full volume
// keeps what fit, as on SxFS v2 and FAT.
constexpr size_t kWritePiece = 256 * 1024;
// What the VFS lets a file grow to: 16 TiB, far inside what the format and
// the library's 64-bit arithmetic represent.
constexpr uint64_t kMaxFileSize = 1ull << 44;

// A published file or directory: the inode and the path inside the volume
// ("/a/b") the library's namespace calls take. A file's vnode points back
// here through its data; a directory's is found by searching the list.
struct Node {
    Node* next;
    uint8_t volume;
    bool directory;
    // Unlinked while held: the path is gone, the inode is on the orphan list
    // until release.
    bool unlinked;
    uint64_t ino;
    vfs::Vnode* vnode;
    char* path;
    size_t path_capacity;
};

struct Volume {
    bool in_use;
    bool writable;
    // A library call is running: a second one would be a bug (see top).
    bool busy;
    size_t device_index;
    uint64_t device_blocks;
    sxfs3_volume* library;
    sxfs3_backend backend;
    char mount_point[fs::kMountPointCapacity];
    vfs::Vnode* root;
    Node* nodes;
    // The inode an unlink or a rename is about to take the last name of
    // while something holds it: the holder callback keeps it.
    uint64_t keep_ino;
};

Volume g_volumes[kMaxVolumes] = {};

const fs::Driver& driver_ref();

Volume* volume_for_id(fs::VolumeId id) {
    return id < kMaxVolumes && g_volumes[id].in_use ? &g_volumes[id] : nullptr;
}

class Call {
public:
    explicit Call(Volume& volume) : volume_(volume) {
        if (volume_.busy) {
            console::printf("sxfs3: %s: a library call entered another one\n", volume_.mount_point);
        }
        volume_.busy = true;
    }
    ~Call() {
        volume_.busy = false;
    }

private:
    Volume& volume_;
};

/* --- Backend over block:: ------------------------------------------------- */

bool block_range(const Volume& volume, uint64_t block, uint32_t count, uint32_t& lba, uint32_t& sectors) {
    if (count == 0 || block >= volume.device_blocks || count > volume.device_blocks - block) {
        return false;
    }
    lba = static_cast<uint32_t>(block * kSectorsPerBlock);
    sectors = count * kSectorsPerBlock;
    return true;
}

int backend_read(void* cookie, uint64_t block, uint32_t count, void* buffer) {
    Volume& volume = *static_cast<Volume*>(cookie);
    uint32_t lba = 0;
    uint32_t sectors = 0;
    if (!block_range(volume, block, count, lba, sectors)) {
        return -1;
    }
    return block::read(volume.device_index, lba, sectors, buffer) ? 0 : -1;
}

// Writes may land in any order until the next flush, which is what the
// library's ordering points need and all they need (block::flush does not
// wait). Durability is sync's.
int backend_write(void* cookie, uint64_t block, uint32_t count, const void* buffer) {
    Volume& volume = *static_cast<Volume*>(cookie);
    uint32_t lba = 0;
    uint32_t sectors = 0;
    if (!block_range(volume, block, count, lba, sectors)) {
        return -1;
    }
    const bool ok = block::write_cached(volume.device_index, lba, sectors, buffer);
    block::report_health(!ok);
    return ok ? 0 : -1;
}

int backend_flush(void* cookie) {
    Volume& volume = *static_cast<Volume*>(cookie);
    return block::flush(volume.device_index) ? 0 : -1;
}

int64_t backend_now(void*, uint32_t* nanoseconds) {
    *nanoseconds = 0;
    return static_cast<int64_t>(rtc::epoch_seconds());
}

int backend_held(void* cookie, uint64_t ino) {
    const Volume& volume = *static_cast<const Volume*>(cookie);
    return volume.keep_ino != 0 && volume.keep_ino == ino;
}

Status status_of(int rc) {
    switch (rc) {
        case SXFS3_OK: return Status::ok;
        case SXFS3_ERR_NO_SPACE: return Status::no_space;
        case SXFS3_ERR_INVALID: return Status::invalid;
        case SXFS3_ERR_EXISTS: return Status::exists;
        case SXFS3_ERR_NOT_FOUND: return Status::not_found;
        case SXFS3_ERR_NOT_DIR: return Status::not_directory;
        case SXFS3_ERR_IS_DIR: return Status::is_directory;
        case SXFS3_ERR_NOT_EMPTY: return Status::not_empty;
        case SXFS3_ERR_TOO_LONG: return Status::name_too_long;
        case SXFS3_ERR_READ_ONLY: return Status::read_only;
        case SXFS3_ERR_NO_MEMORY: return Status::no_space;
        default: return Status::io_error;
    }
}

/* --- Records ---------------------------------------------------------------- */

Node* new_node(uint8_t id, bool directory, uint64_t ino, const char* inner) {
    const size_t length = strlen(inner);
    if (length >= vfs::kMaxPathLength) {
        return nullptr;
    }
    Node* entry = static_cast<Node*>(heap::allocate(sizeof(Node)));
    char* path = static_cast<char*>(heap::allocate(length + 1, 1));
    if (entry == nullptr || path == nullptr) {
        heap::free(entry);
        heap::free(path);
        return nullptr;
    }
    memset(entry, 0, sizeof(Node));
    entry->volume = id;
    entry->directory = directory;
    entry->ino = ino;
    entry->path = path;
    entry->path_capacity = length + 1;
    memcpy(entry->path, inner, length + 1);
    return entry;
}

void free_node(Node* entry) {
    heap::free(entry->path);
    heap::free(entry);
}

bool reserve_path(Node& entry, size_t length) {
    if (length + 1 <= entry.path_capacity) {
        return true;
    }
    char* grown = static_cast<char*>(heap::allocate(length + 1, 1));
    if (grown == nullptr) {
        return false;
    }
    memcpy(grown, entry.path, strlen(entry.path) + 1);
    heap::free(entry.path);
    entry.path = grown;
    entry.path_capacity = length + 1;
    return true;
}

void link_node(Volume& volume, Node* entry) {
    entry->next = volume.nodes;
    volume.nodes = entry;
}

void drop_node(Volume& volume, Node* entry) {
    for (Node** link = &volume.nodes; *link != nullptr; link = &(*link)->next) {
        if (*link == entry) {
            *link = entry->next;
            free_node(entry);
            return;
        }
    }
}

void free_nodes(Volume& volume) {
    Node* entry = volume.nodes;
    while (entry != nullptr) {
        Node* next = entry->next;
        free_node(entry);
        entry = next;
    }
    volume.nodes = nullptr;
}

Node* file_from_vnode(const vfs::Vnode& node) {
    if (node.backend != vfs::Backend::volume || node.volume_driver != &driver_ref() || node.data == nullptr) {
        return nullptr;
    }
    Node* file = static_cast<Node*>(node.data);
    return volume_for_id(file->volume) != nullptr && !file->directory ? file : nullptr;
}

Node* directory_from_vnode(const vfs::Vnode& node) {
    for (Volume& volume : g_volumes) {
        if (!volume.in_use) {
            continue;
        }
        for (Node* entry = volume.nodes; entry != nullptr; entry = entry->next) {
            if (entry->directory && entry->vnode == &node) {
                return entry;
            }
        }
    }
    return nullptr;
}

// The published file record of inode `ino`, or nullptr.
Node* file_node_of(Volume& volume, uint64_t ino) {
    for (Node* entry = volume.nodes; entry != nullptr; entry = entry->next) {
        if (!entry->directory && !entry->unlinked && entry->ino == ino && entry->vnode != nullptr) {
            return entry;
        }
    }
    return nullptr;
}

Node* node_at(Volume& volume, const char* inner) {
    for (Node* entry = volume.nodes; entry != nullptr; entry = entry->next) {
        if (!entry->unlinked && strcmp(entry->path, inner) == 0) {
            return entry;
        }
    }
    return nullptr;
}

// A node's inode's owner, mode and time on its vnode, where the VFS checks
// permissions.
void publish_stat(vfs::Vnode& node, const struct sxfs3_stat& st, bool writable) {
    vfs::set_ownership(node, st.uid, st.gid, st.mode);
    node.mtime = st.mtime > 0 ? static_cast<uint64_t>(st.mtime) : 0;
    if (node.type == vfs::NodeType::file) {
        node.size = static_cast<size_t>(st.size);
        node.writable = writable;
    } else if (node.type == vfs::NodeType::symlink) {
        node.size = static_cast<size_t>(st.size);
    }
}

const char* inner_path(const Volume& volume, const char* path) {
    const char* inner = fs::path_below(volume.mount_point, path);
    return inner != nullptr && *inner != 0 ? inner : nullptr;
}

Status writable_volume(const Volume* volume) {
    if (volume == nullptr) {
        return Status::invalid;
    }
    return volume->writable ? Status::ok : Status::read_only;
}

/* --- Publishing ----------------------------------------------------------- */

struct Listed {
    uint64_t ino;
    uint8_t type;
    uint16_t name_length;
    char name[vfs::kMaxPathComponentLength];
};

struct Listing {
    Listed* items;
    size_t count;
    size_t capacity;
    size_t too_long;
    bool failed;
};

int collect(void* cookie, const char* name, uint32_t length, uint64_t ino, uint8_t type) {
    Listing& listing = *static_cast<Listing*>(cookie);
    if (length >= vfs::kMaxPathComponentLength) {
        ++listing.too_long;
        return 0;
    }
    if (listing.count == listing.capacity) {
        const size_t capacity = listing.capacity == 0 ? 32 : listing.capacity * 2;
        Listed* grown = static_cast<Listed*>(heap::allocate(capacity * sizeof(Listed)));
        if (grown == nullptr) {
            listing.failed = true;
            return 1;
        }
        if (listing.items != nullptr) {
            memcpy(grown, listing.items, listing.count * sizeof(Listed));
            heap::free(listing.items);
        }
        listing.items = grown;
        listing.capacity = capacity;
    }
    Listed& item = listing.items[listing.count++];
    item.ino = ino;
    item.type = type;
    item.name_length = static_cast<uint16_t>(length);
    memcpy(item.name, name, length);
    item.name[length] = 0;
    return 0;
}

// Scratch for one directory's publication, on the heap: two paths of
// kMaxPathLength would take a fair part of the 32 KiB kernel stack.
struct PublishScratch {
    char child[vfs::kMaxPathLength];
    char absolute[vfs::kMaxPathLength];
};

Status publish_entries(Volume& volume, uint8_t id, uint64_t dir_ino, const char* inner) {
    Listing listing = {};
    int rc = SXFS3_OK;
    {
        Call call(volume);
        rc = sxfs3_readdir(volume.library, dir_ino, collect, &listing);
    }
    if (listing.failed) {
        heap::free(listing.items);
        return Status::no_space;
    }
    if (rc != SXFS3_OK) {
        heap::free(listing.items);
        return status_of(rc);
    }
    PublishScratch* scratch = static_cast<PublishScratch*>(heap::allocate(sizeof(PublishScratch)));
    if (scratch == nullptr) {
        heap::free(listing.items);
        return Status::no_space;
    }
    const size_t inner_length = strlen(inner);
    size_t skipped = listing.too_long;
    Status status = Status::ok;
    for (size_t i = 0; i < listing.count && status == Status::ok; ++i) {
        const Listed& item = listing.items[i];
        if (inner_length + 1 + item.name_length >= sizeof(scratch->child)) {
            ++skipped;
            continue;
        }
        memcpy(scratch->child, inner, inner_length);
        scratch->child[inner_length] = '/';
        memcpy(scratch->child + inner_length + 1, item.name, item.name_length + 1u);
        if (!fs::join_mount_path(volume.mount_point, scratch->child + 1, scratch->absolute,
                                 sizeof(scratch->absolute))) {
            ++skipped;
            continue;
        }
        struct sxfs3_stat st = {};
        {
            Call call(volume);
            rc = sxfs3_stat(volume.library, item.ino, &st);
        }
        if (rc != SXFS3_OK) {
            status = status_of(rc);
            break;
        }
        const bool directory = item.type == SXFS3_DT_DIRECTORY;
        const bool symlink = item.type == SXFS3_DT_SYMLINK;
        if (item.type == SXFS3_DT_FILE && st.link_count > 1) {
            // A second name of a file already published elsewhere: the same
            // object under this name too (VFS-B).
            if (Node* published = file_node_of(volume, item.ino)) {
                if (vfs::install_volume_link(scratch->absolute, *published->vnode) == nullptr) {
                    status = Status::no_space;
                    break;
                }
                continue;
            }
        }
        Node* entry = new_node(id, directory, item.ino, scratch->child);
        if (entry == nullptr) {
            status = Status::no_space;
            break;
        }
        vfs::Vnode* vnode = directory
            ? vfs::publish_volume_directory(scratch->absolute, driver_ref())
            : symlink ? vfs::install_volume_symlink(scratch->absolute, driver_ref(), entry, static_cast<size_t>(st.size))
                      : vfs::install_volume_file(scratch->absolute, driver_ref(), entry,
                                                 static_cast<size_t>(st.size), volume.writable);
        if (vnode == nullptr) {
            free_node(entry);
            status = Status::no_space;
            break;
        }
        if (directory && vnode->volume_driver != &driver_ref()) {
            // Another volume is mounted there: it publishes that directory.
            free_node(entry);
            continue;
        }
        entry->vnode = vnode;
        publish_stat(*vnode, st, volume.writable);
        link_node(volume, entry);
    }
    if (skipped != 0) {
        console::printf("sxfs3: %s%s: %u entries left out (name or path too long)\n", volume.mount_point, inner,
                        static_cast<unsigned>(skipped));
    }
    heap::free(scratch);
    heap::free(listing.items);
    return status;
}

/* --- fs::Driver: mounting ------------------------------------------------- */

fs::VolumeId probe(size_t device_index, const char* mount_point) {
    if (mount_point == nullptr || *mount_point != '/' || strlen(mount_point) >= fs::kMountPointCapacity) {
        return fs::kInvalidVolume;
    }
    block::DeviceInfo info = {};
    if (!block::device_info(device_index, info) || !info.present ||
        info.sector_count < SXFS3_MIN_TOTAL_BLOCKS * kSectorsPerBlock) {
        return fs::kInvalidVolume;
    }
    uint8_t sector[block::kSectorSize] = {};
    if (!block::read(device_index, 0, 1, sector) || !sxfs3::is_superblock(sector)) {
        return fs::kInvalidVolume;
    }
    for (uint8_t id = 0; id < kMaxVolumes; ++id) {
        Volume& volume = g_volumes[id];
        if (volume.in_use) {
            continue;
        }
        memset(&volume, 0, sizeof(volume));
        volume.device_index = device_index;
        volume.device_blocks = info.sector_count / kSectorsPerBlock;
        volume.backend = {&volume, backend_read, backend_write, backend_flush, backend_now};
        // Read-only, so probe writes nothing: a pending journal is replayed
        // into the cache only. attach reopens it writable.
        sxfs3_open_report report = {};
        const int rc = sxfs3_open(&volume.backend, 0, &volume.library, &report);
        if (rc != SXFS3_OK) {
            console::printf("sxfs3: %s: v3 superblock, but the volume does not open: %s\n",
                            info.name != nullptr ? info.name : "?", sxfs3_strerror(rc));
            memset(&volume, 0, sizeof(volume));
            return fs::kInvalidVolume;
        }
        if (sxfs3_superblock(volume.library)->total_blocks > volume.device_blocks) {
            console::printf("sxfs3: %s: the volume is larger than its device\n", info.name != nullptr ? info.name : "?");
            (void)sxfs3_close(volume.library);
            memset(&volume, 0, sizeof(volume));
            return fs::kInvalidVolume;
        }
        sxfs3_set_cache_budget(volume.library, kCacheBudget);
        volume.in_use = true;
        volume.writable = info.writable;
        memcpy(volume.mount_point, mount_point, strlen(mount_point) + 1);
        return id;
    }
    return fs::kInvalidVolume;
}

bool attach(fs::VolumeId id, bool read_only) {
    Volume* volume = volume_for_id(id);
    if (volume == nullptr) {
        return false;
    }
    if (read_only) {
        volume->writable = false;
    }
    if (volume->writable) {
        // The writable open replays the journal home, frees the orphans and
        // clears CLEAN. A volume that refuses (an unknown ro_compat feature,
        // a device error) stays mounted read-only, as probe opened it.
        sxfs3_volume* writable = nullptr;
        sxfs3_open_report report = {};
        (void)sxfs3_close(volume->library);
        volume->library = nullptr;
        int rc = sxfs3_open(&volume->backend, SXFS3_OPEN_WRITE, &writable, &report);
        if (rc == SXFS3_OK) {
            volume->library = writable;
            if (report.replayed != 0 || report.orphans_freed != 0) {
                console::printf("sxfs3: %s: %u journal transaction(s) replayed, %u orphan(s) freed\n",
                                volume->mount_point, report.replayed, report.orphans_freed);
            }
        } else {
            console::printf("sxfs3: %s: mounted read-only (%s)\n", volume->mount_point, sxfs3_strerror(rc));
            volume->writable = false;
            rc = sxfs3_open(&volume->backend, 0, &volume->library, nullptr);
            if (rc != SXFS3_OK) {
                volume->library = nullptr;
                return false;
            }
        }
        sxfs3_set_cache_budget(volume->library, kCacheBudget);
        sxfs3_set_holder(volume->library, backend_held, volume);
    }
    vfs::Vnode* root = vfs::install_volume_directory(volume->mount_point, driver_ref());
    if (root == nullptr) {
        return false;
    }
    struct sxfs3_stat st = {};
    {
        Call call(*volume);
        if (sxfs3_stat(volume->library, sxfs3_root(volume->library), &st) == SXFS3_OK) {
            publish_stat(*root, st, volume->writable);
        }
    }
    volume->root = root;
    return true;
}

void unmount(fs::VolumeId id) {
    Volume* volume = volume_for_id(id);
    if (volume == nullptr) {
        return;
    }
    if (volume->library != nullptr) {
        Call call(*volume);
        const int rc = sxfs3_close(volume->library);
        if (rc != SXFS3_OK) {
            console::printf("sxfs3: %s: closing failed: %s\n", volume->mount_point, sxfs3_strerror(rc));
        }
    }
    free_nodes(*volume);
    memset(volume, 0, sizeof(*volume));
}

/* --- fs::Driver: files ---------------------------------------------------- */

Status read(vfs::Vnode& node, size_t offset, void* buffer, size_t count) {
    Node* file = file_from_vnode(node);
    Volume* volume = file != nullptr ? volume_for_id(file->volume) : nullptr;
    if (volume == nullptr) {
        return Status::invalid;
    }
    Call call(*volume);
    size_t got = 0;
    const int rc = sxfs3_read(volume->library, file->ino, offset, buffer, count, &got);
    if (rc != SXFS3_OK) {
        return status_of(rc);
    }
    return got == count ? Status::ok : Status::io_error;
}

void refresh_size(Volume& volume, Node& file, vfs::Vnode& node) {
    struct sxfs3_stat st = {};
    if (sxfs3_stat(volume.library, file.ino, &st) == SXFS3_OK) {
        node.size = static_cast<size_t>(st.size);
        node.mtime = st.mtime > 0 ? static_cast<uint64_t>(st.mtime) : node.mtime;
    }
}

// `truncate` empties the file first and writes from 0. A full volume keeps
// what fit, in kWritePiece pieces: `written` says how much, and nothing
// written at all is the failure.
Status write(vfs::Vnode& node, size_t offset, const void* buffer, size_t count, bool truncate, size_t& written) {
    written = 0;
    Node* file = file_from_vnode(node);
    Volume* volume = file != nullptr ? volume_for_id(file->volume) : nullptr;
    const Status allowed = writable_volume(volume);
    if (file == nullptr || allowed != Status::ok) {
        return file == nullptr ? Status::invalid : allowed;
    }
    Call call(*volume);
    int rc = SXFS3_OK;
    if (truncate) {
        rc = sxfs3_truncate(volume->library, file->ino, 0);
        offset = 0;
    }
    const uint8_t* bytes = static_cast<const uint8_t*>(buffer);
    while (rc == SXFS3_OK && written < count) {
        const size_t piece = count - written < kWritePiece ? count - written : kWritePiece;
        rc = sxfs3_write(volume->library, file->ino, offset + written, bytes + written, piece);
        if (rc == SXFS3_OK) {
            written += piece;
        }
    }
    if (rc == SXFS3_OK && count == 0 && !truncate) {
        // A zero-length write at a position past the end grows the file, as
        // a write that starts there would.
        struct sxfs3_stat st = {};
        rc = sxfs3_stat(volume->library, file->ino, &st);
        if (rc == SXFS3_OK && offset > st.size) {
            rc = sxfs3_truncate(volume->library, file->ino, offset);
        }
    }
    refresh_size(*volume, *file, node);
    if (rc != SXFS3_OK && written == 0) {
        return status_of(rc);
    }
    return Status::ok;
}

Status truncate(vfs::Vnode& node, size_t size) {
    Node* file = file_from_vnode(node);
    Volume* volume = file != nullptr ? volume_for_id(file->volume) : nullptr;
    const Status allowed = writable_volume(volume);
    if (file == nullptr || allowed != Status::ok) {
        return file == nullptr ? Status::invalid : allowed;
    }
    Call call(*volume);
    const int rc = sxfs3_truncate(volume->library, file->ino, size);
    refresh_size(*volume, *file, node);
    return status_of(rc);
}

Status unlink(vfs::Vnode& node, bool keep_open) {
    Node* file = file_from_vnode(node);
    Volume* volume = file != nullptr ? volume_for_id(file->volume) : nullptr;
    const Status allowed = writable_volume(volume);
    if (file == nullptr || file->unlinked || allowed != Status::ok) {
        return file == nullptr || file->unlinked ? Status::invalid : allowed;
    }
    // The VFS knows the name the file has now; the record's path may be one
    // of several names it had (hard links).
    vfs::PathBuffer path;
    const char* inner = nullptr;
    if (path == nullptr || !vfs::path_of(node, path, path.capacity()) ||
        (inner = inner_path(*volume, path)) == nullptr) {
        return Status::invalid;
    }
    int rc = SXFS3_OK;
    {
        Call call(*volume);
        volume->keep_ino = keep_open ? file->ino : 0;
        rc = sxfs3_unlink(volume->library, inner);
        volume->keep_ino = 0;
    }
    if (rc != SXFS3_OK) {
        return status_of(rc);
    }
    if (keep_open) {
        file->unlinked = true;
        file->path[0] = 0;
    } else {
        node.data = nullptr;
        drop_node(*volume, file);
    }
    return Status::ok;
}

// A symbolic link's target, by inode.
Status read_link(vfs::Vnode& node, char* out, size_t capacity, size_t& length) {
    length = 0;
    Node* link = file_from_vnode(node);
    Volume* volume = link != nullptr ? volume_for_id(link->volume) : nullptr;
    if (volume == nullptr) {
        return Status::invalid;
    }
    Call call(*volume);
    return status_of(sxfs3_readlink(volume->library, link->ino, out, capacity, &length));
}

Status create_symlink(fs::VolumeId id, const char* path, const char* target, const vfs::Ownership& owner,
                      vfs::Vnode*& created) {
    created = nullptr;
    Volume* volume = volume_for_id(id);
    const Status allowed = writable_volume(volume);
    if (allowed != Status::ok) {
        return allowed;
    }
    const char* inner = inner_path(*volume, path);
    if (inner == nullptr) {
        return Status::invalid;
    }
    uint64_t ino = 0;
    struct sxfs3_stat st = {};
    int rc = SXFS3_OK;
    {
        Call call(*volume);
        rc = sxfs3_symlink(volume->library, inner, target, strlen(target), owner.uid, owner.gid, &ino);
        if (rc == SXFS3_OK) {
            rc = sxfs3_stat(volume->library, ino, &st);
        }
    }
    if (rc != SXFS3_OK) {
        return status_of(rc);
    }
    Node* entry = new_node(static_cast<uint8_t>(id), false, ino, inner);
    vfs::Vnode* vnode =
        entry != nullptr ? vfs::install_volume_symlink(path, driver_ref(), entry, static_cast<size_t>(st.size)) : nullptr;
    if (vnode == nullptr) {
        Call call(*volume);
        (void)sxfs3_unlink(volume->library, inner);
        if (entry != nullptr) {
            free_node(entry);
        }
        return Status::no_space;
    }
    entry->vnode = vnode;
    publish_stat(*vnode, st, volume->writable);
    link_node(*volume, entry);
    created = vnode;
    return Status::ok;
}

// One name of a file with several goes; the file keeps the others.
Status unlink_name(vfs::Vnode& node, const char* removed_path, const char*) {
    Node* file = file_from_vnode(node);
    Volume* volume = file != nullptr ? volume_for_id(file->volume) : nullptr;
    const Status allowed = writable_volume(volume);
    if (file == nullptr || allowed != Status::ok) {
        return file == nullptr ? Status::invalid : allowed;
    }
    const char* inner = inner_path(*volume, removed_path);
    if (inner == nullptr) {
        return Status::invalid;
    }
    Call call(*volume);
    return status_of(sxfs3_unlink(volume->library, inner));
}

void release(vfs::Vnode& node) {
    Node* file = file_from_vnode(node);
    Volume* volume = file != nullptr ? volume_for_id(file->volume) : nullptr;
    if (volume == nullptr || !file->unlinked) {
        return;
    }
    if (volume->writable) {
        Call call(*volume);
        // A failure leaves the inode on the orphan list; the next writable
        // open frees it.
        (void)sxfs3_release(volume->library, file->ino);
    }
    node.data = nullptr;
    drop_node(*volume, file);
}

Status remove_directory(vfs::Vnode& node) {
    Node* directory = directory_from_vnode(node);
    Volume* volume = directory != nullptr ? volume_for_id(directory->volume) : nullptr;
    const Status allowed = writable_volume(volume);
    if (directory == nullptr || allowed != Status::ok) {
        return directory == nullptr ? Status::invalid : allowed;
    }
    int rc = SXFS3_OK;
    {
        Call call(*volume);
        rc = sxfs3_rmdir(volume->library, directory->path);
    }
    if (rc != SXFS3_OK) {
        return status_of(rc);
    }
    drop_node(*volume, directory);
    return Status::ok;
}

void refresh(vfs::Vnode& node) {
    Node* file = file_from_vnode(node);
    Volume* volume = file != nullptr ? volume_for_id(file->volume) : nullptr;
    if (volume == nullptr) {
        return;
    }
    Call call(*volume);
    struct sxfs3_stat st = {};
    if (sxfs3_stat(volume->library, file->ino, &st) == SXFS3_OK) {
        publish_stat(node, st, volume->writable);
    }
}

/* --- fs::Driver: paths ---------------------------------------------------- */

Status create(fs::VolumeId id, const char* path, const vfs::Ownership& owner, bool directory,
              vfs::Vnode*& created) {
    created = nullptr;
    Volume* volume = volume_for_id(id);
    const Status allowed = writable_volume(volume);
    if (allowed != Status::ok) {
        return allowed;
    }
    const char* inner = inner_path(*volume, path);
    if (inner == nullptr) {
        return Status::invalid;
    }
    uint64_t ino = 0;
    int rc = SXFS3_OK;
    struct sxfs3_stat st = {};
    {
        Call call(*volume);
        const uint16_t permissions = static_cast<uint16_t>(owner.mode & vfs::kModePermissions);
        rc = directory ? sxfs3_mkdir(volume->library, inner, permissions, owner.uid, owner.gid, &ino)
                       : sxfs3_create(volume->library, inner, permissions, owner.uid, owner.gid, &ino);
        if (rc == SXFS3_OK) {
            rc = sxfs3_stat(volume->library, ino, &st);
        }
    }
    if (rc != SXFS3_OK) {
        return status_of(rc);
    }
    Node* entry = new_node(static_cast<uint8_t>(id), directory, ino, inner);
    vfs::Vnode* vnode = nullptr;
    if (entry != nullptr) {
        vnode = directory ? vfs::install_volume_directory(path, driver_ref())
                          : vfs::install_volume_file(path, driver_ref(), entry, 0, true);
    }
    if (vnode == nullptr) {
        // The tree is full: the name must not stay on the disk unpublished.
        Call call(*volume);
        (void)(directory ? sxfs3_rmdir(volume->library, inner) : sxfs3_unlink(volume->library, inner));
        if (entry != nullptr) {
            free_node(entry);
        }
        return Status::no_space;
    }
    entry->vnode = vnode;
    publish_stat(*vnode, st, true);
    link_node(*volume, entry);
    created = vnode;
    return Status::ok;
}

Status create_file(fs::VolumeId id, const char* path, const vfs::Ownership& owner, vfs::Vnode*& created) {
    return create(id, path, owner, false, created);
}

Status create_directory(fs::VolumeId id, const char* path, const vfs::Ownership& owner, vfs::Vnode*& created) {
    return create(id, path, owner, true, created);
}

bool path_under(const char* path, const char* prefix, size_t prefix_length) {
    return strncmp(path, prefix, prefix_length) == 0 && (path[prefix_length] == 0 || path[prefix_length] == '/');
}

// Moves a name in one transaction, replacing what the new name held. With
// a directory, the path every record below it carries moves too; every new
// path is checked to fit before the disk changes.
Status rename(fs::VolumeId id, const char* old_path, const char* new_path, bool keep_replaced_open) {
    Volume* volume = volume_for_id(id);
    const Status allowed = writable_volume(volume);
    if (allowed != Status::ok) {
        return allowed;
    }
    const char* old_inner = inner_path(*volume, old_path);
    const char* new_inner = inner_path(*volume, new_path);
    if (old_inner == nullptr || new_inner == nullptr) {
        return Status::invalid;
    }
    const size_t old_length = strlen(old_inner);
    const size_t new_length = strlen(new_inner);
    for (Node* entry = volume->nodes; entry != nullptr; entry = entry->next) {
        if (entry->unlinked || !path_under(entry->path, old_inner, old_length)) {
            continue;
        }
        const size_t renamed_length = strlen(entry->path) - old_length + new_length;
        if (renamed_length >= vfs::kMaxPathLength) {
            return Status::name_too_long;
        }
        if (!reserve_path(*entry, renamed_length)) {
            return Status::no_space;
        }
    }
    int rc = SXFS3_OK;
    Node* replaced = nullptr;
    bool replaced_lives = false;
    {
        Call call(*volume);
        uint64_t target = 0;
        if (sxfs3_lookup(volume->library, new_inner, &target) == SXFS3_OK) {
            replaced = file_node_of(*volume, target);
            if (replaced == nullptr) {
                replaced = node_at(*volume, new_inner);
            }
            if (keep_replaced_open) {
                volume->keep_ino = target;
            }
        }
        rc = sxfs3_rename(volume->library, old_inner, new_inner);
        volume->keep_ino = 0;
        // A file with another name lives on under it.
        struct sxfs3_stat st = {};
        if (rc == SXFS3_OK && replaced != nullptr && !replaced->directory &&
            sxfs3_stat(volume->library, replaced->ino, &st) == SXFS3_OK && st.link_count > 0) {
            replaced_lives = true;
        }
    }
    if (rc != SXFS3_OK) {
        return status_of(rc);
    }
    if (replaced != nullptr && !replaced_lives) {
        if (keep_replaced_open && !replaced->directory) {
            replaced->unlinked = true;
            replaced->path[0] = 0;
        } else {
            if (replaced->vnode != nullptr && !replaced->directory) {
                replaced->vnode->data = nullptr;
            }
            drop_node(*volume, replaced);
        }
    }
    for (Node* entry = volume->nodes; entry != nullptr; entry = entry->next) {
        if (entry->unlinked || !path_under(entry->path, old_inner, old_length)) {
            continue;
        }
        const size_t tail = strlen(entry->path) - old_length;
        memmove(entry->path + new_length, entry->path + old_length, tail + 1);
        memcpy(entry->path, new_inner, new_length);
    }
    return Status::ok;
}

// The volume and inode of any vnode the driver published: a file, a
// directory, or a mount point.
Volume* inode_of(const vfs::Vnode& node, uint64_t& ino) {
    if (Node* entry = file_from_vnode(node)) {
        ino = entry->ino;
        return volume_for_id(entry->volume);
    }
    if (Node* entry = directory_from_vnode(node)) {
        ino = entry->ino;
        return volume_for_id(entry->volume);
    }
    for (Volume& candidate : g_volumes) {
        if (candidate.in_use && candidate.root == &node) {
            ino = sxfs3_root(candidate.library);
            return &candidate;
        }
    }
    return nullptr;
}

// futimens, SetFileTime.
Status set_mtime(vfs::Vnode& node, uint64_t mtime) {
    uint64_t ino = 0;
    Volume* volume = inode_of(node, ino);
    const Status allowed = writable_volume(volume);
    if (allowed != Status::ok) {
        return allowed;
    }
    if (mtime > static_cast<uint64_t>(INT64_MAX)) {
        return Status::invalid;
    }
    Call call(*volume);
    struct sxfs3_attr attr = {};
    attr.mtime = static_cast<int64_t>(mtime);
    return status_of(sxfs3_set_attr(volume->library, ino, SXFS3_ATTR_MTIME, &attr));
}

// chmod and chown: the type never changes.
Status set_ownership(vfs::Vnode& node, uint32_t uid, uint32_t gid, uint16_t mode) {
    uint64_t ino = 0;
    Volume* volume = inode_of(node, ino);
    const Status allowed = writable_volume(volume);
    if (allowed != Status::ok) {
        return allowed;
    }
    Call call(*volume);
    struct sxfs3_stat st = {};
    int rc = sxfs3_stat(volume->library, ino, &st);
    if (rc == SXFS3_OK && (mode & vfs::kModeTypeMask) != 0 &&
        (mode & vfs::kModeTypeMask) != (st.mode & vfs::kModeTypeMask)) {
        return Status::invalid;
    }
    struct sxfs3_attr attr = {};
    attr.mode = static_cast<uint16_t>(mode & vfs::kModePermissions);
    attr.uid = uid;
    attr.gid = gid;
    if (rc == SXFS3_OK) {
        rc = sxfs3_set_attr(volume->library, ino, SXFS3_ATTR_MODE | SXFS3_ATTR_UID | SXFS3_ATTR_GID, &attr);
    }
    return status_of(rc);
}

/* --- fs::Driver: the volume ----------------------------------------------- */

bool stats(fs::VolumeId id, fs::VolumeStats& out) {
    Volume* volume = volume_for_id(id);
    if (volume == nullptr) {
        return false;
    }
    const struct sxfs3_superblock* sb = sxfs3_superblock(volume->library);
    out.writable = volume->writable;
    // Inodes in use, directories included: the format keeps the count, and
    // walking a million inodes to tell files apart is not a stats call.
    out.file_count = static_cast<size_t>(sb->used_inodes);
    out.total_bytes = sb->total_blocks * SXFS3_BLOCK_SIZE;
    out.free_bytes = sb->free_blocks * SXFS3_BLOCK_SIZE;
    out.used_bytes = out.total_bytes >= out.free_bytes ? out.total_bytes - out.free_bytes : 0;
    return true;
}

// Commits what is pending and checkpoints the journal, then waits for the
// device.
bool sync(fs::VolumeId id) {
    Volume* volume = volume_for_id(id);
    if (volume == nullptr) {
        return false;
    }
    if (!volume->writable) {
        return true;
    }
    int rc = SXFS3_OK;
    {
        Call call(*volume);
        rc = sxfs3_sync(volume->library);
    }
    return rc == SXFS3_OK && block::sync(volume->device_index);
}

bool sync_deferred(fs::VolumeId id) {
    Volume* volume = volume_for_id(id);
    if (volume == nullptr) {
        return false;
    }
    if (!volume->writable) {
        return true;
    }
    int rc = SXFS3_OK;
    {
        Call call(*volume);
        rc = sxfs3_sync(volume->library);
    }
    return rc == SXFS3_OK && block::flush(volume->device_index);
}

// The volume and the inode of a directory the driver stamped, and its path.
Volume* directory_volume(const vfs::Vnode& node, const char*& inner, uint64_t& ino) {
    for (Volume& volume : g_volumes) {
        if (volume.in_use && volume.root == &node) {
            inner = "";
            ino = sxfs3_root(volume.library);
            return &volume;
        }
    }
    Node* directory = directory_from_vnode(node);
    if (directory == nullptr) {
        return nullptr;
    }
    inner = directory->path;
    ino = directory->ino;
    return volume_for_id(directory->volume);
}

Status populate(vfs::Vnode& node) {
    const char* inner = nullptr;
    uint64_t ino = 0;
    Volume* volume = directory_volume(node, inner, ino);
    if (volume == nullptr) {
        return Status::ok;
    }
    return publish_entries(*volume, static_cast<uint8_t>(volume - g_volumes), ino, inner);
}

// The VFS gives a published entry's slot back; it stays on the disk.
void forget(vfs::Vnode& node) {
    Node* entry = file_from_vnode(node);
    if (entry == nullptr) {
        entry = directory_from_vnode(node);
    }
    Volume* volume = entry != nullptr ? volume_for_id(entry->volume) : nullptr;
    if (volume == nullptr || entry->unlinked) {
        return;
    }
    drop_node(*volume, entry);
}

const fs::Driver kDriver = {
    .name = "sxfs3",
    // Above SxFS v2 (100). Neither claims the other's volumes (the version
    // after the shared magic tells them apart); the order only says who looks
    // first.
    .priority = 110,
    .can_be_root = true,
    .probe = &probe,
    .attach = &attach,
    .unmount = &unmount,
    .read = &read,
    .write = &write,
    .truncate = &truncate,
    .unlink = &unlink,
    .unlink_name = &unlink_name,
    .remove_directory = &remove_directory,
    .refresh = &refresh,
    .release = &release,
    .create_file = &create_file,
    .create_directory = &create_directory,
    .rename = &rename,
    .replaces_on_rename = true,
    .set_ownership = &set_ownership,
    .stats = &stats,
    .sync = &sync,
    // v3 records owners per inode.
    .adopt_owner = nullptr,
    .sync_deferred = &sync_deferred,
    .populate = &populate,
    .forget = &forget,
    .max_file_size = kMaxFileSize,
    .set_mtime = &set_mtime,
    .read_link = &read_link,
    .create_symlink = &create_symlink,
};

const fs::Driver& driver_ref() {
    return kDriver;
}

} // namespace

namespace sxfs3 {

const fs::Driver& driver() {
    return kDriver;
}

bool check(fs::VolumeId id, sxfs3_check_report& out) {
    Volume* volume = volume_for_id(id);
    if (volume == nullptr || volume->library == nullptr) {
        return false;
    }
    Call call(*volume);
    return sxfs3_check(volume->library, &out) == SXFS3_OK;
}

} // namespace sxfs3
