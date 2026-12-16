#!/usr/bin/env python3
"""Stage the persistent volume for the ISO at the size a LiveCD should carry.

The ISO and the development machine deliberately have different volumes. The
development image is the full-size one, because there is no reason for it to be
small. The ISO carries a smaller volume on purpose: it is a bootable demo, it has
to fit on optical media, and it is loaded into RAM as a Limine module, so every
byte of it is also a byte of guest memory.

The ISO tree therefore gets its own rebuilt copy rather than the development
image. Two things follow from that, and both used to be wrong:

- A grown development image has a sparse tail that is reserved room. Copied
  into the ISO it becomes real zero bytes: a 64 MiB volume in a 512 MiB file
  turned a 98 MB ISO into a 541 MB one.
- A volume of a different size is not the same volume. Shrinking a filesystem
  means rebuilding it, so this extracts, recreates at the requested size, and
  applies, which is exactly what a compaction does.

Each --exclude names a path in the volume that the LiveCD leaves out, with all
it holds. The build passes SAVANXP_ISO_EXCLUDE: game data a user unpacks from
a copy they own (Half-Life's valve directory for the Xash3D port) is not ours to
put on a medium that may be handed on, and it is larger than the whole volume.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

SECTOR_SIZE = 512


def run(command: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(command, text=True, capture_output=True, check=False)


def fail(detail: str) -> None:
    raise SystemExit(f"iso-volume: {detail}")


def total_sectors(cli: Path, image: Path) -> int:
    result = run([str(cli), "info", str(image)])
    if result.returncode != 0:
        fail(f"sxfs-cli info failed: {(result.stderr or result.stdout).strip()}")
    for line in reversed(result.stdout.splitlines()):
        try:
            sectors = int(line.strip())
        except ValueError:
            continue
        if sectors > 0:
            return sectors
    fail("sxfs-cli info did not report a sector count")


def copy_preserving_holes(source: Path, destination: Path) -> None:
    """Same extent walk as tools/sxfs_sync.py, so the copy stays cheap."""
    size = source.stat().st_size
    with source.open("rb") as reader, destination.open("wb") as writer:
        offset = 0
        while offset < size:
            try:
                reader.seek(offset, os.SEEK_DATA)
            except OSError:
                break
            data_start = reader.tell()
            try:
                reader.seek(data_start, os.SEEK_HOLE)
            except OSError:
                break
            data_end = min(reader.tell(), size)
            reader.seek(data_start)
            # Mismo offset en el destino: sin esto los datos se escriben en
            # secuencia y la copia se corrompe con cualquier hueco intermedio.
            writer.seek(data_start)
            remaining = data_end - data_start
            while remaining > 0:
                chunk = reader.read(min(remaining, 1 << 20))
                if not chunk:
                    break
                writer.write(chunk)
                remaining -= len(chunk)
            offset = data_end
        writer.truncate(size)
        writer.flush()
        os.fsync(writer.fileno())


def build_manifest(root: Path, ownership: Path) -> Path:
    """Recreate contents first, then restore the recorded owners and modes."""
    entries = []
    for path in sorted(root.rglob("*"), key=lambda item: (len(item.parts), item.as_posix())):
        relative = path.relative_to(root).as_posix()
        if path.is_dir():
            entries.append(f"mkdir\t{relative}")
        else:
            entries.append(f"file\t{relative}\t{path}")
    manifest = root.parent / "iso-volume.manifest"
    manifest.write_text("\n".join(entries) + "\n" + ownership.read_text(encoding="utf-8"), encoding="utf-8")
    return manifest


def tree_size(path: Path) -> int:
    if path.is_file():
        return path.stat().st_size
    return sum(item.stat().st_size for item in path.rglob("*") if item.is_file())


def leave_out(root: Path, ownership: Path, excluded: list[str]) -> None:
    """Drop each excluded subtree and the ownership lines that point into it."""
    for relative in excluded:
        target = root / relative
        if not target.exists():
            continue
        size = tree_size(target)
        if target.is_dir():
            shutil.rmtree(target)
        else:
            target.unlink()
        print(f"iso-volume: left out /{relative} ({size / (1 << 20):.1f} MiB)", flush=True)
    kept = []
    for line in ownership.read_text(encoding="utf-8").splitlines():
        fields = line.split("\t")
        path = fields[1] if len(fields) > 1 else ""
        if any(path == item or path.startswith(item + "/") for item in excluded):
            continue
        kept.append(line)
    ownership.write_text("".join(item + "\n" for item in kept), encoding="utf-8")


def largest_trees(root: Path, count: int = 6) -> str:
    """The biggest directories two levels down, to say what did not fit."""
    sizes = []
    for first in root.iterdir():
        children = list(first.iterdir()) if first.is_dir() else []
        for item in children or [first]:
            sizes.append((tree_size(item), item.relative_to(root).as_posix()))
    sizes.sort(reverse=True)
    return ", ".join(f"/{name} {size / (1 << 20):.0f} MiB" for size, name in sizes[:count])


def is_v3(image: Path) -> bool:
    """The superblock magic v2 shares, then version 3."""
    with image.open("rb") as handle:
        head = handle.read(12)
    return len(head) == 12 and head[:8] == b"SXFS\0\0\0\0" and int.from_bytes(head[8:12], "little") == 3


def stage(cli: Path, image: Path, output: Path, sectors: int, excluded: list[str]) -> None:
    source_sectors = total_sectors(cli, image)
    if source_sectors == sectors and not excluded:
        # Same size: a sparse copy is enough, and it is the cheap path.
        copy_preserving_holes(image, output)
        print(f"iso-volume: copied {sectors} sectors as-is", flush=True)
        return

    if source_sectors < sectors:
        fail(
            f"the development image is {source_sectors} sectors and the ISO asks for "
            f"{sectors}; growing a volume is a separate operation, not a copy"
        )

    with tempfile.TemporaryDirectory(prefix="savanxp-iso-volume.") as temporary:
        workspace = Path(temporary)
        extract = workspace / "extract"
        ownership = workspace / "ownership.manifest"
        rebuilt = workspace / "rebuilt.img"
        result = run([str(cli), "extract", str(image), str(extract), str(ownership)])
        if result.returncode != 0:
            fail(f"extract failed: {(result.stderr or result.stdout).strip()}")
        leave_out(extract, ownership, excluded)
        manifest = build_manifest(extract, ownership)
        # The LiveCD volume has the development image's format: v3 when the
        # image was created or migrated as v3, v2 for one still on v2.
        fmt = ["--v3"] if is_v3(image) else []
        result = run([str(cli), "create", *fmt, str(rebuilt), str(sectors)])
        if result.returncode != 0:
            fail(f"create at {sectors} sectors failed: {(result.stderr or result.stdout).strip()}")
        result = run([str(cli), "apply", str(rebuilt), str(manifest)])
        if result.returncode != 0:
            fail(
                f"the volume does not fit in {sectors} sectors: "
                f"{(result.stderr or result.stdout).strip()}; "
                f"{tree_size(extract) / (1 << 20):.0f} MiB of files, the largest "
                f"{largest_trees(extract)}. Leave one out with SAVANXP_ISO_EXCLUDE, "
                f"or build the ISO from a clean output root (docs/build/RELEASING.md)"
            )
        # sxfs-cli create already leaves the image sparse; copy across so the
        # move into the tree stays a plain file operation.
        copy_preserving_holes(rebuilt, output)

    print(
        f"iso-volume: rebuilt a {source_sectors}-sector volume as {sectors} sectors",
        flush=True,
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument(
        "--sectors",
        type=int,
        default=524288,
        help="Sector count of the LiveCD volume (default 524288 = 256 MiB).",
    )
    parser.add_argument(
        "--exclude",
        action="append",
        default=[],
        help="A path in the volume the LiveCD leaves out, with everything under it (repeatable).",
    )
    args = parser.parse_args()

    image = args.image.resolve()
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    if args.sectors <= 0:
        fail("--sectors must be positive")
    excluded = []
    for item in args.exclude:
        relative = item.strip("/")
        if not relative or any(part in ("", ".", "..") for part in relative.split("/")):
            fail(f"--exclude {item!r} is not a path inside the volume")
        excluded.append(relative)
    stage(args.cli.resolve(), image, output, args.sectors, excluded)

    expected = args.sectors * SECTOR_SIZE
    actual = output.stat().st_size
    if actual != expected:
        output.unlink(missing_ok=True)
        fail(f"staged {actual} bytes, expected {expected}")

    check = run([str(args.cli), "check", str(output)])
    if check.returncode != 0:
        detail = (check.stderr or check.stdout).strip()
        output.unlink(missing_ok=True)
        fail(f"the staged volume did not validate: {detail}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
