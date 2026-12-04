# Native heap

> **Status: built (2026-10-20).** A native program has the whole heap: the
> allocator every program shares, with its page source on SXN
> (`system/runtime/sxn_runtime.c`). `native-test` holds several MiB across
> arenas at once.

A native program (`EI_OSABI` 0x53, [NATIVE_APPS.md](NATIVE_APPS.md)) has no
POSIX calls. The platform services (`compositord`, `windowd`, `sessiond`) got
by without a heap; SXGFX bitmaps, SXGUI-C and anything that builds a list at
run time do not. This document is how `malloc` came to native programs.

## What there is

One allocator serves every program, in `subsystems/posix/sdk/v1/runtime/posix.c`
(`sx_malloc` and the rest, aliased to `malloc`, `free`, `realloc`, `calloc`,
`aligned_alloc`):

- First fit over a list of the free blocks of every arena, the most recently
  freed first, split on allocation, coalesced on free, 16-byte alignment
  (`max_align_t` on x86-64). The blocks of each arena also stay in a list in
  address order, which is what coalescing walks. A free block's two links live
  in its own payload, so the list costs no memory.
- `malloc` looks only at free blocks, so its cost follows fragmentation, not
  the number of blocks in use. Until 2026-11-22 it walked every block, in use
  or free, and a program holding many small allocations paid for all of them
  on each call. Web Viewer's engine test, with a DOM of 4000 elements, took
  100 s in the guest to style a page and now takes under a second
  ([WEBVIEWER_ENGINE.md](../desktop/WEBVIEWER_ENGINE.md#known-costs)).
- A **bootstrap arena** of 256 KiB in the BSS (`SX_HEAP_SIZE`). It needs no
  system call: the kernel maps the BSS at exec.
- Then **arenas** from the **page source**, growing geometrically from 1 MiB
  to 64 MiB each (`SX_ARENA_MAX_BYTES`, the kernel's largest section), so a
  large heap takes few of them. Their number has no limit of its own: the heap
  grows until the page source refuses. It used to stop at eight, which a
  fragmented Xash3D campaign used up with memory to spare
  ([SYSTEM_LIMITS_ROADMAP.md](../roadmaps/open/SYSTEM_LIMITS_ROADMAP.md#process-memory)).
  An arena that becomes entirely free goes back to the page source; the
  bootstrap arena never does.

The page source is two functions (`savanxp/libc.h`):

```c
void* sx_heap_pages_map(size_t bytes);           /* zeroed, private, read-write, or 0 */
void sx_heap_pages_unmap(void* base, size_t bytes);
```

`bytes` is a multiple of 4 KiB; unmap gets exactly what one map returned. The
runtime's definitions are **weak**: an anonymous section is created, mapped
with a private view and its handle closed (the view keeps the section alive
and costs no descriptor), and unmapped on release. They sit apart from the
allocator so that a program defining the same two functions strongly replaces
only them, and the allocator stays one.

## Threads

The heap is shared by every thread of a process and guarded by one lock,
`g_heap_lock` in `posix.c` (`sx_lock_acquire`, `runtime/pthread.c`). The lock
costs nothing until the process creates its first thread: `pthread_create`
and `sxn_thread_create` both set `sx_threads_started` before the thread
starts, and from then on every `malloc` and `free` takes it. stdio's lock
works the same way.

The lock is recursive, so it records its owner. A POSIX program's threads
have a TCB at `%fs` and the owner is its address. A native program's `%fs` and
`%gs` are its own (Win32 keeps its TEB there, `sx_tls_init` leaves them
alone), so there the owner is the kernel's thread id, `sxn_thread_current_id`:
one system call per lock, paid only by a native program that has threads.

Until 2026-12-03 only `pthread_create` turned the locks on. A native program's
threads ran the allocator unguarded, and Web Viewer, whose picture threads
download and decode while its UI thread styles a page, crashed now and then
inside libcss on a computed style the heap had already handed back. The case
in `nativetest` (`test_thread_heap`: four threads, each checking the blocks
it filled before freeing them) failed in `sx_split_block` before the change.

## What a native program had before

Every static program links `posix.c` -- native ones too: its call-free parts
(`snprintf`, string functions) are what they use. So the allocator was already
there, and the bootstrap arena worked in a native process: no system call is
involved. The first arena it asked the page source for failed, because the
weak definitions issue POSIX `section_create`, which is `ENOSYS` from a native
process, and `malloc` returned 0: about 256 KiB and not a byte more.
`nativetest` asserted exactly that before the native page source existed, and
asserts the opposite now; a native program that ends up linking the weak
definitions instead fails it with the 1 MiB block refused.

## The native page source

The same operations exist on the native API, with the same flag values:
`sxn_section_create`, `sxn_map_view` with `SXN_VIEW_PRIVATE`, `sxn_close`,
`sxn_unmap_view`. The native definitions of the hook are those four calls and
nothing else.

**Where they live:** the native runtime unit, `system/runtime/sxn_runtime.c`,
compiled into every native target -- `savanxp_program(... NATIVE ...)`, which
`savanxp_system_service` uses, and `tools/build-user.sh --native` for external
ones -- and into nothing else. Being strong, its definitions win over the
runtime's weak ones at link time; the runtime is an object library, not an
archive, so a strong definition is the only way to replace one of its
functions. It is the place for the rest of the native runtime as it is
needed.

**The process's end is the second hook.** `exit()` calls `sx_process_exit`,
weak in the runtime with POSIX `EXIT` and strong in `sxn_runtime.c` with
`sxn_exit`. Every way the runtime ends a process goes through `exit()`:
`crt0` when `main` returns, `_exit`, `abort`, a failed `assert` and
`__stack_chk_fail`. In a native process, POSIX `EXIT` is `ENOSYS`: before
the hook the call came back, the `hlt` after it raised #GP in ring 3, and the
process ended with status 141 whatever it had asked for. `nativetest` checks
that returning from `main`, `exit` and `__stack_chk_fail` give their own.
`exit()` first runs the `atexit` handlers, newest first (up to 32); `_exit`,
`abort`, `assert` and `__stack_chk_fail` go to `sx_process_exit` without
them.

**The C library's platform is the third set of hooks.** Every libc function
that needs the date, the time since boot, a sleep, randomness, the pid or the
identity reaches it through six hooks (`savanxp/libc.h`):
`sx_clock_epoch_seconds`, `sx_clock_monotonic_ns`, `sx_clock_sleep_ms`,
`sx_entropy_fill`, `sx_process_id` and `sx_identity_query`. Weak and POSIX in
the runtime; in `sxn_runtime.c`, `sxn_system_time`, `sxn_clock_ns`, a timed
`sxn_wait_address`, `sxn_random_bytes`, `sxn_info` and `sxn_query_identity`.
Before them `time()` in a native program fell back to the uptime, and
`getentropy`, `getpid` and `nanosleep` failed, all on `ENOSYS`. They are what
lets one shared library -- OpenSSL, which asks the program for `time`,
`gettimeofday` and `getentropy` -- serve both subsystems. `nativetest` checks
each against the native call; `atexit-order` and `atexit-abort` check the
handlers.

`gettimeofday` and `clock_gettime(CLOCK_REALTIME)` are the date, as POSIX
says, not the uptime they used to return: the clock's second carried by the
monotonic clock, so it has a sub-second part and does not step back within a
second; it follows the date again when someone sets it more than two seconds
away. Every other clock id is the time since boot.

Not chosen:

- **Falling back to SXN when the POSIX call returns `ENOSYS`.** It works with no
  build change, but it puts a subsystem test inside the POSIX runtime, and a
  POSIX program that someday gets `ENOSYS` there for another reason would
  silently switch APIs.
- **A second allocator for native programs.** Two allocators to keep correct
  for one difference of four calls.
- **A header-only hook in `include/sxn/`.** The native SDK headers are
  `static inline`; a weak symbol is replaced only by an external definition,
  which needs a real translation unit.

## Budget

- **Views:** 256 per process (`kMaxSectionViews`, [SECTIONS.md](../kernel/SECTIONS.md)).
  The heap takes one per arena: about 7 for 100 MiB, then one per 64 MiB.
  `windowd` maps about 25 with every slot full (client surfaces, input rings,
  the window list, the display, its own surface, the scene).
- **Section objects:** 512 system-wide (`kMaxSectionObjects`), one per arena.
  A process whose heap reaches gigabytes takes a large share of them; that the
  pool stays fixed while the heap does not is the kernel's open limit
  ([SYSTEM_LIMITS_ROADMAP.md](../roadmaps/open/SYSTEM_LIMITS_ROADMAP.md#process-memory)).
- **Memory:** a section's pages are allocated and zeroed when it is created, so
  an arena costs its whole size at once (1 MiB for the first). The bootstrap
  arena is resident in every static program, native or not, as it already is.
- **Descriptors:** none kept; the handle is closed once mapped.

## Steps

1. **The hook.** Done: `sx_heap_pages_map`/`sx_heap_pages_unmap`, weak in
   `posix.c`, the allocator calling only them.
2. **Prove the old limit.** Done: `nativetest` allocated inside the bootstrap
   arena and expected 0 past it, the baseline the next step changed.
3. **The native page source.** Done: `system/runtime/sxn_runtime.c`, wired into
   native targets in CMake and in `build-user.sh --native`. `nativetest` holds
   64 KiB, 1, 3 and 6 MiB at once, each with its own pattern, frees them with
   its descriptor count unchanged, then allocates and frees 2 MiB 24 times.
   That an emptied arena really goes back to the kernel is the allocator's
   (`sx_arena_release`, unchanged and shared with POSIX); `native-test` cannot
   see it, since `SXN_SYS_PROCESS_QUERY` reports no view count and an arena
   kept would simply be reused.
4. **Use it.** The first consumer is whatever moves next onto the native API;
   [DESKTOP_ARCHITECTURE.md](../desktop/DESKTOP_ARCHITECTURE.md) names the
   desktop and Program Manager once they have files.
