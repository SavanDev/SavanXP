#include "kernel/vfs.hpp"

#include <stdint.h>

#include "kernel/block.hpp"
#include "kernel/fs.hpp"
#include "kernel/string.hpp"
#include "abi/savanxp_abi.h"

namespace {

// The initramfs, /dev, and every file and directory of the mounted volumes.
constexpr size_t kMaxNodes = 2048;
constexpr size_t kMaxNameLength = vfs::kMaxPathComponentLength;
constexpr size_t kMaxDynamicFiles = 32;
constexpr size_t kDynamicFileCapacity = 16384;
// Components in one path: a 1 KiB path of short names can be deep.
constexpr size_t kMaxNormalizedPathComponents = 64;

// Names up to this many bytes (the NUL included) live in the slot; longer
// ones, up to kMaxNameLength, on the heap at their own size. Most names are
// short, and 2048 slots of 256 bytes each would be half a megabyte.
constexpr size_t kInlineNameLength = 48;

// A slot is an entry of the tree: a name, its place under a parent, and the
// object it names. The object is the slot's own vnode, unless `target` says
// the entry is another name for the file in slot `target` (a hard link on a
// volume that keeps them, VFS-B). The root (slot 0) is never a target, so 0
// means "its own". Lookups and holders work on the object; only unlink,
// rename and enumeration care which name was used.
struct NodeSlot {
    vfs::Vnode vnode;
    char name[kInlineNameLength];
    int target;
    // The entries that name this slot's vnode besides the slot itself.
    uint32_t aliases;
};

struct DynamicFile {
    bool in_use;
    size_t size;
    uint8_t storage[kDynamicFileCapacity];
};

NodeSlot g_nodes[kMaxNodes] = {};
DynamicFile g_dynamic_files[kMaxDynamicFiles] = {};
size_t g_node_count = 0;
// Slots given back by retire_node and detach_subtree, linked through
// vnode.next_sibling. A slot is given back only when nothing holds its node,
// and its content_generation survives reuse and moves on, so a cache keyed on
// (vnode, generation) never takes the next file in the slot for the last one
// (docs/kernel/SECTIONS.md).
int g_free_nodes = -1;
size_t g_free_listed = 0;
// Stamps Vnode::last_used each time a directory is looked into, so trim()
// gives back the directories nobody visited lately first.
uint32_t g_use_clock = 0;
// Bumps on every change to the names on a volume (create, remove, rename,
// mount): a driver's listing taken before it is read again (VFS-C slice 7).
uint32_t g_namespace_generation = 0;
// A driver is publishing what it just made or found (install_volume_*):
// lookups do not ask a driver about the names on the way, which are
// published already, nor about the one being published.
int g_publishing = 0;
vfs::ChangeObserver g_change_observer = nullptr;
bool g_ready = false;
int g_last_error = SX_ENOENT;
bool node_is_held(const vfs::Vnode& node) {
    return __atomic_load_n(&node.references, __ATOMIC_ACQUIRE) != 0;
}

bool node_is_pinned(const vfs::Vnode& node) {
    return __atomic_load_n(&node.pins, __ATOMIC_ACQUIRE) != 0;
}

// A node that has a name in the tree: not invalidated, and not unlinked while
// held.
bool node_is_named(const vfs::Vnode& node) {
    return node.type != vfs::NodeType::invalid && !node.unlinked;
}

void notify_dir(int dir_index, uint32_t mask) {
    if (g_change_observer == nullptr || mask == 0 || dir_index < 0 ||
        static_cast<size_t>(dir_index) >= g_node_count) {
        return;
    }
    const vfs::Vnode& dir = g_nodes[dir_index].vnode;
    if (dir.type == vfs::NodeType::directory && !dir.unlinked) {
        g_change_observer(dir, mask);
    }
}

void notify_parents(const vfs::Vnode& node, uint32_t mask) {
    if (g_change_observer == nullptr || mask == 0) {
        return;
    }
    const NodeSlot* slot = reinterpret_cast<const NodeSlot*>(&node);
    if (slot < g_nodes || slot >= g_nodes + g_node_count || node.type == vfs::NodeType::invalid) {
        return;
    }
    const int slot_index = static_cast<int>(slot - g_nodes);
    if (!node.unlinked && node.parent >= 0) {
        notify_dir(node.parent, mask);
    }
    if (slot->aliases > 0) {
        for (size_t i = 0; i < g_node_count; ++i) {
            if (g_nodes[i].target == slot_index && node_is_named(g_nodes[i].vnode)) {
                notify_dir(g_nodes[i].vnode.parent, mask);
            }
        }
    }
}

bool parse_hex_u32(const char* text, size_t count, uint32_t& value_out) {
    uint32_t value = 0;
    for (size_t index = 0; index < count; ++index) {
        const char digit = text[index];
        uint32_t nibble = 0;
        if (digit >= '0' && digit <= '9') {
            nibble = static_cast<uint32_t>(digit - '0');
        } else if (digit >= 'a' && digit <= 'f') {
            nibble = static_cast<uint32_t>(digit - 'a' + 10);
        } else if (digit >= 'A' && digit <= 'F') {
            nibble = static_cast<uint32_t>(digit - 'A' + 10);
        } else {
            return false;
        }
        value = (value << 4) | nibble;
    }
    value_out = value;
    return true;
}

// Gives back a name kept on the heap. The slot's vnode.name is left alone.
void release_name(NodeSlot& slot) {
    if (slot.vnode.name != nullptr && slot.vnode.name != slot.name) {
        heap::free(const_cast<char*>(slot.vnode.name));
    }
}

// Where a name of `length` bytes will live in `slot`: the slot itself, or a
// new heap string. nullptr when it is too long or the heap is out.
char* name_storage(NodeSlot& slot, size_t length) {
    if (length >= kMaxNameLength) {
        return nullptr;
    }
    if (length < kInlineNameLength) {
        return slot.name;
    }
    return static_cast<char*>(heap::allocate(length + 1, 1));
}

int add_node(vfs::NodeType type, const char* name, int parent) {
    const size_t name_length = strlen(name);
    if (name_length >= kMaxNameLength) {
        return -1;
    }
    // A long name is allocated before a slot is taken, so a full heap takes
    // nothing.
    char* heap_name = nullptr;
    if (name_length >= kInlineNameLength) {
        heap_name = static_cast<char*>(heap::allocate(name_length + 1, 1));
        if (heap_name == nullptr) {
            return -1;
        }
    }
    int node_index = -1;
    if (g_free_nodes >= 0) {
        node_index = g_free_nodes;
        g_free_nodes = g_nodes[node_index].vnode.next_sibling;
        --g_free_listed;
    } else if (g_node_count < kMaxNodes) {
        node_index = static_cast<int>(g_node_count++);
    } else {
        heap::free(heap_name);
        return -1;
    }

    NodeSlot& slot = g_nodes[node_index];
    const uint32_t generation = slot.vnode.content_generation;
    memset(&slot, 0, sizeof(slot));
    slot.vnode.content_generation = generation;
    char* storage = heap_name != nullptr ? heap_name : slot.name;
    memcpy(storage, name, name_length + 1);
    slot.vnode.type = type;
    slot.vnode.backend = vfs::Backend::memory;
    slot.vnode.name = storage;
    slot.vnode.parent = parent;
    slot.vnode.first_child = -1;
    slot.vnode.next_sibling = -1;
    slot.vnode.last_used = g_use_clock;

    if (parent >= 0) {
        NodeSlot& parent_slot = g_nodes[parent];
        if (parent_slot.vnode.first_child < 0) {
            parent_slot.vnode.first_child = node_index;
        } else {
            int sibling = parent_slot.vnode.first_child;
            while (g_nodes[sibling].vnode.next_sibling >= 0) {
                sibling = g_nodes[sibling].vnode.next_sibling;
            }
            g_nodes[sibling].vnode.next_sibling = node_index;
        }
    }

    return node_index;
}

void retire_node(vfs::Vnode& node);

// A directory whose driver looks its names up one at a time and lists them
// without publishing them (VFS-C slice 7): it is never published whole.
bool listed_by_driver(const vfs::Vnode& directory) {
    const fs::Driver* driver = directory.volume_driver;
    return directory.type == vfs::NodeType::directory && driver != nullptr && driver->lookup != nullptr &&
           driver->read_directory != nullptr;
}

// A file's number from its driver's id (VFS-C slice 7): the driver's place
// in the registry above, so two drivers' ids never meet, and above every
// slot number node_number gives.
uint64_t file_number_of(const fs::Driver& driver, uint64_t id) {
    const uint64_t rank = static_cast<uint64_t>(fs::driver_index(driver)) + 1u;
    return (rank << 56) | (id & ((uint64_t(1) << 56) - 1u));
}

struct PublishingScope {
    PublishingScope() { ++g_publishing; }
    ~PublishingScope() { --g_publishing; }
};

// Publishes a volume directory's entries the first time it is looked into
// (VFS-C, docs/roadmaps/open/VFS_ROADMAP.md). It is marked published before
// the driver runs, because publishing looks the new names up in it. On a
// failure what was published is taken back -- none of it can be held yet --
// so the next look tries again; false, with last_error saying why.
bool populate_directory(int index) {
    vfs::Vnode& directory = g_nodes[index].vnode;
    directory.last_used = ++g_use_clock;
    if (directory.type != vfs::NodeType::directory || directory.populated || directory.volume_driver == nullptr ||
        directory.volume_driver->populate == nullptr || listed_by_driver(directory)) {
        return true;
    }
    const fs::Driver& driver = *directory.volume_driver;
    // New entries are appended: what follows the current last child is what
    // this populate published.
    int last_before = -1;
    for (int child = directory.first_child; child >= 0; child = g_nodes[child].vnode.next_sibling) {
        last_before = child;
    }
    directory.populated = true;
    const fs::Status status = driver.populate(directory);
    if (fs::ok(status)) {
        return true;
    }
    int child = last_before >= 0 ? g_nodes[last_before].vnode.next_sibling : directory.first_child;
    while (child >= 0) {
        const int next = g_nodes[child].vnode.next_sibling;
        vfs::Vnode& entry = g_nodes[child].vnode;
        if (!node_is_held(entry) && !node_is_pinned(entry) && entry.first_child < 0) {
            if (driver.forget != nullptr) {
                driver.forget(entry);
            }
            retire_node(entry);
        }
        child = next;
    }
    directory.populated = false;
    g_last_error = fs::error_of(status);
    return false;
}

// The published entry `name` of `parent` from slot `from` on, or -1. A
// volume's directory compares names by its format's rules (VFS-C).
int find_published_child(int parent, const char* name, int from) {
    const fs::Driver* driver = g_nodes[parent].vnode.volume_driver;
    bool (*same_name)(const char*, const char*) = driver != nullptr ? driver->same_name : nullptr;
    for (int index = from; index >= 0; index = g_nodes[index].vnode.next_sibling) {
        const vfs::Vnode& child = g_nodes[index].vnode;
        if (node_is_named(child) &&
            (same_name != nullptr ? same_name(child.name, name) : strcmp(child.name, name) == 0)) {
            return index;
        }
    }
    return -1;
}

int find_child(int parent, const char* name) {
    if (!populate_directory(parent)) {
        return -1;
    }
    vfs::Vnode& directory = g_nodes[parent].vnode;
    int index = find_published_child(parent, name, directory.first_child);
    if (index < 0 && g_publishing == 0 && listed_by_driver(directory) && !directory.unlinked) {
        // Not published: the driver publishes that one name, appended after
        // what the directory has now (VFS-C slice 7). A miss is not kept.
        int last = -1;
        for (int child = directory.first_child; child >= 0; child = g_nodes[child].vnode.next_sibling) {
            last = child;
        }
        const fs::Status status = directory.volume_driver->lookup(directory, name);
        if (!fs::ok(status)) {
            g_last_error = fs::error_of(status);
            return -1;
        }
        index = find_published_child(parent, name, last >= 0 ? g_nodes[last].vnode.next_sibling : directory.first_child);
        if (index < 0) {
            g_last_error = SX_ENOENT;
        }
    }
    if (index >= 0) {
        g_nodes[index].vnode.last_used = ++g_use_clock;
    }
    return index;
}

int ensure_directory_node(int parent, const char* name) {
    const int existing = find_child(parent, name);
    if (existing >= 0) {
        return existing;
    }
    return add_node(vfs::NodeType::directory, name, parent);
}

// Adds an initramfs entry below `parent`, creating the directories on the way.
// The CPIO header's uid, gid and mode become the entry's ownership.
bool add_entry(int parent, const char* path, vfs::NodeType type, const void* data, size_t size,
               uint32_t uid, uint32_t gid, uint32_t mode, uint32_t mtime) {
    char component[kMaxNameLength] = {};
    const char* cursor = path;

    while (*cursor == '/') {
        ++cursor;
    }

    if (*cursor == '\0') {
        return true;
    }

    for (;;) {
        size_t length = 0;
        while (cursor[length] != '\0' && cursor[length] != '/') {
            if (length + 1 < sizeof(component)) {
                component[length] = cursor[length];
            }
            ++length;
        }
        component[length < sizeof(component) ? length : (sizeof(component) - 1)] = '\0';

        if (cursor[length] == '/') {
            parent = ensure_directory_node(parent, component);
            if (parent < 0) {
                return false;
            }
            cursor += length + 1;
            continue;
        }

        int node = find_child(parent, component);
        if (node < 0) {
            node = add_node(type, component, parent);
        }
        if (node < 0) {
            return false;
        }
        g_nodes[node].vnode.type = type;
        g_nodes[node].vnode.data = const_cast<void*>(data);
        g_nodes[node].vnode.size = size;
        g_nodes[node].vnode.writable = false;
        g_nodes[node].vnode.uid = uid;
        g_nodes[node].vnode.gid = gid;
        g_nodes[node].vnode.mode = static_cast<uint16_t>(
            (type == vfs::NodeType::directory ? vfs::kModeDirectory : vfs::kModeFile) |
            (mode & vfs::kModePermissions));
        g_nodes[node].vnode.mtime = mtime;
        return true;
    }
}

int object_of(int index);

// Symbolic links followed in one resolution before it gives up (ELOOP), as
// Linux's MAXSYMLINKS.
constexpr int kMaxLinkHops = 40;

// The absolute path of the entry in slot `index`, from its parents.
bool slot_path(int index, char* out, size_t capacity) {
    const char* names[kMaxNormalizedPathComponents];
    size_t depth = 0;
    for (; index > 0; index = g_nodes[index].vnode.parent) {
        if (depth == kMaxNormalizedPathComponents) {
            return false;
        }
        names[depth++] = g_nodes[index].vnode.name;
    }
    size_t written = 0;
    out[written++] = '/';
    for (size_t level = depth; level > 0; --level) {
        const size_t length = strlen(names[level - 1]);
        if (written + length + 2 > capacity) {
            return false;
        }
        if (written > 1) {
            out[written++] = '/';
        }
        memcpy(out + written, names[level - 1], length);
        written += length;
    }
    out[written] = '\0';
    return true;
}

// A link's target into `out` (NUL-terminated), from its driver or, in the
// in-memory tree, from the node.
bool read_link_target(const vfs::Vnode& link, char* out, size_t capacity, size_t& length) {
    length = 0;
    if (link.type != vfs::NodeType::symlink || capacity == 0) {
        return false;
    }
    if (link.backend == vfs::Backend::volume) {
        if (link.volume_driver == nullptr || link.volume_driver->read_link == nullptr) {
            g_last_error = SX_EIO;
            return false;
        }
        const fs::Status status =
            link.volume_driver->read_link(const_cast<vfs::Vnode&>(link), out, capacity - 1, length);
        if (!fs::ok(status)) {
            g_last_error = fs::error_of(status);
            return false;
        }
    } else {
        if (link.data == nullptr || link.size >= capacity) {
            g_last_error = SX_EIO;
            return false;
        }
        length = link.size;
        memcpy(out, link.data, length);
    }
    out[length] = '\0';
    return length != 0;
}

// The entry a normalized path names. Symbolic links met on the way are
// followed, the last component's too when `follow_last` (stat, open) and not
// otherwise (lstat, readlink, unlink, rename: the link itself). A link's
// target is relative to the directory holding the link unless it starts
// with '/'. More than kMaxLinkHops links is ELOOP. For a second name of a
// file the result is that name's slot (object_of gives the file).
int resolve_path(const char* path, bool follow_last) {
    if (!g_ready || path == nullptr || g_node_count == 0) {
        return -1;
    }
    if (strcmp(path, "/") == 0 || *path == '\0') {
        return 0;
    }
    // Two buffers in turn: the path being walked and the one a link
    // rewrites it into. On the heap: a path is 1 KiB.
    vfs::PathBuffer first;
    vfs::PathBuffer second;
    vfs::PathBuffer target;
    if (first == nullptr || second == nullptr || target == nullptr) {
        g_last_error = SX_ENOMEM;
        return -1;
    }
    char* walking = first;
    char* spare = second;
    const size_t capacity = first.capacity();
    if (strlen(path) >= capacity) {
        return -1;
    }
    memcpy(walking, path, strlen(path) + 1);
    int hops = 0;
restart:
    int current = 0;
    const char* cursor = walking;
    while (*cursor == '/') {
        ++cursor;
    }
    char component[kMaxNameLength] = {};
    while (*cursor != '\0') {
        size_t length = 0;
        while (cursor[length] != '\0' && cursor[length] != '/') {
            if (length + 1 < sizeof(component)) {
                component[length] = cursor[length];
            }
            ++length;
        }
        component[length < sizeof(component) ? length : (sizeof(component) - 1)] = '\0';
        const int next = find_child(current, component);
        if (next < 0) {
            return -1;
        }
        cursor += length;
        while (*cursor == '/') {
            ++cursor;
        }
        const bool last = *cursor == '\0';
        const vfs::Vnode& object = g_nodes[object_of(next)].vnode;
        if (object.type == vfs::NodeType::symlink && (!last || follow_last)) {
            if (++hops > kMaxLinkHops) {
                g_last_error = SX_ELOOP;
                return -1;
            }
            size_t target_length = 0;
            if (!read_link_target(object, target, target.capacity(), target_length)) {
                return -1;
            }
            // spare = (the link's directory, for a relative target) + target
            // + what is left of the path; then normalized back into walking.
            size_t used = 0;
            if (target[0] != '/') {
                if (!slot_path(current, spare, capacity)) {
                    return -1;
                }
                used = strlen(spare);
                if (used + 1 >= capacity) {
                    return -1;
                }
                spare[used++] = '/';
            }
            const size_t rest = strlen(cursor);
            if (used + target_length + 1 + rest + 1 > capacity) {
                g_last_error = SX_ENAMETOOLONG;
                return -1;
            }
            memcpy(spare + used, target, target_length);
            used += target_length;
            spare[used++] = '/';
            memcpy(spare + used, cursor, rest + 1);
            if (!vfs::normalize_path("/", spare, walking, capacity)) {
                return -1;
            }
            goto restart;
        }
        current = next;
    }
    return current;
}

// The entry a path names, its last component not followed.
int resolve_entry(const char* path) {
    return resolve_path(path, false);
}

// The object a path names: every symbolic link followed, and for a second
// name of a file, the file.
int resolve_index(const char* path) {
    const int entry = resolve_path(path, true);
    return entry < 0 ? entry : object_of(entry);
}

// The same with the last component not followed: a link names itself.
int resolve_index_nofollow(const char* path) {
    const int entry = resolve_path(path, false);
    return entry < 0 ? entry : object_of(entry);
}

DynamicFile* allocate_dynamic_file() {
    for (DynamicFile& file : g_dynamic_files) {
        if (!file.in_use) {
            memset(&file, 0, sizeof(file));
            file.in_use = true;
            return &file;
        }
    }
    return nullptr;
}

void refresh_external_node(vfs::Vnode& node) {
    if (node.backend != vfs::Backend::volume || node.volume_driver == nullptr) {
        return;
    }
    node.volume_driver->refresh(node);
}

bool attach_dynamic_storage(vfs::Vnode& node, bool truncate_existing) {
    if (node.type != vfs::NodeType::file || node.backend != vfs::Backend::memory) {
        return false;
    }

    if (!node.writable) {
        DynamicFile* file = allocate_dynamic_file();
        if (file == nullptr) {
            return false;
        }

        if (!truncate_existing && node.data != nullptr && node.size != 0) {
            memcpy(file->storage, node.data, node.size);
            file->size = node.size;
        }

        node.data = file->storage;
        node.size = file->size;
        node.writable = true;
    }

    if (truncate_existing) {
        ++node.content_generation;
        node.size = 0;
    }

    return true;
}

bool split_parent_path(const char* path, char* parent_path, size_t parent_capacity, char* leaf_name, size_t leaf_capacity) {
    if (path == nullptr || parent_path == nullptr || leaf_name == nullptr ||
        parent_capacity == 0 || leaf_capacity == 0) {
        return false;
    }

    size_t length = strlen(path);

    if (length == 0) {
        return false;
    }

    size_t slash = length;
    while (slash > 0 && path[slash - 1] != '/') {
        --slash;
    }

    const size_t leaf_length = length - slash;
    if (leaf_length == 0 || leaf_length >= leaf_capacity) {
        return false;
    }

    memcpy(leaf_name, path + slash, leaf_length);
    leaf_name[leaf_length] = '\0';

    if (slash == 0) {
        if (parent_capacity < 2) {
            return false;
        }
        parent_path[0] = '/';
        parent_path[1] = '\0';
        return true;
    }

    const size_t parent_length = slash > 1 ? (slash - 1) : 1;
    if (parent_length >= parent_capacity) {
        return false;
    }

    memcpy(parent_path, path, parent_length);
    parent_path[parent_length] = '\0';
    return true;
}

// The volume a path belongs to: its driver and volume id. False for the
// in-memory tree.
struct VolumeRef {
    const fs::Driver* driver;
    fs::VolumeId volume;
    size_t mount;
};

bool volume_for_path(const char* path, VolumeRef& out) {
    const size_t mount = fs::owner_of(path);
    fs::MountInfo info = {};
    if (mount == fs::kInvalidMount || !fs::mount_info(mount, info)) {
        return false;
    }
    out.driver = info.driver;
    out.volume = info.volume;
    out.mount = mount;
    return true;
}

// The read-only mount policy, enforced here so that no driver is asked: a
// volume mounted read-only, or one its driver could only bring up that way,
// takes no change (EROFS).
bool path_is_read_only(const char* path) {
    VolumeRef volume = {};
    return volume_for_path(path, volume) && fs::read_only(volume.mount);
}

// A mount point is the root of a volume: it cannot be removed or renamed
// from inside.
bool is_mount_point(const char* path) {
    return fs::find(path) != fs::kInvalidMount;
}

// A rename's new name in two steps, so that nothing can fail once the driver
// has changed the disk: reserve_name finds where it will live (allocating it
// when it is long), adopt_name puts it there, drop_name gives back what was
// reserved for a rename that did not happen.
char* reserve_name(int index, const char* name) {
    if (index < 0 || static_cast<size_t>(index) >= g_node_count || name == nullptr) {
        return nullptr;
    }
    return name_storage(g_nodes[index], strlen(name));
}

void adopt_name(int index, char* storage, const char* name) {
    NodeSlot& slot = g_nodes[index];
    // The old name may be on the heap: copy the new one first, then let the
    // old one go (when it is not where the new one now lives).
    const char* old = slot.vnode.name;
    memcpy(storage, name, strlen(name) + 1);
    slot.vnode.name = storage;
    if (old != nullptr && old != slot.name && old != storage) {
        heap::free(const_cast<char*>(old));
    }
}

void drop_name(int index, char* storage) {
    if (storage != nullptr && storage != g_nodes[index].name) {
        heap::free(storage);
    }
}

// The open enumeration cursors (vfs::DirCursor), so that taking a node out
// of its directory moves the ones about to return it.
vfs::DirCursor* g_cursors = nullptr;

void detach_node(int index) {
    if (index <= 0 || static_cast<size_t>(index) >= g_node_count) {
        return;
    }

    const int parent = g_nodes[index].vnode.parent;
    if (parent < 0 || static_cast<size_t>(parent) >= g_node_count) {
        return;
    }

    for (vfs::DirCursor* cursor = g_cursors; cursor != nullptr; cursor = cursor->link) {
        if (cursor->next == index) {
            cursor->next = g_nodes[index].vnode.next_sibling;
        }
    }

    if (g_nodes[parent].vnode.first_child == index) {
        g_nodes[parent].vnode.first_child = g_nodes[index].vnode.next_sibling;
    } else {
        int sibling = g_nodes[parent].vnode.first_child;
        while (sibling >= 0) {
            if (g_nodes[sibling].vnode.next_sibling == index) {
                g_nodes[sibling].vnode.next_sibling = g_nodes[index].vnode.next_sibling;
                break;
            }
            sibling = g_nodes[sibling].vnode.next_sibling;
        }
    }

    g_nodes[index].vnode.next_sibling = -1;
}

void attach_node(int index, int parent) {
    if (index < 0 || parent < 0 || static_cast<size_t>(index) >= g_node_count || static_cast<size_t>(parent) >= g_node_count) {
        return;
    }

    g_nodes[index].vnode.parent = parent;
    g_nodes[index].vnode.next_sibling = -1;
    if (g_nodes[parent].vnode.first_child < 0) {
        g_nodes[parent].vnode.first_child = index;
        return;
    }

    int sibling = g_nodes[parent].vnode.first_child;
    while (g_nodes[sibling].vnode.next_sibling >= 0) {
        sibling = g_nodes[sibling].vnode.next_sibling;
    }
    g_nodes[sibling].vnode.next_sibling = index;
}

bool node_is_ancestor(int ancestor, int node) {
    while (node >= 0) {
        if (node == ancestor) {
            return true;
        }
        node = g_nodes[node].vnode.parent;
    }
    return false;
}

int index_of(const vfs::Vnode& node) {
    return static_cast<int>(reinterpret_cast<const NodeSlot*>(&node) - g_nodes);
}

// The slot whose vnode the entry `index` names: itself, or its target.
int object_of(int index) {
    return index > 0 && g_nodes[index].target > 0 ? g_nodes[index].target : index;
}

// Another entry that names the object in slot `index`, or -1.
int alias_of(int index) {
    if (g_nodes[index].aliases == 0) {
        return -1;
    }
    for (size_t other = 1; other < g_node_count; ++other) {
        if (g_nodes[other].target == index && g_nodes[other].vnode.type != vfs::NodeType::invalid) {
            return static_cast<int>(other);
        }
    }
    return -1;
}

bool node_has_valid_children(const vfs::Vnode& node) {
    // An unpublished directory is not known to be empty until it is looked
    // into; if that fails, it is not taken for empty either.
    if (!populate_directory(index_of(node))) {
        return true;
    }
    int child = node.first_child;
    while (child >= 0) {
        if (node_is_named(g_nodes[child].vnode)) {
            return true;
        }
        child = g_nodes[child].vnode.next_sibling;
    }
    if (listed_by_driver(node)) {
        // What is not published: one entry from the driver says it.
        char storage[64 + vfs::kMaxPathComponentLength];
        vfs::Listing first(storage, sizeof(storage));
        const fs::Status status = node.volume_driver->read_directory(const_cast<vfs::Vnode&>(node), nullptr, first);
        return !fs::ok(status) || first.count() != 0;
    }
    return false;
}

// A slot cleared for reuse. Its content generation is kept and moved on.
void clear_slot(int index) {
    const int target = g_nodes[index].target;
    if (target > 0 && g_nodes[target].aliases > 0) {
        --g_nodes[target].aliases;
    }
    const uint32_t generation = g_nodes[index].vnode.content_generation + 1u;
    release_name(g_nodes[index]);
    memset(&g_nodes[index], 0, sizeof(g_nodes[index]));
    g_nodes[index].vnode.type = vfs::NodeType::invalid;
    g_nodes[index].vnode.parent = -1;
    g_nodes[index].vnode.first_child = -1;
    g_nodes[index].vnode.content_generation = generation;
    g_nodes[index].vnode.next_sibling = g_free_nodes;
    g_free_nodes = index;
    ++g_free_listed;
}

// Takes a node nothing holds out of the tree for good and gives its slot
// back. The callers have checked: no handle has it (node_is_held), its driver
// has dropped its record, and a directory has nothing left in its chain.
void retire_node(vfs::Vnode& node) {
    const int index = static_cast<int>(reinterpret_cast<NodeSlot*>(&node) - g_nodes);
    if (index <= 0 || static_cast<size_t>(index) >= g_node_count) {
        return;
    }
    if (node.backend == vfs::Backend::memory && node.type == vfs::NodeType::symlink && node.data != nullptr) {
        heap::free(node.data);
        node.data = nullptr;
    }
    if (node.backend == vfs::Backend::memory && node.data != nullptr) {
        for (DynamicFile& file : g_dynamic_files) {
            if (file.in_use && node.data == file.storage) {
                file.in_use = false;
            }
        }
    }
    detach_node(index);
    clear_slot(index);
}

// A directory whose chain still carries a file unlinked while held: the
// directory's slot cannot go while that file hangs from it.
bool node_has_unlinked_children(const vfs::Vnode& node) {
    for (int child = node.first_child; child >= 0; child = g_nodes[child].vnode.next_sibling) {
        if (g_nodes[child].vnode.unlinked) {
            return true;
        }
    }
    return false;
}

// A driver operation the driver does not have: a change on a volume that
// takes none is EROFS.
constexpr int kNoWriteOperation = SX_EROFS;

// The whole subtree under `root`, root first, into g_subtree. Iterative: a
// volume can be deeper than the kernel stack is kind to.
int g_subtree[kMaxNodes];

size_t collect_subtree(int root) {
    size_t count = 0;
    g_subtree[count++] = root;
    for (size_t at = 0; at < count; ++at) {
        for (int child = g_nodes[g_subtree[at]].vnode.first_child; child >= 0;
             child = g_nodes[child].vnode.next_sibling) {
            if (count >= kMaxNodes) {
                return count;
            }
            g_subtree[count++] = child;
        }
    }
    return count;
}

// Every directory above `index` lets `who` search it.
bool ancestors_searchable(const cred::Credentials& who, int index) {
    int ancestor = g_nodes[index].vnode.parent;
    while (ancestor >= 0) {
        if (!vfs::permits(who, g_nodes[ancestor].vnode, vfs::kAccessExecute)) {
            return false;
        }
        ancestor = g_nodes[ancestor].vnode.parent;
    }
    return true;
}

// `who` may add or remove an entry in directory `parent`: search on the way
// there, then write and search on the directory itself.
bool may_change_directory(const cred::Credentials& who, int parent) {
    return ancestors_searchable(who, parent) &&
        vfs::permits(who, g_nodes[parent].vnode, vfs::kAccessWrite | vfs::kAccessExecute);
}

// The sticky bit (/tmp is 1777): in such a directory only the entry's owner,
// the directory's owner or the system may remove or rename an entry.
bool sticky_allows(const cred::Credentials& who, int parent, const vfs::Vnode& entry) {
    const vfs::Ownership directory = vfs::ownership_of(g_nodes[parent].vnode);
    if ((directory.mode & vfs::kModeSticky) == 0 || cred::acts_as_system(who)) {
        return true;
    }
    return who.euid == vfs::ownership_of(entry).uid || who.euid == directory.uid;
}

} // namespace

namespace vfs {

uint32_t node_number(const Vnode& node) {
    return static_cast<uint32_t>(index_of(node)) + 1u;
}

Ownership ownership_of(const Vnode& node) {
    if (node.mode != 0) {
        return {node.uid, node.gid, node.mode};
    }
    const bool directory = node.type == NodeType::directory;
    if (node.type == NodeType::symlink) {
        return {cred::kSystemUid, cred::kSystemGid, static_cast<uint16_t>(kModeSymlink | 0777)};
    }
    return {cred::kSystemUid, cred::kSystemGid,
            static_cast<uint16_t>(directory ? (kModeDirectory | kDefaultDirectoryPermissions)
                                            : (kModeFile | kDefaultFilePermissions))};
}

void set_ownership(Vnode& node, uint32_t uid, uint32_t gid, uint16_t mode) {
    node.uid = uid;
    node.gid = gid;
    node.mode = mode;
}

bool permits(const cred::Credentials& who, const Vnode& node, uint32_t want) {
    const Ownership owner = ownership_of(node);
    if (cred::acts_as_system(who)) {
        // The system reads and writes anything, and runs only what something
        // marked runnable; a directory is always searchable to it.
        return (want & kAccessExecute) == 0 || node.type == NodeType::directory ||
            (owner.mode & 0111) != 0;
    }
    uint32_t granted = owner.mode & 07;
    if (who.euid == owner.uid) {
        granted = (owner.mode >> 6) & 07;
    } else if (who.gid == owner.gid) {
        granted = (owner.mode >> 3) & 07;
    }
    return (granted & want) == want;
}

namespace {

bool path_of_node(const Vnode& node, char* out, size_t capacity);

// The path a driver is given for a new name: the directories above it as the
// tree spells them, and the leaf as the caller does. On a volume that folds
// case the caller may have spelled the directories differently, and drivers
// that keep paths compare them byte for byte.
bool spelled_path(int parent, const char* leaf, char* out, size_t capacity) {
    if (!path_of_node(g_nodes[parent].vnode, out, capacity)) {
        return false;
    }
    size_t length = strlen(out);
    const size_t leaf_length = strlen(leaf);
    if (length + 1 + leaf_length + 1 > capacity) {
        return false;
    }
    if (length > 1) {
        out[length++] = '/';
    }
    memcpy(out + length, leaf, leaf_length + 1);
    return true;
}

// `path` (normalized) with the directories above its last component resolved
// through symbolic links: the name as the tree holds it, which is what picks
// the volume and what its driver is told. The last component is left alone,
// so an operation on a link still names the link. A path whose parent does
// not resolve is left as it is: the operation fails on it later.
void physical_path(char* path, size_t capacity) {
    const int saved_error = g_last_error;
    PathBuffer parent;
    PathBuffer spelled;
    char leaf[kMaxNameLength] = {};
    if (parent != nullptr && spelled != nullptr &&
        split_parent_path(path, parent, parent.capacity(), leaf, sizeof(leaf))) {
        const int index = resolve_index(parent);
        if (index >= 0 && g_nodes[index].vnode.type == NodeType::directory &&
            spelled_path(index, leaf, spelled, spelled.capacity()) && strlen(spelled) < capacity) {
            memcpy(path, spelled, strlen(spelled) + 1);
        }
    }
    g_last_error = saved_error;
}

} // namespace

bool may_access(const cred::Credentials& who, const char* path, uint32_t want) {
    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (path == nullptr || !normalize_path("/", path, normalized, normalized.capacity())) {
        return false;
    }
    g_last_error = entry_error;
    const int index = resolve_index(normalized);
    if (index < 0) {
        g_last_error = SX_ENOENT;
        return false;
    }
    refresh_external_node(g_nodes[index].vnode);
    if (!ancestors_searchable(who, index) || !permits(who, g_nodes[index].vnode, want)) {
        g_last_error = SX_EACCES;
        return false;
    }
    return true;
}

bool may_execute(const cred::Credentials& who, const char* path) {
    return may_access(who, path, kAccessExecute);
}

bool normalize_path(const char* cwd, const char* input, char* output, size_t capacity) {
    if (cwd == nullptr || input == nullptr || output == nullptr || capacity < 2) {
        g_last_error = SX_EINVAL;
        return false;
    }

    PathBuffer working;
    if (working == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    size_t working_length = 0;
    if (input[0] == '/') {
        working_length = strlen(input);
        if (working_length >= working.capacity()) {
            g_last_error = SX_ENAMETOOLONG;
            return false;
        }
        memcpy(working, input, working_length + 1);
    } else {
        const size_t cwd_length = strlen(cwd);
        const size_t input_length = strlen(input);
        if (cwd_length + (cwd_length > 1 ? 1u : 0u) + input_length >= working.capacity()) {
            g_last_error = SX_ENAMETOOLONG;
            return false;
        }
        memcpy(working, cwd, cwd_length + 1);
        working_length = cwd_length;
        if (working_length > 1 && working[working_length - 1] != '/') {
            working[working_length++] = '/';
            working[working_length] = '\0';
        }
        memcpy(working + working_length, input, input_length + 1);
    }

    // Each component is where it starts in `working`, and how long it is:
    // copying them out would put kMaxNormalizedPathComponents names on the
    // kernel stack.
    const char* components[kMaxNormalizedPathComponents] = {};
    size_t lengths[kMaxNormalizedPathComponents] = {};
    size_t component_count = 0;
    char* cursor = working;
    while (*cursor != '\0') {
        while (*cursor == '/') {
            ++cursor;
        }
        if (*cursor == '\0') {
            break;
        }

        char* start = cursor;
        while (*cursor != '\0' && *cursor != '/') {
            ++cursor;
        }

        const size_t length = static_cast<size_t>(cursor - start);
        if (length == 0) {
            continue;
        }
        if (length == 1 && start[0] == '.') {
            continue;
        }
        if (length == 2 && start[0] == '.' && start[1] == '.') {
            if (component_count > 0) {
                --component_count;
            }
            continue;
        }
        if (component_count >= kMaxNormalizedPathComponents || length >= kMaxNameLength) {
            g_last_error = SX_ENAMETOOLONG;
            return false;
        }
        components[component_count] = start;
        lengths[component_count] = length;
        ++component_count;
    }

    // The legacy /disk prefix (kLegacyDiskAlias) names the root.
    size_t first = 0;
    const size_t alias_length = strlen(kLegacyDiskAlias);
    if (component_count > 0 && lengths[0] == alias_length && memcmp(components[0], kLegacyDiskAlias, alias_length) == 0) {
        first = 1;
    }

    size_t written = 0;
    output[written++] = '/';
    for (size_t index = first; index < component_count; ++index) {
        const size_t length = lengths[index];
        if (written + length + 1 >= capacity) {
            g_last_error = SX_ENAMETOOLONG;
            return false;
        }
        memcpy(output + written, components[index], length);
        written += length;
        if (index + 1 < component_count) {
            output[written++] = '/';
        }
    }
    output[written] = '\0';
    return true;
}

bool is_memory_path(const char* path) {
    if (path == nullptr) {
        return false;
    }
    const char* const roots[] = {kDeviceRoot, kRescueRoot};
    for (const char* root : roots) {
        const size_t length = strlen(root);
        if (strncmp(path, root, length) == 0 && (path[length] == '\0' || path[length] == '/')) {
            return true;
        }
    }
    return false;
}

void initialize(const void* archive, size_t size) {
    // A second initialize (the host tests boot the VFS over and over) gives
    // back the long names of the first.
    for (size_t index = 0; index < g_node_count; ++index) {
        release_name(g_nodes[index]);
    }
    memset(g_nodes, 0, sizeof(g_nodes));
    memset(g_dynamic_files, 0, sizeof(g_dynamic_files));
    g_node_count = 0;
    g_free_nodes = -1;
    g_free_listed = 0;
    g_use_clock = 0;
    g_cursors = nullptr;
    g_ready = false;

    if (add_node(NodeType::directory, "/", -1) != 0) {
        return;
    }
    // The initramfs is published under /rescue (kRescueRoot), not at the root:
    // the root belongs to the system disk.
    const int rescue = add_node(NodeType::directory, kRescueRoot + 1, 0);
    if (rescue < 0) {
        return;
    }

    if (archive == nullptr || size < 110) {
        return;
    }

    const auto* base = static_cast<const uint8_t*>(archive);
    const uint8_t* cursor = base;
    const uint8_t* end = base + size;

    while (static_cast<size_t>(end - cursor) >= 110) {
        const char* header = reinterpret_cast<const char*>(cursor);
        if (memcmp(header, "070701", 6) != 0) {
            return;
        }

        uint32_t mode = 0;
        uint32_t uid = 0;
        uint32_t gid = 0;
        uint32_t mtime = 0;
        uint32_t file_size = 0;
        uint32_t name_size = 0;
        if (!parse_hex_u32(header + 14, 8, mode) ||
            !parse_hex_u32(header + 22, 8, uid) ||
            !parse_hex_u32(header + 30, 8, gid) ||
            !parse_hex_u32(header + 46, 8, mtime) ||
            !parse_hex_u32(header + 54, 8, file_size) ||
            !parse_hex_u32(header + 94, 8, name_size)) {
            return;
        }
        cursor += 110;

        if (name_size == 0 || name_size > kMaxPathLength ||
            name_size > static_cast<size_t>(end - cursor)) {
            return;
        }

        const char* name = reinterpret_cast<const char*>(cursor);
        bool terminated = false;
        for (uint32_t index = 0; index < name_size; ++index) {
            if (name[index] == '\0' && index + 1 == name_size) {
                terminated = true;
                break;
            }
            if (name[index] == '\0') {
                return;
            }
        }
        if (!terminated) {
            return;
        }

        const size_t name_end_offset = static_cast<size_t>(cursor - base) + name_size;
        const size_t name_padding = (4 - (name_end_offset & 3u)) & 3u;
        if (name_padding > static_cast<size_t>(end - cursor) - name_size) {
            return;
        }
        cursor += name_size + name_padding;
        if (strcmp(name, "TRAILER!!!") == 0) {
            g_ready = true;
            return;
        }

        if (file_size > static_cast<size_t>(end - cursor)) {
            return;
        }
        const uint8_t* data = cursor;
        const size_t data_end_offset = static_cast<size_t>(cursor - base) + file_size;
        const size_t data_padding = (4 - (data_end_offset & 3u)) & 3u;
        if (data_padding > static_cast<size_t>(end - cursor) - file_size) {
            return;
        }
        cursor += file_size + data_padding;

        const uint32_t file_type = mode & 0170000u;
        if (file_type != 0 && file_type != 0040000u && file_type != 0100000u) {
            return;
        }
        const NodeType type = file_type == 0040000u ? NodeType::directory : NodeType::file;
        if (!add_entry(rescue, name, type, data, file_size, uid, gid, mode, mtime)) {
            return;
        }
    }
}

bool ready() {
    return g_ready;
}

int last_error() {
    return g_last_error;
}

const Vnode* root() {
    return g_node_count != 0 ? &g_nodes[0].vnode : nullptr;
}

const Vnode* resolve(const char* path) {
    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    if (!normalize_path("/", path != nullptr ? path : "", normalized, normalized.capacity())) {
        return nullptr;
    }
    const int index = resolve_index(normalized);
    if (index < 0) {
        return nullptr;
    }
    refresh_external_node(g_nodes[index].vnode);
    return &g_nodes[index].vnode;
}

static Vnode* do_open(const cred::Credentials& who, const char* path, uint32_t flags, uint16_t create_permissions) {
    g_last_error = SX_ENOENT;
    if (!g_ready || path == nullptr || *path == '\0') {
        g_last_error = SX_EINVAL;
        return nullptr;
    }

    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (!normalize_path("/", path, normalized, normalized.capacity())) {
        return nullptr;
    }
    g_last_error = entry_error;
    physical_path(normalized, normalized.capacity());

    const bool wants_write = (flags & SAVANXP_OPEN_WRITE) != 0;
    const bool wants_create = (flags & SAVANXP_OPEN_CREATE) != 0;
    const bool wants_truncate = (flags & SAVANXP_OPEN_TRUNCATE) != 0;

    int index = resolve_index(normalized);
    if (index >= 0) {
        Vnode& node = g_nodes[index].vnode;
        refresh_external_node(node);
        // No access mode is a query open, NT's CreateFile with no desired
        // access: reaching the node is the whole check. The subsystem must
        // then grant a query-only handle, never read
        // (docs/kernel/USERS_AND_PERMISSIONS.md#what-the-check-covers).
        const uint32_t want = ((flags & SAVANXP_OPEN_READ) != 0 ? kAccessRead : 0u) |
            ((wants_write || wants_truncate) ? kAccessWrite : 0u);
        if (!ancestors_searchable(who, index)) {
            g_last_error = SX_EACCES;
            return nullptr;
        }
        if (wants_create && (flags & SAVANXP_OPEN_EXCLUSIVE) != 0) {
            g_last_error = SX_EEXIST;
            return nullptr;
        }
        if (!permits(who, node, want)) {
            g_last_error = SX_EACCES;
            return nullptr;
        }
        if ((wants_write || wants_truncate) && node.backend == Backend::memory) {
            if (!wants_truncate && !node.writable && node.size > kDynamicFileCapacity) {
                g_last_error = SX_ENOSPC;
                return nullptr;
            }
            if (!attach_dynamic_storage(node, wants_truncate)) {
                g_last_error = SX_ENOMEM;
                return nullptr;
            }
        } else if ((wants_write || wants_truncate) && node.backend == Backend::volume) {
            if (!node.writable) {
                g_last_error = path_is_read_only(normalized) ? SX_EROFS : SX_EBADF;
                return nullptr;
            }
            if (wants_truncate) {
                size_t written = 0;
                if (node.volume_driver->write == nullptr) {
                    g_last_error = kNoWriteOperation;
                    return nullptr;
                }
                const fs::Status truncated = node.volume_driver->write(node, 0, nullptr, 0, true, written);
                // A failed truncation may already have changed the file.
                ++node.content_generation;
                if (!fs::ok(truncated)) {
                    g_last_error = fs::error_of(truncated);
                    return nullptr;
                }
            }
        }
        if (wants_truncate && (node.backend == Backend::memory || node.backend == Backend::volume)) {
            notify_parents(node, kChangeWrite | kChangeSize);
        }
        return &node;
    }

    if (!wants_write || !wants_create) {
        return nullptr;
    }
    // The name is there but leads nowhere: a symbolic link to a missing
    // target, or a loop. O_CREAT does not make the target through the link
    // (docs/kernel/FILESYSTEMS.md#symbolic-links).
    const int failure = g_last_error;
    if (resolve_entry(normalized) >= 0) {
        g_last_error = (flags & SAVANXP_OPEN_EXCLUSIVE) != 0 ? SX_EEXIST : failure;
        return nullptr;
    }
    if (g_last_error == SX_ELOOP) {
        return nullptr;
    }

    PathBuffer parent_path;
    if (parent_path == nullptr) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    char leaf_name[kMaxNameLength] = {};
    if (!split_parent_path(normalized, parent_path, parent_path.capacity(), leaf_name, sizeof(leaf_name))) {
        g_last_error = SX_EINVAL;
        return nullptr;
    }

    index = resolve_index(parent_path);
    if (index < 0) {
        g_last_error = SX_ENOENT;
        return nullptr;
    }

    Vnode& parent = g_nodes[index].vnode;
    if (parent.type != NodeType::directory) {
        g_last_error = SX_EINVAL;
        return nullptr;
    }
    if (!may_change_directory(who, index)) {
        g_last_error = SX_EACCES;
        return nullptr;
    }

    const Ownership owner = {who.euid, who.gid,
                             static_cast<uint16_t>(kModeFile | (create_permissions & kModePermissions))};
    VolumeRef volume = {};
    if (volume_for_path(normalized, volume)) {
        if (volume.driver->create_file == nullptr || fs::read_only(volume.mount)) {
            g_last_error = kNoWriteOperation;
            return nullptr;
        }
        PathBuffer spelled;
        if (spelled == nullptr) {
            g_last_error = SX_ENOMEM;
            return nullptr;
        }
        if (!spelled_path(index, leaf_name, spelled, spelled.capacity())) {
            g_last_error = SX_EINVAL;
            return nullptr;
        }
        Vnode* node = nullptr;
        const fs::Status created = volume.driver->create_file(volume.volume, spelled, owner, node);
        if (!fs::ok(created) || node == nullptr) {
            g_last_error = fs::ok(created) ? SX_ENOSPC : fs::error_of(created);
            return nullptr;
        }
        notify_dir(index, kChangeFileName);
        return node;
    }

    // The in-memory tree is /dev and /rescue: the system's in every case.
    if (!cred::acts_as_system(who)) {
        g_last_error = SX_EACCES;
        return nullptr;
    }
    const int node_index = add_node(NodeType::file, leaf_name, index);
    if (node_index < 0) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }

    Vnode& node = g_nodes[node_index].vnode;
    if (!attach_dynamic_storage(node, true)) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    set_ownership(node, owner.uid, owner.gid, owner.mode);
    notify_dir(index, kChangeFileName);

    return &node;
}

Vnode* ensure_directory(const char* path) {
    if (!g_ready || path == nullptr || *path == '\0') {
        g_last_error = SX_EINVAL;
        return nullptr;
    }

    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (!normalize_path("/", path, normalized, normalized.capacity())) {
        return nullptr;
    }
    g_last_error = entry_error;

    const int existing = resolve_index(normalized);
    if (existing >= 0) {
        return g_nodes[existing].vnode.type == NodeType::directory ? &g_nodes[existing].vnode : nullptr;
    }

    char component[kMaxNameLength] = {};
    const char* cursor = normalized;
    int parent = 0;

    while (*cursor == '/') {
        ++cursor;
    }

    if (*cursor == '\0') {
        return &g_nodes[0].vnode;
    }

    for (;;) {
        size_t length = 0;
        while (cursor[length] != '\0' && cursor[length] != '/') {
            if (length + 1 < sizeof(component)) {
                component[length] = cursor[length];
            }
            ++length;
        }
        component[length < sizeof(component) ? length : (sizeof(component) - 1)] = '\0';
        parent = ensure_directory_node(parent, component);
        if (parent < 0) {
            g_last_error = SX_ENOMEM;
            return nullptr;
        }
        if (cursor[length] == '\0') {
            return &g_nodes[parent].vnode;
        }
        cursor += length;
        while (*cursor == '/') {
            ++cursor;
        }
    }
}

bool detach_subtree(const char* path, bool (*referenced)(const Vnode& node)) {
    ++g_namespace_generation;
    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (!g_ready || path == nullptr || !normalize_path("/", path, normalized, normalized.capacity())) {
        return false;
    }
    g_last_error = entry_error;
    const int root = resolve_index(normalized);
    if (root <= 0 || g_nodes[root].vnode.type != NodeType::directory) {
        g_last_error = SX_EINVAL;
        return false;
    }
    const size_t count = collect_subtree(root);
    // Invalidated nodes count too: an unlinked file can still be open.
    for (size_t index = 0; referenced != nullptr && index < count; ++index) {
        if (referenced(g_nodes[g_subtree[index]].vnode)) {
            g_last_error = SX_EBUSY;
            return false;
        }
    }
    detach_node(root);
    for (size_t index = 0; index < count; ++index) {
        clear_slot(g_subtree[index]);
    }
    return true;
}

size_t mount_of_node(const Vnode& node) {
    if (!g_ready || (node.backend != Backend::volume && node.volume_driver == nullptr)) {
        return fs::kInvalidMount;
    }
    const char* parts[kMaxNormalizedPathComponents] = {};
    size_t depth = 0;
    const Vnode* cur = &node;
    while (cur != nullptr && cur->parent >= 0) {
        if (depth >= kMaxNormalizedPathComponents) {
            return fs::kInvalidMount;
        }
        parts[depth++] = cur->name != nullptr ? cur->name : "";
        const int parent = cur->parent;
        if (parent == 0 || static_cast<size_t>(parent) >= g_node_count) {
            break;
        }
        cur = &g_nodes[parent].vnode;
    }
    PathBuffer path;
    if (path == nullptr) {
        return fs::kInvalidMount;
    }
    size_t pos = 0;
    if (depth == 0) {
        path[pos++] = '/';
        path[pos] = '\0';
        return fs::owner_of(path);
    }
    for (size_t i = depth; i > 0; --i) {
        const char* comp = parts[i - 1];
        const size_t len = strlen(comp);
        if (pos + 1 + len >= path.capacity()) {
            return fs::kInvalidMount;
        }
        path[pos++] = '/';
        memcpy(path + pos, comp, len);
        pos += len;
    }
    path[pos] = '\0';
    return fs::owner_of(path);
}

static Vnode* do_mkdir(const cred::Credentials& who, const char* path, uint16_t permissions) {
    g_last_error = SX_ENOENT;
    if (!g_ready || path == nullptr || *path == '\0') {
        g_last_error = SX_EINVAL;
        return nullptr;
    }

    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (!normalize_path("/", path, normalized, normalized.capacity())) {
        return nullptr;
    }
    g_last_error = entry_error;
    physical_path(normalized, normalized.capacity());

    const int existing = resolve_index(normalized);
    if (existing >= 0) {
        if (g_nodes[existing].vnode.type == NodeType::directory) {
            g_last_error = SX_EEXIST;
            return &g_nodes[existing].vnode;
        }
        g_last_error = SX_EEXIST;
        return nullptr;
    }
    // A symbolic link whose target is missing, or a loop, still takes the
    // name.
    if (resolve_entry(normalized) >= 0) {
        g_last_error = SX_EEXIST;
        return nullptr;
    }
    if (g_last_error == SX_ELOOP) {
        return nullptr;
    }

    PathBuffer parent_path;
    if (parent_path == nullptr) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    char leaf_name[kMaxNameLength] = {};
    if (!split_parent_path(normalized, parent_path, parent_path.capacity(), leaf_name, sizeof(leaf_name))) {
        g_last_error = SX_EINVAL;
        return nullptr;
    }
    const int parent = resolve_index(parent_path);
    if (parent < 0 || g_nodes[parent].vnode.type != NodeType::directory) {
        g_last_error = SX_ENOENT;
        return nullptr;
    }
    if (!may_change_directory(who, parent)) {
        g_last_error = SX_EACCES;
        return nullptr;
    }

    const Ownership owner = {who.euid, who.gid,
                             static_cast<uint16_t>(kModeDirectory | (permissions & kModePermissions))};
    VolumeRef volume = {};
    if (volume_for_path(normalized, volume)) {
        if (volume.driver->create_directory == nullptr || fs::read_only(volume.mount)) {
            g_last_error = kNoWriteOperation;
            return nullptr;
        }
        PathBuffer spelled;
        if (spelled == nullptr) {
            g_last_error = SX_ENOMEM;
            return nullptr;
        }
        if (!spelled_path(parent, leaf_name, spelled, spelled.capacity())) {
            g_last_error = SX_EINVAL;
            return nullptr;
        }
        Vnode* directory = nullptr;
        const fs::Status created = volume.driver->create_directory(volume.volume, spelled, owner, directory);
        if (!fs::ok(created) || directory == nullptr) {
            g_last_error = fs::ok(created) ? SX_ENOSPC : fs::error_of(created);
            return nullptr;
        }
        notify_dir(parent, kChangeDirName);
        return directory;
    }

    if (!cred::acts_as_system(who)) {
        g_last_error = SX_EACCES;
        return nullptr;
    }
    Vnode* directory = ensure_directory(normalized);
    if (directory != nullptr) {
        set_ownership(*directory, owner.uid, owner.gid, owner.mode);
        notify_dir(parent, kChangeDirName);
    }
    return directory;
}

Vnode* install_external_file(const char* path, Backend backend, void* data, size_t size, bool writable) {
    if (!g_ready || path == nullptr || *path == '\0') {
        g_last_error = SX_EINVAL;
        return nullptr;
    }

    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (!normalize_path("/", path, normalized, normalized.capacity())) {
        return nullptr;
    }
    g_last_error = entry_error;

    PathBuffer parent_path;
    if (parent_path == nullptr) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    char leaf_name[kMaxNameLength] = {};
    if (!split_parent_path(normalized, parent_path, parent_path.capacity(), leaf_name, sizeof(leaf_name))) {
        g_last_error = SX_EINVAL;
        return nullptr;
    }

    Vnode* parent = ensure_directory(parent_path);
    if (parent == nullptr || parent->type != NodeType::directory) {
        g_last_error = SX_ENOENT;
        return nullptr;
    }

    const int parent_index = resolve_index(parent_path);
    if (parent_index < 0) {
        g_last_error = SX_ENOENT;
        return nullptr;
    }

    int index = find_published_child(parent_index, leaf_name, g_nodes[parent_index].vnode.first_child);
    if (index < 0) {
        index = add_node(NodeType::file, leaf_name, parent_index);
        if (index < 0) {
            g_last_error = SX_ENOMEM;
            return nullptr;
        }
    }

    Vnode& node = g_nodes[index].vnode;
    node.type = NodeType::file;
    node.backend = backend;
    node.data = data;
    node.size = size;
    node.writable = writable;
    node.volume_driver = nullptr;
    return &node;
}

void unpublish_device(Vnode& node) {
    if (node.backend != Backend::device || node.unlinked) return;
    if (node_is_held(node)) node.unlinked = true;
    else retire_node(node);
}

Vnode* install_volume_file(const char* path, const fs::Driver& driver, void* data, size_t size, bool writable) {
    PublishingScope publishing;
    Vnode* node = install_external_file(path, Backend::volume, data, size, writable);
    if (node != nullptr) {
        node->volume_driver = &driver;
        node->volume_entry = true;
    }
    return node;
}

Vnode* install_volume_symlink(const char* path, const fs::Driver& driver, void* data, size_t target_length) {
    PublishingScope publishing;
    Vnode* node = install_external_file(path, Backend::volume, data, target_length, false);
    if (node != nullptr) {
        node->type = NodeType::symlink;
        node->volume_driver = &driver;
        node->volume_entry = true;
    }
    return node;
}

Vnode* install_volume_entry(Vnode& directory, const char* name, NodeType type, const fs::Driver& driver, void* data,
                            size_t size, bool writable) {
    const int parent = index_of(directory);
    g_last_error = SX_EINVAL;
    if (parent < 0 || static_cast<size_t>(parent) >= g_node_count || directory.type != NodeType::directory ||
        name == nullptr || *name == '\0' || type == NodeType::invalid) {
        return nullptr;
    }
    const int index = add_node(type, name, parent);
    if (index < 0) {
        g_last_error = SX_ENOSPC;
        return nullptr;
    }
    Vnode& node = g_nodes[index].vnode;
    node.volume_driver = &driver;
    node.volume_entry = true;
    if (type != NodeType::directory) {
        node.backend = Backend::volume;
        node.data = data;
        node.size = size;
        node.writable = type == NodeType::file && writable;
    }
    g_last_error = 0;
    return &node;
}

Vnode* install_volume_directory(const char* path, const fs::Driver& driver) {
    ++g_namespace_generation;
    Vnode* node = ensure_directory(path);
    if (node != nullptr && node->volume_entry) {
        // An entry of the volume around it becomes this volume's root (or a
        // directory published whole): the driver that published it, the
        // same one or another, forgets its record of it, which would
        // otherwise outlive the slot. It is no longer one of its parent's
        // own names.
        if (node->volume_driver != nullptr && node->volume_driver->forget != nullptr) {
            node->volume_driver->forget(*node);
        }
        node->volume_entry = false;
    }
    if (node != nullptr && node->volume_driver != &driver) {
        node->volume_driver = &driver;
        node->populated = false;
    }
    return node;
}

Vnode* publish_volume_directory(const char* path, const fs::Driver& driver) {
    PublishingScope publishing;
    Vnode* node = ensure_directory(path);
    if (node != nullptr && node->volume_driver == nullptr) {
        node->volume_driver = &driver;
        node->populated = false;
        node->volume_entry = true;
    }
    return node;
}

// The object in slot `primary` loses the name its own slot gives it, and
// keeps the others: the entry `alias` hands its place in the tree and its
// name to the primary slot, then goes. The vnode does not move, so handles
// and caches that have it are unaffected.
void promote_alias(int primary, int alias) {
    char* storage = reserve_name(primary, g_nodes[alias].vnode.name);
    if (storage == nullptr) {
        // No room for the name: the primary slot keeps its own and stays
        // hidden from lookups until the alias goes instead.
        return;
    }
    const int parent = g_nodes[alias].vnode.parent;
    detach_node(primary);
    adopt_name(primary, storage, g_nodes[alias].vnode.name);
    detach_node(alias);
    clear_slot(alias);
    attach_node(primary, parent);
}

// Takes the entry `entry` of a file with several names out of the tree,
// after its driver removed that name: a second name goes, a primary one
// hands its place to another name.
void drop_link_entry(int entry) {
    const int object = object_of(entry);
    if (object != entry) {
        detach_node(entry);
        clear_slot(entry);
        return;
    }
    const int alias = alias_of(object);
    if (alias >= 0) {
        promote_alias(object, alias);
    }
}

Vnode* install_volume_link(const char* path, Vnode& target) {
    PublishingScope publishing;
    g_last_error = SX_EINVAL;
    const int object = index_of(target);
    if (object <= 0 || static_cast<size_t>(object) >= g_node_count || target.type != NodeType::file ||
        g_nodes[object].target > 0 || target.unlinked) {
        return nullptr;
    }
    PathBuffer parent_path;
    if (parent_path == nullptr) {
        g_last_error = SX_ENOMEM;
        return nullptr;
    }
    char leaf[kMaxNameLength] = {};
    if (!split_parent_path(path, parent_path, parent_path.capacity(), leaf, sizeof(leaf))) {
        return nullptr;
    }
    const int parent = resolve_index(parent_path);
    if (parent < 0 || g_nodes[parent].vnode.type != NodeType::directory) {
        g_last_error = SX_ENOENT;
        return nullptr;
    }
    // Not find_child: this runs from the parent's own populate.
    for (int child = g_nodes[parent].vnode.first_child; child >= 0; child = g_nodes[child].vnode.next_sibling) {
        if (node_is_named(g_nodes[child].vnode) && strcmp(g_nodes[child].vnode.name, leaf) == 0) {
            if (object_of(child) == object) {
                return &target;
            }
            g_last_error = SX_EEXIST;
            return nullptr;
        }
    }
    const int entry = add_node(NodeType::file, leaf, parent);
    if (entry < 0) {
        g_last_error = SX_ENOSPC;
        return nullptr;
    }
    g_nodes[entry].target = object;
    // The entry carries the object's driver, so the cache's trim sees it as
    // part of that volume.
    g_nodes[entry].vnode.volume_driver = target.volume_driver;
    g_nodes[entry].vnode.volume_entry = true;
    ++g_nodes[object].aliases;
    g_last_error = 0;
    return &target;
}

Vnode* install_volume_link(Vnode& directory, const char* name, Vnode& target) {
    g_last_error = SX_EINVAL;
    const int parent = index_of(directory);
    const int object = index_of(target);
    if (parent < 0 || static_cast<size_t>(parent) >= g_node_count || directory.type != NodeType::directory ||
        object <= 0 || static_cast<size_t>(object) >= g_node_count || target.type != NodeType::file ||
        g_nodes[object].target > 0 || target.unlinked || name == nullptr || *name == '\0') {
        return nullptr;
    }
    const int entry = add_node(NodeType::file, name, parent);
    if (entry < 0) {
        g_last_error = SX_ENOSPC;
        return nullptr;
    }
    g_nodes[entry].target = object;
    g_nodes[entry].vnode.volume_driver = target.volume_driver;
    g_nodes[entry].vnode.volume_entry = true;
    ++g_nodes[object].aliases;
    g_last_error = 0;
    return &target;
}

static bool do_unlink(const cred::Credentials& who, const char* path) {
    g_last_error = SX_ENOENT;
    if (!g_ready || path == nullptr || *path == '\0' || strcmp(path, "/") == 0) {
        g_last_error = SX_EINVAL;
        return false;
    }

    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (!normalize_path("/", path, normalized, normalized.capacity())) {
        return false;
    }
    g_last_error = entry_error;
    physical_path(normalized, normalized.capacity());

    const int entry = resolve_entry(normalized);
    if (entry < 0) {
        return false;
    }
    const int index = object_of(entry);

    Vnode& node = g_nodes[index].vnode;
    const int entry_parent = g_nodes[entry].vnode.parent;
    if (node.type == NodeType::directory) {
        g_last_error = SX_EISDIR;
        return false;
    }
    if (!may_change_directory(who, entry_parent) || !sticky_allows(who, entry_parent, node)) {
        g_last_error = SX_EACCES;
        return false;
    }

    // A file with another name keeps it: only this name goes (VFS-B). The
    // driver is told which name goes and which one the file keeps.
    const int other = entry != index ? index : alias_of(index);
    if (other >= 0) {
        const fs::Driver* driver = node.backend == Backend::volume ? node.volume_driver : nullptr;
        PathBuffer kept;
        if (kept == nullptr) {
            g_last_error = SX_ENOMEM;
            return false;
        }
        if (driver == nullptr || driver->unlink_name == nullptr || path_is_read_only(normalized) ||
            !path_of_node(g_nodes[other].vnode, kept, kept.capacity())) {
            g_last_error = kNoWriteOperation;
            return false;
        }
        const fs::Status removed = driver->unlink_name(node, normalized, kept);
        if (!fs::ok(removed)) {
            g_last_error = fs::error_of(removed);
            return false;
        }
        drop_link_entry(entry);
        notify_dir(entry_parent, kChangeFileName);
        return true;
    }

    // A file something holds loses its name and keeps its contents for
    // those holders; release() frees it when the last one goes.
    const bool held = node_is_held(node);
    switch (node.backend) {
        case Backend::memory:
            break;
        case Backend::volume: {
            const fs::Driver& driver = *node.volume_driver;
            if (driver.unlink == nullptr || path_is_read_only(normalized)) {
                g_last_error = kNoWriteOperation;
                return false;
            }
            if (held && driver.release == nullptr) {
                g_last_error = SX_EBUSY;
                return false;
            }
            const fs::Status removed = driver.unlink(node, held);
            if (!fs::ok(removed)) {
                g_last_error = removed == fs::Status::unsupported ? SX_EBUSY : fs::error_of(removed);
                return false;
            }
            break;
        }
        default:
            g_last_error = SX_EINVAL;
            return false;
    }
    if (held) {
        node.unlinked = true;
    } else {
        retire_node(node);
    }
    notify_dir(entry_parent, kChangeFileName);
    return true;
}

void retain(Vnode& node) {
    if (__atomic_fetch_add(&node.references, 1u, __ATOMIC_ACQ_REL) == 0 &&
        node.backend == Backend::volume && node.volume_driver != nullptr &&
        node.volume_driver->open != nullptr) {
        node.volume_driver->open(node);
    }
}

bool is_held(const Vnode& node) {
    return node_is_held(node);
}

void pin(Vnode& node) {
    __atomic_fetch_add(&node.pins, 1u, __ATOMIC_ACQ_REL);
}

void unpin(Vnode& node) {
    uint32_t old = __atomic_load_n(&node.pins, __ATOMIC_RELAXED);
    while (old > 0u) {
        if (__atomic_compare_exchange_n(&node.pins, &old, old - 1u,
                                        true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return;
        }
    }
}

bool is_pinned(const Vnode& node) {
    return node_is_pinned(node);
}

namespace {
Vnode* g_deferred_releases = nullptr;

void push_deferred_release(Vnode& node) {
    Vnode* head = __atomic_load_n(&g_deferred_releases, __ATOMIC_ACQUIRE);
    for (;;) {
        node.deferred_release_next = head;
        if (__atomic_compare_exchange_n(&g_deferred_releases, &head, &node,
                                        true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}
} // namespace

void release(Vnode& node) {
    uint32_t old = __atomic_load_n(&node.references, __ATOMIC_RELAXED);
    for (;;) {
        // An unbalanced release must not wrap the count into "held forever".
        if (old == 0u) {
            return;
        }
        if (old > 1u) {
            if (__atomic_compare_exchange_n(&node.references, &old, old - 1u,
                                            true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                return;
            }
            continue;
        }
        // The node stays held by this last reference while another core owns
        // storage (or a disk read waits unlocked), so it is queued once and
        // cannot be freed meanwhile.
        if (block::storage_owned_by_other_cpu() ||
            (node.backend == Backend::volume && block::waiting_unlocked())) {
            push_deferred_release(node);
            return;
        }
        if (__atomic_compare_exchange_n(&node.references, &old, 0u,
                                        true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            break;
        }
    }
    if (node.backend == Backend::volume && node.volume_driver != nullptr && node.volume_driver->close != nullptr) {
        node.volume_driver->close(node);
    }
    if (!node.unlinked || node.type == NodeType::invalid) {
        return;
    }
    if (node.backend == Backend::volume && node.volume_driver != nullptr &&
        node.volume_driver->release != nullptr) {
        node.volume_driver->release(node);
    }
    retire_node(node);
}

void release_deferred() {
    for (;;) {
        Vnode* list = __atomic_exchange_n(&g_deferred_releases, static_cast<Vnode*>(nullptr), __ATOMIC_ACQ_REL);
        if (list == nullptr) {
            return;
        }
        while (list != nullptr) {
            Vnode& node = *list;
            list = node.deferred_release_next;
            node.deferred_release_next = nullptr;
            release(node);
        }
    }
}

static bool do_rmdir(const cred::Credentials& who, const char* path) {
    g_last_error = SX_ENOENT;
    if (!g_ready || path == nullptr || *path == '\0' || strcmp(path, "/") == 0) {
        g_last_error = SX_EINVAL;
        return false;
    }

    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (!normalize_path("/", path, normalized, normalized.capacity())) {
        return false;
    }
    physical_path(normalized, normalized.capacity());
    if (is_mount_point(normalized)) {
        return false;
    }
    g_last_error = entry_error;

    // The name itself: rmdir of a symbolic link is ENOTDIR, never its target.
    const int index = resolve_entry(normalized);
    if (index < 0) {
        return false;
    }

    Vnode& node = g_nodes[index].vnode;
    if (node.type != NodeType::directory) {
        g_last_error = SX_ENOTDIR;
        return false;
    }
    if (node_has_valid_children(node)) {
        g_last_error = SX_ENOTEMPTY;
        return false;
    }
    if (!may_change_directory(who, node.parent) || !sticky_allows(who, node.parent, node)) {
        g_last_error = SX_EACCES;
        return false;
    }
    // A directory someone has open, or one a held unlinked file still hangs
    // from, stays until they let go.
    if (node_is_held(node) || node_has_unlinked_children(node)) {
        g_last_error = SX_EBUSY;
        return false;
    }

    VolumeRef volume = {};
    if (volume_for_path(normalized, volume)) {
        if (volume.driver->remove_directory == nullptr || fs::read_only(volume.mount)) {
            g_last_error = kNoWriteOperation;
            return false;
        }
        const fs::Status removed = volume.driver->remove_directory(node);
        if (!fs::ok(removed)) {
            g_last_error = fs::error_of(removed);
            return false;
        }
    }

    const int parent = node.parent;
    retire_node(node);
    notify_dir(parent, kChangeDirName);
    return true;
}

static bool do_truncate(const cred::Credentials& who, const char* path, size_t size) {
    g_last_error = SX_ENOENT;
    if (!g_ready || path == nullptr || *path == '\0') {
        g_last_error = SX_EINVAL;
        return false;
    }

    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (!normalize_path("/", path, normalized, normalized.capacity())) {
        return false;
    }
    g_last_error = entry_error;
    physical_path(normalized, normalized.capacity());

    const int index = resolve_index(normalized);
    if (index < 0) {
        return false;
    }

    Vnode& node = g_nodes[index].vnode;
    if (node.type != NodeType::file) {
        g_last_error = SX_EISDIR;
        return false;
    }
    if (!ancestors_searchable(who, index) || !permits(who, node, kAccessWrite)) {
        g_last_error = SX_EACCES;
        return false;
    }
    if (!node.writable) {
        g_last_error = path_is_read_only(normalized) ? SX_EROFS : SX_EBADF;
        return false;
    }
    if (static_cast<uint64_t>(size) > max_file_size(node)) {
        g_last_error = SX_EFBIG;
        return false;
    }

    switch (node.backend) {
        case Backend::memory: {
            if (node.data == nullptr) {
                g_last_error = SX_EBADF;
                return false;
            }
            if (size > kDynamicFileCapacity) {
                g_last_error = SX_ENOSPC;
                return false;
            }
            if (size > node.size) {
                memset(static_cast<uint8_t*>(node.data) + node.size, 0, size - node.size);
            }
            node.size = size;
            ++node.content_generation;
            notify_parents(node, kChangeWrite | kChangeSize);
            return true;
        }
        case Backend::volume: {
            if (node.volume_driver->truncate == nullptr) {
                g_last_error = kNoWriteOperation;
                return false;
            }
            const fs::Status truncated = node.volume_driver->truncate(node, size);
            ++node.content_generation;
            if (!fs::ok(truncated)) {
                g_last_error = fs::error_of(truncated);
                return false;
            }
            notify_parents(node, kChangeWrite | kChangeSize);
            return true;
        }
        default:
            g_last_error = SX_EINVAL;
            return false;
    }
}

static bool do_rename(const cred::Credentials& who, const char* old_path, const char* new_path, bool replace) {
    g_last_error = SX_ENOENT;
    if (!g_ready || old_path == nullptr || new_path == nullptr ||
        *old_path == '\0' || *new_path == '\0' ||
        strcmp(old_path, "/") == 0 || strcmp(new_path, "/") == 0 ||
        strcmp(old_path, new_path) == 0) {
        g_last_error = SX_EINVAL;
        return false;
    }

    PathBuffer normalized_old;
    if (normalized_old == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    PathBuffer normalized_new;
    if (normalized_new == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (!normalize_path("/", old_path, normalized_old, normalized_old.capacity()) ||
        !normalize_path("/", new_path, normalized_new, normalized_new.capacity())) {
        return false;
    }
    physical_path(normalized_old, normalized_old.capacity());
    physical_path(normalized_new, normalized_new.capacity());
    if (is_mount_point(normalized_old) || is_mount_point(normalized_new)) {
        return false;
    }
    g_last_error = entry_error;

    const int node_index = resolve_entry(normalized_old);
    if (node_index < 0) {
        return false;
    }
    PathBuffer parent_path;
    if (parent_path == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    char leaf_name[kMaxNameLength] = {};
    if (!split_parent_path(normalized_new, parent_path, parent_path.capacity(), leaf_name, sizeof(leaf_name))) {
        g_last_error = SX_EINVAL;
        return false;
    }
    int replaced_index = resolve_entry(normalized_new);
    if (replaced_index >= 0 && replaced_index != node_index && object_of(replaced_index) == object_of(node_index)) {
        // Two names of one file: POSIX says nothing happens.
        return true;
    }
    if (replaced_index == node_index) {
        // Two spellings of one name: the /disk alias, nothing to do; or, on
        // a volume that folds case, a new case for the same name, which is
        // a rename that replaces nothing.
        if (strcmp(g_nodes[node_index].vnode.name, leaf_name) == 0) {
            return true;
        }
        replaced_index = -1;
    }

    const int new_parent = resolve_index(parent_path);
    if (new_parent < 0) {
        g_last_error = SX_ENOENT;
        return false;
    }
    if (g_nodes[new_parent].vnode.type != NodeType::directory) {
        g_last_error = SX_ENOTDIR;
        return false;
    }

    Vnode& node = g_nodes[node_index].vnode;
    if (node.type == NodeType::directory && node_is_ancestor(node_index, new_parent)) {
        g_last_error = SX_EINVAL;
        return false;
    }
    if (!may_change_directory(who, node.parent) ||
        !sticky_allows(who, node.parent, g_nodes[object_of(node_index)].vnode) ||
        !may_change_directory(who, new_parent)) {
        g_last_error = SX_EACCES;
        return false;
    }

    // Both ends on the same volume, or both in the in-memory tree.
    if (fs::owner_of(normalized_old) != fs::owner_of(normalized_new)) {
        g_last_error = SX_EXDEV;
        return false;
    }
    VolumeRef volume = {};
    const bool on_volume = volume_for_path(normalized_old, volume);
    if (on_volume && fs::read_only(volume.mount)) {
        g_last_error = kNoWriteOperation;
        return false;
    }

    if (!replace && replaced_index >= 0) {
        g_last_error = SX_EEXIST;
        return false;
    }

    // What is at the new name is replaced, if the two agree in type and the
    // caller could have removed it.
    // The object at the new name; it keeps living when it has another name.
    Vnode* replaced = replaced_index >= 0 ? &g_nodes[object_of(replaced_index)].vnode : nullptr;
    const bool replaced_has_other_names =
        replaced_index >= 0 && (object_of(replaced_index) != replaced_index || g_nodes[replaced_index].aliases > 0);
    bool keep_replaced = false;
    if (replaced != nullptr) {
        if (node.type == NodeType::directory && replaced->type != NodeType::directory) {
            g_last_error = SX_ENOTDIR;
            return false;
        }
        if (node.type != NodeType::directory && replaced->type == NodeType::directory) {
            g_last_error = SX_EISDIR;
            return false;
        }
        if (replaced->type == NodeType::directory && node_has_valid_children(*replaced)) {
            g_last_error = SX_ENOTEMPTY;
            return false;
        }
        if (!sticky_allows(who, new_parent, *replaced)) {
            g_last_error = SX_EACCES;
            return false;
        }
        if (replaced->backend == Backend::device) {
            g_last_error = SX_EINVAL;
            return false;
        }
        const bool held = node_is_held(*replaced);
        if (replaced->type == NodeType::directory && (held || node_has_unlinked_children(*replaced))) {
            g_last_error = SX_EBUSY;
            return false;
        }
        if (on_volume && !volume.driver->replaces_on_rename) {
            g_last_error = SX_EEXIST;
            return false;
        }
        if (held && on_volume && volume.driver->release == nullptr) {
            g_last_error = SX_EBUSY;
            return false;
        }
        keep_replaced = held && !replaced_has_other_names;
    }

    // Everything the tree needs is checked, and the new name's room taken:
    // once the driver succeeds, moving the node cannot fail, so the disk
    // never gets ahead of the tree.
    char* name_storage_reserved = reserve_name(node_index, leaf_name);
    if (name_storage_reserved == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    if (on_volume) {
        if (volume.driver->rename == nullptr) {
            drop_name(node_index, name_storage_reserved);
            g_last_error = kNoWriteOperation;
            return false;
        }
        // The driver gets the names as the tree spells them (spelled_path).
        PathBuffer spelled_old;
        PathBuffer spelled_new;
        if (spelled_old == nullptr || spelled_new == nullptr) {
            drop_name(node_index, name_storage_reserved);
            g_last_error = SX_ENOMEM;
            return false;
        }
        if (!path_of_node(node, spelled_old, spelled_old.capacity()) ||
            !spelled_path(new_parent, leaf_name, spelled_new, spelled_new.capacity())) {
            drop_name(node_index, name_storage_reserved);
            g_last_error = SX_EINVAL;
            return false;
        }
        const fs::Status renamed = volume.driver->rename(volume.volume, spelled_old, spelled_new, keep_replaced);
        if (!fs::ok(renamed)) {
            drop_name(node_index, name_storage_reserved);
            g_last_error = renamed == fs::Status::unsupported ? SX_EBUSY : fs::error_of(renamed);
            return false;
        }
    }

    if (replaced != nullptr) {
        if (replaced_has_other_names) {
            drop_link_entry(replaced_index);
        } else if (keep_replaced) {
            replaced->unlinked = true;
        } else {
            retire_node(*replaced);
        }
    }
    const int old_parent = node.parent;
    const bool is_dir = (node.type == NodeType::directory);
    detach_node(node_index);
    adopt_name(node_index, name_storage_reserved, leaf_name);
    attach_node(node_index, new_parent);
    const uint32_t change_mask = is_dir ? kChangeDirName : kChangeFileName;
    notify_dir(old_parent, change_mask);
    if (new_parent != old_parent) {
        notify_dir(new_parent, change_mask);
    }
    return true;
}

Transfer read(Vnode& node, size_t offset, void* buffer, size_t count) {
    ScopedPin pin_guard(&node);
    if (node.type != NodeType::file || buffer == nullptr || count == 0) {
        return {0, 0};
    }

    if (offset >= node.size) {
        return {0, 0};
    }

    const size_t available = node.size - offset;
    const size_t to_copy = available < count ? available : count;
    switch (node.backend) {
        case Backend::memory:
            if (node.data == nullptr) {
                return {0, 0};
            }
            memcpy(buffer, static_cast<const uint8_t*>(node.data) + offset, to_copy);
            return {to_copy, 0};
        case Backend::volume: {
            const fs::Status status = node.volume_driver->read(node, offset, buffer, to_copy);
            if (!fs::ok(status)) {
                // Not the end of the file: the caller must not take it for one.
                return {0, fs::error_of(status)};
            }
            return {to_copy, 0};
        }
        default:
            return {0, 0};
    }
}

uint64_t max_file_size(const Vnode& node) {
    if (node.backend == Backend::volume && node.volume_driver != nullptr) {
        return fs::max_file_size(*node.volume_driver);
    }
    return 0x7fffffffffffffffull;
}

Transfer write(Vnode& node, size_t offset, const void* buffer, size_t count, bool truncate) {
    ScopedPin pin_guard(&node);
    if (node.type != NodeType::file || !node.writable) {
        return {0, SX_EBADF};
    }

    const size_t old_size = node.size;
    switch (node.backend) {
        case Backend::memory: {
            if (node.data == nullptr || buffer == nullptr) {
                return {0, SX_EBADF};
            }
            if (truncate) {
                node.size = 0;
                offset = 0;
            }

            if (offset > kDynamicFileCapacity) {
                return {0, SX_ENOSPC};
            }

            const size_t available = kDynamicFileCapacity - offset;
            const size_t to_copy = available < count ? available : count;
            memcpy(static_cast<uint8_t*>(node.data) + offset, buffer, to_copy);

            const size_t new_size = offset + to_copy;
            if (new_size > node.size) {
                node.size = new_size;
            }
            ++node.content_generation;
            if (to_copy > 0 || truncate) {
                notify_parents(node, kChangeWrite | ((node.size != old_size || truncate) ? kChangeSize : 0u));
            }
            return {to_copy, 0};
        }
        case Backend::volume: {
            size_t written = 0;
            if (node.volume_driver->write == nullptr) {
                return {0, kNoWriteOperation};
            }
            // The format's own limit, checked here so the driver is never
            // handed an end it would have to narrow.
            const uint64_t limit = fs::max_file_size(*node.volume_driver);
            const uint64_t start = truncate ? 0 : static_cast<uint64_t>(offset);
            if (count != 0 && start >= limit) {
                return {0, SX_EFBIG};
            }
            if (static_cast<uint64_t>(count) > limit - start) {
                count = static_cast<size_t>(limit - start);
            }
            const fs::Status status = node.volume_driver->write(node, offset, buffer, count, truncate, written);
            // A truncating write may have emptied the file before it failed.
            ++node.content_generation;
            if (fs::ok(status) && (written > 0 || truncate)) {
                notify_parents(node, kChangeWrite | ((node.size != old_size || truncate) ? kChangeSize : 0u));
            }
            return {written, fs::ok(status) ? 0 : fs::error_of(status)};
        }
        default:
            return {0, SX_EINVAL};
    }
}

namespace {

// The absolute path of a node, rebuilt from its parents. False if it does not
// fit or the node is not in the table.
bool path_of_node(const Vnode& node, char* out, size_t capacity) {
    const NodeSlot* slot = reinterpret_cast<const NodeSlot*>(&node);
    if (slot < g_nodes || slot >= g_nodes + g_node_count || capacity < 2) {
        return false;
    }
    const char* names[kMaxNormalizedPathComponents];
    size_t depth = 0;
    for (int index = static_cast<int>(slot - g_nodes); index > 0; index = g_nodes[index].vnode.parent) {
        if (depth == kMaxNormalizedPathComponents) {
            return false;
        }
        names[depth++] = g_nodes[index].vnode.name;
    }
    size_t written = 0;
    out[written++] = '/';
    for (size_t level = depth; level > 0; --level) {
        const size_t length = strlen(names[level - 1]);
        if (written + length + 2 > capacity) {
            return false;
        }
        if (written > 1) {
            out[written++] = '/';
        }
        memcpy(out + written, names[level - 1], length);
        written += length;
    }
    out[written] = '\0';
    return true;
}

// Records ownership on `node`, through the driver of the volume it is on when
// it is on one (a volume's directories are in-memory vnodes, found by path).
bool store_ownership(Vnode& node, const Ownership& owner) {
    PathBuffer path;
    if (path == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    if (!path_of_node(node, path, path.capacity())) {
        g_last_error = SX_EINVAL;
        return false;
    }
    VolumeRef volume = {};
    bool on_volume = volume_for_path(path, volume);
    if (on_volume && fs::read_only(volume.mount)) {
        g_last_error = kNoWriteOperation;
        return false;
    }
    if (node.backend == Backend::volume && node.volume_driver != nullptr) {
        // A file carries its driver, which also holds for one whose name is
        // gone (fchmod on an unlinked file).
        volume.driver = node.volume_driver;
        on_volume = true;
    }
    if (on_volume) {
        if (volume.driver->set_ownership == nullptr) {
            g_last_error = SX_EINVAL;
            return false;
        }
        const fs::Status stored = volume.driver->set_ownership(node, owner.uid, owner.gid, owner.mode);
        if (!fs::ok(stored)) {
            g_last_error = fs::error_of(stored);
            return false;
        }
    }
    set_ownership(node, owner.uid, owner.gid, owner.mode);
    notify_parents(node, kChangeAttrib);
    return true;
}

int resolve_reachable(const cred::Credentials& who, const char* path) {
    PathBuffer normalized;
    if (normalized == nullptr) {
        g_last_error = SX_ENOMEM;
        return -1;
    }
    // EINVAL unless normalize_path says why it failed (ENAMETOOLONG); once
    // it succeeds, the error this function started with stands.
    const int entry_error = g_last_error;
    g_last_error = SX_EINVAL;
    if (path == nullptr || !normalize_path("/", path, normalized, normalized.capacity())) {
        return -1;
    }
    g_last_error = entry_error;
    const int index = resolve_index(normalized);
    if (index < 0) {
        g_last_error = SX_ENOENT;
        return -1;
    }
    if (!ancestors_searchable(who, index)) {
        g_last_error = SX_EACCES;
        return -1;
    }
    return index;
}

} // namespace

static bool do_chmod_node(const cred::Credentials& who, Vnode& node, uint16_t permissions) {
    Ownership owner = ownership_of(node);
    if (!cred::acts_as_system(who) && who.euid != owner.uid) {
        g_last_error = SX_EPERM;
        return false;
    }
    owner.mode = static_cast<uint16_t>((owner.mode & kModeTypeMask) | (permissions & kModePermissions));
    return store_ownership(node, owner);
}

// A new modification time, by the node's owner or the system (utimensat
// with an explicit time, SetFileTime). The volume's driver records it; the
// in-memory tree keeps it on the node.
static bool do_set_mtime(const cred::Credentials& who, Vnode& node, uint64_t mtime) {
    const Ownership owner = ownership_of(node);
    if (!cred::acts_as_system(who) && who.euid != owner.uid) {
        g_last_error = SX_EPERM;
        return false;
    }
    PathBuffer path;
    if (path == nullptr) {
        g_last_error = SX_ENOMEM;
        return false;
    }
    VolumeRef volume = {};
    bool on_volume = path_of_node(node, path, path.capacity()) && volume_for_path(path, volume);
    if (on_volume && fs::read_only(volume.mount)) {
        g_last_error = kNoWriteOperation;
        return false;
    }
    if (node.backend == Backend::volume && node.volume_driver != nullptr) {
        // A file carries its driver, also one whose name is gone.
        volume.driver = node.volume_driver;
        on_volume = true;
    }
    if (on_volume) {
        if (volume.driver->set_mtime == nullptr) {
            g_last_error = kNoWriteOperation;
            return false;
        }
        const fs::Status stored = volume.driver->set_mtime(node, mtime);
        if (!fs::ok(stored)) {
            g_last_error = fs::error_of(stored);
            return false;
        }
    }
    node.mtime = mtime;
    notify_parents(node, kChangeWrite | kChangeAttrib);
    return true;
}

bool records_owners(const Vnode& node) {
    // The same driver store_ownership would ask: a file carries its own, a
    // volume's directory is found by its path.
    if (node.backend == Backend::volume && node.volume_driver != nullptr) {
        return node.volume_driver->set_ownership != nullptr;
    }
    PathBuffer path;
    VolumeRef volume = {};
    if (path == nullptr || !path_of_node(node, path, path.capacity()) || !volume_for_path(path, volume)) {
        return true;
    }
    return volume.driver->set_ownership != nullptr;
}

static bool do_chmod(const cred::Credentials& who, const char* path, uint16_t permissions) {
    const int index = resolve_reachable(who, path);
    return index >= 0 && do_chmod_node(who, g_nodes[index].vnode, permissions);
}

static bool do_chown(const cred::Credentials& who, const char* path, uint32_t uid, uint32_t gid) {
    const int index = resolve_reachable(who, path);
    if (index < 0) {
        return false;
    }
    if (!cred::acts_as_system(who)) {
        g_last_error = SX_EPERM;
        return false;
    }
    Vnode& node = g_nodes[index].vnode;
    Ownership owner = ownership_of(node);
    if (uid != kKeepId) {
        owner.uid = uid;
    }
    if (gid != kKeepId) {
        owner.gid = gid;
    }
    return store_ownership(node, owner);
}

const Vnode* child_at(const Vnode& directory, size_t index) {
    if (!populate_directory(index_of(directory))) {
        return nullptr;
    }
    int child = directory.first_child;
    size_t current = 0;
    while (child >= 0) {
        if (node_is_named(g_nodes[child].vnode)) {
            if (current == index) {
                return &g_nodes[object_of(child)].vnode;
            }
            ++current;
        }
        child = g_nodes[child].vnode.next_sibling;
    }
    return nullptr;
}

size_t child_count(const Vnode& directory) {
    if (!populate_directory(index_of(directory))) {
        return 0;
    }
    size_t count = 0;
    int child = directory.first_child;
    while (child >= 0) {
        if (node_is_named(g_nodes[child].vnode)) {
            ++count;
        }
        child = g_nodes[child].vnode.next_sibling;
    }
    return count;
}

bool path_of(const Vnode& node, char* out, size_t capacity) {
    return node.type != NodeType::invalid && !node.unlinked && path_of_node(node, out, capacity);
}

uint64_t file_number(const Vnode& node) {
    const fs::Driver* driver = node.volume_driver;
    if (driver != nullptr && driver->file_id != nullptr && node.type != NodeType::invalid) {
        const uint64_t id = driver->file_id(node);
        if (id != 0) {
            return file_number_of(*driver, id);
        }
    }
    return node_number(node);
}

bool Listing::add(const char* name, size_t length, NodeType type, uint64_t id) {
    // [type][length, 2 bytes][id, 8 bytes][name][NUL]
    const size_t need = 1 + 2 + 8 + length + 1;
    if (name == nullptr || length == 0 || length >= kMaxPathComponentLength || need > capacity_ - used_) {
        return false;
    }
    char* at = storage_ + used_;
    at[0] = static_cast<char>(type);
    const uint16_t stored = static_cast<uint16_t>(length);
    memcpy(at + 1, &stored, 2);
    memcpy(at + 3, &id, 8);
    memcpy(at + 11, name, length);
    at[11 + length] = '\0';
    used_ += need;
    ++count_;
    return true;
}

bool Listing::take(size_t& offset, const char*& name, NodeType& type, uint64_t& id) const {
    if (offset >= used_) {
        return false;
    }
    const char* at = storage_ + offset;
    uint16_t length = 0;
    type = static_cast<NodeType>(at[0]);
    memcpy(&length, at + 1, 2);
    memcpy(&id, at + 3, 8);
    name = at + 11;
    offset += 1 + 2 + 8 + length + 1u;
    return true;
}

// What a cursor keeps while a directory's driver lists it: the entries of
// the last read_directory, where it is in them, and the last name it gave
// (where the next read_directory starts).
struct DirBatch {
    static constexpr size_t kBytes = 4096;
    char storage[kBytes];
    Listing listing;
    size_t offset;
    // The namespace generation the listing was read at: after a change it
    // is read again from the last name.
    uint32_t generation;
    bool fresh;
    bool at_end;
    bool has_last;
    NodeType last_type;
    uint64_t last_id;
    char last[kMaxPathComponentLength];
};

// A cursor holds its directory (VFS-B): the directory cannot be removed,
// trimmed or unmounted while something is listing it.
void open_cursor(DirCursor& cursor, Vnode& directory) {
    close_cursor(cursor);
    retain(directory);
    cursor.directory = &directory;
    cursor.next = kCursorAtStart;
    cursor.open = true;
    cursor.last = -1;
    cursor.link = g_cursors;
    g_cursors = &cursor;
}

void close_cursor(DirCursor& cursor) {
    if (!cursor.open) {
        return;
    }
    for (DirCursor** link = &g_cursors; *link != nullptr; link = &(*link)->link) {
        if (*link == &cursor) {
            *link = cursor.link;
            break;
        }
    }
    Vnode* directory = cursor.directory;
    heap::free(cursor.batch);
    cursor = {};
    if (directory != nullptr) {
        release(*directory);
    }
}

namespace {

// An entry of a directory its driver lists that the driver does not: a
// mount point, a subtree the VFS keeps in memory.
bool foreign_entry(const Vnode& directory, const Vnode& entry) {
    return !entry.volume_entry || entry.volume_driver != directory.volume_driver;
}

// The next entry the tree has (of a directory its driver lists: only the
// ones its driver does not), with the name it has there. -1 at the end.
int tree_step(DirCursor& cursor, bool foreign_only) {
    const Vnode& directory = *cursor.directory;
    if (cursor.next == kCursorAtStart) {
        cursor.next = directory.first_child;
    }
    while (cursor.next >= 0) {
        const int index = cursor.next;
        const Vnode& entry = g_nodes[index].vnode;
        cursor.next = entry.next_sibling;
        if (node_is_named(entry) && (!foreign_only || foreign_entry(directory, entry))) {
            return index;
        }
    }
    return -1;
}

// The directory has a published entry the driver does not list under this
// name: the driver's own entry of that name is hidden by it.
bool hidden_by_foreign(const Vnode& directory, const char* name) {
    const fs::Driver* driver = directory.volume_driver;
    for (int child = directory.first_child; child >= 0; child = g_nodes[child].vnode.next_sibling) {
        const Vnode& entry = g_nodes[child].vnode;
        if (node_is_named(entry) && foreign_entry(directory, entry) &&
            (driver->same_name != nullptr ? driver->same_name(entry.name, name) : strcmp(entry.name, name) == 0)) {
            return true;
        }
    }
    return false;
}

// The driver's next entry after the last one it gave: from the listing it
// made, read again when it is used up or the namespace changed since.
int driver_step(DirCursor& cursor, DirEntry& out) {
    Vnode& directory = *cursor.directory;
    const fs::Driver& driver = *directory.volume_driver;
    if (cursor.batch == nullptr) {
        cursor.batch = static_cast<DirBatch*>(heap::allocate(sizeof(DirBatch)));
        if (cursor.batch == nullptr) {
            return SX_ENOMEM;
        }
        cursor.batch->listing = Listing(cursor.batch->storage, DirBatch::kBytes);
        cursor.batch->offset = 0;
        cursor.batch->fresh = false;
        cursor.batch->at_end = false;
        cursor.batch->has_last = false;
    }
    DirBatch& batch = *cursor.batch;
    for (;;) {
        const bool current = batch.fresh && batch.generation == g_namespace_generation;
        const char* name = nullptr;
        NodeType type = NodeType::invalid;
        uint64_t id = 0;
        if (!current || !batch.listing.take(batch.offset, name, type, id)) {
            if (current && batch.at_end) {
                return 0;
            }
            batch.listing.clear();
            batch.offset = 0;
            batch.generation = g_namespace_generation;
            batch.fresh = true;
            const fs::Status status =
                driver.read_directory(directory, batch.has_last ? batch.last : nullptr, batch.listing);
            if (!fs::ok(status)) {
                batch.fresh = false;
                return fs::error_of(status);
            }
            // A listing the driver did not fill is the directory's end.
            batch.at_end = batch.listing.count() == 0;
            if (!batch.listing.take(batch.offset, name, type, id)) {
                return 0;
            }
        }
        const size_t length = strlen(name);
        memcpy(batch.last, name, length + 1);
        batch.has_last = true;
        batch.last_type = type;
        batch.last_id = id;
        if (cursor.has_foreign && hidden_by_foreign(directory, batch.last)) {
            continue;
        }
        out.name = batch.last;
        out.type = type;
        out.number = file_number_of(driver, id);
        out.node = nullptr;
        return 0;
    }
}

void tree_entry(int index, DirEntry& out) {
    const Vnode& object = g_nodes[object_of(index)].vnode;
    out.name = g_nodes[index].vnode.name;
    out.type = object.type;
    out.number = file_number(object);
    out.node = &object;
}

} // namespace

int read_entry(DirCursor& cursor, DirEntry& out) {
    out = {};
    if (!cursor.open || cursor.directory == nullptr) {
        return SX_EBADF;
    }
    Vnode& directory = *cursor.directory;
    if (cursor.replay) {
        cursor.replay = false;
        if (cursor.last_from_driver && cursor.batch != nullptr && cursor.batch->has_last) {
            out.name = cursor.batch->last;
            out.type = cursor.batch->last_type;
            out.number = file_number_of(*directory.volume_driver, cursor.batch->last_id);
            return 0;
        }
    }
    if (!listed_by_driver(directory)) {
        if (cursor.next == kCursorAtStart) {
            // Published on the first step, not at open: an opened directory
            // that is never listed costs nothing.
            g_last_error = 0;
            if (!populate_directory(index_of(directory))) {
                return g_last_error != 0 ? g_last_error : SX_EIO;
            }
        }
        const int index = tree_step(cursor, false);
        if (index >= 0) {
            cursor.last = index;
            cursor.last_from_driver = false;
            tree_entry(index, out);
        }
        return 0;
    }
    directory.last_used = ++g_use_clock;
    if (!cursor.from_driver) {
        const int index = tree_step(cursor, true);
        if (index >= 0) {
            cursor.has_foreign = true;
            cursor.last = index;
            cursor.last_from_driver = false;
            tree_entry(index, out);
            return 0;
        }
        cursor.from_driver = true;
    }
    const int status = driver_step(cursor, out);
    if (status == 0 && out.name != nullptr) {
        cursor.last_from_driver = true;
    }
    return status;
}

void unread_entry(DirCursor& cursor) {
    if (!cursor.open) {
        return;
    }
    if (cursor.last_from_driver) {
        cursor.replay = true;
    } else if (cursor.last >= 0) {
        cursor.next = cursor.last;
    }
}

// The next entry's object, and the name it has there: a file with several
// names is listed once per name, as the same object. What the driver lists
// without publishing is looked up, and published, here.
static const Vnode* next_named(DirCursor& cursor, const char*& name) {
    name = nullptr;
    for (;;) {
        DirEntry entry;
        g_last_error = read_entry(cursor, entry);
        if (g_last_error != 0 || entry.name == nullptr) {
            return nullptr;
        }
        if (entry.node != nullptr) {
            name = entry.name;
            return entry.node;
        }
        const int index = find_child(index_of(*cursor.directory), entry.name);
        if (index >= 0) {
            name = entry.name;
            g_last_error = 0;
            return &g_nodes[object_of(index)].vnode;
        }
        if (g_last_error != SX_ENOENT) {
            return nullptr;
        }
        // Gone between the listing and the lookup: the next one.
    }
}

const Vnode* next_entry(DirCursor& cursor) {
    const char* name = nullptr;
    return next_named(cursor, name);
}

void rewind_cursor(DirCursor& cursor) {
    if (cursor.open) {
        cursor.next = kCursorAtStart;
        cursor.from_driver = false;
        cursor.has_foreign = false;
        cursor.last_from_driver = false;
        cursor.last = -1;
        cursor.replay = false;
        heap::free(cursor.batch);
        cursor.batch = nullptr;
    }
}

/* --- the bounded cache (VFS-C) ---------------------------------------------
 * Published volume directories are given back when the slots run low. What
 * makes it safe is where it runs: trim_if_low() is called at the entry of a
 * system call, under the kernel lock, where no kernel code is halfway through
 * a lookup. A Vnode pointer kept past the call that found it must be retained
 * (vfs::retain); an unretained one is only good until the next system call. */

namespace {

// Free slots below which a system call's entry trims, and how many it frees
// up to when it does.
constexpr size_t kTrimLowWater = kMaxNodes / 8;
constexpr size_t kTrimTarget = kMaxNodes / 4;
// After a trim that could not reach the low-water mark, the entry does not
// try again until this many more directory looks have happened: they are
// what makes something evictable, and a full tree of held or always-resident
// nodes would otherwise be searched on every system call.
constexpr uint32_t kTrimRetryLooks = 64;

bool g_trim_skip[kMaxNodes];
bool g_trim_stalled = false;
uint32_t g_trim_stalled_at = 0;

// A published, on-demand directory with entries, nothing holding it.
bool trim_candidate(int index) {
    const Vnode& node = g_nodes[index].vnode;
    return !g_trim_skip[index] && node.type == NodeType::directory && node.populated && node.first_child >= 0 &&
           node.volume_driver != nullptr && node.volume_driver->populate != nullptr &&
           !node_is_held(node) && !node_is_pinned(node);
}

// The directory nobody looked into for the longest time. The ages are taken
// against the clock, so a wrapped clock still orders them.
int oldest_trim_candidate() {
    int best = -1;
    uint32_t best_age = 0;
    for (size_t index = 1; index < g_node_count; ++index) {
        if (!trim_candidate(static_cast<int>(index))) {
            continue;
        }
        const uint32_t age = g_use_clock - g_nodes[index].vnode.last_used;
        if (best < 0 || age > best_age) {
            best = static_cast<int>(index);
            best_age = age;
        }
    }
    return best;
}

// Everything under the directory can go: nothing in it is held or unlinked,
// it all belongs to the directory's driver, and no other volume is mounted
// inside it. Leaves the subtree in g_subtree, `count` entries.
bool subtree_can_go(int index, size_t& count) {
    const Vnode& directory = g_nodes[index].vnode;
    count = collect_subtree(index);
    if (count >= kMaxNodes) {
        return false;
    }
    for (size_t at = 0; at < count; ++at) {
        const Vnode& node = g_nodes[g_subtree[at]].vnode;
        if (node_is_held(node) || node_is_pinned(node) || node.unlinked ||
            node.volume_driver != directory.volume_driver ||
            g_nodes[g_subtree[at]].aliases > 0 ||
            (g_nodes[g_subtree[at]].target > 0 &&
             (node_is_held(g_nodes[g_nodes[g_subtree[at]].target].vnode) ||
              node_is_pinned(g_nodes[g_nodes[g_subtree[at]].target].vnode)))) {
            return false;
        }
        if (at != 0 && node.type == NodeType::directory) {
            PathBuffer path;
            if (path == nullptr) {
                g_last_error = SX_ENOMEM;
                return false;
            }
            if (!path_of_node(node, path, path.capacity()) || is_mount_point(path)) {
                return false;
            }
        }
    }
    return true;
}

// An entry a lookup can publish again (VFS-C slice 7): one of the own names
// of a directory its driver lists, nothing under it published, nothing
// holding it, and no other name of its file depending on its slot.
bool loose_candidate(int index) {
    const NodeSlot& slot = g_nodes[index];
    const Vnode& node = slot.vnode;
    if (node.type == NodeType::invalid || node.unlinked || node_is_held(node) || node_is_pinned(node) ||
        node.first_child >= 0 || slot.aliases > 0 || !node.volume_entry || node.parent < 0) {
        return false;
    }
    const Vnode& directory = g_nodes[node.parent].vnode;
    return listed_by_driver(directory) && directory.volume_driver == node.volume_driver;
}

int g_trim_order[kMaxNodes];

// Heap order on age: the entry unused longest at the root.
bool used_later(int a, int b) {
    return g_use_clock - g_nodes[a].vnode.last_used < g_use_clock - g_nodes[b].vnode.last_used;
}

void sift_down(int* items, size_t root, size_t count) {
    for (;;) {
        size_t child = root * 2 + 1;
        if (child >= count) {
            return;
        }
        if (child + 1 < count && used_later(items[child], items[child + 1])) {
            ++child;
        }
        if (!used_later(items[root], items[child])) {
            return;
        }
        const int swap = items[root];
        items[root] = items[child];
        items[child] = swap;
        root = child;
    }
}

// Gives back single entries, unused longest first, until `target_free`
// slots are free. A directory whose entries all went is a candidate of the
// next round. One pass over the pool and a heap per round, never a search
// per entry.
size_t trim_entries(size_t target_free) {
    size_t given_back = 0;
    for (int round = 0; round < 4 && free_slots() < target_free; ++round) {
        size_t count = 0;
        for (size_t index = 1; index < g_node_count; ++index) {
            if (loose_candidate(static_cast<int>(index))) {
                g_trim_order[count++] = static_cast<int>(index);
            }
        }
        if (count == 0) {
            break;
        }
        for (size_t start = count / 2; start-- > 0;) {
            sift_down(g_trim_order, start, count);
        }
        const size_t before = given_back;
        while (count > 0 && free_slots() < target_free) {
            const int index = g_trim_order[0];
            g_trim_order[0] = g_trim_order[--count];
            sift_down(g_trim_order, 0, count);
            Vnode& node = g_nodes[index].vnode;
            if (g_nodes[index].target == 0 && node.volume_driver->forget != nullptr) {
                node.volume_driver->forget(node);
            }
            retire_node(node);
            ++given_back;
        }
        if (given_back == before) {
            break;
        }
    }
    return given_back;
}

} // namespace

size_t free_slots() {
    return (kMaxNodes - g_node_count) + g_free_listed;
}

size_t trim(size_t target_free) {
    if (!g_ready) {
        return 0;
    }
    const int saved_error = g_last_error;
    memset(g_trim_skip, 0, sizeof(g_trim_skip));
    // Single entries first: what a lookup publishes again costs one name.
    size_t given_back = trim_entries(target_free);
    while (free_slots() < target_free) {
        const int directory = oldest_trim_candidate();
        if (directory < 0) {
            break;
        }
        g_trim_skip[directory] = true;
        size_t count = 0;
        if (!subtree_can_go(directory, count)) {
            continue;
        }
        const fs::Driver& driver = *g_nodes[directory].vnode.volume_driver;
        // Deepest first: collect_subtree lists a directory before its
        // entries, so walking it backwards empties each chain before the
        // directory that owns it goes.
        for (size_t at = count; at-- > 1;) {
            Vnode& node = g_nodes[g_subtree[at]].vnode;
            if (driver.forget != nullptr) {
                driver.forget(node);
            }
            retire_node(node);
        }
        g_nodes[directory].vnode.populated = false;
        given_back += count - 1;
    }
    g_last_error = saved_error;
    return given_back;
}

void trim_if_low() {
    if (!g_ready || free_slots() >= kTrimLowWater) {
        g_trim_stalled = false;
        return;
    }
    if (g_trim_stalled && g_use_clock - g_trim_stalled_at < kTrimRetryLooks) {
        return;
    }
    trim(kTrimTarget);
    g_trim_stalled = free_slots() < kTrimLowWater;
    g_trim_stalled_at = g_use_clock;
}

/* --- Path operations with their result -------------------------------------
 *
 * Each returns 0 or the sx_status that says why it failed, so a caller never
 * reads it back from last_error() (VFS-A). last_error() is still set the
 * same way, for the code that has not moved yet. */

namespace {

int result_of(bool ok) {
    if (ok) {
        return 0;
    }
    return g_last_error != 0 ? g_last_error : SX_EIO;
}

} // namespace

int open(const cred::Credentials& who, const char* path, uint32_t flags, uint16_t create_permissions,
         Vnode*& opened) {
    g_last_error = 0;
    if ((flags & SAVANXP_OPEN_CREATE) != 0) {
        ++g_namespace_generation;
    }
    opened = do_open(who, path, flags, create_permissions);
    return result_of(opened != nullptr);
}

Vnode* open(const cred::Credentials& who, const char* path, uint32_t flags, uint16_t create_permissions) {
    Vnode* opened = nullptr;
    (void)open(who, path, flags, create_permissions, opened);
    return opened;
}

int mkdir(const cred::Credentials& who, const char* path, uint16_t permissions, Vnode*& created) {
    g_last_error = 0;
    ++g_namespace_generation;
    created = do_mkdir(who, path, permissions);
    if (created != nullptr && g_last_error == SX_EEXIST) {
        // The directory was already there: handed back, and said so.
        return SX_EEXIST;
    }
    return result_of(created != nullptr);
}

int unlink(const cred::Credentials& who, const char* path) {
    g_last_error = 0;
    ++g_namespace_generation;
    return result_of(do_unlink(who, path));
}

int rmdir(const cred::Credentials& who, const char* path) {
    g_last_error = 0;
    ++g_namespace_generation;
    return result_of(do_rmdir(who, path));
}

int truncate(const cred::Credentials& who, const char* path, size_t size) {
    g_last_error = 0;
    return result_of(do_truncate(who, path, size));
}

int rename(const cred::Credentials& who, const char* old_path, const char* new_path, bool replace) {
    g_last_error = 0;
    ++g_namespace_generation;
    return result_of(do_rename(who, old_path, new_path, replace));
}

int chmod(const cred::Credentials& who, const char* path, uint16_t permissions) {
    g_last_error = 0;
    return result_of(do_chmod(who, path, permissions));
}

int chown(const cred::Credentials& who, const char* path, uint32_t uid, uint32_t gid) {
    g_last_error = 0;
    return result_of(do_chown(who, path, uid, gid));
}

int chmod_node(const cred::Credentials& who, Vnode& node, uint16_t permissions) {
    g_last_error = 0;
    return result_of(do_chmod_node(who, node, permissions));
}

int set_mtime(const cred::Credentials& who, Vnode& node, uint64_t mtime) {
    g_last_error = 0;
    return result_of(do_set_mtime(who, node, mtime));
}

// Symbolic links: the link itself, its target, and making one.

int lookup_nofollow(const char* path, const Vnode*& found) {
    g_last_error = 0;
    found = nullptr;
    PathBuffer normalized;
    if (normalized == nullptr) {
        return SX_ENOMEM;
    }
    if (!normalize_path("/", path != nullptr ? path : "", normalized, normalized.capacity())) {
        return g_last_error == SX_ENAMETOOLONG ? SX_ENAMETOOLONG : SX_EINVAL;
    }
    const int index = resolve_index_nofollow(normalized);
    if (index < 0) {
        return g_last_error != 0 ? g_last_error : SX_ENOENT;
    }
    refresh_external_node(g_nodes[index].vnode);
    found = &g_nodes[index].vnode;
    return 0;
}

int lookup_nofollow(const cred::Credentials& who, const char* path, const Vnode*& found) {
    const int looked = lookup_nofollow(path, found);
    if (looked != 0) {
        return looked;
    }
    if (!ancestors_searchable(who, index_of(*found))) {
        found = nullptr;
        return SX_EACCES;
    }
    return 0;
}

int readlink(const cred::Credentials& who, const char* path, char* out, size_t capacity, size_t& length) {
    length = 0;
    const Vnode* link = nullptr;
    const int found = lookup_nofollow(who, path, link);
    if (found != 0) {
        return found;
    }
    if (link->type != NodeType::symlink) {
        return SX_EINVAL;
    }
    PathBuffer target;
    if (target == nullptr) {
        return SX_ENOMEM;
    }
    g_last_error = 0;
    if (!read_link_target(*link, target, target.capacity(), length)) {
        return g_last_error != 0 ? g_last_error : SX_EIO;
    }
    // readlink(2): as much as fits, no terminator.
    if (length > capacity) {
        length = capacity;
    }
    memcpy(out, target, length);
    return 0;
}

int symlink(const cred::Credentials& who, const char* target, const char* path, Vnode*& created) {
    created = nullptr;
    g_last_error = 0;
    ++g_namespace_generation;
    const size_t target_length = target != nullptr ? strlen(target) : 0;
    if (target_length == 0 || path == nullptr) {
        return target_length == 0 ? SX_ENOENT : SX_EINVAL;
    }
    if (target_length >= kMaxPathLength) {
        return SX_ENAMETOOLONG;
    }
    PathBuffer normalized;
    PathBuffer parent_path;
    if (normalized == nullptr || parent_path == nullptr) {
        return SX_ENOMEM;
    }
    if (!normalize_path("/", path, normalized, normalized.capacity())) {
        return g_last_error == SX_ENAMETOOLONG ? SX_ENAMETOOLONG : SX_EINVAL;
    }
    physical_path(normalized, normalized.capacity());
    if (resolve_entry(normalized) >= 0) {
        return SX_EEXIST;
    }
    char leaf[kMaxNameLength] = {};
    if (!split_parent_path(normalized, parent_path, parent_path.capacity(), leaf, sizeof(leaf))) {
        return SX_EINVAL;
    }
    const int parent = resolve_index(parent_path);
    if (parent < 0) {
        return SX_ENOENT;
    }
    if (g_nodes[parent].vnode.type != NodeType::directory) {
        return SX_ENOTDIR;
    }
    if (!ancestors_searchable(who, parent) || !may_change_directory(who, parent)) {
        return SX_EACCES;
    }
    const Ownership owner = {who.euid, who.gid, static_cast<uint16_t>(kModeSymlink | 0777)};
    VolumeRef volume = {};
    if (volume_for_path(normalized, volume)) {
        if (fs::read_only(volume.mount)) {
            return SX_EROFS;
        }
        if (volume.driver->create_symlink == nullptr) {
            return SX_EPERM; // a format with no symbolic links, as Linux answers
        }
        const fs::Status made = volume.driver->create_symlink(volume.volume, normalized, target, owner, created);
        if (fs::ok(made)) {
            notify_dir(parent, kChangeFileName);
            return 0;
        }
        return fs::error_of(made);
    }
    // The in-memory tree keeps the target on the node. It is /dev and
    // /rescue: the system's in every case, as do_open says.
    if (!cred::acts_as_system(who)) {
        return SX_EACCES;
    }
    char* copy = static_cast<char*>(heap::allocate(target_length + 1, 1));
    if (copy == nullptr) {
        return SX_ENOMEM;
    }
    memcpy(copy, target, target_length + 1);
    const int index = add_node(NodeType::symlink, leaf, parent);
    if (index < 0) {
        heap::free(copy);
        return SX_ENOSPC;
    }
    Vnode& node = g_nodes[index].vnode;
    node.data = copy;
    node.size = target_length;
    set_ownership(node, owner.uid, owner.gid, owner.mode);
    created = &node;
    notify_dir(parent, kChangeFileName);
    return 0;
}

int lookup(const char* path, const Vnode*& found) {
    g_last_error = 0;
    found = resolve(path);
    if (found != nullptr) {
        return 0;
    }
    return g_last_error != 0 ? g_last_error : SX_ENOENT;
}

int check_access(const cred::Credentials& who, const char* path, uint32_t want) {
    g_last_error = 0;
    return result_of(may_access(who, path, want));
}

int check_execute(const cred::Credentials& who, const char* path) {
    g_last_error = 0;
    return result_of(may_execute(who, path));
}

int normalize(const char* cwd, const char* input, char* output, size_t capacity) {
    g_last_error = 0;
    if (normalize_path(cwd, input, output, capacity)) {
        return 0;
    }
    return g_last_error == SX_ENAMETOOLONG ? SX_ENAMETOOLONG : SX_EINVAL;
}

int next_entry(DirCursor& cursor, const Vnode*& entry, const char*& name) {
    g_last_error = 0;
    entry = next_named(cursor, name);
    return entry != nullptr ? 0 : g_last_error;
}

void set_change_observer(ChangeObserver observer) {
    g_change_observer = observer;
}

const Vnode* parent_of(const Vnode& node) {
    const NodeSlot* slot = reinterpret_cast<const NodeSlot*>(&node);
    if (slot <= g_nodes || slot >= g_nodes + g_node_count || node.unlinked ||
        node.type == NodeType::invalid || node.parent < 0) {
        return nullptr;
    }
    return &g_nodes[node.parent].vnode;
}

} // namespace vfs

