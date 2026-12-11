#!/usr/bin/env python3
"""The host half of the sxfs3-cut-smoke scenario (tools/smoke_catalog.py).

At "NATIVE SXFS3 CUT READY" the guest is writing, deleting and renaming on
its SxFS v3 disk without a pause. This waits a moment, freezes the machine
(QMP `stop`: from the disk's point of view the power is gone, and whatever the
guest's writeback queue still held never arrives), and checks a copy of the
v3 disk as the cut left it:

- sxfs-cli check accepts it, a pending journal and orphans included;
- sxfs-cli recover replays and releases them, and check then reports neither.

Then it resets the machine. On the boot after, `nativetest sxfs3-cut` mounts
the disk through the kernel's own recovery and checks that every file holds
what the workload wrote to it (docs/fs/SXFS3_DRIVER.md).
"""

from __future__ import annotations

import argparse
import os
import random
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from qmp_client import QmpClient  # noqa: E402


def fail(message: str) -> int:
    print(f"sxfs3-cut-smoke: {message}", file=sys.stderr, flush=True)
    return 1


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--socket", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    args, _ = parser.parse_known_args()
    image = Path(os.environ["SAVANXP_SMOKE_SXFS3_IMAGE"])
    cli = os.environ["SAVANXP_SMOKE_SXFS_CLI"]
    args.out_dir.mkdir(parents=True, exist_ok=True)
    copy = args.out_dir / "cut.img"

    with QmpClient(args.socket, timeout=10.0) as qmp:
        time.sleep(random.uniform(0.5, 3.0))
        qmp.execute("stop")
        shutil.copyfile(image, copy)
        print(f"sxfs3-cut-smoke: machine frozen, disk copied to {copy}", flush=True)

        checked = subprocess.run([cli, "check", str(copy)], text=True, capture_output=True, check=False)
        print(checked.stdout.strip(), flush=True)
        if checked.returncode != 0:
            return fail(f"check refused the disk as the cut left it: {checked.stderr.strip()}")
        recovered = subprocess.run([cli, "recover", str(copy)], text=True, capture_output=True, check=False)
        if recovered.returncode != 0:
            return fail(f"recover failed: {recovered.stderr.strip()}")
        checked = subprocess.run([cli, "check", str(copy)], text=True, capture_output=True, check=False)
        print(checked.stdout.strip(), flush=True)
        if checked.returncode != 0 or "pending" in checked.stdout or "orphan" in checked.stdout:
            return fail(f"after recover: {checked.stdout.strip()} {checked.stderr.strip()}")
        copy.unlink()

        # -no-reboot turns a reset into a stop: make it a reset first.
        qmp.execute("set-action", {"reboot": "reset"})
        qmp.execute("system_reset")
        qmp.execute("cont")
    print("sxfs3-cut-smoke: the cut disk checks and recovers on the host; machine booted again", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
