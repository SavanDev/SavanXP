#!/usr/bin/env python3
"""sxfs-cli on SxFS v3 images (libsxfs3/sxfs3_cli.c).

Builds a v3 image from a manifest, reads it back with extract, rebuilds a
second image from the extracted tree and its owner lines, and checks that
both give the same tree; then rm, rm -f, a full volume (exit 3), a damaged
directory block (check refuses it), and that a v2 image still takes the v2
path. Every image is also read by tests/host/sxfs3_reader.py, which was
written from the format page alone.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import subprocess
import sys
import tempfile
from pathlib import Path

BLOCK = 4096


def run(command: list[str], expect: int = 0) -> subprocess.CompletedProcess[str]:
    result = subprocess.run([str(c) for c in command], text=True, capture_output=True, check=False)
    if result.returncode != expect:
        raise RuntimeError(
            f"expected exit {expect}, got {result.returncode}: {' '.join(map(str, command))}\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
        )
    return result


def tree_of(root: Path) -> dict[str, str]:
    """Every path under `root` with what it is: a digest, a link target, or 'dir'."""
    out: dict[str, str] = {}
    for dirpath, dirnames, filenames in os.walk(root):
        for name in dirnames + filenames:
            path = Path(dirpath) / name
            key = str(path.relative_to(root))
            if path.is_symlink():
                out[key] = "link:" + os.readlink(path)
            elif path.is_dir():
                out[key] = "dir"
            else:
                out[key] = hashlib.sha256(path.read_bytes()).hexdigest()
    return out


def reader_ok(reader: Path, image: Path) -> list[str]:
    result = run([sys.executable, reader, image])
    lines = result.stdout.splitlines()
    if not lines or lines[0] != "verdict ok":
        raise RuntimeError(f"the Python reader does not accept {image}:\n{result.stdout}")
    return lines


def tree_lines(report: list[str]) -> list[str]:
    """The reader's tree lines without inode numbers, generations and times,
    which differ between two images of the same tree."""
    out = []
    for line in report[report.index("tree") + 1:]:
        fields = line.split(" ")
        # path type mode uid gid size links ino generation mtime crc
        out.append(" ".join(fields[:6] + fields[-1:]))
    return out


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--reader", required=True, type=Path)
    args = parser.parse_args()
    cli = args.cli.resolve()

    with tempfile.TemporaryDirectory(prefix="sxfs-cli-v3-") as scratch:
        root = Path(scratch)
        src = root / "src"
        (src / "bin").mkdir(parents=True)
        (src / "bin" / "big").write_bytes(os.urandom(3 * 1024 * 1024 + 17))
        (src / "bin" / "tiny").write_bytes(b"tiny\n")
        (src / "empty").write_bytes(b"")
        long_name = "n" * 255
        (src / long_name).write_bytes(b"long name\n")
        os.utime(src / "bin" / "tiny", (1700000000, 1700000000))

        manifest = root / "manifest.txt"
        manifest.write_text(
            "mkdir\tgames/doom\n"
            f"file\tbin/big\t{src / 'bin' / 'big'}\n"
            f"file\t/bin/tiny\t{src / 'bin' / 'tiny'}\n"
            f"file\tusers/user/empty\t{src / 'empty'}\n"
            f"file\t{long_name}\t{src / long_name}\n"
            "symlink\tbin/t\ttiny\n"
            "owner\tbin/tiny\t1000\t100\t100600\n"
            "owner\tgames\t0\t0\t41777\n"
        )
        image = root / "a.img"
        run([cli, "create", "--v3", image, 65536])
        run([cli, "create", "--v3", root / "bad.img", 1000], expect=2)
        if run([cli, "info", image]).stdout.strip() != "65536":
            raise RuntimeError("info does not give the size in sectors")
        run([cli, "apply", image, manifest])
        # A second apply replaces contents in place and changes nothing else.
        run([cli, "apply", image, manifest])
        check = run([cli, "check", image]).stdout
        if "valid SxFS v3 image" not in check:
            raise RuntimeError(f"check output: {check}")
        report_a = reader_ok(args.reader, image)

        out = root / "out"
        owners = root / "owners.txt"
        run([cli, "extract", image, out, owners])
        expected = {
            "bin": "dir",
            "bin/big": hashlib.sha256((src / "bin" / "big").read_bytes()).hexdigest(),
            "bin/tiny": hashlib.sha256(b"tiny\n").hexdigest(),
            "bin/t": "link:tiny",
            "games": "dir",
            "games/doom": "dir",
            "users": "dir",
            "users/user": "dir",
            "users/user/empty": hashlib.sha256(b"").hexdigest(),
            long_name: hashlib.sha256(b"long name\n").hexdigest(),
        }
        if tree_of(out) != expected:
            raise RuntimeError(f"extracted tree differs:\n{tree_of(out)}")
        if int((out / "bin" / "tiny").stat().st_mtime) != 1700000000:
            raise RuntimeError("the host mtime did not survive apply and extract")
        owner_lines = owners.read_text().splitlines()
        for wanted in ("owner\tbin/tiny\t1000\t100\t100600", "owner\tgames\t0\t0\t41777",
                       "owner\tusers/user\t1000\t100\t40700", "owner\tbin/big\t0\t0\t100755"):
            if wanted not in owner_lines:
                raise RuntimeError(f"missing owner line {wanted!r} in:\n{owners.read_text()}")

        # Rebuild from the extracted tree: the same tree, owners included.
        rebuild = root / "rebuild.txt"
        lines = []
        for path, kind in sorted(tree_of(out).items()):
            if kind == "dir":
                lines.append(f"mkdir\t{path}")
            elif kind.startswith("link:"):
                lines.append(f"symlink\t{path}\t{kind[5:]}")
            else:
                lines.append(f"file\t{path}\t{out / path}")
        rebuild.write_text("\n".join(lines) + "\n" + owners.read_text())
        image_b = root / "b.img"
        run([cli, "create", "--v3", image_b, 65536])
        run([cli, "apply", image_b, rebuild])
        report_b = reader_ok(args.reader, image_b)
        if tree_lines(report_a) != tree_lines(report_b):
            raise RuntimeError("the rebuilt image differs:\n" + "\n".join(tree_lines(report_b)))

        # rm: a file, a link, an empty directory; a full directory stays.
        run([cli, "rm", image, "bin/t", "/games/doom"])
        run([cli, "rm", image, "users"], expect=1)
        run([cli, "rm", image, "nope"], expect=1)
        run([cli, "rm", "-f", image, "nope", "bin/tiny"])
        run([cli, "check", image])
        names = [line.split(" ")[0] for line in reader_ok(args.reader, image)
                 if line.startswith("/") and " " in line]
        for gone in ("/bin/t", "/games/doom", "/bin/tiny"):
            if gone in names:
                raise RuntimeError(f"{gone} is still there after rm")
        if "/users/user/empty" not in names:
            raise RuntimeError("rm of a full directory removed something")
        run([cli, "recover", image])

        # symlink-if-free keeps a file it finds; a file takes a link's place
        # without writing through it.
        links = root / "links.img"
        run([cli, "create", "--v3", links, 65536])
        (root / "old").write_bytes(b"old\n")
        (root / "new").write_bytes(b"new\n")
        (root / "links.txt").write_text(
            f"file\tbin/real\t{root / 'old'}\nfile\tbin/box\t{root / 'old'}\n"
            "symlink-if-free\tbin/real\tbox\nsymlink-if-free\tbin/applet\tbox\n"
            "symlink-if-free\tbin/other\tbox\n")
        run([cli, "apply", links, root / "links.txt"])
        (root / "links2.txt").write_text(f"file\tbin/other\t{root / 'new'}\n")
        run([cli, "apply", links, root / "links2.txt"])
        linked = root / "linked"
        run([cli, "extract", links, linked])
        got = tree_of(linked)
        old = hashlib.sha256(b"old\n").hexdigest()
        wanted = {"bin/real": old, "bin/box": old, "bin/applet": "link:box",
                  "bin/other": hashlib.sha256(b"new\n").hexdigest()}
        if {key: got.get(key) for key in wanted} != wanted:
            raise RuntimeError(f"symlink-if-free or a file over a link:\n{got}")

        # A full volume: exit 3, and the image stays valid.
        full = root / "full.img"
        run([cli, "create", "--v3", full, 32768])
        filler = root / "filler"
        filler.write_bytes(os.urandom(20 * 1024 * 1024))
        (root / "fill.txt").write_text(f"file\tf\t{filler}\n")
        run([cli, "apply", full, root / "fill.txt"], expect=3)
        run([cli, "check", full])
        reader_ok(args.reader, full)

        # A damaged directory leaf: check refuses it and writes nothing.
        broken = root / "broken.img"
        data = bytearray(image_b.read_bytes())
        # The home copy: the journal holds older copies of the same leaf.
        leaf = next(at for at in range(BLOCK, len(data), BLOCK)
                    if data[at:at + 4] == b"SX3D" and int.from_bytes(data[at + 8:at + 16], "little") == at // BLOCK)
        data[leaf + 100] ^= 0xFF
        broken.write_bytes(data)
        before = broken.read_bytes()
        result = run([cli, "check", broken], expect=1)
        if "not a valid SxFS v3 image" not in result.stderr:
            raise RuntimeError(f"check on a damaged leaf said: {result.stderr}")
        if broken.read_bytes() != before:
            raise RuntimeError("check wrote to the image")

        # A v2 image still goes the v2 way.
        v2 = root / "v2.img"
        run([cli, "create", v2, 32768])
        if "valid SxFS image" not in run([cli, "check", v2]).stdout:
            raise RuntimeError("a v2 image did not take the v2 path")

    print("sxfs-cli v3: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
