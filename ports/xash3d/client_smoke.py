#!/usr/bin/env python3
"""Run the POSIX client and verify a Half-Life save round-trip in QEMU."""

from __future__ import annotations

import argparse
import contextlib
import fcntl
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import time
import zipfile

from dedicated_smoke import ROOT
from run_qemu import build_qemu_args, find_qemu, prepare_image
from run_smoke import make_smoke_copy, stop_process, tail
from shoot_session import Failure, Qmp, Session, _wav_signal, wait_for_marker

GAME_PATH = Path("users/user/games/xash3d")
TAG_CATEGORY = 0x0103
# The floor audio-ports-offline uses for audible PCM in QEMU's recording.
MIN_RMS = 0.001
SAVE_NAME = "savanxp_client"
ANSI = re.compile(r"\x1b\[[0-9;]*m")
# The launcher's arguments for each renderer. ref_gl draws with a software
# SxGL context, so the run does not depend on the host's GPU.
RENDERERS = {
    "soft": ("", ()),
    "gl": (" -ref gl -sxglsoft", (
        "Renderer /games/xash3d/ref_gl.so initialized",
        "GL_CheckExtension: OpenGL 1.1.0 - enabled",
        "Video: presented the first SxGL frame",
    )),
}


def run(command, **kwargs):
    subprocess.run(command, cwd=ROOT, check=True, **kwargs)


def require_marker(serial: Path, marker: str, timeout: float) -> None:
    if not wait_for_marker(serial, marker, timeout=timeout):
        raise RuntimeError(f"guest did not report {marker!r}")


def require_console_line(serial: Path, line: str, timeout: float) -> None:
    """Like require_marker, on the console without the engine's colour codes."""
    deadline = time.monotonic() + timeout
    while True:
        if line in ANSI.sub("", serial.read_text(errors="replace")):
            return
        if time.monotonic() >= deadline:
            raise RuntimeError(f"guest did not report {line!r}")
        time.sleep(0.2)


def power_off(session: Session, serial: Path) -> None:
    """Power the guest off with the power button, as a user would.

    power::shutdown() drains the writeback queue and syncs the volumes, so
    the save and its thumbnail are on the disk the test reads. Stopping QEMU
    outright loses whatever the queue still holds.
    """
    session.qmp.cmd("system_powerdown")
    deadline = time.monotonic() + 60
    while session.qmp.cmd("query-status")["status"] != "shutdown":
        if time.monotonic() >= deadline:
            raise RuntimeError("the guest did not power off")
        time.sleep(0.5)
    console = serial.read_text(errors="replace")
    for failure in ("power: a volume did not sync", "power: the writeback queue did not drain"):
        if failure in console:
            raise RuntimeError(f"the shutdown reported {failure!r}")


def elf_section(data: bytes, wanted: str) -> bytes | None:
    if data[:4] != b"\x7fELF" or data[4] != 2:
        raise RuntimeError("not an ELF64 file")
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    sections = [struct.unpack_from("<IIQQQQ", data, shoff + index * shentsize)
                for index in range(shnum)]
    names = sections[shstrndx]
    for name, _kind, _flags, _addr, offset, size in sections:
        start = names[4] + name
        if data[start:data.index(b"\0", start)].decode() == wanted:
            return data[offset:offset + size]
    return None


def menu_category(program: Path) -> str | None:
    """The CATEGORY record that lists a program in All Programs (SXE_FORMAT.md)."""
    blob = elf_section(program.read_bytes(), ".sxmeta")
    if blob is None or blob[:4] != b"SXME":
        raise RuntimeError(f"{program.name} carries no .sxmeta")
    header_bytes, _blob_bytes, count = struct.unpack_from("<HII", blob, 6)
    offset = header_bytes
    for _ in range(count):
        tag, _flags, length = struct.unpack_from("<HHI", blob, offset)
        if tag == TAG_CATEGORY:
            return blob[offset + 8:offset + 8 + length].decode("utf-8")
        offset += 8 + ((length + 3) & ~3)
    return None


def drive_client(session: Session, serial: Path, timeout: float, renderer: str) -> None:
    arguments, markers = RENDERERS[renderer]
    session.run("/bin/xash3d-client-smoke" + arguments, wait=0)
    require_marker(serial, "client connected", timeout)
    for marker in markers:
        require_console_line(serial, marker, 1)
    require_marker(serial, "Audio: SavanXP output at", 1)
    require_marker(serial, "Spawn Server: c0a0", 1)
    time.sleep(4)
    session.shot("c0a0")
    session.qmp.tap("esc")
    time.sleep(2)
    session.shot("menu")
    session.qmp.tap("esc")
    session.qmp.tap("f6")
    require_marker(serial, f"Saving game to save/{SAVE_NAME}.sav", 60)
    session.qmp.tap("f7")
    require_marker(serial, f"Loading game from save/{SAVE_NAME}.sav", 60)
    require_marker(serial, "Restored server state for c0a0", 60)
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        lines = serial.read_text(errors="replace")
        restore = lines.rsplit(f"Loading game from save/{SAVE_NAME}.sav", 1)[-1]
        if "client connected" in restore:
            session.shot("c0a0-restored")
            print("xash3d-client: reconnected to c0a0 after loading the save", flush=True)
            return
        time.sleep(0.2)
    raise RuntimeError("client did not reconnect after loading the save")


class Guest:
    """A booted SavanXP with the client installed, as client_guest leaves it."""

    def __init__(self, session: Session, serial: Path, logs: Path, work: Path,
                 disk: Path, cli: Path, process: subprocess.Popen, monitor: Path):
        self.session = session
        self.serial = serial
        self.logs = logs
        self.work = work
        self._disk = disk
        self._cli = cli
        self._process = process
        self._monitor = monitor

    def extract(self) -> Path:
        """Power the guest off cleanly and extract its disk."""
        power_off(self.session, self.serial)
        stop_process(self._process, self._monitor)
        extracted = self.work / "extracted"
        run([self._cli, "extract", self._disk, extracted])
        return extracted


@contextlib.contextmanager
def client_guest(valve: Path, output: Path, name: str, userconfig: str, wav: Path | None = None):
    """Boot an isolated image with the client, the user's game data and
    `userconfig` as the profile's userconfig.cfg, and yield a Guest."""
    qemu = find_qemu()
    if not qemu:
        raise RuntimeError("qemu-system-x86_64 was not found")
    run(["./build.sh", "build"])
    cli = output / "tools/sxfs-cli"
    source_disk = output / "disk.img"
    logs = output / "smoke-logs" / f"{name}.{os.getpid()}"
    logs.mkdir(parents=True)
    serial = logs / "serial.log"

    with tempfile.TemporaryDirectory(prefix="sxclient-", dir="/tmp") as directory:
        work = Path(directory)
        disk = work / "disk.img"
        with source_disk.with_name("disk.img.lock").open("a+") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            make_smoke_copy(source_disk, disk, cli)
        stage = work / "stage"
        config = stage / GAME_PATH / "valve/userconfig.cfg"
        config.parent.mkdir(parents=True)
        config.write_text(userconfig, encoding="ascii")
        launcher = stage / "bin/xash3d-client-smoke"
        launcher.parent.mkdir()
        run(["./tools/build-user.sh", "--source", "ports/xash3d/overlay/client_smoke_launcher.c",
             "--name", launcher.name, "--no-install", "--output", launcher])
        run([sys.executable, "tools/sxfs_sync.py", "--target", disk, "--source", stage, "--cli", cli])
        env = dict(os.environ, SAVANXP_DISK_IMAGE=str(disk), SAVANXP_SXFS_CLI=str(cli))
        run(["./ports/xash3d/build.sh", "--valve", valve], env=env)
        run([sys.executable, "tools/smoke_profile.py", "--sxfs-cli", cli, disk])

        monitor = work / "monitor"
        qmp_socket = work / "qmp"
        debug = logs / "debug.log"
        image = output / "image"
        code, variables = prepare_image(image_root=image, disk_image=disk, ovmf_code=None,
                                        ovmf_vars=None, vars_copy=work / "vars.fd", debug_log=debug)
        virtio = os.environ.get("SAVANXP_VIRTIO") == "ON"
        audio = {"audio_device": "hda", "wav_path": wav} if wav else {}
        args = build_qemu_args(
            image_root=image, disk_image=disk, code=code, vars_copy=variables, debug_log=debug,
            headless=True, debug=False, accel=os.environ.get("SAVANXP_ACCEL", "tcg"),
            smp=int(os.environ.get("SAVANXP_SMP", "2")), virtio=virtio,
            monitor_path=monitor, qmp_path=qmp_socket, serial_path=serial, **audio,
        )
        args[0] = qemu
        with (logs / "qemu.log").open("w") as qemu_log:
            process = subprocess.Popen(args, stdout=qemu_log, stderr=qemu_log, start_new_session=True)
            try:
                print(f"{name}: console and screenshots in {logs}", flush=True)
                require_marker(serial, "sessiond: session started", 90)
                session = Session(Qmp(qmp_socket, abs_pointer=virtio), str(logs), str(serial))
                yield Guest(session, serial, logs, work, disk, cli, process, monitor)
            except (Failure, RuntimeError):
                print(tail(serial, 28), file=sys.stderr)
                raise
            finally:
                stop_process(process, monitor)


def test_client(valve: Path, output: Path, renderer: str) -> None:
    name = "xash3d-client" if renderer == "soft" else f"xash3d-client-{renderer}"
    bindings = f'bind "F6" "save {SAVE_NAME}"\nbind "F7" "load {SAVE_NAME}"\n'
    wav = output / "smoke-logs" / f"{name}.{os.getpid()}" / "client.wav"
    with client_guest(valve, output, name, bindings, wav=wav) as guest:
        drive_client(guest.session, guest.serial,
                     float(os.environ.get("SAVANXP_SMOKE_TIMEOUT", "120")), renderer)
        extracted = guest.extract()

        # The whole recording: c0a0 plays ambience and the tram announcer.
        level = _wav_signal(wav, seconds=3600.0)
        if level is None or level < MIN_RMS:
            raise RuntimeError(f"the client played no audible PCM: RMS {level}")
        print(f"xash3d-client: captured RMS {level:.4f}", flush=True)

        if menu_category(extracted / "bin/xash3d-client") != "Games":
            raise RuntimeError("xash3d-client is not listed under Games in All Programs")
        if menu_category(extracted / "bin/xash3d-dedicated") is not None:
            raise RuntimeError("xash3d-dedicated is listed in All Programs")
        if (extracted / GAME_PATH / "valve/userconfig.cfg").read_text(encoding="ascii") != bindings:
            raise RuntimeError("installing the game changed the existing user configuration")
        with zipfile.ZipFile(extracted / "games/xash3d/valve/extras.pk3") as extras:
            if "gfx/shell/min_n.tga" not in extras.namelist():
                raise RuntimeError("extras.pk3 lacks the main menu's buttons")
        save = extracted / GAME_PATH / "valve/save" / f"{SAVE_NAME}.sav"
        with save.open("rb") as file:
            if file.read(4) != b"JSAV":
                raise RuntimeError(f"invalid save header in {save.name}")
        with save.with_suffix(".bmp").open("rb") as file:
            if file.read(2) != b"BM":
                raise RuntimeError("invalid save thumbnail")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ref", choices=sorted(RENDERERS), default="soft")
    renderer = parser.parse_args().ref
    value = os.environ.get("SAVANXP_XASH3D_VALVE")
    if not value:
        print("xash3d-client: skipped (set SAVANXP_XASH3D_VALVE to your Half-Life valve directory)")
        return 77
    output = Path(os.environ.get("SAVANXP_OUTPUT_ROOT", ROOT / "build")).resolve()
    try:
        test_client(Path(value).resolve(), output, renderer)
    except (Failure, OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"XASH3D CLIENT FAIL: {error}", file=sys.stderr)
        return 1
    print("XASH3D CLIENT PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
