# The driver framework: TKD, IUD and one driver API

Status: **M1 to M5 and F1 to F5 landed in QEMU (2026-12-25; M1, M2 and M4 also verified on the Ryzen).** Today the RTL8139 (`drivers/rtl8139/rtl8139_sdf.c`) runs from one unchanged C source as a TKD (`kernel/sdf_host.cpp`), as an IUD (`/system/iud_rtl8139.sxe` over `system/sdf/sdf_user_host.c`, supervised by `driverd` with restart/backoff/give-up and full containment in both confined AMD-Vi/VT-d and unconfined modes), and under the CTest test host (`sdf-rtl8139-test`, `sdf-qualification-test`). Firmware loading (`sdf_firmware_load`), the USB client API (`include/sdf/sdf_usb.h`, `SXN_SYS_DEVICE_USB_OP`), and declarative TKD/IUD promotion lists (`cmake/Drivers.cmake`) with compile-time capability gates (`SDF_TKD_FORBIDDEN_CAPS`) are all in place. Remaining hardware-only work: physical Intel VT-d check, per-driver hardware soaks before promotion, and the standalone RTL8188CE Wi-Fi driver project. Every other driver is still a C++ file linked into the kernel and registered by hand in `kernel/kernel_main.cpp`
([DRIVERS_ROADMAP.md](DRIVERS_ROADMAP.md#current-implementation)).

This page is the plan for two kinds of driver over one API, and for the IOMMU
work that gives an IUD its confined mode. It builds on the common device foundation in
[DRIVERS_ROADMAP.md](DRIVERS_ROADMAP.md) (inventory, binding, DMA) and does
not replace it.

## The short version

- **Two kinds of driver.** A **TKD** (Trusted Kernel Driver) runs inside the
  kernel. An **IUD** (Isolated Userland Driver) runs as its own process and
  can crash, hang or be restarted without taking the kernel with it.
- **One API for both**, working name **SDF** (Savan Driver Framework), in the
  manner of Windows' KMDF and UMDF. A driver is written once against SDF and
  built for either host. Which host it runs in is a build decision, not a
  property of its source.
- **Isolation is a property of the driver, not a stage of its life.** A new or
  doubtful driver starts as an IUD. It may be promoted to a TKD after it
  passes the [promotion gates](#f5--promotion-and-qualification), and it may
  equally stay an IUD forever. "Experimental" is a separate label.
- **The IOMMU is strictly optional, never a fixed system requirement.** With
  one enabled (`iommu` boot option), an IUD for a bus-mastering PCI device is
  confined against its device too. Without one (no IOMMU hardware, disabled in
  firmware, or `noiommu`), the device can still write anywhere in physical
  memory, so the same IUD runs unconfined: no safer than a TKD against its
  device, safer than a TKD against its own code. The system, and every driver
  in it, is guaranteed to run without an IOMMU ([Without an IOMMU](#without-an-iommu)).
  Phases M1 to M4 landed before any SDF code so that the confined mode exists
  from the first IUD, not because an IOMMU is required.
- **The motivating device** is the Ryzen host's Wi-Fi card, a Realtek
  RTL8188CE (`10ec:8176`,
  [RYZEN5_1600_VEGA56.md](../../hardware/RYZEN5_1600_VEGA56.md)), whose Linux
  driver has a reputation for freezing the machine. It is the last phase
  here, not the first: it also needs an 802.11 stack and vendor firmware.

## What an IUD contains, and what it does not

The claim "an IUD cannot take the system down" is only as true as this table.
It is the reason for the order of the phases.

| Failure | Contained by |
| --- | --- |
| A bug in driver code: bad pointer, infinite loop, failed assertion, heap corruption | The process boundary. The supervisor ends and restarts the host |
| The device is programmed to DMA outside its buffers | The IOMMU domain (M3). Without an IOMMU: **not contained** |
| The device raises an interrupt it was never given (a forged MSI write) | Interrupt remapping (M4). Without it: **not contained** |
| An interrupt storm, or a host that never acknowledges | The kernel masks the source and leaves it masked until the host re-arms it |
| The host dies with DMA in progress | Bus mastering off, the domain emptied, the function reset; DMA memory is freed only once the device provably cannot reach it |
| A register read that never completes, or a link error that stalls the bus | **Nothing.** That is hardware; no privilege level helps |
| The device's own firmware hangs | The system stays up; the device is marked failed until it is reset or the machine restarts |

Consequences recorded as rules:

- **A confined IUD for a bus-mastering PCI function requires a per-device
  IOMMU domain and interrupt remapping.** On a machine without them the same
  driver runs as an **unconfined** IUD, by default. It still gains crash and
  hang containment for its own code; it is no safer than a TKD against its
  device, and no less safe either. Device Manager shows the mode of every
  instance, and a machine-wide setting, changed only while elevated,
  **requires confinement**: with it on, an IUD that cannot be confined does
  not start and its instance is reported as such.
- **Only `driverd` hands out a DMA claim.** An unconfined IUD holds a
  capability equal to writing physical memory, so the claim that carries DMA
  is created only by the system and reaches a host only as a handle passed at
  spawn. No other process can obtain one, confined or not.
- **A USB IUD needs no IOMMU.** It only submits transfers; the host controller
  driver, a TKD, does the DMA. That is the cheapest confinement there is, and
  it is why the USB client API has its own phase.
- **The boot path stays TKD.** An IUD starts after the root is mounted and the
  driver service is up. The system disk, the display, the keyboard and
  pointer that answer the elevation prompt
  ([USERS_AND_PERMISSIONS.md](../../kernel/USERS_AND_PERMISSIONS.md#elevation)),
  and everything the rescue system uses must have a TKD.

## Decisions

### One source, three hosts

A driver's source includes only the SDF headers (`include/sdf/`, working
path) and is compiled, unchanged, by three hosts:

| Host | Where the driver runs | What implements SDF |
| --- | --- | --- |
| Kernel host | Linked into the kernel: a TKD | Thin calls onto `pci::`, `vm::`, `memory::`, `iommu::`, the interrupt and timer code and the class cores |
| User host | A SUN process, one per bound device instance: an IUD | A library over the Sx device calls below, with a single-threaded event loop |
| Test host | The build machine, under CTest | A simulated device with scripted registers, interrupts and injected faults |

- SDF is a **C API** with C linkage. The kernel is C++ and SUN programs are
  C; both can compile it.
- Compatibility is **at the source level**. There is no stable driver binary
  ABI, and a TKD is still linked into the kernel statically. Runtime kernel
  modules and driver packages remain a separate project.
- The **test host is not optional**. It is where fault injection is cheap
  (a register that never becomes ready, an interrupt that never comes, a DMA
  allocation that fails), and it follows the repository's habit of testing
  parsers and cores on the host first.
- Driver source is a **freestanding subset**: no floating point (the kernel
  is built `-mno-sse`), no global constructors, no threads of its own, no
  libc beyond what SDF provides, no system call, no kernel header, and no
  inline assembly ([ARCH.md](../../kernel/ARCH.md)).

### The execution model: serialized and non-blocking

Two facts about today's kernel shape the whole API. Kernel code runs under
one global lock ([SMP_ROADMAP.md](SMP_ROADMAP.md)), and it cannot sleep on its
system-call stack ([DRIVERS_ROADMAP.md](DRIVERS_ROADMAP.md#d4--dma-and-asynchronous-io-contracts)).
A model that needed either to change would tie the framework to the lock
split.

- **SDF serializes every callback of one device instance.** Start, stop,
  interrupt, timer, deferred work and class requests never run concurrently
  for the same instance. The kernel host gets that from the global lock
  today and from a per-instance lock later; the user host gets it from its
  event loop. A driver takes no lock of its own by default.
- **Callbacks do not block.** A driver expresses a wait as a timer or a
  completion, not as a sleep. Hardware-mandated short delays use a bounded
  busy wait.
- **Blocking work is a declared capability.** A driver that needs to sleep
  (a port of a driver written around `tsleep`) declares it. The user host
  always offers it; the kernel host does not until the kernel has worker
  contexts that may sleep. A driver that declares a capability the kernel
  host lacks **cannot be built as a TKD**, so that promotion gate is checked
  by the compiler rather than by review.

### The mechanism is the kernel's, the policy is a service's

- The **kernel** owns: the device claim, mapping a function's regions into a
  process, interrupt delivery as waitable objects, DMA memory and the IOMMU
  domain, the function reset, and the teardown when a claim's last handle
  closes. It never decides which driver a device gets.
- A SUN system service, working name **`driverd`**, owns: matching instances
  from the inventory
  ([D1](DRIVERS_ROADMAP.md#d1--common-inventory-and-the-first-management-api))
  against the installed IUDs, starting one host process per bound instance,
  restarting it with backoff, giving up after repeated failures, and
  reporting state. It is started by init and takes a port name under `sys.`.
- An IUD is an SXE image under `/system/drivers/` (working path). Its match
  table and declared capabilities are data in the image, read by `driverd`
  without running it.
- A host is started with **handles, not ambient authority**: the claim and
  its class channel, passed at spawn (`SXN_SYS_SPAWN_EX`). It must not be
  able to open raw devices, write system files or claim a second device.
  Whether that needs a dedicated identity beside the user and the system is
  [open](#open-questions).

### The class core never waits for a host

A class core (`nic::`, `block::`, `audio::`) is called under the global lock
and must stay correct when the host on the other side is dead.

- The kernel end of an IUD is a **class proxy**: an ordinary class driver
  (`nic::Driver` and its `Nic` table, for the first one) whose operations
  only enqueue to, and drain from, rings in a section shared with the host.
  A full ring is a failed or dropped request, never a wait.
- Every request the proxy accepted **completes exactly once**, with an error
  if the host went away.
- The classes must learn that a device can **arrive after boot and leave at
  any time**. `nic::bind_best()` chooses one NIC during boot and keeps it;
  an IUD NIC appears later and disappears on every restart. That change to
  `nic::` and `net::` is a prerequisite of F2, not a detail of it.
- Legacy drivers keep their class interfaces. Nothing is rewritten in bulk:
  a driver moves to SDF in its own commit, when it is touched or when it is
  wanted as an IUD.

### Promotion is optional and reversible

- A driver's mode is one entry in the build (working design: one CMake list
  of TKDs, one of IUDs). Promotion moves the entry; the source does not
  change.
- Some drivers are **IUD by design** and are never candidates: anything that
  links a large stack or needs files, such as an 802.11 driver. They declare
  it (`SDF_CAP_USERLAND_ONLY`), which also lets them use SUN directly.
- **Demotion is the same move backwards.** A TKD that turns out unstable on
  some machine goes back to being an IUD without being rewritten. Running a
  TKD's source as an IUD to diagnose it is the same mechanism.

### Without an IOMMU

**Policy: IOMMU is permanently optional and will never become a mandatory
requirement of SavanXP.** Most of the older targets
([REAL_HARDWARE.md](../../hardware/REAL_HARDWARE.md)) do not have an IOMMU,
and even on machines that have one it stays opt-in via the `iommu` boot option
(`noiommu` always wins). The framework and every driver are designed to be
useful with or without an IOMMU, so no part of the OS requires one.

- **Refusing an unconfined IUD protects nothing.** On a machine without an
  IOMMU the alternative is the TKD of the same driver, which is equally
  unconfined against its device and also takes the kernel down with its own
  bugs. A driver that is userland-only by design (`SDF_CAP_USERLAND_ONLY`,
  such as the Wi-Fi driver) has no TKD at all; refusing it would make the
  IOMMU a requirement for that device.
- **This is where Windows stands too.** UMDF does no DMA: every
  bus-mastering device has a KMDF driver in the kernel, kept honest by
  signing, certification and Driver Verifier rather than by isolation, and
  Windows runs without an IOMMU, using one when present (Kernel DMA
  Protection for hot-plugged devices, VBS). SDF goes one step further, since
  an unconfined IUD keeps the process boundary a KMDF driver lacks.
- **A split driver is a per-driver option, not a mechanism.** A device can be
  confined without an IOMMU when the host never writes a device address: a
  small TKD owns the descriptor rings and the registers that take addresses,
  and the IUD works with buffer indices, as WDDM splits a display driver
  into a kernel part that programs DMA and a user part that does not. It
  depends on each device's register and descriptor layout, so it is
  considered only when a driver justifies it, and it is not planned here.
- **Every IUD scenario runs in both modes.** A smoke that proves an IUD
  works runs once with an emulated IOMMU and once with none; only the
  containment checks that need a domain or remapping are confined-only.

## The IOMMU phases

The kernel gains an `iommu::` layer with one API over two implementations.
AMD-Vi comes first: the motivating card is in an AMD machine. The work is
independent of the SDF phases and of
[DRIVERS_ROADMAP.md](DRIVERS_ROADMAP.md) D1 to D4, and can start now.

Which targets have a usable IOMMU is not known for any of them: it depends on
the chipset and on a firmware setting. Finding out is the first gate.

### M1 — discovery and report

Read-only; no behavior change.

- Parse the ACPI **IVRS** (AMD-Vi) and **DMAR** (VT-d) tables with the
  bounded readers of `acpi_tables`: firmware is a hostile input
  ([KERNEL_SECURITY.md](../../kernel/KERNEL_SECURITY.md#acpi-table-walk)), so
  every length, device range and address is checked, and the parser is tested
  on the host against tables built to be wrong.
- Record per unit: its register base, the device ranges and aliases it
  covers, the reserved memory ranges the firmware demands stay mapped (IVMD,
  RMRR), whether it supports interrupt remapping, and whether the firmware
  left it enabled.
- Boot log: `iommu: AMD-Vi, 1 unit, interrupt remapping available` or
  `iommu: none`.

**Done when:** QEMU with an emulated `amd-iommu` and with `intel-iommu` each
report correctly, a machine without one reports `none`, and the malformed
tables are refused by name. Each verified target's hardware page records what
it reports with the firmware's IOMMU setting on.

**State:** the QEMU half is done (`iommu-tables-test`, smokes `iommu-amd`,
`iommu-intel`, `iommu-none`). The Ryzen's page has its report
([RYZEN5_1600_VEGA56.md](../../hardware/RYZEN5_1600_VEGA56.md#the-iommu-runs-2026-11-20));
the other verified targets still owe theirs.

### M2 — AMD-Vi on, one identity domain

Turn translation on without changing what any driver sees.

- Build the device table, the command buffer, the event log and the I/O page
  tables; take the unit over from the firmware whatever state it left.
- Every device goes into one shared **identity domain** covering usable RAM
  plus the firmware's reserved ranges, so existing TKDs keep handing physical
  addresses to their devices unchanged.
- I/O page faults are read from the event log and written to the system log
  with the offending function and address.
- Opt in with the `iommu` boot option; `noiommu` always wins. IOMMU remains
  strictly optional across all targets rather than a mandatory requirement.

**Done when:** the core, network, audio, USB and disk smokes pass in QEMU
with `amd-iommu` and the option on; a Ryzen run with the firmware's IOMMU
enabled is recorded on its hardware page; a fault is reported and survived;
`./tools/verify_doom_persistence.sh` passes.

**State:** done in QEMU. With `--iommu amd --boot-options iommu`, `smoke`
(AHCI, NVMe and IDE disks), `net-smoke`, `tcp-smoke`, `ac97-stream`,
`hda-stream`, `usb-kbd-smoke`, `usb-hotplug-smoke` and `diskmgmt-smoke` pass
with no I/O page fault logged; `iommu-amd-on` reports and survives faults. On
2026-11-20 the Ryzen ran three minutes with `iommu`, every device in use and
no fault ([RYZEN5_1600_VEGA56.md](../../hardware/RYZEN5_1600_VEGA56.md#the-iommu-runs-2026-11-20)).
Done; translation stays strictly optional (`iommu` opt-in, `noiommu` always wins).

### M3 — per-device domains and the `iommu::` API

The piece the framework stands on.

- `iommu::` gains: create and destroy a domain, attach a function to it, map
  and unmap ranges of **device addresses** to physical pages, flush after an
  unmap, and a **blocked domain** with no mappings at all.
- A domain covers an **isolation group**: the functions the unit cannot tell
  apart (a conventional PCI device behind a PCIe bridge, a function with
  aliases). A group is attached as a whole or not at all.
- An unowned, failed or removed function moves to the blocked domain. That is
  what makes freeing DMA memory after a failed stop provable instead of
  hopeful.
- A fault is delivered to the owner of the domain as well as logged.
- Devices with 32-bit DMA can be given low device addresses for high pages.
  That removes the need for `allocate_contiguous_pages_below` on such
  machines; it is a benefit, not a goal of this phase.

**Done when:** a TKD moved into its own domain works unchanged; the same
driver with one of its buffers deliberately left unmapped produces a named
fault, the kernel stays up and the device ends in the blocked domain; host
tests cover the page-table and group arithmetic.

**State:** done in QEMU. The RTL8139 runs in a domain of its own at device
addresses that are not its buffers' physical ones, and `net-smoke` and
`tcp-smoke` pass with it there; `iommu-rtl8139-fault` leaves a transmit
buffer unmapped and the card ends blocked with the kernel running;
`amd-vi-tables-test` and `iommu-tables-test` cover map, unmap, freeing and
the alias groups; `iommu-amd-on` drives the whole API through edu. Groups
come from the IVRS's aliases only, and devices no driver moved stay in the
identity domain until F1 ([IOMMU.md](../../kernel/IOMMU.md#pending)).

### M4 — interrupt remapping

Without it a device that can write to the MSI address window can raise any
vector on any core, IOMMU domain or not.

- Route MSI, MSI-X and IOAPIC interrupts through the unit's remapping table;
  a function may raise only the entries it was given.
- This also removes the limit recorded in
  [SMP_ROADMAP.md](SMP_ROADMAP.md): a core with an APIC ID above 254 can then
  receive device interrupts.

**Done when:** every smoke of M2 passes with remapping on; a function that
raises an entry it does not own is refused and reported; the SMP smokes keep
their interrupt distribution.

**State:** done in QEMU but for two things. Every M2 smoke passes with
remapping on, and QEMU's trace shows the I/O APIC's and virtio's interrupts
going through the remapping tables; `smoke --smp 4` and `kbd-smoke` keep
`ioapic::spread`'s distribution. edu's MSI with no entry is refused and one
with an entry arrives (`iommu-amd-on`), but QEMU does not log the refusal, so
"reported" is only shown on its standard error until hardware runs it. And
the entries are 32-bit, so the APIC-ID limit above stays until the 128-bit
ones (x2APIC and GA support) are used. QEMU also loses a remapped interrupt's
trigger mode; the kernel's directed EOI for that is in
[IOMMU.md](../../kernel/IOMMU.md#qemus-amd-iommu-as-measured-qemu-111). On the Ryzen
both I/O APICs and every device's interrupts ran remapped with nothing
refused; a refusal on hardware has still not been provoked.

### M5 — VT-d

The same `iommu::` API over Intel's DMAR units, tested with QEMU's
`intel-iommu` and on whichever Intel target reports one. It can land any time
after M3 and gates nothing on the Ryzen.

**State:** **done in QEMU (2026-12-25).** `vt_d_tables.{hpp,cpp}` and
`vt_d.{hpp,cpp}` implement 39-bit/48-bit second-level page tables, copy-on-write
per-bus context tables, queued invalidation, fault recording drain, per-device
domains with blocked-domain teardown, and interrupt remapping (remappable MSI
and I/O APIC redirection formats via `iommu::format_msi` /
`iommu::format_ioapic_rte`). `vt-d-tables-test` and QEMU smokes `iommu-intel`,
`iommu-intel-on`, `net-smoke` (with `SAVANXP_IOMMU=intel`), and
`iud-rtl8139-confined-intel` all pass. Physical Intel VT-d hardware verification
remains pending.

## The framework phases

These consume the foundation of [DRIVERS_ROADMAP.md](DRIVERS_ROADMAP.md): D1
for instance identities, D3 for exclusive claims and the lifecycle states, D4
for the DMA contract. SDF is the form those contracts take when driver code
sees them, so the two are designed together and neither defines them twice.

### F1 — SDF and the kernel host

- The headers, the kernel host and the test host.
- **The consumer is the RTL8139**: its driver is rewritten against SDF and
  stays a TKD. It is small, QEMU emulates it, and its smokes already exist,
  so a regression shows at once.
- Needs at least the exclusive claim of D3, so an SDF driver and a legacy
  probe cannot both take one function.

**Done when:** the network smokes pass on the SDF RTL8139; the same source
passes the test host's suite, including injected failure at every start
step; the legacy `rtl8139.cpp` is gone.

**State:** **done (2026-12-25).** The freestanding C headers (`include/sdf/sdf.h`,
`include/sdf/sdf_nic.h`), the kernel host (`include/kernel/sdf_host.hpp`,
`kernel/sdf_host.cpp` over D3 lifecycle/claims and D4 `dma::Context`), and the
CTest host harness (`tests/host/sdf_test_host.{h,c}`) landed with the RTL8139
(`drivers/rtl8139/rtl8139_sdf.c`) as first consumer; legacy `kernel/rtl8139.cpp`
is removed. `sdf-rtl8139-test` (57 checks, including injected failure at every
start step, polling fallback, reset timeout, failed quiesce + recover, and DMA
fault) and QEMU smokes `net-smoke`, `tcp-smoke`, `lifecycle-rtl8139`,
`lifecycle-rtl8139-iommu`, `iommu-rtl8139-fault`, `dma-io-smoke`, and
`dma-io-iommu` all pass.

### F2 — the Sx device surface, the user host and `driverd`

- The Sx calls in [The Sx surface](#the-sx-surface-under-the-user-host), their
  SUN wrappers with `nativetest` assertions
  ([SUN.md](../../userland/SUN.md)), the user host library, `driverd`, and the
  `nic::` class proxy.
- **The consumer is the same RTL8139 source, built as an IUD.** A build
  switch picks the host; nothing else differs.
- Needs M3 and M4 for the confined mode, and a `nic::`/`net::` that accepts a
  NIC arriving late and leaving. The unconfined mode needs neither M3 nor M4.
- The mode is chosen at claim time: confined when the machine has a domain
  and remapping for the function, unconfined otherwise, refused when the
  machine requires confinement and cannot give it.

**Done when:** a QEMU smoke boots with an emulated IOMMU and another with
none (`iommu-none`); in both `driverd` starts the RTL8139 host, the network
smokes pass through it, and the inventory reports the mode it got (confined,
unconfined). With confinement required and no IOMMU, the host is not started
and the instance says why. The TKD build still passes the same smokes;
throughput in each mode is measured and recorded, with no promise attached.

**State:** **done (2026-12-25).** The Sx device surface (`SXN_SYS_DEVICE_CLAIM`
through `SXN_SYS_DEVICE_POLICY`, `kernel/iud.cpp`, `include/sxn/sxn.h`,
`nativetest`), late-arriving/leaving `nic::unbind`, the SDF user host
(`system/sdf/sdf_user_host.c`), `/system/iud_rtl8139.sxe` (compiling
`drivers/rtl8139/rtl8139_sdf.c` unchanged) and `/system/driverd.sxe` landed.
`iud-rtl8139-unconfined` (`iommu: none`), `iud-rtl8139-confined` (AMD-Vi +
interrupt remapping, domain 3), `iud-rtl8139-refused` (`require-confinement`),
`native-test` and TKD `net-smoke` all pass in QEMU. (Throughput comparison
between TKD and IUD modes remains to be measured under KVM.)

### F3 — supervision and containment

Each row of [the table above](#what-an-iud-contains-and-what-it-does-not)
becomes a test.

- The host is killed mid-traffic, loops forever, stops acknowledging its
  interrupt, programs a DMA address outside its domain, and exits during
  start. Each time: the kernel stays up, pending requests fail once, the
  function is reset and blocked, the host restarts, and the network comes
  back without a reboot. The DMA case runs confined only; every other case
  runs in both modes.
- A host that keeps failing is given up on with a reason that the inventory
  and Device Manager show: mode (TKD, confined IUD, unconfined IUD), state,
  restart count, last fault.
- A device that cannot be reset stays blocked and is reported failed; its DMA
  memory is kept rather than freed under a device that may still write.

**Done when:** all of those are smokes, and none leaks a claim, a domain, a
section or an interrupt route across twenty restarts.

**State:** **done (2026-12-25).** `driverd` supervises managed IUD hosts with
automatic restart, exponential backoff and a 5-failure give-up limit
(`SXN_DEVICE_REASON_HOST_GAVE_UP`, shown in Device Manager). `kernel/iud.cpp`
calls `net::interface_lost()` on teardown (preserving static IPv4 for non-DHCP
NICs), enforces a 500 ms masked-INTx re-arm deadline (`iud::tick`), blocks the
device on DMA/IRQ faults, and exposes `SXN_DEVICE_POLICY_GET_LIVE_CLAIMS`.
QEMU smokes `iud-f3-soak20` (unconfined), `iud-f3-soak20-confined` (AMD-Vi,
20 restarts with zero leaked claims/domains), `iud-f3-soak20-confined-intel`
(Intel VT-d), `iud-f3-giveup`, `iud-f3-dma-fault` (AMD-Vi confined DMA fault +
automatic network recovery), `iud-f3-dma-fault-intel` (Intel VT-d),
`iud-f3-irq-timeout` (masked-IRQ deadline + recovery) and `devmgmt-smoke` all
pass.

### F4 — firmware files and the USB client API

Two additions, each landing with its consumer and not before.

- **Firmware:** `sdf_firmware_load` reads an image by bare name from
  `/system/firmware/` (working path) and nowhere else. A TKD that needs one
  cannot start before the root is mounted.
- **USB:** claim an interface and submit control, bulk and interrupt
  transfers from an IUD, with the host controller drivers unchanged. The USB
  stack's own class drivers (`kernel/usb/usb_internal.hpp`) are untouched.

**State:** **done (2026-12-25).** `sdf_firmware_load`/`sdf_firmware_free` landed
across all three hosts (strict bare-name validation, `/system/firmware/` only,
4 MiB cap) and the USB client API (`include/sdf/sdf_usb.h`, `usb::client::` in
`kernel/usb/usb_client.cpp`, `SXN_SYS_DEVICE_CLAIM_USB` + `SXN_SYS_DEVICE_USB_OP`,
`sxn_device_usb_op`) landed without modifying any host controller or USB class
driver. Host test `sdf-f4-test` and QEMU smokes `native-test` and `usb-kbd-smoke`
pass.

### F5 — promotion and qualification

A driver moves from the IUD list to the TKD list only when all of these hold,
and the evidence is recorded with the change:

- it builds for the kernel host, so it declares no capability that host
  lacks;
- it passes the test host's suite, fault injection included;
- as an IUD it completed a recorded soak on real hardware with no restart, no
  IOMMU fault and no masked-interrupt timeout;
- repeated start, stop and reset leak nothing;
- it is not on the boot path by accident: a TKD starts before the root, and
  its start must not depend on files.

**State:** **done for the framework gates (2026-12-25).** `cmake/Drivers.cmake`
holds the declarative TKD and IUD driver lists (`SAVANXP_TKD_SDF_SOURCES`,
`SAVANXP_IUD_SDF_DRIVERS`), `include/sdf/sdf.h` enforces compile-time TKD
eligibility (`SDF_TKD_FORBIDDEN_CAPS`, `SDF_ASSERT_TKD_ELIGIBLE`) mirrored by
`sdf_host::driver_supported()`, and `sdf-qualification-test` verifies capability
gating and 20-cycle start/stop/recover zero-leak qualification for the RTL8139.
Physical-hardware soak evidence is recorded per driver as each is promoted.

## Wi-Fi: the RTL8188CE

A project of its own, listed here because it is why the framework exists and
because it fixes what the framework must provide.
[REAL_HARDWARE.md](../../hardware/REAL_HARDWARE.md) calls wireless out of
scope; that stays true until this starts.

- The card is a softMAC device: scanning, association, rate control and the
  WPA handshake all happen in the host's software. OpenBSD drives it with
  `rtwn(4)` over its `net80211`, and this tree already ports from OpenBSD
  ([AZALIA.md](../../kernel/AZALIA.md)); that is the candidate source, pinned
  and mapped the same way.
- The driver and the 802.11 stack are **one IUD, userland-only by design**.
  It presents an Ethernet-shaped interface to `net::` through the same proxy
  as the RTL8139, plus a control channel (scan, join, status) for a SUN Wi-Fi
  tool.
- It needs from SDF: MMIO, MSI or INTx, DMA rings, timers, firmware loading,
  blocking work, and files for the saved network.
- The firmware image is Realtek's. Its redistribution terms are checked and
  recorded under `docs/third-party/` before it ships in an image; until then
  the user supplies the file.
- Order: the chip comes up and reports a scan; an open network carries
  traffic; WPA2-PSK; the tool. Each is verified on the Ryzen, since QEMU does
  not emulate the card.

## What the common API has to provide

The list is the analysis of what a driver in this tree already does by hand
(`rtl8139.cpp`, `ahci.cpp`, the virtio transport, the Azalia port and its
`bus_space`/`bus_dma` replacement in `kernel/azalia/azalia_port.hpp`), turned
into calls that have an implementation in all three hosts. Names are working
names; the areas are the commitment.

### Declaration, matching and lifecycle

| Piece | Contract |
| --- | --- |
| Driver descriptor | Name, version, the SDF version it was written for, device class, match table, declared capabilities, callback table |
| Match table | PCI: vendor, device, subsystem, class code, revision range. USB: vendor, product, class, subclass, protocol. Data only, readable without running the driver |
| `probe` | "Is this instance mine, and how well?" No side effects on the device. The best match wins; ties are refused, not guessed |
| `start` | Acquire resources and bring the device up. A failure rolls back exactly what was acquired; the host does it, not the driver |
| `quiesce` | Stop new work and stop the device's DMA and interrupts. Must be provable: it returns only when the device is quiet, or fails |
| `stop` / `remove` | Orderly release, or surprise removal where the hardware is already gone and nothing may touch it |
| `recover` | Reset and restart in place after a detected fault |
| Power | `suspend` and `resume` slots reserved in the table and unused until [D6](DRIVERS_ROADMAP.md#d6--management-actions-and-power-transitions) defines them |

The states are those of
[D3](DRIVERS_ROADMAP.md#d3--instance-binding-resources-and-lifecycle), not a
second set.

### Bus resources

- **Configuration space:** read anything of the driver's own function. Writes
  are filtered: the command register, the BARs, the MSI and MSI-X
  capabilities and power management belong to the host. Bus mastering is
  enabled by the host when DMA is first allocated and disabled at quiesce.
- **Memory regions:** map a BAR and get an accessor; `read8/16/32/64` and the
  matching writes. The accessors carry the rules of
  [VIRTIO.md](../../kernel/VIRTIO.md): a 64-bit register is two 32-bit
  halves, low first, unless the driver asks otherwise. Mapped uncached and
  never executable. Pages overlapping the function's MSI-X vector table or PBA
  (`pci_rules::page_excluded_by_msix`) are left unmapped in `iud::bar_map` (and
  a dedicated MSI-X-only BAR is refused with `-SX_EPERM`). Host-owned PCI
  capabilities (PM, MSI, PCIe, MSI-X, AF) are likewise blocked from IUD
  config-space writes (`pci-rules-test`).
- **Port I/O:** the same shape. In the user host each access is a checked
  system call, which is slow and acceptable for the legacy devices that need
  it. Using it marks the driver PC-only ([ARCH.md](../../kernel/ARCH.md)).
- **No physical addresses, no other function's registers, no BAR
  reassignment.** A driver sees handles to its own resources.

### Interrupts and polling

- Request MSI-X, MSI or INTx, in that order of preference, and get a callback
  per vector. The callback runs serialized like every other; the kernel host
  may call it from the interrupt path, the user host calls it from its loop.
- The contract is **mask, deliver, re-arm**: the source is masked when the
  interrupt fires and stays masked until the driver re-arms it, so a storm
  costs one delivery. A source left masked past a deadline is a fault.
- INTx for an IUD uses the function's own Interrupt Disable and Interrupt
  Status bits to quiet and identify it, since the kernel cannot acknowledge a
  device it does not understand. A function that lacks them and shares its
  line with a TKD cannot be an INTx IUD.
- **Polling is first class.** Much of this tree polls (storage, USB, Azalia's
  DMA position). A periodic timer callback is a supported driver shape, not a
  fallback.

### DMA

- Allocate device-visible memory with constraints: address width, alignment,
  boundary, contiguity. The result is a CPU pointer and a **device address**,
  which is an IOMMU address when there is a domain and a physical one when
  there is not. A driver never learns which.
- The memory belongs to the instance, is mapped only into its domain, and is
  the only memory the device can reach.
- Mapping a buffer the driver did not allocate (zero-copy) is left out until
  a consumer needs it. Until then data crosses by copy.
- Synchronization calls exist and do nothing on x86, so a second architecture
  does not change driver source.
- **Free only after quiesce.** If quiesce failed, the host keeps the memory
  and reports the instance failed
  ([D4](DRIVERS_ROADMAP.md#d4--dma-and-asynchronous-io-contracts)).

### Time, deferred work and memory

- Monotonic time in nanoseconds; one-shot and periodic timers.
- A bounded busy wait for the microsecond delays hardware manuals demand,
  capped by the host so it cannot become a hang.
- Deferred work: "call me back soon, serialized, outside the interrupt
  callback". Completions for multi-step sequences.
- Blocking work, only under the declared capability.
- A small allocator with a per-instance budget, and the memory and string
  primitives. Nothing else from a C library.

### Diagnostics

- Leveled logging into the system log, attributed to the driver and the
  instance ([SYSTEM_LOG.md](../../kernel/SYSTEM_LOG.md)).
- Named counters the inventory can read: restarts, faults, dropped requests.
- A driver reports a fault it detects itself, which triggers the same path as
  one the host detects.

### Class interfaces

How a driver offers its function upward. One per class, each added with its
first consumer, each a thin image of the class core that already exists.

| Class | SDF side | Kernel side today | First consumer |
| --- | --- | --- | --- |
| Network | Register an Ethernet-shaped interface: address, link state, a transmit callback, a receive call, statistics | `nic::Nic`, `nic::Events` | RTL8139 (F1) |
| Block | Sector read, write, flush; identity; deferred-write hint | `block::DeviceOps`, `DeviceIdentity` | When a storage driver moves |
| Audio | Streams, formats, position, jack state | `audio::Backend` | When an audio driver moves |
| Input | Keyboard and pointer reports | `input::Driver` | When an input driver moves |
| Display | Not planned as an IUD: it is on the boot path | `display::Backend` | — |

A driver may also offer a **private control channel** to its own SUN tool, as
the Wi-Fi driver must. It is a port the host creates, not part of a class.

### Versioning and what is refused

- The descriptor carries the SDF major and minor version. A host refuses a
  driver written for a newer major. The Sx calls under the user host are
  versioned separately and are not part of what a driver sees.
- A driver that declares `SDF_CAP_USERLAND_ONLY` may call SUN; no other
  driver may make a system call.
- There is no way to disable interrupts, take a kernel lock, map arbitrary
  memory, or reach another instance.

## The Sx surface under the user host

What the kernel adds for IUDs. Numbers and exact structs are assigned when
F2 lands; each call gets its SUN wrapper and `nativetest` assertion.

| Object or call | What it does |
| --- | --- |
| Device claim | A handle to one inventory instance, exclusive. Creating it needs the system. Closing its last handle runs the teardown |
| Configuration read and write | The filtered access described above |
| Region map | A device-memory section for one BAR, mapped as a view: uncached, read/write, never executable |
| Port access | A checked read or write within the function's I/O BARs |
| Interrupt object | Waitable, signaled when the vector fires; a re-arm call |
| DMA section | Pages mapped into the process and into the claim's IOMMU domain, with the device address returned |
| Reset | Function-level reset, with the fallbacks the function supports |
| Class channel | The shared rings and events that connect the host to its class proxy |

The teardown is the important part, and it runs in the kernel because the
process may already be dead: interrupts masked and unrouted, bus mastering
off, the function moved to the blocked domain, PCIe/PCI AF Function-Level Reset
issued when advertised (`pci::function_level_reset`, saving/restoring BARs and
routing without holding the kernel lock across the 100 ms delay), then the
regions unmapped and the DMA pages freed once all user views and TLB shootdowns
complete. Functions without FLR fall back cleanly to Bus Master off + INTx
masked + IOMMU blocked.

## Order of work

| Step | Needs | Notes |
| --- | --- | --- |
| M1, M2 | Nothing | Can start now; M2 is where a real-hardware boot regression would show |
| M3, M4 | M2 | The gate for any confined PCI IUD |
| D1, D3 (claims), D4 (DMA) | [DRIVERS_ROADMAP.md](DRIVERS_ROADMAP.md) | Designed together with SDF's resource and DMA calls |
| F1 | D3 claims | SDF as a TKD only; no IOMMU needed yet, but the DMA calls are shaped by M3 |
| F2 | F1, M3, M4, late-arriving NICs | The first IUD |
| F3 | F2 | Containment proved, not assumed |
| M5 | M3 | Intel machines; independent of the rest |
| F4, Wi-Fi | F3 | Firmware first; the USB client API when a USB driver wants it |
| F5 | F3 | Applies to each driver separately, whenever it is ready |

The Ryzen's Ethernet (HW-1, an RTL8168) is not held back by any of this. If
it is written before F1 it lands as a legacy TKD and moves later; if after,
it is written against SDF from the start.

[KERNEL_SECURITY.md](../../kernel/KERNEL_SECURITY.md#isolated-userland-drivers-iud)
documents the IUD trust boundary: what a compromised host can reach (its
device, and through a NIC the traffic it carries) and what it cannot.

## Open questions

- **The host's identity.** A driver host should be weaker than the system:
  no system files, no raw devices. The token model has a user and the system
  and nothing in between. A third identity, or a handle-only process with no
  file access at all, is undecided.
- **How many instances per host.** One process per instance is the simplest
  to supervise. A multi-port device may want one process for all its
  functions; decide with the first such driver.
- **Graphics.** A GPU driver is the classic case for isolation and also the
  one on the boot path. Nothing here plans for it.

## Out of scope

- Runtime kernel modules, a stable binary driver ABI, driver packages,
  update and rollback.
- Running Linux or Windows kernel drivers.
- Device passthrough to virtual machines, the other customary use of an
  IOMMU.
- Suspend and resume, until D6.
