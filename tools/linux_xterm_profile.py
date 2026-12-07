#!/usr/bin/env python3
"""Stage or verify the pinned xterm test runtime on an existing SxFS image."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tarfile
import tempfile

REPO = Path(__file__).resolve().parent.parent
MANIFEST = REPO / "subsystems/linux/profile/xterm-runtime.json"
GUEST = Path("system/linux")


def files():
    return json.loads(MANIFEST.read_text())["files"]


def matches(path: Path, entry: dict) -> bool:
    return path.is_file() and hashlib.sha256(path.read_bytes()).hexdigest() == entry["sha256"]


def verify_image(image: Path, cli: Path) -> bool:
    with tempfile.TemporaryDirectory(prefix="sslx-xterm-verify-") as directory:
        root = Path(directory)
        owners = root / "owners.tsv"
        subprocess.run([str(cli), "extract", str(image), str(root), str(owners)], check=True,
                       stdout=subprocess.DEVNULL)
        if not (root / GUEST / "usr/bin/xterm").exists():
            return False
        modes = {}
        for line in owners.read_text().splitlines():
            parts = line.split("\t")
            if len(parts) == 5 and parts[0] == "owner":
                modes[parts[1]] = int(parts[4], 8) & 0o777
        for entry in files():
            name = GUEST / entry["path"]
            if not matches(root / name, entry) or modes.get(name.as_posix()) != entry["mode"]:
                raise ValueError(f"linux-xterm: installed test runtime mismatch: /{name}")
        for path in ("tmp", "work"):
            if not (root / GUEST / path).is_dir():
                raise ValueError(f"linux-xterm: installed test runtime is missing /{path}")
    print("linux-xterm: pinned test runtime and file modes PASS", flush=True)
    return True


def prepare_root(root: Path, archives: list[Path]) -> None:
    """Copy only the pinned regular files; don't install or execute APKs."""
    wanted = {entry["source"]: entry for entry in files()}
    with tempfile.TemporaryDirectory(prefix="sslx-xterm-files-") as directory:
        stage = Path(directory)
        for archive in archives:
            with tarfile.open(archive, mode="r:gz") as package:
                for member in package:
                    name = PurePosixPath(member.name).as_posix()
                    if name not in wanted or not member.isfile():
                        continue
                    entry = wanted[name]
                    destination = stage / name
                    destination.parent.mkdir(parents=True, exist_ok=True)
                    with package.extractfile(member) as source, destination.open("wb") as target:
                        shutil.copyfileobj(source, target)
                    if not matches(destination, entry):
                        raise ValueError(f"linux-xterm: unpinned file in {archive.name}: {name}")
                    destination.chmod(entry["mode"])
                    del wanted[name]
        if wanted:
            raise ValueError(f"linux-xterm: missing files: {', '.join(sorted(wanted))}")
        shutil.copytree(stage, root, dirs_exist_ok=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True, help="pinned Alpine root with xterm and BusyBox")
    parser.add_argument("--archives", nargs="+", type=Path, help="prepare the root from already verified archives")
    parser.add_argument("--image", type=Path, default=REPO / "build/disk.img")
    parser.add_argument("--cli", type=Path, default=REPO / "build/tools/sxfs-cli")
    args = parser.parse_args()
    if args.archives:
        prepare_root(args.root, args.archives)
        return 0
    if not args.image.is_file():
        parser.error("build an existing SxFS image first")
    with tempfile.TemporaryDirectory(prefix="sslx-xterm-stage-") as directory:
        stage = Path(directory)
        for path in ("tmp", "work"):
            (stage / GUEST / path).mkdir(parents=True)
        for entry in files():
            source = args.root / entry["source"]
            if not matches(source, entry):
                parser.error(f"missing or unpinned Alpine runtime file: {source}")
            target = stage / GUEST / entry["path"]
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, target)
            target.chmod(entry["mode"])
        subprocess.run([sys.executable, str(REPO / "tools/sxfs_sync.py"),
                        "--image", str(args.image), "--cli", str(args.cli),
                        "--source", str(stage)], check=True)
    if not verify_image(args.image, args.cli):
        raise ValueError("linux-xterm: runtime did not stage")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
