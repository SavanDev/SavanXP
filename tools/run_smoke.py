#!/usr/bin/env python3
"""Run one staged SavanXP smoke scenario and wait for its serial token."""

from __future__ import annotations

import argparse
import atexit
import fcntl
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

from qmp_client import QmpClient, QmpError, send_kbd_smoke_actions, send_pointer_smoke_actions
from sxfs_sync import copy_preserving_holes
from smoke_profile import reset_display_preferences, reset_audio_preferences
from shoot_session import run_scenario as run_shoot_scenario
from taskbar_smoke import run_taskbar_actions
from audio_wav import verify_tone, verify_duplex, verify_recording, verify_preferences
from run_qemu import (DISK_BUSES, IOMMUS, USB_HOSTS, USB_POINTERS, build_qemu_args, finish_serial_log, find_qemu,
                      prepare_image, stage_serial_log, usb_host_devices)


def quiet_output() -> bool:
    """build.sh --quiet: leave what is already in the logs out of the console."""
    return os.environ.get("SAVANXP_QUIET", "").lower() in ("1", "on", "true", "yes")


def _die_with_parent() -> None:
    """Ask the kernel to SIGKILL QEMU if this runner dies first.

    Without it, killing the runner (a tool timeout, a SIGINT, a closed shell)
    skips the `finally` that calls stop_process, and QEMU stays alive: a TCG
    machine spinning at 100% of a core, for as long as nobody notices. That is
    not cosmetic -- the leftovers accumulate one per aborted run, and every
    scenario after them runs on a slower host than the last, which is exactly
    the shape of an intermittent timing failure nobody can reproduce on
    demand.
    """
    try:
        import ctypes

        libc = ctypes.CDLL("libc.so.6", use_errno=True)
        libc.prctl(1, signal.SIGKILL, 0, 0, 0)  # PR_SET_PDEATHSIG
    except Exception:
        # Sin prctl el comportamiento es el de antes: nada peor, nada mejor.
        pass


def request_hmp_quit(path: Path) -> bool:
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as monitor:
            monitor.settimeout(0.5)
            monitor.connect(str(path))
            monitor.sendall(b"quit\n")
        return True
    except (FileNotFoundError, ConnectionRefusedError, OSError):
        return False


def stop_process(process: subprocess.Popen[bytes], monitor_path: Path) -> None:
    if process.poll() is not None:
        return
    if request_hmp_quit(monitor_path):
        try:
            process.wait(timeout=2)
            return
        except subprocess.TimeoutExpired:
            pass
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    try:
        process.wait(timeout=2)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        process.wait()


# Scenarios that boot with a /system/time.cfg and the RTC chip set to a
# given value (docs/roadmaps/open/TIMEZONE_ROADMAP.md): the file's text and
# QEMU's -rtc base, which is what the chip holds, local time in local mode.
TIMEZONE_SCENARIOS = {
    # Left on EST in July: the boot corrects it to EDT.
    "tz-smoke": ("tz=EST5EDT,M3.2.0,M11.1.0\nrtc=local\nrtc_offset=-18000\n",
                 "2026-07-01T12:00:00"),
    # Five minutes before spring forward: crossed while the system runs.
    "tz-transition-smoke": ("tz=EST5EDT,M3.2.0,M11.1.0\nrtc=local\nrtc_offset=-18000\n",
                            "2026-03-08T01:55:00"),
}

ANSI_ESCAPE = re.compile(r"\x1b(\[[0-9;?=]*[ -/]*[@-~]|[@-Z\\-_])")


def tail(path: Path, limit: int = 120, plain: bool = False) -> str:
    try:
        data = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return ""
    if plain:
        # The firmware and Limine draw on the serial console with cursor
        # escapes, one character at a time: thousands of bytes per line.
        data = [line for line in (ANSI_ESCAPE.sub("", l) for l in data) if line.strip()]
    return "\n".join(data[-limit:])


def make_smoke_copy(source: Path, destination: Path, sxfs_cli: Path) -> None:
    check = subprocess.run(
        [str(sxfs_cli), "check", str(source)],
        text=True,
        capture_output=True,
        check=False,
    )
    if check.returncode != 0:
        detail = (check.stderr or check.stdout).strip()
        raise SystemExit(f"smoke: persistent image is not valid: {detail}")
    destination.unlink(missing_ok=True)
    try:
        # copy_preserving_holes, not shutil.copy2: a grown persistent image is
        # sparse, and a plain copy would de-sparsify the disposable one, making
        # every smoke write the whole reserved tail to disk for nothing.
        copy_preserving_holes(source, destination)
        with destination.open("rb") as handle:
            os.fsync(handle.fileno())
        copied = subprocess.run(
            [str(sxfs_cli), "check", str(destination)],
            text=True,
            capture_output=True,
            check=False,
        )
        if copied.returncode != 0:
            detail = (copied.stderr or copied.stdout).strip()
            raise RuntimeError(f"smoke: copied image is not valid: {detail}")
    except (OSError, RuntimeError):
        destination.unlink(missing_ok=True)
        raise


def run_qmp_callback(callback: Path, qmp_path: Path, log_dir: Path, run_tag: str, usb_host: str,
                     disk_image: Path, limit: float = 60.0, tls_port: int = 0,
                     sxfs3_image: Path | None = None, sxfs_cli: Path | None = None) -> None:
    """Run a port-owned one-shot QMP action at the guest ready token."""
    output_dir = log_dir / f"{run_tag}-callback"
    command = [
        sys.executable,
        str(callback),
        "--socket",
        str(qmp_path),
        "--out-dir",
        str(output_dir),
    ]
    # The guest's serial log, for a callback that checks what the guest saw;
    # the bus of the USB host controller, for one that plugs devices in; and
    # the run's disk copy, for one that inspects the volume while the machine
    # is stopped.
    environment = dict(
        os.environ,
        SAVANXP_SMOKE_SERIAL_LOG=str(log_dir / f"{run_tag}.serial.log"),
        SAVANXP_SMOKE_USB_BUS=usb_host_devices(usb_host)[1],
        SAVANXP_SMOKE_DISK_IMAGE=str(disk_image),
        SAVANXP_SMOKE_TLS_PORT=str(tls_port),
        # The SxFS v3 disk of a scenario that has one, and the tool to check it.
        SAVANXP_SMOKE_SXFS3_IMAGE=str(sxfs3_image or ""),
        SAVANXP_SMOKE_SXFS_CLI=str(sxfs_cli or ""),
    )
    try:
        result = subprocess.run(
            command,
            text=True,
            capture_output=True,
            check=False,
            env=environment,
            # A callback may answer several prompts in turn (qmp_elevation.py
            # takes about 15 s), or play a whole game (win32-solitaire);
            # this only catches one that hangs.
            timeout=limit,
        )
    except subprocess.TimeoutExpired as exc:
        raise QmpError(f"QMP callback timed out: {callback}") from exc
    if result.stdout:
        print(result.stdout, end="", flush=True)
    if result.stderr:
        print(result.stderr, end="", file=sys.stderr, flush=True)
    if result.returncode != 0:
        raise QmpError(f"QMP callback failed with status {result.returncode}: {callback}")


def monitor_smoke_process(
    process: subprocess.Popen[bytes],
    log_path: Path,
    timeout: float,
    success_token: str,
    failure_token: str,
    completion: str = "serial",
    ready_token: str = "",
    allow_panic: bool = False,
    on_ready: object = None,
    host_done: threading.Event | None = None,
    host_result: list[tuple[int, str]] | None = None,
    settle_seconds: float = 2.0,
) -> tuple[int, str]:
    """Monitor a smoke child process and its serial log until completion.

    Failure tokens, unexpected kernel panics, and unexpected non-zero exits
    always override an earlier success token during the settle window.
    """
    output = bytearray()
    offset = 0
    deadline = time.monotonic() + timeout
    settle_until: float | None = None
    qmp_sent = False
    qmp_error = False
    status = 1
    reason = "QEMU exited before the success token"

    while True:
        if log_path.exists():
            with log_path.open("rb") as serial_log:
                serial_log.seek(offset)
                chunk = serial_log.read()
            if chunk:
                offset += len(chunk)
                output.extend(chunk)
                text = output.decode("utf-8", errors="replace")
                if not qmp_sent and ready_token and ready_token in text:
                    if on_ready is not None:
                        try:
                            on_ready()
                            qmp_sent = True
                        except (OSError, QmpError) as exc:
                            qmp_error = True
                            status = 1
                            reason = f"QMP driver failed: {exc}"
                if not qmp_error:
                    if failure_token and failure_token in text:
                        status = 1
                        reason = f"failure token {failure_token!r} observed"
                        break
                    if not allow_panic and "*** PANIC ***" in text:
                        status = 1
                        reason = "unexpected kernel panic observed"
                        break
                if completion == "host":
                    if host_done is not None and host_done.is_set() and host_result:
                        status, host_reason = host_result[0]
                        reason = host_reason
                        if status == 0:
                            print(success_token, flush=True)
                            if settle_until is None:
                                settle_until = time.monotonic() + settle_seconds
                elif status != 0 and not qmp_error and success_token and success_token in text:
                    status = 0
                    reason = f"success token {success_token!r} observed"
                    settle_until = time.monotonic() + settle_seconds

        if completion == "host" and host_done is not None and host_done.is_set() and host_result:
            status, host_reason = host_result[0]
            reason = host_reason
            if status == 0 and settle_until is None:
                print(success_token, flush=True)
                settle_until = time.monotonic() + settle_seconds

        now = time.monotonic()
        if now >= deadline:
            if status != 0:
                reason = f"timed out after {timeout:g}s"
            break
        if settle_until is not None and now >= settle_until:
            break
        if status == 1 and reason != "QEMU exited before the success token":
            break
        if process.poll() is not None:
            if status == 0 and process.returncode != 0:
                status = 1
                reason = f"QEMU exited with status {process.returncode} after the success token"
            elif status != 0:
                reason = f"QEMU exited with status {process.returncode} before the success token"
            break
        time.sleep(0.1)

    return status, reason


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--scenario", required=True)
    parser.add_argument("--command", required=True)
    parser.add_argument("--ready-token", default="")
    parser.add_argument("--qmp-driver", default="")
    parser.add_argument("--completion", choices=("serial", "host"), default="serial")
    # The catalog returns "" for scenarios that do not pick one: it is accepted
    # as empty and resolved below, instead of making every legacy scenario name
    # the action it already had.
    parser.add_argument("--host-action", choices=("", "taskbar", "visual"), default="taskbar",
                        help="what the host runs on completion=host: the taskbar's own "
                             "assertions, or a visual scenario from tools/shoot_session.py")
    parser.add_argument("--visual-scenario", default="",
                        help="shoot_session.py scenario to run with --host-action visual")
    parser.add_argument("--ready-wait", type=float, default=0.0)
    parser.add_argument("--audio-device", choices=("auto", "ac97", "virtio", "hda", "multi"), default="auto")
    parser.add_argument("--wav-path", type=Path)
    parser.add_argument("--wav-check", choices=("", "tone", "tone-quiet", "duplex", "recording", "preferences"), default="")
    parser.add_argument(
        "--qmp-callback",
        type=Path,
        help="Python callback invoked once when the ready token appears",
    )
    parser.add_argument(
        "--win32-file",
        action="append",
        default=[],
        help="A file of the user's from SAVANXP_WIN32_FIXTURES (SAVANXP_WIN32_WORDPAD with a wordpad: "
             "prefix) to copy into the disposable image's /system/win/drive_c/tests, or NAME@DIR into "
             "drive_c/DIR; the scenario is skipped (exit 77) without it",
    )
    parser.add_argument(
        "--remove-path",
        action="append",
        default=[],
        help="Remove this SxFS-root-relative path from the disposable image copy",
    )
    parser.add_argument("--image-root", required=True, type=Path)
    parser.add_argument("--disk-image", required=True, type=Path)
    parser.add_argument("--sxfs-cli", required=True, type=Path)
    parser.add_argument("--success-token", required=True)
    parser.add_argument("--failure-token", required=True)
    parser.add_argument("--timeout", type=float, default=120.0)
    parser.add_argument("--ovmf-code", type=Path)
    parser.add_argument("--ovmf-vars", type=Path)
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--smp", type=int, default=2)
    parser.add_argument("--virtio", action="store_true")
    parser.add_argument("--gl", action="store_true",
                        help="virtio machine with virtio-vga-gl (virgl); implies --virtio")
    parser.add_argument("--requires-virtio", action="store_true",
                        help="Refuse to run unless --virtio: the scenario needs a "
                             "paravirtual device the base machine does not have.")
    parser.add_argument("--capture-fixture", action="store_true", help="deterministic ALSA file microphone, never host audio")
    parser.add_argument("--clean-audio-preferences", action="store_true", help="reset audio settings only on the disposable smoke image")
    parser.add_argument("--usb-network", action="store_true", help="use a USB RNDIS NIC")
    parser.add_argument("--usb-serial", action="store_true", help="attach an unclaimed FTDI usb-serial device")
    parser.add_argument("--no-network", action="store_true", help="boot without a NIC")
    parser.add_argument("--no-rng", action="store_true",
                        help="boot without virtio-rng and without the CPU's RDRAND and RDSEED")
    parser.add_argument("--no-disk", action="store_true",
                        help="Boot with no disk attached: the rescue system's scenario.")
    parser.add_argument("--extra-disk-mib", type=int, default=0,
                        help="Attach a blank disk of this size (serial SXBLANK0) for the "
                             "scenario to write: Disk Management's.")
    parser.add_argument("--second-ahci", action="store_true",
                        help="Put the extra disks on a second AHCI controller instead of "
                             "the board's: a machine with two HBAs.")
    parser.add_argument("--disk-bus", choices=DISK_BUSES,
                        help="The controller build/disk.img goes on (default: SAVANXP_DISK_BUS or ahci).")
    parser.add_argument("--sxfs3-disk-mib", type=int, default=0,
                        help="attach an SxFS v3 disk of this size, made with sxfs-cli and checked with it after the run")
    parser.add_argument("--fat-disk-mib", type=int, default=0,
                        help="Attach a FAT disk of this size (serial SXFAT0), built by "
                             "--fat-image with /hello.txt on it: Disk Management's.")
    parser.add_argument("--usb", action="store_true",
                        help="Add an xHCI controller with a USB keyboard and pointer.")
    parser.add_argument("--usb-pointer", choices=USB_POINTERS, default="mouse",
                        help="The pointer --usb adds. A relative mouse by default: next to the "
                             "PS/2 mouse a tablet would take the clicks (run_qemu.USB_POINTERS).")
    parser.add_argument("--usb-hub", action="store_true",
                        help="Put the USB keyboard and pointer behind a usb-hub.")
    parser.add_argument("--usb-host", choices=USB_HOSTS, default="xhci",
                        help="The USB host controller --usb uses (run_qemu.USB_HOSTS).")
    parser.add_argument("--iommu", choices=IOMMUS, default="none",
                        help="Add an emulated AMD or Intel IOMMU (run_qemu.IOMMUS).")
    parser.add_argument("--no-ps2", action="store_true",
                        help="Boot without the 8042 PS/2 controller (i8042=off), so input can "
                             "only arrive through the other devices.")
    parser.add_argument("--usb-stick-mib", type=int, default=0,
                        help="Attach a FAT USB stick of this size (serial SXUSB0), built by "
                             "--fat-image with /hello.txt on it.")
    parser.add_argument("--fat-image", type=Path,
                        help="The fat-image host tool (build/tools/fat-image).")
    parser.add_argument("--log-dir", type=Path)
    args = parser.parse_args()
    if args.wav_check and args.wav_path is None:
        parser.error("--wav-check requires --wav-path")

    if not 1 <= args.smp <= 32:
        parser.error("--smp must be between 1 and 32")
    if args.qmp_driver not in ("", "kbd", "taskbar", "pointer"):
        parser.error(f"unsupported QMP driver: {args.qmp_driver}")
    args.virtio = args.virtio or args.gl
    if args.requires_virtio and not args.virtio:
        parser.error("this scenario needs the virtio machine: pass --virtio")
    if args.qmp_driver == "taskbar" and args.virtio and args.host_action != "visual":
        # The taskbar driver walks a relative pointer (taskbar_smoke._move_to);
        # the virtio machine's pointer is an absolute tablet that ignores it.
        parser.error("the taskbar driver needs a relative pointer: run without --virtio")
    if args.completion == "host" and args.qmp_driver != "taskbar":
        parser.error("host completion requires the taskbar QMP driver")
    if args.host_action == "visual" and not args.visual_scenario:
        parser.error("--host-action visual requires --visual-scenario")

    win32_sources = []
    if args.win32_file:
        # The user's own Windows files (docs/userland/WIN32.md, "Tests"): from
        # their folder into the disposable copy only, never into the build.
        # A "wordpad:" name is from SAVANXP_WIN32_WORDPAD's folder instead.
        missing = False
        for entry in args.win32_file:
            name, _, where = entry.partition("@")
            variable = "SAVANXP_WIN32_FIXTURES"
            if name.startswith("wordpad:"):
                name, variable = name[len("wordpad:"):], "SAVANXP_WIN32_WORDPAD"
            folder = os.environ.get(variable, "")
            path = Path(folder) / name
            missing = missing or not folder or not path.is_file()
            win32_sources.append((path, where or "tests"))
        if missing:
            print(f"smoke: {args.scenario}: skipped: needs the user's "
                  f"{', '.join(args.win32_file)} in SAVANXP_WIN32_FIXTURES or SAVANXP_WIN32_WORDPAD", flush=True)
            return 77
    qemu = find_qemu()
    if not qemu:
        raise SystemExit("qemu-system-x86_64 was not found in PATH or SAVANXP_QEMU")
    image_root = args.image_root.resolve()
    source_disk = args.disk_image.resolve()
    if args.scenario == "linux-xeyes":
        from linux_xeyes_smoke import verify_image
        if not verify_image(source_disk, args.sxfs_cli.resolve()):
            print("smoke: linux-xeyes: skipped: pinned guest tree is not installed", flush=True)
            return 77
    linux_python = args.scenario == "linux-python-https"
    linux_https = args.scenario == "linux-wget-https"
    linux_ytdlp = args.scenario == "linux-ytdlp"
    if (args.scenario in ("linux-xterm", "linux-wget", "linux-wget-dns") or linux_https or linux_python
            or linux_ytdlp):
        from linux_xterm_profile import verify_image as verify_xterm_image
        try:
            has_xterm = verify_xterm_image(source_disk, args.sxfs_cli.resolve(), https=linux_https,
                                           python=linux_python, ytdlp=linux_ytdlp)
        except ValueError as error:
            raise SystemExit(str(error)) from error
        if not has_xterm:
            print(f"smoke: {args.scenario}: skipped: pinned xterm test runtime is not installed", flush=True)
            return 77
    # Smoke guests are allowed to create and remove files. Never let their
    # writes reach the persistent image; use a validated disposable sibling.
    log_dir = (args.log_dir or (image_root.parent / "smoke-logs")).resolve()
    log_dir.mkdir(parents=True, exist_ok=True)
    run_tag = f"{args.scenario}.{os.getpid()}"
    run_disk = log_dir / f"{run_tag}.disk.img"
    source_lock_path = source_disk.with_name(source_disk.name + ".lock")
    # Without a disk there is nothing to copy: the machine gets no disk at all.
    if not args.no_disk:
        with source_lock_path.open("a+") as source_lock:
            fcntl.flock(source_lock.fileno(), fcntl.LOCK_EX)
            make_smoke_copy(source_disk, run_disk, args.sxfs_cli.resolve())
            # The developer's resolution is a preference of their disk, not of
            # the scenario: every driver assumes the default mode.
            try:
                reset_display_preferences(args.sxfs_cli.resolve(), run_disk)
                if args.clean_audio_preferences:
                    reset_audio_preferences(args.sxfs_cli.resolve(),run_disk)
            except RuntimeError as error:
                raise SystemExit(f"smoke: {error}")
            if args.scenario in TIMEZONE_SCENARIOS:
                stage = log_dir / f"{run_tag}.timezone"
                config = stage / "system/time.cfg"
                config.parent.mkdir(parents=True, exist_ok=True)
                config.write_text(TIMEZONE_SCENARIOS[args.scenario][0])
                subprocess.run([sys.executable, str(Path(__file__).with_name("sxfs_sync.py")),
                                "--image", str(run_disk), "--source", str(stage),
                                "--cli", str(args.sxfs_cli.resolve())], check=True)
            if args.visual_scenario == "wallpaperjpeg":
                from wallpaper_fixture import install_fixtures
                install_fixtures(args.sxfs_cli.resolve(), run_disk, log_dir / f"{run_tag}.wallpapers")
            if args.scenario == "imgview-test" or args.visual_scenario in ("imgview", "image-assoc"):
                from imgview_fixture import install_fixtures
                install_fixtures(args.sxfs_cli.resolve(), run_disk, log_dir / f"{run_tag}.images")
            for remove_path in args.remove_path:
                removed = subprocess.run(
                    [str(args.sxfs_cli.resolve()), "rm", "-f", str(run_disk), remove_path],
                    text=True,
                    capture_output=True,
                    check=False,
                )
                if removed.returncode != 0:
                    detail = (removed.stderr or removed.stdout).strip()
                    raise SystemExit(
                        f"smoke: could not remove {remove_path!r} from disposable image: {detail}"
                    )
            if win32_sources:
                stage = log_dir / f"{run_tag}.win32-files"
                shutil.rmtree(stage, ignore_errors=True)
                for path, where in win32_sources:
                    target = stage / "system/win/drive_c" / where.lower()
                    target.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(path, target / path.name.lower())
                synced = subprocess.run(
                    [sys.executable, str(Path(__file__).resolve().parent / "sxfs_sync.py"), "--image", str(run_disk),
                     "--source", str(stage), "--cli", str(args.sxfs_cli.resolve())],
                    text=True, capture_output=True, check=False)
                shutil.rmtree(stage, ignore_errors=True)
                if synced.returncode != 0:
                    detail = (synced.stderr or synced.stdout).strip()
                    raise SystemExit(f"smoke: could not copy the user's files into the disposable image: {detail}")

    tls_port = 0
    if linux_https or linux_python or linux_ytdlp:
        from tls_fixture import TlsFixture, TlsFixtureError
        try:
            fixture = TlsFixture()
        except TlsFixtureError as error:
            raise SystemExit(f"smoke: {error}") from error
        atexit.register(fixture.close)
        ca_path = "system/linux/etc/sslx-smoke-ca.pem"
        manifest = fixture.pki.dir / "sslx-ca.manifest"
        manifest.write_text(f"file\t{ca_path}\t{fixture.pki.dir / 'root.pem'}\n"
                            f"owner\t{ca_path}\t0\t0\t100644\n", encoding="utf-8")
        subprocess.run([str(args.sxfs_cli.resolve()), "apply", str(run_disk), str(manifest)],
                       check=True, stdout=subprocess.DEVNULL)
        tls_port = fixture.start().port

    vars_copy = log_dir / f"{run_tag}.OVMF_VARS.fd"
    debug_log = log_dir / f"{run_tag}.debugcon.log"
    monitor_path = log_dir / f"{run_tag}.hmp"
    qmp_path = log_dir / f"{run_tag}.qmp"
    monitor_path.unlink(missing_ok=True)
    qmp_path.unlink(missing_ok=True)
    log_path = log_dir / f"{run_tag}.serial.log"
    log_path.unlink(missing_ok=True)
    wav_path = args.wav_path.resolve() if args.wav_path is not None else None
    if wav_path is not None:
        wav_path.parent.mkdir(parents=True, exist_ok=True)
        wav_path.unlink(missing_ok=True)
    machine_disk = None if args.no_disk else run_disk
    # A fresh, sparse blank disk per run, next to the logs: never the
    # developer's build/ and never a leftover of an earlier run.
    blank_disk = log_dir / f"{run_tag}.blank.img"
    extra_disks: tuple[tuple[Path, str], ...] = ()
    if args.extra_disk_mib > 0:
        blank_disk.unlink(missing_ok=True)
        with blank_disk.open("wb") as handle:
            handle.truncate(args.extra_disk_mib * 1024 * 1024)
        extra_disks = ((blank_disk, "SXBLANK0"),)
    if args.fat_disk_mib > 0:
        if args.fat_image is None:
            raise SystemExit("--fat-disk-mib needs --fat-image")
        fat_disk = log_dir / f"{run_tag}.fat.img"
        hello = log_dir / f"{run_tag}.fat-hello.txt"
        fat_disk.unlink(missing_ok=True)
        hello.write_text("fat-hello\n")
        tool = str(args.fat_image.resolve())
        subprocess.run([tool, "create", str(fat_disk), str(args.fat_disk_mib)], check=True)
        subprocess.run([tool, "put", str(fat_disk), str(hello), "/hello.txt"], check=True)
        extra_disks = extra_disks + ((fat_disk, "SXFAT0"),)
    sxfs3_disk: Path | None = None
    if args.sxfs3_disk_mib > 0:
        cli = str(args.sxfs_cli.resolve())
        sxfs3_disk = log_dir / f"{run_tag}.sxfs3.img"
        stage = log_dir / f"{run_tag}.sxfs3-stage"
        sxfs3_disk.unlink(missing_ok=True)
        shutil.rmtree(stage, ignore_errors=True)
        stage.mkdir(parents=True)
        (stage / "hello.txt").write_text("sxfs3-hello\n")
        (stage / "digits.txt").write_text("".join(str(i % 10) for i in range(100000)))
        (stage / "manifest.txt").write_text(
            f"file\thello.txt\t{stage / 'hello.txt'}\n"
            f"file\tdir/digits.txt\t{stage / 'digits.txt'}\n"
            "owner\tdir/digits.txt\t1000\t100\t100640\n"
            "symlink\tdir/link\tdigits.txt\n"
            "link\tdir/hard.txt\thello.txt\n"
            "link\tother-hard.txt\thello.txt\n")
        subprocess.run([cli, "create", "--v3", str(sxfs3_disk), str(args.sxfs3_disk_mib * 2048)],
                       check=True, stdout=subprocess.DEVNULL)
        subprocess.run([cli, "apply", str(sxfs3_disk), str(stage / "manifest.txt")], check=True)
        shutil.rmtree(stage, ignore_errors=True)
        extra_disks = extra_disks + ((sxfs3_disk, "SXFS3D0"),)
    usb_stick: Path | None = None
    if args.usb_stick_mib > 0:
        if args.fat_image is None:
            raise SystemExit("--usb-stick-mib needs --fat-image")
        usb_stick = log_dir / f"{run_tag}.usb.img"
        hello = log_dir / f"{run_tag}.usb-hello.txt"
        usb_stick.unlink(missing_ok=True)
        hello.write_text("usb-hello\n")
        tool = str(args.fat_image.resolve())
        subprocess.run([tool, "create", str(usb_stick), str(args.usb_stick_mib)], check=True)
        subprocess.run([tool, "put", str(usb_stick), str(hello), "/hello.txt"], check=True)
    code, vars_copy = prepare_image(
        image_root=image_root,
        disk_image=machine_disk,
        ovmf_code=args.ovmf_code,
        ovmf_vars=args.ovmf_vars,
        vars_copy=vars_copy,
        debug_log=debug_log,
    )
    qemu_args = build_qemu_args(
        image_root=image_root,
        disk_image=machine_disk,
        code=code,
        vars_copy=vars_copy,
        debug_log=debug_log,
        accel=args.accel,
        smp=args.smp,
        virtio=args.virtio,
        gl=args.gl,
        headless=True,
        debug=False,
        monitor_path=monitor_path,
        serial_path=log_path,
        qmp_path=qmp_path if (args.qmp_driver or args.qmp_callback) else None,
        network=not args.no_network,
        usb_network=args.usb_network,
        usb_serial=args.usb_serial,
        rng=not args.no_rng,
        audio_device=args.audio_device,
        capture_fixture=args.capture_fixture,
        wav_path=wav_path,
        extra_disks=extra_disks,
        second_ahci=args.second_ahci,
        disk_bus=args.disk_bus,
        usb=args.usb,
        usb_stick=usb_stick,
        ps2=not args.no_ps2,
        usb_pointer=args.usb_pointer,
        usb_hub=args.usb_hub,
        usb_host=args.usb_host,
        iommu=args.iommu,
    )
    if args.scenario in TIMEZONE_SCENARIOS:
        qemu_args[qemu_args.index("-rtc") + 1] = "base=" + TIMEZONE_SCENARIOS[args.scenario][1]
    qemu_args[0] = qemu

    qemu_environment = os.environ.copy()
    if args.capture_fixture:
        from audio_capture_fixture import prepare_capture_fixture
        drivers = subprocess.run([qemu,"-audiodev","help"],capture_output=True,text=True,check=True)
        if "alsa" not in drivers.stdout.splitlines():
            raise SystemExit("capture-fixture requires QEMU with its ALSA audio backend and libasound")
        config = prepare_capture_fixture(log_dir,run_tag,wav_path or log_dir/f"{run_tag}.audio.wav",
                                         devices=3 if args.audio_device == "multi" else 1)
        qemu_environment["ALSA_CONFIG_PATH"] = str(config)

    command_path = log_dir / f"{run_tag}.qemu.log"
    command_path.write_text(
        "scenario=" + args.scenario + "\ncommand=" + args.command + "\n\n" + " ".join(qemu_args) + "\n",
        encoding="utf-8",
    )
    print(f"smoke: {args.scenario}: waiting for {args.success_token!r}", flush=True)
    if not quiet_output():
        print("qemu:", " ".join(qemu_args), flush=True)

    lock_path = run_disk.with_name(run_disk.name + ".lock")
    status = 1
    host_done = threading.Event()
    host_result: list[tuple[int, str]] = []
    host_thread: threading.Thread | None = None
    with lock_path.open("a+") as lock:
        fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
        # SAVANXP_QEMU_STDERR=PATH keeps what QEMU and its libraries print,
        # which is where virglrenderer reports a rejected command
        # (VREND_DEBUG=err). Silent by default.
        stderr_path = os.environ.get("SAVANXP_QEMU_STDERR")
        stderr_target = open(stderr_path, "wb") if stderr_path else subprocess.DEVNULL
        # The serial log is written to /dev/shm while QEMU runs and comes
        # back to log_path when it stops (run_qemu.stage_serial_log).
        staged_serial = stage_serial_log(log_path)
        process = subprocess.Popen(
            qemu_args,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=stderr_target,
            start_new_session=True,
            preexec_fn=_die_with_parent,
            env=qemu_environment,
        )
        def run_host_completion() -> None:
            nonlocal host_thread
            shots_dir = log_dir / f"{run_tag}-screenshots"
            try:
                if args.host_action == "visual":
                    # The visual scenario runs its own pixel assertions: if it
                    # scrolls and the area does not move, it raises Failure as
                    # a smoke failure rather than an opaque exception.
                    paths = run_shoot_scenario(
                        args.visual_scenario,
                        qmp_path,
                        shots_dir,
                        args.ready_wait,
                        # On the virtio machine the pointer is an ABSOLUTE
                        # tablet: scenarios move with _abs_move rather than
                        # pushing a relative mouse against a corner. Without
                        # this, relative axes land in the wrong window (matching
                        # tools/shoot.sh).
                        abs_pointer=args.virtio,
                        serial=log_path,
                    )
                    host_result.append((0, f"visual scenario {args.visual_scenario} passed "
                                           f"({len(paths)} screenshots)"))
                else:
                    paths = run_taskbar_actions(qmp_path, shots_dir, args.ready_wait, log_path)
                    host_result.append((0, f"host taskbar assertions passed ({len(paths)} screenshots)"))
            except Exception as exc:  # host driver errors are smoke failures
                host_result.append((1, f"host driver failed: {exc}"))
            finally:
                host_done.set()

        def handle_ready() -> None:
            nonlocal host_thread
            if args.completion == "host":
                host_thread = threading.Thread(
                    target=run_host_completion,
                    name=f"{args.scenario}-host",
                    daemon=True,
                )
                host_thread.start()
            elif args.qmp_callback:
                run_qmp_callback(
                    args.qmp_callback.resolve(), qmp_path, log_dir, run_tag,
                    args.usb_host, run_disk, max(60.0, args.timeout), tls_port,
                    sxfs3_disk, args.sxfs_cli.resolve(),
                )
            else:
                with QmpClient(qmp_path) as client:
                    if args.qmp_driver == "kbd":
                        send_kbd_smoke_actions(client)
                    elif args.qmp_driver == "pointer":
                        send_pointer_smoke_actions(client)
                    else:
                        raise QmpError(
                            f"unsupported QMP driver: {args.qmp_driver}"
                        )

        try:
            allow_panic = args.scenario.startswith("panic-")
            status, reason = monitor_smoke_process(
                process,
                log_path,
                args.timeout,
                args.success_token,
                args.failure_token,
                completion=args.completion,
                ready_token=args.ready_token,
                allow_panic=allow_panic,
                on_ready=handle_ready if args.ready_token else None,
                host_done=host_done,
                host_result=host_result,
            )
        finally:
            stop_process(process, monitor_path)
            if host_thread is not None and host_thread.is_alive():
                host_thread.join(timeout=2.0)
            finish_serial_log(log_path, staged_serial)

    if status == 0 and args.scenario == "linux-xeyes":
        from linux_xeyes_smoke import verify_image
        if not verify_image(run_disk, args.sxfs_cli.resolve()):
            status = 1
            reason = "Xeyes runtime disappeared after guest restart"
    if status == 0 and sxfs3_disk is not None:
        # What the guest left on the v3 disk, judged by the host's validator.
        checked = subprocess.run([str(args.sxfs_cli.resolve()), "check", str(sxfs3_disk)],
                                 text=True, capture_output=True, check=False)
        print(checked.stdout.strip(), flush=True)
        if checked.returncode != 0:
            status = 1
            reason = f"sxfs-cli check refused the v3 disk: {checked.stderr.strip()}"
    if sxfs3_disk is not None and status == 0:
        sxfs3_disk.unlink(missing_ok=True)
    run_disk.unlink(missing_ok=True)
    blank_disk.unlink(missing_ok=True)
    if usb_stick is not None:
        usb_stick.unlink(missing_ok=True)
    lock_path.unlink(missing_ok=True)
    checked_wav = (wav_path.with_name(wav_path.stem+"2"+wav_path.suffix)
                   if wav_path is not None and args.wav_check == "preferences" else wav_path)
    if status == 0 and checked_wav is not None:
        if not checked_wav.is_file() or checked_wav.stat().st_size == 0:
            status = 1
            reason = f"WAV output missing or empty: {checked_wav}"
    if status == 0 and args.wav_check:
        try:
            metrics = (verify_preferences(checked_wav) if args.wav_check == "preferences" else
                                verify_duplex(wav_path) if args.wav_check == "duplex" else
                                verify_recording(wav_path) if args.wav_check == "recording" else
                                verify_tone(wav_path, quiet=args.wav_check == "tone-quiet"))
            print(f"audio PCM: {metrics}", flush=True)
            if args.audio_device == "multi" and args.wav_check == "duplex":
                for suffix in ("2","3"):
                    path = wav_path.with_name(wav_path.stem+suffix+wav_path.suffix)
                    print(f"audio PCM device {suffix}: {verify_duplex(path)}",flush=True)
        except (OSError, ValueError) as exc:
            status = 1
            reason = f"recorded PCM assertion failed: {exc}"
    print(f"smoke: {args.scenario}: {reason}", flush=True)
    # A passing run's serial tail is only noise in quiet mode; a failing one
    # always shows it.
    excerpt = tail(log_path, plain=quiet_output()) if status != 0 or not quiet_output() else ""
    if excerpt:
        print("--- serial tail ---", flush=True)
        print(excerpt, flush=True)
    print(f"smoke: logs: {log_path}", flush=True)
    return status


if __name__ == "__main__":
    raise SystemExit(main())
