# User address space

How the lower half of a process's address space is laid out: the user half
starts at `0x10000`, and SDK programs load at `0x400000`.

## Layout

All constants are in `include/kernel/vmm.hpp` unless noted.

| Address | What lives there | Constant |
| --- | --- | --- |
| `0x0` – `0xffff` | Never mapped, and refused as a user address. Any access faults | — |
| `0x10000` | The lowest user address: a Linux `ET_EXEC` may load here or anywhere above | `kUserFloor` |
| `0x400000` | An SDK program image: the first `PT_LOAD`, with the ELF and program headers, then the text on the next page. Also where an `ET_DYN` image goes | `kUserBase` |
| image end | A Linux program's break, growing upwards | `VmSpace::image_end` |
| `0x1000000000` (64 GiB) | Kernel-chosen section views (`map_view`, `SXN_SYS_MAP_VIEW`), allocated upwards | `kSectionViewBase` |
| `0x2000000000` (128 GiB) | Kernel-chosen anonymous regions (`mmap` of a Linux program), the lowest free range upwards ([`MEMORY_REGIONS.md`](MEMORY_REGIONS.md)) | `kRegionBase` |
| below `kUserStackBottom` | One guard page, never mapped | `kUserStackGuardBottom` |
| `0x7000000000` downwards | User stack: 1 MiB reserved, 8 pages mapped at start, grown on demand | `kUserStackTop` |
| `0x800000000000` | End of the user half: PML4 entry 256 and up belong to the kernel | `kKernelPml4Start` (`kernel/vmm.cpp`) |

A caller-chosen view (`map_view_at`, `SXN_SYS_MAP_VIEW_AT`) may go anywhere
between `kUserFloor` and the stack guard that is free; see
[`SECTIONS.md`](SECTIONS.md).

## Why the image base is `0x400000`

The value dates from the first kernel with a user mode and was not written
down at the time. Until SSLX's L1 it was also the floor. These are the
properties it gives the system, and the code that now depends on them:

1. **It is the x86-64 default for non-PIE executables.** GNU ld and lld link
   an `ET_EXEC` at `0x400000` unless told otherwise. The SDK linker script
   (`subsystems/posix/sdk/v1/linker.ld`) uses the same base, so SDK binaries
   have the addresses any x86-64 toolchain expects.
2. **It caught null-pointer accesses with large offsets.** With the floor at
   `0x400000` the low 4 MiB were never mapped. With the floor at `0x10000`,
   an access through a null base still faults up to 64 KiB away. Between that
   and 4 MiB it faults only because nothing is mapped there, which a caller
   of `map_view_at` or a Linux image can change.
3. **It is 2 MiB aligned.** The hole covers two whole page-directory entries,
   and the image starts on a large-page boundary.
4. **It is the PE32 default `ImageBase`.** A Win32 program image wants
   `0x400000` too, and in a native process that range is free for it. The
   Win32 subsystem relies on this
   ([`WIN32_SUBSYSTEM_ROADMAP.md`](../roadmaps/done/WIN32_SUBSYSTEM_ROADMAP.md)).

## Who enforces it

- `vm::canonical_user_address` (`kernel/vmm.cpp`) rejects any user address below
  `kUserFloor`. Every user pointer the kernel validates goes through it.
- The ELF loader (`kernel/elf.cpp`) refuses a `PT_LOAD` below `kUserFloor`,
  and loads an `ET_DYN` (PIE) image with a bias of `kUserBase`, so a PIE
  program sits where an SDK `ET_EXEC` would.
- `map_view_at` returns `EINVAL` for a range below `kUserFloor`.

The linker script and `kUserBase` must agree. Changing one without the other
makes every SDK program fail to load.

## Why the floor is `0x10000`

A Linux `ET_EXEC` is linked wherever its linker chose: lld puts a static one
at `0x200000`, and other toolchains use other addresses below 4 MiB. The
Linux subsystem runs such files unchanged
([`LINUX_SUBSYSTEM_ROADMAP.md`](../roadmaps/done/LINUX_SUBSYSTEM_ROADMAP.md)),
so the floor is the same for every subsystem. `0x10000` is Linux's own
default `vm.mmap_min_addr`.

## Lending the space: `vfork`

`fork` gives the child a copy of every present page
(`vm::clone_address_space`), inside the system call and under the kernel
lock. A program that starts other programs pays that copy once per child only
to throw it away at `execve`: Python's `subprocess` under the yt-dlp profile
copies 38 to 68 MB each time
([LINUX_YTDLP_PROFILE.md](../userland/LINUX_YTDLP_PROFILE.md#the-cost-fork-copies-the-whole-process)).
`vfork` copies nothing. **The parent lends its address space to the child and
waits**, as Linux's `vfork` does:

- **The loan is a move.** The child's `VmSpace` becomes the parent's, page
  tables, section views and regions included, and the parent's is left empty.
  Nothing is walked or copied, so the call holds the lock for the same short
  time whatever the size of the space. TLB bookkeeping follows the page-table
  root (`g_loaded_pml4`), not the process, so it moves with the space.
- **The parent waits** (`WaitReason::vfork`, its thread parked on the child's
  pid). No signal but a fatal one ends that wait, as on Linux. The parent has
  nothing to run on meanwhile, which is why the wait is not interruptible.
- **The space goes back** when the child stops using it: at `execve`, which
  loads the new image into a new space and returns the old one instead of
  destroying it, and when the child ends (`terminate_process`), whatever the
  cause. The parent then resumes with the child's pid. Whatever the child
  changed in the space, the parent sees, as on Linux; the child is expected
  to call only `execve` or `_exit`, and must not return from the function
  that called `vfork` (it shares the parent's stack).
- **A parent that ended** while the child held its space is no longer there
  to take it back: `execve` destroys the old space, and an ended child keeps
  it until it is reaped, like any space of its own. The lender is matched by
  its waiting thread (reason and child pid), not by pid alone, so a pid
  reused meanwhile is never handed a space.
- **One thread only.** A space with other live threads cannot be lent: they
  run on it. Then the call does not lend; Linux's `vfork` falls back to a copy
  (`fork`), which POSIX permits, and the POSIX call returns `-EAGAIN`, so its
  runtime falls back to its own `fork` with the heap and stdio locks held.
- **What stays per process.** The child gets its own handle table, credentials
  and subsystem state, as with `fork`: descriptors it closes are its own, and
  so is SSLX's program break, which is why a child that grows the heap before
  `execve` (Linux forbids nothing, but no consumer does it) would leave the
  parent's break bookkeeping stale.

SUN has no `fork` by design ([SUN.md](../userland/SUN.md#not-there-deliberately)),
so it has no `vfork` either: a native program starts others with `sxn_spawn`,
which never copies a space. POSIX (`vfork`, `SAVANXP_SYS_VFORK`) and Linux
(`vfork`, 58) have it.
