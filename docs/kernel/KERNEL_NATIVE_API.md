# Kernel native API (Sx)

Status: done (2026-10-16, slice 13), isolation campaign complete (slices
A-E). The layering stands: a native kernel API with POSIX as a translation
subsystem on top and the system's own native userland API, SUN, beside it. The kernel now
includes no userland header, keeps no POSIX per-process state, and returns its
own status space. See [`SYSTEM_LAYERING.md`](../userland/SYSTEM_LAYERING.md) for the
layering and [`NATIVE_APPS.md`](../userland/NATIVE_APPS.md) for writing native programs.

## Naming: Sx, not Nt

The shape is NT-inspired (subsystems talk to one native surface instead of
reaching into each other's internals) but the names are this system's own:
`sx::current`, `sx::copy_from_user`, `sx::negative_error`. Errors stay
`-errno` (`savanxp_error_code`) for now; a status type can come with the
object/process factoring, not before.

## Invariants

- No POSIX-visible behavior change per slice. Numbers, structs, errors and
  scheduling stay identical; only the call path moves.
- The native dispatcher only uses the `sx::` surface
  ([`sx.hpp`](../../include/kernel/sx.hpp): current process, user-memory copy,
  errors) plus `display::*`, `console::*`, `storage::*` and `inventory::*`. It
  never reaches into `process.cpp` internals.
- `kernel/process.cpp` no longer implements user-memory copy itself: the
  single implementation lives in `kernel/sx.cpp`, and the `process::`
  wrappers exist only so drivers and the translation layer keep compiling
  untouched while they converge onto `sx::`.

## Done

- Slice 1: `kernel/native_dispatch.cpp` owns `dispatch_native_syscall`.
- Slice 2: `include/kernel/sx.hpp` + `kernel/sx.cpp` own user-memory copy,
  current-process identity and errors; the native dispatcher speaks `sx::`
  only, and `process::` keeps thin wrappers so drivers compile untouched.
- Slice 3: `posix_dispatch.cpp` owns `dispatch_posix_syscall` against the
  published `process::` translation boundary.
- Slice 4: standalone native ABI (`SXN_SYS_EXIT`, fallback cut) plus the
  first guest test proving it.
- Slice 5: `sx::` sync primitives plus native spawn/wait.
- Slice 6: `sx::` sections/views/waits plus the handle model.
- Slice 7: userland surface `sxn.h` plus native event/section/wait
  syscalls.
- Slice 8: native IPC ring plus the windowed-client design.
- Slice 9: first native window inside real `windowd`.
- Slice 10: native input ring plus toolkit seed.
- Slice 11: widgets on `sxnwidgets.h`, scripted interaction.
- Slice 12: real PS/2 keys plus launcher integration.
- Slice 13: POSIX bodies out of the kernel, guide, close.
- Isolation A: the kernel stops including the POSIX SDK.
- Isolation B: the current directory left `Process`.
- Isolation C: poll parking left `Process`.
- Isolation D: POSIX signals left `Process`.
- Isolation E: the error space belongs to the kernel. The
  campaign is complete: the kernel includes no userland header, keeps no
  POSIX per-process state, and returns its own status space.
- Slice 14: handles, devices and the clock for services.
- Slice 15: ports, handle passing, POSIX on the native floor.
- Slice 16: `SXN_SYS_TERMINATE`, a parent ending its child.
- Slice 17: `SXN_SYS_WAIT_MANY`, and streams as wait targets.
- Slice 18: `SXN_SYS_PROCESS_QUERY`.
- Slice 19: `SXN_SYS_SPAWN_STDIO`, `SXN_SYS_SET_NONBLOCKING`.
- Slice 20: `SXN_SYS_PIPE_CREATE`.
- Slice 21: `SXN_SYS_SPAWN_EX`, a child with chosen handles.
- Slice 22: `SXN_SYS_TERMINATE` reaches descendants.
- Slice 23: threads (`SXN_SYS_THREAD_CREATE`, `_EXIT`, `_EXIT_CODE`).
- Slice 24: `SXN_SYS_SET_THREAD_BASE`, per-thread `%fs` / `%gs`.
- Slice 25: `SXN_SYS_WAIT_ADDRESS` and `SXN_SYS_WAKE_ADDRESS`.
- Slice 26: identities on ports and spawn (`SXN_SYS_PORT_CONNECT_EX`,
  `_ACCEPT_EX`, `SXN_SPAWN_FLAG_IDENTITY`), for elevation.
- Slice 27: what a task list reads (`SXN_SYS_PROCESS_SNAPSHOT`,
  `SXN_SYS_SYSTEM_INFO`), and `SXN_SYS_TERMINATE` under kill's rule.
- Slice 28: storage for Disk Management (`SXN_SYS_STORAGE_*`).
- Slice 29: `SXN_SYS_LOG_READ`, the system log for Log Viewer.
- Slice 30: `SXN_SYS_DEVICE_SNAPSHOT`, the hardware inventory for Device
  Manager.
- Slice 32: `SXN_SPAWN_FLAG_DIRECTORY`, a child that starts in a directory.
- Slice 34: `SXN_SYS_SET_FILE_MODE` and `SXN_SYS_QUERY_FILE_ID`, what the
  copy engine needs to copy from the SUN desktop.
- Slice 35: `SXN_SYS_THREAD_ID`, the calling thread's id, which the
  runtime's locks name their owner by in a native program.
- Slice 36: `SXN_SYS_SET_FILE_TIME`, a file's last-write time, so a copy
  keeps its source's.
- Slice 37: `SXN_SYS_READ_LINK`, `MAKE_LINK` and `QUERY_LINK`, symbolic
  links.
- Files (VFS-A step 1): `sx::open_file`, `read_file`, `write_file`,
  `seek_file`, `close_handle` in `kernel/sx_file.cpp`, with `sx::IoResult`;
  native dispatch and POSIX translation both call them
  ([VFS_ROADMAP.md](../roadmaps/open/VFS_ROADMAP.md#vfs-a--common-io-results-and-the-native-file-surface)).

## Isolation: making the kernel indifferent to userland

The goal is not a second userland API. It is that deleting POSIX (or any
userland) leaves the kernel untouched. Measured against that standard,
slice 13 was necessary but not sufficient: the kernel still reached into
the POSIX SDK header for every data struct, and it still kept POSIX state
in `Process`.

| Slice | Removes | Risk |
|-------|---------|------|
| **A** (done) | The POSIX SDK include from `kernel/` and `include/kernel/` | mechanical |
| **B** (done) | `cwd` from `Process` (POSIX path resolution state) | medium |
| **C** (done) | poll parking from `Process` | high |
| **D** (done) | POSIX signals from the process state | medium |
| **E** (done) | errno from the kernel's return path | semantic |
| **C** | poll parking from `Process` (`poll_entries`, `WaitReason::poll`) | medium |
| **D** | signals from the process state (`pending_signals`, `SignalFlags`) | medium |
| **E** | errno from the return path (`savanxp_error_code`) | semantic |

### Isolation A: the kernel speaks a neutral contract, not the POSIX SDK

`include/abi/savanxp_abi.h` holds the wire contract the kernel and every
userland layer share: the data structs (gpu, framebuffer, input, audio,
net, sections, WM) and the vocabularies the kernel genuinely owns
(open access, poll bits, signal numbers, socket kinds, process state).
The SDK's `savanxp/syscall.h` keeps the POSIX vocabulary and includes it:
system-call numbers, mode bits, seek, fcntl, socket options.

`kernel/` and `include/kernel/` no longer include `savanxp/*`; only the
POSIX layer (`subsystems/posix/kernel/`) does, which is where POSIX
belongs. A layout guard asserts both halves, so the SDK header cannot
creep back in through a driver.

Two facts this exposed, worth recording because they are easy to
mis-measure: the kernel used **no** POSIX *enum type names* but did use
16 POSIX *enumerators* (`SAVANXP_PROC_*` in state reporting,
`SAVANXP_SOCK_*`/`IPPROTO_*` in the network stack, `SAVANXP_SO_*` socket
options, one syscall number in a comment). Measuring the enum names would
have said "zero coupling" and been wrong; those enumerators are what
slices B-E have to remove.

### Isolation B: the current directory left the kernel

`Process` had `char cwd[256]`: the kernel knew where each process stood in
the filesystem. That is path-resolution state, so it belongs to the layer
that resolves paths.

The kernel now reserves, copies and frees **subsystem-private per-process
state** without ever reading it: each subsystem registers the size it needs
(`subsystem::register_process_state_size`), the kernel allocates in
`ensure_subsystem_state` and frees in `release_process_resources`. POSIX
declares `posix::ProcessState` (the cwd) in
`subsystems/posix/kernel/posix_process_state.hpp`; native registers zero,
which is what makes "no POSIX left in the kernel" measurable instead of
hopeful. State that holds references registers hooks too
(`subsystem::register_process_state_hooks`): `copied` after fork or spawn
copied the bytes into a child, `released` before the kernel frees them. Since
VFS-B the POSIX cwd is a retained vnode, and the hooks keep its count right.

Two rules that are easy to get wrong and are why this is not mechanical:

- **Same size, keep the bytes.** `exec` does not change the cwd, so a
  POSIX-to-POSIX exec must preserve the state, not zero it. A size change
  (native-to-POSIX) does get fresh zeroed state, which POSIX reads as `/`.
- **`exec` re-checks the size.** The exec path sets `subsystem_id` from the
  new image's OSABI, so it must call `ensure_subsystem_state` too. Without
  that, a native process that execs a POSIX binary silently keeps a null
  state and lands in `/`. The new `cwdtest` exists because of this.

`cwdtest` is the assertion that was missing: nothing tested `chdir`/`getcwd`
before this slice, and it is exactly the inheritance (`fork`) and
preservation (`exec`) behaviour that moving state breaks quietly. It checks
the initial cwd, chdir/getcwd round-trip, relative resolution against the
cwd, the two failure paths, fork inheritance and exec preservation. Verified
to fail with the preservation rule deliberately broken, so it has teeth.

- `subsystems/posix/kernel/posix_translation.cpp` owns the 33 POSIX-only
  bodies (fd table, fs paths, sockets, pipes, timers, semaphores,
  wait-many, sleep, fork, kill, poll): same signatures, same behavior,
  `sx::negative_error` instead of the old file-local one.
  `kernel/process.cpp` keeps lifecycle, the scheduler and the cores both
  dispatchers share (spawn, waitpid, events, sections, single waits).
- `include/kernel/process_detail.hpp` is the kernel-internal sharing the
  move needed (handle lookup/allocation, pipe pool, poll evaluation,
  waits, slot management): not subsystem API, no stability contract.
- `docs/userland/NATIVE_APPS.md` is the native-app guide (headers, fixed fds,
  manifests, proof strategy, worked examples), listed in `docs/README`.
- What stays shared on purpose: the object cores both dispatchers call
  (events, sections, single waits) remain `process::` cores in the
  kernel; factoring them into `sx::` is future work, not leftover debt.

### Isolation C: the kernel stopped parking processes for poll()

This was the hardest of the set: poll was the last POSIX mechanism the kernel
*executed*, not just stored.

`Process` carried `poll_user_fds`, `poll_count` and a 64-entry
`poll_entries` copy (512 bytes per process, 32 KiB of kernel BSS), plus a
`WaitReason::poll`. The timer tick walked the table looking for those,
re-evaluated each entry against the handle table, committed the revents to
user memory and woke whoever became ready. Four separate wakeup paths did the
same, which is what keeps compositor latency honest.

What the kernel has now is the neutral statement "this process is parked with
a deadline" (`wake_deadline_ms`, `State::blocked_wait`). What it *is* waiting
for belongs to the layer that parked it:

- `subsystem::register_wait_recheck` — the owning subsystem gets the parked
  process and decides (`subsystem::recheck_parked_process`).
- POSIX's answer is `posix::recheck_parked_poll`, which evaluates its own
  request. It lived in `posix::ProcessState` next to the cwd until POSIX
  processes had threads; it is per thread now (`posix::ThreadState`, through
  `subsystem::register_thread_state_size`), allocated the first time a thread
  polls.
- `WaitReason::poll`, the three fields and both evaluators are gone from the
  kernel; `poll_open_file` survives only as a published helper POSIX calls.

The copy-in-kernel rule survives the move unchanged and is why the state is
still an array: a tick-driven re-evaluation cannot switch CR3 a thousand times
a second per parked process. User memory is touched exactly once, at commit.

Two measurements worth keeping:

- 32 KiB of unconditional kernel BSS is now paid only by POSIX processes.
- **Negative test:** unregistering the wait hook makes `polltest` hang
  (timeout, not a clean failure). That is the shape a broken poll wakeup has,
  and it is why `windowd-smoke` — a compositor that waits for every frame by
  poll — is the real proof here, not the unit-level smoke.

### Isolation D: the kernel has no signals

Measuring first paid off here: `pending_signals` and `last_signal` were
**written and never read**. No path in the kernel consulted them, there is no
`sigaction` and no signal frame, so this kernel has no signal delivery at all.
The two fields plus a `SignalFlags` enum plus `signal_flag_for` existed only to
name POSIX signals inside the kernel.

What actually happens on a signal is smaller and stays:

- `kill(pid, n)` in the POSIX translation: SIGINT/SIGKILL/SIGTERM terminate the
  process with `128+n`; SIGCHLD is a no-op that returns success.
- The notification that a child exited, for a parent that is waiting, is
  `waitpid` — which the native subsystem uses too (`SXN_SYS_WAITPID`), so the
  wakeup it needs (`wake_waiting_parent`) is neutral and stays in the kernel.

The vocabulary moved to `subsystems/posix/kernel/posix_signals.hpp` with the
POSIX mapping beside it. `sigtest` is the check that the behaviour is intact:
SIGKILL on init denied with EACCES, SIGTERM to a child observed as `128+15`.

Worth recording: this is a smaller slice than B or C, and the reason is a
measurement, not a shortcut. "Move the signal state to POSIX" would have been
the wrong plan; the right one was "find out what the signal state is for",
and the answer was: nothing.

### Isolation E: the error space belongs to the kernel

The last one, and the only semantic change of the set. The kernel returned
`-errno` everywhere, named `savanxp_error_code`, and spelled every constant
`SAVANXP_E*`: 345 of them across the kernel.

Now `include/abi/savanxp_abi.h` declares `enum sx_status` as the canonical
space, and POSIX is downstream of it:

- the kernel writes `sx_status` and `SX_EINVAL` and never the POSIX names;
- `typedef enum sx_status savanxp_error_code` plus `#define SAVANXP_EINVAL
  SX_EINVAL` keep every existing userland source compiling untouched.

The numbers did not move, on purpose. Renaming the space while keeping the
values is what makes the change *observable as a no-op* -- any drift in an
error becomes a smoke failure instead of something nobody can attribute. A
userland with a different error vocabulary now maps `sx_status` in its own
translation, which is the separable part that was missing before.

Two things stayed on purpose, and the guard says so:

- `SAVANXP_EDITION` and `SAVANXP_EVENT_*` are not errors; a mechanical rename
  of the `SAVANXP_E` prefix would have taken them, and the revert pass had to
  put them back. Renaming by prefix is exactly as unsafe as it sounds.
- The constant names are shared wire vocabulary. Only the *ownership*
  inverted; renaming 345 call sites to a name nobody else uses would be
  cosmetics, not isolation.

## Slice 39: the date in nanoseconds

What lets the C library give `time()`, `gettimeofday()` and `CLOCK_REALTIME`
one clock. It used to read the date in whole seconds and carry its own copy
with the monotonic clock from wherever inside a second it first asked, so
that copy trailed the seconds by up to one and a reading taken after `time()`
could give an earlier second (`libctest` caught it about once in a few
`smoke` runs).

- `SXN_SYS_SYSTEM_TIME_NS` (`0x1066`): no arguments. `rtc::epoch_ns()`, the
  date in nanoseconds since 1970 UTC, or 0 when the machine never gave one.
  `SXN_SYS_SYSTEM_TIME` is now exactly it divided by 10^9: `epoch_seconds()`
  counts from the same nanosecond anchor, where it used to count
  milliseconds. Open to every subsystem, as the clock is, and storage-free.
  `sxn_system_time_ns()` in `sxn/sxn.h`.
- The C library's hook `sx_clock_epoch_ns` (`savanxp/libc.h`) makes the call
  in both runtimes, POSIX's included, the way `syslog` makes `SXN_SYS_LOG`;
  POSIX programs see it as `time()`, `gettimeofday()` and `CLOCK_REALTIME`,
  which is POSIX's idiom for it, so it needs no POSIX number. Linux already
  read `rtc::epoch_ns()` for its `CLOCK_REALTIME`.

`nativetest` checks for a little over a second, across a second's edge, that
the seconds call is the nanoseconds one divided by 10^9 and that no reading
of the kernel's date, `time()`, `gettimeofday()` or `CLOCK_REALTIME` comes
before an earlier reading of another; `libctest` the same for the C library.
With the old carried copy both fail.

## Slice 38: reading and writing at a position

What lets `winhost` serve a Win32 program's file reads and writes, whose
positions the loader keeps per file object, without moving the handle's own
position first: one call where it made two, and nothing for another user of
the handle to see. POSIX gains it at the same time, as `pread` and `pwrite`
(`SAVANXP_SYS_PREAD` 89, `PWRITE` 90), and Linux as `pread64` (17) and
`pwrite64` (18).

- `SXN_SYS_READ_FILE_AT` (`0x1064`), `SXN_SYS_WRITE_FILE_AT` (`0x1065`):
  rdi = handle, rsi = buffer, rdx = count, r10 = position from the start.
  `sx::read_file_at` and `sx::write_file_at` underneath: the same transfer
  as `SXN_SYS_READ` and `SXN_SYS_WRITE`, from a position the call owns, so
  the handle's offset, shared by its duplicates, stays where it was. The
  bytes moved, 0 at the end of the file; a write past the end leaves zeros
  in the gap. `-EBADF` without the read or write access, `-ESPIPE` for a
  pipe, socket or device (new in `enum sx_status`), `-EISDIR`, `-EINVAL`
  for a position past `INT64_MAX`, `-EFBIG` for a write past what the
  volume stores. Two calls on one handle at once each get their own
  position, which is what threads sharing a handle need. On a handle
  opened with `SXN_FILE_APPEND` a positioned write still goes where it
  asks, as POSIX states for `pwrite`; Linux's `pwrite64`, which writes at
  the end there, passes `sx::AppendHandle::write_at_end` instead.

`nativetest` writes and reads at positions while the handle's offset stays
put, reads short at the end and 0 past it, refuses a position past
`INT64_MAX`, a write on a read-only handle and both calls on a pipe, and has
four threads read their own quarter of one file through one handle.
`libctest` covers `pread` and `pwrite`, and the Linux `files positioned`
fixture `pread64`, `pwrite64` and `pwritev2`; all three, and `nativetest`,
include a write on an append handle.

## Slice 37: symbolic links

What SxFS v3's symbolic links need to be reached from SUN, as POSIX reaches
them through `symlink`, `readlink` and `lstat` (`SAVANXP_SYS_SYMLINK` 87,
`READLINK` 86, `LSTAT64` 88) and Linux through its own numbers. How the VFS
follows a link is [FILESYSTEMS.md](FILESYSTEMS.md#symbolic-links).

- `SXN_SYS_READ_LINK` (`0x1061`): rdi = absolute path, rsi = buffer, rdx =
  its size. The target as it was stored, no terminator, cut to the buffer;
  its length. `-EINVAL` for a path that is not a link, `-ENOENT`, `-EACCES`.
  POSIX's `readlink_path` underneath.
- `SXN_SYS_MAKE_LINK` (`0x1062`): rdi = the target, kept as given (a relative
  one is relative to the link's directory), rsi = absolute path of the new
  link, owned by the caller. `-EEXIST` when the name is taken (a dangling
  link too), `-EPERM` on a format with no links (SxFS v2, FAT), `-EROFS`.
- `SXN_SYS_QUERY_LINK` (`0x1063`): `SXN_SYS_QUERY_PATH` without following the
  last component: a link is `SXN_FILE_TYPE_LINK`, its size the target's
  length.
- `SXN_SYS_READ_DIRECTORY` keeps its types: a link is listed as what it leads
  to, and as `SXN_FILE_TYPE_LINK` only when it leads nowhere, so the programs
  that list files and folders need no change.

`nativetest`'s `sxfs3-smoke` reads the link `sxfs-cli` put on the image,
lists it, makes an absolute link to a directory and walks through it, makes
a dangling link and a loop (`-ENOENT`, `-ELOOP`), renames and removes links
without touching their targets, refuses `sxn_delete_directory` on a link,
and reads a link back after a read-only remount.

## Slice 36: a file's last-write time

What lets the copy engine (`system/shell/file_copy.c`) give a copy its
source's modification time, as a copy made by the Windows shell keeps it.
POSIX gains it at the same time, as `futimens` and `utimensat`
(`SAVANXP_SYS_FUTIMES`, 85).

- `SXN_SYS_SET_FILE_TIME` (`0x1060`): rdi = handle of an open file or
  directory (query access is enough), rsi = seconds since 1970 UTC. POSIX's
  `set_mtime_fd` underneath, over `vfs::set_mtime`: only the owner or a
  caller acting as the system (`-EPERM`), `-EROFS` on a read-only volume,
  `-EBADF`. The volume's driver records it (`fs::Driver::set_mtime`): SxFS v2
  and v3 in the inode, FAT in the entry, in local time and two-second steps.
  Not synced, like `SET_FILE_MODE`. Only the modification time exists: there
  is no access or creation time to set.

`nativetest` sets a time on SxFS v2 and reads it back through the handle and
the path, refuses a bad handle, sets one on SxFS v3 that survives a remount,
and is refused on a read-only mount. `libctest` covers `futimens`,
`UTIME_OMIT`, bad nanoseconds and `utimensat`; `file-copy-error-test` checks
that a copy keeps its source's time.

## Slice 34: copying files from SUN

What the copy engine (`system/shell/file_copy.c`) needs to run in the SUN
desktop as it runs in Files and `cp`
([DESKTOP_ARCHITECTURE.md](../desktop/DESKTOP_ARCHITECTURE.md#the-shells-data-and-its-io)).
POSIX has both already, as `fchmod` and `st_ino`.

- `SXN_SYS_SET_FILE_MODE` (`0x1059`): rdi = handle of an open file or
  directory (query access is enough), rsi = permission bits (07777). POSIX's
  `fchmod_fd` underneath: only the owner or a caller acting as the system
  (`-EPERM`), `-EINVAL` past 07777 or on a volume that records no owners
  (FAT), `-EBADF`. Not synced, like `SET_OWNER`. A copy gets its source's
  bits with it after `CREATE_FILE` or `MAKE_DIRECTORY`, which make 0600 and
  0700.
- `SXN_SYS_QUERY_FILE_ID` (`0x105A`): rdi = handle (query access), rsi =
  `struct sxn_file_id`, rdx = its size (`SXN_FILE_ID_V1_SIZE`, 8). `node` is
  `vfs::node_number`, what POSIX reports as `st_ino`: the same for every name
  and handle of a live node, never 0. A call of its own rather than a field
  of `sxn_file_info`, which `sxn_directory_entry` embeds and so cannot grow.
  The engine refuses a copy into itself or onto its own source with it.

`nativetest` sets a file's bits and reads them back, refuses bits past 07777
and a bad handle, has the user refused on the system's file, and finds one
node for two handles of a file and another for a directory.

## Slice 33: a view's access after the map

What lets `winhost` close a region's section handle once the view is in
place, so a Win32 process's regions stop costing descriptors (WP7 of
[WIN32_WORDPAD_ROADMAP.md](../roadmaps/open/WIN32_WORDPAD_ROADMAP.md)).

- `SXN_SYS_PROTECT_VIEW` (`0x1053`): rdi = the base of a view, rsi =
  `SXN_SECTION_READ`, `_WRITE`, `_EXEC`. The whole view gets that access,
  up to the grant it was mapped with, which the view keeps
  (`SectionView::max_access`). `-EINVAL` for an address that is not a
  view's base, no access, other bits, or writable and executable;
  `-EACCES` past the grant. `VirtualProtect` on a mapped view. POSIX has
  the same call as `protect_view` (`SAVANXP_SYS_PROTECT_VIEW`, 79).
  [SECTIONS.md](./SECTIONS.md#protect_view-a-views-access-after-the-map)
  has the rules.

`nativetest` lowers a view to read-only after closing its handle, raises it
back, checks the refusals, and has a child die with a `#PF` writing to the
lowered view.

## Slice 32: spawning in a directory

What the SUN desktop needs to open a shortcut with `workdir=`
([DESKTOP_ICONS.md](../desktop/DESKTOP_ICONS.md)). POSIX has it already: a
parent changes directory around the spawn and the child inherits it.

- `SXN_SPAWN_FLAG_DIRECTORY` (`1 << 2`) on `SXN_SYS_SPAWN_EX`: r10 = an
  absolute path. `CreateProcess`'s `lpCurrentDirectory`. The kernel
  normalizes it from the root and finds it before the child exists
  (`-EINVAL` for an unreadable or relative path, `-ENOENT`, `-ENOTDIR`), then
  hands it to the child's subsystem through `subsystem::set_start_directory`.
  The kernel still has no current directory (Isolation B): the subsystem that
  keeps one decides. POSIX registers its `chdir_path`, so the child's search
  permission is checked with the child's identity, and a refusal (`-EACCES`)
  reaps the child and is the spawn's answer.
- A child whose subsystem has no hook starts as without the flag. SUN has no
  current directory. Win32 takes its directory from the image's path. A
  Linux program, started through `/system/linux.sxe`, does not receive the
  directory. That last one is a gap: the launcher would have to pass it on
  and SSLX would need a hook to keep it.
- `sxn_spawn_ex_in(request, directory)` in `sxn.h` sets the flag. It passes 0
  in rsi and rdx, so it does not combine with an identity or a subsystem
  block.

`nativetest` starts `/bin/sh -c pwd` in `/system` and without the flag (it
answers `/`, since a native parent has nothing to pass on), and checks the
three refusals.

## Slice 31: positions, sizes and directories

What `winhost`'s files need (WP4 of
[WIN32_WORDPAD_ROADMAP.md](../roadmaps/open/WIN32_WORDPAD_ROADMAP.md)),
over the `sx::` file path POSIX translation uses too. POSIX already has each
of them (`lseek`, `ftruncate`, `fstat`, `rmdir`).

- `SXN_SYS_OPEN_FILE` (`0x1033`) takes `SXN_FILE_WRITE` as well: an existing
  regular file opened to write in place, never emptied; its type is checked
  before the open. `SXN_SYS_CREATE_FILE` takes `SXN_CREATE_READ` or'd in for
  a handle that reads too.
- `SXN_SYS_SEEK_FILE` (`0x104F`): rdi = handle, rsi = signed offset, rdx =
  `SXN_SEEK_START`, `_CURRENT` or `_END`. The new position, 64 bits wide,
  through `sx::seek_file`; `-EINVAL` before 0 or past 2^63, `-EBADF`,
  `-EISDIR`.
- `SXN_SYS_SET_FILE_SIZE` (`0x1050`): rdi = a handle open for writing, rsi =
  size. `vfs::truncate` on the file's path: cut, or grown with zeros; the
  position stays. `-EBADF` for any other handle or a file unlinked while
  open.
- `SXN_SYS_QUERY_FILE` (`0x1051`): rdi = handle (query access is enough), rsi
  = `struct sxn_file_info`, rdx = its size. `QUERY_PATH`'s answer for the
  open file.
- `SXN_SYS_DELETE_DIRECTORY` (`0x1052`): rdi = absolute path. An empty
  directory, through POSIX's `rmdir_path`, then the volume is synced; the
  root is `-EINVAL`.
- `SXN_SYS_SET_OWNER` (`0x1057`): rdi = absolute path, rsi = uid, rdx = gid,
  `SXN_KEEP_ID` to keep either. POSIX's `chown_path` underneath: only a caller
  acting as the system (`-EPERM`), and, like `chown`, the volume is not synced;
  the next rename or flush makes it durable. `audiod`'s save worker gives the
  person their preferences with it; `nativetest` checks both ids, a kept one,
  a relative path, a missing file, and the user's refusal.
- `SXN_SYS_QUERY_VOLUME` (`0x1058`): rdi = handle of an open file or
  directory (query access), rsi = `struct sxn_volume_info`, rdx = its size.
  `SXN_VOLUME_RECORDS_OWNERS` when `vfs::records_owners` finds the volume's
  driver stores ownership (`fs::Driver::set_ownership`), as SxFS and the
  in-memory tree do and FAT does not. Open to every subsystem: the POSIX copy
  engine asks it. `nativetest` checks SxFS, `/boot`'s FAT, a short size and a
  bad handle.

`SXN_SYS_FILE_REVISION` (0x1054) returns an opaque revision for an open
vnode. `SXN_SYS_WRITE_IF_UNCHANGED` (0x1056) takes the write arguments and
a pointer to that revision in r10. It checks the revision before writing
and returns the updated revision through the same pointer.
`SXN_SYS_DELETE_IF_UNCHANGED` (0x1055) takes an absolute path in rdi,
an optional distinct witness path in rsi and a pair of revisions in rdx.
It checks both names and removes the first under the same kernel lock.
Removal requires the usual permissions and an empty directory. A stale
revision gives `-EBUSY`. A revision can expire on vnode cache eviction.

`nativetest` writes, seeks and reads back a file, past its end, grows and
cuts it, opens it to write in place, refuses the size change and a write to
a read handle, queries a query-only handle, and removes a directory only once
it is empty.

## Slice 30: the hardware inventory

What Device Manager needs ([DEVICE_MANAGER.md](../userland/DEVICE_MANAGER.md)),
D1 of [DRIVERS_ROADMAP.md](../roadmaps/open/DRIVERS_ROADMAP.md). The dispatcher
reaches the inventory through `inventory::` only.

- `SXN_SYS_DEVICE_SNAPSHOT` (`0x104E`): rdi = `struct sxn_device_info[]`
  (written), rsi = how many fit, rdx = the record size. The whole inventory in
  one call under the kernel lock, parents first, one generation; returns how
  many instances there are, writing at most rsi of them (rsi = 0 only counts).
  `-EINVAL` below `SXN_DEVICE_INFO_V1_SIZE`, above 64 KiB per record or 65536
  records, or for a bad buffer. Any process may read it. The records, the
  states and how drivers fill them are in
  [DEVICE_INVENTORY.md](DEVICE_INVENTORY.md).
- POSIX has the same call as `SAVANXP_SYS_DEVICE_SNAPSHOT` (78),
  `device_snapshot()` in libc, over a struct of the same layout.

`nativetest` checks the computer comes first, ids are unique, the generation is
one, every parent precedes its children, each state carries its reason and a
started instance its driver, PCI locations match their numbers, a storage
controller is started, and that a short buffer returns the count while a short
record size and a bad pointer are `-EINVAL`.

## Slice 29: reading the system log

What Log Viewer needs ([LOG_VIEWER.md](../userland/LOG_VIEWER.md)). Native
only.

- `SXN_SYS_LOG_READ` (`0x103c`): rdi = first sequence wanted, rsi = `struct
  sxn_log_record[]` (written), rdx = how many fit, r10 = the record size.
  Copies the complete lines of the system log, oldest first, from the first
  one at or after rdi the caller may read; returns the count, 0 when nothing
  is newer, `-EINVAL` for a count of 0, a size below
  `SXN_LOG_RECORD_V1_SIZE` or a bad buffer. The kernel's and the system's
  lines are open to everyone, another user's programs' lines only to the
  system. The ring, the attribution of each line and the rules are in
  [SYSTEM_LOG.md](SYSTEM_LOG.md).

`nativetest` asserts the call, including the per-user rule with two children
running as different users.

## Slice 28: storage for Disk Management

What Disk Management needs ([DISK_MANAGEMENT.md](../userland/DISK_MANAGEMENT.md)).
Native only. The dispatcher reaches block::, partition:: and fs:: through one
facade, `storage::` (`kernel/storage.cpp`).

- `SXN_SYS_STORAGE_SNAPSHOT` (`0x102d`): rdi = index, rsi = `struct
  sxn_storage_device` (written), rdx = its size. The index-th block device:
  its stable id, kind (disk, partition, memory), flags (writable, mounted, a
  partition mounted, holds `/`, ESP, truncated, GPT read from the backup),
  parent, scheme, entry number, range, type and unique GUIDs, name, model,
  serial, GPT label, file system (the mounted driver, or `sxfs`/`fat` read from
  its first sectors and cached per generation) and, when mounted, the mount
  point and usage. 1 when filled, 0 past the last one, `-EINVAL` below
  `SXN_STORAGE_DEVICE_V1_SIZE`. Any process may list them. The struct grows at
  the end and the call writes at most the size passed.
- `SXN_SYS_STORAGE_READ` (`0x102e`) and `SXN_SYS_STORAGE_WRITE` (`0x102f`):
  rdi = id, rsi = first sector, rdx = count (at most
  `SXN_STORAGE_MAX_TRANSFER`, 128), r10 = buffer, through a 64 KiB kernel
  bounce buffer. The system only (`-EPERM`). A write is durable when it
  returns and is `-EBUSY` when its range, placed on the physical disk,
  overlaps any mounted volume of that disk.
- `SXN_SYS_STORAGE_RESCAN` (`0x1030`): rdi = disk id. `partition::rescan`
  removes the disk's partitions from `block::` and registers what its table
  says now; their old ids are gone. The system only; `-EBUSY` if the disk or
  any partition of it is mounted, `-EINVAL` for a partition.
- `SXN_SYS_STORAGE_MOUNT` (`0x1031`): rdi = id, rsi = path, rdx = flags (0, or
  `SXN_STORAGE_MOUNT_READ_ONLY`: nothing is written to the device and every
  change is `-EROFS`; any other bit is `-EINVAL`).
  Mounts at `/mnt/<name>` (`[A-Za-z0-9._-]`, 1 to 24 characters, not existing
  yet; `/mnt` is made on the root if missing). `-EBUSY` when the device or an
  overlapping one is mounted, `-EINVAL` for a partitioned disk, `-EEXIST`,
  `-EIO` when no driver recognises it. A format with no owners (FAT) is
  published as the caller's real uid and gid. `SXN_SYS_STORAGE_UNMOUNT`
  (`0x1032`): rdi = the mount point; `-EBUSY` while a file of the volume is
  open or a program of it is mapped, `-EINVAL` for `/` and `/boot`. Both the
  system only. See
  [FILESYSTEMS.md](FILESYSTEMS.md#mounting-and-unmounting-at-run-time).
- Block slots became reusable for the rescan: `block::register_device` takes
  the first free slot and returns its index, `block::unregister_device`
  leaves a hole, and `partition::` keeps the index it was given instead of
  assuming the next one ([BLOCK_WRITEBACK.md](BLOCK_WRITEBACK.md#the-contract)).

`nativetest` lists the devices and finds `/` mounted, flagged and holding
SxFS whose usage adds up, checks ids are unique and every partition's parent
is a listed disk, and that a short size and a bad pointer are `-EINVAL`. As
the system it reads the root's superblock, is refused writing it back and
rescanning its disk (`-EBUSY`), and gets `-EINVAL` and `-ENODEV` for bad
ranges and ids. Mounting the root again is `-EBUSY`, paths outside `/mnt`,
nested or `..` are `-EINVAL`, as are bad flags, a partitioned disk and
unmounting `/` or nothing. A child running as the user gets `-EPERM` from every
call but the snapshot. Diskmgmt's self-test covers a mount that succeeds, and
an unmount refused while a file is open.

## Slice 27: what a task list reads, and ending by owner

What the Task Manager needs to run as a SUN program
([SYSTEM_MONITORING.md](../userland/SYSTEM_MONITORING.md)). Native only.

- `SXN_SYS_PROCESS_SNAPSHOT` (`0x102b`): rdi = index, rsi = `struct
  savanxp_process_info` (written), rdx = its size. The index-th process of the
  table, ended ones included, in the same struct POSIX's `PROC_INFO` fills
  and from the same `snapshot_process`. 1 when filled, 0 past the last one.
  Any process may list every other, as with `PROCESS_QUERY`.
- `SXN_SYS_SYSTEM_INFO` (`0x102c`): rdi = `struct savanxp_system_info`
  (written), rsi = its size. `snapshot_system_info`, as POSIX's
  `SYSTEM_INFO`.
- **The structs are the neutral ones, and they grow at the end.**
  `savanxp_process_info` gained `kernel_ticks` (the ticks that found the
  process in ring 0), `thread_count` and `uid`. Both calls write at most the
  size the caller passes, so a program built against a shorter struct gets
  its prefix. POSIX's `PROC_INFO` takes no size, so it keeps writing
  `SAVANXP_PROCESS_INFO_V1_SIZE` bytes, the struct binaries built before
  pass; a `static_assert` in `kernel/process.cpp` ties the constant to the
  layout. POSIX gets the new fields the day a POSIX program needs them,
  through a call that takes a size.
- `SXN_SYS_TERMINATE` is no longer only for descendants. It now follows
  kill's rule ([USERS_AND_PERMISSIONS.md](USERS_AND_PERMISSIONS.md#what-requires-elevation)):
  allowed for a descendant (the job-object rule it had), for a process of the
  caller's real or effective uid, and for any process when the caller acts
  as the system; otherwise `-EPERM`, where it used to be `-ECHILD`. The idle
  processes and init are `-EACCES` for everyone, and the caller itself is
  `-EINVAL` (that is `SXN_SYS_EXIT`).

`nativetest` lists the table and finds itself (threads, uid 0, the system
flag, `kernel_ticks <= cpu_ticks`) and an idle process, reads the system,
and starts a child as the user that is refused a system sleeper it did not
start and ends a user sleeper it did not start either.

The elevation request moved to `include/sxn/sxnelevate.h` (`sxn_elevate`)
in the same change, since a SUN program that ends someone else's process
asks for it; POSIX's `elevate()` wraps it.

## Slice 26: identities on ports and spawn

What the elevation broker needs
([USERS_AND_PERMISSIONS.md](USERS_AND_PERMISSIONS.md#elevation)). Both
port calls are open to every subsystem.

- `SXN_SYS_PORT_CONNECT_EX` (`0x1029`): `PORT_CONNECT`, plus rdx =
  `struct sxn_identity*` (written): who created the port, as they were when
  they created it. The names of the system's services are reserved (slice
  15), so this matters for a name that is not: there, a client that trusts
  what a service answers checks that the system created it.
- `SXN_SYS_PORT_ACCEPT_EX` (`0x102a`): `PORT_ACCEPT` into a
  `struct sxn_port_connection_ex`, which adds who the client was when it
  connected (`SO_PEERCRED`). It is taken at connect time, so lowering itself
  or exiting afterwards changes nothing, and pids are never reused.
- `SXN_SPAWN_FLAG_IDENTITY` in `sxn_spawn_request.flags`: rsi =
  `const struct sxn_identity*`, the child's token instead of the caller's.
  Only a caller acting as the system may (`-EPERM`), and it still needs the
  right to run the image. The token is set before the child's thread exists,
  so no core ever runs it with the spawner's. Before, `flags` had to be 0;
  other bits are still `-EINVAL`.

`elevation-smoke` covers all three through the broker, and the refusal of a
consent request from the user.

## Slice 23: threads

Phases 1 and 2 of [THREADS_ROADMAP.md](../roadmaps/done/THREADS_ROADMAP.md): threads of one
process run on several cores at once. Open to every subsystem since phase 5:
POSIX builds `pthread.h` on these calls and slices 24 and 25.

- `SXN_SYS_THREAD_CREATE` (`0x1023`): rdi = entry, rsi = argument (the new
  thread's rdi), rdx = top of a stack the caller allocated, r10 = `uint32_t*`
  for the thread id or 0. The entry is reached as if called (rsp 8 below a
  16-byte boundary) and never returns. Returns a handle to the thread with
  synchronize and query access. `CreateThread`.
- `SXN_SYS_THREAD_EXIT` (`0x1024`): rdi = exit code. Ends the calling thread;
  the last live thread ends the process with that code. `SXN_SYS_EXIT` from
  any thread ends every thread. `ExitThread`.
- `SXN_SYS_THREAD_EXIT_CODE` (`0x1025`): rdi = thread handle, rsi =
  `int32_t*`. 0 with the code, `-EAGAIN` while the thread runs, `-EBADF` for
  a handle that is not a thread. `GetExitCodeThread`.
- `SXN_SYS_THREAD_ID` (`0x105B`, slice 35): no arguments. The calling
  thread's id: the pid for the main thread, the id `THREAD_CREATE` reported
  for the others. `GetCurrentThreadId`. It reaches no storage, so it never
  waits for the writeback queue. The runtime's locks name their owner by it
  in a native program, whose `%fs` is its own
  ([NATIVE_HEAP.md](../userland/NATIVE_HEAP.md#threads)).

A thread is an `object::ThreadObject`: waitable, manual-reset, signaled once
when the thread ends, whether by its own exit or with its process. The thread
holds one reference and each handle another, so a handle outlives the thread
it names. A thread id comes from the pid counter; the first thread's id is
the pid.

`nativetest` covers it: three workers that wait on one event, write to shared
memory and end with their own codes, joined through `WAIT_ONE` and
`THREAD_EXIT_CODE`; the refusals; a child killed with one thread blocked, one
spinning and its main thread blocked; a child whose main thread ends first and
whose last thread ends the process with its code; `SXN_SYS_EXIT` from a
second thread ending them all while the main one spins; and a view unmapped
while a sibling reads it, which must fault the reader instead of letting it
read on through a stale translation on another core. `test_thread_heap`
checks `THREAD_ID` (the main thread's is the pid, each worker's the one its
creation reported) while four workers share the heap.

## Slice 25: wait on an address

Phase 4 of [THREADS_ROADMAP.md](../roadmaps/done/THREADS_ROADMAP.md): what a user-space lock
sleeps on. The uncontended path never enters the kernel; a thread calls in
only to sleep until another one changes the word and says so.

- `SXN_SYS_WAIT_ADDRESS` (`0x1027`): rdi = address of a word, rsi = the value
  it is expected to hold, rdx = its size (1, 2, 4 or 8; the address aligned to
  it), r10 = timeout in ms (negative = none, 0 = do not park). Parks the
  calling thread while the word holds that value. 0 once woken, `-EAGAIN`
  when the word already differs, `-ETIMEDOUT`, or `-EINVAL` for a bad size,
  alignment or address. Being woken says the word may have changed, not that
  it did: the caller re-reads it. `WaitOnAddress`, `futex(FUTEX_WAIT)`.
- `SXN_SYS_WAKE_ADDRESS` (`0x1028`): rdi = address, rsi = how many to release
  (`SXN_WAKE_ALL` for every one). Releases threads of the calling process
  parked on that address, oldest first; returns how many.
  `WakeByAddressSingle`/`All`, `futex(FUTEX_WAKE)`.

Waiters are keyed by process and virtual address, so a wake reaches only the
caller's own threads: two processes sharing a section never meet here, even at
the same address. Cross-process waits stay with events until a consumer needs
more. Open to every subsystem, like the other thread calls.

`nativetest` covers it: the immediate returns and the refusals, three waiters
on one word released by count, and a futex mutex holding a counter exact
under four threads.

## Slice 24: per-thread `%fs` and `%gs`

Phase 3 of [THREADS_ROADMAP.md](../roadmaps/done/THREADS_ROADMAP.md): the base of
thread-local storage.

- `SXN_SYS_SET_THREAD_BASE` (`0x1026`): rdi = `SXN_THREAD_BASE_FS` (1) or
  `SXN_THREAD_BASE_GS` (2), rsi = an address in user space, or 0. Sets that
  segment base of the calling thread. 0, or `-EINVAL` for another base or an
  address at or above `1 << 47` (a non-canonical one would make the kernel's
  `wrmsr` fault). `arch_prctl(ARCH_SET_FS)`; Win64 keeps its TEB at `%gs`.
  Open to every subsystem, like the other thread calls; the POSIX runtime
  points `%fs` at each thread's TCB.

Every thread starts with both bases at 0 and sets its own: there is no TLS
argument to `SXN_SYS_THREAD_CREATE`, so a thread must not touch `%fs` or `%gs`
before its first call. `exec` resets them; `fork` copies the calling thread's.
There is no call to read a base back: user code reads its block through a
self-pointer at `%fs:0` / `%gs:0x30`, as POSIX and Win64 both do.

`nativetest` covers it: three threads and the main one each point both bases
at blocks of their own and read them back 2000 times, giving their core away
every 64 rounds, then the refusals. With the swap in `switch_to_thread`
removed, the test fails on one core and on four.

## Slices 20-22: what a console host needs

The first SUN application, the Command Prompt
([CONSOLE.md](../desktop/CONSOLE.md)), runs `/bin/sh` as a separate POSIX
child and talks to it over pipes. Three calls were missing for that; each one
names its closest Win32 counterpart ([SUN.md](../userland/SUN.md#win32-counterparts)).

- **Slice 20 — `SXN_SYS_PIPE_CREATE` (`0x1021`)**: rdi = `int32_t[2]`,
  written with the read end and the write end of a new anonymous pipe, the
  same `create_pipe_pair` a port connection uses. `CreatePipe`. An object
  call, open to every subsystem like the pipe I/O it pairs with. Before it, a
  native process could get a pipe only by connecting to a port.
- **Slice 21 — `SXN_SYS_SPAWN_EX` (`0x1022`)**: rdi = `struct
  sxn_spawn_request` (path, argv, argc, three standard handles, up to
  `SXN_SPAWN_MAX_HANDLES` (4) more and a flags word that must be 0). The child
  gets the standard handles as 0, 1 and 2 (-1 keeps the caller's own) and the
  others as 3, 4, ... in order; nothing else crosses. `CreateProcess` with
  `STARTUPINFO.hStd*` and an inherit list in one request. A handle that is not
  open is `-EBADF`, checked before anything is created. To serve it,
  `create_process_internal` takes a `stderr_fd` next to `stdin_fd` and
  `stdout_fd`; the POSIX spawn still passes -1 there and keeps its behavior.
- **Slice 22 — `SXN_SYS_TERMINATE` reaches descendants.** A process may end
  any process below it in the tree, not only its children: the kernel walks
  the target's parent chain looking for the caller. Having started the tree is
  the right to end any of it, which is what a job object gives Windows. The
  console uses it for Ctrl+C: the foreground job is its shell's children, so
  its grandchildren. An orphan is re-parented to init and leaves the tree of
  whoever started it.

`nativetest` covers all three: a pipe's data, wait readiness and end of
stream; a `stdiochild` that must hold exactly four handles and answers on each
one; a `middle` child whose sleeper the test ends from two generations up,
seen through the middle child's `waitpid`; and the refusals (a closed handle,
an unknown flag, too many handles).

## Slice 19: spawning with stdio only, non-blocking streams

- `SXN_SYS_SPAWN_STDIO` (`0x101f`): `SXN_SYS_SPAWN` whose child gets only the
  caller's stdio, as the POSIX spawn does. A service starting a program it has
  nothing to give must not clone its table into it: a client's event pipe
  write end living on in another process would keep that client from ever
  seeing the service close it. `sessiond` uses it.
- `SXN_SYS_SET_NONBLOCKING` (`0x1020`): rdi = a pipe or device handle, rsi =
  1 or 0. The native read and write already honoured the stream's
  non-blocking mode; this sets it, for every handle to the stream, as POSIX
  `fcntl(O_NONBLOCK)` does. A non-blocking pipe write of a record that fits
  goes whole or not at all.

Both are what a native `windowd` needs: it starts `compositord` and its
selftest's applications, and it never waits on a client's pipe.
`nativetest` covers both, and its `check` now logs the line that failed.

## Slice 18: querying a process

- `SXN_SYS_PROCESS_QUERY` (`0x101e`): rdi = pid, rsi = `struct
  sxn_process_query` -- pid, parent, state (`SXN_PROCESS_RUNNING`, or
  `SXN_PROCESS_ENDED` while waiting for its parent's `waitpid`, with its exit
  code), open handle count and image name. `-ENOENT` for a pid that names
  nothing, a reaped one included.
- Any process may ask about any other: it is what a task list shows, and what
  POSIX `proc_info` already exposes. Native only.

`windowd` needs it to run native: whether a client is still alive, a client's
parent for the shell rule, the name that labels a window it did not start,
and its selftest's handle counts. `nativetest` sees its child running, then
ended with the status it was given, then gone.

## Slice 17: waiting on several handles, streams included

- `SXN_SYS_WAIT_MANY` (`0x101d`): rdi = `int32_t` handles, rsi = count (1..16),
  rdx = timeout. Wait-any: returns the index of the first handle signaled, or
  `-ETIMEDOUT`. The same `begin_object_wait` core as POSIX `wait_many`.
- **Streams are wait targets** (`sx::is_wait_target`), for WAIT_ONE, WAIT_MANY
  and POSIX `wait_one`/`wait_many` alike: a pipe, device or socket opened for
  reading is signaled while a read would not block -- data, or end of stream.
  Level-triggered: waiting consumes nothing, reading does. A write end is
  `-EINVAL`.
- A stream has no signal of its own to wake a parked wait. The kernel's
  recheck of parked processes, already run on every pipe write, every object
  signal and every tick, now completes object waits too -- the path the POSIX
  `poll` already took. So a pipe write wakes the waiter at once; a device
  (keyboard, mouse) within a tick.

This is what a service needs to run its loop on the native API: `windowd`
waits on the keyboard, the mouse, the session's submit event, its port and
the connections that still owe their hello. `nativetest` covers the index,
timeouts, a readable and an ended pipe, the level-triggered rule, the
refusals, and a parked wait woken by another process's write.

## Slice 16: ending a child

- `SXN_SYS_TERMINATE` (`0x101c`): rdi = pid, rsi = exit status. Ends a child of
  the caller through the same `terminate_process` the POSIX `kill` uses, and
  the parent's `waitpid` reports the status it chose. Only the caller's own
  children: having created a process is the right to end it, the closest thing
  to NT's handle with terminate access while there are no process handles. A
  child that already ended is not an error; anything else's pid is `-ECHILD`.
- Native only, like the other lifecycle calls: POSIX has `kill`, with its own
  rules. The user is the session manager, `sessiond`, ending what is left of a
  session (docs/desktop/DESKTOP_ARCHITECTURE.md#the-session-manager-sessiond).

`nativetest` spawns a child that blocks forever, ends it, checks the status
`waitpid` reports, and that the reaped pid and a process that is not its child
are refused.

## Slice 15: ports, handle passing, and POSIX on the native floor

- `SXN_SYS_PORT_CREATE`, `_CONNECT`, `_ACCEPT` (`0x1017`-`0x1019`): a named
  rendezvous point (`object::PortObject`, 16 in the system, names up to 31
  bytes), CSRSS's `\Windows\ApiPort` in shape. Connecting creates two pipes
  (`process::detail::create_pipe_pair`, a kernel core now, not a subsystem's):
  the client gets the write end of one and the read end of the other; the other
  two wait in the port with the client's pid until the service accepts. The
  port is waitable and signaled while connections are pending (waiting does not
  consume; accepting does). Closing the last handle frees the name and drops
  what was never accepted, which the client sees as end of stream.
- `SXN_SYS_PIPE_SEND_HANDLE`, `_RECEIVE_HANDLE` (`0x101a`, `0x101b`): the same
  handle queue as the POSIX `pipe_send_handle`, for native processes.
- **POSIX processes reach the native object calls.** The POSIX dispatcher
  forwards every number in `native_call_open_to_all_subsystems` (handles,
  events, sections, waits, pipe and device I/O, `OPEN_FILE` for reading,
  `OPEN_DIRECTORY` and `READ_DIRECTORY`, ports, the clock, and `LOG`, which
  POSIX's `syslog(3)` is built on) to the native
  dispatcher, as a Win32 process calls ntdll. The lifecycle calls (EXIT, SPAWN,
  WAITPID) and the standalone ones (INFO, GFX) stay native-only: a
  subsystem defines those in its own terms. This is what lets an ordinary
  application find windowd by port. The isolation is unchanged: the kernel
  still knows nothing of POSIX.
- Port names are first come, first served, except the reserved ones: the
  system's service names and everything under `sys.` answer `EPERM` to a
  creator that does not act as the system, and such creators share 8 of the 16
  slots (`ENOMEM` past that). A new system service takes a name under `sys.`
  ([KERNEL_SECURITY.md](KERNEL_SECURITY.md#third-pass-audit-2026-11-04), E3).

`nativetest` covers ports between two native processes (connect by name, a
message each way, an event handed over the reply pipe); `handletest` does the
same from a POSIX process with `fork`, which also proves the forwarding.

## Slice 14: handles, devices and the clock for services

The calls a platform service needs to run without POSIX
([DESKTOP_ARCHITECTURE.md](../desktop/DESKTOP_ARCHITECTURE.md), phase 3):

- `SXN_SYS_CLOSE`, `SXN_SYS_DUPLICATE` (`0x100c`, `0x100d`): on the shared
  handle table, granted access carried over.
- `SXN_SYS_READ`, `SXN_SYS_WRITE` (`0x100e`, `0x100f`): pipes and devices
  only. They sit on the kernel's own cores (`try_pipe_read`,
  `pipe_write_chunk`, `device::read/write`), not on the POSIX translation, and
  park the process as `blocked_read`/`blocked_write` like the POSIX side, so
  the same wakeups serve both. A pipe write up to the pipe's capacity is whole
  or not at all. Files, sockets and the text console came later: a write to a
  `tty` handle, the standard output a shell or `init` hands down, goes to the
  console as the POSIX write does and is logged under the program. `sysinfo`,
  printing on the rescue system's console, is its consumer; reading the
  console is not there yet.
- `SXN_SYS_OPEN_DEVICE`, `SXN_SYS_DEVICE_CONTROL` (`0x1014`, `0x1015`): a
  device by bare name (`gpu0`, `input0`, `serial`, or a numbered `pts/N`
  slave, with no other slash or traversal allowed), then the same control
  requests the POSIX side sends through `ioctl`. With `ptmx`, the PTY
  requests allocate a pair, expose its slave and share its window size;
  reads and writes carry raw bytes across the pair, including nonblocking
  readiness and hangups. The mode controls also carry basic canonical
  editing, echo and newline translation. Linux session ownership belongs
  to SSLX rather than to the SUN descriptor. The `SXN_SYS_GFX_*` block stays as the
  whole-screen path for a simple program; a service driving the hardware uses
  the device.
- `SXN_SYS_CLOCK` (`0x1016`): monotonic nanoseconds.

`nativetest` covers all of them; pipe I/O since slice 20 let it create the
pipes itself, and native `compositord` exercises that path too.

## Slice 12: real PS/2 keys, native apps in the menu

- `windowd --hw-native-test` (scenario `native-hw-smoke`): launches
  `nativewidgets`, focuses its field with one synthetic click, prints
  `NATIVE HW READY`, and from then on drains `/dev/input0` only through
  the production path (`wm_handle_key` to the active client, never a
  direct `route_key`). The host taps `h`, `i`, `Esc` over QMP; the typed
  square going green in the framebuffer proves PS/2 -> driver -> ring ->
  native client, and Esc must close the form (`NATIVE HW PASS`).
- Only the focus click stays synthetic: the pointer already has its own
  driver proof (`pointer-smoke`) and shares the same ring records the
  keys just proved. Pointer motion through `handle_pointer_event` into
  the ring is exercised daily by every POSIX app; no new claim there.
- Launcher: `sdk/nativedemo` and `sdk/nativewidgets` ship `.sxres` with
  `category=Accessories` (`subsystem=native` stays informational, the
  loader trusts EI_OSABI). The scan lists what declares a category, so
  both appear in the menu like any port; `progman --selftest` asserts
  they are listed and keeps rejecting category-less tools such as `ls`.
- `progman-smoke` prepares both native builds before asserting; the
  QMP callback lives in `tools/qmp_native_hw.py` next to the other
  host drivers.

## Slice 11: native widgets, synthetic interaction

- `include/sxn/sxnwidgets.h`: Label, Button and single-line Field over
  `sxnwm.h` with a hand 5x7 font (small enough to delete when a real
  toolkit binds system fonts). Hit-testing, focus, field editing and
  press visuals; no toolkit claims beyond one form.
- `sdk/nativewidgets` is that form: button activations count, typed text
  lands in the field, two state squares turn green, Esc composes the last
  frame and exits 10. Layout margins are shared with the selftest.
- The selftest clicks, types `hi` and sends Esc through the real
  `route_pointer`/`route_key` router paths and samples the squares from
  the framebuffer. Pointer records ride the same ring the key did.
- Still synthetic: the records are fabricated in-test, not read from
  hardware. QMP-driven proof is slice 12 above.

## Slice 10: native input ring, `sxnwm.h` seed

- Transport by binary: `windowd` sniffs EI_OSABI at launch (8 bytes, magic
  plus OSABI) and gives native clients an input ring section on fd 7
  instead of the pipe. No negotiation, no version bump: the v4 structs are
  untouched, the pipe is still created, and POSIX paths never branch.
- `route_event` writes the same 32-byte record to the ring (SPSC, head
  published after the record, drop when full like the pipe) and signals
  the existing wake event. Reset, re-check header AND ring, then wait.
- `include/sxn/sxnwm.h`: attach, full-surface submit, composed wait and
  ring drain over a context struct. Extracted from the demo, used by it:
  substrate first, widgets with a second client.
- `sdk/nativedemo` answers a key with green and exits 10; the selftest
  injects a real `route_key` record and samples green from the
  framebuffer. Pointer records ride the same ring and are ignored.

## Slice 9: first native window, output-only

- `sdk/nativedemo` maps fd 3, paints a marker, publishes one full-surface
  batch and waits for composed, all through `sxn.h`. It never touches fd 4:
  the input pipe stays unread, so input-via-ring is still ahead.
- No `windowd` production change was needed: fork plus dup2 plus exec
  already serves a native binary, and composition never knew the client's
  subsystem. The new `windowd_native_client_selftest` launches it,
  composes it and samples the marker from the framebuffer.
- The v4 structs stay single-source (`savanxp/wm_protocol.h` plus
  `syscall.h`): the native side shares them, only the transport differs.
  (Input arrived in slice 10 above.)

## Slice 8: native IPC proven, windowed client designed

- `sdk/nativetest` now runs a 50-round ping-pong ring over the shared
  section with two manual-reset events: strict alternation, each side
  resets what it consumed, abort on first failure so a broken channel
  fails in seconds. Same shape as a WM submit/retire channel, no new
  syscalls: the slice-7 substrate sufficed.
- Windowed-client design (not built): rendezvous by inheritance. The
  launcher, which already speaks the WM protocol, creates the surface
  plus the wake event and spawns the native child with fixed handle
  numbers (today's `dup2` pattern, via the cloned table); `windowd`
  learns the surface through the launcher's existing channel, as owned
  windows already do. What `windowd` still needs for that: accept a
  pre-created surface for a new client, and signal an event instead of
  the event pipe. That plus the first windowed client is slice 9, with
  visual proof.

## Slice 7: userland surface + native sync/memory

- `SXN_SYS_EVENT_CREATE/SET/RESET`, `SXN_SYS_WAIT_ONE`,
  `SXN_SYS_SECTION_CREATE/MAP_VIEW/UNMAP_VIEW` (`0x1005`-`0x100b`), thin
  over the published `process::` cores. Handles come from the shared
  per-process table, so a spawned child inherits them.
- `include/sxn/sxn.h`: header-only typed wrappers for all 14 SXN
  syscalls, no tool or link change needed. `sdk/nativetest` speaks
  through it (one raw trap kept as a wire cross-check) and now proves
  cross-process sync plus shared memory: event plus section inherited by
  the child, marker answered, event waited, reset plus zero-timeout poll,
  unmap.
- Native spawn clones the caller's handle table (`clone_handles_for_spawn`;
  POSIX spawn still takes stdio only). Found by the test itself: without
  it the child maps EBADF. Per-handle opt-in stays future work next to
  FD_CLOEXEC.
- Deliberately not there: a toolkit, and WM/compositor attachment. A
  windowed native app needs native IPC first (sections plus waits over
  shared rings); that is slice 8, with a real client as proof.

## Slice 6: `sx::` sections/views/waits, handle model decided

- Neutral `sx::` section constructors, view map/unmap (with the W^X and
  mask policy) and wait satisfaction/consumption. The `process::`
  translation keeps flag translation, file checks, fd lookup/allocation
  and clock/parking orchestration. Same errors, same wakes.
- `begin_object_wait` is now a thin orchestrator over
  `sx::try_consume_objects` (>=0 consumed, `-errno` on misuse, `-EAGAIN`
  when nothing is signaled yet).

## Handle model (decided)

One shared integer handle table per process (`Process::handles`, entries of
`{object, granted_access, flags}`), used by POSIX fds today and by native
handles tomorrow. Granted access is enforced at use time; no second table:
two tables would need cross-table lifetime sync for zero isolation gain,
since isolation here comes from per-process tables plus the checks, not
from the integer format. What stays POSIX-flavored and is not renamed:
the 0/1/2 stdio convention, sequential allocation, path/VFS resolution,
signals and `poll`. A native handle table, if it ever differs, arrives as
a second view over the same entries — not as a second mechanism.

## Slice 5: `sx::` sync + native lifecycle

- Neutral `sx::` constructors and signals for events, timers and
  semaphores; the `process::` translation keeps flag translation, access
  masks and handle allocation. Same errors, same wakes.
- `SXN_SYS_SPAWN` (`0x1003`, same register convention as the POSIX spawn)
  and `SXN_SYS_WAITPID` (`0x1004`, pid or -1 plus status address) backed by
  the published `process::` machinery.
- `process::waitpid_child` is the shared core behind both WAITPID paths:
  the POSIX case kept its semantics by calling it, verified by the existing
  wait coverage plus the guest self-spawn.
- `sdk/nativetest` spawns itself with `argv[1] == "child"` (exits 42) and
  checks ECHILD, reaped pid and status on top of the slice-4 checks.

## Verification

```bash
python3 tests/host/smoke_runner_layout_test.py --root .
./build.sh build
./build.sh smoke smoke --smp 4
./build.sh smoke native-test
./build.sh smoke windowd-smoke
./build.sh smoke native-hw-smoke
./build.sh smoke progman-smoke
```

### Existing regular file handles

`SXN_SYS_OPEN_FILE` (`0x1033`) takes an absolute path in `rdi` and desired
access in `rsi`: `SXN_FILE_READ` or 0 for query only. It uses VFS credential
checks and returns an I/O handle for an existing regular file. Directories
return `-EISDIR`, devices and invalid flags/paths `-EINVAL`. `SXN_SYS_READ`
advances its offset, returns partial reads and 0 at EOF; duplicate handles
share that offset. Query handles reject reads. Closing and process teardown
release the object, and open references prevent unmount through the existing
VFS rules. This call is native-only; no POSIX syscall translation is involved.

### Saving small regular files

`SXN_SYS_WRITE_FILE` (`0x1034`) takes an absolute path in `rdi`, a readable
buffer in `rsi` and length (0–4096) in `rdx`. It validates/copies all input
before opening for write, refuses directories (`-EISDIR`) and devices
(`-EINVAL`), and enforces VFS credentials. It creates with mode 0600 when
missing (parent must exist), or retains an existing file's ownership/mode.
Contents are replaced from offset zero; zero length empties the file.
The containing volume is synced before returning 0. Writes/sync can fail
with `-EIO` and may leave incomplete contents; this call does not promise
atomic replacement. The SUN wrapper is `sxn_write_file`; the cursor profile
is its consumer and `nativetest` asserts creation, shrinking, empty files,
validation before mutation and denied writes. This call is native-only.

### Listing directories and streaming writes

Five calls, landed together with the file dialog
([FILE_DIALOG.md](../desktop/FILE_DIALOG.md)) and Log Viewer's Save Log... as
their consumers (VFS-A step 3). All take absolute paths; a relative one is
`-EINVAL`, one longer than 1023 bytes `-ENAMETOOLONG`.

- `SXN_SYS_QUERY_PATH` (`0x103d`): rdi = path, rsi = `struct sxn_file_info`,
  rdx = its size (at least `SXN_FILE_INFO_V1_SIZE`; the call writes at most
  that many bytes, so the struct can grow at the end). Type (file, directory,
  device), size, `mtime`, owner and permission bits, with the write bits
  cleared on a read-only volume. A query open: it needs search permission on
  the directories above and nothing on the node, as `stat`.
  `GetFileAttributesEx`.
- `SXN_SYS_OPEN_DIRECTORY` (`0x103e`): rdi = path. A handle for listing,
  with read permission on the directory checked as for a POSIX `opendir`.
  `-ENOTDIR` for anything that is not a directory, devices included.
- `SXN_SYS_READ_DIRECTORY` (`0x103f`): rdi = handle, rsi =
  `struct sxn_directory_entry` (an `sxn_file_info` and a 256-byte name), rdx =
  its size. 1 per entry, 0 at the end, `-EBADF` for a handle that is not a
  directory. No `.` or `..`. The handle's position is a `vfs::DirCursor`
  (VFS-C slice 5a): an entry removed while listing does not make the
  listing skip another. `FindFirstFile`/`FindNextFile`.
- `SXN_SYS_CREATE_FILE` (`0x1040`): rdi = path, rsi = `SXN_CREATE_NEW` or
  `SXN_CREATE_ALWAYS`. A write handle at offset 0: a missing file is created
  0600 (its parent must exist), an existing one is emptied keeping its owner
  and mode, or refused with `-EEXIST` under `CREATE_NEW`. The type is checked
  before the open that empties it, so a directory is `-EISDIR` and a device
  `-EINVAL` with nothing changed, and a denied write leaves the file intact.
  `SXN_SYS_WRITE` writes to it through `sx::write_file`. `CreateFile`.
- `SXN_SYS_FLUSH_FILE` (`0x1041`): rdi = a file handle open for writing.
  Syncs the file's volume before returning, as `sxn_write_file` does;
  `-EBADF` for any other handle. `FlushFileBuffers`.

`nativetest` asserts each: types and sizes of a fixture, a directory and a
device; a listing of `/system` that finds the fixture and no dot entries; a
6000-byte file written in two pieces, flushed, read back, then replaced by a
3-byte one; `CREATE_NEW` over an existing file; the refusals above; and, as
user 1001, a query through a directory it cannot search and a refused
`CREATE_ALWAYS` that leaves the fixture's size as it was.

File locks ([FILE_LOCKS.md](FILE_LOCKS.md)), owned by the open file:

- `SXN_SYS_LOCK_FILE` (`0x1048`): rdi = a regular file handle open for
  reading or writing, rsi = offset, rdx = length (not 0), r10 =
  `SXN_LOCK_EXCLUSIVE` and `SXN_LOCK_FAIL_IMMEDIATELY`. Shared unless
  exclusive; an exclusive range conflicts with every other lock over it, the
  same open file's included. Waits for the range to free, or `-EAGAIN` at
  once. `-EBADF`, `-EINVAL` (no length, past 2^64, unknown flags),
  `-ENOLCK`. `LockFileEx`.
- `SXN_SYS_UNLOCK_FILE` (`0x1049`): rdi = handle, rsi = offset, rdx =
  length, exactly a range the open file locked; `-ENOENT` when it holds none
  there. The open file's last handle releases whatever is left.
  `UnlockFileEx`.

`nativetest` asserts the conflicts between two opens of one file, shared
ranges, the exact-range unlock, a duplicate as the same owner, the release
with the last handle, a second thread waiting until the unlock, and the
refusals.

Random bytes ([RANDOM.md](RANDOM.md)), from the kernel's CSPRNG:

- `SXN_SYS_RANDOM_BYTES` (`0x104A`): rdi = buffer, rsi = length (at most
  `SXN_RANDOM_MAX`, 4096), rdx = flags (0). The length, `-EAGAIN` while the
  generator is unseeded, `-EINVAL`. Never a weaker fallback.
  `BCryptGenRandom`.
- `SXN_SYS_RANDOM_STATUS` (`0x104B`): rdi = `struct sxn_random_status*`:
  seeded, `SXN_RANDOM_SOURCE_*`, credited bits waiting, reseeds.

`nativetest` checks both on a seeded machine; `nativetest random-unseeded`
runs on one with no source (`smoke random-unseeded`).

- `SXN_SYS_CLOCK_STATUS` (`0x104C`): rdi = `struct sxn_clock_status*`:
  whether the date can be believed (`valid`), where it came from
  (`SXN_CLOCK_SOURCE_NONE`/`RTC`/`SET`), why not (`SXN_CLOCK_NO_DATE`,
  `BEFORE_FLOOR`, `AFTER_CEILING`), the date and the floor. What TLS checks
  certificate dates against ([TIME.md](TIME.md#can-the-date-be-believed)).
  `nativetest` checks it on QEMU's RTC; `date-smoke` checks it through POSIX
  as the date is set, set stale and restored.
- `SXN_SYS_DELETE_PATH` (`0x104D`): rdi = absolute path. Deletes a file, not
  a directory, and syncs its volume; a handle still open to it keeps what it
  had. `0`, `-ENOENT`, `-EISDIR`, `-EINVAL` (relative), `-EACCES`, `-EROFS`,
  `-EBUSY`. `DeleteFile`; the POSIX `unlink` underneath. Web Viewer deletes a
  download's `.part` with it; `nativetest` checks a file, a missing one, a
  directory and a relative path.
