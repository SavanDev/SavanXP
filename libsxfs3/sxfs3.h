/*
 * sxfs3.h -- libsxfs3, the writer and reader of SxFS v3 volumes.
 *
 * The format is docs/fs/SXFS_V3_FORMAT.md, its structures
 * include/sxfs/sxfs3_format.h. This library formats a volume, opens one
 * (replaying its journal and finishing the deletions its orphan list left),
 * and changes it the way the format's write model says: every metadata block
 * a mutation touches goes through the journal in one transaction, file data
 * is written home before the transaction that makes it reachable commits,
 * and a block freed by a transaction is not handed out again until that
 * transaction is checkpointed.
 *
 * The host tools and the kernel's v3 driver (docs/fs/SXFS3_DRIVER.md) run
 * this same code. It allocates with malloc (the kernel maps it onto its
 * heap) and keeps a block cache whose budget the caller sets. Block I/O goes
 * through the callbacks of struct sxfs3_backend, so it runs over an image
 * file, a memory buffer, the power-cut recorder of the tests or the kernel's
 * block layer. It has no locking: one call at a time per volume.
 *
 * Paths are '/'-separated and relative to the root (a leading '/' is
 * accepted); every component is a valid v3 name. Symbolic links are stored
 * and read back but never followed: traversal belongs to the VFS.
 *
 * Every call that changes the volume is one transaction, unless a batch is
 * open (sxfs3_batch_begin), in which case mutations accumulate and commit
 * together, or earlier when the transaction grows large. A failed call
 * leaves the metadata as it was before it, with one exception the format
 * accepts: bytes already overwritten in place inside an existing file.
 */
#ifndef SXFS3_H
#define SXFS3_H

#include <stddef.h>
#include <stdint.h>

#include "sxfs/sxfs3_format.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SXFS3_OK = 0,
    SXFS3_ERR_IO = -1,        /* a backend callback failed */
    SXFS3_ERR_NO_SPACE = -2,  /* no free blocks, or a directory or xattr block is full */
    SXFS3_ERR_INVALID = -3,   /* a bad argument or path */
    SXFS3_ERR_EXISTS = -4,    /* the name is taken */
    SXFS3_ERR_NOT_FOUND = -5, /* a path component does not exist */
    SXFS3_ERR_NOT_DIR = -6,   /* a component that must be a directory is not */
    SXFS3_ERR_IS_DIR = -7,    /* a file operation on a directory */
    SXFS3_ERR_NOT_EMPTY = -8, /* rmdir or a rename over a directory with entries */
    SXFS3_ERR_TOO_LONG = -9,  /* a name or symbolic-link target past the format's limit */
    SXFS3_ERR_CORRUPT = -10,  /* a structure failed its checks; nothing was used */
    SXFS3_ERR_READ_ONLY = -11, /* opened read-only, or an unknown ro_compat feature */
    SXFS3_ERR_REFUSED = -12,  /* not a v3 volume this library may mount */
    SXFS3_ERR_NO_MEMORY = -13,
};

const char* sxfs3_strerror(int error);

/* Block I/O, in 4096-byte blocks. Each returns 0 on success. `flush` is an
 * ordering point: every write issued before it is durable before any write
 * issued after it. `now`, optional, gives the time stamped on inodes
 * (seconds since 1970 UTC and nanoseconds); without it every time is 0. */
struct sxfs3_backend {
    void* cookie;
    int (*read)(void* cookie, uint64_t block, uint32_t count, void* buffer);
    int (*write)(void* cookie, uint64_t block, uint32_t count, const void* buffer);
    int (*flush)(void* cookie);
    int64_t (*now)(void* cookie, uint32_t* nanoseconds);
};

struct sxfs3_mkfs_options {
    uint64_t total_blocks;   /* at least SXFS3_MIN_TOTAL_BLOCKS */
    uint32_t journal_blocks; /* 0 picks the default for the size */
    uint8_t uuid[16];
    uint8_t hash_seed[16];
    const char* label;       /* NULL for none; at most 63 bytes */
    uint32_t root_uid;
    uint32_t root_gid;
    uint16_t root_mode;      /* permission bits of the root; 0 means 0755 */
};

/* The journal sxfs3_mkfs gives a volume of `total_blocks` when the options
 * leave it 0. */
uint32_t sxfs3_default_journal_blocks(uint64_t total_blocks);

/* Writes a new, empty volume over the backend. It is not crash-safe and
 * needs none: until its last write (the primary superblock) the device holds
 * no volume. */
int sxfs3_mkfs(const struct sxfs3_backend* backend, const struct sxfs3_mkfs_options* options);

struct sxfs3_volume;

enum {
    SXFS3_OPEN_WRITE = 1u,
};

/* What sxfs3_open found. */
struct sxfs3_open_report {
    uint32_t replayed;        /* journal transactions replayed */
    uint32_t orphans_freed;   /* inodes on the orphan list, released (writable only) */
    int was_clean;            /* the superblock carried CLEAN */
};

/* Opens a volume: the superblock, the journal (replayed into the cache when
 * read-only, home and checkpointed when writable), the group descriptors and
 * their bitmaps. A writable open then releases every inode on the orphan
 * list and clears CLEAN until sxfs3_close. `report` may be NULL. */
int sxfs3_open(const struct sxfs3_backend* backend, unsigned flags, struct sxfs3_volume** out,
               struct sxfs3_open_report* report);

/* Commits what is pending, checkpoints, marks the volume CLEAN, writes both
 * backup superblocks (and group 1's GDT copy) and frees the volume, which is
 * freed even when an error is returned. */
int sxfs3_close(struct sxfs3_volume* volume);

/* Commits what is pending and checkpoints the journal. */
int sxfs3_sync(struct sxfs3_volume* volume);

/* Groups the following mutations into one transaction, committed by
 * sxfs3_batch_end or earlier when it grows large. Batches do not nest. */
int sxfs3_batch_begin(struct sxfs3_volume* volume);
int sxfs3_batch_end(struct sxfs3_volume* volume);

const struct sxfs3_superblock* sxfs3_superblock(const struct sxfs3_volume* volume);

/* Searches every group from its first block instead of from where the last
 * allocation ended, so recently freed blocks are the first candidates. For
 * tests: it makes the rule that a freed block waits for the checkpoint
 * (SXFS_V3_FORMAT.md, "Freed blocks") matter on every allocation. */
void sxfs3_set_first_fit(struct sxfs3_volume* volume, int first_fit);
uint64_t sxfs3_root(const struct sxfs3_volume* volume);

struct sxfs3_stat {
    uint64_t ino;
    uint32_t generation;
    uint16_t mode;
    uint16_t flags;
    uint32_t link_count;
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    uint64_t allocated_blocks;
    uint64_t parent;
    int64_t mtime, ctime, atime, btime;
    uint32_t mtime_ns, ctime_ns, atime_ns, btime_ns;
};

int sxfs3_lookup(struct sxfs3_volume* volume, const char* path, uint64_t* ino);
int sxfs3_stat(struct sxfs3_volume* volume, uint64_t ino, struct sxfs3_stat* out);

/* Creation. `mode` holds the permission bits (the type comes from the call).
 * The parent must exist; the name must not. `ino` may be NULL. */
int sxfs3_create(struct sxfs3_volume* volume, const char* path, uint16_t mode, uint32_t uid, uint32_t gid,
                 uint64_t* ino);
int sxfs3_mkdir(struct sxfs3_volume* volume, const char* path, uint16_t mode, uint32_t uid, uint32_t gid,
                uint64_t* ino);
int sxfs3_symlink(struct sxfs3_volume* volume, const char* path, const char* target, size_t target_length,
                  uint32_t uid, uint32_t gid, uint64_t* ino);
/* A new name for an existing file or symbolic link (not a directory). */
int sxfs3_link(struct sxfs3_volume* volume, const char* existing, const char* path);

/* Removes a name of a file or symbolic link; the inode goes with its last
 * name. A large inode is released through the orphan list over several
 * transactions, so a power cut finishes the deletion at the next open. */
int sxfs3_unlink(struct sxfs3_volume* volume, const char* path);
int sxfs3_rmdir(struct sxfs3_volume* volume, const char* path);
/* A file that loses its last name while `held` says something still has it
 * open is not freed: it goes on the orphan list with its contents, readable
 * and writable by inode number, until sxfs3_release. A power cut before that
 * leaves it to the next writable open, which frees every orphan. NULL (the
 * default) frees a file with its last name. Directories are always freed. */
void sxfs3_set_holder(struct sxfs3_volume* volume, int (*held)(void* cookie, uint64_t ino), void* cookie);
/* Frees an inode kept on the orphan list by the holder callback. */
int sxfs3_release(struct sxfs3_volume* volume, uint64_t ino);

/* What sxfs3_check found. A healthy volume has leaked, lost,
 * double_claimed, unreachable, bad and unreadable_dirs all 0; orphans are
 * files unlinked while held, or a release a power cut interrupted. */
struct sxfs3_check_report {
    uint64_t total_blocks;
    uint64_t sequence;
    uint64_t inodes;          /* allocated */
    uint64_t files;           /* regular files and symbolic links */
    uint64_t directories;
    uint64_t orphans;
    uint64_t names;           /* directory entries reachable from the root */
    uint64_t names_expected;  /* what the link counts say there should be */
    uint64_t unreachable;     /* names_expected - names, when positive */
    uint64_t used_blocks;     /* marked in the bitmaps */
    uint64_t claimed_blocks;  /* owned by the metadata or an inode */
    uint64_t leaked;          /* marked, owned by nothing */
    uint64_t lost;            /* owned, marked free */
    uint64_t double_claimed;  /* owned twice */
    uint64_t bad;             /* structures that failed their checks */
    uint64_t unreadable_dirs;
};

/* Checks a mounted volume through the cache, without writing: every
 * allocated inode's blocks against the bitmaps, the orphan list, and the
 * names reachable from the root against the link counts. Memory: a bit per
 * block, the directories waiting to be walked, and the cache's budget (it is
 * trimmed as the walk goes). Between operations only. */
int sxfs3_check(struct sxfs3_volume* volume, struct sxfs3_check_report* report);

/* How many clean blocks the cache keeps between operations; past it they
 * are dropped. The default suits the host; the kernel sets a smaller one.
 * An operation in progress can hold more: every block of its transaction. */
void sxfs3_set_cache_budget(struct sxfs3_volume* volume, size_t blocks);

/* Moves a name, atomically. An existing target is replaced if it is of the
 * same kind (a file or symbolic link by either, a directory only by an empty
 * directory). A directory cannot move inside itself. */
int sxfs3_rename(struct sxfs3_volume* volume, const char* from, const char* to);

/* File contents. Writes allocate what holes they fill, convert the unwritten
 * blocks they cover, and overwrite written blocks in place; reads return
 * zeros for holes and unwritten blocks and stop at the size. */
int sxfs3_write(struct sxfs3_volume* volume, uint64_t ino, uint64_t offset, const void* data, size_t length);
/* Truncates a regular file to zero and writes [data, data + length) in one
 * transaction whenever the freed blocks and new data fit in one step. Falls
 * back to committing the truncation first if free space requires reusing the
 * old blocks. */
int sxfs3_replace(struct sxfs3_volume* volume, uint64_t ino, const void* data, size_t length);
int sxfs3_read(struct sxfs3_volume* volume, uint64_t ino, uint64_t offset, void* data, size_t length,
               size_t* read);
/* Sets the size: shrinking frees the blocks past it, growing leaves a hole. */
int sxfs3_truncate(struct sxfs3_volume* volume, uint64_t ino, uint64_t size);
/* Allocates unwritten blocks under [offset, offset + length) where there are
 * holes, and extends the size to cover them. */
int sxfs3_fallocate(struct sxfs3_volume* volume, uint64_t ino, uint64_t offset, uint64_t length);
int sxfs3_readlink(struct sxfs3_volume* volume, uint64_t ino, char* target, size_t capacity, size_t* length);

enum {
    SXFS3_ATTR_MODE = 1u,  /* permission bits only; the type never changes */
    SXFS3_ATTR_UID = 2u,
    SXFS3_ATTR_GID = 4u,
    SXFS3_ATTR_MTIME = 8u,
    SXFS3_ATTR_ATIME = 16u,
};

struct sxfs3_attr {
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    int64_t mtime;
    uint32_t mtime_ns;
    int64_t atime;
    uint32_t atime_ns;
};

/* Changes the attributes `mask` names, and ctime. */
int sxfs3_set_attr(struct sxfs3_volume* volume, uint64_t ino, unsigned mask, const struct sxfs3_attr* attr);

/* Calls `visit` for every name in a directory, in the format's leaf order.
 * A nonzero return from `visit` stops the walk and is returned. */
typedef int (*sxfs3_readdir_fn)(void* cookie, const char* name, uint32_t name_length, uint64_t ino, uint8_t type);
int sxfs3_readdir(struct sxfs3_volume* volume, uint64_t dir, sxfs3_readdir_fn visit, void* cookie);
/* The same in (name hash, name bytes) order, starting after the name `after`
 * (NULL: from the first). A listing resumed at the last name it was given
 * sees every name that stayed in the directory exactly once, whatever was
 * inserted, deleted, split or indexed in between; a name added meanwhile is
 * listed when it sorts after the position. 0 at the end, visit's nonzero
 * return when it stopped the walk, or an error. */
int sxfs3_readdir_after(struct sxfs3_volume* volume, uint64_t dir, const char* after, uint32_t after_length,
                        sxfs3_readdir_fn visit, void* cookie);
/* One name in the directory `dir`, without walking a path: its inode and
 * type. SXFS3_ERR_NOT_FOUND when it is not there. */
int sxfs3_lookup_at(struct sxfs3_volume* volume, uint64_t dir, const char* name, uint32_t length, uint64_t* ino,
                    uint8_t* type);

/* Extended attributes, in the inode's one SX3X block. */
int sxfs3_xattr_set(struct sxfs3_volume* volume, uint64_t ino, uint8_t name_space, const char* name,
                    const void* value, size_t value_length);
int sxfs3_xattr_get(struct sxfs3_volume* volume, uint64_t ino, uint8_t name_space, const char* name,
                    void* value, size_t capacity, size_t* value_length);
int sxfs3_xattr_remove(struct sxfs3_volume* volume, uint64_t ino, uint8_t name_space, const char* name);

#ifdef __cplusplus
}
#endif

#endif /* SXFS3_H */
