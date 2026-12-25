# Driver start and stop

Status: **D3 of [DRIVERS_ROADMAP.md](../roadmaps/open/DRIVERS_ROADMAP.md),
2026-11-24 to its close on 2026-12-13.** The contracts below are common; the drivers written to them
are listed under [Drivers on the contracts](#drivers-on-the-contracts).
Every other driver (the RTL8168, and those with no PCI function to claim)
still starts once at boot and never stops. It builds on
the inventory's ownership and claims ([DEVICE_INVENTORY.md](DEVICE_INVENTORY.md)).

## Drivers on the contracts

| Driver | Start stages | `bring_up` in the self-test | Scenario |
| --- | --- | --- | --- |
| `rtl8139` | claim, registers, interrupt, buffers, translation | the reset and receive set-up (`NET_IOC_UP`) | `lifecycle-rtl8139`, `lifecycle-rtl8139-iommu` |
| `ac97` | claim, registers, codec, buffers, engine | a stream playing silence | `lifecycle-ac97` |
| `virtio-rng` | transport, features, queue, driver ok | one request filled and taken | `lifecycle-virtio-rng` |
| `virtio-net` | transport, features (and the MAC) | the queues and `DRIVER_OK` (`NET_IOC_UP`) | `lifecycle-virtio-net` (`--virtio`) |
| `virtio-blk` | transport, features, capacity, queue, driver ok | sector 0 read through the queue | `lifecycle-virtio-blk` (`--virtio`) |
| `virtio-sound` | transport, features, queues, driver ok, streams, events | a stream playing silence | `lifecycle-virtio-sound` |
| `virtio-input` | transport, classify, features, ranges, queue, driver ok; tablet and keyboard each | none | `lifecycle-virtio-input` (`--virtio`) |
| `virtio-gpu` | transport, features, interrupt (MSI-X), queues, driver ok (INTx fallback), capset | `GET_DISPLAY_INFO` through the control queue | `lifecycle-virtio-gpu` (`--virtio`) |
| `ahci` | claim, registers, controller, buffers, ports; each HBA | sector 0 of every disk read; an HBA with no disk fails it | `lifecycle-ahci` (two HBAs) |
| `nvme` | claim, registers, buffers, admin queue, I/O queue, namespaces; each controller | sector 0 of every namespace read | `lifecycle-nvme` (`disk_bus="nvme"`) |
| `ata` | claim, ports, drives; the PCI IDE function owning the legacy ports | sector 0 of every drive read | `lifecycle-ata` (`disk_bus="pci-ide"`) |
| `xhci` | claim, registers, controller, memory, running; each controller | microframe index advancing, a No Op answered, root ports with a device reset | `lifecycle-xhci` |
| `uhci` | claim, registers, controller, buffers, schedule; each controller | frame counter advancing, root ports with a device reset | `lifecycle-uhci` (`usb_host="uhci"`) |
| `ohci` | claim, registers, buffers, controller, schedule; each controller | HCCA frame number advancing, root ports with a device reset | `lifecycle-ohci` (`usb_host="ohci"`) |
| `ehci` | claim, registers, buffers, controller, schedule; each controller | frame index advancing, root ports with a device reset (or handed to a companion) | `lifecycle-ehci` (three UHCI companions), `lifecycle-ehci-ohci` (two OHCI) |
| `azalia` | claim, registers, controller, rings, codecs; each controller | every codec playing silence and recording | `lifecycle-azalia`, `lifecycle-azalia-multi` (two controllers) |

The whole virtio family is on the contracts.

A scenario marked `--virtio` needs the virtio machine:
`./build.sh smoke <scenario> --virtio`; without it the scenario refuses to
run rather than pass.

## The contracts

| Operation | Contract |
| --- | --- |
| `start` | Takes the device in stages. Each stage that acquires something records how to give it back; a stage that fails gives back exactly what the stages before it took, last taken first, and the start returns false |
| `quiesce` | Stops new work, masks the device's interrupts at the device, stops its DMA engines and turns bus mastering off, then **reads all of it back**. It returns true only when the device can neither interrupt nor reach memory |
| `stop` | `quiesce`, then gives back everything `start` took, in the same reverse order. A device that does not quiesce keeps everything and is listed as `FAILED`: memory it may still write is never freed. Asked for from outside the driver (`lifecycle::request_stop`), it is refused while the device has [holders](#references), before the driver is called |
| `recover` | For a device its driver holds `FAILED`, everything it took kept: the driver's strongest reset, then the quiesce read back. Quiet, everything is given back and the device started anew; still not quiet, it keeps everything and stays `FAILED`. Asked for through `lifecycle::request_recover`, refused while the device has holders. [Recover](#recover) |
| `remove` | Not defined yet (D5). A driver without it says so; nothing pretends |

A start and a stop leave the inventory in a known state:

| Outcome | Listed as | Who may take the function |
| --- | --- | --- |
| Started | `STARTED` | Its driver |
| Start failed, everything given back | `UNBOUND`, `START_FAILED`, with the driver's name (`inventory::pci_release_failed`) | Any driver |
| Start failed at the claim (another driver holds it) | Unchanged | Its holder |
| Stopped | `UNBOUND`, `NOT_CLAIMED` (`pci_release`) | Any driver |
| Did not quiesce | `FAILED`, `START_FAILED`, claims kept | Nobody else |

## The pieces

- **`lifecycle::Acquired`** (`include/kernel/lifecycle.hpp`): the record of
  one start. `push(stage, release, context)` after (or, for an allocation
  that can half succeed, before) each acquisition; `unwind()` calls every
  release, last pushed first, and leaves the record empty, so nothing is
  given back twice. A full record (16 steps) refuses the push, and the
  caller gives back what it just took itself.
- **Failure injection**: `lifecycle::inject_failure(driver, stage)` makes the
  next start of that driver fail at that stage, once;
  `lifecycle::injected(driver, stage)` is what a start asks at the top of
  each stage. Only self-tests set it.
- **Taking an interrupt handler back**: `arch::unregister_interrupt_handler`
  and, for a routed GSI, `ioapic::unroute_gsi`. The dispatcher takes the
  kernel lock before it reads a vector's chain, and the kernel runs with
  IF=0 while it holds that lock, so **a handler taken off under the kernel
  lock, or during boot on the BSP before the APs run, is not running
  anywhere when the call returns and never runs again.** The removal itself
  runs with IF=0, so a nested dispatch on the same core cannot see a chain
  half closed up. The last handler off a GSI masks its IOAPIC entry; the GSI
  keeps its vector, and routing it again unmasks it.
- **The inventory**: `pci_release_failed()` for a start that gave everything
  back, `pci_claim_count()` to check nothing is left claimed.
- **Register windows are kept, not unmapped.** The kernel's MMIO area is a
  bump allocator that never reuses a virtual address (the TLB argument in
  [SMP_ROADMAP.md](../roadmaps/open/SMP_ROADMAP.md)), so a driver that
  unmapped its BARs on stop and mapped them again on start would grow it,
  and its page tables, every cycle. `vm::map_device_registers` maps a
  device's registers for the rest of the boot and, asked for a range inside
  one it mapped before with the same flags, hands that window back. A stop
  leaves its windows mapped; the next start, or another driver given the
  same function, gets them back. They are never unmapped. `map_kernel_mmio`
  is unchanged for callers that do unmap, such as uACPI.
- **virtio's transport** (`virtio_pci`): `quiesce_device` resets the device
  and waits for its status to read back 0, after which it uses no queue, then
  turns bus mastering off and checks it; `release_queue` frees a queue;
  `release_device` gives back the function `initialize_device` claimed. BARs
  are mapped with `map_device_registers`, for every virtio driver.

## The RTL8139

`start()` has five stages, in this order, each named in the log when it
fails:

1. **claim**: `inventory::pci_claim`. A refusal leaves the card alone.
2. **registers**: I/O BAR 0, claimed with its length; port decoding on.
3. **interrupt**: INTx through `_PRT` and the IOAPIC, and its GSI claimed as
   shared. A line that cannot be routed is not a failure: the driver polls,
   as before.
4. **buffers**: the receive ring and four transmit pages. The release is
   recorded first, so a half-done allocation is freed too.
5. **translation**: with the IOMMU translating, a domain of its own
   ([IOMMU.md](IOMMU.md#domains-of-their-own-m3)). Stopping destroys it,
   which moves the card to the blocked domain.

The reset and the receive set-up are not part of `start`: `prepare()` runs
them when `net::` asks (`NET_IOC_UP`), as before. Its progress is now global
state that `stop()` resets, so a card started again resets from the
beginning. `quiesce()` clears IMR and the command register, acknowledges
pending status, turns bus mastering off, and checks all three.

`nic::` only ever starts the card (`probe` is `start`); nothing in the
running system stops it yet. The first caller of `stop()` outside the
self-test will be a management action (D6).

## The AC'97

`start()` has five stages:

1. **claim**: `inventory::pci_claim`.
2. **registers**: the mixer (NAM) and bus master (NABM) I/O BARs, claimed
   with their lengths; port decoding on.
3. **codec**: cold reset until the primary codec reports ready, then the
   mixer unmuted. Nothing to give back: a codec that never answers just
   fails the stage.
4. **buffers**: the BDL page and the 32 period buffers, one contiguous
   allocation; the release is recorded first.
5. **engine**: bus mastering on, the PCM out engine halted and reset, and
   the BDL's address programmed.

It has no interrupt: the driver polls CIV, and no BDL entry asks for one.
`quiesce()` halts the engine (run bit off, then the register reset), turns
bus mastering off, and reads back the run bit, the DMA-halted status bit and
the bus master bit. A stream (`ac97_configure`, which `audio::` asks for)
still comes after `start`, and `stop()` ends it first.

## virtio-rng

`start()` has four stages: **transport** (`initialize_device`: the claim,
the capabilities, the kept BAR windows), **features**, **queue** (the release
recorded before `setup_queue` allocates) and **driver ok** (`DRIVER_OK` and
the first request posted). A start that fails after the transport resets the
device before it frees anything, since a queue the device may still use is
never freed. `stop()` is the reset, read back, then the queue and the
function given back. Its `bring_up` waits for the first request to be filled
and takes it, as `random::` does.

## virtio-net

`start()` is what its probe did: the transport, then the features and the
MAC. The queues and `DRIVER_OK` still wait for `bring_up()`, which `net::`
runs on `NET_IOC_UP`; when it creates them it pushes their release onto the
same record, so `stop()` gives back whatever the device got. A `bring_up`
that cannot create them resets the device, frees what it got and lists the
device as failed, instead of leaving half a queue allocated.

## virtio-blk

`start()` takes the device up to `DRIVER_OK` with its request queue; the disk
is registered with `block::` (`vblk0`) by `enumerate()` after it. `block::`
has no way yet to take a disk back, so nothing but the self-test, which runs
before `block::probe_all()`, ever stops it. A disk can stop only once the
block layer can drop it and its partitions and volumes first: references,
D5.

## virtio-sound

`start()` takes the four queues together and needs an output stream in the
ABI's format; a device with none fails the streams stage and gives
everything back, where before it stayed claimed. Capture stays optional.

**`stop()` ends the streams in order before the reset**: `STOP` and
`RELEASE` for playback and capture, as `audio::` ends them, then the reset.
Resetting QEMU's device (QEMU 11.1) with a stream running leaves that
stream wedged on the host: after a start again, the first stream plays no
period (every one is dropped as the TX ring fills) and its `STOP` and
`RELEASE` fail. The reset alone is not enough for this device.

## virtio-input

QEMU's tablet and keyboard are the same virtio-input device and subsystem
pair, two PCI functions told apart only by what each says it supports. Each
function is an instance: `start()` gives it a role once its transport is up
and its `EV_ABS` bit read (the **classify** stage), the pointer if it has
absolute axes, the keyboard if not, and each role keeps its own record of
what it acquired. The **ranges** stage reads the pointer's axes and does
nothing for the keyboard. A function with no role left, a second tablet, is
given back clean (`NOT_CLAIMED`), as one this driver does not use; before,
it was claimed and listed as failed. `find_device()` passes over functions
the driver drives already, since `pci_available` would grant it its own.

## virtio-gpu

`start()` takes the device up to `DRIVER_OK`: the transport, the features
(virgl when offered), MSI-X when it can be had (its handler on vector 49,
then the table entry; the queues are set up after it so they bind to it),
the control and cursor queues (the cursor one optional), `DRIVER_OK` with
the INTx fallback when there is no MSI-X (its PIC line now claimed before
the handler goes on it, and polling if the claim is refused), and the virgl
capset when virgl was negotiated (static memory, nothing to give back).
`stop()` resets, then frees the queues, disables MSI-X (`virtio_pci::
disable_msix`: entry masked, function masked, enable off) and takes the
handler back, or takes the PIC handler back and masks the line
(`arch::unregister_irq_handler`).

**The display is not part of `start()`.** The scanout, the primary surface
and the console redirected to it stay in `initialize()`, after `start()`,
the way `vblk0` stays with `block::`. A surface is RAM mapped with
`map_kernel_pages` into the same window that never reuses an address, so a
start that mapped one would grow it, and its page tables, every cycle; and
taking the console back from a surface needs the display core. Only the
self-test, which runs before `display::` probes, stops the device. Before
this, a vector handler registered for MSI-X stayed on vector 49 when
`enable_msix` failed; now it is taken back.

## AHCI

Each HBA is an instance with its own record of what it acquired. `start()`
has five stages:

1. **claim**: `inventory::pci_claim`.
2. **registers**: the ABAR, claimed with its length and mapped with
   `vm::map_device_registers`, so it is kept across a stop; memory decoding
   on, INTx disabled.
3. **controller**: bus mastering on, BIOS/OS handoff, AHCI mode with the
   HBA's interrupt off. Nothing to give back: `quiesce()` turns it off.
4. **buffers**: the 128 KiB bounce buffer, which every HBA shares. The first
   HBA to start allocates it and the last to stop frees it; an HBA that
   cannot reach it (no `CAP.S64A`, buffer above 4 GiB) fails here.
5. **ports**: every implemented port with a SATA disk behind it, its page
   allocated and `IDENTIFY DEVICE` answered, up to eight disks across all
   HBAs. An HBA with no disk still starts.

`quiesce()` masks and stops every port the driver started, turns the HBA's
interrupt and bus mastering off, and reads all of it back; ports it never
started are left as the firmware left them, behind bus mastering off. A
failed start quiesces first, so a port page the HBA may still write is never
freed; so does a port given up during the ports stage, which keeps its page
if its engines do not stop. The disks are registered with `block::` by
`enumerate()` after `start()`, with the names they had before (`ahci0` to
`ahci7` in PCI scan order): as with `vblk0`, only the self-test, before
`block::probe_all()`, ever stops an HBA.

`smoke lifecycle-ahci` runs it on the board's HBA, with the boot and system
disks, and on a second one holding a blank disk (the `ahci-two-hba` machine);
then the system disk mounts from it and `smoke` passes.

## NVMe

Each controller is an instance with its own record. `start()` has six
stages:

1. **claim**: `inventory::pci_claim`.
2. **registers**: BAR0, claimed and mapped with `vm::map_device_registers`
   (kept across a stop); memory decoding on, INTx off; `VS` and `CAP` read
   and checked.
3. **buffers**: the bounce buffer, the PRP list and the Identify page, which
   every controller shares: the first to start allocates them, the last to
   stop frees them.
4. **admin queue**: bus mastering on, the controller disabled, the admin
   queue pair allocated and the controller enabled on it, interrupts masked
   (`INTMS`), Identify Controller.
5. **I/O queue**: the queue pair allocated and created on the controller.
6. **namespaces**: Identify Namespace for the first eight; nothing to give
   back. A controller with no usable namespace still starts.

`quiesce()` is the orderly path a drive wants before it loses power: the I/O
queues deleted and a normal shutdown notification (`CC.SHN`, up to 4 s for
`CSTS.SHST`), as `block::shutdown_all()` does, then the controller disabled,
which drops every queue, its interrupts masked and bus mastering off. It
reads back `CC.EN`, `CSTS.RDY` and the bus master bit. A shutdown that does
not complete is logged and the disable still runs. A failed start quiesces
before it unwinds, so a queue the controller may still use is never freed.
The namespaces are registered with `block::` by `enumerate()` after
`start()`; as with AHCI, only the self-test, before `block::probe_all()`,
ever stops a controller.

`smoke lifecycle-nvme` runs it with the system disk on QEMU's NVMe
controller (the scenario's `disk_bus`); then the system disk mounts from it
and `smoke` passes.

## ATA

The legacy IDE ports belong to a PCI IDE function when its primary channel
is in compatibility mode, and that function is what `ata` starts. `start()`
has three stages:

1. **claim**: `inventory::pci_claim`.
2. **ports**: each channel's command block and control port claimed against
   the function; I/O decoding on.
3. **drives**: IDENTIFY on the four slots. Nothing to give back; the slots
   forget their drives. A function with no drive is not started and is given
   back clean (`NOT_CLAIMED`), as before.

Transfers are PIO and polled to completion, so `quiesce()` has no engine to
stop: it sets nIEN on both channels, which masks the drives' interrupts (the
device control register cannot be read back), checks that every drive found
is not busy, and turns bus mastering off and reads it back; the driver never
starts the function's bus master engine. The drives are registered with
`block::` by `enumerate()` after `start()`, with the names they had
(`ata0` to `ata3`); as with AHCI, only the self-test, before
`block::probe_all()`, ever stops the function.

A machine with no such function (an ISA-era board, QEMU's `isa-ide`) has
nothing to claim or give back: `enumerate()` probes the ports and lists the
channels as a platform device, as before, and the self-test finds nothing
to test there.

`smoke lifecycle-ata` runs it with the system disk on QEMU's PIIX3 IDE on the
q35 machine (`disk_bus="pci-ide"`); then the system disk mounts from `ata0`
and `smoke` passes.

## HD Audio (azalia)

Each controller is an instance with its own record. `start()` has five
stages:

1. **claim**: `inventory::pci_claim`.
2. **registers**: BAR0, claimed and mapped with `vm::map_device_registers`
   (kept across a stop); memory decoding on, and AMD's snooping bit set on
   Family 17h as before.
3. **controller**: bus mastering on, the controller out of reset (`CRST`),
   its stream counts read and the codecs that answered (`STATESTS`) noted.
   Nothing to give back: `quiesce()` turns it off.
4. **rings**: the CORB and RIRB pages, the release recorded first, and the
   command rings started on them.
5. **codecs**: every codec with an analog path probed and published in a free
   device slot with its PCM pages, up to four per controller and eight in
   all. A controller with none fails here and is given back as
   `UNSUPPORTED`, where before it stayed claimed and kept its rings.

`quiesce()` stops each codec's playback and capture streams through their
own stop, then clears RUN and the interrupt enables on every stream
descriptor the controller has, stops the command rings, turns the
controller's interrupts and DMA position buffer off and bus mastering off,
and reads all of it back. A stop frees the capture pages a recording
allocated, too. The device slots stay published to `audio::`, which cannot
take a backend back yet, so only the self-test, before `audio::` probes, ever
stops a controller.

`smoke lifecycle-azalia` runs it on QEMU's HDA with one duplex codec, its
third cycle playing and recording when it stops, then checks a stream on the
recorded WAV. `smoke lifecycle-azalia-multi` runs it on the `audio-devices`
machine, two controllers and three codecs (addresses 0 and 2 on the first),
then asserts what `audio-devices` does.

## USB host controllers

Each controller is an instance with its own record, in a slot whose index
is the local index `hc.cpp`'s table knows it by. The driver's `start()`,
which `hc::initialize()` calls, starts every free function of its kind in
PCI scan order and only then adds each to the table
(`hc::add_controller`), as `enumerate()` registers disks with `block::`
after `start()`. The table cannot take a controller back yet, nor can the
devices on it be detached from `input::`, `block::` and `net::`, so only
the self-test, which runs before `usb::initialize()`, ever stops one. All
four are polled: interrupts stay off in the controller and in the PCI
command register.

| | UHCI | OHCI | EHCI |
| --- | --- | --- | --- |
| registers | I/O BAR 4; legacy keyboard emulation off (`LEGSUP`) | BAR 0, mapped with `vm::map_device_registers` | BAR 0, mapped the same way; root ports counted |
| controller | global reset and host controller reset; root ports counted | taken from the firmware, interrupts off, reset | taken from the firmware (`USBLEGSUP`), interrupts off, halted, reset |
| buffers | the transfer descriptors and the control and bulk buffers every controller of the kind shares: the first to start allocates them, the last to stop frees them | the same | the same |
| schedule | the frame list and queue heads, then Run | the HCCA page, the lists, operational, the ports powered | the frame list and queue heads, both schedules running, `CONFIGFLAG` set, the ports powered |
| `quiesce()` | Run off, waits for HCHalted, interrupts off, bus mastering off; reads back HCHalted, Run and the interrupt enables | functional state back to reset with every list disabled, interrupts off, bus mastering off; reads back `HcControl` and `HcInterruptEnable` | Run and both schedules off, waits for HCHalted, interrupts off, `CONFIGFLAG` cleared, bus mastering off; reads back all of it |

xHCI keeps everything per controller. Its stages: **registers** (BAR 0,
mapped with `vm::map_device_registers`, the register blocks and limits
read), **controller** (taken from the firmware, halted, reset, 4 KiB pages
checked), **memory** (the device context array, the scratchpad, the
command and event rings and the bounce buffers, the release recorded first)
and **running** (Run, a No Op answered, Intel's switchable ports moved
here, every port powered). `quiesce()` turns Run and `USBCMD.INTE` off,
waits for HCHalted, which stops every ring, turns the interrupter's enable
and bus mastering off, and reads all of it back. Before, a start that
failed kept what it had allocated. The ports Intel's chipsets switch from
EHCI stay switched after a stop.

OHCI's and EHCI's buffers come before their controller stage, so nothing
slow sits between the reset and the schedule (an OHCI has 2 ms to be made
operational). A stopped EHCI clears `CONFIGFLAG`, which hands every port
back to its companions; its next start takes them again.
`bring_up` goes as far as the hub scan goes before a device is addressed:
the frame counter (UHCI's register, OHCI's HCCA word, which the controller
writes) seen to advance, then every root port with a device reset and
enabled. A stop leaves the ports as they are.

QEMU's EHCI, idle, moves its frame index only every few tens of
milliseconds, so `bring_up` gives it up to 200 ms; real hardware moves it
every microframe.

`smoke lifecycle-xhci` runs it on QEMU's `qemu-xhci`, `lifecycle-uhci` and
`lifecycle-ohci` on its PIIX3 UHCI and `pci-ohci`; `lifecycle-ehci` on the ICH9 EHCI and its three UHCI
companions (`lifecycle-selftest=ehci,uhci`), `lifecycle-ehci-ohci` on the
EHCI with two OHCI companions. Then the keyboard behind a full-speed hub
types `kbd-smoke`'s keys; on the EHCI machines the hub is handed to a
companion.

## References

A started device is in use while something holds it. The inventory, the
common device core, counts its holders per PCI function by kind
(`lifecycle::References`, `lifecycle::Holder`), as the roadmap names them:

| Kind | Who |
| --- | --- |
| `handle` | an open handle on the device |
| `session` | a class core keeping the device: a disk registered with `block::`, a backend `audio::` keeps, the card `nic::` bound, the display, input's devices, `random::`'s source, a controller in `usb::`'s table |
| `request` | a request queued on the device |
| `callback` | a callback the device may still run |

A holder takes its reference with `inventory::pci_reference(device, kind)`
while it uses the device and lets go with `pci_unreference`; a function that
is not `STARTED` cannot be held, and a kind with no holder lets nothing go.
`pci_references` reads the count.

**A stop asked for from outside the driver goes through
`lifecycle::request_stop(subject, device)`**: while the device has any
holder it returns `busy` and logs `lifecycle: <driver> <bus:slot.fn> is in
use (...); stop refused`, without calling the driver, so the device works
as before. With none it is the driver's `stop()`: `stopped`, or `failed`
when the device did not quiesce. A driver's own paths (a failed start
unwinding, a function with nothing on it given back) are not requests and
do not ask.

Today the holders are the class cores, each taking a `session` reference
on a device it keeps for good: the drivers take it on the core's behalf
where they hand the device over (`enumerate()` for the disks, the probe
`nic::`, `audio::`, `input::` and `random::` call, `virtio_gpu::initialize`,
`usb::hc::add_controller`). None of these cores can give a device back yet,
so the reference is never dropped and every such device refuses a stop:
what was a limitation written down below is now enforced. Handles, queued
requests and callbacks have no holder yet; they come with the consumers
that need them (D4's requests, D5's removal).

**Waiting for drainable holders (D4):** `lifecycle::request_stop_wait(subject,
device, timeout_ns, poll, poll_context)` waits for `Holder::request` and
`Holder::callback` references to drop (as `io::Queue` takes and drops them)
without holding the kernel lock across the wait (`smp::wait_for_interrupt()`),
stopping the device once drained or returning `busy` on timeout. Open handles
and class sessions are still refused immediately until their owners release them.

The snapshot shows the count: version 2 of `sxn_device_info` (and POSIX's
`savanxp_device_info`) ends in `handles`, `sessions`, `requests` and
`callbacks` ([DEVICE_INVENTORY.md](DEVICE_INVENTORY.md#the-call)), and
Device Manager's General tab says **In use** with the holders by kind.

## Recover

A device is `FAILED` when its driver could not make it quiet: a stop or a
failed start whose quiesce did not read back, or a device that failed while
running (an RTL8139 that does not come up). It keeps everything it took,
since memory it may still write is never freed, and nothing could use it
again until the reboot. `recover` is the way back.

**`lifecycle::request_recover(subject, device)`** is how anything but the
driver asks for it. It refuses, without calling the driver, when the driver
has no `recover` (`unsupported`), when the device is not `FAILED` with this
driver holding it (`not_failed`: a working device is stopped and started,
not recovered), and while the device has [holders](#references) (`busy`).
Otherwise the driver's `recover` (`lifecycle::Subject::recover`):

1. resets the device with the strongest reset the driver has, the one that
   puts its registers back to their power-on values;
2. quiesces it again and reads it back;
3. quiet: gives back everything its record holds, in reverse, and starts the
   device anew (`recovered`, `STARTED`; a start that fails gives everything
   back as any failed start does);
4. still not quiet: keeps everything and stays `FAILED` (`failed`).

The log says `lifecycle: <driver> <bus:slot.fn>: recovered`, `recover
failed`, or `recover refused, <why>`.

A class core holding a device that failed keeps it from being recovered,
as from being stopped: recovering it under the core would pull the device
from under its sessions. Taking it back first is the class core's part, and
comes with the management action that recovers a device in use (D6). So
today, outside the self-test, nothing recovers a device.

**Drivers with `recover`:** every driver on the contracts. Each one's reset:

| Driver | Reset |
| --- | --- |
| RTL8139 | `CR.RST`: every register back to its power-on value, receive and transmit off, the interrupt mask cleared |
| virtio (rng, net, blk, sound, input, gpu) | the device reset (status 0, read back), which is the strongest a virtio device has. `virtio_pci::reset_device` runs it whether or not the device already reads as quiet; `quiesce_device` leaves a device that did not read back `ready`, so the next try resets it again |
| AC'97 | `GLOB_CNT`'s cold reset held (the AC-link and the codec); the quiesce then resets the PCM out engine's registers (`CR.RR`). `start()` lets the cold reset go |
| ATA | SRST on each channel with nIEN set, then a bounded wait for BSY to clear |
| AHCI | `GHC.HR`, read back within a second (AHCI 1.3.1, 10.4.3). It spins every port down and clears `PxSIG`; `start()` does not count on the firmware for either: it spins each port up and takes the signature with FIS receive on (10.1.1, 10.1.2) |
| NVMe | `CC.EN` cleared even if the controller never became ready (a controller reset), with no shutdown asked of it |
| HD Audio | `GCTL.CRST` cleared and read back. No verb goes to the codecs first: a controller that did not quiesce may not carry them. `start()` takes it out of reset |
| UHCI | `USBCMD.HCRESET` |
| OHCI | `HcCommandStatus.HCR` |
| EHCI | Run off and halted, then `USBCMD.HCRESET` |
| xHCI | Run off and halted, then `USBCMD.HCRST` and the wait for `CNR` to clear |

A USB controller brought back is started outside `hc.cpp`'s table, like any
controller its holder let go of: only one no holder holds can be recovered.

`lifecycle::inject_quiesce_failure(driver)` makes the next quiesce of that
driver report the device not quiet, once; a driver with `recover` asks
`lifecycle::quiesce_injected` after it reads the device back.

## The self-test

One test for every driver written to the contracts
(`kernel/lifecycle_selftest.cpp`). A driver hands it a `lifecycle::Subject`:
its name, how many stages its start has, and its own `find` (the nth device
it could take), `start`, `bring_up` (as far as its class core would take
it; optional), `stop`, `idle` (none of its state for that device left) and
`vector` (where its interrupt is, 0 when it polls). Every call but `find`
names the device, so a driver with several instances is tested one at a
time. Adding a driver is one entry in `kSubjects`.

Boot option `lifecycle-selftest=<driver>[,<driver>...]` runs it right after
`inventory::initialize()`, before USB, input or any other class core takes
a device. Each named driver must have at least one device to test, or the
test fails; a name not in `kSubjects` fails too. Every device its `find`
returns is tested, each left free before the next is looked for:

- One start and stop first, before anything is counted: it must work, and it
  maps the register windows the driver keeps for the rest of the boot, whose
  page tables stay. Every later start reuses them, so from then on the free
  page count must come back exactly.
- A failure injected at each stage: the start returns false, the free page
  count is what it was, no range is claimed, the driver is idle, and the
  device is listed `UNBOUND`, with `START_FAILED` and the driver's name from
  stage 2 on (stage 1 fails before the claim, so the device is as it was).
- Four starts and stops, the third brought up when the driver can be: after
  each stop the pages, the claims and the state are back, the driver is
  idle, and its vector's chain is one handler shorter. The third is also
  held: with a `session` reference taken, `request_stop` must be refused
  with the claims, the free pages and the state as they were; let go, the
  same request stops it.
- For a driver with `recover`: `request_recover` is refused on a free and on
  a working device; the device, started and held, then fails its stop (an
  injected quiesce failure) and must be `FAILED` with its claims and pages
  kept; recover is refused while it is held; let go, a recover whose
  quiesce fails again (injected) keeps everything, and the next one brings
  it back `STARTED`, and its `bring_up`, when it has one, must work again;
  a stop then leaves nothing behind. The log line of the
  device adds `recovered from a failed stop`.
- The device is then taken by its class core as usual, and the scenario
  must pass over it: `netsmoke` for the RTL8139, interrupts included.

The log ends in `lifecycle: selftest passed`, or `lifecycle: selftest failed:
<driver>: <step>`.

The same option runs a second half once every driver has started and the
class cores have taken their devices, before `init`
(`lifecycle::run_held_selftest`): every `STARTED` device of the named
drivers must have a holder, and `request_stop` on it must be refused with
the device still started and its claims intact. Each named driver needs at
least one; the log adds `lifecycle: held selftest passed`. So every
`lifecycle-*` scenario also proves its class core holds the device, and the
scenario's own check that the device still works comes after the refusal.

`smoke lifecycle-rtl8139` runs `lifecycle-selftest=rtl8139` on the default machine;
`smoke lifecycle-rtl8139-iommu` with AMD-Vi translating, where each cycle
also creates and destroys the card's domain and its page tables, which the
page count covers. `smoke lifecycle-ac97` runs `lifecycle-selftest=ac97` on
QEMU's AC97, its third cycle playing silence when it stops, then plays a
stream. `smoke lifecycle-virtio-rng` runs `lifecycle-selftest=virtio-rng`,
then `smoke`, which finds it started with its claimed range, after the
generator was seeded from it. The pure part has `lifecycle-test` on the host.

## Not covered yet

- **References** ([above](#references)): only class sessions hold devices
  so far, and a stop never waits. Requests, callbacks and a stop that waits
  are D4's; handles are D5's, with `remove`.
- **The RTL8168**, the one driver left that claims a PCI function. QEMU
  does not emulate it, so it moves when it can be run on a machine
  ([POLISH_ROADMAP.md](../roadmaps/open/POLISH_ROADMAP.md#8-real-hardware) H-2). What
  hangs off a started device (the USB devices on a host controller, the
  block devices `partition` hangs off) needs its class core's help to stop.
- **Devices a class core holds.** `vblk0`, the ATA, AHCI and NVMe disks, the HD
  Audio codecs, the USB host controllers and the virtio-gpu display stay
  started once `block::`, `audio::`, `usb::` and `display::` take them: none
  of these cores can give a device back yet, so their reference stays and a
  stop is refused. Stopping them needs that, and the display a way to map
  and unmap surfaces without growing the kernel's mapping window.
- **IOMMU interrupt entries.** `iommu::allow_interrupt` has no counterpart:
  an MSI-X vector a stopped device was allowed stays allowed in the
  remapping table. With bus mastering and MSI-X off the device cannot use
  it; a revoke call comes with the first driver that moves between vectors.
- **PIC lines** are taken back and masked (`arch::unregister_irq_handler`).
  virtio-gpu's INTx fallback was run once by hand, QEMU's `virtio-vga` with
  `vectors=0`: every start arms line 10, the self-test passes with nothing
  left, and the display comes up; but no interrupt arrives on the line, since
  the kernel cannot route the PIC fallback on q35, so the driver polls, as it
  did before. No scenario covers it.
