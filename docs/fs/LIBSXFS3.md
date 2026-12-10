# libsxfs3 — the host writer of SxFS v3

> **Status: V3-B slice 1, host only.** `libsxfs3/` formats, opens, reads and
> changes v3 volumes ([`SXFS_V3_FORMAT.md`](SXFS_V3_FORMAT.md)) on the host.
> No tool uses it yet: `sxfs-cli` still speaks v2, and there is no kernel
> driver or migration. Those are the next slices of
> [`SXFS_ROADMAP.md`](../roadmaps/open/SXFS_ROADMAP.md#v3-b--implement-storage-and-complete-shared-contracts).

The API is `libsxfs3/sxfs3.h`. Block I/O goes through four callbacks (read,
write, flush, and an optional clock), so the same code runs over an image
file, a memory buffer, or the recorder the power-cut tests use. It mallocs
freely and keeps a block cache with no hard budget. The kernel driver will
share `include/sxfs/sxfs3_format.h`, not this library: its memory has to be
bounded per volume, as the format page's last table says.

## Transactions

Every call that changes the volume is one journal transaction. A transaction
is the set of metadata blocks touched since the last commit; data blocks
never enter it. Committing follows "Commit order" in the format page:

1. Seal every touched block: bitmaps first, so their group descriptors get
   the new free counts and bitmap checksums, then descriptors, inodes and
   headered blocks (each stamped with the transaction's sequence), and the
   superblock last. The superblock is in every transaction, so its
   `sequence` is always the last commit.
2. Write the descriptors and the payload to the ring. **Flush.**
3. Write the commit block. **Flush.**
4. Write the blocks home, at once.

File data is written home while the operation runs, so it is on the disk
before step 2's flush. A **checkpoint** (a flush, the journal superblock
pointing past everything committed, another flush) happens when the ring
lacks room for the next commit, at `sxfs3_sync` and at `sxfs3_close`.

**A freed block waits for the checkpoint.** `free_blocks` clears the bitmap
bit inside the transaction and also sets the block in a per-group *hold*
bitmap that the allocator skips. The hold is lifted only by the checkpoint
after the transaction that freed it. Without it, a block whose last journaled
copy is still in the ring could be handed out as data, and a replay after a
power cut would overwrite that data with the stale metadata. This is the
format's "Freed blocks" rule. The tests catch a writer that breaks it (see
below).

**Batches.** `sxfs3_batch_begin` makes the following calls share one
transaction, until `sxfs3_batch_end` or until it reaches a quarter of the
ring (at most 512 blocks).

**Multi-step operations.** A write or fallocate handles 2048 blocks per step,
and a truncate releases 256 extents per step. Between steps the metadata is
consistent, so the step commits there once the transaction has grown. A
truncate sets the new size in its first step, so every intermediate state is
a file of the final size with extents past it, which the format allows.

**Failure.** The first time an operation touches a cached block, the block is
copied. If the operation fails, every block it touched is restored, the
blocks it created leave the cache, and the blocks it freed are released from
the hold. The volume stays as it was before the call, except for file bytes
already overwritten in place, which the format does not make atomic. A
multi-step operation that fails rolls back only to its last step.

**Size.** A transaction never exceeds what one commit can carry: the ring
minus one block, and at most 4 × 507 blocks. That second limit is the C
validator's, not the format's: the validator replays at most four descriptors
per transaction. An operation that would exceed either limit fails with
`SXFS3_ERR_NO_SPACE` and is rolled back.

## Allocation

Blocks go to the inode's group first, or to the group of the file's last
extent, then to the following groups. A group whose `free_blocks` cannot
satisfy the request is skipped without reading its bitmap. Inside a group the
search starts where the last allocation in that group ended and wraps around
once. `sxfs3_set_first_fit` makes every search start at the group's first
block instead. That exists for the tests: with it, freshly freed blocks are
always the first candidates, so the hold rule is exercised on every
allocation.

New inodes go in the parent directory's group when it has a free slot, else
in any group with one. Only when no group has one is a new chunk allocated:
four aligned blocks, written as zero, entered in the group's chunk table. A
new table block is chained when the last one holds 253 entries. Chunks are
never given back, which the format allows. A reused slot gets its
`generation` incremented.

## Files

New files and short symbolic links are `INLINE`. The first write that ends
past 128 bytes moves the contents to a block in the same transaction.

**The extent tree is rebuilt, not edited.** An operation reads the whole tree
into a sorted list, changes the list, merges adjacent extents, and writes the
list back as a balanced tree, packing 169 extents per node and reusing the
tree's existing node blocks before allocating new ones. Simple and always
canonical, at the cost of rewriting every node of the tree on each change. A
file with tens of thousands of extents makes transactions of hundreds of
blocks, and on a small journal those fail with `SXFS3_ERR_NO_SPACE`. The
kernel driver has to edit trees in place. The tests bound this by building a
file of 900 extents (depth 2) and truncating it to depth 1.

Holes read as zeros. `sxfs3_fallocate` fills holes with unwritten extents,
and a write into one converts the part it covers. When a file grows past its
old end, the bytes of the old last block past that end are zeroed first, so
growing never exposes what was there. This happens on the growth, not on the
shrink, so a truncate that never commits destroys nothing.

## Directories

A directory starts with no blocks. Its first name gets one leaf. When that
leaf is full, logical block 0 becomes an index root over two new leaves,
split by hash. After that, an insertion tries every leaf whose index entry
covers the name's hash, and when none has room it splits the last of them.
The records, sorted by hash and name, are cut at the hash boundary nearest
the middle. Only when there is no boundary (one hash fills the whole leaf)
does the new entry carry `SXFS3_HASH_CONTINUES`.

A full root of depth 0 moves its entries into two index nodes and becomes
depth 1. A full node splits, and adds an entry to the root. When the depth-1
root is full too (about 250 000 leaves), the insertion fails with
`SXFS3_ERR_NO_SPACE`. Removing a name merges its record into the one before
it. Leaves are never merged and directories never shrink.

## Deleting and the orphan list

When an inode loses its last name and its tree fits in the inode (at most
five extents, or `INLINE`), it is freed in the same transaction. Otherwise
the transaction that removes the name puts the inode on the orphan list, with
`link_count` 0 and size 0. Its extents are released over as many further
transactions as they need, and the last of those frees the inode and takes it
off the list. A rename that replaces a file does the same with the replaced
file, after every other part of the rename, because the orphan path commits.

## Opening and closing

`sxfs3_open` checks the superblock (`sxfs3_superblock_class`), the journal
superblock, every group descriptor and its bitmap checksum. It then replays
the journal:

- **Read-only:** the replayed blocks go into the cache and are pinned there.
  Nothing is written to the device.
- **Writable:** the replayed blocks are written home and the journal is
  checkpointed. Every inode on the orphan list is then released, and `CLEAN`
  is cleared in a transaction of its own.

An unknown `ro_compat` feature refuses a writable open. Each metadata block
and inode is checked (kind, its own number, owner, checksum) the first time
it is used after being read. A block that fails is never used: the call
returns `SXFS3_ERR_CORRUPT`.

`sxfs3_close` commits, sets `CLEAN`, checkpoints, and writes both backup
superblocks and group 1's copy of the GDT. Backups are written there and by
`sxfs3_mkfs` only, never by a transaction, as the format says.

## What the tests check

`sxfs3-writer-test` (`tests/host/sxfs3_writer_test.c`, through
`tests/host/sxfs3_format_test.py --writer`):

- **Scenarios.** Each builds a volume with the library while a model tracks
  every path. The C validator (`tests/host/sxfs3_validator.c`) must say `ok`,
  with nothing orphaned, unreachable or leaked, and list exactly the model's
  tree, down to each file's contents checksum. The Python reader must then
  give the same report for the image. The scenarios cover:
  - every kind of inode;
  - a 900-extent tree;
  - a directory of 9000 names, whose index root grows to depth 1;
  - 600 names forged to share one hash (CRC32C is linear), which forces
    continued index entries;
  - spilling into group 1;
  - a full volume and the error paths;
  - offsets past 4 GiB. These are read back through the library only, since
    both readers would checksum gigabytes of zeros.
- **Power cuts.** A workload on a 64-block journal is recorded write by
  write. Every prefix of the recording must validate as exactly the state
  after some prefix of the commits. So must prefixes whose writes since the
  last flush landed in a random subset. At sampled cuts, the library must
  recover the image: a read-only open that writes nothing, then a writable
  open that leaves the same tree with no orphans.
- **The journal window.** On every write of every scenario, the test's
  device checks that no block is written outside the journal while a
  different copy of it is still in the ring.

Each of these breaks is caught by at least one check:

- the flush before the commit block left out;
- home writes moved before the commit;
- the checkpoint's first flush left out;
- the hold left out;
- replay not writing home;
- orphans not released at open;
- the orphan list left out;
- rollback left out;
- the tail zeroing left out;
- the continuation bit left out;
- the read-only check left out.

**Not covered yet:** the scale targets in "Limits" (a million inodes, 100 000
entries in one directory, a 64 GiB volume), and anything concurrent. The
library has no locking.
