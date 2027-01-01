#pragma once

#include <stddef.h>
#include <stdint.h>

#include "kernel/credentials.hpp"
#include "kernel/heap.hpp"

namespace fs {
struct Driver;
}

namespace vfs {

// A whole path, its terminating NUL included. It was 256 until names past 63
// bytes (VFS-C slice 4): a 255-byte name did not fit in a path.
constexpr size_t kMaxPathLength = 1024;
// One name, its NUL included: 255 bytes, as FAT's long names (FatFs hands
// out up to FF_LFN_BUF bytes of UTF-8) and NAME_MAX in the SDK.
constexpr size_t kMaxPathComponentLength = 256;

// A path-sized buffer on the kernel heap, freed when it goes out of scope. A
// system call nests its dispatcher, the VFS, a driver and FatFs on a 32 KiB
// kernel stack, and at 1 KiB a path no longer belongs on it. Converts to
// char*, so it is used like the array it replaces, but its size is
// capacity(), never sizeof: check it before use, nullptr means no memory.
class PathBuffer {
public:
    PathBuffer() : data_(static_cast<char*>(heap::allocate(kMaxPathLength, 1))) {
        if (data_ != nullptr) {
            data_[0] = '\0';
        }
    }
    ~PathBuffer() { heap::free(data_); }
    PathBuffer(const PathBuffer&) = delete;
    PathBuffer& operator=(const PathBuffer&) = delete;

    operator char*() { return data_; }
    operator const char*() const { return data_; }
    static constexpr size_t capacity() { return kMaxPathLength; }

private:
    char* data_;
};

/* The tree's layout (docs/kernel/FILESYSTEMS.md#the-root-is-the-system-disk).
 * The system disk is mounted at "/". Two subtrees stay in memory whatever is
 * mounted there: the devices, and the initramfs, published under /rescue so
 * the system can still reach a shell without a disk. */
constexpr const char* kDeviceRoot = "/dev";
constexpr const char* kRescueRoot = "/rescue";
// The disk used to be mounted at /disk. normalize_path() drops that first
// component, so binaries built before the move (an installed Doom carries
// /disk/lib in its loader) keep finding their files.
constexpr const char* kLegacyDiskAlias = "disk";

// The path (normalized, absolute) is kDeviceRoot, kRescueRoot or below one.
bool is_memory_path(const char* path);

enum class NodeType : uint8_t {
    invalid = 0,
    directory = 1,
    file = 2,
    // A symbolic link: a path resolution follows it (docs/kernel/FILESYSTEMS.md).
    // Its size is the target's length; a volume's driver reads the target
    // (fs::Driver::read_link), an in-memory one keeps it in `data`.
    symlink = 3,
};

enum class Backend : uint8_t {
    memory = 0,
    // A file on a mounted volume: volume_driver (fs::Driver) serves it.
    volume = 1,
    device = 2,
};

struct Vnode {
    NodeType type;
    Backend backend;
    const char* name;
    void* data;
    size_t size;
    bool writable;
    int parent;
    int first_child;
    int next_sibling;
    // Set for Backend::volume, nullptr otherwise.
    const fs::Driver* volume_driver;
    // Ownership (docs/kernel/USERS_AND_PERMISSIONS.md). mode carries the type
    // bits plus 07777; 0 means "none recorded", which ownership_of() reads as
    // the system's with 0755 for a directory and 0644 for a file. A volume's
    // driver fills these from its own records; the initramfs from its CPIO
    // headers; a device from register_node.
    uint32_t uid;
    uint32_t gid;
    uint16_t mode;
    // Last modification, seconds since 1970 UTC; 0 when nothing recorded one.
    uint64_t mtime;
    // Bumps whenever the file's bytes or length change through the VFS. A
    // cache of the contents (a file-backed section) is valid only for the
    // generation it was read at.
    uint32_t content_generation;
    // The name is gone (unlink, or a rename over it) while something still
    // holds the node: it is out of every lookup and listing, and its contents
    // stay usable through the handles that have it until the last release().
    bool unlinked;
    // Holders counted on the node (retain/release): open handles, and the
    // file-backed sections read from it. Unlink, rename, rmdir and unmount
    // read it to decide whether a node can go.
    uint32_t references;
    // Short-lived cache pins (pin/unpin, ScopedPin; SMP_ROADMAP.md slice 5.6b).
    // Prevents vfs::trim() from evicting a node or any ancestor directory while
    // an operation is traversing or using it, without affecting unlink/rmdir
    // semantics (which check `references`).
    uint32_t pins;
    // A volume directory published on demand (install_volume_directory)
    // carries its driver in volume_driver, with backend memory. Until its
    // first lookup or listing its entries are not in the tree; then the
    // driver's populate publishes them and this is set.
    bool populated;
    // When the entry was last found by a lookup, or the directory last
    // looked into, on the VFS's own clock: the bounded cache gives back the
    // ones unused longest first.
    uint32_t last_used;
    // One of its directory's own names, published by the directory's driver
    // (a lookup, a create, a populate); false for a mount point and for what
    // the VFS made itself (/dev, /rescue, the directories above a mount).
    // In a directory its driver lists (VFS-C slice 7), the other entries are
    // listed by the VFS and the driver's names are not published to list
    // them.
    bool volume_entry;
    // Its last release came while a read owned storage, and waits in
    // release_deferred()'s list with that holder's reference still counted.
    Vnode* deferred_release_next;
};

/* --- permissions ------------------------------------------------------------
 * The one check every driver inherits: it runs here, on the vnode, after the
 * path is normalized, and before a driver is reached. Unix semantics: owner
 * bits, else group bits, else other bits; acting as the system passes read and
 * write, and passes execute only if some x bit is set. Reaching a node needs
 * execute (search) on every directory above it. A refusal sets EACCES. */

constexpr uint32_t kAccessRead = 4;
constexpr uint32_t kAccessWrite = 2;
constexpr uint32_t kAccessExecute = 1;

constexpr uint16_t kModeTypeMask = 0170000;
constexpr uint16_t kModeDirectory = 0040000;
constexpr uint16_t kModeFile = 0100000;
constexpr uint16_t kModeSymlink = 0120000;
constexpr uint16_t kModePermissions = 07777;
constexpr uint16_t kModeSticky = 01000;
// What a created file or directory gets when the caller says nothing.
constexpr uint16_t kDefaultFilePermissions = 0644;
constexpr uint16_t kDefaultDirectoryPermissions = 0755;

struct Ownership {
    uint32_t uid;
    uint32_t gid;
    uint16_t mode; // type bits plus permissions
};

Ownership ownership_of(const Vnode& node);
// A number for the node, never 0 and unique among the nodes that exist at
// once: what a Linux st_ino needs. A slot given back and reused gives it to
// another node later, as inode numbers are reused on Linux.
uint32_t node_number(const Vnode& node);
// A number for the file, the same through every name and, on a volume
// whose driver numbers its files (fs::Driver::file_id), while the file
// exists, whether or not its entry stays published: Linux's st_ino and
// d_ino. Elsewhere it is node_number.
uint64_t file_number(const Vnode& node);
void set_ownership(Vnode& node, uint32_t uid, uint32_t gid, uint16_t mode);
bool permits(const cred::Credentials& who, const Vnode& node, uint32_t want);
// The path exists, every directory above it is searchable, and `want` is
// allowed on it.
bool may_access(const cred::Credentials& who, const char* path, uint32_t want);
// may_access with its result: 0, or ENOENT, EACCES... as the check found it.
int check_access(const cred::Credentials& who, const char* path, uint32_t want);
// The same, for running it: a file with an x bit the caller may use.
bool may_execute(const cred::Credentials& who, const char* path);
// may_execute with its result: 0, ENOENT, EACCES...
int check_execute(const cred::Credentials& who, const char* path);

// What changed in a directory (vfs::set_change_observer). Matches SXN_DIR_WATCH_*
// and SAVANXP_DIR_WATCH_*.
constexpr uint32_t kChangeFileName = 1u << 0;
constexpr uint32_t kChangeDirName = 1u << 1;
constexpr uint32_t kChangeWrite = 1u << 2;
constexpr uint32_t kChangeSize = 1u << 3;
constexpr uint32_t kChangeAttrib = 1u << 4;

using ChangeObserver = void (*)(const Vnode& directory, uint32_t mask);

// Registers the kernel observer called after a successful VFS mutation.
void set_change_observer(ChangeObserver observer);
// Parent directory of a named, non-root node, or nullptr.
const Vnode* parent_of(const Vnode& node);

void initialize(const void* archive, size_t size);
bool ready();
int last_error();
const Vnode* root();
bool normalize_path(const char* cwd, const char* input, char* output, size_t capacity);
// normalize_path with its result: 0, ENAMETOOLONG or EINVAL.
int normalize(const char* cwd, const char* input, char* output, size_t capacity);
const Vnode* resolve(const char* path);
// resolve() with its result: 0, or ENOENT, ENOTDIR, ENAMETOOLONG... as the
// lookup found it.
int lookup(const char* path, const Vnode*& found);
// `create_permissions` is what a file created by this open gets (07777 bits);
// it is owned by the caller's euid and gid.
Vnode* open(const cred::Credentials& who, const char* path, uint32_t flags, uint16_t create_permissions);
// The same, with its result: 0 or the sx_status of the failure, `opened` set
// on success. Path operations return their result (VFS-A); last_error() is
// still set too, for callers not yet moved.
int open(const cred::Credentials& who, const char* path, uint32_t flags, uint16_t create_permissions,
         Vnode*& opened);
// For drivers publishing a volume: creates the directories on the way, checks
// nothing.
Vnode* ensure_directory(const char* path);
// 0 or the sx_status of the failure; `created` set on success. A directory
// already there is EEXIST, with `created` pointing at it (what the kernel's
// own "make sure it exists" callers want).
int mkdir(const cred::Credentials& who, const char* path, uint16_t permissions, Vnode*& created);
Vnode* install_external_file(const char* path, Backend backend, void* data, size_t size, bool writable);
// Trusted device publishers only. Held opens survive the disappearance of the name.
void unpublish_device(Vnode& node);
// What a filesystem driver calls from attach/create_file to publish a file.
// `data` is the driver's own record; the VFS does not read it.
// Releases the subtree rooted at the directory `path` -- a volume's mount
// point, at unmount -- and the directory itself: they leave the tree and
// their slots are reused. Refused, touching nothing, when `referenced` says
// any node of it is still held (last_error() is EBUSY), or when `path` is not
// a directory below "/" (EINVAL). Nodes are pointers others may keep; the
// predicate is how the caller proves nobody does.
bool detach_subtree(const char* path, bool (*referenced)(const Vnode& node));

// Returns the mount index in fs:: that owns `node`, or fs::kInvalidMount for
// in-memory/device nodes.
size_t mount_of_node(const Vnode& node);

Vnode* install_volume_file(const char* path, const fs::Driver& driver, void* data, size_t size, bool writable);
// What a driver's lookup (fs::Driver::lookup) publishes: the entry `name` of
// `directory`, of `type`, with no path to walk. A directory is published
// empty, its entries looked up later; a file or a symbolic link carries
// `data`, its size and, for a file, whether it is writable. The vnode, or
// nullptr when the tree is full (last_error ENOSPC).
Vnode* install_volume_entry(Vnode& directory, const char* name, NodeType type, const fs::Driver& driver, void* data,
                            size_t size, bool writable);
// A directory of a volume whose entries are published on demand: created (or
// found) at `path` and stamped with `driver`, whose populate publishes what it
// holds the first time it is looked into. A mount point too, at attach.
Vnode* install_volume_directory(const char* path, const fs::Driver& driver);
// The same for a directory inside a volume, from its driver's populate: a
// directory the tree already has with no driver (/dev, /rescue, a mount
// point's parent made before the volume) is stamped and merged with what the
// volume holds there, but one another volume publishes (a mount point) is
// left to it. The caller compares the result's volume_driver to tell.
Vnode* publish_volume_directory(const char* path, const fs::Driver& driver);
// Another name, at `path`, for a file the driver already published: a hard
// link on a format that keeps them (VFS-B). Lookups through it find `target`
// itself, so both names are one object; unlink and rename tell the driver
// which name they mean (fs::Driver::unlink_name). From a populate, or after
// the driver made the link. Returns `target`, or nullptr (last_error says
// why: EEXIST for another file at that name, ENOSPC when the tree is full).
Vnode* install_volume_link(const char* path, Vnode& target);
// The same from a lookup: the entry `name` of `directory`.
Vnode* install_volume_link(Vnode& directory, const char* name, Vnode& target);
// A symbolic link at `path` that the driver published: `data` is its own
// record, `target_length` the target's length (the node's size). Lookups
// follow it; fs::Driver::read_link gives its target.
Vnode* install_volume_symlink(const char* path, const fs::Driver& driver, void* data, size_t target_length);

// Symbolic links (docs/kernel/FILESYSTEMS.md). Each returns 0 or the
// sx_status of the failure.
// The node at `path` without following its last component: a link itself.
int lookup_nofollow(const char* path, const Vnode*& found);
// The same for a caller, who must be able to reach it as for stat: EACCES
// when a directory above it is not searchable (lstat, sxn_query_link).
int lookup_nofollow(const cred::Credentials& who, const char* path, const Vnode*& found);
// readlink(2): the target of the link at `path`, at most `capacity` bytes, no
// terminator. EINVAL when it is not a link.
int readlink(const cred::Credentials& who, const char* path, char* out, size_t capacity, size_t& length);
// symlink(2): a link at `path` to `target`, owned by the caller. EEXIST when
// the name is taken, EPERM on a volume whose format has none.
int symlink(const cred::Credentials& who, const char* target, const char* path, Vnode*& created);

// Holders of a node: whoever keeps a Vnode pointer past the call that found
// it (an open handle, a file-backed section) retains it, and releases it when
// done. Unlink and rename keep a held file for its holders instead of freeing
// it; rmdir and unmount refuse a held node.
void retain(Vnode& node);
// One holder is gone. When it was the last one of an unlinked node, the file
// is freed (fs::Driver::release) and the node invalidated.
void release(Vnode& node);
// The last release of a volume's node calls its driver, which a read waiting
// for its disk without the kernel lock may be halfway through on another
// core (block::waiting_unlocked). Such a release keeps its reference and is
// put off; the kernel calls this where no storage code is halfway through
// anything, and the releases happen then.
void release_deferred();
bool is_held(const Vnode& node);
// Per-node VFS cache pins (slice 5.6b): keep a Vnode and its ancestor
// directories out of vfs::trim() while an operation holds an unretained
// pointer to it, without changing unlink/rmdir/unmount holder semantics.
void pin(Vnode& node);
void unpin(Vnode& node);
bool is_pinned(const Vnode& node);

class ScopedPin {
public:
    explicit ScopedPin(Vnode* node) : node_(node) {
        if (node_ != nullptr) {
            pin(*node_);
        }
    }
    ~ScopedPin() {
        if (node_ != nullptr) {
            unpin(*node_);
        }
    }
    ScopedPin(const ScopedPin&) = delete;
    ScopedPin& operator=(const ScopedPin&) = delete;

private:
    Vnode* node_;
};
// The absolute path a node has now, rebuilt from its parents, so it follows
// renames of the node and of the directories above it. False when it does not
// fit in `capacity` or the node is not in the tree.
bool path_of(const Vnode& node, char* out, size_t capacity);

// The path operations below return 0 or the sx_status of the failure.
//
// Removes a file's name. A file something still holds keeps its contents for
// those holders (Vnode::unlinked); on a volume whose driver cannot do that,
// EBUSY.
int unlink(const cred::Credentials& who, const char* path);
int rmdir(const cred::Credentials& who, const char* path);
// A size past max_file_size is EFBIG, before the driver is called.
int truncate(const cred::Credentials& who, const char* path, size_t size);
// An existing `new_path` is replaced in the same step: a file by a file, an
// empty directory by a directory (EISDIR, ENOTDIR, ENOTEMPTY otherwise). On a
// volume whose format cannot replace atomically, EEXIST. Across two volumes,
// EXDEV.
int rename(const cred::Credentials& who, const char* old_path, const char* new_path, bool replace = true);
// chmod: the owner or the system may set the permission bits (07777).
int chmod(const cred::Credentials& who, const char* path, uint16_t permissions);
// chown: only the system gives a file away. kKeepId leaves that id as it is.
constexpr uint32_t kKeepId = 0xffffffffu;
int chown(const cred::Credentials& who, const char* path, uint32_t uid, uint32_t gid);
// Both, on an open vnode rather than a path (fchmod).
int chmod_node(const cred::Credentials& who, Vnode& node, uint16_t permissions);
// A new modification time (seconds since 1970 UTC) on an open vnode, by its
// owner or the system (futimens, SetFileTime). EROFS on a read-only volume or
// one whose driver keeps none it can change.
int set_mtime(const cred::Credentials& who, Vnode& node, uint64_t mtime);
// Whether the node's owner and permission bits are its own: true on a volume
// whose driver stores them (SxFS) and in the in-memory tree, false where they
// are synthesized (FAT, which refuses chmod).
bool records_owners(const Vnode& node);
// What a read or a write did: `length` bytes moved, then `error`, 0 or the
// sx_status that stopped it. Reads and writes return it and leave
// last_error() alone. A read of 0 bytes with no error is the end of the
// file; a failure after some bytes moved keeps them in `length`.
struct Transfer {
    size_t length;
    int error;
};
Transfer read(Vnode& node, size_t offset, void* buffer, size_t count);
// A write that would end past max_file_size(node) is cut there, and one that
// starts at or past it writes nothing and fails with EFBIG.
Transfer write(Vnode& node, size_t offset, const void* buffer, size_t count, bool truncate);
// The largest size and position a file can reach: its volume driver's limit
// (fs::max_file_size), or INT64_MAX in memory and for a device, whose own
// capacity is checked where bytes are stored.
uint64_t max_file_size(const Vnode& node);
/* --- listings a driver makes (VFS-C slice 7) -------------------------------
 * Where a driver's read_directory puts the entries it lists, without
 * publishing them. Storage is the VFS's. */
class Listing {
public:
    Listing() : storage_(nullptr), capacity_(0) {}
    Listing(char* storage, size_t capacity) : storage_(storage), capacity_(capacity) {}
    // One entry; false, adding nothing, when it does not fit.
    bool add(const char* name, size_t length, NodeType type, uint64_t id);
    size_t count() const { return count_; }
    void clear() {
        used_ = 0;
        count_ = 0;
    }
    // The entry at `offset` (0 for the first), and `offset` moved past it.
    // False past the last.
    bool take(size_t& offset, const char*& name, NodeType& type, uint64_t& id) const;

private:
    char* storage_;
    size_t capacity_;
    size_t used_ = 0;
    size_t count_ = 0;
};

const Vnode* child_at(const Vnode& directory, size_t index);
size_t child_count(const Vnode& directory);

/* --- enumeration cursors (VFS-C slice 5) -------------------------------------
 * A position in a directory's listing, kept by whoever lists it (an open
 * directory handle) and known to the VFS while open, so that changes to the
 * directory move it instead of breaking it:
 *   - an entry removed, or moved to another directory, while a cursor is
 *     about to return it: the cursor moves on to the entry after it, so
 *     nothing is skipped (rm -r deletes what it just read);
 *   - an entry added: appended, and listed if the cursor has not reached the
 *     end;
 *   - an entry renamed inside the directory: it goes to the end, so it may
 *     be listed again under its new name.
 * Each step is O(1), where child_at walks from the start every time. The
 * directory must be held (vfs::retain) while the cursor is open. */
struct DirBatch;
struct DirCursor {
    Vnode* directory;
    // The slot of the next entry to look at; kCursorAtStart before the first
    // step, -1 at the end.
    int next;
    bool open;
    DirCursor* link; // the VFS's list of open cursors
    // A directory its driver lists (VFS-C slice 7): the entries of the tree
    // that are not the driver's own (a mount point) come first, through
    // `next`, then what the driver lists after the last name it gave
    // (`batch`, on the heap while the driver's part runs).
    bool from_driver;
    bool has_foreign;
    // The last entry came from the driver, or from the tree at slot `last`.
    bool last_from_driver;
    int last;
    // unread_entry: the next step gives the last entry again.
    bool replay;
    DirBatch* batch;
};
constexpr int kCursorAtStart = -2;
void open_cursor(DirCursor& cursor, Vnode& directory);
// Safe on a cursor never opened.
void close_cursor(DirCursor& cursor);
// The next entry, nullptr at the end (or when the directory could not be
// listed: last_error says so). An entry its driver listed without
// publishing it is looked up, and published, to be returned.
const Vnode* next_entry(DirCursor& cursor);
// The same with its result: 0 with `entry` and the name it has in the
// directory set, 0 with nullptr at the end, or the sx_status of a failure (a
// directory a driver could not list). A file with several names is listed
// once per name, each time as the same object.
int next_entry(DirCursor& cursor, const Vnode*& entry, const char*& name);
void rewind_cursor(DirCursor& cursor);

// An entry as a listing gives it, published or not (VFS-C slice 7). `name`
// lasts until the cursor's next step.
struct DirEntry {
    const char* name;
    NodeType type;
    // file_number of what it names (Linux's d_ino).
    uint64_t number;
    // The object, when the entry is published; nullptr when the driver
    // listed it without publishing it (look it up for more than this).
    const Vnode* node;
};
// The next entry without publishing it: 0 with `out.name` set, 0 with
// `out.name` nullptr at the end, or the sx_status of a failure. next_entry
// is this plus a lookup of what is not published.
int read_entry(DirCursor& cursor, DirEntry& out);
// Gives back the entry the last step returned, for a caller that could not
// take it (an undersized getdents64 buffer): the next step returns it again.
void unread_entry(DirCursor& cursor);

/* --- the bounded cache (VFS-C, docs/roadmaps/open/VFS_ROADMAP.md) ------------
 * Published entries are given back when slots run low: single entries a
 * driver's lookup can publish again (slice 7), then whole directories
 * published on demand. They leave the tree (the driver is told to forget
 * each one) and are published again on the next look. Nothing held goes,
 * and only at the entry of a system call, under the kernel lock. The rule that follows for all kernel code: a Vnode pointer
 * kept from one system call to the next must be retained. */
size_t free_slots();
// Gives back the least recently looked-into directories until `target_free`
// slots are free or nothing more can go. The slots given back.
size_t trim(size_t target_free);
// What a system call's entry calls: trims when free slots are below the
// low-water mark, and does not search again for a while after a trim that
// found too little.
void trim_if_low();

} // namespace vfs
