#!/usr/bin/env python3
"""Declarative catalog shared by the Linux smoke runner and build.sh."""

from __future__ import annotations

import argparse
from dataclasses import dataclass


@dataclass(frozen=True)
class Scenario:
    command: str
    success: str
    failure: str
    timeout: float = 120.0
    description: str = ""
    prepare: tuple[str, ...] = ()
    ready: str = ""
    qmp_driver: str = ""
    capture_fixture: bool = False
    clean_audio_preferences: bool = False
    audio_device: str = "auto"
    wav_name: str = ""
    wav_check: str = ""
    completion: str = "serial"
    ready_wait: float = 0.0
    host_server: str = ""
    host_test: str = ""
    remove_paths: tuple[str, ...] = ()
    qmp_callback: str = ""
    port_command: str = ""
    unsupported: str = ""
    host_action: str = ""
    visual_scenario: str = ""
    requires_virtio: bool = False
    no_network: bool = False
    usb_network: bool = False
    usb_serial: bool = False
    # No virtio-rng and a CPU without RDRAND or RDSEED: a machine whose kernel
    # generator can never be seeded (docs/kernel/RANDOM.md).
    no_rng: bool = False
    no_disk: bool = False
    extra_disk_mib: int = 0
    second_ahci: bool = False
    # The controller build/disk.img goes on (run_qemu.DISK_BUSES); empty for
    # SAVANXP_DISK_BUS or AHCI. The virtio machine ignores it.
    disk_bus: str = ""
    fat_disk_mib: int = 0
    # An SxFS v3 disk made with sxfs-cli (run_smoke.py, --sxfs3-disk-mib),
    # checked with sxfs-cli after the run.
    sxfs3_disk_mib: int = 0
    usb: bool = False
    usb_stick_mib: int = 0
    no_ps2: bool = False
    usb_pointer: str = "mouse"
    usb_hub: bool = False
    usb_host: str = "xhci"
    # An emulated IOMMU on the board (run_qemu.IOMMUS).
    iommu: str = "none"
    # Extra kernel boot options for the run (CMake SAVANXP_BOOT_OPTIONS).
    boot_options: str = ""
    # The user's own Windows files the scenario needs, by name, from the
    # folder SAVANXP_WIN32_FIXTURES names (SAVANXP_WIN32_WORDPAD with a
    # "wordpad:" prefix): copied into the disposable disk under
    # /system/win/drive_c/tests, or with NAME@DIR under drive_c/DIR, never
    # into the build. Without them the scenario is skipped (exit 77), not
    # failed.
    win32_files: tuple[str, ...] = ()


def _qemu_scenario(
    command: str,
    success: str,
    failure: str,
    description: str,
    timeout: float = 180.0,
    ready: str = "",
    qmp_driver: str = "",
    capture_fixture: bool = False,
    clean_audio_preferences: bool = False,
    audio_device: str = "auto",
    wav_name: str = "",
    wav_check: str = "",
    completion: str = "serial",
    ready_wait: float = 0.0,
    host_server: str = "",
    prepare: tuple[str, ...] = (),
    remove_paths: tuple[str, ...] = (),
    qmp_callback: str = "",
    host_action: str = "",
    visual_scenario: str = "",
    requires_virtio: bool = False,
    no_network: bool = False,
    usb_network: bool = False,
    usb_serial: bool = False,
    no_rng: bool = False,
    no_disk: bool = False,
    extra_disk_mib: int = 0,
    second_ahci: bool = False,
    disk_bus: str = "",
    fat_disk_mib: int = 0,
    sxfs3_disk_mib: int = 0,
    usb: bool = False,
    usb_stick_mib: int = 0,
    no_ps2: bool = False,
    usb_pointer: str = "mouse",
    usb_hub: bool = False,
    usb_host: str = "xhci",
    iommu: str = "none",
    boot_options: str = "",
    win32_files: tuple[str, ...] = (),
) -> Scenario:
    return Scenario(
        command=command,
        success=success,
        failure=failure,
        timeout=timeout,
        description=description,
        ready=ready,
        qmp_driver=qmp_driver,
        audio_device=audio_device,
        capture_fixture=capture_fixture,
        clean_audio_preferences=clean_audio_preferences,
        wav_name=wav_name,
        wav_check=wav_check,
        completion=completion,
        ready_wait=ready_wait,
        host_server=host_server,
        prepare=prepare,
        remove_paths=remove_paths,
        qmp_callback=qmp_callback,
        host_action=host_action,
        visual_scenario=visual_scenario,
        requires_virtio=requires_virtio,
        no_network=no_network,
        usb_network=usb_network,
        usb_serial=usb_serial,
        no_rng=no_rng,
        no_disk=no_disk,
        extra_disk_mib=extra_disk_mib,
        second_ahci=second_ahci,
        disk_bus=disk_bus,
        fat_disk_mib=fat_disk_mib,
        sxfs3_disk_mib=sxfs3_disk_mib,
        usb=usb,
        usb_stick_mib=usb_stick_mib,
        no_ps2=no_ps2,
        usb_pointer=usb_pointer,
        usb_hub=usb_hub,
        usb_host=usb_host,
        iommu=iommu,
        boot_options=boot_options,
        win32_files=win32_files,
    )


def _host_scenario(test_name: str, description: str) -> Scenario:
    return Scenario(
        command="host",
        success="PASS",
        failure="FAIL",
        description=description,
        host_test=test_name,
    )


def _unsupported(description: str, reason: str) -> Scenario:
    return Scenario(
        command="unsupported",
        success="UNSUPPORTED PASS",
        failure="UNSUPPORTED FAIL",
        description=description,
        unsupported=reason,
    )


SCENARIOS: dict[str, Scenario] = {
    "smoke": _qemu_scenario(
        "smoke", "SMOKE PASS", "SMOKE FAIL", "Core POSIX userland smoke test", 120.0
    ),
    # The kernel panics on purpose (POWER_IOC_PANIC) with every core running;
    # the panic must stop the others by NMI and say so.
    "panic-smoke": _qemu_scenario(
        "panictest",
        "smp: other cores stopped",
        "smp: other cores NOT stopped",
        "A kernel panic halts every core",
        120.0,
    ),
    # The kernel nests two locks of one rank on purpose
    # (POWER_IOC_PANIC_LOCK_ORDER); the lock order check must panic and name
    # them (kernel/lock_rank.hpp).
    "panic-lock-order": _qemu_scenario(
        "panictest-lock-order",
        "lock order: acpi taken while holding acpi",
        "PANICTEST FAIL",
        "Taking two locks of one rank, one inside the other, panics",
        120.0,
    ),
    # The boot self-test of the kernel TLB's wait (SMP slice 5.4): an AP held
    # inside the kernel by an IPI counts as behind the next unmap, and stops
    # counting once it leaves (vm::wait_for_kernel_tlb). The token is the
    # boot log line, so the guest command is only something to run.
    "smp-tlb-wait": _qemu_scenario(
        "smoke",
        "smp: TLB wait ok",
        "smp: TLB wait FAILED",
        "A kernel unmap waits for the cores inside the kernel, and only for them",
        120.0,
    ),
    # Multi-core SUN concurrency stress (SMP phase 5): hammers 5.2 unlocked
    # storage reads/writeback/close/spawn-in races, 5.4a TLB/section view
    # churn, wait_address lost-wake checks, concurrent pipes/events, thread
    # lifecycle/klog churn and 5.5 BKL-free pipe/event round trips racing
    # handle and view churn across all online cores.
    "smp-stress": _qemu_scenario(
        "smpstress",
        "SMP STRESS PASS",
        "SMP STRESS FAIL",
        "Multi-core SUN concurrency stress: 5.2 storage races, TLB/sections, wait_address, pipes/events, thread churn, 5.5 round trips, 5.5b section/view shootdowns, 5.6a file gate, 5.7a GPU lock, 5.7b audio/input locks, 5.7c net lock",
        300.0,
        prepare=(
            "./tools/build-user.sh --source sdk/smpstress --name smpstress --native",
        ),
    ),
    # IOMMU discovery (M1, docs/kernel/IOMMU.md): the kernel reads the
    # firmware's IVRS or DMAR at boot and names what it found. The token is
    # the boot log line, so the guest command is only something to run.
    "iommu-amd": _qemu_scenario(
        "uname",
        "iommu: AMD-Vi, 1 unit, interrupt remapping available",
        "iommu: none",
        "Boot log reports QEMU's amd-iommu from the IVRS",
        120.0,
        iommu="amd",
    ),
    "iommu-intel": _qemu_scenario(
        "uname",
        "iommu: VT-d, 1 unit, interrupt remapping available",
        "iommu: none",
        "Boot log reports QEMU's intel-iommu from the DMAR",
        120.0,
        iommu="intel",
    ),
    # M2: AMD-Vi on with one identity domain. The kernel's self-test drives
    # QEMU's edu device: a DMA inside the domain must arrive, one outside it
    # must fault and be reported, and DMA must keep working after.
    "iommu-amd-on": _qemu_scenario(
        "uname",
        "iommu: selftest passed",
        "iommu: selftest failed",
        "AMD-Vi translating: edu's DMA arrives, a stray one faults and is logged",
        180.0,
        iommu="amd",
        boot_options="iommu iommu-selftest",
    ),
    # M5: Intel VT-d on with one identity domain, per-device domains and
    # interrupt remapping. Same edu self-test as AMD-Vi.
    "iommu-intel-on": _qemu_scenario(
        "uname",
        "iommu: selftest passed",
        "iommu: selftest failed",
        "Intel VT-d translating: edu's DMA, domains, faults and remapped MSI pass",
        180.0,
        iommu="intel",
        boot_options="iommu iommu-selftest",
    ),
    # M3: the RTL8139 in a domain of its own, with transmit buffer 0 left out
    # of it. The first frame sent faults; the card must be stopped and moved
    # to the blocked domain, and the kernel carries on (netsmoke then fails
    # for want of a network, which is expected and not what is checked).
    "iommu-rtl8139-fault": _qemu_scenario(
        "netsmoke",
        "the card is stopped and blocked",
        "NET SMOKE PASS",
        "AMD-Vi: a DMA outside the RTL8139's own domain is named, the card blocked",
        180.0,
        iommu="amd",
        boot_options="iommu rtl8139-unmapped-tx",
    ),
    "iommu-rtl8139-fault-intel": _qemu_scenario(
        "netsmoke",
        "the card is stopped and blocked",
        "NET SMOKE PASS",
        "Intel VT-d: a DMA outside the RTL8139's own domain is named, the card blocked",
        180.0,
        iommu="intel",
        boot_options="iommu rtl8139-unmapped-tx",
    ),
    "iommu-none": _qemu_scenario(
        "uname",
        "iommu: none",
        "refused",
        "Boot log reports no IOMMU on a board without one",
        120.0,
    ),
    # The panic text is what the screen shows, whichever DISPI buffer was
    # visible and whatever mode was set (FB4,
    # docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md). panictest leaves a magenta
    # frame on screen, then panics; tools/panic_display_smoke.py checks the
    # screenshot.
    "panic-display-front": _qemu_scenario(
        "panictest front",
        "smp: other cores stopped",
        "PANICTEST FAIL",
        "Panic text visible with the first DISPI buffer shown",
        120.0,
        ready="smp: other cores stopped",
        qmp_callback="tools/panic_display_smoke.py",
    ),
    "panic-display-back": _qemu_scenario(
        "panictest back",
        "smp: other cores stopped",
        "PANICTEST FAIL",
        "Panic text visible with the second DISPI buffer shown",
        120.0,
        ready="smp: other cores stopped",
        qmp_callback="tools/panic_display_smoke.py",
    ),
    "panic-display-single": _qemu_scenario(
        "panictest single",
        "smp: other cores stopped",
        "PANICTEST FAIL",
        "Panic text visible in a single-buffered mode other than the firmware's",
        120.0,
        ready="smp: other cores stopped",
        qmp_callback="tools/panic_display_smoke.py",
    ),
    "panic-display-released": _qemu_scenario(
        "panictest released",
        "smp: other cores stopped",
        "PANICTEST FAIL",
        "Panic text visible after the graphics session was released",
        120.0,
        ready="smp: other cores stopped",
        qmp_callback="tools/panic_display_smoke.py",
    ),
    "windowd-smoke": _qemu_scenario(
        "windowd-selftest",
        "WINDOWD SMOKE PASS",
        "WINDOWD SMOKE FAIL",
        "Window manager and compositor self-test",
        prepare=(
            "./tools/build-user.sh --source sdk/nativedemo --name nativedemo --native",
            "./tools/build-user.sh --source sdk/nativewidgets --name nativewidgets --native",
            "./tools/build-user.sh --source sdk/sungui --name sungui --native --gui",
        ),
    ),
    # This smoke copies a whole program (390 KB) to get a fixture with .sxmeta,
    # and prints how long the copy took. It used to take 365930 ms under TCG,
    # when every metadata commit rewrote the whole metadata region over PIO;
    # with sparse journals and AHCI it is a few seconds under KVM, most of it
    # host fsyncs (see docs/roadmaps/open/SXFS_ROADMAP.md). The 900 s timeout is kept as
    # margin for TCG on a loaded host and for SAVANXP_DISK_BUS=ide.
    "progman-smoke": _qemu_scenario(
        "progman-selftest",
        "PROGMAN SMOKE PASS",
        "PROGMAN SMOKE FAIL",
        "Program Manager registry self-test",
        900.0,
        prepare=(
            "./tools/restore_doom.sh",
            "./tools/build-user.sh --source sdk/nativedemo --name nativedemo --native",
            "./tools/build-user.sh --source sdk/nativewidgets --name nativewidgets --native",
        ),
    ),
    "native-hw-smoke": _qemu_scenario(
        "windowd-hw-native",
        "NATIVE HW PASS",
        "NATIVE HW FAIL",
        "Real PS/2 keys through the production path into a native form",
        180.0,
        "NATIVE HW READY",
        qmp_callback="./tools/qmp_native_hw.py",
        prepare=(
            "./tools/build-user.sh --source sdk/nativewidgets --name nativewidgets --native",
        ),
    ),
    "appwiz-smoke": _qemu_scenario(
        "appwiz-selftest",
        "APPWIZ SMOKE PASS",
        "APPWIZ SMOKE FAIL",
        "Application Wizard self-test",
        prepare=("./tools/restore_doom.sh",),
    ),
    "taskmgr-smoke": _qemu_scenario(
        "taskmgr-selftest",
        "TASKMGR SMOKE PASS",
        "TASKMGR SMOKE FAIL",
        "Task Manager process and CPU self-test",
    ),
    "logview-smoke": _qemu_scenario(
        "logview-selftest",
        "LOGVIEW SMOKE PASS",
        "LOGVIEW SMOKE FAIL",
        "Log Viewer: reads the system log and files it by subsystem and program",
    ),
    "devmgmt-smoke": _qemu_scenario(
        "devmgmt-selftest",
        "DEVMGMT SMOKE PASS",
        "DEVMGMT SMOKE FAIL",
        "Device Manager: its tree, names and Properties against fixtures of every state, then the live "
        "inventory with USB devices attached",
        usb=True,
    ),
    # D3: PCI ownership is exclusive. The kernel's self-test runs once every
    # driver has started, on the inventory's records alone.
    "inventory-claims": _qemu_scenario(
        "uname",
        "inventory: selftest passed",
        "inventory: selftest failed",
        "Exclusive PCI claims: a started function refuses a second driver, a free one is taken, "
        "refused, retaken by its holder and given back",
        boot_options="inventory-selftest",
    ),
    # D3: several supported instances stay independent. The board's AHCI
    # controller holds the boot and system disks, a second one only the blank
    # disk, which a driver that stops at its first HBA never sees.
    "ahci-two-hba": _qemu_scenario(
        "uname",
        'serial "SXBLANK0"',
        "inventory: ahci refused",
        "Two AHCI controllers: the disk on the second one is found alongside the board's",
        extra_disk_mib=16,
        second_ahci=True,
    ),
    # D3: the RTL8139's start and stop (docs/kernel/DRIVER_LIFECYCLE.md). A
    # failure injected at each start stage, then four starts and stops, each
    # checked for pages, claims and the handler left behind; then the card is
    # taken as usual and the network must work.
    "lifecycle-rtl8139": _qemu_scenario(
        "netsmoke",
        "NET SMOKE PASS",
        "lifecycle: selftest failed",
        "RTL8139 start and stop: injected failures and repeated cycles leave nothing behind, then the network works",
        180.0,
        boot_options="lifecycle-selftest=rtl8139",
    ),
    # The same with AMD-Vi / Intel VT-d translating: every start creates the
    # card's domain and every stop destroys it.
    "lifecycle-rtl8139-iommu": _qemu_scenario(
        "netsmoke",
        "NET SMOKE PASS",
        "lifecycle: selftest failed",
        "RTL8139 start and stop with AMD-Vi: the card's domain comes and goes with it, then the network works",
        180.0,
        iommu="amd",
        boot_options="iommu lifecycle-selftest=rtl8139",
    ),
    "lifecycle-rtl8139-iommu-intel": _qemu_scenario(
        "netsmoke",
        "NET SMOKE PASS",
        "lifecycle: selftest failed",
        "RTL8139 start and stop with Intel VT-d: the card's domain comes and goes with it, then the network works",
        180.0,
        iommu="intel",
        boot_options="iommu lifecycle-selftest=rtl8139",
    ),
    # D4: bus-DMA contracts (constraints, bounce/SG mapping, failed-quiesce
    # retention), io::Queue request/callback references and draining stop,
    # then the network works.
    "dma-io-smoke": _qemu_scenario(
        "netsmoke",
        "NET SMOKE PASS",
        "dma-io: selftest failed",
        "D4 bus-DMA and async I/O contracts: constraints, bounce mapping, request draining and timeout, then the network works",
        180.0,
        boot_options="dma-io-selftest",
    ),
    "dma-io-iommu": _qemu_scenario(
        "netsmoke",
        "NET SMOKE PASS",
        "dma-io: selftest failed",
        "D4 bus-DMA and async I/O contracts with AMD-Vi translating: per-device IOVA domain and request draining",
        180.0,
        iommu="amd",
        boot_options="iommu dma-io-selftest",
    ),
    "dma-io-iommu-intel": _qemu_scenario(
        "netsmoke",
        "NET SMOKE PASS",
        "dma-io: selftest failed",
        "D4 bus-DMA and async I/O contracts with Intel VT-d translating: per-device IOVA domain and request draining",
        180.0,
        iommu="intel",
        boot_options="iommu dma-io-selftest",
    ),
    # F2: RTL8139 SDF driver running as an Isolated Userland Driver (IUD)
    # launched by driverd, in unconfined (no IOMMU), confined (AMD-Vi + IR),
    # and confinement-required-refused modes.
    "iud-rtl8139-unconfined": _qemu_scenario(
        "iud-netsmoke",
        "NET SMOKE PASS",
        "iud_rtl8139: driver start failed",
        "F2 RTL8139 IUD without IOMMU: driverd claims unconfined and starts iud_rtl8139.sxe, then netsmoke passes",
        180.0,
        boot_options="iud-rtl8139",
    ),
    "iud-rtl8139-confined": _qemu_scenario(
        "iud-netsmoke",
        "NET SMOKE PASS",
        "iud_rtl8139: driver start failed",
        "F2 RTL8139 IUD with AMD-Vi: driverd claims confined (IOMMU domain + IR) and starts iud_rtl8139.sxe, then netsmoke passes",
        180.0,
        iommu="amd",
        boot_options="iommu iud-rtl8139",
    ),
    "iud-rtl8139-confined-intel": _qemu_scenario(
        "iud-netsmoke",
        "NET SMOKE PASS",
        "iud_rtl8139: driver start failed",
        "M5/F2 RTL8139 IUD with Intel VT-d: driverd claims confined (VT-d domain + IR) and starts iud_rtl8139.sxe, then netsmoke passes",
        180.0,
        iommu="intel",
        boot_options="iommu iud-rtl8139",
    ),
    "iud-rtl8139-refused": _qemu_scenario(
        "iud-refused",
        "confinement required",
        "driverd: started rtl8139",
        "F2 confinement policy: with require-confinement and no IOMMU, driverd refuses rtl8139 and does not start host",
        120.0,
        boot_options="iud-rtl8139 require-confinement",
    ),
    # F3: supervision and containment (20-restart leak-free soak, repeated
    # failure give-up, confined DMA fault recovery, unacknowledged IRQ deadline).
    "iud-f3-soak20": _qemu_scenario(
        "iud-f3-soak20",
        "NET SMOKE PASS",
        "soak FAIL",
        "F3 unconfined: 20 host kill/restart cycles with zero leaked claims, then netsmoke passes",
        180.0,
        boot_options="iud-rtl8139",
    ),
    "iud-f3-soak20-confined": _qemu_scenario(
        "iud-f3-soak20",
        "NET SMOKE PASS",
        "soak FAIL",
        "F3 confined (AMD-Vi): 20 host kill/restart cycles with zero leaked claims/domains, then netsmoke passes",
        180.0,
        iommu="amd",
        boot_options="iommu iud-rtl8139",
    ),
    "iud-f3-soak20-confined-intel": _qemu_scenario(
        "iud-f3-soak20",
        "NET SMOKE PASS",
        "soak FAIL",
        "F3 confined (Intel VT-d): 20 host kill/restart cycles with zero leaked claims/domains, then netsmoke passes",
        180.0,
        iommu="intel",
        boot_options="iommu iud-rtl8139",
    ),
    "iud-f3-giveup": _qemu_scenario(
        "iud-f3-giveup",
        "driverd: giving up on rtl8139",
        "NET SMOKE FAIL",
        "F3 give-up policy: repeated rapid start failures hit backoff limit and mark device HOST_GAVE_UP",
        120.0,
        boot_options="iud-rtl8139",
    ),
    "iud-f3-dma-fault": _qemu_scenario(
        "iud-f3-dma-fault",
        "IUD F3 DMA RECOVER PASS",
        "soak FAIL",
        "F3 confined DMA fault: unmapped DMA address faults in AMD-Vi, kernel stays up, driverd restarts clean host and network recovers",
        180.0,
        iommu="amd",
        boot_options="iommu iud-rtl8139",
    ),
    "iud-f3-dma-fault-intel": _qemu_scenario(
        "iud-f3-dma-fault",
        "IUD F3 DMA RECOVER PASS",
        "soak FAIL",
        "F3 confined DMA fault (Intel VT-d): unmapped DMA address faults in VT-d, kernel stays up, driverd restarts clean host and network recovers",
        180.0,
        iommu="intel",
        boot_options="iommu iud-rtl8139",
    ),
    "iud-f3-irq-timeout": _qemu_scenario(
        "iud-f3-irq-timeout",
        "IUD F3 IRQ RECOVER PASS",
        "soak FAIL",
        "F3 IRQ storm/deadline: host stops re-arming INTx, kernel faults device past deadline, driverd restarts clean host and network recovers",
        180.0,
        boot_options="iud-rtl8139",
    ),
    "iud-security-smoke": _qemu_scenario(
        "iud-security",
        "IUD SECURITY RECOVER PASS",
        "IUD SECURITY AUDIT FAIL",
        "IUD security audit (unconfined): verifies uid=65534, pci_get_info, PCI/USB type confusion, BAR uint64 overflow, FD/bad-ptr rollback, anti-UAF section lifetime, then netsmoke recovers",
        180.0,
        boot_options="iud-rtl8139",
    ),
    "iud-security-confined": _qemu_scenario(
        "iud-security",
        "IUD SECURITY RECOVER PASS",
        "IUD SECURITY AUDIT FAIL",
        "IUD security audit (AMD-Vi confined): verifies uid=65534, rollback, anti-UAF section lifetime with IOMMU teardown, then netsmoke recovers",
        180.0,
        iommu="amd",
        boot_options="iommu iud-rtl8139",
    ),
    "iud-security-confined-intel": _qemu_scenario(
        "iud-security",
        "IUD SECURITY RECOVER PASS",
        "IUD SECURITY AUDIT FAIL",
        "IUD security audit (Intel VT-d confined): verifies uid=65534, rollback, anti-UAF section lifetime with VT-d teardown, then netsmoke recovers",
        180.0,
        iommu="intel",
        boot_options="iommu iud-rtl8139",
    ),
    "iud-usb-smoke": _qemu_scenario(
        "nativeusbiud",
        "USB IUD SMOKE PASS",
        "USB IUD SMOKE FAIL",
        "F4 USB IUD client end-to-end on QEMU xHCI usb-serial: claim confinement, PCI/USB type confusion, GET_INFO length check, control/clear_halt scoping, bulk transfer, clean release",
        180.0,
        prepare=(
            "./tools/build-user.sh --source sdk/nativetest --name nativetest --native",
        ),
        usb_serial=True,
    ),
    # The AC'97 on the same contracts: its fifth cycle-free check is that the
    # stream still plays once audio:: takes the controller back.
    "lifecycle-ac97": _qemu_scenario(
        "audiostream",
        "AUDIO STREAM PASS",
        "lifecycle: selftest failed",
        "AC'97 start and stop: injected failures and repeated cycles, one playing, leave nothing behind; "
        "then a stream plays",
        120.0,
        audio_device="ac97",
        boot_options="lifecycle-selftest=ac97",
    ),
    # The HD Audio controller on the same contracts, its third cycle playing
    # and recording when it stops; then a stream plays, checked on the WAV.
    "lifecycle-azalia": _qemu_scenario(
        "audiostream",
        "AUDIO STREAM PASS",
        "lifecycle: selftest failed",
        "HD Audio start and stop: injected failures and repeated cycles, one streaming, leave nothing behind; "
        "then a stream plays, asserted on recorded PCM",
        120.0,
        audio_device="hda",
        wav_name="lifecycle-azalia.wav",
        wav_check="tone",
        boot_options="lifecycle-selftest=azalia",
    ),
    # Two HD Audio controllers, one with codecs at addresses 0 and 2, each
    # tested in turn; then every codec plays and records as audio-devices asserts.
    "lifecycle-azalia-multi": _qemu_scenario(
        "nativedevices",
        "NATIVE DEVICES PASS",
        "lifecycle: selftest failed",
        "HD Audio start and stop on two controllers and three codecs; then independent playback/capture "
        "across them, AC97 and virtio",
        audio_device="multi",
        capture_fixture=True,
        no_network=True,
        wav_name="lifecycle-azalia-multi.wav",
        wav_check="duplex",
        boot_options="lifecycle-selftest=azalia",
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    # virtio-rng, the first virtio driver on the contracts: its transport
    # reset and its queue freed each cycle, one request filled in between.
    # smoke then finds it started again with its claimed range.
    "lifecycle-virtio-rng": _qemu_scenario(
        "smoke",
        "SMOKE PASS",
        "lifecycle: selftest failed",
        "virtio-rng start and stop: injected failures and repeated cycles leave nothing behind; "
        "then the generator is seeded from it and smoke passes",
        boot_options="lifecycle-selftest=virtio-rng",
    ),
    # virtio-net on the virtio machine (run with --virtio): queues created at
    # bring_up and freed at stop, then the network must work over it.
    "lifecycle-virtio-net": _qemu_scenario(
        "netsmoke",
        "NET SMOKE PASS",
        "lifecycle: selftest failed",
        "virtio-net start and stop: injected failures and repeated cycles, one brought up, leave nothing "
        "behind; then the network works",
        180.0,
        requires_virtio=True,
        boot_options="lifecycle-selftest=virtio-net",
    ),
    # virtio-blk on the virtio machine (run with --virtio), where it holds the
    # system disk: a sector read in one cycle, then the system boots from it.
    "lifecycle-virtio-blk": _qemu_scenario(
        "smoke",
        "SMOKE PASS",
        "lifecycle: selftest failed",
        "virtio-blk start and stop: injected failures and repeated cycles, one reading a sector, leave "
        "nothing behind; then the system disk mounts from it and smoke passes",
        180.0,
        requires_virtio=True,
        boot_options="lifecycle-selftest=virtio-blk",
    ),
    # virtio-sound: one cycle stops it with a stream playing silence; then a
    # stream must play over the device audio:: took back.
    "lifecycle-virtio-sound": _qemu_scenario(
        "audiostream",
        "AUDIO STREAM PASS",
        "lifecycle: selftest failed",
        "virtio-sound start and stop: injected failures and repeated cycles, one playing, leave nothing "
        "behind; then a stream plays",
        120.0,
        audio_device="virtio",
        boot_options="lifecycle-selftest=virtio-sound",
    ),
    # virtio-input on the virtio machine (run with --virtio): the tablet and
    # the keyboard, each its own instance, then the pointer path must work.
    "lifecycle-virtio-input": _qemu_scenario(
        "mousetest --selftest",
        "POINTER SMOKE PASS",
        "lifecycle: selftest failed",
        "virtio-input start and stop, tablet and keyboard: injected failures and repeated cycles leave "
        "nothing behind; then the tablet drives the pointer",
        120.0,
        ready="POINTER SMOKE READY",
        qmp_driver="pointer",
        requires_virtio=True,
        boot_options="lifecycle-selftest=virtio-input",
    ),
    # virtio-gpu on the virtio machine (run with --virtio): its MSI-X vector
    # and queues come and go each cycle; then the display must come up on it
    # and the desktop draw (sxgui-smoke's self-test).
    "lifecycle-virtio-gpu": _qemu_scenario(
        "smoke",
        "SMOKE PASS",
        "lifecycle: selftest failed",
        "virtio-gpu start and stop up to DRIVER_OK: injected failures and repeated cycles, one querying "
        "the display, leave nothing behind; then the display comes up on it and smoke passes",
        180.0,
        requires_virtio=True,
        boot_options="lifecycle-selftest=virtio-gpu",
    ),
    # AHCI with two HBAs: the board's, with the boot and system disks, and a
    # second one with a blank disk. Each is tested on its own, one cycle
    # reading sector 0 of every disk; then the system disk mounts from the
    # board's HBA and both are found again.
    "lifecycle-ahci": _qemu_scenario(
        "smoke",
        "SMOKE PASS",
        "lifecycle: selftest failed",
        "AHCI start and stop on two HBAs: injected failures and repeated cycles, one reading every disk, "
        "leave nothing behind; then the system disk mounts from it and smoke passes",
        180.0,
        extra_disk_mib=16,
        second_ahci=True,
        boot_options="lifecycle-selftest=ahci",
    ),
    # NVMe with the system disk on QEMU's controller: every stop is a normal
    # shutdown and a disable, one cycle reads sector 0 of the namespace;
    # then the system disk mounts from it.
    "lifecycle-nvme": _qemu_scenario(
        "smoke",
        "SMOKE PASS",
        "lifecycle: selftest failed",
        "NVMe start and stop: injected failures and repeated cycles, one reading the namespace, leave "
        "nothing behind; then the system disk mounts from it and smoke passes",
        180.0,
        disk_bus="nvme",
        boot_options="lifecycle-selftest=nvme",
    ),
    # ATA on the PCI IDE function that owns the legacy ports (QEMU's PIIX3
    # IDE on the q35 machine, the scenario's disk_bus); smoke then runs on the
    # system disk over PIO.
    "lifecycle-ata": _qemu_scenario(
        "smoke",
        "SMOKE PASS",
        "lifecycle: selftest failed",
        "ATA start and stop on the PCI IDE function: injected failures and repeated cycles, one reading the "
        "disk, leave nothing behind; then the system disk mounts from it and smoke passes",
        300.0,
        disk_bus="pci-ide",
        boot_options="lifecycle-selftest=ata",
    ),
    "diskmgmt-smoke": _qemu_scenario(
        "diskmgmt-selftest",
        "DISKMGMT SMOKE PASS",
        "DISKMGMT SMOKE FAIL",
        "Disk Management: listing, then initialize, partition, format and delete on a blank disk, "
        "and mount a FAT disk and a FAT USB stick",
        timeout=300.0,
        extra_disk_mib=64,
        fat_disk_mib=16,
        usb_stick_mib=16,
    ),
    "mines-smoke": _qemu_scenario(
        "mines-selftest",
        "MINES SMOKE PASS",
        "MINES SMOKE FAIL",
        "Mines game and persistent settings self-test",
    ),
    "paint-smoke": _qemu_scenario(
        "paint-selftest",
        "PAINT SMOKE PASS",
        "PAINT SMOKE FAIL",
        "Paint BMP round-trip self-test",
    ),
    "calc-smoke": _qemu_scenario(
        "calc-selftest",
        "CALC SMOKE PASS",
        "CALC SMOKE FAIL",
        "Calculator state-machine self-test",
    ),
    "clock-smoke": _qemu_scenario(
        "clocktest",
        "CLOCK SMOKE PASS",
        "CLOCK SMOKE FAIL",
        "Clock and RTC self-test",
    ),
    "date-smoke": _qemu_scenario(
        "datetest",
        "DATE SMOKE PASS",
        "DATE SMOKE FAIL",
        "RTC set, reject and restore self-test",
    ),
    "ntp-smoke": _qemu_scenario(
        "ntptest {port}",
        "NTP SMOKE PASS",
        "NTP SMOKE FAIL",
        "SNTP sync against a host fixture",
        180.0,
        host_server="ntp",
    ),
    "sxe-smoke": _qemu_scenario(
        "sxe-selftest",
        "SXE SMOKE PASS",
        "SXE SMOKE FAIL",
        "SXE resource parser and metadata self-test",
    ),
    "filesapp-smoke": _qemu_scenario(
        "filesapp-selftest",
        "FILESAPP SMOKE PASS",
        "FILESAPP SMOKE FAIL",
        "File manager associations and icon self-test",
    ),
    "net-smoke": _qemu_scenario(
        "netsmoke",
        "NET SMOKE PASS",
        "NET SMOKE FAIL",
        "User-network ICMP and ARP self-test",
    ),
    "udp-smoke": _qemu_scenario(
        "udpsmoke",
        "UDP SMOKE PASS",
        "UDP SMOKE FAIL",
        "Local UDP socket bind/sendto/recvfrom self-test",
    ),
    "rndis-smoke": _qemu_scenario(
        "netsmoke", "NET SMOKE PASS", "NET SMOKE FAIL",
        "USB RNDIS on xHCI obtains a DHCP lease and exchanges ARP and ICMP",
        usb_network=True,
    ),
    "cursor-fallback-smoke": _qemu_scenario(
        "cursor-fallback-selftest", "CURSOR SMOKE PASS", "CURSOR SMOKE FAIL",
        "Missing classic pack keeps the compositor usable with an emergency arrow",
        remove_paths=("/users/user/Settings/cursors.cfg",) + tuple(f"/system/cursors/classic/{name}.cur" for name in
                           ("arrow", "wait", "text", "move", "resize_h", "resize_v", "unavailable", "link", "resize_nwse", "resize_nesw")),
    ),
    "cursor-smoke": _qemu_scenario(
        "cursor-selftest", "CURSOR SMOKE PASS", "CURSOR SMOKE FAIL",
        "Classic, Retrosmart and Hackneyed CUR loading and scanout pixels",
        ready="CURSOR SMOKE PASS", qmp_callback="tools/cursor_smoke.py",
        remove_paths=("/users/user/Settings/cursors.cfg",),
    ),
    "effects-smoke": _qemu_scenario(
        "", "EFFECTS SMOKE PASS", "EFFECTS SMOKE FAIL",
        "Display effects: independent shadows, Apply/Cancel and restart persistence",
        900.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="effects",
    ),
    "appearance-smoke": _qemu_scenario(
        "", "APPEARANCE SMOKE PASS", "APPEARANCE SMOKE FAIL",
        "Display Properties' Appearance tab: a new interface face reaches running windows and new ones, and back",
        600.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="appearance",
        remove_paths=("/users/user/Settings/appearance.cfg",),
    ),
    "cursor-settings-smoke": _qemu_scenario(
        "", "CURSOR SETTINGS SMOKE PASS", "CURSOR SETTINGS SMOKE FAIL",
        "Mouse Properties schemes, licenses, pointer speed, live changes, cancel and restart persistence",
        540.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="cursor_settings",
        remove_paths=("/users/user/Settings/cursors.cfg",),
    ),
    "cursor-repro": _qemu_scenario(
        "windowd-cursor-repro",
        "CURSOR REPRO PASS",
        "CURSOR REPRO FAIL",
        "Window cursor presentation regression",
    ),
    # El unico escenario que mueve el puntero de verdad a traves del device:
    # cursor-repro inyecta savanxp_mouse_event a mano y no toca la cola de
    # virtio-input, asi que una cola que se repone contra una direccion de notify
    # equivocada -- que es lo que colgaba la VM al entrar el raton en la ventana
    # -- no la veia nadie. Necesita la maquina virtio: con PS/2 no hay puntero
    # absoluto, y sin el flag el invitado no tiene posicion que afirmar.
    "pointer-smoke": _qemu_scenario(
        "mousetest --selftest",
        "POINTER SMOKE PASS",
        "POINTER SMOKE FAIL",
        "virtio-tablet position and button path",
        120.0,
        ready="POINTER SMOKE READY",
        qmp_driver="pointer",
        requires_virtio=True,
    ),
    "gpu-soak": _qemu_scenario(
        "gputest --soak 96",
        "SOAK PASS",
        "SOAK FAIL",
        "GPU presentation and mode-switch soak",
        360.0,
    ),
    "ac97-stream": _qemu_scenario(
        "audiostream",
        "AUDIO STREAM PASS",
        "AUDIO STREAM FAIL",
        "AC'97 streaming audio",
        120.0,
        audio_device="ac97",
        wav_name="ac97-stream.wav",
    ),
    "ac97-stream-quiet": _qemu_scenario(
        "audiostream-quiet",
        "AUDIO STREAM QUIET PASS",
        "AUDIO STREAM FAIL",
        "AC'97 streaming audio at master volume 50",
        120.0,
        audio_device="ac97",
        wav_name="ac97-stream-quiet.wav",
    ),
    "hda-stream": _qemu_scenario(
        "audiostream", "AUDIO STREAM PASS", "AUDIO STREAM FAIL",
        "OpenBSD azalia playback, asserted on recorded PCM", 120.0,
        audio_device="hda", wav_name="hda-stream.wav", wav_check="tone",
    ),
    "hda-stream-quiet": _qemu_scenario(
        "audiostream-quiet", "AUDIO STREAM QUIET PASS", "AUDIO STREAM FAIL",
        "OpenBSD azalia playback at volume 50, asserted on recorded PCM", 120.0,
        audio_device="hda", wav_name="hda-stream-quiet.wav", wav_check="tone-quiet",
    ),
    "hda-capture": _qemu_scenario(
        "nativecapture", "NATIVE CAPTURE PASS", "NATIVE CAPTURE FAIL",
        "Known stereo microphone PCM through native HDA capture, gain/mute and duplex",
        audio_device="hda", capture_fixture=True, no_network=True, wav_name="hda-capture.wav", wav_check="duplex",
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "audio-preferences": _qemu_scenario(
        "nativepreferences", "NATIVE PREFERENCES PASS", "NATIVE PREFERENCES FAIL",
        "Durable audio defaults and application identity across daemon restart",
        audio_device="multi", capture_fixture=True, clean_audio_preferences=True, no_network=True,
        wav_name="audio-preferences.wav", wav_check="preferences",
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "audio-devices": _qemu_scenario(
        "nativedevices", "NATIVE DEVICES PASS", "NATIVE DEVICES FAIL",
        "Independent playback/capture across HDA codecs/controllers, AC97 and virtio",
        audio_device="multi", capture_fixture=True, no_network=True,
        wav_name="audio-devices.wav", wav_check="duplex",
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "virtio-capture": _qemu_scenario(
        "nativecapture", "NATIVE CAPTURE PASS", "NATIVE CAPTURE FAIL",
        "Known stereo microphone PCM through native virtio capture",
        audio_device="virtio", capture_fixture=True, no_network=True, wav_name="virtio-capture.wav", wav_check="duplex",
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "hda-record": _qemu_scenario(
        "audiorecord", "AUDIO RECORD PASS", "AUDIO RECORD FAIL",
        "Legacy HDA capture read completion (not signal acceptance)",
        audio_device="hda",
    ),
    "virtio-record": _qemu_scenario(
        "audiorecord", "AUDIO RECORD PASS", "AUDIO RECORD FAIL",
        "Legacy virtio-sound capture read completion (not signal acceptance)",
        audio_device="virtio",
    ),
    "audiod-smoke": _qemu_scenario(
        "audiodselftest",
        "AUDIOD SELFTEST PASS",
        "AUDIOD SELFTEST FAIL",
        "Audio daemon mixes two loopback clients",
        120.0,
        audio_device="ac97",
        wav_name="audiod-smoke.wav",
    ),
    "volume-smoke": _qemu_scenario(
        "volumesmoke",
        "SMOKE PASS",
        "SMOKE FAIL",
        "volume CLI sets master volume and persists it",
        120.0,
        audio_device="ac97",
    ),
    "ac97-count": _qemu_scenario(
        "audiostream",
        "AUDIO STREAM PASS",
        "AUDIO STREAM FAIL",
        "AC'97 stream counter",
        120.0,
        audio_device="ac97",
    ),
    "virtio-count": _qemu_scenario(
        "audiostream",
        "AUDIO STREAM PASS",
        "AUDIO STREAM FAIL",
        "Virtio sound counter",
        120.0,
        audio_device="virtio",
    ),
    "virtio-stream": _qemu_scenario(
        "audiostream",
        "AUDIO STREAM PASS",
        "AUDIO STREAM FAIL",
        "Virtio sound streaming audio",
        120.0,
        audio_device="virtio",
        wav_name="virtio-stream.wav",
    ),
    "virtio-record": _qemu_scenario(
        "audiorecord",
        "AUDIO RECORD PASS",
        "AUDIO RECORD FAIL",
        "Virtio sound recording",
        120.0,
        audio_device="virtio",
    ),
    "kbd-smoke": _qemu_scenario(
        "kbdtest",
        "KBD SMOKE PASS",
        "KBD SMOKE FAIL",
        "Keyboard input smoke test",
        180.0,
        "KBD SMOKE READY",
        "kbd",
    ),
    # kbd-smoke's keys on a machine whose only keyboard is QEMU's usb-kbd (no
    # 8042): they reach the guest through xHCI and usb-hid or not at all
    # (docs/roadmaps/done/USB_ROADMAP.md).
    "usb-kbd-smoke": _qemu_scenario(
        "kbdtest",
        "KBD SMOKE PASS",
        "KBD SMOKE FAIL",
        "USB keyboard input through xHCI and usb-hid",
        180.0,
        "KBD SMOKE READY",
        "kbd",
        usb=True,
        no_ps2=True,
    ),
    # usb-kbd-smoke with the keyboard behind a full-speed usb-hub: the hub
    # driver, route strings and a device below the root port.
    "usb-hub-smoke": _qemu_scenario(
        "kbdtest",
        "KBD SMOKE PASS",
        "KBD SMOKE FAIL",
        "USB keyboard behind a USB hub",
        180.0,
        "KBD SMOKE READY",
        "kbd",
        usb=True,
        no_ps2=True,
        usb_hub=True,
    ),
    # usb-hub-smoke on the controllers that came before xHCI
    # (docs/hardware/REAL_HARDWARE.md, HW-2). On ehci and ehci-ohci the
    # full-speed hub is handed by the EHCI to one of its UHCI or OHCI
    # companions.
    **{
        f"{host}-smoke": _qemu_scenario(
            "kbdtest",
            "KBD SMOKE PASS",
            "KBD SMOKE FAIL",
            f"USB keyboard behind a USB hub on {host.upper()}",
            180.0,
            "KBD SMOKE READY",
            "kbd",
            usb=True,
            no_ps2=True,
            usb_hub=True,
            usb_host=host,
        )
        for host in ("uhci", "ohci", "ehci", "ehci-ohci")
    },
    # The host controllers on the driver lifecycle contracts: each started and
    # stopped by the self-test before usb:: runs, the EHCI machines' companions
    # too, then the keyboard behind its hub types kbd-smoke's keys.
    **{
        f"lifecycle-{host}": _qemu_scenario(
            "kbdtest",
            "KBD SMOKE PASS",
            "lifecycle: selftest failed",
            f"{drivers.upper().replace(',', ' and ')} start and stop, each controller: injected failures and "
            "repeated cycles, one resetting the ports, "
            "leave nothing behind; then a USB keyboard behind a hub types",
            180.0,
            "KBD SMOKE READY",
            "kbd",
            usb=True,
            no_ps2=True,
            usb_hub=True,
            usb_host=host,
            boot_options=f"lifecycle-selftest={drivers}",
        )
        for host, drivers in (("xhci", "xhci"), ("uhci", "uhci"), ("ohci", "ohci"), ("ehci", "ehci,uhci"),
                              ("ehci-ohci", "ehci,ohci"))
    },
    # diskmgmt-smoke's FAT stick on the same controllers: bulk transfers. On
    # ehci the stick stays on the EHCI, at high speed.
    **{
        f"{host}-stick-smoke": _qemu_scenario(
            "diskmgmt-selftest",
            "DISKMGMT SMOKE PASS",
            "DISKMGMT SMOKE FAIL",
            f"Disk Management with its FAT USB stick on {host.upper()}",
            timeout=300.0,
            extra_disk_mib=64,
            fat_disk_mib=16,
            usb_stick_mib=16,
            usb_host=host,
        )
        for host in ("uhci", "ohci", "ehci")
    },
    # kbd-smoke's keys, typed on a USB keyboard plugged in after the old one
    # was pulled out; a stick is plugged in and pulled out on the way
    # (tools/qmp_usb_hotplug.py checks the guest's log for it).
    "usb-hotplug-smoke": _qemu_scenario(
        "kbdtest",
        "KBD SMOKE PASS",
        "KBD SMOKE FAIL",
        "USB keyboard and stick plugged in and pulled out while running",
        180.0,
        "KBD SMOKE READY",
        qmp_callback="./tools/qmp_usb_hotplug.py",
        usb=True,
        no_ps2=True,
    ),
    # usb-hotplug-smoke on EHCI, where the new keyboard is handed to a UHCI
    # companion and the stick stays at high speed, and on OHCI. Both find
    # port changes by reading the ports, with no event ring.
    **{
        f"{host}-hotplug-smoke": _qemu_scenario(
            "kbdtest",
            "KBD SMOKE PASS",
            "KBD SMOKE FAIL",
            f"USB keyboard and stick plugged in and pulled out on {host.upper()}",
            180.0,
            "KBD SMOKE READY",
            qmp_callback="./tools/qmp_usb_hotplug.py",
            usb=True,
            no_ps2=True,
            usb_host=host,
        )
        for host in ("ohci", "ehci", "ehci-ohci")
    },
    # pointer-smoke's moves and click on a machine whose only pointer is
    # QEMU's usb-tablet: absolute positions through the HID report parser.
    "usb-pointer-smoke": _qemu_scenario(
        "mousetest --selftest",
        "POINTER SMOKE PASS",
        "POINTER SMOKE FAIL",
        "USB tablet position and button path",
        120.0,
        ready="POINTER SMOKE READY",
        qmp_driver="pointer",
        usb=True,
        no_ps2=True,
        usb_pointer="tablet",
    ),
    "taskbar-smoke": _qemu_scenario(
        "",
        "TASKBAR SMOKE PASS",
        "TASKBAR SMOKE FAIL",
        "Real desktop taskbar smoke test",
        360.0,
        "handoff: starting /bin/init",
        "taskbar",
        completion="host",
        ready_wait=45.0,
    ),
    # taskbar-smoke on a machine whose only keyboard and pointer are QEMU's
    # usb-kbd and usb-mouse: every relative move and click travels xHCI and
    # the HID report parser.
    "usb-mouse-smoke": _qemu_scenario(
        "",
        "TASKBAR SMOKE PASS",
        "TASKBAR SMOKE FAIL",
        "Desktop taskbar driven by a USB mouse and keyboard",
        360.0,
        "handoff: starting /bin/init",
        "taskbar",
        completion="host",
        ready_wait=45.0,
        usb=True,
        no_ps2=True,
    ),
    # No disk attached: the kernel starts /rescue/bin/init, and the rescue
    # system has to work from the initramfs alone (docs/kernel/FILESYSTEMS.md).
    "rescue-smoke": _qemu_scenario(
        "rescue",
        "RESCUE SMOKE PASS",
        "RESCUE SMOKE FAIL",
        "The rescue system, booted with no disk",
        no_disk=True,
    ),
    "sound-capture-smoke": _qemu_scenario(
        "", "SOUND CAPTURE SMOKE PASS", "SOUND CAPTURE SMOKE FAIL",
        "SUN Sound input gain/mute, stereo recording test and replayed PCM",
        600.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="sound_capture", clean_audio_preferences=True,
        audio_device="hda", capture_fixture=True, no_network=True,
        wav_name="sound-capture.wav", wav_check="recording",
    ),
    "sound-smoke": _qemu_scenario(
        "", "SOUND SMOKE PASS", "SOUND SMOKE FAIL",
        "SUN Sound panel from the volume popup, live mixer controls and meters",
        540.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="sound", clean_audio_preferences=True,
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "webview-system-dns": _qemu_scenario(
        "", "WEBVIEW SYSTEM DNS PASS", "WEBVIEW SYSTEM DNS FAIL",
        "Web Viewer sends its default DNS question to the server learned over USB tethering",
        180.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=20.0, host_action="visual", visual_scenario="webview_system_dns", usb_network=True,
        prepare=('test -x "$SAVANXP_OUTPUT_ROOT/diskfs/system/webview.sxe" || '
                 '{ echo "Run ./ports/openssl/build.sh before this scenario" >&2; exit 1; }',),
    ),
    "network-tray-smoke": _qemu_scenario(
        "", "NETWORK TRAY SMOKE PASS", "NETWORK TRAY SMOKE FAIL",
        "Taskbar network popup shows the DHCP lease and follows USB removal and reconnection",
        180.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=20.0, host_action="visual", visual_scenario="network_tray", usb_network=True,
    ),
    "volume-popup-offline": _qemu_scenario(
        "", "VOLUME POPUP SMOKE PASS", "VOLUME POPUP SMOKE FAIL",
        "Tray volume popup lists and adjusts native audio streams with no NIC",
        420.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="volume_popup", clean_audio_preferences=True,
        no_network=True,
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "imgview-test": _qemu_scenario(
        "imgview-selftest", "IMGVIEW SELFTEST PASS", "IMGVIEW SELFTEST FAIL",
        "Native image sections, BMP/PNG/JPEG pixels, reduction, errors and folder navigation",
    ),
    "desktop-paste-smoke": _qemu_scenario(
        "", "DESKTOP PASTE SMOKE PASS", "DESKTOP PASTE SMOKE FAIL",
        "Desktop Cut/Copy/Paste: a copy, a cut faded and moved into a folder, Files' Copy, progress and cancel",
        480.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="desktoppaste",
    ),
    "desktop-drag-smoke": _qemu_scenario(
        "", "DESKTOP DRAG SMOKE PASS", "DESKTOP DRAG SMOKE FAIL",
        "Desktop drag and drop: an icon into a folder, Files' entry onto a cell, a document onto a program",
        480.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="desktopdrag",
    ),
    "image-assoc-smoke": _qemu_scenario(
        "", "IMAGE ASSOC SMOKE PASS", "IMAGE ASSOC SMOKE FAIL",
        "Files/desktop Open in Image Viewer and Edit in Paint, including document shortcuts",
        480.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="image-assoc",
    ),
    "win32-wordpad-shell": _qemu_scenario(
        "", "WORDPADSHELL SMOKE PASS", "WORDPADSHELL SMOKE FAIL",
        "The user's wordpad.exe starts from its Start menu row and from Files on an .rtf (WP10)",
        600.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="wordpadshell",
        win32_files=(
            "wordpad:wordpad.exe@program files/wordpad",
            "wordpad:system32/mfc42u.dll@program files/wordpad",
            "wordpad:system32/mfc42loc.dll@program files/wordpad",
        ),
    ),
    "imgview-smoke": _qemu_scenario(
        "", "IMGVIEW SMOKE PASS", "IMGVIEW SMOKE FAIL",
        "Image Viewer chrome, Open dialog, image pixels, zoom, pan, navigation and fullscreen",
        480.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="imgview",
    ),
    "screen-capture-smoke": _qemu_scenario(
        "", "SCREEN CAPTURE SMOKE PASS", "SCREEN CAPTURE SMOKE FAIL",
        "Save desktop, rectangle, Start menu and fullscreen captures as BMP and read their pixels",
        480.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=15.0, host_action="visual", visual_scenario="screen-capture",
        remove_paths=("/users/user/full.bmp", "/users/user/region.bmp",
                      "/users/user/menu.bmp", "/users/user/fullscreen.bmp"),
    ),
    "wallpaper-smoke": _qemu_scenario(
        "", "WALLPAPER SMOKE PASS", "WALLPAPER SMOKE FAIL",
        "JPEG wallpaper list/Browse, reduced preview, invalid data and reboot persistence",
        600.0, "handoff: starting /bin/init", "taskbar", completion="host",
        ready_wait=45.0, host_action="visual", visual_scenario="wallpaperjpeg",
    ),
    "sxgui-smoke": _qemu_scenario(
        "",
        "SXGUI SMOKE PASS",
        "SXGUI SMOKE FAIL",
        "SxGUI drawing correctly from the shared library",
        300.0,
        "handoff: starting /bin/init",
        "taskbar",
        completion="host",
        ready_wait=45.0,
        host_action="visual",
        visual_scenario="notepadwheel",
    ),
    # Needs the DoomGeneric port installed and a WAD on the volume, so the only
    # machine requirement is the usual image. Without the port the scenario
    # fails loudly (the WAV is silent) instead of passing without checking
    # anything. The disposable copy drops /games/doom/savegames, which a fresh
    # install lacks: the user's Doom must start without writing to the system's
    # game directory, as it has to on the ISO.
    "doom-music-smoke": _qemu_scenario(
        "",
        "DOOM MUSIC SMOKE PASS",
        "DOOM MUSIC SMOKE FAIL",
        "DoomGeneric's music through libsxmidi, asserted on the captured audio",
        420.0,
        "handoff: starting /bin/init",
        "taskbar",
        audio_device="ac97",
        wav_name="doom-music.wav",
        completion="host",
        ready_wait=45.0,
        prepare=("./tools/restore_doom.sh",),
        remove_paths=("/games/doom/savegames",),
        host_action="visual",
        visual_scenario="doom",
    ),
    "audio-ports-offline": _qemu_scenario(
        "", "AUDIO PORTS OFFLINE PASS", "AUDIO PORTS OFFLINE FAIL",
        "Installed Doom and Celeste reach the native mixer and play PCM without a NIC",
        360.0, "handoff: starting /bin/init", "taskbar",
        audio_device="hda", no_network=True, clean_audio_preferences=True,
        wav_name="audio-ports-offline.wav", completion="host", ready_wait=45.0,
        host_action="visual", visual_scenario="audio_ports_offline",
    ),
    "tcp-smoke": _qemu_scenario(
        "tcptest {port}",
        "TCP SMOKE PASS",
        "TCP SMOKE FAIL",
        "TCP loss, independent progress, concurrent close, FIN retries, TIME_WAIT and its reclamation",
        300.0,
        host_server="tcp",
    ),
    "posix-dns": _qemu_scenario(
        "dnstest {port}",
        "DNS SMOKE PASS",
        "DNS SMOKE FAIL",
        "POSIX getaddrinfo and gethostbyname against the DNS fixture: aliases, TCP retry, forged replies, failures",
        host_server="tcp",
    ),
    "float-smoke": _qemu_scenario(
        "floatsmoke",
        "FLOAT SMOKE PASS",
        "FLOAT SMOKE FAIL",
        "SSE floating-point smoke test",
        prepare=(
            "./tools/build-user.sh --source sdk/floatsmoke --name floatsmoke --sse",
        ),
    ),
    "pie-smoke": _qemu_scenario(
        "piesmoke",
        "PIE SMOKE PASS",
        "PIE SMOKE FAIL",
        "An SDK PIE program: libmath by DT_NEEDED, libsximg by dlopen",
        prepare=(
            "./tools/build-user.sh --source sdk/piesmoke --name piesmoke --pie --needs libmath.so.0.4",
        ),
    ),
    # SxGL as a library (docs/roadmaps/open/SXGL_VERSIONS_ROADMAP.md, step 0):
    # <GL/gl.h>, dlopen and sxgl_get_proc_address, against the linked twin.
    "gl-smoke": _qemu_scenario(
        "glsmoke",
        "GL SMOKE PASS",
        "GL SMOKE FAIL",
        "An SDK program maps libsxgl with dlopen and draws the linked twin's frame",
        prepare=(
            "./tools/build-user.sh --source sdk/glsmoke --name glsmoke --pie",
        ),
    ),
    "cmake-smoke": _qemu_scenario(
        "cmakesmoke",
        "CMAKE SMOKE PASS",
        "CMAKE SMOKE FAIL",
        "A program built with CMake and the SDK's toolchain file, through sxcc",
        prepare=("./sdk/cmakesmoke/build.sh",),
    ),
    "sxbasic-smoke": _qemu_scenario(
        "sxbasic",
        "SXBASIC SMOKE PASS",
        "SXBASIC SMOKE FAIL",
        "SxBASIC: the console sample compiled and run in the guest, against its expected output",
    ),
    "sxbasic-greeter-smoke": _qemu_scenario(
        "sxbforms-greeter",
        "SXBASIC FORMS SMOKE PASS",
        "SXBASIC FORMS SMOKE FAIL",
        "SxBASIC forms: the greeter sample driven by its selftest script, a message box included",
    ),
    "sxbasic-converter-smoke": _qemu_scenario(
        "sxbforms-converter",
        "SXBASIC FORMS SMOKE PASS",
        "SXBASIC FORMS SMOKE FAIL",
        "SxBASIC forms: the converter sample, a ShowModal dialog, a message box over it, a list and a menu",
    ),
    "sxbasic-make-smoke": _qemu_scenario(
        "sxbmake",
        "SXBASIC MAKE SMOKE PASS",
        "SXBASIC MAKE SMOKE FAIL",
        "SxBASIC Make SXE: the converter sample made into /tmp/Converter.sxe, then run with its selftest",
    ),
    "sxbide-smoke": _qemu_scenario(
        "sxbide",
        "SXBIDE SMOKE PASS",
        "SXBIDE SMOKE FAIL",
        "Savan BASIC's environment: the console sample opened, saved as, run, broken at a line, made",
    ),
    "sxbide-debug-smoke": _qemu_scenario(
        "sxbide-debug",
        "SXBIDE SMOKE PASS",
        "SXBIDE SMOKE FAIL",
        "Savan BASIC's debugger: a breakpoint, locals, a watch, step over, into and out, a runtime error stopped at",
    ),
    "sxbide-design-smoke": _qemu_scenario(
        "sxbide-design",
        "SXBIDE SMOKE PASS",
        "SXBIDE SMOKE FAIL",
        "Savan BASIC's form designer: controls drawn, moved, resized, deleted, a Click handler written and run, "
        "then completed: a control's members after a dot, Complete Word, Me.",
    ),
    "session-smoke": _qemu_scenario(
        "sessiontest",
        "SESSION SMOKE PASS",
        "SESSION SMOKE FAIL",
        "Session manager: the desktop and the session come back when killed",
        300.0,
    ),
    # The elevation prompt answered with real keys (docs/kernel/
    # USERS_AND_PERMISSIONS.md#elevation): windowd logs the prompt, the host
    # presses N and then Y through PS/2, and a forged answer the requester
    # writes down its own pipe must change nothing.
    "elevation-smoke": _qemu_scenario(
        "elevtest",
        "ELEVATION SMOKE PASS",
        "ELEVATION SMOKE FAIL",
        "Elevation broker and prompt: real keys decide, forged answers do not",
        300.0,
        "windowd: consent prompt shown",
        qmp_callback="./tools/qmp_elevation.py",
    ),
    "pthread-test": _qemu_scenario(
        "pthreadtest",
        "PTHREAD TEST PASS",
        "PTHREAD TEST FAIL",
        "POSIX threads: locks, malloc, errno, TLS, poll, exec and fork with threads",
        240.0,
    ),
    "timedate-smoke": _qemu_scenario(
        "timedate-selftest",
        "TIMEDATE SELFTEST PASS",
        "TIMEDATE SELFTEST FAIL",
        "Date and Time (SUN) reads a typed local date in a DST and a fixed zone, refuses a bad one and sets the clock",
    ),
    "nightwood-smoke": _qemu_scenario(
        "nightwood-selftest",
        "NIGHTWOOD SELFTEST PASS",
        "NIGHTWOOD SELFTEST FAIL",
        "Nightwood (SUN) builds its forest, reaches every photograph and renders it with SxGL",
        180.0,
    ),
    "sxgl-gpu-test": _qemu_scenario(
        "sxgltest",
        "SXGLTEST PASS",
        "SXGLTEST FAIL",
        "SxGL's GPU backend against its software rasterizer (run with --gl for virgl)",
    ),
    "audio-offline": _qemu_scenario(
        "nativetest", "NATIVE TEST PASS", "NATIVE TEST FAIL",
        "SUN playback and mixer controls without a network card",
        audio_device="hda", no_network=True,
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "random-unseeded": _qemu_scenario(
        "nativerandom", "NATIVE RANDOM UNSEEDED PASS", "NATIVE RANDOM UNSEEDED FAIL",
        "The kernel generator with no virtio-rng, RDRAND or RDSEED: unseeded, and it refuses",
        no_rng=True,
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "native-network-offline": _qemu_scenario(
        "nativenetwork offline", "NATIVE NETWORK OFFLINE PASS", "NATIVE NETWORK OFFLINE FAIL",
        "SUN socket initialization errors without a network card",
        no_network=True,
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "native-network": _qemu_scenario(
        "nativenetwork {port}", "NATIVE NETWORK PASS", "NATIVE NETWORK FAIL",
        "SUN IPv4 routes/errors, independent retries, concurrent streams, close cancellation, sxndns and sxnhttp",
        host_server="tcp",
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "native-network-rndis": _qemu_scenario(
        "nativenetwork {port}", "NATIVE NETWORK PASS", "NATIVE NETWORK FAIL",
        "SUN TCP, UDP and DNS against the native network fixtures over USB RNDIS",
        host_server="tcp",
        usb_network=True,
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    # The Win32 subsystem's W1 gate (docs/userland/WIN32.md): a SUN parent runs
    # the PE32 fixtures through winhost and compares output and exit status
    # with Windows XP's. Run it under --accel kvm too: TCG does not fault on a
    # lost data selector in 32-bit code (docs/kernel/ARCH.md#segments).
    "win32-hello": _qemu_scenario(
        "win32test",
        "WIN32 HELLO PASS",
        "WIN32 HELLO FAIL",
        "PE32 fixtures through winhost, byte for byte against Windows XP",
    ),
    # SSLX's L1 gate (docs/userland/LINUX.md): a SUN parent runs the Linux
    # fixtures through the launcher and compares output and exit status with
    # what Linux gave for the same files, then checks the images it must
    # refuse. The startup fixture makes two million trapped calls, which is
    # slow under TCG.
    "linux-hello": _qemu_scenario(
        "linuxtest",
        "LINUX TEST PASS",
        "LINUX TEST FAIL",
        "Linux fixtures through the launcher, byte for byte against Linux",
        300.0,
    ),
    "linux-xterm": _qemu_scenario(
        "linuxxterm", "LINUX XTERM PASS", "LINUX XTERM FAIL",
        "Pinned xterm: BusyBox keyboard command, Ctrl+D, SIGWINCH, native close and resource recovery", 210.0,
        ready="LINUX XTERM READY 1", qmp_callback="tools/linux_xterm_input.py",
        remove_paths=("/system/linux/tmp/sx-xterm-a", "/system/linux/tmp/sx-xterm-b",
                      "/system/linux/work/xterm-terminal-observer"),
        usb=True, no_ps2=True, usb_pointer="tablet",
    ),
    "linux-wget": _qemu_scenario(
        "linuxwget", "LINUX WGET PASS", "LINUX WGET FAIL",
        "Pinned BusyBox wget from xterm: IPv4 HTTP downloads and terminal cleanup", 210.0,
        ready="LINUX WGET READY 1", qmp_callback="tools/linux_wget_input.py",
        remove_paths=("/system/linux/tmp/sx-wget-a", "/system/linux/tmp/sx-wget-b",
                      "/system/linux/tmp/sx-wget-status-a", "/system/linux/tmp/sx-wget-status-b"),
        usb=True, no_ps2=True, usb_pointer="tablet",
    ),
    "linux-wget-dns": _qemu_scenario(
        "linuxwgetdns", "LINUX WGET DNS PASS", "LINUX WGET DNS FAIL",
        "Pinned BusyBox wget from xterm: DNS NXDOMAIN, successful A lookup and exact HTTP body", 210.0,
        ready="LINUX WGET DNS READY 1", qmp_callback="tools/linux_wget_input.py",
        remove_paths=("/system/linux/etc/resolv.conf", "/system/linux/etc/hosts",
                      "/system/linux/tmp/sx-wget-a", "/system/linux/tmp/sx-wget-status-a",
                      "/system/linux/tmp/sx-wget-missing", "/system/linux/tmp/sx-wget-negative"),
        usb=True, no_ps2=True, usb_pointer="tablet",
    ),
    "linux-wget-https": _qemu_scenario(
        "linuxwgethttps", "LINUX WGET HTTPS PASS", "LINUX WGET HTTPS FAIL",
        "Pinned GNU Wget from xterm: TLS trust, hostname verification and exact HTTPS body", 300.0,
        ready="LINUX WGET HTTPS READY 1", qmp_callback="tools/linux_wget_input.py",
        remove_paths=("/system/linux/etc/resolv.conf", "/system/linux/etc/hosts",
                      "/system/linux/etc/sslx-smoke-ca.pem",
                      *(f"/system/linux/tmp/sx-https-{kind}-{case}"
                        for kind in ("status", "body", "log") for case in (1, 2, 3))),
        usb=True, no_ps2=True, usb_pointer="tablet",
    ),
    "linux-python-https": _qemu_scenario(
        "linuxpythonhttps", "LINUX PYTHON HTTPS PASS", "LINUX PYTHON HTTPS FAIL",
        "Pinned Python 3.14 from xterm: urllib over ssl, TLS trust, hostname verification and exact HTTPS body", 900.0,
        ready="LINUX PYTHON HTTPS READY 1", qmp_callback="tools/linux_wget_input.py",
        remove_paths=("/system/linux/etc/resolv.conf", "/system/linux/etc/hosts",
                      "/system/linux/etc/sslx-smoke-ca.pem",
                      *(f"/system/linux/tmp/sx-https-{kind}-{case}"
                        for kind in ("status", "body", "log") for case in (1, 2, 3))),
        usb=True, no_ps2=True, usb_pointer="tablet",
    ),
    "linux-ytdlp": _qemu_scenario(
        "linuxytdlp", "LINUX YTDLP PASS", "LINUX YTDLP FAIL",
        "Pinned yt-dlp from xterm: certificate refusal, then the exact clip from its URL and from a page, no .part left", 1800.0,
        ready="LINUX YTDLP READY 1", qmp_callback="tools/linux_wget_input.py",
        remove_paths=("/system/linux/etc/resolv.conf", "/system/linux/etc/hosts",
                      "/system/linux/etc/sslx-smoke-ca.pem",
                      *(f"/system/linux/tmp/sx-ytdlp-{kind}-{case}"
                        for kind in ("status", "sum", "log") for case in (1, 2, 3)),
                      *(f"/system/linux/tmp/sx-ytdlp-{case}.webm{part}"
                        for case in (1, 2, 3) for part in ("", ".part"))),
        usb=True, no_ps2=True, usb_pointer="tablet",
    ),
    "linux-xeyes": _qemu_scenario(
        "linuxxeyes", "LINUX XEYES PASS", "LINUX XEYES FAIL",
        "Pinned Xeyes: Linux pixels, pointer path, resize, relaunch, restart and resource recovery (requires installed runtime)", 300.0,
        ready="LINUX XEYES READY", qmp_callback="tools/linux_xeyes_smoke.py",
        remove_paths=("/system/linux/work/l6-restart", "/users/user/Settings/cursors.cfg"),
        usb=True, no_ps2=True, usb_pointer="tablet",
    ),
    "linux-xclient": _qemu_scenario(
        "linuxxclient", "LINUX XCLIENT PASS", "LINUX XCLIENT FAIL",
        "Unchanged Xlib client: Linux pixels, global pointer, resize and caption close without leaks", 120.0,
        ready="LINUX XCLIENT READY", qmp_callback="tools/linux_xclient_smoke.py",
        usb=True, no_ps2=True, usb_pointer="tablet",
    ),
    "linux-dynamic": _qemu_scenario(
        "linuxdynamic", "LINUX DYNAMIC PASS", "LINUX DYNAMIC FAIL",
        "Unmodified musl jq, shared TLS and more than 128 private file maps", 180.0,
    ),
    "linux-dynamic-missing-lib": _qemu_scenario(
        "linuxnolib", "LINUX DYNAMIC PASS", "LINUX DYNAMIC FAIL",
        "Musl's missing-library messages match Linux byte for byte", 120.0,
        remove_paths=("/system/linux/usr/lib/libonig.so.5",),
    ),
    "linux-dynamic-missing-interp": _qemu_scenario(
        "linuxnointerp", "LINUX DYNAMIC PASS", "LINUX DYNAMIC FAIL",
        "Linux spawn refuses a missing interpreter with ENOENT and no leaked process", 120.0,
        remove_paths=("/system/linux/lib/ld-musl-x86_64.so.1",),
    ),
    "linux-tools": _qemu_scenario(
        "linuxtools", "LINUX TOOLS PASS", "LINUX TOOLS FAIL",
        "Pinned static BusyBox applets match Linux output and errors", 120.0,
        remove_paths=("/system/linux/work/l3-private", "/system/linux/work/l3-mode"),
    ),
    # SSLX's L2 gate for a file kept across a restart: the first boot writes it
    # with the files fixture and syncs, the host resets the machine at the
    # ready token, and the second boot reads it back and removes it.
    "linux-restart": _qemu_scenario(
        "linuxrestart",
        "LINUX RESTART PASS",
        "LINUX RESTART FAIL",
        "A Linux program's file read back after a guest restart",
        300.0,
        ready="LINUX RESTART READY",
        qmp_callback="tools/linux_restart_smoke.py",
        remove_paths=("/system/linux/work/l2-files.dat", "/system/linux/work/restart-marker"),
    ),
    "tz-smoke": _qemu_scenario(
        "nativetz", "TZ SMOKE PASS", "TZ SMOKE FAIL",
        "Boot with a local RTC left on standard time and verify UTC and the persisted summer offset",
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "tz-transition-smoke": _qemu_scenario(
        "nativetztransition", "TZ TRANSITION PASS", "TZ TRANSITION FAIL",
        "Cross spring forward in local RTC mode while running; the chip and time.cfg move without a jump",
        timeout=600.0,
        prepare=("./tools/build-user.sh --source sdk/nativetest --name nativetest --native",),
    ),
    "sxfs3-smoke": _qemu_scenario(
        "nativesxfs3",
        "NATIVE SXFS3 PASS",
        "NATIVE SXFS3 FAIL",
        "The SxFS v3 driver on a second disk: files sxfs-cli put there read back; create, write past 5 GiB, "
        "rename over a held file, unlink while open, directories, chmod; a read-only remount sees it all and "
        "refuses changes; sxfs-cli check accepts the disk afterwards",
        300.0,
        sxfs3_disk_mib=64,
        prepare=(
            "./tools/build-user.sh --source sdk/nativetest --name nativetest --native",
        ),
    ),
    "sxfs3-cut-smoke": _qemu_scenario(
        "nativesxfs3cut",
        "NATIVE SXFS3 CUT PASS",
        "NATIVE SXFS3 CUT FAIL",
        "A power cut in the middle of writes, deletes and renames on an SxFS v3 disk: the host checks and "
        "recovers a copy of the cut disk, the next boot's mount recovers it and every file holds what was "
        "written to it",
        300.0,
        ready="NATIVE SXFS3 CUT READY",
        qmp_callback="tools/sxfs3_cut_smoke.py",
        sxfs3_disk_mib=64,
        prepare=(
            "./tools/build-user.sh --source sdk/nativetest --name nativetest --native",
        ),
    ),
    "power-smoke": _qemu_scenario(
        "nativepower",
        "NATIVE POWER PASS",
        "NATIVE POWER FAIL",
        "The power button leaves the volume clean and unflushed data readable after the next boot",
        300.0,
        ready="NATIVE POWER READY",
        qmp_callback="tools/power_smoke.py",
        prepare=(
            "./tools/build-user.sh --source sdk/nativetest --name nativetest --native",
        ),
    ),
    "power-button-smoke": _qemu_scenario(
        "nativebutton",
        "NATIVE BUTTON PASS",
        "NATIVE BUTTON FAIL",
        "The power button ends the real session through init: a declined close cancels it, the next press powers off",
        300.0,
        ready="NATIVE BUTTON READY",
        qmp_callback="tools/power_button_smoke.py",
        prepare=(
            "./tools/build-user.sh --source sdk/nativetest --name nativetest --native",
        ),
    ),
    "session-end-smoke": _qemu_scenario(
        "nativesessionend",
        "NATIVE SESSION END PASS",
        "NATIVE SESSION END FAIL",
        "A shutdown through init ends the real session: a declined close cancels it, the next one goes through",
        300.0,
        prepare=(
            "./tools/build-user.sh --source sdk/nativetest --name nativetest --native",
        ),
    ),
    "win32-cards": _qemu_scenario(
        "win32cards",
        "WIN32 CARDS PASS",
        "WIN32 CARDS FAIL",
        "The user's Windows XP cards.dll draws every card under winhost as on Windows XP",
        win32_files=("cards.dll",),
    ),
    "win32-window": _qemu_scenario(
        "win32window",
        "WIN32 WINDOW PASS",
        "WIN32 WINDOW FAIL",
        "A Win32 window under windowd: messages against Windows XP, pixels against the golden image",
        240.0,
        ready="WIN32 WINDOW READY",
        qmp_callback="tools/win32_window_smoke.py",
        usb=True,
        no_ps2=True,
        usb_pointer="tablet",
    ),
    "win32-dialog": _qemu_scenario(
        "win32dialog",
        "WIN32 DIALOG PASS",
        "WIN32 DIALOG FAIL",
        "Win32 menus and dialogs under windowd: messages against Windows XP, pixels against the golden images",
        300.0,
        ready="WIN32 DIALOG READY",
        qmp_callback="tools/win32_dialog_smoke.py",
        usb=True,
        no_ps2=True,
        usb_pointer="tablet",
    ),
    "win32-controls": _qemu_scenario(
        "win32controls",
        "WIN32 CONTROLS PASS",
        "WIN32 CONTROLS FAIL",
        "Win32's Edit, ListBox, ComboBox and ScrollBar under windowd: messages against Windows XP, pixels against the golden images",
        300.0,
        ready="WIN32 CONTROLS READY",
        qmp_callback="tools/win32_controls_smoke.py",
        usb=True,
        no_ps2=True,
        usb_pointer="tablet",
    ),
    "win32-richedit": _qemu_scenario(
        "win32richedit",
        "WIN32 RICHEDIT PASS",
        "WIN32 RICHEDIT FAIL",
        "SSW's RichEdit control under windowd: typing, the keyboard, the pointer and the clipboard against Windows XP, pixels against the golden images",
        300.0,
        ready="WIN32 RICHEDIT READY",
        qmp_callback="tools/win32_richedit_smoke.py",
        usb=True,
        no_ps2=True,
        usb_pointer="tablet",
    ),
    "win32-drop": _qemu_scenario(
        "win32drop",
        "WIN32 DROP PASS",
        "WIN32 DROP FAIL",
        "a drag of two files from a SUN window onto a Win32 one under windowd: WM_DROPFILES and the source's copy",
        300.0,
        ready="WIN32 DROP READY",
        qmp_callback="tools/win32_drop_smoke.py",
        usb=True,
        no_ps2=True,
        usb_pointer="tablet",
    ),
    "win32-solitaire": _qemu_scenario(
        "win32solitaire",
        "WIN32 SOLITAIRE PASS",
        "WIN32 SOLITAIRE FAIL",
        "The user's Windows XP sol.exe played to a win under windowd, twice: pixels against the harness's",
        900.0,
        ready="WIN32 SOLITAIRE READY",
        qmp_callback="tools/win32_solitaire_smoke.py",
        usb=True,
        no_ps2=True,
        usb_pointer="tablet",
        win32_files=("sol.exe@program files/solitaire", "cards.dll@program files/solitaire"),
    ),
    "win32-wordpad": _qemu_scenario(
        "win32wordpad",
        "WIN32 WORDPAD PASS",
        "WIN32 WORDPAD FAIL",
        "The user's Windows XP wordpad.exe plays the WP10 session under windowd: accents, formats, ruler, replace, "
        "clipboard with a SavanXP program, RTF and text saved, a second start; dumps equal XP's outside text",
        900.0,
        ready="WIN32 WORDPAD READY",
        qmp_callback="tools/win32_wordpad_smoke.py",
        usb=True,
        no_ps2=True,
        usb_pointer="tablet",
        win32_files=(
            "wordpad:wordpad.exe@program files/wordpad",
            "wordpad:system32/mfc42u.dll@program files/wordpad",
            "wordpad:system32/mfc42loc.dll@program files/wordpad",
        ),
    ),
    "native-test": _qemu_scenario(
        "nativetest",
        "NATIVE TEST PASS",
        "NATIVE TEST FAIL",
        "Standalone native syscall ABI test",
        prepare=(
            "./tools/build-user.sh --source sdk/nativetest --name nativetest --native",
        ),
    ),
    # Una dependencia DECLARADA que no esta en el volumen. Es el caso que decide
    # como va a funcionar el reproductor cuando FFmpeg sea libreria: el programa
    # tiene que SEGUIR VIVO y decir cual falta, en vez de desaparecer.
    "needstest-missing": _qemu_scenario(
        "needstest",
        "NEEDSTEST SURVIVED",
        "NEEDSTEST OK",
        "A program with an unresolvable DT_NEEDED still runs and names the library",
        180.0,
        remove_paths=("lib/libneeded.so.0.4",),
    ),

    "mediaplayer-fullscreen": _qemu_scenario(
        "", "SXGUI SMOKE PASS", "SXGUI SMOKE FAIL",
        "Media Player fullscreen controls, window restoration and video aspect ratio",
        300.0, "handoff: starting /bin/init", "taskbar",
        completion="host", ready_wait=45.0, host_action="visual",
        visual_scenario="mediaplayer_fullscreen",
        prepare=("./ports/ffmpeg/install.sh --with-test-media",),
    ),

    # El reproductor sin su motor: tiene que DECIR que falta, no desaparecer. La
    # exit 2 es correcta y el exito del escenario es el mensaje, no el codigo.
    "mediaplayer-nolib": _qemu_scenario(
        "mediaplayer",
        "mediaplayer: falta libffmpeg.so.0.4",
        "MEDIAPLAYER PASS",
        "The Media Player names its missing decoding library instead of crashing",
        180.0,
        prepare=("./ports/ffmpeg/install.sh --with-test-media",),
        remove_paths=("lib/libffmpeg.so.0.4",),
    ),

    # El reproductor sin su motor, en la variante que se ve: la ventana con el aviso.
    # Se quita la LIBRERIA y no hay que quitar ningun programa, porque el reproductor
    # es del arbol y existe siempre que el port se ha construido. La variante sin
    # ventana --stdout y codigo de salida-- es mediaplayer-nolib.
    "mediaplayer-noport": _qemu_scenario(
        "",
        "SXGUI SMOKE PASS",
        "SXGUI SMOKE FAIL",
        "The player opens a window naming the decoding library it could not load",
        300.0,
        "handoff: starting /bin/init",
        "taskbar",
        completion="host",
        ready_wait=45.0,
        host_action="visual",
        visual_scenario="mediaplayer_unavailable",
        prepare=("./ports/ffmpeg/install.sh --with-test-media",),
        remove_paths=("lib/libffmpeg.so.0.4",),
    ),

    # Los cuatro caminos de fallo del cargador. Estos programas existen desde la fase
    # "fallos diagnosticables" y NO los ejecutaba nadie: afirmaban con eprintf al
    # fallar y no tenian token de exito, asi que no habia nada que afirmar. Ya lo
    # tienen, y por eso hay un escenario cada uno.
    #
    # El token de exito es lo que las hace discriminantes: sin el, un programa que
    # solo habla cuando algo va mal pasa tanto si todo bien como si todo mal.
    "brokentest": _qemu_scenario(
        "brokentest",
        "BROKENTEST DIAGNOSED",
        "BROKENTEST OK",
        "A library with an unresolvable symbol names the symbol and the library",
        180.0,
    ),
    "missingtest": _qemu_scenario(
        "missingtest",
        "MISSINGTEST DIAGNOSED",
        "MISSINGTEST OK",
        "A missing file fails at the open step and leaves no half-loaded image",
        180.0,
    ),
    "slottest": _qemu_scenario(
        "slottest",
        "SLOTTEST CAPPED",
        "SLOTTEST OK",
        "The per-process library table refuses the overflow instead of overwriting",
        180.0,
    ),
    "diamondtest": _qemu_scenario(
        "diamondtest",
        "DIAMONDTEST ONCED",
        "DIAMONDTEST OK",
        "A diamond of four libraries loads the shared leaf exactly once",
        180.0,
    ),
    # The shared loader in a SUN process: sunlibtest maps libmath through the
    # same loader POSIX programs use, with no POSIX call on the way.
    "sun-libtest": _qemu_scenario(
        "sunlibtest",
        "SUN LIBRARY TEST PASS",
        "SUN LIBRARY TEST FAIL",
        "A SUN program maps libmath.so and libsxgl.so through the shared loader",
        180.0,
    ),
    # How a DT_NEEDED resolves (docs/kernel/SHARED_LIBRARIES.md, "DT_SONAME
    # resolution"): with every file present the exact 0.4 wins; with the 0.4s
    # removed the highest newer minor stands in, and an older one never does.
    "sonametest": _qemu_scenario(
        "sonametest",
        "SONAME TEST PASS",
        "SONAME TEST FAIL",
        "A DT_NEEDED loads its exact library when it is there",
        180.0,
    ),
    "sonametest-newer": _qemu_scenario(
        "sonametest",
        "SONAME TEST PASS",
        "SONAME TEST FAIL",
        "A missing library resolves to its highest newer minor, never an older one",
        180.0,
        remove_paths=("lib/libsoname.so.0.4", "lib/libsonamelow.so.0.4"),
    ),
    # syslog(3) from a POSIX program with stdout and stderr closed: the token
    # can only arrive through the system log, under the "posix[pid]" prefix.
    "posix-syslog": _qemu_scenario(
        "syslogtest",
        "]: syslogtest: warning: SYSLOG TEST PASS",
        "SYSLOG TEST FAIL",
        "syslog(3) writes to the system log from POSIX",
        180.0,
    ),
    # The loader's fallback notice from a POSIX program whose standard error is
    # closed: "]: loader:" is the system log's prefix, which a line written to
    # the console would not carry.
    "posix-loader-log": _qemu_scenario(
        "loaderlog",
        "]: loader: libsonamelatest.so.0.1 is not in /lib; falling back to the newest, libsonamelatest.so.0.7",
        "SYSLOG TEST FAIL",
        "A POSIX program's loader notice reaches the system log without stderr",
        180.0,
    ),
    # The loader's failure paths: a fixture per step (-3 to -8), and a STATIC
    # program that links the loader (-11).
    "ldfailtest": _qemu_scenario(
        "ldfailtest",
        "LOADER FAIL TEST PASS",
        "LOADER FAIL TEST FAIL",
        "Each loader failure step, provoked by a file wrong in one way",
        180.0,
    ),
    "ldstatictest": _qemu_scenario(
        "ldstatictest",
        "LOADER STATIC TEST PASS",
        "LOADER STATIC TEST FAIL",
        "A non-PIE program that links the loader is told why it cannot use libraries",
        180.0,
    ),
    "ldimagetest": _qemu_scenario(
        "ldimagetest",
        "LOADER IMAGE TEST PASS",
        "LOADER IMAGE TEST FAIL",
        "A loader that cannot register the program's image says so (step -10)",
        180.0,
    ),
    "dltest": _qemu_scenario(
        "dltest",
        "DLTEST RESOLVED",
        "DLTEST OK",
        "dlopen/dlsym/dladdr keep RTLD_LOCAL libraries apart and roll back a failed load",
        180.0,
    ),

    # Cuanto tarda el cargador con libffmpeg: 6.8 MB, 2334 simbolos. Es lo unico
    # aqui que mide algo en vez de afirmar un resultado, y por eso es el escenario
    # que contesta si la busqueda lineal de simbolos es un problema.
    # The OpenSSL port (ports/openssl): the libraries, the CA store and a
    # ClientHello, from each subsystem. The port is built and installed first;
    # the programs exist only in a tree configured after it was built.
    "openssl-sun": _qemu_scenario(
        "sunssltest",
        "SUN SSL TEST PASS",
        "SUN SSL TEST FAIL",
        "OpenSSL 3.5.3 and the Mozilla CA store in a SUN program, no network",
        240.0,
        prepare=("./ports/openssl/build.sh",),
    ),
    "openssl-posix": _qemu_scenario(
        "ssltest",
        "SSL TEST PASS",
        "SSL TEST FAIL",
        "OpenSSL 3.5.3 and the Mozilla CA store in a POSIX program, no network",
        240.0,
        prepare=("./ports/openssl/build.sh",),
    ),
    # N5's gate (docs/net/HTTP.md, "HTTPS"): a valid certificate loads; wrong
    # name, expired, not yet valid, self-signed, missing intermediate, an
    # untrusted CA and TLS 1.1 fail apart; a stale clock and no entropy refuse.
    # The fixture makes its PKI with the host's openssl command.
    "https-smoke": _qemu_scenario(
        "httpstest {port}",
        "HTTPS TEST PASS",
        "HTTPS TEST FAIL",
        "sxnhttp https:// against the TLS fixture: valid and rejected certificates, clock",
        240.0,
        host_server="tcp",
        prepare=("./ports/openssl/build.sh",),
    ),
    "webengine-test": _qemu_scenario(
        "enginetest",
        "ENGINE TEST PASS",
        "ENGINE TEST FAIL",
        "NetSurf's libraries in a SUN program: HTML to a DOM, styles through libcss",
        180.0,
    ),
    "font-test": _qemu_scenario(
        "fonttest",
        "FONT TEST PASS",
        "FONT TEST FAIL",
        "libsxfont in a SUN program: the Liberation faces in /system/fonts, metrics, gasp, glyphs, matching",
        180.0,
    ),
    "https-unseeded": _qemu_scenario(
        "httpstest unseeded",
        "HTTPS TEST PASS",
        "HTTPS TEST FAIL",
        "sxnhttp https:// with no entropy source refuses before connecting",
        180.0,
        no_rng=True,
        prepare=("./ports/openssl/build.sh",),
    ),
    "ffmpegload": _qemu_scenario(
        "ffmpegload",
        "FFMPEGLOAD OK",
        "FFMPEGLOAD FAIL",
        "Library loader timing with the real 6.8 MB FFmpeg library",
        240.0,
        prepare=("./ports/ffmpeg/install.sh --with-test-media",),
    ),

    # mediaplayer-availability y mediaplayer-missing se fueron con SxMedia.
    #
    # Los dos usaban el modo `--availability` del reproductor, que vivia en
    # sxmedia_ffmpeg.c y borro el commit 26b16e0 ("withdraw SxMedia", 2026-09-25).
    # El modo no existe: mediaplayer.c maneja --gpu-hold, --probe y --selftest, y
    # ningun otro. Los dos escenarios seguian en el catalogo pidiendo tokens que ya
    # no emite nadie, y `init.c` seguia con sus dos ramas.
    #
    # No se notaron porque no son parte del escenario `smoke` por defecto: solo
    # corren si alguien los pide a mano.
    "mediaplayer-selftest": _qemu_scenario(
        "mediaplayer",
        "MEDIAPLAYER PASS",
        "MEDIAPLAYER FAIL",
        "System Media Player delegation to the installed FFmpeg backend",
        300.0,
    ),
    "mediaplayer-display": _qemu_scenario(
        "mediaplayer-show",
        "MEDIAPLAYER PASS",
        "MEDIAPLAYER FAIL",
        "FFmpeg Media Player display frame capture",
        300.0,
        "MEDIAPLAYER DISPLAY READY",
        qmp_callback="./ports/ffmpeg/tests/qmp_display.py",
    ),
    "ffmpeg-smoke": Scenario(
        command="port",
        success="FFMPEG SMOKE PASS",
        failure="FFMPEG SMOKE FAIL",
        description="FFmpeg Media Player two-phase selftest and display smoke",
        port_command="./ports/ffmpeg/smoke.sh",
    ),
    # Installs the TinyCC port first (ports/tinycc), so the scenario needs its
    # source fetch and builds on the host; the guest compiles, links and runs.
    "tinycc-smoke": _qemu_scenario(
        "tinycc-selftest",
        "TINYCC SMOKE PASS",
        "TINYCC SMOKE FAIL",
        "TinyCC compiles, links and runs C programs on the system",
        300.0,
        prepare=("./ports/tinycc/build.sh",),
    ),
    "xash3d-module": _qemu_scenario(
        "xash3d-module",
        "XASH3D MODULE PASS",
        "XASH3D MODULE FAIL",
        "POSIX loads and initializes the HLSDK Portable server module",
        prepare=("./ports/xash3d/build.sh",),
    ),
    "xash3d-filesystem": _qemu_scenario(
        "xash3d-filesystem",
        "XASH3D FILESYSTEM PASS",
        "XASH3D FILESYSTEM FAIL",
        "Xash3D filesystem_stdio loads and reads loose and PAK files on POSIX",
        prepare=("./ports/xash3d/build.sh",),
    ),
    "xash3d-renderer": _qemu_scenario(
        "",
        "XASH3D RENDERER PASS",
        "XASH3D RENDERER FAIL",
        "Xash3D ref_soft draws RGB swatches and verifies POSIX pointer capture",
        180.0,
        "handoff: starting /bin/init",
        "taskbar",
        prepare=("./ports/xash3d/build.sh",),
        completion="host",
        ready_wait=45.0,
        host_action="visual",
        visual_scenario="xash3d-renderer",
    ),
    "xash3d-dedicated": Scenario(
        command="port",
        success="XASH3D DEDICATED PASS",
        failure="XASH3D DEDICATED FAIL",
        description="Xash3D loads Half-Life c0a0 and answers a POSIX UDP query (SAVANXP_XASH3D_VALVE)",
        port_command="python3 -B ./ports/xash3d/dedicated_smoke.py",
    ),
    "xash3d-client": Scenario(
        command="port",
        success="XASH3D CLIENT PASS",
        failure="XASH3D CLIENT FAIL",
        description="Xash3D renders c0a0 and exercises Half-Life saves (SAVANXP_XASH3D_VALVE)",
        port_command="python3 -B ./ports/xash3d/client_smoke.py",
    ),
    "xash3d-client-gl": Scenario(
        command="port",
        success="XASH3D CLIENT PASS",
        failure="XASH3D CLIENT FAIL",
        description="The same Half-Life run under ref_gl on a software SxGL context (SAVANXP_XASH3D_VALVE)",
        port_command="python3 -B ./ports/xash3d/client_smoke.py --ref gl",
    ),
    "xash3d-refcompare": Scenario(
        command="port",
        success="XASH3D REFCOMPARE PASS",
        failure="XASH3D REFCOMPARE FAIL",
        description="ref_gl on software SxGL renders c1a0 as the same scene as ref_soft (SAVANXP_XASH3D_VALVE)",
        port_command="python3 -B ./ports/xash3d/refcompare_smoke.py",
    ),
    "ccleste-selftest": _qemu_scenario(
        "ccleste-selftest",
        "CCLESTE SELFTEST PASS",
        "CCLESTE SELFTEST FAIL",
        "Celeste Classic asset decoding and headless engine self-test",
        180.0,
    ),
    "gfx2d-test": _host_scenario("gfx2d-test", "Host GFX2D test"),
    "sxgl-test": _host_scenario("sxgl-test", "Host SxGL rasterizer test and benchmark"),
    "audio-test": _host_scenario("audio-test", "Host audio mixer test"),
    "sxmidi-smoke": _host_scenario("sxmidi-test", "Host MIDI synthesizer test"),
    "partition-smoke": _host_scenario("partition-test", "Host partition table test"),
    "sxfs-smoke": _host_scenario("sxfs-volume-test", "Host SxFS volume test"),
}


def get_scenario(name: str) -> Scenario:
    try:
        return SCENARIOS[name]
    except KeyError as exc:
        choices = ", ".join(sorted(SCENARIOS)) or "(none)"
        raise SystemExit(f"unknown smoke scenario '{name}'; available: {choices}") from exc


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("name", nargs="?")
    parser.add_argument("--list", action="store_true")
    parser.add_argument(
        "--field",
        choices=(
            "command",
            "success",
            "failure",
            "timeout",
            "description",
            "prepare",
            "ready",
            "qmp_driver",
            "audio_device",
            "capture_fixture",
            "clean_audio_preferences",
            "wav_name",
            "wav_check",
            "completion",
            "ready_wait",
            "host_server",
            "host_test",
            "remove_paths",
            "qmp_callback",
            "port_command",
            "unsupported",
            "host_action",
            "visual_scenario",
            "requires_virtio",
            "no_network",
            "usb_network",
            "usb_serial",
            "no_rng",
            "no_disk",
            "extra_disk_mib",
            "second_ahci",
            "disk_bus",
            "fat_disk_mib",
            "sxfs3_disk_mib",
            "usb",
            "usb_stick_mib",
            "no_ps2",
            "usb_pointer",
            "usb_hub",
            "usb_host",
            "iommu",
            "boot_options",
            "win32_files",
        ),
        required=False,
    )
    args = parser.parse_args()
    if args.list:
        for name, scenario in sorted(SCENARIOS.items()):
            print(f"{name}\t{scenario.description}")
        return 0
    if not args.name or not args.field:
        parser.error("name and --field are required unless --list is used")
    value = getattr(get_scenario(args.name), args.field)
    if args.field == "prepare":
        print("\n".join(value))
    elif args.field in ("remove_paths", "win32_files"):
        print("\n".join(value))
    else:
        print(value)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
