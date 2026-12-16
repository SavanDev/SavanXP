# SxFS v3 on-disk format

> **Status: specified (V3-A), implemented (V3-B) and migrated to (V3-C).** The
> structures are in `include/sxfs/sxfs3_format.h`, and this text, a validator
> built on that header and an independent reader agree on 42 valid and
> invalid images ("Conformance"), which is V3-A's gate in
> [`SXFS_ROADMAP.md`](../roadmaps/open/SXFS_ROADMAP.md#v3-a--specify-the-stable-storage-contract).
> [`libsxfs3`](LIBSXFS3.md) formats and changes volumes, and both readers
> accept what it writes; `sxfs-cli` and the kernel's driver
> ([`SXFS3_DRIVER.md`](SXFS3_DRIVER.md)) run it, and images migrate to it
> ([`SXFS_MIGRATION.md`](SXFS_MIGRATION.md)). Until the first release that ships a v3
> writer, the baseline may still be corrected, in this page, the header,
> both readers, the fixtures and libsxfs3 together; after that, only through
> the feature classes. The decisions under "Decided" were taken on 2026-12-10.

v2 is a fixed geometry checked against compiled constants: one bit per
512-byte sector caps a volume at 1 GiB, and a 4096-entry inode table caps the
tree. The stock system image reached 3877 of those 4096 inodes on 2026-12-10,
so the inode ceiling is no longer theoretical. v3 replaces the fixed arrays
with structures the volume describes itself, sized by the formatter and grown
on demand. What v2 learned about ordering, recovery and the file contract
([`SXFS_JOURNAL.md`](SXFS_JOURNAL.md), [`SXFS_NAMESPACE.md`](SXFS_NAMESPACE.md),
[the file contract](../kernel/FILESYSTEMS.md#the-file-contract)) carries over;
the structures that carried it do not.

## Decided

| Question | Decision | Why |
| --- | --- | --- |
| Allocation unit | **4 KiB blocks**, recorded as `block_size` in the superblock; v3 accepts only 4096 | Matches the page size and the DMA transfers of AHCI and NVMe; one size means one set of tests. The field lets a later format admit others without a new superblock |
| Inodes | **Allocated dynamically in chunks** taken from free space (XFS-style); no table sized at format time | The current problem is exhaustion. Inodes run out only when the volume does |
| Write model | **In place, with an ordered metadata journal** (ext4-style). No copy-on-write, **no snapshots** | Continues v2's model and recovery rules. Snapshots were weighed and rejected for the core, as V3-A requires to be decided up front; a feature bit cannot retrofit them later |
| Byte order | Little-endian throughout | As v2 |
| Integrity | **CRC32C** on every metadata structure, with the block's own number and owner inside it | Detects torn, misdirected and stale writes. File data carries no checksum |
| Addresses and sizes | 64-bit block numbers, inode numbers, file sizes and timestamps | V3-A requires it; representable is not supported (see "Limits") |

Consequences accepted with the write model:

- An overwrite inside a file's current size stays in place and is not atomic,
  as in v2. The durable way to replace contents is still the
  temporary-file, `fsync`, rename protocol, which v3 keeps atomic.
- Directory blocks become journaled metadata. v2's rule 1 (a directory is
  copied on every change) exists only because v2 journals a fixed region; v3
  changes a directory block in place inside the transaction, so a mutation of
  a large directory costs one block, not the whole directory.

## Checksums

CRC32C is the Castagnoli CRC (polynomial `0x1EDC6F41`, reflected, as used by
iSCSI and ext4). `crc(seed, bytes)` continues a CRC: it inverts `seed`, runs
the bytes through the reflected polynomial `0x82F63B78`, and inverts the
result, so `crc(0, bytes)` is the standard CRC32C and
`crc(crc(0, a), b) == crc(0, a ++ b)`.

| Structure | Checksum |
| --- | --- |
| Volume seed | `crc(0, uuid)` |
| Superblock | `crc(0, superblock with checksum zeroed)` |
| Group descriptor *g* | `crc(crc(volume seed, g as u32 LE), descriptor with checksum zeroed)` |
| Group bitmap | `crc(volume seed, bitmap block)`, stored in its descriptor |
| Metadata block | `crc(volume seed, block with checksum zeroed)` |
| Inode | `crc(volume seed, record with checksum zeroed)` |
| Journal commit payload | `crc(volume seed, descriptor blocks then payload blocks, in log order)` |
| Directory hash | `crc(crc(0, hash_seed), name) & ~1` |

## Discovery and versions

The superblock starts at byte 0 of the volume with the same first 12 bytes as
v2: the magic `SXFS\0\0\0\0` and a 32-bit `version`, which is 3. A v2 reader
compares the version before anything else and refuses the volume; bytes 512
to 1023 are zero, so v2's secondary superblock at sector 1 never validates
either. That refusal is the old-tool behavior, and a fixture tests it against
the current v2 validator.

Features come in three 64-bit masks, as ext4's:

| Mask | A reader that does not know a bit set here |
| --- | --- |
| `compat` | ignores it, and may write |
| `ro_compat` | may mount read-only, never writable; host tools refuse to modify |
| `incompat` | refuses the volume |

The baseline v3 sets no feature bits: everything on this page is mandatory.
A feature is added with its consumer and its own section here, never by
reinterpreting a reserved field without a bit.

## Volume layout

```text
block 0                 primary superblock (first 512 bytes), rest zero
block 1 .. g            group descriptor table (g = gdt_blocks)
block g+1 .. g+j        journal (j = journal_blocks)
...                     groups' bitmaps, inode chunks, chunk tables,
                        extent nodes, directory and file blocks
group 1, its block 0    backup superblock, then a backup of the GDT
last block              backup superblock
```

The volume is divided into **groups** of `blocks_per_group` blocks (32768,
128 MiB: what one 4 KiB bitmap block covers). The last group may be shorter.
Group 0 starts at block 0, so the superblock, the GDT and the journal sit in
it and are marked in its bitmap.

Backups are written by the formatter, at a clean unmount and by repair; a
transaction does not update them. A mount that finds the primary invalid
reports it and may mount from a backup read-only.

### Superblock

512 bytes at byte 0 of block 0. The checksum covers the 512 bytes with
`checksum` zeroed.

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `magic[8]` | `SXFS\0\0\0\0` |
| 8 | `u32 version` | 3 |
| 12 | `u32 checksum` | CRC32C |
| 16 | `u64 compat` | |
| 24 | `u64 ro_compat` | |
| 32 | `u64 incompat` | |
| 40 | `u32 block_size` | 4096 |
| 44 | `u32 blocks_per_group` | 32768 |
| 48 | `u64 total_blocks` | |
| 56 | `u64 free_blocks` | summary; advisory, recomputed by check and repair |
| 64 | `u32 group_count` | `ceil(total_blocks / blocks_per_group)` |
| 68 | `u32 gdt_blocks` | |
| 72 | `u64 gdt_block` | 1 |
| 80 | `u64 journal_block` | |
| 88 | `u32 journal_blocks` | |
| 92 | `u32 flags` | `CLEAN` (1), `ERRORS` (2) |
| 96 | `u64 root_ino` | |
| 104 | `u64 orphan_head` | first inode of the orphan list, 0 if empty |
| 112 | `u64 sequence` | last committed transaction |
| 120 | `u8 uuid[16]` | volume identity |
| 136 | `u8 hash_seed[16]` | directory hash seed |
| 152 | `char label[64]` | UTF-8, NUL-padded; the volume label v2 lacks |
| 216 | `u64 created`, `u64 last_mount`, `u64 last_write` | seconds since 1970 UTC |
| 240 | `u32 inode_size` | 256 |
| 244 | `u32 chunk_inodes` | 64 |
| 248 | `u32 max_name` | 255 |
| 252 | `u32 error_policy` | see "Corruption response" |
| 256 | `u64 used_inodes` | summary; advisory |
| 264 | `u64 backup_superblock[2]` | block numbers of the two backups |
| 280 | reserved | zero |

The superblock is metadata like any other: a change to `root_ino`,
`orphan_head` or the summaries goes through the journal with block 0.

### Group descriptors

64 bytes each, packed in the GDT; one 4 KiB block holds 64 of them.

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `u64 block_bitmap` | the group's bitmap block |
| 8 | `u64 chunk_table` | first block of the group's chunk table, 0 if none |
| 16 | `u32 free_blocks` | |
| 20 | `u32 free_inodes` | free slots in the group's chunks |
| 24 | `u32 chunk_count` | |
| 28 | `u32 largest_free_run` | allocation hint, may be stale low, never high |
| 32 | `u32 flags` | reserved, zero |
| 36 | `u32 bitmap_checksum` | CRC32C of the bitmap block |
| 40 | reserved | zero |
| 60 | `u32 checksum` | CRC32C of the descriptor with this field zeroed (see "Checksums") |

Every group's bitmap is written by the formatter; there is no uninitialised
group. Bit *i* of a group's bitmap is the group's block *i*; in a short last
group the bits past its end are set. `free_blocks` is the count of clear bits.

The free-space summaries are what let an allocation pick a group without
scanning bitmaps: new inodes go to their parent directory's group when it has
room, a file's blocks to its inode's group, and a group is skipped when its
`free_blocks` or `largest_free_run` cannot satisfy the request. Within a
group, the search is over one 4 KiB bitmap.

## Metadata blocks

Every metadata block except the superblock, the GDT, bitmaps and inode chunks
begins with a 32-byte header:

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `u32 magic` | the block's kind (below) |
| 4 | `u32 checksum` | CRC32C of the whole block with this field zeroed (see "Checksums") |
| 8 | `u64 block` | the block's own number |
| 16 | `u64 sequence` | the transaction that last wrote it |
| 24 | `u64 owner` | the inode it belongs to, 0 for volume metadata |

Kinds: `SX3C` chunk table, `SX3E` extent node, `SX3D` directory leaf, `SX3I`
directory index, `SX3X` extended attributes, `SX3J`/`SX3T`/`SX3K` journal
superblock, descriptor and commit.

The **volume seed** is the CRC32C of `uuid`, so a block copied from another
volume never validates. A block whose `block` field is not its location was
written to the wrong place; one whose `owner` is not the inode reaching it is
cross-linked. Both are corruption, reported, never followed.

The superblock and each group descriptor carry their own checksums. Bitmaps
are bare bits (their checksum is in the group descriptor), and inode chunks
are bare inodes (each inode carries its own checksum and number),
because neither has 32 bytes to spare in a power-of-two layout.

## Inodes

### Numbering and chunks

Inodes live in **chunks** of 64 inodes of 256 bytes: 16 KiB, four blocks,
aligned to a multiple of four blocks. An inode number is its location:

```text
ino = (chunk_first_block / 4) * 64 + slot        slot in [0, 64)
```

so finding an inode needs no table and no index. Inode 0 does not exist
(block 0 is never a chunk). The root is the first inode of the first chunk the
formatter allocates in group 0.

Each group lists its chunks in a **chunk table**: a chain of `SX3C` blocks,
each holding after its header a `u64 next` block (0 at the end), a
`u32 count` and `u32 reserved`, then up to 253 entries of 16 bytes:

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `u32 first_block` | the chunk's first block, relative to the group |
| 4 | `u32 reserved` | zero |
| 8 | `u64 free_mask` | bit *s* set means slot *s* is free |

**Growth:** an inode is allocated from a group with free slots, preferring the
parent's. When no group has one, a new chunk is allocated from free space
(four aligned blocks) in the preferred group, entered in its chunk table and
its 64 slots written as free. Inodes run out only when no group has four
aligned free blocks. **Shrink:** a chunk whose 64 slots are free may be given
back by the driver; the format allows it and does not require it.

### The inode record

256 bytes. The checksum covers the record with `checksum` zeroed (see
"Checksums").

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `u32 checksum` | CRC32C |
| 4 | `u16 mode` | type bits and permission bits, POSIX-style |
| 6 | `u16 flags` | `INLINE` (1), `INDEXED` (2), see below |
| 8 | `u64 ino` | its own number; a record whose number is not its slot is invalid |
| 16 | `u32 generation` | bumped each time the slot is reused |
| 20 | `u32 link_count` | names that refer to it; 0 while on the orphan list |
| 24 | `u32 uid`, `u32 gid` | |
| 32 | `u64 size` | bytes |
| 40 | `u64 allocated_blocks` | data, extent nodes and xattr block |
| 48 | `s64 mtime`, `u32 mtime_ns`, `u32 ctime_ns` | |
| 64 | `s64 ctime` | |
| 72 | `s64 atime`, `u32 atime_ns`, `u32 btime_ns` | |
| 88 | `s64 btime` | creation |
| 96 | `u64 parent` | see below |
| 104 | `u64 xattr_block` | 0 if none |
| 112 | reserved | zero |
| 128 | `u8 data[128]` | extent tree root, or inline contents (`INLINE`) |

A free slot is all zeroes apart from `generation`, which survives so a reused
slot never repeats an (`ino`, `generation`) pair. That pair is the persistent
identity [VFS-B](../roadmaps/open/VFS_ROADMAP.md#vfs-b--identity-references-and-safe-reclamation)
asks for; it is independent of names.

Types: regular file, directory and symbolic link. A type outside these is
invalid in the baseline; device nodes, sockets and FIFOs need a feature bit.

**`parent`:** for a directory, the directory that contains it; this is how
`..` resolves, and directories store no `.` or `..` entries. For a file it is
the directory of its first link, a hint repair uses to rescue it. While
`link_count` is 0 it is instead the next inode on the orphan list.

**Times:** `mtime` changes with contents, `ctime` with contents or metadata,
`atime` only where a mount asks for it (the default writes none), `btime` at
creation. Nanoseconds are zero where the clock has no finer resolution. This
is the complete timestamp contract V3-A asks for; v2's whole-second `mtime`
maps to `mtime`, `ctime` and `btime` with zero nanoseconds.

### Links and the orphan list

Hard links are entries in different directories naming one inode, counted by
`link_count`. A directory has exactly one name, so its `link_count` is 1.

An inode whose last name is removed while something still holds it, or whose
deletion was interrupted, is put on the **orphan list**: `link_count` 0, linked
from `orphan_head` through `parent`, in the transaction that removes the name.
The final release frees it and unlinks it from the list in one transaction; a
mount after a power cut frees every inode on the list. This replaces v2's scan
for doomed inodes with a walk of exactly the pending ones.

Symbolic links store their target, up to 4095 bytes, inline in `data` when it
fits in 128 bytes and in data blocks otherwise. Traversal is the VFS's
([VFS-C](../roadmaps/open/VFS_ROADMAP.md#vfs-c--component-resolution-and-bounded-directory-caches)).

## File contents

### Extent tree

Without `INLINE`, `data` holds the root of an extent tree: an 8-byte tree
header and five 24-byte entries. An `SX3E` node holds, after its block header,
the same 8-byte tree header and up to 169 entries.

Tree header: `u16 magic` (`0x3358`), `u16 count`, `u16 capacity`, `u16 depth`.
Depth 0 means the entries are leaves. Depth is at most 4.

| Leaf entry | | Index entry | |
| --- | --- | --- | --- |
| `u64 logical` | first file block | `u64 logical` | first file block the child covers |
| `u64 physical` | first volume block | `u64 child` | the child node's block |
| `u32 length` | blocks, at least 1 | `u64 reserved` | zero |
| `u32 flags` | `UNWRITTEN` (1) | | |

Entries in a node are sorted by `logical` and do not overlap. A node's `owner`
is the inode. Five root entries cover most files without any node; with four
levels a file can hold more extents than any supported size needs.

**Holes:** a file block no extent covers reads as zeros and occupies nothing.
**Preallocation:** an `UNWRITTEN` extent owns its blocks and reads as zeros
until written; a write converts the part it covers. Neither requires writing
the bytes in between, which is the sparse-storage contract V3-A asks for.

### Inline contents

With `INLINE`, the first `size` bytes of `data` are the file's contents (up to
128 bytes) and the file owns no blocks. Used for short symbolic links and
small files. Growing past 128 bytes moves the contents to an extent in the
same transaction and clears the flag.

## Directories

A directory's contents are blocks reached through its extent tree, like a
file's, but they are metadata: written through the journal and checksummed.

### Leaf blocks

An `SX3D` block holds, after its header, variable-length records:

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `u64 ino` | 0 marks a free record |
| 8 | `u16 record_length` | bytes to the next record, a multiple of 8 |
| 10 | `u8 name_length` | 1 to 255 |
| 11 | `u8 type` | the inode's type, so a listing needs no inode reads |
| 12 | `name[name_length]` | no NUL, padded with zeros to the record length |

The records cover the block exactly; the last one runs to its end. Deleting a
record merges it into the one before it. Names are bytes compared exactly, as
v2's; they may not contain `/` or NUL, and `.` and `..` are not names.

### The index

A directory of one block is a single leaf. When it needs a second block it
becomes **indexed** (`INDEXED` in its inode): logical block 0 becomes an
`SX3I` root, and the leaves are spread by name hash.

```text
hash(name) = crc(crc(0, hash_seed), name) & ~1
```

An `SX3I` block holds, after its header, `u16 count`, `u16 capacity`,
`u8 depth`, three reserved bytes, then 8-byte entries `u32 hash`,
`u32 logical_block`, sorted by hash: entry *i* covers hashes from its `hash`
up to the next entry's; entry 0's hash is 0. At depth 0 the entries point at
leaves, at depth 1 at index nodes of depth 0. Depth is at most 1, which
already addresses about 250 000 leaves.

A full leaf splits: its records are ordered by hash, the upper half moves to a
new leaf, and an entry for the first moved hash is added. Names with equal
hashes are never separated across a split; the hash's low bit, cleared in the
computed value, is set in an index entry whose range continues one that ends
on the same hash, so a lookup knows to read the next leaf as well.

Lookup reads at most three blocks (root, node, leaf), whatever the size of the
directory. Enumeration order and resume positions belong to the
implementation, not the format. libsxfs3 lists in (name hash, name bytes)
order and resumes after a name (`sxfs3_readdir_after`): a leaf split, the
conversion to an index or a delete never reorders the names that stay, so a
listing resumed at the last name it gave sees each of them once, and the
kernel's driver lists a directory without publishing it
([VFS-C slice 7](../roadmaps/open/VFS_ROADMAP.md#vfs-c--component-resolution-and-bounded-directory-caches)).
Each resumed step reads the leaves of one hash group (a leaf and the ones
continuing its last hash) and sorts their names.

## Extended attributes

`xattr_block` points at one `SX3X` block: after its header, `u32 count`,
`u32 used`, then entries of `u8 namespace`, `u8 name_length`,
`u16 value_length`, the name and the value, each entry padded to 4 bytes.
Namespaces: 1 `user`, 2 `system` (ACLs, when they exist), 3 `win32`
(attributes and security a Win32 profile records). One block per inode is the
baseline; larger attribute sets need a feature. The format defines the
container so metadata has a place; what each subsystem stores in it is
decided with its consumer.

## Journal

The journal is a ring of `journal_blocks` blocks at `journal_block`. Unlike
v2's, which mirrors a fixed metadata region slot by slot, it logs blocks by
address, because v3's metadata lives anywhere.

```text
journal block 0          SX3J journal superblock
journal block 1 ...      transactions, wrapping around
```

The **journal superblock** holds, after its header, `u64 first_sequence` (the
oldest transaction still needed), `u32 first_block` (where it starts) and
`u32 blocks`.

A **transaction** is:

1. one or more `SX3T` descriptor blocks: after the header, `u32 count`,
   `u32 reserved`, then `count` home block numbers (`u64`), up to 507 per
   descriptor;
2. the new contents of those blocks, in descriptor order;
3. an `SX3K` commit block: after the header, `u64 sequence`, `u64 time` and
   `u32 checksum`, the CRC32C of the descriptors and payload.

Every journal block's header carries the transaction's sequence. A
transaction is committed when its commit block is valid and its sequence and
checksum match.

### Commit order

1. File data the transaction makes reachable is written home, and the
   descriptors and payload are written to the journal. **Ordering point.**
2. The commit block. **Ordering point.**
3. The home blocks, whenever convenient.
4. **Checkpoint**, when journal space is needed or at `sync`: home blocks are
   flushed, then the journal superblock advances `first_sequence` past the
   transactions now home. **Ordering point.**

Two ordering points per commit instead of v2's four. A driver may group
several mutations into one transaction; as in v2, the call returns once the
commit is queued, and a power cut keeps a prefix of the commits in order.

### Replay

From `first_sequence` at `first_block`, each transaction whose commit is valid
is replayed by writing its payload home, in order; the first invalid or
out-of-sequence transaction ends the log. Replaying twice is harmless. As in
v2, the replay is done in memory by a probe, persisted only by a writable
mount, and metadata is validated after it.

### Freed blocks

A block freed in a transaction is not allocated again until that transaction
is checkpointed. This is v2's rule 2 carried over, and it is why the journal
needs no revoke records: a replay can never overwrite a block that a later
transaction gave to someone else.

## What a reader checks

These are the rules a validator applies, in the order that decides how a
volume is classified. Every reader of the format applies the same ones; the
fixtures in "Conformance" pin them.

**Refused** (nothing is mounted) when any of these fails:

1. The primary superblock: magic, `version` 3, checksum; `block_size`,
   `blocks_per_group`, `inode_size`, `chunk_inodes` and `max_name` at their one
   value; `error_policy` at most 2; no unknown `flags` bit; `total_blocks` from
   4096 to 2^48, and the volume at least that long; `group_count` and
   `gdt_blocks` derived from it; `gdt_block` 1; at least 64 journal blocks,
   after the GDT and inside group 0; `root_ino` not 0; both backup locations
   where "Volume layout" puts them; no unknown `incompat` bit.
2. The journal superblock: its header, `blocks` equal to `journal_blocks`,
   `first_block` from 1 to `blocks - 1`. The journal is then replayed and rule
   1 is applied again to the superblock that results.
3. Every group descriptor: checksum, `flags` and reserved bytes zero, bitmap
   and chunk table inside the group, `free_blocks` at most the group's size,
   `largest_free_run` at most `free_blocks`, `free_inodes` at most
   `chunk_count × 64`; and its bitmap's checksum.

An unknown `ro_compat` bit on a superblock that passes makes the volume
**read-only**. Otherwise, it is **corrupt** when any of these fails:

- Each backup superblock passes rule 1 and carries the primary's `uuid`.
- **Ownership:** every block belongs to exactly one structure, and is marked
  in its bitmap: the superblock, the GDT, the journal, each bitmap, the
  backups (group 1's with its GDT copy), chunk tables, chunks, extent nodes,
  extents written or unwritten, and xattr blocks.
- **Chunk tables:** header, `count` at most 253, reserved fields zero, a chain
  that ends; entries aligned to four blocks inside their group. A slot marked
  free is zero apart from `generation`; one marked used holds an inode that is
  valid by itself (below). Chunks and free slots add up to the descriptor's
  `chunk_count` and `free_inodes`.
- **An inode by itself:** checksum; `ino` equal to its slot; a known type and
  known `flags`; every nanosecond field below 10^9; reserved bytes zero. A
  directory is not `INLINE`, has a size that is a multiple of 4096 and
  `link_count` 0 or 1. `INDEXED` is only for directories. A symbolic link is 1
  to 4095 bytes. `INLINE` contents fit in 128 bytes and the rest of `data` is
  zero.
- **Extent trees:** each header has the magic, its capacity (5 in the inode,
  169 in a node), `count` within it and depth at most 4. A leaf is at least
  one block long, has known flags and lies inside the volume, past block 0.
  An index node has at least one entry, in strictly increasing order; each
  child is a valid node of the same inode, one level lower, whose extents fall
  between its entry and the next. All leaves of a tree are in order without
  overlap. `allocated_blocks` is the leaves' length plus the nodes plus the
  xattr block.
- **xattr blocks:** header; `used` a multiple of 4 within the area; entries with
  namespace 1 to 3 and a name of at least one byte, inside `used`, as many as
  `count`; the bytes past `used` zero.
- **The orphan list:** every inode on it is allocated and has `link_count` 0,
  without a cycle; an allocated inode with `link_count` 0 is on it.
- **The root** is a directory whose `parent` is itself.
- **Directories:** a reachable one has `link_count` 1. Its extents cover
  blocks 0 to `size / 4096` without a hole or an unwritten extent. Without an
  index it has at most one block; with one, at least two, a valid root at
  block 0 (count at least 1, capacity 507, depth at most 1, reserved zero,
  entry 0 at hash 0, hashes ascending and equal only with the continuation
  bit), and every other block is reached by exactly one entry. Each leaf has
  its header and records that cover it exactly from byte 32: lengths that are
  multiples of 8 and hold the name, zero padding, valid names, types 1 to 3.
  Every name hashes into the range of each index entry that led to its leaf,
  names an allocated inode with `link_count` above 0 and carries that inode's
  type. A directory has one name and its `parent` is the directory naming it.
  No name appears twice in one directory.
- A reachable file or symbolic link has as many names as `link_count`.
- **Bitmaps:** the bits past a short last group are set; `free_blocks` is the
  number of clear bits; `largest_free_run` is not larger than the longest run
  of clear bits.

Two findings are reported without making the volume corrupt, as v2 tolerates
them at mount: an **unreachable** inode (allocated, `link_count` above 0, no
name) and a **leaked** block (marked, owned by nothing). Repair reclaims both.

**Replay rules.** A transaction is read from `first_block` with the expected
sequence: a descriptor is a valid `SX3T` block at its own position with that
sequence, 1 to 507 tags, each inside the volume and outside the journal; its
payload follows; then another descriptor of the same transaction or the
commit, a valid `SX3K` block with the same sequence in its header and its
`sequence` field and the payload checksum. Positions wrap from the last
journal block to 1. The first transaction that fails any of these ends the
log, and nothing of it is replayed.

## Conformance

`tests/host/sxfs3_fixture_test.c` builds images that use every structure
above (two groups, chunks, a tree with a node, holes, unwritten and inline
contents, symbolic links up to 4095 bytes, a 255-byte name, hard links, an
indexed directory, an xattr block, an orphan, a pending and a torn journal)
and images each broken in one way, and checks them with a validator built on
`include/sxfs/sxfs3_format.h`. `tests/host/sxfs3_reader.py` is a second reader
written from this page alone. The `sxfs3-format-test` CTest runs both over
every image: they must give the verdict the fixture expects, and for every
mountable image the same report, down to each file's contents checksum. The
`sxfs3-writer-test` CTest does the same for the images libsxfs3 writes,
including every prefix of a recorded workload cut by a power failure
([`LIBSXFS3.md`](LIBSXFS3.md), "What the tests check"). A change to the
format changes this page, the header, both readers, the fixtures and
libsxfs3 together.

## Corruption response

A metadata block or inode that fails its checksum, identity or bounds checks is
never used. The mount sets `ERRORS` in the superblock and acts on
`error_policy`: 0 makes the volume read-only (the default), 1 refuses the
operation and continues, 2 stops the system. Detection is not repair:
`fscheck` reports, and repair stays an offline host operation on a copy, as in
v2 ([`SXFS_CHECK.md`](SXFS_CHECK.md)).

## Limits

| | Representable | Proposed V3-B test target |
| --- | --- | --- |
| Volume | 2^64 blocks of 4 KiB | 64 GiB (sparse image on the host), 2 TiB claimed only after V3-D |
| File | 2^64 bytes | 8 GiB sparse, plus one written past 4 GiB |
| Inodes | until space runs out | 1 000 000 in one volume |
| One directory | until space runs out | 100 000 entries |
| Name / symbolic-link target | 255 / 4095 bytes | both at their maximum |
| Smallest volume | 16 MiB | the formatter refuses below it |

Representable is not supported. The right column is what V3-B's tests pin
before the roadmap claims anything; V3-D sets the supported figures.

## What the rest of the system has to provide

The format must not outgrow what the VFS can mount. These are the dependencies
it creates, each owned by the VFS roadmap:

| v3 needs | Today | Owner |
| --- | --- | --- |
| Offsets and sizes past 4 GiB through seek, stat and the syscalls | the seek position and transfer counts return through `int`, the stat ABI is 32-bit | [VFS-A step 2](../roadmaps/open/VFS_ROADMAP.md#vfs-a--common-io-results-and-the-native-file-surface) |
| An identity of (`ino`, `generation`), and several names per file | a vnode has one name and parent | [VFS-B](../roadmaps/open/VFS_ROADMAP.md#vfs-b--identity-references-and-safe-reclamation) |
| Looking up one name in a directory too large to publish | done: a lookup publishes that name only, a listing publishes nothing (`fs::Driver::lookup`, `read_directory`) | [VFS-C slice 7](../roadmaps/open/VFS_ROADMAP.md#vfs-c--component-resolution-and-bounded-directory-caches) |
| Symbolic-link traversal | none | VFS-C |
| Per-volume memory bounded independently of the inode count | v2 reserves about 3.7 MiB per volume statically, `kMaxVolumes` 3 | the v3 driver itself: inode and block caches with explicit budgets |

## Not in the core

Copy-on-write, snapshots, data checksums, compression, encryption, quotas,
named streams, reflinks and atomic overwrites inside a file. Any of them comes
later only through the feature classes above and with a named consumer;
snapshots are excluded by the write model, not merely deferred.
