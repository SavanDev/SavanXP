#!/usr/bin/env python3
"""Link BusyBox's applets by name in a staged Linux guest tree.

BusyBox picks the applet from argv[0], so a relative symbolic link per applet
(/bin/ls -> busybox) is what lets a guest run `ls` without the `busybox`
prefix. The stage is then installed with tools/sxfs_sync.py, which never
replaces a real file of the image with one of these links.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path, PurePosixPath

APPLETS = Path(__file__).resolve().parent.parent / "subsystems/linux/profile/busybox-applets.txt"


def applets() -> list[str]:
    return [line for line in APPLETS.read_text().splitlines() if line and not line.startswith("#")]


def link_applets(guest: Path, target: str) -> None:
    """guest: the staged tree's root; target: the BusyBox in it, e.g. bin/busybox."""
    for applet in applets():
        link = guest / applet
        if applet == target or (link.exists() and not link.is_symlink()):
            continue
        link.parent.mkdir(parents=True, exist_ok=True)
        relative = os.path.relpath(target, PurePosixPath(applet).parent)
        if link.is_symlink():
            if os.readlink(link) == relative:
                continue
            link.unlink()
        link.symlink_to(relative)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True, help="the staged guest tree")
    parser.add_argument("--target", required=True, help="the BusyBox binary, relative to the root")
    args = parser.parse_args()
    link_applets(args.root, args.target)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
