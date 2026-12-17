# The SxFS v3 driver in the kernel

> **Status: V3-B and V3-C.** `kernel/sxfs3.cpp` mounts v3 volumes
> ([`SXFS_V3_FORMAT.md`](SXFS_V3_FORMAT.md)) read-only and writable, as the
> root or at `/mnt/<name>`. New disk images are v3, and existing ones move to
> it with `./build.sh migrate-disk` ([`SXFS_MIGRATION.md`](SXFS_MIGRATION.md)).

## One implementation of the format

The driver does not implement v3 a second time. It compiles libsxfs3
(`libsxfs3/sxfs3.c`, [`LIBSXFS3.md`](LIBSXFS3.md)), the library the host
tools and tests run, freestanding into the kernel, the way the FAT driver
compiles FatFs:

- `kernel/sxfs3/stdlib.h` and `string.h` stand in for the C library.
  `malloc`, `calloc`, `realloc`, `free` and `qsort` become
  `sxfs3_kernel_*` functions in `kernel/sxfs3.cpp`, over `heap::`, so no other
  C code linked into the kernel picks up a `malloc`.
- `savanxp_sxfs3_objects` in `CMakeLists.txt` builds the library with the
  same freestanding flags as FatFs and links it into the kernel.

So every transaction, the journal and its ordering points, replay, the hold
on freed blocks, rollback, the orphan list and directory splits are the code
`sxfs3-writer-test` already cuts at every write. What this file adds is the
mapping onto `fs::Driver`.

**Why.** A second implementation would need its own power-cut tests to be
believed, and the two would drift. The library was written behind a block
callback interface for exactly this; the cost is that its memory comes from
the kernel heap, bounded below.

## The mapping

| `fs::Driver` | What it does |
| --- | --- |
| `probe` | sector 0 is a v3 superblock (the magic v2 shares, then version 3: `sxfs3::is_superblock`); `sxfs3_open` read-only, which replays a pending journal into the cache only, so probe writes nothing |
| `attach` | unless read-only, closes that handle and opens writable: the journal replayed home, orphans freed, CLEAN cleared. A volume that refuses (an unknown `ro_compat` feature, a device error) stays read-only. Publishes the mount point |
| `lookup` | `sxfs3_lookup_at` of one name in the directory (root, index node, leaf: three blocks at most), then that entry alone published with its inode's owner, mode, size and mtime (`vfs::install_volume_entry`). No `populate`: a directory is never published whole ([VFS-C slice 7](../roadmaps/open/VFS_ROADMAP.md#vfs-c--component-resolution-and-bounded-directory-caches)) |
| `read_directory` | `sxfs3_readdir_after`: the names after the last one listed, in (name hash, name) order, into the VFS's listing; nothing is published and no inode is read |
| `file_id` | the inode number with the volume above bit 48: Linux's `st_ino` and `d_ino` |
| `read`, `write`, `truncate` | by inode number. A write goes in 256 KiB pieces, so a full volume keeps what fit |
| `unlink`, `rename` | by the path the record keeps. A held file is kept (below) |
| `create_file`, `create_directory` | the owner and mode the VFS gives; a name the tree has no room for is taken off the disk again |
| `set_ownership` | `sxfs3_set_attr`; the type never changes |
| `sync`, `sync_deferred` | `sxfs3_sync` (commit and checkpoint), then `block::sync` or `block::flush` |
| `stats` | the superblock's counts; `file_count` is inodes in use, directories included |
| `unmount` | `sxfs3_close`: commit, CLEAN, checkpoint, backup superblocks |

The backend maps the library's 4 KiB blocks onto 512-byte sectors:
`write` is `block::write_cached`, `flush` is `block::flush` (an ordering
point that does not wait, which is all the library's commit order needs),
`read` is `block::read`, and the clock is the RTC.

`max_file_size` is 16 TiB: far inside what the format and the library's
arithmetic represent, and past anything the tests write (one byte past
5 GiB in QEMU, 8 GiB fallocated on the host).

**Held files.** An unlink or a rename over a file something still holds
sets the volume's `keep_ino` for that one call. The library's holder callback
(`sxfs3_set_holder`) answers yes for it, so the inode goes on the orphan list
with its contents instead of being freed; the VFS keeps reading and writing it
by inode number, and `release` calls `sxfs3_release`. A power cut before that
leaves it on the orphan list, and the next writable open frees it.

**Hard links** are one object in the VFS. `lookup` publishes the first
name of an inode it is asked for as a file, and a later name of an inode
already published as a VFS link to it (`vfs::install_volume_link`), so a
write through one name is seen through the others. Unlinking one name of a file that keeps
others is `unlink_name`, which removes that name from the directory; the
library drops the link count. A file's record no longer trusts its stored
path: `unlink` asks the VFS for the name the file has now (`vfs::path_of`),
and `rename` finds what it replaced by inode, keeping it when it still has a
name elsewhere.

**FSCHECK on a v3 root** (`fscheck`, the core smoke) runs `sxfs3_check`
through `sxfs3::check` and fills the same report: block counts in sectors,
reachable names against link counts as `orphan_inodes`, structures that
failed their checks as `bad_dir_entries`. A hard link is not a finding.

**Clean.** `sync` (what the power button and `sync()` reach) commits,
checkpoints and marks the superblock CLEAN; the next change clears it in its
own transaction. A shutdown therefore leaves a v3 root clean with nothing to
replay, as `power-smoke` checks.

**Symbolic links** are published by `lookup` as VFS links
(`vfs::install_volume_symlink`) sized as their target, which `read_link`
reads from the inode (`sxfs3_readlink`) each time it is asked; nothing is
cached. `create_symlink` makes one with `sxfs3_symlink`, owned by the caller.
Unlinking and renaming a link go through `unlink` and `rename` like a file's.
A second hard name of a link is not aliased the way a file's is: each name
is published as a link of its own with the same target. How the VFS follows
them is [FILESYSTEMS.md](../kernel/FILESYSTEMS.md#symbolic-links).

**Locking.** The library has none and needs none: it runs under the kernel
lock, and a read that waits for its disk outside the lock owns storage until
it ends ([`BLOCK_WRITEBACK.md`](../kernel/BLOCK_WRITEBACK.md)), so no second
call can enter it halfway. A `busy` flag per volume logs it if that ever
stops being true.

## Memory

Each volume's cache keeps at most 1024 clean metadata blocks (4 MiB) between
operations (`sxfs3_set_cache_budget`); an operation can hold more while it
runs, up to its transaction (at most about 2000 blocks, and their undo
copies). The group bitmaps stay pinned: one 4 KiB block per 128 MiB of
volume. File data never enters the cache. Up to three v3 volumes mount at
once.

## The tests

- `sxfs3-smoke` attaches a 64 MiB v3 disk made with
  `sxfs-cli create --v3` and `apply` (a file, a file owned by uid 1000 with
  mode 0640, a symbolic link). `nativetest sxfs3` mounts it, reads what the
  host put there, creates a file and writes one byte past 5 GiB, renames over
  a file it holds open (and still reads the old one through the handle),
  unlinks a file it holds open (and still writes it), makes, fills, renames
  and removes a directory, changes a mode, unmounts, mounts again read-only,
  finds everything there and is refused every change. The host then runs
  `sxfs-cli check` on the disk.
- `sxfs3-cut-smoke` cuts the power in the middle of a workload of creates,
  writes, deletes, write-flush-rename replacements and directory changes:
  `tools/sxfs3_cut_smoke.py` freezes QEMU at a random moment, `sxfs-cli check`
  must accept a copy of the disk as the cut left it, `recover` must leave no
  pending journal or orphan, and after a reset the guest's own mount must
  recover the disk and find every file holding a prefix of what was written
  to it, and the replaced file whole.
