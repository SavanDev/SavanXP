#!/usr/bin/env python3
"""Move a SavanXP disk image from SxFS v2 to v3, explicitly, with a way back.

    migrate_disk.py --image build/disk.img --cli build/tools/sxfs-cli [--accept-findings]
    migrate_disk.py --image build/disk.img --cli build/tools/sxfs-cli --rollback

`sxfs-cli migrate` writes and verifies a v3 candidate next to the image
(IMAGE.v3-candidate) without touching the source. Only once it passed is the
image swapped: the v2 original stays as IMAGE.v2-backup (a hard link taken
before the swap, so at no moment is there no IMAGE), and the candidate takes
IMAGE's name in one rename. A cut before that rename leaves the v2 image in
place and a candidate to discard; a cut after it leaves the v3 image in
place and the backup. --rollback puts the backup back. The build never calls
this: `./build.sh build` keeps an existing image in the format it has
(docs/fs/SXFS_MIGRATION.md).
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path


def is_v3(image: Path) -> bool:
    with image.open("rb") as handle:
        head = handle.read(12)
    return len(head) == 12 and head[:8] == b"SXFS\0\0\0\0" and int.from_bytes(head[8:12], "little") == 3


def fsync_directory(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def migrate(image: Path, cli: Path, accept_findings: bool) -> int:
    candidate = image.with_name(image.name + ".v3-candidate")
    backup = image.with_name(image.name + ".v2-backup")
    if not image.is_file():
        print(f"migrate: no image at {image}", file=sys.stderr)
        return 1
    if is_v3(image):
        print(f"migrate: {image} is already SxFS v3; nothing to do")
        return 0
    if backup.exists():
        print(f"migrate: {backup} exists from an earlier migration; roll back or remove it first", file=sys.stderr)
        return 1
    candidate.unlink(missing_ok=True)
    command = [str(cli), "migrate"]
    if accept_findings:
        command.append("--accept-findings")
    command += [str(image), str(candidate)]
    if subprocess.run(command, check=False).returncode != 0:
        candidate.unlink(missing_ok=True)
        print(f"migrate: {image} was not changed", file=sys.stderr)
        return 1
    with candidate.open("rb") as handle:
        os.fsync(handle.fileno())
    # The original keeps a second name before the candidate takes the first:
    # whatever happens between the two steps, IMAGE names a whole image.
    os.link(image, backup)
    fsync_directory(image.parent)
    os.replace(candidate, image)
    fsync_directory(image.parent)
    print(f"migrate: {image} is now SxFS v3; the v2 original is {backup} "
          f"(--rollback restores it; delete it once the v3 image has proven itself)")
    return 0


def rollback(image: Path) -> int:
    backup = image.with_name(image.name + ".v2-backup")
    if not backup.is_file():
        print(f"migrate: no {backup} to roll back to", file=sys.stderr)
        return 1
    os.replace(backup, image)
    fsync_directory(image.parent)
    image.with_name(image.name + ".v3-candidate").unlink(missing_ok=True)
    print(f"migrate: {image} is the v2 original again")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--accept-findings", action="store_true",
                        help="migrate an image whose check reports blocks nothing claims")
    parser.add_argument("--rollback", action="store_true", help="put the v2 backup back")
    args = parser.parse_args()
    image = args.image.resolve()
    if args.rollback:
        return rollback(image)
    return migrate(image, args.cli.resolve(), args.accept_findings)


if __name__ == "__main__":
    sys.exit(main())
