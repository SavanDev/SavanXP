# Block writeback

Writes to a physical disk do not happen in the syscall that makes them. The
block layer copies them into a queue in kernel memory and returns; the queue
reaches the disk later, in small pieces, while the CPU has nothing else to do.
This page is why, how the order is kept, and what it costs in durability.

The code is in [`kernel/block.cpp`](../../kernel/block.cpp); the API is in
[`include/kernel/block.hpp`](../../include/kernel/block.hpp).

## Why

The kernel is non-preemptible: a syscall runs with interrupts off from entry to
exit, and the storage drivers poll the device to completion inside it
([`SMP_ROADMAP.md`](../roadmaps/open/SMP_ROADMAP.md)). Any disk write therefore froze the whole
system, cursor and audio included, for as long as the device took, and on QEMU a
device flush is an `fsync` of the image on the host. Quitting Doom from its menu
spent 247–293 ms frozen inside the write syscalls even after the journal work in
[`SXFS_JOURNAL.md`](../fs/SXFS_JOURNAL.md).

Making the drivers interrupt-driven would not help by itself: a syscall cannot
sleep on its kernel stack here, and an SxFS commit is several dependent writes.
The queue moves the device time out of the syscall instead, and hands it out in
pieces small enough that the scheduler gets the CPU back between them.

## The contract

| call | returns when |
| --- | --- |
| `block::write_cached` | the data is copied into the queue |
| `block::flush` | an ordering point is queued: nothing issued after it reaches the disk before everything issued before it |
| `block::sync`, `block::sync_all` | the whole queue is on the medium and every disk flushed |
| `block::write` | `write_cached` + `flush` + `sync`: durable |
| `block::read` | the device data with every queued write laid over it, oldest first; a small read may be answered by the read cache, which holds the same bytes |

Only devices whose `DeviceOps::deferred_writes` is set queue: the physical disks
(`ahci`, `ata`, `virtio-blk`). A partition forwards to its disk, which queues; a
ramdisk is memory and is written through.

Slots can be removed (`block::unregister_device`), when Disk Management makes
`partition::rescan` read a disk's table again. Only partitions are ever removed,
and their writes are queued under their disk's index, so no queued record
names a slot that goes away; `unregister_device` refuses one that does
anyway, and the rescan drains the queue first. A removed slot's index is
reused; its id (`DeviceInfo::id`) never is.

## Keeping the order

The queue is one FIFO of records for every disk. A record is a write, with its
data copied in, or an ordering point. Records reach their disk in queue order,
and an ordering point becomes a device flush (skipped if the disk took no write
since its last flush). So the medium receives exactly the sequence a
synchronous caller would have produced, with the same flushes between the same
writes, only later. Every crash-safety argument made against synchronous
ordering points, like the journal's, holds unchanged.

What changes is **durability**: a write is safe once the queue reaches it, not
when the syscall returns. A power cut loses the tail of the queue and never
reorders it. `SYS_SYNC` (and the `sync` command), and power-off or reboot by
any path, including the power button ([`POWER.md`](POWER.md)), wait for the queue. On QEMU, closing the window kills the guest without
either; the idle drain usually empties the queue within milliseconds of the last
write. If it did not, the image is consistent but may have a pending journal,
which the host tools refuse (`sxfs_sync` leaves the image untouched); one boot of
the guest replays it.

POSIX `SYS_SYNC` queues filesystem ordering points and captures a monotonic
writeback ticket, then parks only the calling thread. The existing POSIX parked
request hook completes it when that frontier is durable or reports `EIO` if the
queue fails. Later writers do not extend an earlier caller's frontier. A failure
after a completed ticket does not retroactively invalidate that ticket. Shutdown
and explicitly synchronous kernel callers retain the blocking drain operation.
The sync request stays in POSIX per-thread state, outside common process layout.

The native calls that promise their change is on the disk before they return
(`SXN_SYS_WRITE_FILE`, `FLUSH_FILE`, `MAKE_DIRECTORY`, `RENAME_PATH`,
`DELETE_PATH`, `DELETE_DIRECTORY`) wait the same way: `fs::sync_deferred` on
the volume, a checkpoint, and the thread parked on its ticket
(`WaitReason::writeback`), which the tick's recheck of parked threads completes.
They used to drain the queue inside the call with the kernel lock held: a rename
held it 90-590 ms on a hard disk, 3.1 s once, and every core waited. The change
is visible to other programs while its caller waits, as after a POSIX `rename`
and before its `fsync`. With no idle core and no read, only the tick's forced
step moves the queue, so a save on a busy machine can take longer than before.

SxFS's deferred sync queues clean superblocks/journal headers in their existing
order; FAT queues its device ordering point. Filesystem formats and the normal
persistent-image build policy are unchanged. Kernel `memcmp` compares complete
unaligned words before its bounded byte tail, returning the first unsigned-byte
difference; it never reads beyond the requested region. This limits metadata
diff-scan time in unoptimized builds while retaining normal byte semantics.

## The read cache

Nothing used to cache reads: a 64-byte read of an ELF section header was a
device request, and the same sector read twice paid twice (a VM exit each
time under QEMU). `block::read` now keeps 2048 sectors (1 MiB, static) in a
direct-mapped cache, for the devices that queue their writes.

- **Small requests only.** A read of up to 8 sectors is answered from the
  cache when it holds all of them, and fills it otherwise. Longer reads are
  bulk file data: they go to the device and leave the cache alone, so a large
  file does not evict the directory blocks and headers the cache is for. That
  depends on callers asking for whole runs: `sx::read_file` reads files in
  pieces of up to 64 KiB, where 256-byte pieces made every sector of a file a
  one-sector miss.
- **One sector, one copy.** A partition forwards to its disk, so its reads and
  writes use the disk's slots under the disk's LBAs. A sector reached through
  the partition and through the whole disk is the same slot.
- **Coherence is one rule: a slot holds the newest bytes issued for its
  sector**, queued or landed. Every write to such a device goes through
  `write_cached`, which refreshes the slots it covers before returning (and
  takes new slots only for a small write); a miss fills its slots from the
  device with the queue laid over the result. A hit therefore never needs the
  queue, and can never be older than what an uncached read would return. The
  order in which writes reach the medium is untouched: the cache is not on the
  write path.
- **A slot dies with its device.** Registering or removing a device index
  drops its slots. A write-through that fails (no heap for the queue copy)
  drops them too, since the device may then hold either copy.

`block::read_cache_stats()` counts hits and misses.

## Draining

- **Idle.** The idle task is a user-mode loop of `SYS_YIELD`. When nothing else
  is runnable, the yield handler runs one step instead of halting, and
  returns. A step is one device command: up to 128 sectors (64 KiB) of
  adjacent writes merged from consecutive records, or one device flush. On
  the way back to user mode interrupts are enabled again, so a process that
  became runnable gets the CPU after at most one step.
- **Outside the kernel lock.** On an SMP machine only the application
  processors' idles step, and each waits for its device command with the
  kernel lock released (`block::begin_writeback_step`, `run_writeback_step`
  under `smp::run_without_kernel_lock`, `finish_writeback_step`), so the other
  cores' system calls no longer wait for the disk (SMP slice 5.2,
  [SMP_ROADMAP.md](../roadmaps/open/SMP_ROADMAP.md#what-storage-under-the-lock-sounds-like)).
  - The command is chosen and its result applied under the lock. Between the
    two its records stay queued, so reads still see them, and the bytes the
    device is given are the record's own or the step's staging buffer, which
    nobody else touches meanwhile.
  - Only the device is busy. Every path that calls into a driver under the
    lock (a read that misses the cache outside a system call, a
    write-through, `sync`, a writer over the budget, power-off) settles the
    command first; a read from a system call waits for it without the lock
    ([below](#reads-outside-the-kernel-lock)). Settling it spins until
    the device answers and applies the result itself. That wait is one
    command long, and ends on its own: the core running the command has its
    interrupts off and needs nothing from anyone.
  - Another idle core that finds a command still running leaves it alone and
    halts: it is not a path that needs the driver, and settling would be the
    same wait under the lock. With four cores that wait was 5.6 s of `YIELD`
    holds during a 4 MB copy.
  - The BSP does not step on an SMP machine: it would wait with interrupts
    off, and its tick is the clock, the sleepers' wakeups and the polled
    devices. A machine with one core steps under the lock, as before.
  - What a driver prints meanwhile is held back and written once the lock is
    taken again (`console::begin_deferred_output`).
- **Age.** If no CPU goes idle (a process that never sleeps), the timer tick on
  the bootstrap core does one step every 100 ms once the oldest record is a
  second old and no other step has moved the queue for a second, under the
  lock. It skips while a command is in flight. An old record alone is not
  starvation: an idle core stepping a slow disk leaves the oldest record aging
  between commands, and a step forced in that gap took the idle core's next
  command and ran it in the tick, interrupts off, for as long as the disk took
  (232 ms for a flush on a loaded host). The timer's own steps do not count as
  progress, so a queue only the timer drains keeps its 100 ms pace.
- **Room, at the door.** Once 4 MiB are queued, a system call that may reach
  storage (any call its subsystem has not declared storage-free, the same list
  as [below](#reads-outside-the-kernel-lock)) parks at the door before it
  starts (`WaitReason::queue_room`, `block::storage_callers_should_wait`), and
  the tick lets it start again from its `syscall` once the queue is back under
  2 MiB (`storage_callers_may_resume`). Meanwhile the idle cores drain it
  without the lock, so a fast writer is slowed to the disk's pace with the
  other cores still running. Readers and openers park with it: the door cannot
  tell a write from a read, and they would have waited behind the writer's
  drain before. A queue whose device failed parks nobody. Known limit: with
  every core busy and no read, only the tick's forced step moves the queue, as
  for a parked `fsync`.
- **Budget.** The queue holds at most 8 MiB. A writer that would exceed it
  drains the queue itself, under the lock, until its data fits. With the door
  parking callers at 4 MiB this is the fallback for one call that queues more
  than the 4 MiB between the two; before the door did, an SxFS v3 root reached
  it on every large copy (each 16 KiB write commits), holding the lock 50-110
  ms a call ([SMP_ROADMAP.md](../roadmaps/open/SMP_ROADMAP.md), slice 5.2).
- **No heap.** A write whose copy cannot be allocated drains the whole queue
  and goes through directly, which keeps the order because nothing is left in
  front of it.

## Reads outside the kernel lock

A read that misses the cache waits for its disk too, and before SMP slice 5.2
it did so with the kernel lock held, so every core stopped for the length of
the device command. Now a read of a disk that queues its writes waits without
the lock when it comes from a system call on an SMP machine; elsewhere (boot,
the tick, one core) it waits under it as before. A disk that writes through
may ask for the same with `DeviceOps::unlocked_reads` and
`DeviceOps::unlocked_writes`: a USB stick sets both ([below](#usb-sticks)).
Such a disk gets no read cache and its writes remain synchronous (written
through), but reads, writes and flushes all wait outside the kernel lock.

- **The read owns storage while it waits.** `block::read` asks the kernel
  (`block::set_unlocked_wait`, installed by `process.cpp`), which releases the
  lock around the device command (`smp::run_system_call_without_kernel_lock`,
  interrupts still off) and takes it back. The read's system call may be
  halfway through the VFS, SxFS, FAT, or an ELF load, so for that long
  `block::waiting_unlocked()` is true and nothing else may run storage code.
- **The doors keep everyone else out.** A system call is checked at the door,
  before it has done anything: unless its subsystem lists it as storage-free
  (`subsystem::register_storage_free`), it parks (`WaitReason::storage`) with
  its `rip` moved back over `int 0x80` or `syscall`, and starts again from the
  beginning when the read ends. The lists hold what the desktop and audio call
  in steady state: sleeping, the clock, waits and events, `poll`, sockets,
  the display, accepting on a port, the process table, a thread's segment
  bases, a pipe's non-blocking flag, and reads, writes, requests and closes on
  a handle that is no file, whose object a sibling's read may be using
  (`process::handle_avoids_storage`; `/dev/power` reaches storage and is out).
  The Linux subsystem registers none: its calls all park.
- **The other ways in wait too.** The idle neither steps the writeback queue
  nor services USB (`umass` registers disks); the tick does no forced step.
  The last release of a volume's node calls its driver, so `vfs::release`
  keeps that reference and queues it; a power-button press that means
  shutdown waits (`power::run_deferred`). Both run at the next point where no
  storage code is halfway through anything: a system call's door or the BSP's
  tick with no read waiting. The VFS's trim, which relies on nobody holding
  an unretained node, is skipped while a read waits. Page faults never reach
  storage: file sections are read when they are created.
- **The device.** A writeback command another core is running ends first: the
  read spins, without the lock, until its `done`. With none running, and a
  sync waiting (`writeback_checkpoint`) or the oldest record as old as the one
  the tick forces a step for, the read carries one command itself: prepared
  under the lock, run before its device read, completed when it has the lock
  again. Nobody else steps the queue while a read owns storage, so without
  this a process that reads without a pause starves every sync. No other
  command is begun while the read waits, so the queue the read lays over the
  device data afterwards is the one its device read saw. If the kernel refuses
  to wait here, the prepared command is dropped and its records stay queued.
  A partition forwards to its disk's read, which does all this; only disks
  with `deferred_writes` or `unlocked_reads` take this path.
- **What became visible.** A thread is `ready` from `allocate_thread`, before
  its creator gives it a context; a spawn that waits for its image in that gap
  let another core resume a thread with no context. `runnable_here` now
  refuses a thread without one. A process slot is `alive` from the start of
  its spawn: nothing a storage-free call or another door does creates or ends
  a relationship with a process that has no runnable thread yet, which is
  what keeps that gap harmless. A spawn's start directory is set once the
  child can run, so its lookup reads under the lock (`set_spawn_directory`).

### USB sticks

`umass` writes through: a stick can be pulled out, and writes held in memory
would be lost with it ([REMOVABLE_MEDIA_ROADMAP.md](../roadmaps/open/REMOVABLE_MEDIA_ROADMAP.md)).
Its reads, writes and flushes take the unlocked-wait path all the same
(`unlocked_reads`, `unlocked_writes`), since a root on a stick read under the
lock for hundreds of milliseconds at a time on real hardware
([SMP_ROADMAP.md](../roadmaps/open/SMP_ROADMAP.md#usb-sticks)).

- **The active storage core drives the controllers alone.** Bulk-Only waits by
  polling the host controller, and the wait drains the controller's events,
  the HID reports and port changes of other devices included, whose callbacks
  only record them. Nothing else may touch a controller meanwhile: their
  event rings and transfer state have no lock. So while
  `block::unlocked_read_context()` names a stick (`usb::storage_reading_unlocked`)
  during an unlocked read, write or flush,
  the tick's `usb::poll`, the idle's `usb::service` and RNDIS's transmit and
  receive do nothing, and pick up what was recorded once the read ends.
- **Removal during the read** is seen by the transfer, which fails or times
  out and returns an error; the detach itself runs from `usb::service`, after
  the read.
- **Writes** go to the stick from `write_cached` under the lock, as before;
  moving them out is item K-9 of
  [POLISH_ROADMAP.md](../roadmaps/open/POLISH_ROADMAP.md#2-the-kernel-lock-slice-52).

## Failure

A background write or flush that fails is not skipped: dropping it and going on
would let later records land without it, which is the one thing the order
promises not to allow. The disk is marked failed and logged once
(`block: <disk>: background write failed`), its records stay queued, the idle
loop stops trying, and every later write, flush or sync for that disk fails, so
the filesystem reports the error to whoever writes next.

## What it measured

QEMU under KVM, image on a rotational host disk.

| | write syscalls | background | longest step |
| --- | --- | --- | --- |
| Doom's quit, IDE | 13 ms (was 293) | 308 ms in 46 steps | 35 ms |
| Doom's quit, AHCI | 9 ms | 166 ms in 46 steps | 24 ms |
| Doom's quit, virtio-blk | 8 ms (was 247) | 207 ms in 46 steps | 24 ms |

| `progman-smoke`'s 390 KB copy, as the program sees it | before | after |
| --- | --- | --- |
| IDE | 4.7 s | 289 ms |
| AHCI | 6.1 s | 148 ms |

The longest step is a device flush: the system still stops for that long, once
per step, but no longer for the whole operation.

## Tests

`tests/host/block_writeback_test.cpp` runs `kernel/block.cpp` against fake disks
that log every command: deferral and read-through, order and flushes at ordering
points, merging and splitting, durability of `write`, the budget, a failed write
stopping the queue, write-through for memory and partitions, the age-based
drain, a step split around its device wait (the tick leaving it alone, a
read settling it, a failure in it stopping the queue, a second idle core leaving
it running), a read waiting without the lock (owning storage, no command begun
meanwhile, the queue laid over the device data, a command another core ran
completed afterwards, the kernel refusing), a written-through stick read
without the lock and left out of the cache, a read carrying one command when a
sync waits, and the read cache: repeated reads that do not reach the disk, a
queued write seen through the cache before and after it lands, large reads and writes
bypassing it, the slots a partition shares with its disk, and a new device at
a reused index starting cold. The SxFS power-cut cases in `sxfs_volume_test` cover the ordering points
the filesystem places.
