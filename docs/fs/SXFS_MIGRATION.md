# Migrating a disk image from SxFS v2 to v3

> **Status: V3-C.** An explicit, offline migration with a rollback copy.
> New images are v3; an existing one keeps its format until it is migrated
> on purpose. See [`SXFS_ROADMAP.md`](../roadmaps/open/SXFS_ROADMAP.md) for
> what remains (V3-D).

## The rule

`./build.sh build` never changes the format of an image that exists. It syncs
the build's files into `build/disk.img` in whatever format the image has
(`sxfs-cli` detects v2 or v3 by the version after the superblock magic), and a
v2 compaction rebuilds a v2 image. Only an image that does not exist yet is
created v3 (`tools/sxfs_sync.py --format`, default `v3`). Moving an existing
image to v3 is a command someone runs:

```bash
./build.sh migrate-disk
```

```bash
./build.sh rollback-disk
```

`migrate-disk` takes `--accept-findings` (below). Both work on
`build/disk.img`; `tools/migrate_disk.py --image PATH --cli PATH` works on any
image.

## What a migration does

1. **The source is checked and never written.** `sxfs-cli migrate` opens the
   v2 image read-only and refuses it if it does not validate, if a mount left
   something pending (a journal transaction, an unclean mark: run
   `sxfs-cli recover` first), or if blocks are marked used that nothing
   claims, unless `--accept-findings` says to carry on without them.
2. **A candidate is written next to it**, `IMAGE.v3-candidate`, a sparse file
   of the same size formatted v3. Every reachable directory and file is
   copied with its bytes, owner, permission bits and modification time, in
   one batch the library commits as it grows.
3. **The candidate is compared with the source.** It is closed, reopened
   read-only, and every entry the v2 walk finds is looked up and compared:
   type, owner, bits, time and, for a file, every byte. Its inode count must
   be the source's, and the v3 validator must accept it (`sxfs-cli check`).
   Any difference removes the candidate and leaves the source as it was.
4. **The swap.** The v2 image gets a second name, `IMAGE.v2-backup` (a hard
   link), and then the candidate takes `IMAGE`'s name in one rename, with the
   directory synced after each step. At no moment is there no `IMAGE`: a cut
   before the rename leaves the v2 image and a candidate to discard, a cut
   after it the v3 image and the backup.

`rollback-disk` renames the backup over `IMAGE`. The backup stays until
someone deletes it: a migration refuses to run while one exists.

## What v2 does not have, and what v3 gets instead

| v3 field | From v2 |
| --- | --- |
| owner, group, permission bits | the inode's; an image written before ownership gets the defaults of `sxfs_ownership.h`, as a mount would stamp them |
| modification time | the inode's (seconds; 0 when v2 recorded none) |
| access time | the modification time |
| change and creation times | the time of the migration |
| nanoseconds | 0 |
| hard links, symbolic links, extended attributes | none: v2 has none to carry |

## Tests

`sxfs-migration-test` (`tests/host/sxfs_migration_test.py`) builds a v2 image
shaped like the system's (an external program in `/bin`, a WAD under
`/games`, files under `/system/linux` and `/system/win`, a user's private
file, an empty directory) and checks that:

- a migration keeps every file's bytes and time and every owner line, and
  leaves the original, byte for byte, as the backup;
- an image with a pending journal is refused untouched, and a migration that
  cannot write its candidate leaves the image untouched and no backup;
- migrating a v3 image is a no-op;
- a build sync keeps a migrated image v3 with its installed files, keeps a
  v2 image v2, and creates a new image v3;
- rollback restores the original byte for byte.

`./tools/verify_doom_persistence.sh` is the persistence regression on top: a
Doom installed into the image survives a build.
