# Drivers, Plug and Play, and Device Manager

> **Status: open.** Native drivers, per-class registries and USB hotplug exist.
> **D1 and the initial D2 window landed 2026-11-24**: the hardware inventory
> ([DEVICE_INVENTORY.md](../../kernel/DEVICE_INVENTORY.md)) and a read-only
> Device Manager ([DEVICE_MANAGER.md](../../userland/DEVICE_MANAGER.md)).
> **D3 closed 2026-12-13**: exclusive PCI ownership, several instances per
> driver, resource claims, the start/quiesce/stop contracts
> ([DRIVER_LIFECYCLE.md](../../kernel/DRIVER_LIFECYCLE.md)) with the RTL8139,
> the AC'97, every virtio driver, ATA, AHCI, NVMe, HD Audio and the four USB
> host controllers on them, a stop refused while a device has holders, and
> `recover` on every one of them. What it left open moved to the phase that
> needs it ([where each went](#d3--instance-binding-resources-and-lifecycle)).
> **D4 core contracts landed 2026-12-25 (AC'97 migrated 2026-12-26)**: bus-DMA
> (`dma::Context`/`Buffer`/`Mapping`, IOVA allocator, failed-quiesce retention;
> RTL8139 and AC'97 migrated), async request state machine (`io::Queue`,
> `io::wait_for_request`, `Holder::request`/`callback`) and draining stop
> (`lifecycle::request_stop_wait`), with host tests (`dma-test`,
> `io-request-test`) and QEMU smokes (`dma-io-smoke`, `dma-io-iommu`,
> `dma-io-iommu-intel`, `lifecycle-ac97`, `ac97-stream`).
> **D5 core contracts and kernel wiring landed 2026-12-25/26**: generation-based
> device change notifications (`pnp::EventRing`, `SXN_SYS_DEVICE_EVENTS`,
> `sxn_device_events`), central PCI matching (`pnp::DriverRegistry` wired into
> all 17 kernel PCI probes via `kernel/pnp.cpp`), surprise removal
> (`Subject::remove` implemented across all 16 lifecycle drivers and exercised
> by `lifecycle-selftest`), `Holder::handle` reference tracking on open VFS
> volume files and `/dev/audio0` + `/dev/gpu0`, and device-gone volume teardown
> (`fs::release(..., device_gone=true)` in `storage::forget_disk` so removed
> SxFS/FAT media detaches without requiring a write once handles close).
> Verified by `pnp-test`, `fs-registry-test`, `native-test`, `lifecycle-*`, and
> `usb-hotplug-smoke`. Extended mounted-volume hotplug soak under load remains
> open.
> **D6 management actions landed 2026-12-25**: privileged `SXN_SYS_DEVICE_MANAGE`
> (`sxn_device_manage`: rescan, disable, enable, restart, eject) enforcing system
> credentials, boot-path protection, and holder checks via `lifecycle::control_device`,
> plus "Scan for hardware changes" and disabled-state display in Device Manager.
> Power transitions (suspend/resume) remain deferred until consumers and hardware exist.
> **D7 software qualification completed 2026-12-25**: all 116 host tests
> (`100%`, 5 Win32 fixture tests skipped without `SAVANXP_WIN32_FIXTURES`),
> `./tools/verify_doom_persistence.sh` (`PASS`), and QEMU smokes (`smoke`,
> `native-test`, `devmgmt-smoke`, `sxgui-smoke`, `usb-hotplug-smoke`,
> `lifecycle-rtl8139`, `dma-io-smoke`, `iommu-amd-on`, `iommu-intel-on`,
> `iud-rtl8139-confined-intel`, `iud-f3-soak20`) passed. Physical-hardware
> checks (RTL8168 cable/lifecycle H-2, Intel VT-d metal, VirtualBox virtio
> queue check, and power transitions) remain tracked as hardware-only follow-ups.
> The application is a SUN program
> inspired by Windows XP's Device Manager; it does not depend on the Win32
> subsystem, MMC or Windows driver compatibility.

The goal is a common foundation for discovering hardware, binding drivers,
owning resources, submitting I/O and safely removing devices. Preserve the
existing class interfaces for blocks, display, audio, network and input. Share
identity and lifecycle mechanisms underneath them instead of making each new
driver implement its own version of Plug and Play.

## Current implementation

Drivers are compiled and linked into the kernel by `CMakeLists.txt`, registered
explicitly during `kernel/kernel_main.cpp`, and selected/enumerated through
interfaces of function pointers. There is no runtime driver-module loader or
external driver ABI. The hardware inventory (D1) lists every instance with its
parent and the driver using it, and since D3 it also decides who owns a PCI
function and the ranges inside it: a driver claims before it touches the
hardware, and a second driver is refused. Each driver still finds its own
device; nothing binds drivers to instances from a central match table.
`device::Device` is the small
read/write/ioctl/close interface used to publish `/dev` nodes, not a global
hardware manager. A device whose answers depend on the descriptor gets one
word of per-descriptor state through its `ioctl_state` and `can_read_state`
hooks ([CLIPBOARD.md](../../desktop/CLIPBOARD.md#following-changes)). Not every hardware instance has a `/dev` node, and a class
node can aggregate several hardware instances.

| Layer / class | What exists |
| --- | --- |
| PCI | Boot-time enumeration into a flat table of 256 functions; IDs, class codes, BAR/capability helpers and configuration-space access |
| ACPI and architecture | uACPI namespace/routing integration, IOAPIC/legacy IRQ registration, MMIO mappings and `arch::` operations; parts remain PC/x86-shaped |
| Shared virtio transport | Modern virtio-pci configuration, feature negotiation, queues and MSI-X support shared by net, block, GPU, input and sound |
| Storage | All registered enumerators run; AHCI, ATA, NVMe, virtio-blk, ramdisk, USB storage and partition devices coexist; block writeback is class-specific |
| Display | One selected backend by priority: virtio-gpu or the boot framebuffer |
| Audio | Multiple backends/instances, separate playback/capture defaults and endpoints: virtio-sound, AC'97 and HDA/azalia |
| Network | One selected NIC by priority: virtio-net, RTL8139 or the RTL8111/8168 family |
| Input | PS/2, virtio-input and USB HID report through the input core, with selection/coexistence policy |
| Filesystems | SxFS/FAT register format drivers; filesystem lookup, lifetime and mount contracts have their own VFS roadmap |
| Driver execution | Kernel-resident, with mixed IRQ/polling paths; storage and USB mainly poll, while PS/2, RTL8139 and virtio-gpu have interrupt paths |
| DMA | Physical/contiguous-page allocation, mappings and driver-specific handling; no general bus-DMA/IOMMU contract |

The architecture boundary is [`ARCH.md`](../../kernel/ARCH.md), shared transport
rules are in [`VIRTIO.md`](../../kernel/VIRTIO.md), and examples of existing
class contracts are `include/kernel/block.hpp`, `audio.hpp`, `display.hpp`,
`nic.hpp` and `input.hpp`. Existing recovery such as HDA's verified DMA stop is
useful groundwork, but it is not yet a lifecycle common to every class.

Drivers outside the kernel, the single API a driver is written against, and
the IOMMU work they need are a separate plan:
[DRIVER_FRAMEWORK_ROADMAP.md](DRIVER_FRAMEWORK_ROADMAP.md).

## Plug and Play already present and its limits

Boot-time discovery and initialization of supported devices is automatic.
Drivers built into the kernel can provide Plug and Play; loading executable
modules at runtime is a separate distribution feature, not a prerequisite.

USB already detects port changes, reads descriptors, configures devices and
offers interfaces to hub, HID and mass-storage drivers. It supports devices
behind hubs and connection/removal after boot. Newly attached keyboards and
pointers become usable; storage registers a block device and rescans partitions.
Mounting remains a Disk Management operation, not an automatic consequence of
plugging in a disk. Unsupported interfaces are reported as having no driver.

Preserve the limitations recorded in the completed
[`USB_ROADMAP.md`](../done/USB_ROADMAP.md#phase-6-hot-plug):

- Long enumeration/removal work runs from `usb::service()` when a core is idle;
  discovery latency is not bounded while every core stays busy.
- Removal detaches children first and releases keys held by a pulled keyboard.
- Storage removal tries to release volumes and partitions before unregistering
  the block device. Open files/mappings can keep the failed volume present while
  cleanup is retried. A removed SxFS volume can remain until reboot because its
  current release path requires writes to a device that no longer exists.
- `usb-hotplug-smoke` covers keyboard replacement and storage insertion/removal;
  removal of a mounted volume held by an open file/mapping is not covered.

PCI currently has boot enumeration, not a general hotplug/rebinding service.
There is no shared event stream, safe-removal policy, resource ownership or
suspend/resume protocol spanning all classes. Do not label those capabilities
complete because a USB device or one class-specific reset works.

## Responsibility and identity model

| Piece | Responsibility |
| --- | --- |
| Bus enumerator | Discover functions/interfaces, describe identity and topology, report arrival/removal; perform bus-specific configuration |
| Common device core | Track instances, relationships, states, references, resource ownership, driver binding and change generations |
| Hardware driver | Match and operate an instance through bus/resource APIs; start, quiesce, stop, recover and release supported hardware |
| Class core | Present block/audio/display/network/input operations and their class-specific selection/session policy |
| Sx / SUN management API | Validated snapshots, properties, capabilities, changes and authorized control operations |
| Device Manager | Display that API and request supported operations; no independent hardware probing or PCI/MMIO access |

Distinguish physical functions/controllers, child devices, USB interfaces and
class endpoints. Represent their relationships without showing an aggregate
`/dev/audio0` as a second physical sound card. Keep synthetic devices such as
ramdisks and the boot framebuffer identifiable as such. Filesystems and mounts
can refer to a backing device without pretending to be bus hardware.

An instance id is stable for that instance's lifetime and is never reused for a
different attachment. A reconnect creates a new attachment identity; a serial
number or physical path may provide a separate best-effort persistent identity,
with absence/duplication handled explicitly. Slot indexes, pointers and display
names are not control-operation identities. Snapshots and events carry a
generation so callers detect changes and obtain a consistent refreshed view.

Define states and transitions before freezing API structs: discovered, unbound,
starting, started, quiescing, disabled, failed and removed are the required
distinctions, not final ABI enum names. Keep reason/status and supported actions
separate. Unknown hardware, no matching driver, disabled hardware and a driver
that failed to start must not all appear as "working properly" or "no driver".

## D1 — common inventory and the first management API

**Landed 2026-11-24, first cut** ([DEVICE_INVENTORY.md](../../kernel/DEVICE_INVENTORY.md)):
`SXN_SYS_DEVICE_SNAPSHOT` and POSIX's `device_snapshot()` list the computer,
every PCI function, platform devices and every USB device and interface with
their parent, driver, state and reason, recorded resources and a generation,
in one consistent copy under the kernel lock. Drivers report what they took
(`inventory::pci_claim` and its kin); listing never touches the hardware.
Still open from the paragraphs below: disks, codecs and other class endpoints
as child instances; the class associations of an instance with its `/dev`
nodes; persistent best-effort identity; an event stream instead of polling the
generation.

Add a shared device inventory fed by PCI, USB and current
class bindings. Include unbound hardware and supported synthetic instances;
registration must not require a successful driver start. Track parent/child and
endpoint associations with explicit budgets and cleanup. Agree ownership of
each current binding rather than reprobe working hardware just to list it.

Expose versioned, bounded snapshots and properties through Sx and typed SUN
wrappers. Include instance/parent ids, class, bus location, hardware IDs, reported
name, driver binding, state/reason and known capabilities/resources. Return
unknown/unavailable fields honestly. Copy validated data, not kernel pointers or
arbitrary memory. Reading properties must not resize BARs, reset devices or
write configuration space; use recorded resources for live-device inspection.

Device Manager's read-only window in D2 is the native consumer of this slice,
with `nativetest` assertions per [`SUN.md`](../../userland/SUN.md). Inventory
reads are available without elevation subject to defined property visibility;
mutating APIs are separate and enforce credentials in the kernel.
Ship D1 with the initial D2 window; the richer D2 views/properties can follow.

**Done when:** a native caller enumerates bound/unbound PCI functions, USB
topology and class associations with stable ids across refreshes; removal during
a read causes a defined retry/result rather than stale memory access. Table-full,
unknown IDs and missing fields have tests. No duplicated physical instances or
hardware writes are introduced by opening or refreshing the inventory.
The initial SUN Device Manager consumes the API; assertions alone do not close
the native API slice.

## D2 — a Windows XP-style Device Manager, read-only first

**Initial window landed 2026-11-24** ([DEVICE_MANAGER.md](../../userland/DEVICE_MANAGER.md)):
both views, problem marks, the four Properties tabs, selection by instance id,
its fixture self-test (`devmgmt-smoke`) and `shoot.sh --scenario devmgmt`.
Still open: the compact toolbar, a live USB insertion/removal scenario with the
window open, and disconnected-device history.
Command/image: `devmgmt` / `/system/devmgmt.sxe` (preinstalled SUN programs
live under `/system`), source under `system/devmgmt/`. It is a C/SUN
application using the existing SXGUI-C host, desktop services and
resource/icon conventions. Its title is **Device Manager** and it appears in
the Start menu's System group.

Use the familiar XP management layout within SavanXP's desktop style:

- A menu bar and compact toolbar above a computer-rooted tree. Default to
  **Devices by type**; provide **Devices by connection** from real parent ids.
  Categories cover display, sound, network, input, storage and bus controllers,
  with **Other devices** for unidentified/unbound hardware. Populate real data,
  not a fixed list of presumed devices.
- Class/device icons and distinct overlays for a problem or disabled device;
  disconnected history is visually subdued when available. No driver is a
  problem state, not absence from the tree. Status text also conveys the state
  without relying on icon color.
- Properties opened by double click, Alt+Enter or the context menu. Planned
  tabs are **General** (type, location, status/reason), **Driver** (bound driver,
  built-in/module origin and version/provider only when recorded), **Details**
  (ids, parent, bus path and capabilities), and **Resources** (recorded IRQ,
  MMIO/port and other applicable assignments). Unsupported or unknown fields
  say so; do not fabricate Windows problem codes, vendors or driver dates.
- **Refresh** re-reads inventory and preserves selection by instance id. Reserve
  **Scan for hardware changes** for a supported bus-rescan operation; it must
  not be a renamed refresh or a call to boot-only initialization.
- Keyboard navigation, expand/collapse, context menus and properties remain
  usable while devices change. A removed selection becomes an explicit removed
  view or moves predictably; it must never silently select a reused slot.

Initial properties/actions are read-only. Do not present active update, rollback,
uninstall, disable or resource-editing controls before the corresponding kernel
operation exists. A built-in driver can be inspected without pretending its
binary can be uninstalled separately from the kernel.

**Done when:** deterministic inventory fixtures exercise categories, connection
view, unknown/failed/disabled/removed states and properties, with screenshots
and keyboard assertions against the rebuilt SUN image. A live QEMU scenario
shows current bindings and updates after USB insertion/removal without a stale
selection, crash or elevation prompt for normal viewing. Missing IDs or resource
information is visibly honest. Follow the repository's `sxgui-smoke` verification
rule for a drawing program change.

## D3 — instance binding, resources and lifecycle

**Closed 2026-12-13.** Its "Done when" below holds: exclusive functions
cannot be bound twice, instances stay independent, every start stage is
failed by injection and start/stop repeats with nothing left and no handler
on freed state, the class cores keep their selection, and an unavailable
operation answers with its reason (`unsupported`, `not_failed`, `busy`).
What was still open is not needed to close it and went to the phase that
needs it, each written there:

- holders for queued requests and callbacks, and a stop that waits instead
  of refusing: [D4](#d4--dma-and-asynchronous-io-contracts), whose request
  ownership and lock-free waits they are;
- holders for handles, `remove` and central binding:
  [D5](#d5--general-plug-and-play-and-safe-removal), which needs them for
  open files on removed media and for binding what appears at runtime;
- the RTL8168 on the contracts: [POLISH_ROADMAP.md](POLISH_ROADMAP.md#8-real-hardware)
  H-2, since only a machine with the chip can run it.

The slices, as they landed:

**First slice landed 2026-11-24: exclusive PCI ownership**
([DEVICE_INVENTORY.md](../../kernel/DEVICE_INVENTORY.md#ownership)).
`inventory::pci_claim` refuses a function another driver holds, every driver
claims before it touches the function and backs off a refusal, and
`pci_release` gives one back (`ata` when no disk answers on the legacy ports).
`smoke inventory-claims` proves it on the records. **Second slice, same day:
several instances.** Drivers pass over held functions (`pci_available`) and go
on to the next match; `ahci` drives every free HBA (`smoke ahci-two-hba`), and
`ac97` no longer matches virtio-sound. Single-instance drivers stay single
where their class core selects one device (`rtl8139`, `rtl8168`) or their
state is one controller's (`ac97`, `virtio-blk`). **Third slice, same day:
resource claims** ([DEVICE_INVENTORY.md](../../kernel/DEVICE_INVENTORY.md#claims)).
Drivers claim the BARs they map, the INTx lines they route and the legacy
ports they drive; an overlapping exclusive range is refused, and the listing
shows each claim with its length. Interrupt claims are records until handlers
can be taken back. **Fourth slice, same day: start and stop**
([DRIVER_LIFECYCLE.md](../../kernel/DRIVER_LIFECYCLE.md)). The start, quiesce
and stop contracts, a record of what a start acquired given back in reverse,
failure injection per stage, and interrupt handlers taken back with the
guarantee that none runs afterwards; the RTL8139 is the first driver on them
(`smoke lifecycle-rtl8139`, `lifecycle-rtl8139-iommu`). Still open:

1. Every other driver on the same contracts, one at a time, and their
   interrupt claims made to fail a start as the RTL8139's does. Done: the
   RTL8139, the AC'97, the whole virtio family (rng, net, blk, sound,
   input, gpu), ATA, AHCI, NVMe, HD Audio (azalia) and the USB host
   controllers (xHCI, EHCI, UHCI, OHCI), one controller at a time
   ([the list](../../kernel/DRIVER_LIFECYCLE.md#drivers-on-the-contracts)), on one
   shared self-test; register windows are
   kept across a stop (`vm::map_device_registers`), and the virtio transport
   can quiesce and release for the rest of its family. Of the drivers that
   claim a PCI function only the RTL8168 is left: QEMU does not emulate it,
   so its move waits for a machine to run it on (polish H-2).
2. References held by handles, class sessions, queued operations and
   callbacks, so a stop can refuse or wait while a device is in use. First
   slice done: the inventory counts each function's holders by kind,
   `lifecycle::request_stop` refuses a stop while any holds it, and every
   class core holds the devices it keeps (a `session`); the self-test
   checks both ([References](../../kernel/DRIVER_LIFECYCLE.md#references)).
   The snapshot carries the count (`sxn_device_info` v2) and Device Manager
   shows it. Holders for queued requests and callbacks and a stop that
   waits moved to D4; holders for handles to D5.
3. `remove` (surprise removal, with D5) and `recover`. `recover` is
   done for every driver on the contracts, each with its own reset: a
   `FAILED` device is reset, proved quiet, given back and started anew,
   refused while held ([Recover](../../kernel/DRIVER_LIFECYCLE.md#recover)).
   `remove` moved to D5.

**The design the slices above follow; builds on D1, independent of the D2
window.** Central binding, where drivers are matched to an instance by a
table instead of finding their own device, moved to D5. Bind a driver
to a specific discovered instance rather than letting unrelated probes find the
same device independently. Define match priority, exclusivity and multi-function
ownership. Bus drivers enumerate; function drivers match instances; class cores
retain their existing default/selection rules. Start by adapting current drivers
incrementally; do not require every registry to be replaced in one change.

Introduce common start/quiesce/stop/remove/recover contracts, with references
retained by handles, class sessions, queued operations and callbacks. Failed
start rolls back only resources actually acquired. Define claims for MMIO,
I/O ports and interrupt routes, and provide release/synchronization operations
so no handler can execute against released state. Record assignments for D1's
inventory; detecting a conflict does not imply automatic resource reassignment.

**Done when:** competing probes cannot double-bind an exclusive function;
multiple supported instances remain independent. Inject failure at each start
stage and test repeated start/stop without resource leaks or callbacks into freed
state. Preserve existing display/network selection and multi-backend audio.
Unavailable operations have explicit capability/reason results.

## D4 — DMA and asynchronous I/O contracts

**Core contracts landed 2026-12-25; consumes D3 ownership/lifetime.**
- **Bus-DMA (`include/kernel/dma_rules.hpp`, `dma.hpp`):** `dma::Constraints`
  (address mask, alignment, boundary, segment limits), scatter-gather
  `build_segments`, per-domain `dma::IovaSpace`, `dma::Context` with optional
  per-device IOMMU isolation, bounce-buffer `map_buffer`/`unmap_buffer`,
  `dma::sync` barriers below driver code, and `shutdown(false)` retaining DMA
  memory when quiesce fails. RTL8139 and AC'97 are migrated onto `dma::Context`;
  host test `dma-test`.
- **Async I/O requests and draining stop (`include/kernel/io_request.hpp`,
  `io_wait.hpp`):** `io::Queue` and `io::Request` guarantee strictly-once
  completion across normal completion, timeout, cancellation and removal,
  taking `lifecycle::Holder::request` and `Holder::callback` via
  `io::pci_device_hooks`. `io::wait_for_request` and
  `lifecycle::request_stop_wait` sleep on the ring-0 stack via
  `smp::wait_for_interrupt()`, releasing the kernel lock between interrupts and
  re-acquiring it on each tick/IRQ to run `poll`. Host test `io-request-test`;
  QEMU smokes `dma-io-smoke` and `dma-io-iommu` (`dma-io-selftest`).
- **Still open in D4:** migrating additional drivers and class-core queues
  onto `dma::Context` and `io::Queue` as they are touched or before F1/D5, and
  recording KVM `smp-stats:`/`timer-stats:` measurements for long device-path
  waits.

From D3 it takes two pieces of
the references ([References](../../kernel/DRIVER_LIFECYCLE.md#references)):
a queued request and a registered callback each hold the device
(`lifecycle::Holder::request` and `callback`, counted but not yet taken by
any class core), and `request_stop` can wait for them to drain instead of
refusing, without holding the kernel lock through the wait. Both belong to
the request ownership and completion below.

Provide a bus-DMA API for address
masks, alignment/boundaries, coherent allocations, mapping/unmapping, segment
lists and synchronization; retain constrained contiguous/bounce-buffer paths
where hardware needs them. Architecture cache/barrier rules belong below driver
code. IOMMU isolation is a separate capability, not an implication of allocating
DMA pages or a promise that exists today.

Define common request ownership, submission, completion, timeout and cancellation
mechanisms, while preserving class-specific payloads and queues. Completion
must happen once, including timeout/removal races. Keep polling as a supported
implementation/fallback, and add IRQ/deferred work with bounded processing where
it pays. Waiting must not hold the global kernel lock through the whole device
operation; do not assume the current kernel can sleep on its syscall stack.

A driver may free/reuse DMA buffers only after device access has been stopped
and proved quiescent. If reset/stop fails, retain unsafe resources and report the
failed state rather than free memory the hardware may still write. Reuse the
lessons of current azalia recovery without making HDA-specific rules universal.

**Done when:** suitable real/fake backends exercise address constraints, mapping
failure, late completion, cancel/timeout/removal and repeated reset. No double
completion, freed-memory DMA or leaked request references occurs. Slow-device
I/O yields execution to other runnable work; class performance and durability
tests retain their guarantees.

## D5 — general Plug and Play and safe removal

**Core rules, event ring, central PCI binding, `Subject::remove`, `Holder::handle` and device-gone volume teardown landed 2026-12-25/26.**
- **Central PnP matching and surprise removal (`include/kernel/pnp.hpp`, `pnp_rules.hpp`, `kernel/pnp.cpp`):**
  `pnp::DriverRegistry` (specificity matching including subsystem IDs, with tie
  refusal) is instantiated at boot and wired into all 17 kernel PCI driver probes.
  `Subject::remove` (surprise removal without touching absent hardware) is wired
  across all 16 lifecycle drivers and exercised by `lifecycle-selftest`.
- **Open-handle tracking and device-gone volume teardown:**
  Opening VFS files on PCI-backed volumes (via `block::set_pci_id` /
  `vfs::mount_of_node`) or `/dev/audio0` and `/dev/gpu0` takes and drops
  `lifecycle::Holder::handle` on the backing PCI controller (`nativetest`).
  `storage::forget_disk()` uses `fs::release(..., device_gone=true)` so a pulled
  SxFS/SxFS3/FAT medium skips flushing absent hardware while still keeping
  referenced vnodes alive until closed (`fs-registry-test`).
- **Generation-based change notifications (`SXN_SYS_DEVICE_EVENTS`, `sxn_device_events`):**
  `pnp::EventRing` records generation-tagged device events with slow-consumer
  overflow detection so callers know when to refresh a full snapshot.
- **Still open:** extended mounted-volume hotplug soak under CPU load.

From D3 it takes three pieces: `remove` on the lifecycle contracts (the surprise
removal below, for a driver whose device is gone); holders for handles
(`lifecycle::Holder::handle`), so an open file or mapping on a device keeps
it from being stopped and its removal waits for the last one; and central
binding, so a driver is matched to an instance by a table, with match
priority and multi-function ownership, instead of finding its own device,
which is what binds a device that appears at runtime.

Adapt USB's
working discovery/hotplug to the common graph and events; retain its class
drivers and hub topology. Schedule discovery/cleanup with defined budgets so a
fully busy machine cannot indefinitely starve it. Add other bus rescans/hotplug
only with supporting hardware and tests; a generic API must report unsupported
PCIe/SATA hotplug rather than imply it from USB support.

Provide both orderly removal and surprise removal. Orderly removal prevents
new opens/submissions, checks dependencies, flushes where applicable, quiesces
I/O and DMA, then releases children and resources. Surprise removal stops new
work and reports errors for lost I/O; it cannot flush nonexistent hardware or
claim lost writes became durable. Retain referenced objects until their final
users and completions finish, while detaching the absent device from use.

Coordinate with [VFS-B/E](VFS_ROADMAP.md) and SxFS/FAT so removed media does not
remain forever solely because normal unmount requires a write. Define a separate
device-gone teardown path that preserves error evidence and permits later disk
recovery. Reconnecting an apparently identical stick must not revive old handles
against its new attachment automatically.

Expose generation-based change notifications to SUN. Slow consumers can detect
overflow/missed events and refresh a snapshot; events are not the sole source
of truth. Device Manager and other consumers observe the same state and reasons.
Notification, driver matching and volume automount are distinct policies.

**Done when:** extend `usb-hotplug-smoke` with mounted FAT/SxFS media held by open
files and mappings, pending I/O, nested hub removal, repeated reconnect and full
CPU load. Removed devices fail predictably and eventually release after their
references end; no reboot is required just to free an absent volume. Unknown
interfaces remain visible. Event overflow, stale control ids and resource
exhaustion do not crash the kernel or affect unrelated devices.

## D6 — management actions and power transitions

**Management actions landed 2026-12-25; power transitions deferred until consumers exist.**
- **`SXN_SYS_DEVICE_MANAGE` (`sxn_device_manage`, `lifecycle::control_device`):**
  supports `RESCAN` (safe runtime USB service without rerunning `pci::initialize()`),
  `DISABLE`, `ENABLE`, `RESTART` and `EJECT`. Enforces system credentials (`-SX_EPERM`
  for unprivileged callers), protects boot-path storage/display/input classes (`-SX_EBUSY`),
  refuses busy/held devices (`-SX_EBUSY`), stale IDs (`-SX_ENOENT`), non-removable ejects
  (`-SX_EINVAL`), and drivers without a lifecycle subject (`-SX_ENOSYS`).
- **Device Manager (`system/devmgmt/devmgmt.c`):** adds `Scan for hardware changes`
  to the Action menu and renders `SXN_DEVICE_REASON_DISABLED` honestly.
- **Verified with:** `native-test`, `devmgmt-smoke`, `sxgui-smoke`.

Expose actions individually after lifecycle support. Add supported
bus rescan, enable/disable, recovery/restart and orderly remove/eject operations
to the management API and Device Manager. Revalidate instance id, current state,
capability and caller credentials at execution, including elevated requests.
Disabling or removing a controller considers all descendants and active users;
protect the system disk/boot path and refuse unsafe operations with a concrete
reason. A disabled device's driver code may remain linked in the kernel.

Use the established SUN elevation broker for privileged actions, with the
requested instance/action visible and a refreshed result afterwards. Unsupported
actions remain unavailable; failures leave the actual state visible instead of
optimistically removing the row. A bus rescan must be safe at runtime, respect
existing bindings and not rerun `pci::initialize()` over live state.

Introduce per-device power transitions and coordinated suspend/resume only with
consumers and hardware coverage. Save/restore, parent ordering, wake sources,
DMA and pending-request behavior require explicit contracts; ACPI power-off or
bringing one xHCI controller to D0 does not establish general suspend support.

**Done when:** read-only users cannot mutate devices through the UI or direct
calls; stale ids, busy devices and unsupported operations return precise results.
Enable/disable/restart/rescan/removal tests preserve other devices and recover
from partial failures. Supported power transitions retain references, restore
working hardware and expose failures rather than a false success state.

## D7 — qualify the common driver foundation

**Software qualification completed 2026-12-25; hardware-only checks remain tracked separately.**
- **Host suite:** `100%` of runnable host tests pass (`116` registered, `5` Win32
  fixture tests skipped when `SAVANXP_WIN32_FIXTURES` is unset), including
  `device-inventory-test`, `lifecycle-test`, `dma-test`, `io-request-test`,
  `pnp-test`, `iommu-tables-test`, `amd-vi-tables-test`, `vt-d-tables-test`,
  `sdf-rtl8139-test`, `sdf-f4-test`, and `sdf-qualification-test`.
- **Persistence:** `./tools/verify_doom_persistence.sh` passes (Doom and Windows
  program persistence intact across full rebuild).
- **QEMU smokes:** `smoke`, `native-test`, `devmgmt-smoke`, `sxgui-smoke`,
  `usb-hotplug-smoke`, `lifecycle-rtl8139`, `dma-io-smoke`, `iommu-amd-on`,
  `iommu-intel-on`, `iud-rtl8139-confined-intel`, and `iud-f3-soak20` all pass.
- **Hardware-only follow-ups:** physical Intel VT-d verification, Ryzen RTL8168
  cable + lifecycle check (polish H-2), VirtualBox virtio check, and future
  power transitions.

Gates apply throughout D1-D6. Add reusable fault-injecting tests for
discovery, matching, resource claims, request lifetime and removal; combine them
with class-specific integration and physical-hardware checks. Pin hardware and
workload coverage instead of inferring compatibility from an ID match. Existing
virtio changes still require VirtualBox queue bring-up as documented in
[`VIRTIO.md`](../../kernel/VIRTIO.md); QEMU smokes alone do not prove MMIO access
correctness. Retain USB and HDA real-hardware acceptance alongside automation.

**Done when:** repeated attach/start/fail/recover/remove cycles and concurrent
I/O/control queries have bounded resources and correct identities. Core changes
preserve boot, rescue, all existing classes and external installations. Run
`./tools/verify_doom_persistence.sh` for changes affecting persistent disks and
the required native/graphics smokes for exposed API/UI slices. Record tested
capabilities, remaining bus/class limits and diagnostic evidence.

User-mode driver hosts and IOMMU isolation are planned in
[DRIVER_FRAMEWORK_ROADMAP.md](DRIVER_FRAMEWORK_ROADMAP.md), which builds on D1,
D3 and D4. Runtime modules, stable external driver packaging/ABI and foreign
Linux/Windows kernel-driver compatibility are separate future projects. Driver update/rollback UI waits for a real packaging
and recovery mechanism; existing kernel/system updates are not an independent
driver installer. Initial Device Manager and general Plug and Play do not wait
for those projects.

## Dependencies and delivery order

| Work | Coordination |
| --- | --- |
| D1 + initial D2 | Native inventory API ships with its SUN Device Manager consumer; richer read-only views can follow before lifecycle replacement |
| D3 then D4 | Incremental common ownership and I/O under existing class interfaces; snapshots continue to work during migration |
| D5 | USB first, with VFS-B/E and SxFS/FAT device-gone handling; other buses require their own acceptance |
| D6 | Each control/power action ships only after its D3-D5 mechanisms, permissions and tests exist |
| D7 | Common qualification accumulated across phases, plus class/hardware regressions |

Device Manager is the common hardware inventory/control window.
[`DISK_MANAGEMENT.md`](../../userland/DISK_MANAGEMENT.md) continues to own
partitions, formatting and volume mounting; Sound owns audio endpoint choices.
Use stable device associations to link to those tools rather than duplicating
their operations. [Linux](../done/LINUX_SUBSYSTEM_ROADMAP.md) and
[Win32](../done/WIN32_SUBSYSTEM_ROADMAP.md) consume native mechanisms through their
translation layers; application compatibility does not grant access to arbitrary
device controls or imply support for foreign kernel drivers.
