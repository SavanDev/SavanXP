"""Visual assertions for the i386 desktop and its PS/2 cursor."""
from __future__ import annotations

import re
import tempfile
import time
from pathlib import Path

import glyphs
from qmp_client import QmpClient

POINTER = (
    "o          ", "oo         ", "o#o        ", "o##o       ",
    "o###o      ", "o####o     ", "o#####o    ", "o######o   ",
    "o#######o  ", "o########o ", "o#####oooo ", "o##o#o     ",
    "o#o o#o    ", "oo  o#o    ", "o    o#o   ", "     o#o   ",
    "      o#o  ", "       oo  ",
)


def check_desktop(qmp_socket: Path, binary: Path, serial: Path,
                  artifacts: Path | None) -> None:
    from PIL import Image

    fonts = glyphs.load(binary)
    obj = glyphs.SharedObject(binary)
    symbols = obj.symbols()
    console = obj.read(symbols["kConsoleGlyphs"], 128 * 16)
    with tempfile.TemporaryDirectory(prefix="savanxp-desktop-check.") as temporary:
        output = artifacts or Path(temporary)
        with QmpClient(qmp_socket, timeout=10) as client:
            def capture(name: str):
                path = output / f"{name}.ppm"
                client.screenshot(path)
                with Image.open(path) as image:
                    result = image.convert("RGB")
                result.save(output / f"{name}.png")
                return result

            def assert_desktop(image):
                if image.size != (1024, 768):
                    raise RuntimeError(f"desktop geometry: {image.size}, expected 1024x768")
                width, height = image.size
                for point, colour in [((900, 500), (18, 26, 44)),
                                      ((900, height - 18), (28, 42, 62)),
                                      ((100, 300), (232, 236, 242))]:
                    if image.getpixel(point) != colour:
                        raise RuntimeError(f"desktop geometry/colour mismatch at {point}")
                # Full glyph coverage of the explicit fullscreen diagnostic.
                for font, x, y, text, colour, background in [
                    ("title", 12, 4, "SavanXP Legacy", (236, 246, 255), (28, 42, 62)),
                    ("title", 92, 76, "SavanXP Legacy", (236, 246, 255), (44, 79, 124)),
                    ("body", 96, 116, "i386 legacy target", (40, 52, 68), (232, 236, 242)),
                    ("body", 12, height - 26, "SavanXP Legacy", (214, 226, 240), (28, 42, 62)),
                ]:
                    expected = glyphs.render(fonts[font], x, y, text, colour, background,
                                             (0, 0, width, height))
                    if not expected or any(image.getpixel(p) != c for p, c in expected.items()):
                        raise RuntimeError(f"desktop glyph mismatch: {text!r} at {(x, y)}")

                # The changed filesystem label uses the fixed UniFont path.
                # ASCII slots start at 1 for U+0020; derive bits from this ELF.
                status = "SxFS root mounted read-write by the kernel"
                for index, character in enumerate(status):
                    slot = ord(character) - 0x20 + 1
                    for row in range(16):
                        bits = console[slot * 16 + row]
                        for column in range(8):
                            expected = (40, 52, 68) if bits & (0x80 >> column) else (232, 236, 242)
                            if image.getpixel((96 + index * 8 + column, 192 + row)) != expected:
                                raise RuntimeError("desktop filesystem status glyph mismatch")

            # The ready token precedes painting. Retry until a complete frame exists.
            deadline = time.monotonic() + 15
            while True:
                before = capture("desktop-before")
                try:
                    assert_desktop(before)
                    break
                except RuntimeError:
                    if time.monotonic() >= deadline:
                        raise
                    time.sleep(0.25)

            def assert_pointer(image, x, y):
                for row, line in enumerate(POINTER):
                    for column, pixel in enumerate(line):
                        if pixel == " ":
                            continue
                        colour = (244, 248, 255) if pixel == "#" else (16, 20, 24)
                        if image.getpixel((x + column, y + row)) != colour:
                            raise RuntimeError(f"cursor mismatch at {(x + column, y + row)}")

            width, height = before.size
            center_x, center_y = width // 2, height // 2
            moved_x, moved_y = center_x + 160, center_y + 100
            assert_pointer(before, center_x, center_y)
            client.relative(160, 100)
            time.sleep(0.3)
            client.button("left", True)
            time.sleep(0.2)
            client.tap("a")  # Exercise the shared keyboard/mouse data port.
            client.button("left", False)
            deadline = time.monotonic() + 10
            while True:
                log = serial.read_text(errors="replace")
                events = re.findall(r"ps2: mouse dx (-?\d+) dy (-?\d+) buttons (\d+) at (\d+),(\d+)", log)
                if (events and any(e[2] == "1" for e in events) and
                    events[-1][2:] == ("0", str(moved_x), str(moved_y)) and
                    "ps2: tecla down 0x00000061" in log and
                    "ps2: tecla up 0x00000061" in log):
                    break
                if time.monotonic() >= deadline:
                    raise RuntimeError(f"PS/2 motion/buttons/keyboard delivery failed: {events}")
                time.sleep(0.1)
            after = capture("desktop-after")
            assert_desktop(after)
            assert_pointer(after, moved_x, moved_y)
            # The initial cursor lies inside the diagnostic window's body.
            for y in range(center_y, center_y + 18):
                for x in range(center_x, center_x + 11):
                    if after.getpixel((x, y)) != (232, 236, 242):
                        raise RuntimeError("old cursor background was not restored")
            # Force a clamp at the bottom-right corner, then return to the centre.
            def move_and_wait(dx, dy, target):
                event_pattern = r"ps2: mouse dx (-?\d+) dy (-?\d+) buttons (\d+) at (\d+),(\d+)"
                start = len(re.findall(event_pattern, serial.read_text(errors="replace")))
                # Pace PS/2-sized steps, as the reference visual driver does;
                # one large QMP event can overflow the emulated controller.
                remaining_x, remaining_y = dx, dy
                while remaining_x or remaining_y:
                    step_x = max(-64, min(64, remaining_x))
                    step_y = max(-64, min(64, remaining_y))
                    client.relative(step_x, step_y)
                    remaining_x -= step_x
                    remaining_y -= step_y
                    time.sleep(.03)
                deadline = time.monotonic() + 15
                while time.monotonic() < deadline:
                    delivered = re.findall(event_pattern, serial.read_text(errors="replace"))[start:]
                    if (delivered and sum(int(e[0]) for e in delivered) == dx and
                        sum(int(e[1]) for e in delivered) == -dy and
                        tuple(map(int, delivered[-1][3:])) == target):
                        return
                    time.sleep(0.1)
                raise RuntimeError(f"mouse motion did not finish at {target}: {delivered}")

            edge_x, edge_y = width - 1, height - 1
            move_and_wait(width, height, (edge_x, edge_y))
            # Input delivery precedes the next client frame now that the
            # diagnostic, like the real compositor, owns its software cursor.
            deadline = time.monotonic() + 10
            while True:
                edge = capture("desktop-edge")
                if edge.getpixel((edge_x, edge_y)) == (16, 20, 24):
                    break
                if time.monotonic() >= deadline:
                    raise RuntimeError("cursor did not clamp to the screen edge")
                time.sleep(.1)
            move_and_wait(center_x - edge_x, center_y - edge_y, (center_x, center_y))
            deadline = time.monotonic() + 10
            while True:
                restored = capture("desktop-restored")
                try:
                    assert_pointer(restored, center_x, center_y)
                    break
                except RuntimeError:
                    if time.monotonic() >= deadline:
                        raise
                    time.sleep(.1)
            assert_desktop(restored)
            if restored.tobytes() != before.tobytes():
                raise RuntimeError("cursor movement left trails or damaged the desktop")


def check_console_clear(qmp_socket: Path, artifacts: Path | None) -> None:
    """After sh32 clear, old boot text must be gone from all console rows."""
    from PIL import Image, ImageDraw

    with tempfile.TemporaryDirectory(prefix="savanxp-console-check.") as temporary:
        path = (artifacts or Path(temporary)) / "console-cleared.ppm"
        with QmpClient(qmp_socket, timeout=10) as client:
            deadline = time.monotonic() + 15
            while True:
                client.screenshot(path)
                with Image.open(path) as screenshot:
                    image = screenshot.convert("RGB")
                # Ignore the cursor and the bottom rows used by the prompt/IRQ diagnostics.
                area = image.crop((0, 0, image.width, image.height - 64))
                x, y = image.width // 2, image.height // 2
                ImageDraw.Draw(area).rectangle((x, y, x + 10, y + 17), fill=(16, 24, 36))
                if area.getextrema() == ((16, 16), (24, 24), (36, 36)):
                    image.save(path.with_suffix(".png"))
                    return
                if time.monotonic() >= deadline:
                    image.save(path.with_suffix(".png"))
                    raise RuntimeError("sh32 clear left old text in the graphical console")
                time.sleep(0.2)
