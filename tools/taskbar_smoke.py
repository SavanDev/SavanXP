#!/usr/bin/env python3
"""Host-side taskbar smoke actions driven through QMP."""

from __future__ import annotations

import time
from pathlib import Path

from PIL import Image

from qmp_client import QmpClient
from shoot_session import Qmp, Session, audio_state, parse_tasklist


class TaskbarSmokeError(RuntimeError):
    pass


FACE = (192, 192, 192)
LIGHT = (255, 255, 255)
SHADOW = (128, 128, 128)
DARK = (0, 0, 0)
# A point on Calculator's caption: the WM centres the window, so its title bar
# spans x=505..830 at y=308 on the 1280x800 screen.
CALC_CAPTION = (600, 308)

ROOT = Path(__file__).resolve().parent.parent
# The taskbar's muted speaker is this asset (tools/gen_start_logo.py bakes it
# into k_volume_muted). Compared pixel by pixel, so a redraw of the icon set
# does not need the smoke edited.
VOLUME_MUTED_ICON = ROOT / "subsystems/posix/userland/mediaplayer/icons/audio-volume-muted.png"


def _wait_screenshot(path: Path, timeout: float = 8.0) -> Image.Image:
    deadline = time.monotonic() + timeout
    last_size = -1
    stable_since = 0.0
    while time.monotonic() < deadline:
        if path.is_file():
            size = path.stat().st_size
            now = time.monotonic()
            if size > 0 and size == last_size and now - stable_since >= 0.2:
                try:
                    with Image.open(path) as image:
                        return image.convert("RGB").copy()
                except OSError:
                    pass
            if size != last_size:
                last_size = size
                stable_since = now
        time.sleep(0.05)
    raise TaskbarSmokeError(f"screenshot did not become stable: {path}")


def _capture(client: QmpClient, output_dir: Path, stem: str) -> Image.Image:
    ppm = output_dir / f"{stem}.ppm"
    png = output_dir / f"{stem}.png"
    ppm.unlink(missing_ok=True)
    png.unlink(missing_ok=True)
    client.screenshot(ppm)
    image = _wait_screenshot(ppm)
    image.save(png)
    ppm.unlink(missing_ok=True)
    return image


def _pixel(image: Image.Image, x: int, y: int) -> tuple[int, int, int]:
    return image.convert("RGB").getpixel((x, y))


def _button(image: Image.Image, index: int) -> tuple[tuple[int, int, int], tuple[int, int, int]]:
    # Mirrors desktop_taskbar.c: a 64-wide Start button and a gap of 2, then
    # 160-wide buttons with a gap of 2 from the margin of 2. They are 24 high,
    # from y=775 on the 1280x800 screen (bar at 772, margin 3 above, 1 below).
    x = 2 + 64 + 2 + index * (160 + 2)
    y = 775
    return _pixel(image, x, y), _pixel(image, x + 159, y + 23)


def _expect_button(image: Image.Image, index: int, active: bool, state: str) -> None:
    top_left, bottom_right = _button(image, index)
    expected = (SHADOW, LIGHT) if active else (LIGHT, DARK)
    actual = (top_left, bottom_right)
    if actual != expected:
        raise TaskbarSmokeError(
            f"{state}: button {index} expected {'active' if active else 'raised'}, "
            f"got {actual}"
        )


def _expect_strip(image: Image.Image, state: str) -> None:
    # Between the window buttons and the tray: with two 160-wide windows the
    # buttons end at x=390 and the tray well (1140..1277) starts at x=1140.
    actual = _pixel(image, 1000, 786)
    if actual != FACE:
        raise TaskbarSmokeError(f"{state}: taskbar strip expected {FACE}, got {actual}")


def _expect_clock(image: Image.Image, state: str) -> None:
    # Mirrors desktop_taskbar.c: one sunken well of 138 at the right edge
    # (x=1140..1277, y=775..798), with the clock as its rightmost flat cell
    # (x=1220..1275). The edges are solid fills; the text is only asserted
    # present (antialiased, not pixel exact).
    if _pixel(image, 1140, 775) != SHADOW:
        raise TaskbarSmokeError(f"{state}: clock top-left expected {SHADOW}")
    if _pixel(image, 1277, 798) != LIGHT:
        raise TaskbarSmokeError(f"{state}: clock bottom-right expected {LIGHT}")
    inner = [_pixel(image, x, y) for x in range(1222, 1274, 3) for y in range(778, 796, 3)]
    if all(pixel == FACE for pixel in inner):
        raise TaskbarSmokeError(f"{state}: clock text missing")


def _expect_clock_popup(image: Image.Image, state: str) -> None:
    # Popup de 178x180 anclado como el de volumen: x=1280-4-178, y=772-180.
    if _pixel(image, 1098, 592) != LIGHT:
        raise TaskbarSmokeError(f"{state}: clock popup frame expected {LIGHT}")
    if _pixel(image, 1100, 594) != FACE:
        raise TaskbarSmokeError(f"{state}: clock popup face expected {FACE}")
    # Cabecera con el mes: basta presencia (antialiaseado, no pixel exacto).
    header = [_pixel(image, x, y) for x in range(1104, 1270, 3) for y in range(598, 614, 3)]
    if all(pixel == FACE for pixel in header):
        raise TaskbarSmokeError(f"{state}: clock popup header text missing")
    # El dia de hoy va sobre azul (SELECT): el RTC del invitado es la hora del
    # host, asi que siempre hay exactamente un dia resaltado en la grilla.
    grid = [_pixel(image, x, y) for x in range(1103, 1271, 4) for y in range(640, 744, 4)]
    if (0, 0, 128) not in grid:
        raise TaskbarSmokeError(f"{state}: clock popup today highlight missing")


def _expect_icon(image: Image.Image, icon_path: Path, left: int, top: int, state: str) -> None:
    icon = Image.open(icon_path).convert("RGBA")
    screen = image.convert("RGB")
    for y in range(icon.height):
        for x in range(icon.width):
            red, green, blue, alpha = icon.getpixel((x, y))
            if alpha != 255:
                continue
            actual = screen.getpixel((left + x, top + y))
            if actual != (red, green, blue):
                raise TaskbarSmokeError(
                    f"{state}: at ({left + x},{top + y}) expected {(red, green, blue)} "
                    f"from {icon_path.name}, got {actual}")


def _click(client: QmpClient) -> None:
    client.button("left", True)
    time.sleep(0.25)
    client.button("left", False)
    time.sleep(0.5)


def _volume_button() -> tuple[int, int]:
    # Mirrors desktop_taskbar.c: the speaker cell (24 wide) sits between the
    # layout cell (30) and the clock (56) inside the tray well, at
    # x=1196..1219 on a 1280-wide screen. Centre of the cell.
    return (1196 + 12, 775 + 12)


def _expect_volume_popup(image: Image.Image, state: str) -> None:
    # A 232x284 popup anchored like the layout one: x=1280-4-232, y=772-284.
    # Its master slider is popup (10,76) 172x20; the track is the 4 rows in
    # the middle (y=572..575 on screen). The thumb depends on the volume
    # inherited from the image, so the drag asserts its position.
    if _pixel(image, 1044, 488) != LIGHT:
        raise TaskbarSmokeError(f"{state}: volume popup frame expected {LIGHT}")
    # Between the "Volume" title and the header speaker.
    if _pixel(image, 1150, 500) != FACE:
        raise TaskbarSmokeError(f"{state}: volume popup face expected {FACE}")
    # Sunken track (shadow edge), left of any thumb above volume 2.
    if _pixel(image, 1056, 572) != SHADOW:
        raise TaskbarSmokeError(f"{state}: volume track expected {SHADOW}")


def _move_to(client: QmpClient, x: int, y: int) -> None:
    # The guest pointer is relative: park it in the top-left corner, then walk
    # to the target in steps of 64 (no acceleration at that size).
    for _ in range(22):
        client.relative(-64, -64)
        time.sleep(0.03)
    for _ in range(x // 64):
        client.relative(64, 0)
        time.sleep(0.03)
    for _ in range(y // 64):
        client.relative(0, 64)
        time.sleep(0.03)
    client.relative(x % 64, y % 64)
    time.sleep(0.5)


def _type_line(client: QmpClient, text: str) -> None:
    """Types a command line on the guest's default layout (Qmp.EN_KEYS)."""
    for ch in text:
        if ch in Qmp.EN_KEYS:
            qcode, shifted = Qmp.EN_KEYS[ch]
        else:
            qcode, shifted = ch, False
        if shifted:
            client.key("shift", True)
            time.sleep(0.05)
            client.tap(qcode, pause=0.05)
            client.key("shift", False)
            time.sleep(0.1)
        else:
            client.tap(qcode)


def _run_from_console(client: QmpClient, output_dir: Path, command: str) -> None:
    """Starts `command` from a Command Prompt that closes behind it.

    Ctrl+Alt+T opens the console (docs/desktop/CONSOLE.md); it is ready when
    the middle of the screen, where the WM centres it, turns black. Then
    `start <command>; exit` launches the program and closes the console, so
    the program is the only new window and has the focus.
    """
    client.key("ctrl", True)
    client.key("alt", True)
    time.sleep(0.15)
    client.tap("t")
    time.sleep(0.15)
    client.key("alt", False)
    client.key("ctrl", False)
    for attempt in range(40):
        time.sleep(1.0)
        image = _capture(client, output_dir, f"00-console-{command}-{attempt:02d}")
        centre = [_pixel(image, 640 + dx, 380 + dy) for dx in (-40, 0, 40) for dy in (-20, 0, 20)]
        if all(pixel == (0, 0, 0) for pixel in centre):
            break
    else:
        raise TaskbarSmokeError("the Command Prompt did not open with Ctrl+Alt+T")
    time.sleep(1.0)
    _type_line(client, f"start {command}; exit")
    client.tap("ret")
    time.sleep(25.0)


def _expect_system_state(qmp_path: Path, output_dir: Path, serial: Path) -> None:
    """What the clicks did, asked of the system rather than read off pixels.

    The taskbar's second click minimized Notepad and left Calculator on
    screen; the volume popup's drag set the master to 50 and its speaker
    muted it. One query reads both: tasklist from the WM, `volume` from the
    kernel. Which window is ACTIVE stays with the buttons' bevels: the
    query's own Command Prompt takes the focus while it asks.
    """
    session = Session(Qmp(qmp_path), output_dir, serial)
    try:
        master, _, lines = audio_state(session, "tasklist", streams_too=False)
    finally:
        session.qmp.sock.close()
    tasks = {title: words for title, words in parse_tasklist("\n".join(lines))}
    for title, minimized in (("Notepad", True), ("Calculator", False)):
        if title not in tasks:
            raise TaskbarSmokeError(f"tasklist has no {title} window: {sorted(tasks)}")
        if ("minimized" in tasks[title]) != minimized:
            raise TaskbarSmokeError(f"the active button's click left {title} "
                                    f"{'not ' if minimized else ''}minimized")
    if master["volume"] != 50:
        raise TaskbarSmokeError(f"drag: the master volume is {master['volume']}, expected 50")
    if not master["muted"]:
        raise TaskbarSmokeError("mute: the master is not muted")


def run_taskbar_actions(qmp_path: Path, output_dir: Path, ready_wait: float, serial: Path) -> list[Path]:
    output_dir.mkdir(parents=True, exist_ok=True)
    if ready_wait:
        time.sleep(ready_wait)

    screenshots: list[Path] = []
    with QmpClient(qmp_path, timeout=5.0) as client:
        empty = _capture(client, output_dir, "00-no-windows")
        screenshots.append(output_dir / "00-no-windows.png")
        if empty.size != (1280, 800):
            raise TaskbarSmokeError(f"unexpected initial screenshot size: {empty.size}")
        _expect_strip(empty, "session start")
        _expect_clock(empty, "session start")
        # The session opens no window.
        if _button(empty, 0) != (FACE, FACE):
            raise TaskbarSmokeError("session start: a window button is already on the taskbar")

        # Two windows, each started by name from a console that closes behind
        # it: Notepad first, then Calculator, whose caption the minimize check
        # below reads.
        _run_from_console(client, output_dir, "notepad")
        first = _capture(client, output_dir, "01-solo-notepad")
        screenshots.append(output_dir / "01-solo-notepad.png")
        _expect_strip(first, "initial")
        _expect_clock(first, "initial")
        _expect_button(first, 0, True, "initial")

        _run_from_console(client, output_dir, "calc")
        second = _capture(client, output_dir, "02-dos-ventanas")
        screenshots.append(output_dir / "02-dos-ventanas.png")
        _expect_strip(second, "two windows")
        _expect_clock(second, "two windows")
        _expect_button(second, 0, False, "two windows")
        _expect_button(second, 1, True, "two windows")

        for _ in range(22):
            client.relative(-64, -64)
            time.sleep(0.03)
        # Al centro del boton 0 (x=68+80=148, y=786): Start de 64 + gap 2
        # desde el margen 2, despues medio boton de 160.
        for dx, dy in [(64, 64), (84, 64)] + [(0, 64)] * 10 + [(0, 18)]:
            client.relative(dx, dy)
        time.sleep(0.5)
        third = _capture(client, output_dir, "03-cursor-sobre-boton")
        screenshots.append(output_dir / "03-cursor-sobre-boton.png")

        client.button("left", True)
        time.sleep(0.25)
        client.button("left", False)
        time.sleep(0.6)
        time.sleep(2.0)
        fourth = _capture(client, output_dir, "04-activado")
        screenshots.append(output_dir / "04-activado.png")
        _expect_strip(fourth, "after first click")
        _expect_button(fourth, 0, True, "after first click")
        _expect_button(fourth, 1, False, "after first click")

        client.button("left", True)
        time.sleep(0.25)
        client.button("left", False)
        time.sleep(2.0)
        fifth = _capture(client, output_dir, "05-minimizado")
        screenshots.append(output_dir / "05-minimizado.png")
        _expect_strip(fifth, "after second click")
        _expect_button(fifth, 0, False, "after second click")
        # Minimizing from the taskbar hands activation to the window below,
        # and its caption must be repainted active: the same pixel it had when
        # Calculator was freshly opened and active. Nothing else repaints it
        # here, so a stale inactive caption is exactly the bug this catches.
        active_caption = _pixel(second, *CALC_CAPTION)
        if _pixel(fifth, *CALC_CAPTION) != active_caption:
            raise TaskbarSmokeError("after second click: the window left active kept an inactive caption")

        # To the clock: to the corner, then to the centre of its cell
        # (1220..1275, centre 1248,787). It opens the calendar; a second click
        # closes it and a third reopens it.
        for _ in range(22):
            client.relative(-64, -64)
            time.sleep(0.03)
        clock_x, clock_y = (1220 + 28, 775 + 12)
        steps_x = clock_x // 64
        steps_y = clock_y // 64
        for _ in range(steps_x):
            client.relative(64, 0)
            time.sleep(0.03)
        for _ in range(steps_y):
            client.relative(0, 64)
            time.sleep(0.03)
        client.relative(clock_x - steps_x * 64, clock_y - steps_y * 64)
        time.sleep(0.5)
        _click(client)
        time.sleep(3.0)
        sixth = _capture(client, output_dir, "06-reloj")
        screenshots.append(output_dir / "06-reloj.png")
        _expect_clock_popup(sixth, "clock open")
        # Toggle: cerrar y reabrir con el mismo reloj.
        _click(client)
        time.sleep(2.0)
        _click(client)
        time.sleep(3.0)
        seventh = _capture(client, output_dir, "07-reloj-toggle")
        screenshots.append(output_dir / "07-reloj-toggle.png")
        _expect_clock_popup(seventh, "clock reopened")
        # Cerrar para dejar la esquina libre y estacionar en la esquina para
        # la seccion de volumen.
        _click(client)
        time.sleep(2.0)

        # Al boton del altavoz: a la esquina y despues al centro del boton.
        for _ in range(22):
            client.relative(-64, -64)
            time.sleep(0.03)
        volume_x, volume_y = _volume_button()
        steps_x = volume_x // 64
        steps_y = volume_y // 64
        for _ in range(steps_x):
            client.relative(64, 0)
            time.sleep(0.03)
        for _ in range(steps_y):
            client.relative(0, 64)
            time.sleep(0.03)
        client.relative(volume_x - steps_x * 64, volume_y - steps_y * 64)
        time.sleep(0.5)
        client.button("left", True)
        time.sleep(0.25)
        client.button("left", False)
        time.sleep(3.0)
        sixth = _capture(client, output_dir, "08-volumen")
        screenshots.append(output_dir / "08-volumen.png")
        _expect_volume_popup(sixth, "volume open")
        # Toggle: cerrar y reabrir con el mismo boton. Si el cierre no
        # funcionara, el segundo click cerraria y el popup no estaria.
        client.button("left", True)
        time.sleep(0.25)
        client.button("left", False)
        time.sleep(2.0)
        client.button("left", True)
        time.sleep(0.25)
        client.button("left", False)
        time.sleep(3.0)
        seventh = _capture(client, output_dir, "09-volumen-toggle")
        screenshots.append(output_dir / "09-volumen-toggle.png")
        _expect_volume_popup(seventh, "volume reopened")

        # Drag the thumb to 50. At 100 it is popup x 172..181 (screen
        # 1216..1225), centre 1221,574; grabbed 5 px from its left edge, a
        # thumb left edge at 1135 gives ((1135-1054)*100+81)/162 = 50.
        # The pointer starts at the speaker cell's centre (1208,787).
        for dx, dy in ((13, -60), (0, -60), (0, -60), (0, -33)):
            client.relative(dx, dy)
            time.sleep(0.05)
        time.sleep(0.5)
        client.button("left", True)
        time.sleep(0.25)
        client.relative(-40, 0)
        time.sleep(0.2)
        client.relative(-41, 0)
        time.sleep(0.2)
        client.button("left", False)
        time.sleep(2.0)
        # Park away: the pointer would cover the thumb.
        client.relative(-564, -370)
        time.sleep(0.5)
        eighth = _capture(client, output_dir, "10-volumen-arrastrado")
        screenshots.append(output_dir / "10-volumen-arrastrado.png")
        if _pixel(eighth, 1135, 574) != LIGHT:
            raise TaskbarSmokeError("drag: thumb did not reach 50")
        if _pixel(eighth, 1225, 566) != FACE:
            raise TaskbarSmokeError("drag: old thumb spot is not empty")

        # Mute: click the speaker beside "Output device" (popup 19,49 ->
        # screen 1063,537). Its red cross and the taskbar glyph (by polling)
        # confirm it.
        client.relative(564 - 77, 370 - 37)
        time.sleep(0.5)
        client.button("left", True)
        time.sleep(0.25)
        client.button("left", False)
        time.sleep(3.0)
        client.relative(-487, -333)
        time.sleep(0.5)
        ninth = _capture(client, output_dir, "11-volumen-mute")
        screenshots.append(output_dir / "11-volumen-mute.png")
        if _pixel(ninth, 1066, 534) != (192, 0, 0):
            raise TaskbarSmokeError("mute: speaker cross missing")
        # The muted speaker, 16x16, centred in its cell (1196..1219), so at
        # x=1200..1215, y=779..794.
        _expect_icon(ninth, VOLUME_MUTED_ICON, 1200, 779, "mute: taskbar glyph did not switch")

    _expect_system_state(qmp_path, output_dir, serial)
    return screenshots
