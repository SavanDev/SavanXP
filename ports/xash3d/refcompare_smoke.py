#!/usr/bin/env python3
"""Render the same view with ref_soft and ref_gl and check it is one scene.

The client starts c1a0 once with each renderer in one boot, takes the
engine's own screenshot of the frame (no window border) after the same
pause, and quits. ref_gl runs on a software SxGL context, so the result
does not depend on the host's GPU.

The two renderers do not light the world alike: ref_gl scales lightmaps
by 2^(1/lightgamma) and, with gl_overbright (on by default), blends them
at twice the texture's colour; ref_soft does neither. So the frames
differ in brightness by design, and the comparison measures structure:
the Pearson correlation of each colour channel at a quarter of the
resolution, which a gain does not change. Two controls built from the
ref_gl frame itself, shifted 16 pixels and with red and blue swapped,
must fall below the threshold, so a frame that cannot tell scenes apart
(a blank one, say) fails instead of passing.
"""

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import time

from client_smoke import ANSI, GAME_PATH, client_guest, require_console_line
from dedicated_smoke import ROOT
from shoot_session import Failure

MAP = "c1a0"
# The player starts still in the tram; the pause lets the view settle.
SETTLE_SECONDS = 4.0
RENDERERS = (
    ("soft", "F8", ""),
    ("gl", "F9", " -ref gl -sxglsoft"),
)
# The same view measures above 0.96 in every channel; the controls stay
# under 0.8 (docs/roadmaps/open/XASH3D_ROADMAP.md, step 3).
SAME_SCENE = 0.90
SCALE = 4
# The console's notify lines at the top and the version line at the bottom
# are 2D text, drawn alike by both; the comparison is about the world.
WORLD = (0, 64, 640, 456)


def shot_path(renderer: str) -> str:
    return f"scrshots/ref_{renderer}.bmp"


def console(serial: Path) -> str:
    return ANSI.sub("", serial.read_text(errors="replace"))


def wait_count(serial: Path, line: str, count: int, timeout: float) -> None:
    deadline = time.monotonic() + timeout
    while console(serial).count(line) < count:
        if time.monotonic() >= deadline:
            raise RuntimeError(f"guest did not report {line!r} {count} time(s)")
        time.sleep(0.2)


def capture(guest, timeout: float) -> None:
    for index, (renderer, key, arguments) in enumerate(RENDERERS, 1):
        guest.session.run(f"/bin/xash3d-client-smoke{arguments} --map {MAP}", wait=0)
        wait_count(guest.serial, "client connected", index, timeout)
        time.sleep(SETTLE_SECONDS)
        guest.session.qmp.tap(key.lower())
        require_console_line(guest.serial, f"Write {shot_path(renderer)}", 30)
        guest.session.shot(f"{MAP}-{renderer}")
        guest.session.qmp.tap("f10")
        # The last line of the engine's shutdown; then the window closes.
        wait_count(guest.serial, "SV_FreeStringPool()", index, 30)
        time.sleep(2)


def pearson(a: list[int], b: list[int]) -> float:
    n = len(a)
    mean_a = sum(a) / n
    mean_b = sum(b) / n
    cov = sum((x - mean_a) * (y - mean_b) for x, y in zip(a, b))
    var_a = sum((x - mean_a) ** 2 for x in a)
    var_b = sum((y - mean_b) ** 2 for y in b)
    if var_a == 0 or var_b == 0:
        return 0.0
    return cov / (var_a * var_b) ** 0.5


def correlation(a, b) -> float:
    """The lowest of the three channels' correlations, at 1/SCALE."""
    from PIL import Image

    def channels(image):
        small = image.crop(WORLD).resize(((WORLD[2] - WORLD[0]) // SCALE,
                                          (WORLD[3] - WORLD[1]) // SCALE), Image.BOX)
        return [list(channel.tobytes()) for channel in small.split()]

    return min(pearson(x, y) for x, y in zip(channels(a), channels(b)))


def compare(soft_path: Path, gl_path: Path, logs: Path) -> None:
    from PIL import Image, ImageChops

    soft = Image.open(soft_path).convert("RGB")
    gl = Image.open(gl_path).convert("RGB")
    soft.save(logs / "ref_soft.png")
    gl.save(logs / "ref_gl.png")
    if soft.size != gl.size:
        raise RuntimeError(f"the frames differ in size: {soft.size} and {gl.size}")
    ImageChops.difference(soft, gl).save(logs / "difference.png")

    same = correlation(soft, gl)
    shifted = correlation(soft, ImageChops.offset(gl, 16, 0))
    swapped = correlation(soft, Image.merge("RGB", gl.split()[::-1]))
    brightness = [sum(image.convert("L").crop(WORLD).tobytes()) for image in (soft, gl)]
    print(f"xash3d-refcompare: correlation {same:.3f} (shifted {shifted:.3f}, "
          f"red and blue swapped {swapped:.3f}); ref_gl/ref_soft brightness "
          f"{brightness[1] / max(brightness[0], 1):.2f}", flush=True)
    if shifted >= SAME_SCENE or swapped >= SAME_SCENE:
        raise RuntimeError("the frame cannot tell a different scene from the same one")
    if same < SAME_SCENE:
        raise RuntimeError(f"ref_gl's frame is not ref_soft's scene: correlation {same:.3f}")


def main() -> int:
    value = os.environ.get("SAVANXP_XASH3D_VALVE")
    if not value:
        print("xash3d-refcompare: skipped (set SAVANXP_XASH3D_VALVE to your Half-Life valve directory)")
        return 77
    output = Path(os.environ.get("SAVANXP_OUTPUT_ROOT", ROOT / "build")).resolve()
    bindings = "".join(f'bind "{key}" "screenshot {shot_path(name)}"\n' for name, key, _ in RENDERERS)
    bindings += 'bind "F10" "quit"\n'
    try:
        with client_guest(Path(value).resolve(), output, "xash3d-refcompare", bindings) as guest:
            capture(guest, float(os.environ.get("SAVANXP_SMOKE_TIMEOUT", "120")))
            extracted = guest.extract()
            shots = extracted / GAME_PATH / "valve"
            compare(shots / shot_path("soft"), shots / shot_path("gl"), guest.logs)
    except (Failure, OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"XASH3D REFCOMPARE FAIL: {error}", file=sys.stderr)
        return 1
    print("XASH3D REFCOMPARE PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
