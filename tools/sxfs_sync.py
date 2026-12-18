#!/usr/bin/env python3
"""Create, update, and safely compact the persistent SavanXP SxFS image."""

from __future__ import annotations

import argparse
import errno
import fcntl
import os
import pwd
import shutil
import subprocess
import sys
import tempfile
from contextlib import ExitStack, contextmanager
from pathlib import Path

from block_device import claim, configured_sudo, device_identity, geometry, write_at
from progress import Progress

VOLUME_LIMIT = 1 << 30
TRANSFER_SIZE = 1 << 20
SXFS_MAGIC = b"SXFS\0\0\0\0"


def run(command: list[str]) -> int:
    print("+", " ".join(command), flush=True)
    return subprocess.run(command, check=False).returncode


def run_capture(command: list[str]) -> tuple[int, str]:
    print("+", " ".join(command), flush=True)
    result = subprocess.run(command, text=True, capture_output=True, check=False)
    if result.stdout:
        print(result.stdout, end="", flush=True)
    if result.stderr:
        print(result.stderr, end="", file=sys.stderr, flush=True)
    return result.returncode, result.stdout


def manifest_for(source: Path) -> tuple[str, set[str]]:
    """Build an sxfs-cli manifest and return the file paths it produces."""
    lines = ["mkdir\tbin", "mkdir\ttmp"]
    produced: set[str] = set()
    entries: list[tuple[str, Path]] = []
    for current, directories, files in os.walk(source):
        current_path = Path(current)
        directories.sort()
        files.sort()
        for name in directories + files:
            path = current_path / name
            relative = path.relative_to(source).as_posix()
            entries.append((relative, path))
    entries.sort(key=lambda item: item[0])

    for relative, path in entries:
        if path.is_symlink():
            # A link never costs the image a file it already has there.
            lines.append(f"symlink-if-free\t{relative}\t{os.readlink(path)}")
        elif path.is_dir():
            lines.append(f"mkdir\t{relative}")
        elif path.is_file():
            lines.append(f"file\t{relative}\t{path}")
            produced.add(relative)
            if path.parent == source / "system" and path.name.endswith(".sxe"):
                # Build-owned SUN images must also be executable on upgrades.
                lines.append(f"owner\t{relative}\t0\t0\t100755")
            elif relative.startswith("system/linux/") and path.stat().st_mode & 0o111:
                # Linux executables have no suffix to tell them by: the build
                # marks them executable on the host (docs/userland/LINUX.md).
                lines.append(f"owner\t{relative}\t0\t0\t100755")
        else:
            raise SystemExit(f"sxfs: unsupported filesystem entry: {path}")
    return "\n".join(lines) + "\n", produced


SXE_SUFFIX = ".sxe"

# Build-owned files that moved from the root into system/ (docs/fs/DISK_LAYOUT.md):
# new path -> old path. Installing the new one retires the old copy.
RELOCATED_FILES = {
    "system/mimeicon.ini": "mimeicon.ini",
    "system/samples/welcome.html": "welcome.html",
    "system/samples/about.html": "about.html",
    "system/samples/system.mp3": "system.mp3",
    "system/selftests/paint-test.png": "paint-test.png",
}
# The same for whole folders: new prefix -> old prefix, file by file, so a
# file the user added to the old folder is kept.
RELOCATED_FOLDERS = {
    "system/wallpapers/": "wallpapers/",
}
# Old folders taken out once the retired files leave them empty. One that still
# holds a file of the user's stays.
RETIRED_FOLDERS = ("wallpapers",)


def retired_counterparts(produced: set[str]) -> list[str]:
    """Return obsolete program names, retired cursor assets and moved files.

    A SUN program is named <name>.sxe on disk and a POSIX one has no extension
    (docs/userland/SXE_FORMAT.md, "SUN programs are named .sxe"). Both are the
    same program under one name, so installing one retires the other: bin/x.sxe
    retires bin/x and bin/x retires bin/x.sxe. Before the rule, installing over
    a name replaced it, and this keeps that. Without it, a program that changes
    subsystem, or a disk image from before the rename, would keep the old copy.
    The shell would still run that copy, and the launcher would list it a second
    time.

    Preinstalled SUN programs live directly under system/. Installing one
    retires its former bin/<name>.sxe and bin/<name> copies. Other files under
    system/ remain data; externally installed programs under bin/ are retained.
    """
    retired: set[str] = set()
    # The selectable catalog replaces the former flat, build-owned Wine pack.
    # Name each retired file; user-installed packs and preferences are retained.
    if "system/cursors/themes.list" in produced:
        retired.update(f"system/cursors/ocr_{name}.cur" for name in
                       ("normal", "wait", "ibeam", "sizeall", "sizewe", "sizens", "no", "hand", "sizenwse", "sizenesw"))
        retired.update(f"system/cursors/{name}" for name in ("AUTHORS", "LICENSE", "LICENSE-LGPL-2.1.txt"))
    # Half-Life's sounds were packed into one PAK while every image was v2; a
    # v3 install has them loose (ports/xash3d/assets.py), and the PAK would
    # be a second copy of each.
    if any(relative.startswith("games/xash3d/valve/sound/") for relative in produced):
        retired.add("games/xash3d/valve/savanxp-sounds.pak")
    for relative in produced:
        if relative in RELOCATED_FILES:
            retired.add(RELOCATED_FILES[relative])
        for new_prefix, old_prefix in RELOCATED_FOLDERS.items():
            if relative.startswith(new_prefix):
                retired.add(old_prefix + relative[len(new_prefix):])
        directory, _, name = relative.rpartition("/")
        if directory == "system" and name.endswith(SXE_SUFFIX):
            # Retire only the old names of the SUN programs being installed.
            retired.update((f"bin/{name}", f"bin/{name[:-len(SXE_SUFFIX)]}"))
            continue
        if directory != "bin" or not name:
            continue
        if name.endswith(SXE_SUFFIX):
            counterpart = relative[: -len(SXE_SUFFIX)]
        else:
            counterpart = relative + SXE_SUFFIX
        if counterpart in produced:
            raise SystemExit(f"sxfs: {relative} and {counterpart} are the same program under two names")
        retired.add(counterpart)
    return sorted(retired)


def retire_in_image(cli: Path, image: Path, retired: list[str]) -> int:
    if not retired:
        return 0
    return run([str(cli), "rm", "-f", str(image), *retired])


def retire_empty_folders(cli: Path, image: Path) -> None:
    """Remove each RETIRED_FOLDERS entry that is empty; keep one that is not.

    rm refuses a folder with something in it, and that refusal is the answer
    here, so its message and exit code are not reported.
    """
    for folder in RETIRED_FOLDERS:
        subprocess.run([str(cli), "rm", "-f", str(image), folder], capture_output=True, check=False)


def remove_empty_carried_folders(carry_root: Path) -> None:
    """The compaction's counterpart of retire_empty_folders."""
    for folder in RETIRED_FOLDERS:
        path = carry_root / folder
        if path.is_dir() and not path.is_symlink() and not any(path.iterdir()):
            path.rmdir()


def remove_produced_files(carry_root: Path, produced: set[str]) -> None:
    """Drop build-owned files, but retain directories that contain user data."""
    for relative in sorted(produced, key=lambda value: (value.count("/"), value), reverse=True):
        path = carry_root / relative
        if path.is_symlink() or path.is_file():
            path.unlink()
        elif path.exists() and not path.is_dir():
            raise SystemExit(f"sxfs: carryover path is not a regular file: {path}")


def fsync_file(path: Path) -> None:
    with path.open("rb") as stream:
        os.fsync(stream.fileno())


def fsync_directory(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def make_sibling(path: Path, prefix: str, suffix: str) -> Path:
    descriptor, name = tempfile.mkstemp(prefix=prefix, suffix=suffix, dir=str(path.parent))
    os.close(descriptor)
    return Path(name)


def image_total_sectors(cli: Path, image: Path) -> int | None:
    result, output = run_capture([str(cli), "info", str(image)])
    if result != 0:
        return None
    for line in reversed(output.splitlines()):
        try:
            sectors = int(line.strip())
        except ValueError:
            continue
        if sectors > 0:
            return sectors
    print("sxfs: sxfs-cli info no devolvio un tamano valido", file=sys.stderr)
    return None


def recovery_path(image: Path) -> Path:
    return image.with_name(image.name + ".pre-compact")


def copy_extent(reader, writer, offset: int, length: int) -> None:
    reader.seek(offset)
    writer.seek(offset)
    while length > 0:
        chunk = reader.read(min(length, TRANSFER_SIZE))
        if not chunk:
            raise OSError(errno.EIO, "unexpected end of image", reader.name)
        writer.write(chunk)
        length -= len(chunk)


def copy_preserving_holes(source: Path, destination: Path) -> None:
    """Copy an image file keeping its holes.

    A grown image is sparse on purpose: everything past the filesystem is
    reserved room that must not occupy disk until the filesystem is actually
    grown into it. shutil.copy2 does not preserve holes on Linux, so one build
    would de-sparsify the image and every build after it would rewrite the whole
    tail. SEEK_DATA/SEEK_HOLE walk the extents instead of the bytes.

    Filesystems without extent queries fall back to a plain byte copy.
    """
    with source.open("rb") as reader, destination.open("wb") as writer:
        size = os.fstat(reader.fileno()).st_size
        offset = 0
        while offset < size:
            try:
                try:
                    data_start = reader.seek(offset, os.SEEK_DATA)
                except OSError as error:
                    if error.errno != errno.ENXIO:
                        raise
                    if os.fstat(reader.fileno()).st_size < size:
                        raise OSError(errno.EIO, "image shrank during copy", source) from error
                    break  # There is no data at or beyond this offset.
                data_end = min(reader.seek(data_start, os.SEEK_HOLE), size)
            except OSError as error:
                if error.errno not in (errno.EINVAL, errno.ENOTSUP, errno.ENOSYS):
                    raise
                copy_extent(reader, writer, offset, size - offset)
                break
            if not offset <= data_start < data_end:
                raise OSError(errno.EIO, "invalid image extent", source)
            copy_extent(reader, writer, data_start, data_end - data_start)
            offset = data_end
        writer.truncate(size)
        writer.flush()
        os.fsync(writer.fileno())


def make_recovery_copy(image: Path) -> Path:
    backup = recovery_path(image)
    if backup.exists():
        raise RuntimeError(f"sxfs: ya existe una recuperacion sin revisar: {backup}")
    # A hard link would be cheaper, but an older QEMU or external tool could
    # still write through the original path. A separate copy keeps the recovery
    # image independent even if another process has the disk open.
    staging = make_sibling(image, f"{backup.name}-", ".img")
    try:
        copy_preserving_holes(image, staging)
        os.replace(staging, backup)
    finally:
        staging.unlink(missing_ok=True)
    return backup


@contextmanager
def image_lock(image: Path):
    """Take the exclusive sidecar lock used by image tools and QEMU."""
    lock_path = image.with_name(image.name + ".lock")
    with lock_path.open("a+") as lock:
        fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
        yield


def restore_recovery(backup: Path, image: Path) -> bool:
    if not backup.exists():
        return False
    os.replace(backup, image)
    fsync_directory(image.parent)
    return True


def grow_candidate_to(candidate: Path, image: Path) -> int:
    """Keep a candidate at least as large on disk as the image it replaces.

    An image file is allowed to be bigger than the filesystem inside it: the
    kernel accepts `superblock.total_sectors <= device sectors` and ignores the
    tail, which is what makes room to grow later. A rebuild does not know that,
    because `sxfs-cli create` writes exactly `total_sectors` sectors, so
    compaction would quietly shrink a deliberately grown image back to the size
    of its filesystem.

    os.truncate only ever grows here, and on Linux it leaves a sparse hole
    rather than writing zeros, so the reserved tail costs no space until the
    filesystem is actually grown into it.
    """
    try:
        current = image.stat().st_size
        if candidate.stat().st_size >= current:
            return 0
        os.truncate(candidate, current)
        fsync_file(candidate)
    except OSError as exc:
        print(f"sxfs: no se pudo preservar el tamano de la imagen: {exc}", file=sys.stderr)
        return 1
    return 0


def install_candidate(candidate: Path, image: Path, cli: Path) -> int:
    """Atomically install a validated sibling, retaining a rollback copy."""
    if image.exists() and grow_candidate_to(candidate, image) != 0:
        return 1
    if run([str(cli), "check", str(candidate)]) != 0:
        return 1
    fsync_file(candidate)
    backup: Path | None = None
    replaced = False
    try:
        if image.exists():
            backup = make_recovery_copy(image)
            fsync_directory(image.parent)
        os.replace(candidate, image)
        replaced = True
        fsync_directory(image.parent)
        if run([str(cli), "check", str(image)]) != 0:
            print("sxfs: la validacion post-instalacion fallo; restaurando la imagen anterior", file=sys.stderr)
            if backup is not None and not restore_recovery(backup, image):
                print("sxfs: no se encontro la copia de recuperacion", file=sys.stderr)
                return 1
            if backup is None:
                image.unlink(missing_ok=True)
            backup = None
            replaced = False
            return 1
        if backup is not None:
            backup.unlink()
            backup = None
        fsync_directory(image.parent)
        return 0
    except (OSError, RuntimeError) as exc:
        print(f"sxfs: no se pudo instalar la imagen candidata: {exc}", file=sys.stderr)
        if replaced and backup is not None:
            try:
                restore_recovery(backup, image)
                backup = None
            except OSError as restore_error:
                print(f"sxfs: no se pudo restaurar la imagen anterior: {restore_error}", file=sys.stderr)
        elif not replaced and backup is not None:
            try:
                backup.unlink()
                backup = None
            except OSError:
                pass
        return 1


def image_is_v3(image: Path) -> bool:
    """The magic v2 shares, then version 3 (sxfs3_cli_is_v3)."""
    with image.open("rb") as handle:
        head = handle.read(12)
    return len(head) == 12 and head[:8] == b"SXFS\0\0\0\0" and int.from_bytes(head[8:12], "little") == 3


def without_links(manifest: str) -> str:
    """SxFS v2 has no symbolic links: its manifest goes without them."""
    lines = manifest.splitlines(keepends=True)
    kept = [line for line in lines if not line.startswith("symlink-if-free\t")]
    if len(kept) != len(lines):
        print(f"sxfs: SxFS v2 image, {len(lines) - len(kept)} symbolic links left out", flush=True)
    return "".join(kept)


def create_format(fmt: str) -> list[str]:
    """sxfs-cli create's format flag: v3 unless asked for v2."""
    return ["--v3"] if fmt == "v3" else []


def compact_image(
    image: Path, cli: Path, produced: set[str], sectors: int, source_manifest: str
) -> int:
    """Rebuild a same-size image with carryover and current build data."""
    staging = make_sibling(image, f"{image.name}.compact-", ".img")
    carry_root = Path(tempfile.mkdtemp(prefix="savanxp-sxfs-carry-", dir=str(image.parent)))
    # Outside carry_root, or it would be carried into the image as a file.
    ownership_path = carry_root.with_name(carry_root.name + ".owners")
    carry_manifest_path: Path | None = None
    success = False
    try:
        if run([str(cli), "extract", str(image), str(carry_root), str(ownership_path)]) != 0:
            return 1
        retired = set(retired_counterparts(produced))
        remove_produced_files(carry_root, produced)
        remove_produced_files(carry_root, retired)
        remove_empty_carried_folders(carry_root)
        carry_manifest, _ = manifest_for(carry_root)
        combined_manifest = carry_manifest + source_manifest + carried_ownership(
            ownership_path, produced | retired
        )
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", prefix="savanxp-sxfs-carry-", suffix=".manifest", delete=False
        ) as handle:
            carry_manifest_path = Path(handle.name)
            handle.write(combined_manifest)

        # A compaction rebuilds in the format the image has: it never upgrades.
        fmt = ["--v3"] if image_is_v3(image) else []
        if run([str(cli), "create", *fmt, str(staging), str(sectors)]) != 0:
            return 1
        result = run([str(cli), "apply", str(staging), str(carry_manifest_path)])
        if result != 0:
            return result
        if run([str(cli), "check", str(staging)]) != 0:
            return 1
        if install_candidate(staging, image, cli) != 0:
            return 1
        success = True
        print(f"sxfs: compactacion segura completada; imagen preservada en {image}")
        return 0
    except (OSError, RuntimeError) as exc:
        print(f"sxfs: compactacion fallo: {exc}", file=sys.stderr)
        return 1
    finally:
        if carry_manifest_path is not None:
            carry_manifest_path.unlink(missing_ok=True)
        ownership_path.unlink(missing_ok=True)
        if success:
            shutil.rmtree(carry_root, ignore_errors=True)
        else:
            staging.unlink(missing_ok=True)
            if carry_root.exists():
                print(f"sxfs: carryover de recuperacion conservado en {carry_root}", file=sys.stderr)


def carried_ownership(ownership_path: Path, rebuilt: set[str]) -> str:
    """The `owner` lines extract wrote, minus the paths the build supplies.

    A compaction rebuilds the image from extracted host files, which carry no
    owner or mode; without these lines every file a user or an elevated
    installer created would come back with its path's default
    (docs/kernel/USERS_AND_PERMISSIONS.md). What the build reinstalls, or
    retired, gets the build's ownership instead.
    """
    lines = []
    for line in ownership_path.read_text(encoding="utf-8").splitlines():
        fields = line.split("\t")
        if len(fields) == 5 and fields[0] == "owner" and fields[1] not in rebuilt:
            lines.append(line)
    return "".join(f"{line}\n" for line in lines)


def copy_candidate(image: Path) -> Path:
    candidate = make_sibling(image, f"{image.name}.candidate-", ".img")
    try:
        copy_preserving_holes(image, candidate)
        fsync_file(candidate)
    except OSError:
        candidate.unlink(missing_ok=True)
        raise
    return candidate


def sync_image(args: argparse.Namespace, image: Path, source: Path, cli: Path) -> int:
    image.parent.mkdir(parents=True, exist_ok=True)
    if recovery_path(image).exists():
        print(f"sxfs: revisar la recuperacion pendiente antes de sincronizar: {recovery_path(image)}", file=sys.stderr)
        return 1
    if args.reset and image.exists():
        image.unlink()

    manifest, produced = manifest_for(source)
    retired = retired_counterparts(produced)
    if not (image_is_v3(image) if image.exists() else args.format == "v3"):
        manifest = without_links(manifest)
    with tempfile.NamedTemporaryFile(
        mode="w", encoding="utf-8", prefix="savanxp-sxfs-", suffix=".manifest", delete=False
    ) as handle:
        manifest_path = Path(handle.name)
        handle.write(manifest)
    try:
        if not image.exists():
            candidate = make_sibling(image, f"{image.name}.candidate-", ".img")
            try:
                if run([str(cli), "create", *create_format(args.format), str(candidate), str(args.sectors)]) != 0:
                    return 1
                result = run([str(cli), "apply", str(candidate), str(manifest_path)])
                if result != 0:
                    return result
                return install_candidate(candidate, image, cli)
            finally:
                candidate.unlink(missing_ok=True)

        if run([str(cli), "check", str(image)]) != 0:
            print("sxfs: existing image was not modified", file=sys.stderr)
            return 1

        candidate = copy_candidate(image)
        try:
            result = run([str(cli), "apply", str(candidate), str(manifest_path)])
            if result == 0:
                if retire_in_image(cli, candidate, retired) != 0:
                    print("sxfs: retiring replaced programs failed; the original image was not modified", file=sys.stderr)
                    return 1
                retire_empty_folders(cli, candidate)
                return install_candidate(candidate, image, cli)
            if result != 3:
                print("sxfs: apply failed; the original image was not modified", file=sys.stderr)
                return result
            if args.no_compact:
                print("sxfs: no contiguous free run; compaction disabled by --no-compact", file=sys.stderr)
                return 3
        finally:
            candidate.unlink(missing_ok=True)

        sectors = image_total_sectors(cli, image)
        if sectors is None:
            return 1
        print("sxfs: no hay corrida contigua; compactando de forma segura")
        return compact_image(image, cli, produced, sectors, manifest)
    finally:
        manifest_path.unlink(missing_ok=True)


def read_device(fd: int, length: int, offset: int) -> bytes:
    data = os.pread(fd, length, offset)
    if len(data) != length:
        raise OSError(f"short read at offset {offset}")
    return data


def write_volume(fd: int, image: Path, base: int = 0, label: str = "writing") -> None:
    """Write image at byte base of fd, only where it differs, verifying each write."""
    with image.open("rb") as desired, Progress(label, image.stat().st_size) as progress:
        offset = base
        while data := desired.read(TRANSFER_SIZE):
            if read_device(fd, len(data), offset) != data:
                write_at(fd, data, offset)
                if read_device(fd, len(data), offset) != data:
                    raise OSError(f"verification failed at offset {offset}")
            offset += len(data)
            progress.advance(len(data))
        os.fsync(fd)


def read_volume(fd: int, length: int, base: int, destination: Path, label: str = "reading") -> None:
    """Copy length bytes at byte base of fd into a new file, leaving zero blocks as holes."""
    with destination.open("xb") as backup, Progress(label, length) as progress:
        for offset in range(0, length, TRANSFER_SIZE):
            data = read_device(fd, min(length - offset, TRANSFER_SIZE), base + offset)
            if data != bytes(len(data)):
                backup.seek(offset)
                backup.write(data)
            progress.advance(len(data))
        backup.truncate(length)


def volume_extent(fd: int, capacity: int, target: Path) -> tuple[int, int]:
    """Return the byte offset and length of the SxFS volume in target.

    A raw SxFS volume is the whole target. A whole disk made by prepare-disk
    (GPT, EFI partition, SxFS root) gives its root partition, so a port can be
    installed to the disk the way update-disk is pointed at it.
    """
    if capacity < 2 * 512 or read_device(fd, len(SXFS_MAGIC), 0) == SXFS_MAGIC:
        return 0, capacity
    if read_device(fd, 8, 512) != b"EFI PART":
        return 0, capacity
    # update_disk imports this module, so its layout reader is loaded here.
    from update_disk import ROOT_START, read_layout
    layout = read_layout(fd, capacity)
    print(f"sxfs: {target} is an installed disk; using its SxFS root "
          f"(PARTUUID {layout.root_guid})", flush=True)
    return ROOT_START, layout.root_size


def sync_block_volume(args: argparse.Namespace, device: Path, fd: int, capacity: int,
                      source: Path, cli: Path, recovery_root: Path, base: int = 0) -> int:
    """Sync the SxFS volume of capacity bytes that starts at byte base of fd."""
    recovery_root.mkdir(mode=0o700, parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"{device.name}-", dir=recovery_root))
    original = work / "before.img"
    retain_backup = False
    try:
        length = min(capacity, VOLUME_LIMIT)
        read_volume(fd, length, base, original, "sxfs: reading the root")
        sectors = image_total_sectors(cli, original)
        if sectors is None:
            print(f"sxfs: {device} must contain an existing raw SxFS volume", file=sys.stderr)
            return 1
        with original.open("r+b") as backup:
            backup.truncate(sectors * 512)
        candidate = work / "candidate.img"
        copy_preserving_holes(original, candidate)
        result = sync_image(args, candidate, source, cli)
        if result != 0:
            return result

        # Retain the original on the build host before writing a physical sector.
        fsync_file(original)
        fsync_directory(work)
        fsync_directory(recovery_root)
        fsync_directory(recovery_root.parent)
        retain_backup = True
        print(f"sxfs: updating {device}. Recovery image: {original}", flush=True)
        try:
            write_volume(fd, candidate, base, "sxfs: writing the root")
        except (OSError, KeyboardInterrupt) as error:
            print(f"sxfs: write failed on {device}: {error}. Restoring the original volume.", file=sys.stderr)
            write_volume(fd, original, base, "sxfs: restoring the root")
            retain_backup = False
            return 1
        retain_backup = False
        print(f"sxfs: updated {device}", flush=True)
        return 0
    finally:
        if retain_backup:
            print(f"sxfs: recovery image retained at {original}", file=sys.stderr)
        else:
            shutil.rmtree(work)


def drop_sudo_privileges() -> None:
    try:
        uid = int(os.environ["SUDO_UID"])
        gid = int(os.environ["SUDO_GID"])
    except (KeyError, ValueError) as error:
        raise ValueError("the privileged device opener must be started by sudo") from error
    if os.geteuid() != 0 or uid <= 0 or gid < 0:
        raise ValueError("the privileged device opener requires a non-root user invoking sudo")
    try:
        user = pwd.getpwuid(uid)
    except KeyError as error:
        raise ValueError(f"cannot look up the sudo user with UID {uid}") from error
    os.initgroups(user.pw_name, gid)
    os.setgid(gid)
    os.setuid(uid)


def sync_with_sudo(args: argparse.Namespace, image: Path, identity: str, source: Path,
                   cli: Path, recovery: Path) -> int:
    sudo = configured_sudo(cli.parent)
    if not sudo:
        raise PermissionError(f"write access to {image} requires sudo or device permissions")
    command = [sudo, "--", sys.executable, "-E", "-S", "-B", str(Path(__file__).resolve()),
               "--target", str(image), "--source", str(source), "--cli", str(cli),
               "--device-identity", identity, "--recovery-root", str(recovery)]
    if args.no_compact:
        command.append("--no-compact")
    print(f"sxfs: requesting sudo to open {image}", flush=True)
    return subprocess.run(command, check=False).returncode


def sync_device(args: argparse.Namespace, image: Path, source: Path, cli: Path, recovery: Path) -> int:
    identity = args.device_identity
    observed = device_identity(image.stat())
    if identity is not None and observed != identity:
        raise ValueError(f"{image} changed since installation began")
    with ExitStack() as resources:
        try:
            fd = resources.enter_context(claim(image, writable=True))
        except PermissionError:
            if identity is not None or os.geteuid() == 0:
                raise
            return sync_with_sudo(args, image, observed, source, cli, recovery)

        if device_identity(os.fstat(fd)) != observed:
            raise ValueError(f"{image} changed since installation began")
        if identity is not None:
            # The exclusive open file stays usable after dropping root. All
            # reads, staging, validation and writes below run as the caller.
            drop_sudo_privileges()
        capacity, sector_size = geometry(fd)
        if sector_size != 512:
            raise ValueError("the target must use 512-byte logical sectors")
        base, length = volume_extent(fd, capacity, image)
        return sync_block_volume(args, image, fd, length, source, cli, recovery, base=base)


def sync_installed_image(args: argparse.Namespace, image: Path, source: Path, cli: Path,
                         recovery: Path) -> int | None:
    """Sync the root of an installed disk image file; None for a plain SxFS image."""
    fd = os.open(image, os.O_RDWR | os.O_NOFOLLOW)
    try:
        capacity = os.fstat(fd).st_size
        base, length = volume_extent(fd, capacity, image)
        if base == 0:
            return None
        return sync_block_volume(args, image, fd, length, source, cli, recovery, base=base)
    finally:
        os.close(fd)


def main() -> int:
    parser = argparse.ArgumentParser()
    destination = parser.add_mutually_exclusive_group(required=True)
    destination.add_argument("--image", type=Path, help="a regular image file, created if missing")
    destination.add_argument("--target", type=Path,
                             help="an existing SxFS image or block device, or a whole disk or "
                                  "image made by prepare-disk")
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--sectors", type=int, default=2097152)
    parser.add_argument("--no-compact", action="store_true", help="fail instead of compacting on exit 3")
    parser.add_argument("--format", choices=("v3", "v2"), default="v3",
                        help="the format of an image created here; an existing one keeps its own")
    parser.add_argument("--device-identity", help=argparse.SUPPRESS)
    parser.add_argument("--recovery-root", type=Path, help=argparse.SUPPRESS)
    parser.add_argument(
        "--reset",
        action="store_true",
        help="explicitly remove an existing image before creating it",
    )
    args = parser.parse_args()

    image = (args.target or args.image).resolve()
    source = args.source.resolve()
    cli = args.cli.resolve()
    if not source.is_dir():
        raise SystemExit(f"sxfs: source directory does not exist: {source}")
    if not cli.is_file():
        raise SystemExit(f"sxfs: missing sxfs-cli: {cli}")
    if args.device_identity is not None and args.target is None:
        parser.error("the privileged device opener requires a block target")
    recovery = (args.recovery_root or Path(
        os.environ.get("SAVANXP_DEVICE_RECOVERY_DIR", cli.parent.parent / "device-recovery"))).resolve()
    if args.target:
        if args.reset:
            parser.error("--reset requires --image")
        if args.device_identity is not None or image.is_block_device():
            try:
                return sync_device(args, image, source, cli, recovery)
            except (OSError, ValueError) as error:
                raise SystemExit(f"sxfs: {error}") from error
        if not image.is_file():
            raise SystemExit(f"sxfs: missing regular image or SxFS block device: {image}")
    elif image.exists() and not image.is_file():
        raise SystemExit(f"sxfs: --image requires a regular file: {image}")

    image.parent.mkdir(parents=True, exist_ok=True)
    with image_lock(image):
        if args.target:
            try:
                result = sync_installed_image(args, image, source, cli, recovery)
            except (OSError, ValueError) as error:
                raise SystemExit(f"sxfs: {error}") from error
            if result is not None:
                return result
        return sync_image(args, image, source, cli)


if __name__ == "__main__":
    raise SystemExit(main())
