#!/usr/bin/env python3
"""Stage or verify the pinned xterm and optional HTTPS, Python or yt-dlp test runtime on an SxFS image.

A manifest lists single files, each pinned by SHA-256, and trees: every
regular file under one prefix of the named archives, pinned together by one
digest over their sorted relative paths, hashes and modes (tree_digest). A
tree inside another (yt-dlp's package in Python's library) is left out of
the outer one's digest.
"""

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

from linux_applets import link_applets

REPO = Path(__file__).resolve().parent.parent
MANIFEST = REPO / "subsystems/linux/profile/xterm-runtime.json"
HTTPS_MANIFEST = MANIFEST.with_name("wget-https-runtime.json")
PYTHON_MANIFEST = MANIFEST.with_name("python-runtime.json")
YTDLP_MANIFEST = MANIFEST.with_name("ytdlp-runtime.json")
GUEST = Path("system/linux")


def manifests(https: bool = False, python: bool = False, ytdlp: bool = False) -> list[dict]:
    # yt-dlp runs on the Python runtime, which it therefore brings along.
    chosen = ([MANIFEST] + ([HTTPS_MANIFEST] if https else []) + ([PYTHON_MANIFEST] if python or ytdlp else [])
              + ([YTDLP_MANIFEST] if ytdlp else []))
    return [json.loads(path.read_text()) for path in chosen]


def files(https: bool = False, python: bool = False, ytdlp: bool = False):
    entries = []
    seen = set()
    for manifest in manifests(https, python, ytdlp):
        for entry in manifest["files"]:
            # The Python manifest repeats the OpenSSL libraries Wget pins.
            if entry["path"] not in seen:
                seen.add(entry["path"])
                entries.append(entry)
    return entries


def trees(https: bool = False, python: bool = False, ytdlp: bool = False):
    return [tree for manifest in manifests(https, python, ytdlp) for tree in manifest.get("trees", [])]


def inner_trees(tree: dict) -> tuple[str, ...]:
    """The trees of every manifest inside `tree`, relative to it: its digest
    leaves them out, so the Python library checks the same with or without
    yt-dlp installed in it."""
    prefix = tree["path"] + "/"
    return tuple(other["path"][len(prefix):] for other in trees(True, True, True)
                 if other["path"].startswith(prefix))


def tree_digest(rows: dict[str, tuple[str, int]]) -> str:
    """rows: relative path -> (SHA-256, permission bits)."""
    text = "".join(f"{name}\t{sha}\t{mode:o}\n" for name, (sha, mode) in sorted(rows.items()))
    return hashlib.sha256(text.encode()).hexdigest()


def directory_rows(directory: Path, modes: dict[str, int] | None = None, guest: Path | None = None,
                   skip: tuple[str, ...] = ()):
    rows = {}
    for path in directory.rglob("*"):
        if path.is_file():
            name = path.relative_to(directory).as_posix()
            if any(name.startswith(inner + "/") for inner in skip):
                continue
            mode = path.stat().st_mode & 0o777
            if modes is not None:
                mode = modes.get((guest / name).as_posix(), -1)
            rows[name] = (hashlib.sha256(path.read_bytes()).hexdigest(), mode)
    return rows


def matches(path: Path, entry: dict) -> bool:
    return path.is_file() and hashlib.sha256(path.read_bytes()).hexdigest() == entry["sha256"]


def verify_image(image: Path, cli: Path, https: bool = False, python: bool = False, ytdlp: bool = False) -> bool:
    with tempfile.TemporaryDirectory(prefix="sslx-xterm-verify-") as directory:
        root = Path(directory)
        owners = root / "owners.tsv"
        subprocess.run([str(cli), "extract", str(image), str(root), str(owners)], check=True,
                       stdout=subprocess.DEVNULL)
        if not (root / GUEST / "usr/bin/xterm").exists():
            return False
        wget = root / GUEST / "usr/bin/wget"  # BusyBox's applet link is not GNU Wget
        if https and (wget.is_symlink() or not wget.exists()):
            return False
        if (python or ytdlp) and not (root / GUEST / "usr/bin/python3").exists():
            return False
        if ytdlp and not (root / GUEST / "usr/bin/yt-dlp").exists():
            return False
        modes = {}
        for line in owners.read_text().splitlines():
            parts = line.split("\t")
            if len(parts) == 5 and parts[0] == "owner":
                modes[parts[1]] = int(parts[4], 8) & 0o777
        for entry in files(https, python, ytdlp):
            name = GUEST / entry["path"]
            if not matches(root / name, entry) or modes.get(name.as_posix()) != entry["mode"]:
                raise ValueError(f"linux-xterm: installed test runtime mismatch: /{name}")
        tree_list = trees(https, python, ytdlp)
        for tree in tree_list:
            guest = GUEST / tree["path"]
            rows = directory_rows(root / guest, modes, guest, inner_trees(tree))
            if len(rows) != tree["files"] or tree_digest(rows) != tree["sha256"]:
                raise ValueError(f"linux-xterm: installed test runtime mismatch: /{guest}")
        for path in ("tmp", "work"):
            if not (root / GUEST / path).is_dir():
                raise ValueError(f"linux-xterm: installed test runtime is missing /{path}")
    label = ("linux-xterm" + (" + wget" if https else "") + (" + python" if python or ytdlp else "")
             + (" + yt-dlp" if ytdlp else ""))
    print(f"{label}: pinned test runtime and file modes PASS", flush=True)
    return True


def prepare_root(root: Path, archives: list[Path], https: bool = False, python: bool = False,
                 ytdlp: bool = False) -> None:
    """Copy only the pinned regular files; don't install or execute APKs."""
    wanted = {}
    for entry in files(https, python, ytdlp):
        wanted.setdefault(entry["source"], []).append(entry)
    tree_list = trees(https, python, ytdlp)
    with tempfile.TemporaryDirectory(prefix="sslx-xterm-files-") as directory:
        stage = Path(directory)
        for archive in archives:
            with tarfile.open(archive, mode="r:gz") as package:
                for member in package:
                    name = PurePosixPath(member.name).as_posix()
                    if not member.isfile():
                        continue
                    in_tree = any(archive.name in tree["archives"] and name.startswith(tree["source"] + "/")
                                  for tree in tree_list)
                    entries = [entry for entry in wanted.get(name, [])
                               if entry.get("archive", archive.name) == archive.name]
                    if not in_tree and not entries:
                        continue
                    destination = stage / name
                    destination.parent.mkdir(parents=True, exist_ok=True)
                    with package.extractfile(member) as source, destination.open("wb") as target:
                        shutil.copyfileobj(source, target)
                    destination.chmod(member.mode & 0o777)
                    for entry in entries:
                        if not matches(destination, entry):
                            raise ValueError(f"linux-xterm: unpinned file in {archive.name}: {name}")
                        wanted[name].remove(entry)
                        if not wanted[name]:
                            del wanted[name]
        if wanted:
            raise ValueError(f"linux-xterm: missing files: {', '.join(sorted(wanted))}")
        for tree in tree_list:
            rows = directory_rows(stage / tree["source"], skip=inner_trees(tree))
            if len(rows) != tree["files"] or tree_digest(rows) != tree["sha256"]:
                raise ValueError(f"linux-xterm: unpinned tree: {tree['source']}")
        shutil.copytree(stage, root, dirs_exist_ok=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True, help="pinned Alpine root with xterm and BusyBox")
    parser.add_argument("--https", action="store_true", help="include pinned GNU Wget and its extra libraries")
    parser.add_argument("--python", action="store_true", help="include pinned Python 3.14 and its standard library")
    parser.add_argument("--ytdlp", action="store_true", help="include pinned yt-dlp, and the Python it runs on")
    parser.add_argument("--archives", nargs="+", type=Path, help="prepare the root from already verified archives")
    parser.add_argument("--image", type=Path, default=REPO / "build/disk.img")
    parser.add_argument("--cli", type=Path, default=REPO / "build/tools/sxfs-cli")
    args = parser.parse_args()
    if args.archives:
        prepare_root(args.root, args.archives, args.https, args.python, args.ytdlp)
        return 0
    if not args.image.is_file():
        parser.error("build an existing SxFS image first")
    with tempfile.TemporaryDirectory(prefix="sslx-xterm-stage-") as directory:
        stage = Path(directory)
        for path in ("tmp", "work"):
            (stage / GUEST / path).mkdir(parents=True)
        for entry in files(args.https, args.python, args.ytdlp):
            source = args.root / entry["source"]
            if not matches(source, entry):
                parser.error(f"missing or unpinned Alpine runtime file: {source}")
            target = stage / GUEST / entry["path"]
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, target)
            target.chmod(entry["mode"])
        tree_list = trees(args.https, args.python, args.ytdlp)
        for tree in tree_list:
            source = args.root / tree["source"]
            rows = directory_rows(source, skip=inner_trees(tree)) if source.is_dir() else {}
            if len(rows) != tree["files"] or tree_digest(rows) != tree["sha256"]:
                parser.error(f"missing or unpinned Alpine runtime tree: {source}")
            shutil.copytree(source, stage / GUEST / tree["path"], dirs_exist_ok=True)
        link_applets(stage / GUEST, "bin/busybox")
        subprocess.run([sys.executable, str(REPO / "tools/sxfs_sync.py"),
                        "--image", str(args.image), "--cli", str(args.cli),
                        "--source", str(stage)], check=True)
    if not verify_image(args.image, args.cli, https=args.https, python=args.python, ytdlp=args.ytdlp):
        raise ValueError("linux-xterm: runtime did not stage")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
