#!/usr/bin/env python3
"""V3-C: migrating a disk image from SxFS v2 to v3 (docs/fs/SXFS_MIGRATION.md).

A v2 image shaped like the system's (an external program in /bin, a WAD under
/games, files under /system/linux and /system/win, a user's private file)
is migrated with tools/migrate_disk.py. The v3 image must hold every file
with its bytes, owner, permission bits and modification time; the v2
original must survive as the backup, byte for byte; rollback must restore
it. A migration that cannot finish leaves the image as it was, an image
with a pending journal is refused, and tools/sxfs_sync.py keeps whatever
format an existing image has (a build never upgrades one).
"""

from __future__ import annotations

import argparse
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def run(command: list, expect: int = 0) -> subprocess.CompletedProcess[str]:
    result = subprocess.run([str(c) for c in command], text=True, capture_output=True, check=False)
    if result.returncode != expect:
        raise RuntimeError(f"expected exit {expect}, got {result.returncode}: {' '.join(map(str, command))}\n"
                           f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
    return result


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def is_v3(image: Path) -> bool:
    head = image.read_bytes()[:12]
    return head[:8] == b"SXFS\0\0\0\0" and int.from_bytes(head[8:12], "little") == 3


def tree(root: Path) -> dict[str, tuple[str, int]]:
    """Every file under root: its digest and modification time."""
    out = {}
    for dirpath, _, filenames in os.walk(root):
        for name in filenames:
            path = Path(dirpath) / name
            out[str(path.relative_to(root))] = (digest(path), int(path.stat().st_mtime))
    return out


def owners(path: Path) -> set[str]:
    """extract's owner lines, without the type bits v2 and v3 spell alike."""
    return set(path.read_text().splitlines())


def sxfs_checksum(data: bytes) -> int:
    value = 2166136261
    for byte in data:
        value ^= byte
        value = (value * 16777619) & 0xFFFFFFFF
    return value


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--migrate", required=True, type=Path)
    parser.add_argument("--sync", required=True, type=Path)
    args = parser.parse_args()
    cli = args.cli.resolve()

    with tempfile.TemporaryDirectory(prefix="sxfs-migration-") as scratch:
        root = Path(scratch)
        src = root / "src"
        files = {
            "bin/doomgeneric": os.urandom(300_000),
            "games/doom/doom1.wad": os.urandom(2_000_000),
            "system/linux/bin/busybox.static": os.urandom(150_000),
            "system/win/drive_c/windows/system32/kernel32.dll": os.urandom(90_000),
            "users/user/notes.txt": b"private\n",
            "empty.txt": b"",
        }
        lines = []
        for index, (relative, data) in enumerate(sorted(files.items())):
            host = src / relative
            host.parent.mkdir(parents=True, exist_ok=True)
            host.write_bytes(data)
            os.utime(host, (1600000000 + index * 1000, 1600000000 + index * 1000))
            lines.append(f"file\t{relative}\t{host}")
        lines.append("mkdir\tgames/empty-folder")
        lines.append("owner\tbin/doomgeneric\t0\t0\t100755")
        lines.append("owner\tusers/user/notes.txt\t1000\t100\t100600")
        manifest = root / "manifest.txt"
        manifest.write_text("\n".join(lines) + "\n")

        image = root / "disk.img"
        run([cli, "create", image, 65536])
        run([cli, "apply", image, manifest])
        original = digest(image)
        v2_out = root / "v2-out"
        run([cli, "extract", image, v2_out, root / "v2.owners"])

        # Refusals first: the image must come out of each as it went in.
        broken = root / "pending.img"
        data = bytearray(image.read_bytes())
        sequence = struct.unpack_from("<I", data, 16)[0]
        header = bytearray(struct.pack("<8sIIII", b"SXJN\0\0\0\0", 0, sequence + 1, 1, 97))
        struct.pack_into("<I", header, 8, sxfs_checksum(header))
        data[2 * 512: 3 * 512] = header
        broken.write_bytes(data)
        before = digest(broken)
        run([sys.executable, args.migrate, "--image", broken, "--cli", cli], expect=1)
        if digest(broken) != before or (root / "pending.img.v2-backup").exists():
            raise RuntimeError("a refused migration changed the image")

        # A candidate that cannot be written: the migration stops, nothing moves.
        blocked = root / "disk.img.v3-candidate"
        blocked.mkdir()
        (blocked / "keep").write_text("x")
        run([sys.executable, args.migrate, "--image", image, "--cli", cli], expect=1)
        if digest(image) != original or (root / "disk.img.v2-backup").exists():
            raise RuntimeError("an interrupted migration changed the image")
        (blocked / "keep").unlink()
        blocked.rmdir()

        # The migration.
        run([sys.executable, args.migrate, "--image", image, "--cli", cli])
        backup = root / "disk.img.v2-backup"
        if not is_v3(image) or not backup.is_file() or digest(backup) != original:
            raise RuntimeError("after the migration: no v3 image, or the backup is not the original")
        if (root / "disk.img.v3-candidate").exists():
            raise RuntimeError("the candidate was left behind")
        run([cli, "check", image])
        v3_out = root / "v3-out"
        run([cli, "extract", image, v3_out, root / "v3.owners"])
        if tree(v2_out) != tree(v3_out):
            raise RuntimeError(f"the trees differ:\n{tree(v2_out)}\n{tree(v3_out)}")
        if not (v3_out / "games" / "empty-folder").is_dir():
            raise RuntimeError("an empty directory did not survive")
        if owners(root / "v2.owners") != owners(root / "v3.owners"):
            raise RuntimeError(f"owners differ:\n{owners(root / 'v2.owners') ^ owners(root / 'v3.owners')}")
        run([sys.executable, args.migrate, "--image", image, "--cli", cli])  # already v3: a no-op
        run([sys.executable, args.migrate, "--image", root / "other.img", "--cli", cli], expect=1)

        # A build sync keeps the v3 image v3 and what the build does not
        # supply (the external program, the WAD) in place.
        stage = root / "stage"
        (stage / "bin").mkdir(parents=True)
        (stage / "bin" / "smoke").write_bytes(b"\x7fELF" + os.urandom(1000))
        run([sys.executable, args.sync, "--image", image, "--source", stage, "--cli", cli, "--sectors", "65536"])
        synced = root / "synced"
        run([cli, "extract", image, synced])
        if not is_v3(image) or digest(synced / "bin" / "doomgeneric") != digest(src / "bin" / "doomgeneric") \
                or not (synced / "bin" / "smoke").is_file() or not (synced / "games" / "doom" / "doom1.wad").is_file():
            raise RuntimeError("a build sync lost an installed file or changed the format")

        # Rollback: the v2 original, byte for byte.
        run([sys.executable, args.migrate, "--image", image, "--cli", cli, "--rollback"])
        if digest(image) != original or backup.exists():
            raise RuntimeError("rollback did not restore the original")
        # And a build sync leaves a v2 image v2: no implicit upgrade.
        run([sys.executable, args.sync, "--image", image, "--source", stage, "--cli", cli, "--sectors", "65536"])
        if is_v3(image):
            raise RuntimeError("a build sync upgraded a v2 image")
        # A new image is v3.
        fresh = root / "fresh.img"
        run([sys.executable, args.sync, "--image", fresh, "--source", stage, "--cli", cli, "--sectors", "65536"])
        if not is_v3(fresh):
            raise RuntimeError("a new image was not v3")

    print("sxfs migration: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
