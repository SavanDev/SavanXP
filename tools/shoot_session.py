"""Shared QMP driver for the visual desktop scenarios.

The native launcher is `tools/shoot.sh`; this module only speaks QMP against
an already-running QEMU instance.

Los eventos van por `input-send-event` y no por el `sendkey` del monitor HMP
porque hace falta SOSTENER un modificador: capturar el switcher de Alt+Tab
abierto, o hacer un Ctrl+C, exige que la modificadora siga apretada mientras
llega la letra, y sendkey siempre suelta.
"""

import argparse
import io
import json
import os
import re
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import glyphs

# Las tablas de fuente salen de la libreria construida, no del .inc: lo que se
# afirma es lo que el proceso mapea de verdad. Se leen una vez.
_FONTS = {}


def fonts():
    if not _FONTS:
        # The font tables live in pixels.c, which libgfx2d carries since the
        # toolkit split into neutral and host libraries.
        library = Path(os.environ.get("SAVANXP_OUTPUT_ROOT", "build")) / "diskfs" / "lib" / "libgfx2d.so.0.4"
        if not library.exists():
            library = Path("build/diskfs/lib/libgfx2d.so.0.4")
        try:
            _FONTS.update(glyphs.load(library))
        except (glyphs.FontError, OSError) as exc:
            raise Failure(
                "could not read the font tables from %s: %s\n"
                "This harness asserts on the glyphs libgfx2d draws; without the tables\n"
                "it can assert nothing, and would go on passing while checking nothing." % (library, exc)
            ) from None
    return _FONTS


class Qmp(object):
    def __init__(self, socket_path, timeout=60, abs_pointer=False, screen=(1280, 800)):
        # El puntero del guest es relativo (PS/2) o absoluto (virtio-tablet), y
        # eso cambia por completo como se lo lleva a una posicion. Ver move_to.
        self.abs_pointer = abs_pointer
        self.screen = screen
        # The guest's active layout, which type_line types for: the default
        # (EN) until a scenario chooses another one in the guest.
        self.layout_keys = Qmp.EN_KEYS
        deadline = time.time() + timeout
        while True:
            self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.sock.settimeout(5)
            try:
                self.sock.connect(str(socket_path))
                break
            except OSError:
                self.sock.close()
                if time.time() > deadline:
                    raise RuntimeError("no se pudo conectar a QMP en %s" % socket_path)
                time.sleep(0.2)
        self.buf = b""
        self._read()                    # saludo
        self.cmd("qmp_capabilities")

    def _read(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise RuntimeError("QMP cerro la conexion")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8"))

    def cmd(self, name, **args):
        payload = {"execute": name}
        if args:
            payload["arguments"] = args
        self.sock.sendall((json.dumps(payload) + "\r\n").encode("utf-8"))
        while True:
            msg = self._read()
            if "error" in msg:
                raise RuntimeError("QMP %s: %s" % (name, msg["error"]))
            if "return" in msg:
                return msg["return"]
            # los eventos asincronos no son respuesta a nada: se ignoran

    def key(self, qcode, down):
        self.cmd("input-send-event", events=[{
            "type": "key",
            "data": {"down": down, "key": {"type": "qcode", "data": qcode}},
        }])

    def tap(self, qcode, pause=0.12):
        self.key(qcode, True)
        time.sleep(0.05)
        self.key(qcode, False)
        time.sleep(pause)

    def chord(self, modifier, qcode):
        """Acorde real: la modificadora baja, la tecla va y viene, y sube."""
        self.key(modifier, True)
        time.sleep(0.15)
        self.tap(qcode)
        time.sleep(0.15)
        self.key(modifier, False)
        time.sleep(0.4)

    def _rel_step(self, dx, dy):
        """Un salto chico. Grande NO sirve: el mouse del guest es un PS/2
        emulado, sus paquetes llevan deltas de un byte y la cola del controlador
        es corta, asi que un delta de cientos de pixeles se parte en una rafaga
        que el guest no alcanza a drenar y se pierde entera."""
        events = []
        if dx:
            events.append({"type": "rel", "data": {"axis": "x", "value": int(dx)}})
        if dy:
            events.append({"type": "rel", "data": {"axis": "y", "value": int(dy)}})
        if events:
            self.cmd("input-send-event", events=events)
            time.sleep(0.03)

    def _abs_move(self, x, y):
        """Puntero absoluto (virtio-tablet): se manda la posicion y listo.

        El eje absoluto de QMP va en el rango normalizado 0..32767 mapeado sobre
        el tamano de pantalla, no en pixeles."""
        width, height = self.screen
        self.cmd("input-send-event", events=[
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 // max(width - 1, 1))}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 // max(height - 1, 1))}}])
        time.sleep(0.5)

    def move_to(self, x, y):
        """Lleva el cursor a (x, y), por pasos.

        El mouse es RELATIVO y no hay forma de leer donde esta el cursor, asi
        que primero se lo empuja contra la esquina: el WM clampea a [0, ancho-1],
        o sea que pasarse deja el cursor en (0,0), el unico origen conocido.
        Despues se avanza hasta el destino. Todo de a pasos de 64 px.
        """
        if self.abs_pointer:
            self._abs_move(x, y)
            return

        step = 64
        for _ in range((1280 // step) + 2):
            self._rel_step(-step, -step)
        time.sleep(0.2)

        moved_x = 0
        moved_y = 0
        while moved_x < x or moved_y < y:
            dx = min(step, x - moved_x) if moved_x < x else 0
            dy = min(step, y - moved_y) if moved_y < y else 0
            self._rel_step(dx, dy)
            moved_x += dx
            moved_y += dy
        time.sleep(0.5)

    def click(self, button="left"):
        self.cmd("input-send-event", events=[
            {"type": "btn", "data": {"down": True, "button": button}}])
        time.sleep(0.25)
        self.cmd("input-send-event", events=[
            {"type": "btn", "data": {"down": False, "button": button}}])
        time.sleep(0.6)

    def wheel(self, ticks):
        """Gira la rueda `ticks` muescas: positivo hacia arriba.

        QEMU modela la rueda como dos botones que se aprietan y se sueltan
        (wheel-up / wheel-down), no como un eje: hay que mandar el par entero
        por muesca o el guest no ve nada. El backend PS/2 lo traduce al cuarto
        byte del paquete IntelliMouse, el virtio a REL_WHEEL.
        """
        button = "wheel-up" if ticks > 0 else "wheel-down"
        for _ in range(abs(ticks)):
            self.cmd("input-send-event", events=[
                {"type": "btn", "data": {"down": True, "button": button}}])
            self.cmd("input-send-event", events=[
                {"type": "btn", "data": {"down": False, "button": button}}])
            time.sleep(0.15)
        time.sleep(0.6)

    def type_text(self, text):
        # QEMU's qcodes are not characters: the space bar is "spc". Letters
        # and digits do match their character.
        #
        # Punctuation does NOT go here. A qcode is the PHYSICAL key, and the
        # guest translates it with its active layout: on ES-LA, "slash" (the
        # key that says / on a US keyboard) types a dash. type_line knows
        # where each layout puts the punctuation.
        for ch in text:
            self.tap("spc" if ch == " " else ch, pause=0.12)

    # The punctuation a command line needs, per layout: (qcode, shifted). A
    # qcode is the physical key, so a symbol is wherever the layout puts it.
    # EN, US English, is the guest's default.
    EN_KEYS = {
        " ": ("spc", False),
        ";": ("semicolon", False),
        ":": ("semicolon", True),
        ".": ("dot", False),
        ",": ("comma", False),
        "-": ("minus", False),
        "_": ("minus", True),
        "/": ("slash", False),
        "=": ("equal", False),
        '"': ("apostrophe", True),
        ">": ("dot", True),
        "<": ("comma", True),
    }

    # Latin American Spanish, for a scenario that chooses it; "less" is the
    # ISO key left of Z.
    ES_LA_KEYS = {
        " ": ("spc", False),
        ";": ("comma", True),
        ":": ("dot", True),
        ".": ("dot", False),
        ",": ("comma", False),
        "-": ("slash", False),
        "_": ("slash", True),
        "/": ("7", True),
        "=": ("0", True),
        '"': ("2", True),
        ">": ("less", True),
        "<": ("less", False),
    }

    def type_line(self, text):
        """Types a command line on the guest's active layout (layout_keys):
        letters, digits and the punctuation in its map. Upper case letters go
        with Shift."""
        for ch in text:
            if ch in self.layout_keys:
                qcode, shifted = self.layout_keys[ch]
            elif ch.isalpha() and ch.isupper():
                qcode, shifted = ch.lower(), True
            elif ch.isalnum():
                qcode, shifted = ch, False
            else:
                raise ValueError("type_line: no key for %r on the active layout" % ch)
            if shifted:
                self.key("shift", True)
                time.sleep(0.05)
                self.tap(qcode, pause=0.05)
                self.key("shift", False)
                time.sleep(0.1)
            else:
                self.tap(qcode, pause=0.12)


# The kernel's periodic measurements share the serial port with everything
# else and can land between the lines of a query's answer.
STATS_LINE = re.compile(r"^[a-z0-9]+-stats: ")
# The longest command line sh takes whole: its buffer is 256 bytes.
SH_LINE_MAX = 255
# A line of tasklist's table: "PID  STATUS  TITLE", the status being "-" or
# words separated by commas (system/tasklist/tasklist.c).
TASKLIST_LINE = re.compile(r"^(\d+) +(\S+) +(.*)$")


def parse_tasklist(text):
    """The windows in tasklist's output: [(title, set of status words)].

    Other lines in the same answer (a header, another command's output) are
    skipped."""
    tasks = []
    for line in text.split("\n"):
        match = TASKLIST_LINE.match(line)
        if match:
            words = set() if match.group(2) == "-" else set(match.group(2).split(","))
            tasks.append((match.group(3), words))
    return tasks


class Session(object):
    def __init__(self, qmp, out_dir, serial=None):
        self.qmp = qmp
        self.out = out_dir
        # The guest's serial log, for a scenario that restarts the machine and
        # has to know the new boot reached init.
        self.serial = serial
        self.index = 0
        self.progman_open = False

    def open_progman(self):
        """Opens Program Manager from the Start menu, as a user would.

        Only what tests the Start menu or Program Manager themselves goes this
        way; every other program is opened by name through the console (run).
        The menu is mouse only: Programs opens the group list, System opens its
        level-2 cascade, and Program Manager is found by its text there.
        """
        if self.progman_open:
            return
        probe = self.shot("before-progman")
        self.qmp.move_to(*start_button_center(probe))
        self.qmp.click()
        image = wait_menu_open(self, "menu-for-progman")
        self.qmp.move_to(*startmenu_entry_point(image, STARTMENU_PROGRAMS))
        self.qmp.click()
        time.sleep(STARTMENU_CASCADE_WAIT)
        image = self.shot("menu-for-progman-programs")
        system_group = find_in_submenu(image, "System")
        if system_group is None:
            raise Failure("the Programs cascade does not list System")
        self.qmp.move_to(system_group[0] + 20, system_group[1] + 6)
        self.qmp.click()
        time.sleep(STARTMENU_CASCADE_WAIT)
        image = self.shot("menu-for-progman-system")
        origin = find_in_submenu2(image, "Program Manager")
        if origin is None:
            # A cascade taller than the screen scrolls: the wheel takes it to
            # its end.
            self.qmp.move_to(SUBMENU_X + 200, (image.size[1] - TASKBAR_HEIGHT) // 2)
            self.qmp.wheel(-30)
            time.sleep(1.5)
            image = self.shot("menu-progman-scrolled")
            origin = find_in_submenu2(image, "Program Manager")
        if origin is None:
            raise Failure("the Start menu does not list Program Manager")
        self.qmp.move_to(origin[0] + 20, origin[1] + 6)
        self.qmp.click()
        time.sleep(25)
        self.progman_open = True

    def open_console(self, timeout=40.0):
        """Opens a Command Prompt with Ctrl+Alt+T and waits until it shows.

        The console is the way into every program now (docs/desktop/CONSOLE.md,
        "In the smokes"): one hotkey, no menu to find by its text and no icon
        grid to count. It is ready when the middle of the screen, where the WM
        centres it, turns into the black of its screen buffer.
        """
        def centre_black(image):
            centre = [image.getpixel((640 + dx, 380 + dy)) for dx in (-40, 0, 40) for dy in (-20, 0, 20)]
            return all(pixel == (0, 0, 0) for pixel in centre)

        # A program that already paints the middle black (Doom, a demo) would
        # make the check pass before the console is there: then only time says
        # when it is.
        already_black = centre_black(self.shot("before-console"))
        self.qmp.key("ctrl", True)
        self.qmp.key("alt", True)
        time.sleep(0.15)
        self.qmp.tap("t")
        time.sleep(0.15)
        self.qmp.key("alt", False)
        self.qmp.key("ctrl", False)
        if already_black:
            time.sleep(10.0)
            return self.shot("console-open")
        deadline = time.time() + timeout
        while time.time() < deadline:
            time.sleep(1.0)
            image = self.shot("console-wait")
            if centre_black(image):
                time.sleep(1.0)
                return image
        raise Failure("the Command Prompt did not open with Ctrl+Alt+T")

    def run(self, command, wait=25):
        """Starts `command` from a Command Prompt that closes behind it.

        `start <command>; exit`: the console opens, launches the program
        without waiting for it, and exits, so the program is the only new
        window and has the focus.
        """
        self.open_console()
        self.qmp.type_line("start %s; exit" % command)
        self.qmp.tap("ret")
        time.sleep(wait)

    def query(self, command, timeout=60.0):
        """Runs `command` in a Command Prompt and returns what it printed.

        This is how a scenario asks the system instead of reading the screen
        (AGENTS.md, "Minimum verification"): the output goes to /dev/serial,
        between two markers, and is read back from the serial log. `command`
        may chain several with `;`, each redirected on its own; a `cd` among
        them shortens the paths of the rest.
        """
        if self.serial is None:
            raise Failure("query needs the guest serial log")
        self.queries = getattr(self, "queries", 0) + 1
        tag = "Q%d" % self.queries
        parts = [part.strip() for part in command.split(";")]
        line = "; ".join(part if part.startswith("cd ") else part + " > /dev/serial" for part in parts)
        line = "echo %s-BEGIN > /dev/serial; %s; echo %s-END > /dev/serial; exit" % (tag, line, tag)
        # sh reads a line into 256 bytes (sh_read_line in sh.c) and drops the
        # rest without a word, the closing marker and the exit with it.
        if len(line) > SH_LINE_MAX:
            raise ValueError("query: %d characters, sh takes %d: %s" % (len(line), SH_LINE_MAX, command))
        self.open_console()
        self.qmp.type_line(line)
        self.qmp.tap("ret")
        # A marker counts only as a line of its own: the typed command holds
        # the same words, followed by a space.
        begin = re.compile(r"^%s-BEGIN\r?$" % tag, re.M)
        end = re.compile(r"^%s-END\r?$" % tag, re.M)
        deadline = time.time() + timeout
        while time.time() < deadline:
            time.sleep(1.0)
            with io.open(self.serial, "r", encoding="utf-8", errors="replace") as fh:
                text = fh.read()
            first = begin.search(text)
            last = end.search(text, first.end()) if first else None
            if last:
                time.sleep(1.0)  # The console's exit, before the next action.
                lines = text[first.end():last.start()].replace("\r", "").split("\n")
                return "\n".join(line for line in lines if line and not STATS_LINE.match(line))
        raise Failure("query got no answer on the serial log: " + command)

    def serial_mark(self):
        """Where the serial log ends now, for wait_serial to search after."""
        if self.serial is None:
            raise Failure("this scenario reads the guest serial log")
        with io.open(self.serial, "r", encoding="utf-8", errors="replace") as fh:
            return len(fh.read())

    def wait_serial(self, pattern, since, label, timeout=30.0):
        """Waits for a line matching `pattern` written after `since`; its match."""
        regex = re.compile(pattern, re.M)
        deadline = time.time() + timeout
        while True:
            with io.open(self.serial, "r", encoding="utf-8", errors="replace") as fh:
                match = regex.search(fh.read(), since)
            if match:
                return match
            if time.time() >= deadline:
                raise Failure(label)
            time.sleep(0.5)

    def ls(self, *paths):
        """The names in each folder, one query for all: {path: set(names)}."""
        tags = ["L%d" % index for index in range(len(paths))]
        parts = []
        for tag, path in zip(tags, paths):
            parts += ["echo %s" % tag, "ls %s" % path]
        text = self.query("; ".join(parts))
        result = {path: set() for path in paths}
        current = None
        for name in text.split("\n"):
            if name in tags:
                current = paths[tags.index(name)]
            elif current is not None and name:
                result[current].add(name)
        return result

    def shot(self, name):
        self.index += 1
        stem = "%02d-%s" % (self.index, name)
        ppm = os.path.join(self.out, stem + ".ppm")
        png = os.path.join(self.out, stem + ".png")
        if os.path.exists(ppm):
            os.remove(ppm)
        self.qmp.cmd("screendump", filename=ppm)
        for _ in range(60):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 0:
                time.sleep(0.3)
                break
            time.sleep(0.2)
        else:
            raise RuntimeError("screendump no produjo " + ppm)
        from PIL import Image
        image = Image.open(ppm).convert("RGB")
        image.save(png)
        os.remove(ppm)
        print("  captura:", os.path.basename(png))
        return image

    # Every program by its name, through the Command Prompt (run). Before the
    # console these walked Program Manager's icon grid and counted positions
    # in a list sorted by name, which moved whenever a program was added.
    def open_calc(self):
        self.run("calc")

    def open_files(self):
        self.run("filesapp")

    # Files with no folder opens My Computer; the scenarios that work in the
    # user's folders start there by name.
    def open_files_profile(self):
        self.run("filesapp /users/user")

    def open_notepad(self):
        self.run("notepad")

    def open_paint(self):
        self.run("paint")

    def open_webview(self):
        self.run("webview")

    def open_mediaplayer(self):
        self.run("mediaplayer")

    def open_mines(self):
        self.run("mines")

    def open_ccleste(self):
        # An external port: sh finds it in /bin.
        self.run("ccleste")

    def open_doom(self):
        # External too. The scenario that needs Doom checks it is installed.
        self.run("doomgeneric")

    def open_appwiz(self):
        self.run("appwiz")

    def open_system_properties(self):
        self.run("aboutapp")

    def open_task_manager(self):
        self.run("taskmgr")


# Paleta de sxgui, para leer los pixeles con el mismo vocabulario con el que se
# dibujaron (savanxp/sxgui.h).
FACE = (192, 192, 192)
LIGHT = (255, 255, 255)
SHADOW = (128, 128, 128)
DARK = (0, 0, 0)
# El editor pinta su campo con SXGUI_COLOR_FIELD y el texto con SXGUI_COLOR_TEXT,
# que son SXGUI_COLOR_FACE y SXGUI_COLOR_TEXT en sxchrome.h. Espejo, como los de
# la barra de tareas.
FIELD = (255, 255, 255)
TEXT = (0, 0, 0)
SELECT = (0, 0, 128)
SELECT_TEXT = (255, 255, 255)

# El azul de los links (WEBVIEW_LINK_COLOR en webview.c): la asercion lo usa
# con solid_only porque el repintado azul va SOBRE el negro y los bordes
# antialiaseados no salen del blend contra fondo que modela find_text.
LINK = (0, 0, 255)

# Interlineado del toolkit, no de la fuente: sxgui_row_height() en sxgui.c es
# gfx_text_height() + 4. La fuente Noto viene con SX_NOTO_ASCENT 14 y DESCENT 4, o
# sea un LINE_HEIGHT de 18 sin ningun leading, y el toolkit suma 4 encima. Mismo
# convenio que la barra: si sxgui_row_height cambia, esto cambia con el.
SXGUI_ROW_LEADING = 4

# The taskbar's geometry, mirrored from windowd_layout.h and desktop_taskbar.c.
# When either changes this harness has to change with it -- which is the point:
# the number no longer lives only in the code. The two highlight lines along the
# top edge count toward the top margin, so it is 3 and the bottom one is 1.
TASKBAR_HEIGHT = 28
TASKBAR_MARGIN = 2
TASKBAR_MARGIN_TOP = 3
TASKBAR_MARGIN_BOTTOM = 1
TASKBAR_START_WIDTH = 64
TASKBAR_BUTTON_WIDTH = 160
TASKBAR_BUTTON_GAP = 2
STARTMENU_WIDTH = 176
STARTMENU_STRIP_WIDTH = 24
STARTMENU_MARGIN = 2
# The NT 4 proportions of desktop_startmenu.c: 28px rows -- the Programs and
# Settings entries -- and a footer of two etched separator lines, the gap
# under them and two rows.
STARTMENU_ROW_HEIGHT = 28
STARTMENU_ENTRIES = 2
STARTMENU_FOOTER_GAP = 5
STARTMENU_FOOTER_HEIGHT = 2 + STARTMENU_FOOTER_GAP + 2 * STARTMENU_ROW_HEIGHT
STARTMENU_HEIGHT = 2 * STARTMENU_MARGIN + STARTMENU_ENTRIES * STARTMENU_ROW_HEIGHT + STARTMENU_FOOTER_HEIGHT
STARTMENU_PROGRAMS = 0
STARTMENU_SETTINGS = 1
# The cascade (desktop_submenu.c) opens at the menu's right edge, overlapping
# it by 3px, sized to its content and moved up only as far as it needs to fit.
# When it is taller than the work area it fills it and a 12px arrow strip sits
# at its top and bottom, each arrow 7px wide centred in the strip.
SUBMENU_X = TASKBAR_MARGIN + STARTMENU_WIDTH - 3
SUBMENU_MAX_WIDTH = 320
SUBMENU_SCROLL_STRIP_HEIGHT = 12
# How long resting on an entry takes to open its cascade, plus a margin for a
# frame to come out under TCG.
STARTMENU_CASCADE_WAIT = 2.0


class Failure(Exception):
    pass


def button_rect(image, index):
    width, height = image.size
    base = TASKBAR_MARGIN + TASKBAR_START_WIDTH + TASKBAR_BUTTON_GAP
    return (
        base + index * (TASKBAR_BUTTON_WIDTH + TASKBAR_BUTTON_GAP),
        height - TASKBAR_HEIGHT + TASKBAR_MARGIN_TOP,
        TASKBAR_BUTTON_WIDTH,
        TASKBAR_HEIGHT - TASKBAR_MARGIN_TOP - TASKBAR_MARGIN_BOTTOM,
    )


def start_button_center(image):
    width, height = image.size
    return (
        TASKBAR_MARGIN + TASKBAR_START_WIDTH // 2,
        height - TASKBAR_HEIGHT // 2,
    )


def startmenu_rect(image):
    width, height = image.size
    return (
        TASKBAR_MARGIN,
        height - TASKBAR_HEIGHT - STARTMENU_HEIGHT,
        STARTMENU_WIDTH,
        STARTMENU_HEIGHT,
    )


def startmenu_entry_point(image, entry):
    """The middle of a cascading entry's row, left of its arrow."""
    mx, my, mw, mh = startmenu_rect(image)
    return mx + 100, my + STARTMENU_MARGIN + entry * STARTMENU_ROW_HEIGHT + STARTMENU_ROW_HEIGHT // 2


def startmenu_footer_point(image, action):
    """The middle of Shut Down... (0) or Restart... (1)."""
    mx, my, mw, mh = startmenu_rect(image)
    footer_y = (my + STARTMENU_MARGIN + STARTMENU_ENTRIES * STARTMENU_ROW_HEIGHT + 2 + STARTMENU_FOOTER_GAP
                + action * STARTMENU_ROW_HEIGHT)
    return mx + 100, footer_y + STARTMENU_ROW_HEIGHT // 2


def submenu_box(image):
    """Where the level-1 cascade can be: right of the menu, above the taskbar."""
    width, height = image.size
    return (SUBMENU_X, 0, min(width, SUBMENU_X + SUBMENU_MAX_WIDTH), height - TASKBAR_HEIGHT)


def submenu_level2_box(image):
    """Where the level-2 cascade can be: right of level 1, above the taskbar."""
    width, height = image.size
    return (SUBMENU_X + 120, 0, min(width, SUBMENU_X + SUBMENU_MAX_WIDTH * 2), height - TASKBAR_HEIGHT)


def find_in_submenu(image, text):
    """The origin of `text` drawn in the level-1 cascade, black on face, or None."""
    return find_text(image, submenu_box(image), text, TEXT, FACE, solid_only=True)[0]


def find_in_submenu2(image, text):
    """The origin of `text` drawn in the level-2 cascade, black on face, or None."""
    return find_text(image, submenu_level2_box(image), text, TEXT, FACE, solid_only=True)[0]


def expect_pixel(image, x, y, colour, label):
    got = image.getpixel((x, y))
    if got != colour:
        raise Failure("%s: pixel (%d,%d) es %s, esperaba %s" % (label, x, y, got, colour))


def expect_button(image, index, active, label):
    """An active window's button is sunken and its face dithered.

    The most useful assertion about this bar: the relief encodes DIRECTLY which
    window is active, so checking it proves the whole chain -- click, request
    to the WM, state change, list republication and the client's repaint --
    without reading a single variable.

    The NT 4 frame (taskbar_button_frame): raised is white above and to the
    left and black below and to the right; sunken is grey and white. The face
    of the active button alternates white and face grey, starting white at its
    top left corner, which a button merely held down does not have.
    """
    x, y, w, h = button_rect(image, index)
    top_left = SHADOW if active else LIGHT
    bottom_right = LIGHT if active else DARK
    state = "sunken" if active else "raised"
    expect_pixel(image, x, y, top_left, "%s: button %d %s (top-left edge)" % (label, index, state))
    expect_pixel(image, x + w - 1, y + h - 1, bottom_right,
                 "%s: button %d %s (bottom-right edge)" % (label, index, state))
    expect_pixel(image, x + 2, y + 2, LIGHT if active else FACE,
                 "%s: button %d face (dither)" % (label, index))
    expect_pixel(image, x + 3, y + 2, FACE,
                 "%s: button %d face" % (label, index))


def expect_taskbar_present(image, label):
    width, height = image.size
    # Right of the buttons and left of the tray (138 px wide, 2 px from the
    # edge): the strip has to be bare face there. Further right is the clock,
    # whose digits change.
    expect_pixel(image, width - TASKBAR_MARGIN - 138 - 20, height - (TASKBAR_HEIGHT // 2), FACE,
                 "%s: the taskbar strip" % label)


def find_text(image, box, text, colour, background, which="body", solid_only=False):
    """Locates a drawn string, or reports the closest thing to it.

    Returns (origin, best_at, matched, total), where origin is the text origin --
    the arguments gfx_blit_text was called with -- or None when nothing matched.
    `matched` counts the glyph's own pixels that came out right at the best offset,
    which is what lets the failure message say something useful.

    No se busca una posicion esperada: se busca ALGUNA. La afirmacion es que las
    letras estan escritas asi, en ese color, sobre ese fondo, en algun punto del
    area -- no que estan donde el codigo dice. Asi el harness no depende de la
    geometria interna del control que se esta mirando, que es justo lo que cambia
    cada vez que se toca el toolkit.

    solid_only mira unicamente los pixeles del glifo con cobertura 255, que
    gfx_pixel_blend escribe tal cual. Es lo que hay que usar cuando el fondo no es
    plano -- el titulo de la ventana activa es un degradado, y una mezcla contra
    un degradado no se puede predecir con un solo color. Se pierde el borde
    anti-aliasing, pero el nucleo del glifo sigue identificando la letra y la
    posicion, que es lo que se queria afirmar.
    """
    font = fonts()[which]
    pattern = glyphs.render(font, 0, 0, text, colour, background, (0, 0, 1 << 20, 1 << 20))
    if solid_only:
        pattern = {at: rgb for at, rgb in pattern.items() if rgb == tuple(colour)}
    if not pattern:
        raise Failure("el texto %r no tiene un solo pixel: nada que afirmar" % text)

    x0, y0, x1, y1 = box
    region = image.crop((x0, y0, x1, y1))
    pixels = region.load()
    region_w, region_h = region.size

    # Ancla: el pixel del patron cuyo color aparece MENOS veces en la region. Un
    # color solido es comun en cualquier interfaz --el negro del texto hay que
    # descartarlo--, mientras que un tono de anti-aliasing casi no aparece en
    # ningun otro sitio, asi que las posiciones candidatas son pocas en vez de miles.
    counts = {}
    for value in list(region.getdata()):
        counts[value] = counts.get(value, 0) + 1
    anchor_dx, anchor_dy = min(pattern, key=lambda k: (counts.get(pattern[k], 0), k))
    anchor_colour = pattern[anchor_dx, anchor_dy]

    items = list(pattern.items())
    best_matched = 0
    best_at = None
    for py in range(region_h):
        for px in range(region_w):
            if pixels[px, py] != anchor_colour:
                continue
            ox = px - anchor_dx
            oy = py - anchor_dy
            matched = 0
            for (dx, dy), expected in items:
                sx = ox + dx
                sy = oy + dy
                if not (0 <= sx < region_w and 0 <= sy < region_h):
                    continue
                if pixels[sx, sy] == expected:
                    matched += 1
            if matched == len(pattern):
                return ((x0 + ox, y0 + oy), None, matched, len(pattern))
            if matched > best_matched:
                best_matched = matched
                best_at = (x0 + ox, y0 + oy)
    return (None, best_at, best_matched, len(pattern))


def expect_text(image, box, text, colour, background, label, which="body", solid_only=False):
    """Falla si la cadena no esta dibujada, y dice cuanto le faltaba si casi lo estaba."""
    if tuple(colour) == tuple(background):
        # Texto del color del fondo es indistinguible de no dibujar nada: todos sus
        # pixels salen igual que el fondo, asi que "esta escrito" y "no esta escrito"
        # dejan la misma pantalla. Afirmar eso seria un paso en falso con forma de
        # comprobacion -- y hay una trampa concreta aqui, porque SXGUI_COLOR_FACE
        # es tambien el fondo de la barra de tareas, de modo que buscar una etiqueta
        # en FACE sobre FACE coincide en cualquier parte de la pantalla.
        #
        # Si el texto se dibuja con el color equivocado, esto tiene que decirse, no
        #decir "no lo encontre".
        raise Failure(
            "%s: no se puede afirmar %r en %s sobre el mismo color %s: pintar texto del "
            "color del fondo es lo mismo que no pintar nada. Si el codigo dibuja el "
            "texto en ese color, esto es un fallo del codigo y no del harness." % (
                label, text, colour, background,
            )
        )
    origin, best_at, matched, total = find_text(image, box, text, colour, background, which, solid_only)
    if origin is not None:
        return (origin[0], origin[1])
    where = "(%d,%d)" % best_at if best_at else "ningun sitio"
    raise Failure(
        "%s: %r no aparece escrito en pantalla. Lo mejor que hubo fueron %d de %d "
        "pixeles del glifo, en %s. Son el texto equivocado, el color equivocado, o "
        "nada dibujado." % (label, text, matched, total, where)
    )


def scenario_desktop(s):
    s.shot("sesion")


def scenario_alttab(s):
    s.open_notepad()
    s.shot("notepad-abierto")
    # Con Alt sostenido el switcher queda abierto y se puede capturar; un tap
    # normal lo abriria y cerraria entre dos frames.
    s.qmp.key("alt", True)
    time.sleep(0.2)
    s.qmp.tap("tab")
    time.sleep(1.5)
    s.shot("switcher")
    s.qmp.key("alt", False)
    time.sleep(2.0)
    s.shot("cambiado")


def scenario_clipboard(s):
    s.open_notepad()
    s.qmp.type_text("hola mundo")
    time.sleep(1.0)
    s.qmp.chord("shift", "home")
    time.sleep(1.0)
    s.shot("seleccion")
    s.qmp.chord("ctrl", "c")
    time.sleep(0.8)
    s.qmp.tap("end")
    time.sleep(0.8)
    s.qmp.chord("ctrl", "v")
    time.sleep(2.0)
    s.shot("pegado")


def scenario_calc(s):
    """Calculadora: la pantalla alineada a la derecha y el bloque numerico.

    Se teclea por el KEYPAD a proposito. Es el unico camino que no depende del
    layout activo del guest -- kp_add/kp_multiply/kp_divide dan siempre + * /
    (kernel/ps2.cpp, translate_keypad) -- y ademas es el que una persona usaria
    para hacer una cuenta. Los digitos del keypad necesitan NumLock puesto, que
    arranca apagado.
    """
    s.open_calc()
    s.shot("calc-abierta")
    s.qmp.tap("num_lock", pause=0.6)
    for key in ("kp_1", "kp_2", "kp_5"):
        s.qmp.tap(key, pause=0.3)
    s.qmp.tap("kp_divide", pause=0.4)
    s.qmp.tap("kp_8", pause=0.4)
    s.qmp.tap("kp_enter", pause=1.8)
    s.shot("calc-division")
    # Raiz del resultado: el caso que llena la pantalla de decimales y deja ver
    # que el numero crece hacia la izquierda.
    s.qmp.tap("q", pause=1.8)
    s.shot("calc-raiz")


def scenario_mines(s):
    """Buscaminas: el tablero en sus tres estados dibujables a voluntad.

    Todo por TECLADO, que es lo que lo vuelve determinista: con el mouse habria
    que acertarle a una celda de 16 px calculando la posicion de la ventana, y
    el mismo gesto daria una captura distinta en cada corrida. Las flechas mueven
    el cursor, Enter descubre y F pone bandera (mines.c, on_key).

    Lo que hay que mirar: los dos contadores de LEDs y la cara en el panel, el
    bisel levantado de las celdas tapadas contra el hundido del tablero, los
    colores de los numeros y la bandera roja.
    """
    s.open_mines()
    s.shot("mines-abierto")

    # La primera flecha solo hace aparecer el cursor en (0,0); las siguientes lo
    # mueven. Se va al centro, que es donde una primera jugada abre una cascada
    # grande en vez de una sola celda contra el borde.
    s.qmp.tap("down", pause=0.4)
    for _ in range(4):
        s.qmp.tap("right", pause=0.25)
    for _ in range(4):
        s.qmp.tap("down", pause=0.25)
    s.qmp.tap("ret", pause=1.5)
    s.shot("mines-descubierto")

    # Bandera en una celda tapada del borde: el contador de minas tiene que
    # bajar de 010 a 009 en la misma captura.
    for _ in range(4):
        s.qmp.tap("up", pause=0.25)
    s.qmp.tap("f", pause=1.2)
    s.shot("mines-bandera")

    # About en Principiante, el caso que motivo las ventanas con dueno
    # (docs/desktop/OWNED_WINDOWS.md): el dialogo mide casi el doble que la ventana del
    # tablero. Lo que hay que mirar: sale ENTERO, con marco y titulo del WM,
    # centrado sobre el buscaminas y encima de el. ESC lo cierra desde el
    # teclado, que el WM le rutea al dialogo por ser la ventana activa.
    s.qmp.move_to(660, 332)
    s.qmp.click()
    s.shot("mines-menu-ayuda")
    s.qmp.move_to(700, 354)
    s.qmp.click()
    time.sleep(1.5)
    s.shot("mines-about")
    s.qmp.tap("esc", pause=1.2)
    s.shot("mines-about-cerrado")

    # Cambio de nivel, POR MOUSE: el menu no tiene acceso por teclado y los
    # niveles no tienen atajo. Va al final para no correrle las coordenadas a
    # las capturas de arriba.
    #
    # Lo que hay que mirar en las dos ultimas: la ventana tiene que CRECER con
    # el tablero de Experto en vez de quedarse del tamano de Principiante con
    # el tablero grande recortado. Es la mitad "el programa sigue eligiendo su
    # tamano" del flag de ventana fija (docs/desktop/WM_SUBSYSTEM.md).
    s.qmp.move_to(613, 332)
    s.qmp.click()
    s.shot("mines-menu-nivel")

    s.qmp.move_to(632, 433)
    s.qmp.click()
    time.sleep(1.0)
    s.shot("mines-experto")

    # Alt+F4 con teclas reales: el primero cierra el About (es la ventana
    # activa, y a un dialogo se le pide cancelar), el segundo el buscaminas.
    # La ventana crecio con Experto pero su esquina no se movio, asi que el
    # menu Help sigue en el mismo lugar.
    s.qmp.move_to(660, 332)
    s.qmp.click()
    s.qmp.move_to(700, 354)
    s.qmp.click()
    time.sleep(1.5)
    s.shot("mines-experto-about")
    s.qmp.chord("alt", "f4")
    time.sleep(1.0)
    s.shot("mines-alt-f4-dialogo")
    s.qmp.chord("alt", "f4")
    time.sleep(1.5)
    s.shot("mines-alt-f4-ventana")


def scenario_paint(s):
    """Paint: toolbox on the left, picture in the workspace, colours below.

    All by KEYBOARD, like mines: 1-8 switch tools and the status bar shows it.
    The status text is asserted anywhere on screen (find_text), not at a
    position: the harness does not depend on the window's internal geometry,
    which is what changes every time the layout is touched.
    """
    s.open_paint()
    # solid_only en las cinco: el borde antialiaseado de estos glifos sale
    # hasta 8 niveles distinto entre el host y el guest (medido: 283/287 en
    # "(untitled)", 4 pixeles de franja). El nucleo con cobertura 255 sigue
    # identificando cada letra y su posicion, que es lo que se afirma.
    image = s.shot("paint-abierta")
    expect_text(image, (0, 0, 1280, 800), "(untitled)", TEXT, FACE, "la barra de estado de paint",
                solid_only=True)
    expect_text(image, (0, 0, 1280, 800), "Pencil", TEXT, FACE, "la herramienta inicial de paint",
                solid_only=True)
    expect_text(image, (0, 0, 1280, 800), "undo 0", TEXT, FACE, "el undo vacio de paint",
                solid_only=True)
    s.qmp.tap("2", pause=2.0)
    image = s.shot("paint-pincel")
    expect_text(image, (0, 0, 1280, 800), "Brush 9px", TEXT, FACE, "el pincel en la barra de paint",
                solid_only=True)
    s.qmp.tap("5", pause=2.0)
    image = s.shot("paint-cubo")
    expect_text(image, (0, 0, 1280, 800), "Fill", TEXT, FACE, "el cubo en la barra de paint",
                solid_only=True)
    s.qmp.tap("8", pause=2.0)
    image = s.shot("paint-elipse")
    expect_text(image, (0, 0, 1280, 800), "Ellipse", TEXT, FACE, "la elipse en la barra de paint",
                solid_only=True)


def files_choose_view(s, image, item):
    """Picks `item` ("Large Icons" or "Details") from Files' View menu."""
    title = find_text(image, (0, 0, 1280, 770), "View", TEXT, FACE)[0]
    if title is None:
        raise Failure("Files has no View menu")
    s.qmp.move_to(title[0] + 6, title[1] + 4)
    s.qmp.click()
    time.sleep(1.0)
    image = s.shot("files-view-menu")
    entry = find_text(image, (0, 0, 1280, 770), item, TEXT, FACE)[0]
    if entry is None:
        raise Failure("the View menu has no %s" % item)
    s.qmp.move_to(entry[0] + 6, entry[1] + 4)
    s.qmp.click()
    time.sleep(1.2)
    return s.shot("files-view-" + item.lower().replace(" ", "-"))


def scenario_files(s):
    """Files: the window with the most different controls at once.

    Address bar, button, the folder as Large Icons and then as a details list
    with column headers, and a two-pane status bar: if a toolkit margin or
    indent slips, it shows here. The folder opens with nothing selected; the
    first arrow selects the first icon and the next one moves right, so the
    highlighted item is in view too.
    """
    s.open_files_profile()
    image = s.shot("files-raiz")
    if find_text(image, (0, 0, 1280, 770), "Type", TEXT, FACE)[0] is not None:
        raise Failure("Files does not open as Large Icons")
    s.qmp.tap("down", pause=0.6)
    s.qmp.tap("right", pause=1.2)
    s.shot("files-seleccion")
    image = files_choose_view(s, image, "Details")
    expect_text(image, (0, 0, 1280, 770), "Type", TEXT, FACE,
                "View > Details shows the column headers")
    # Back to Large Icons, in a folder bigger than the window: End has to
    # scroll the grid so the last item is in view, with the bar beside it.
    files_choose_view(s, image, "Large Icons")
    s.qmp.chord("alt", "f4")
    time.sleep(1.5)
    s.run("filesapp /bin")
    s.qmp.tap("end", pause=1.2)
    s.shot("files-bin-end")
    # The profile mixes folders with .cfg and .ini files, so it is where the
    # per-type icon layer resolves more than one type at once, and the shots
    # above serve as the catalog's regression at both sizes.


def scenario_filesmenu(s):
    """An application's context menu (docs/desktop/DESKTOP_ICONS.md#phase-4).

    Files opens on the user's profile, where the Desktop folder is. A right
    click on its icon's name opens the item's menu in a popup window of its own; the
    window keeps the keyboard, so the arrows and Enter choose Send To
    Desktop, and the desktop shows the new shortcut once it re-reads its
    folder.
    """
    WHITE = (255, 255, 255)
    s.open_files_profile()
    image = s.shot("files")
    origin = find_text(image, (0, 0, 1280, 770), "Desktop", TEXT, FIELD)[0]
    if origin is None:
        raise Failure("Files does not list the Desktop folder")
    s.qmp.move_to(origin[0] + 10, origin[1] + 6)
    s.qmp.click("right")
    time.sleep(1.5)
    image = s.shot("files-menu")
    expect_text(image, (0, 0, 1280, 770), "Send To Desktop", TEXT, FACE,
                "a right click on a row opens its menu")
    # Down from nothing is Open; the separator is skipped on the way.
    s.qmp.tap("down", pause=0.4)
    s.qmp.tap("down", pause=0.6)
    image = s.shot("files-menu-keyboard")
    expect_text(image, (0, 0, 1280, 770), "Send To Desktop", SELECT_TEXT, SELECT,
                "the window's keys move through its menu")
    s.qmp.tap("ret", pause=1.0)
    image = s.shot("files-sent")
    if find_text(image, (0, 0, 1280, 770), "Send To Desktop", TEXT, FACE)[0]:
        raise Failure("the menu is still open after choosing an item")

    # Near the list's right edge the menu has to leave the window: it is a
    # window of its own, not drawn inside Files (which would flip it left).
    # The Type column of the details view is the ruler.
    image = files_choose_view(s, image, "Details")
    header = find_text(image, (0, 0, 1280, 770), "Type", TEXT, FACE)[0]
    if header is None:
        raise Failure("Files has no Type column to measure from")
    click = (header[0] + 120, header[1] + 220)
    s.qmp.move_to(*click)
    s.qmp.click("right")
    time.sleep(1.5)
    image = s.shot("files-menu-outside")
    expect_text(image, (click[0], click[1], click[0] + 200, click[1] + 80), "Up One Level", TEXT, FACE,
                "the folder's menu opens at the pointer")
    outside = (click[0] + 100, click[1] + 8)
    if image.getpixel(outside) != FACE:
        raise Failure("the menu does not reach %r, outside the window: it is not a popup of its own"
                      % (outside,))
    s.qmp.tap("esc", pause=1.0)
    # Close Files and let the desktop re-read its folder.
    s.qmp.chord("alt", "f4")
    time.sleep(4.0)
    image = s.shot("desktop-shortcut")
    expect_text(image, (0, 0, 400, 400), "Desktop", WHITE, FACE,
                "the desktop shows the shortcut Send To made", solid_only=True)


def files_click_text(s, image, text, label, box=(0, 0, 1280, 770)):
    """Clicks a toolbar button or a menu item by its caption, searched in
    `box`: a short caption such as "Up" also matches stray pixels elsewhere."""
    origin = find_text(image, box, text, TEXT, FACE)[0]
    if origin is None:
        raise Failure(label)
    s.qmp.move_to(origin[0] + 6, origin[1] + 4)
    s.qmp.click()
    time.sleep(1.2)


def scenario_filestoolbar(s):
    """Files' toolbar and address bar (docs/desktop/FILES.md).

    Back and Forward start disabled (their captions are etched, so the
    black-on-grey text is not found). Typing /bin in the address bar goes
    there; Back returns to the profile, Forward to /bin again and Up to the
    root. A file's Properties have the Executable box; with nothing selected,
    Properties describes the folder itself, and the Views button drops down
    the view menu.
    """
    s.open_files_profile()
    image = s.shot("toolbar")
    # Properties is always enabled: its caption gives the toolbar's row.
    caption = find_text(image, (0, 0, 1280, 770), "Properties", TEXT, FACE)[0]
    if caption is None:
        raise Failure("the toolbar has no Properties")
    toolbar = (0, caption[1] - 4, 1280, caption[1] + 20)
    if find_text(image, toolbar, "Back", TEXT, FACE)[0] is not None:
        raise Failure("Back is enabled with no history")
    field = find_text(image, (0, 0, 1280, 770), "/users/user", TEXT, FIELD)[0]
    if field is None:
        raise Failure("the address bar does not show the folder")
    s.qmp.move_to(field[0] + 200, field[1] + 4)
    s.qmp.click()
    time.sleep(0.6)
    for _ in range(len("/users/user")):
        s.qmp.tap("backspace", pause=0.08)
    s.qmp.type_line("/bin")
    s.qmp.tap("ret", pause=1.5)
    image = s.shot("address-bin")
    expect_text(image, (0, 0, 1280, 770), "/bin", TEXT, FIELD, "Enter in the address bar goes there")
    expect_text(image, (0, 0, 1280, 770), "aboutapp", TEXT, FIELD, "the list shows /bin")

    files_click_text(s, image, "Back", "Back is not enabled after going somewhere", toolbar)
    image = s.shot("back")
    expect_text(image, (0, 0, 1280, 770), "/users/user", TEXT, FIELD, "Back returns to the profile")
    files_click_text(s, image, "Forward", "Forward is not enabled after Back", toolbar)
    image = s.shot("forward")
    expect_text(image, (0, 0, 1280, 770), "aboutapp", TEXT, FIELD, "Forward goes to /bin again")
    # A file's Properties put the Executable box where a folder's say what it
    # contains. /bin's programs are the system's: the box is ticked and greyed,
    # so its etched caption is not searched for; Esc is Cancel.
    s.qmp.tap("down", pause=0.6)
    s.qmp.chord("alt", "ret")
    time.sleep(1.2)
    image = s.shot("file-properties")
    expect_text(image, (0, 0, 1280, 770), "Attributes:", TEXT, FACE,
                "a file's Properties have the Executable box")
    s.qmp.tap("esc", pause=1.0)
    image = s.shot("file-properties-closed")
    files_click_text(s, image, "Up", "Up is not enabled under the root", toolbar)
    image = s.shot("up")
    expect_text(image, (0, 0, 1280, 770), "icons", TEXT, FIELD, "Up goes to the root")

    files_click_text(s, image, "Properties", "the toolbar has no Properties", toolbar)
    time.sleep(0.8)
    image = s.shot("properties")
    expect_text(image, (0, 0, 1280, 770), "Contains:", TEXT, FACE,
                "Properties with nothing selected describes the folder")
    s.qmp.tap("ret", pause=1.0)

    image = s.shot("properties-closed")
    files_click_text(s, image, "Views", "the toolbar has no Views", toolbar)
    image = s.shot("views-menu")
    files_click_text(s, image, "Details", "the Views button does not drop down the views")
    image = s.shot("views-details")
    expect_text(image, (0, 0, 1280, 770), "Type", TEXT, FACE, "Views > Details shows the column headers")


def scenario_filescomputer(s):
    """Files' My Computer (docs/desktop/FILES.md#my-computer).

    Files with no folder shows My Computer in groups, as Windows XP does: the
    user's folder under Files Stored on This Computer, the volumes under Hard
    Disk Drives, with Up disabled. Down skips the headers: the first Down
    selects the user's folder, the second the disk in the group below, and
    Enter opens the root; Up from the root comes back. Enter on the user's
    folder opens the profile. A volume's Properties give its capacity and free
    space, and Details list the entries with no headers.
    """
    s.open_files()
    image = s.shot("computer")
    expect_text(image, (0, 0, 1280, 770), "My Computer", TEXT, FIELD, "Files opens on My Computer")
    expect_text(image, (0, 0, 1280, 770), "Files Stored on This Computer", TEXT, FIELD,
                "the user's folder has its group")
    expect_text(image, (0, 0, 1280, 770), "Hard Disk Drives", TEXT, FIELD, "the volumes have their group")
    expect_text(image, (0, 0, 1280, 770), "Local Disk (/)", TEXT, FIELD, "My Computer lists the root volume")
    caption = find_text(image, (0, 0, 1280, 770), "Views", TEXT, FACE)[0]
    if caption is None:
        raise Failure("the toolbar has no Views")
    toolbar = (0, caption[1] - 4, 1280, caption[1] + 20)
    if find_text(image, toolbar, "Up", TEXT, FACE)[0] is not None:
        raise Failure("Up is enabled in My Computer")

    s.qmp.tap("down", pause=0.6)
    s.qmp.tap("down", pause=0.6)
    s.qmp.tap("ret", pause=1.5)
    image = s.shot("computer-root")
    expect_text(image, (0, 0, 1280, 770), "icons", TEXT, FIELD, "Down twice and Enter open the disk")
    files_click_text(s, image, "Up", "Up is not enabled at the root", toolbar)
    image = s.shot("computer-up")
    expect_text(image, (0, 0, 1280, 770), "Local Disk (/)", TEXT, FIELD, "Up from the root is My Computer")

    s.qmp.tap("down", pause=0.6)
    s.qmp.tap("ret", pause=1.5)
    image = s.shot("computer-documents")
    expect_text(image, (0, 0, 1280, 770), "/users/user", TEXT, FIELD, "the user's folder opens the profile")
    s.qmp.chord("alt", "left")
    time.sleep(1.5)

    s.qmp.tap("down", pause=0.6)
    s.qmp.tap("down", pause=0.6)
    s.qmp.chord("alt", "ret")
    time.sleep(1.2)
    image = s.shot("computer-properties")
    expect_text(image, (0, 0, 1280, 770), "Capacity:", TEXT, FACE, "a volume's Properties give its capacity")
    expect_text(image, (0, 0, 1280, 770), "Free space:", TEXT, FACE, "a volume's Properties give its free space")
    s.qmp.tap("ret", pause=1.0)
    image = files_choose_view(s, image, "Details")
    if find_text(image, (0, 0, 1280, 770), "Hard Disk Drives", TEXT, FIELD)[0] is not None:
        raise Failure("Details show the group headers")
    header = find_text(image, (0, 0, 1280, 770), "Type", TEXT, FACE)[0]
    if header is None:
        raise Failure("Details in My Computer has no Type column")
    # The volume is still selected from its Properties.
    expect_text(image, (header[0] - 4, header[1] + 8, header[0] + 160, header[1] + 60), "Local Disk",
                SELECT_TEXT, SELECT, "the Type column says Local Disk")


def scenario_filesclipboard(s):
    """Files' Cut, Copy and Paste (docs/desktop/FILES.md).

    Copy /bin, paste it into the profile: 66 MB take long enough under TCG
    for the progress dialog to come up, and Esc cancels it, leaving what was
    copied. Then Cut on an entry draws it faded, and pasting it back into its
    own folder is refused.
    """
    s.run("filesapp /")
    image = s.shot("clip-root")
    entry = find_text(image, (0, 120, 1280, 770), "bin", TEXT, FIELD)[0]
    if entry is None:
        raise Failure("Files at the root does not show bin")
    s.qmp.move_to(entry[0] + 6, entry[1] + 4)
    s.qmp.click()
    time.sleep(0.8)
    s.qmp.chord("ctrl", "c")
    time.sleep(1.0)
    image = s.shot("clip-copied")
    expect_text(image, (0, 0, 1280, 770), "Copied to the clipboard.", TEXT, FACE,
                "Ctrl+C puts the selected folder on the clipboard")

    field = find_text(image, (0, 0, 1280, 770), "Address", TEXT, FACE)[0]
    if field is None:
        raise Failure("Files has no address bar")
    s.qmp.move_to(field[0] + 300, field[1] + 4)
    s.qmp.click()
    time.sleep(0.6)
    s.qmp.tap("backspace", pause=0.1)
    s.qmp.type_line("/users/user")
    s.qmp.tap("ret", pause=1.5)
    s.shot("clip-profile")
    s.qmp.chord("ctrl", "v")
    time.sleep(2.0)
    image = s.shot("clip-progress")
    expect_text(image, (0, 0, 1280, 770), "From '/' to 'user'", TEXT, FACE,
                "a long paste shows the progress dialog")
    expect_text(image, (0, 0, 1280, 770), "Cancel", TEXT, FACE, "the progress dialog has Cancel")
    time.sleep(3.0)
    s.shot("clip-progress-later")
    s.qmp.tap("esc", pause=2.0)
    image = s.shot("clip-cancelled")
    expect_text(image, (0, 0, 1280, 770), "Cancelled.", TEXT, FACE,
                "Esc cancels the paste and says what was copied")

    entry = find_text(image, (0, 120, 1280, 770), "Desktop", TEXT, FIELD)[0]
    if entry is None:
        raise Failure("the profile does not show Desktop")
    s.qmp.move_to(entry[0] + 6, entry[1] + 4)
    s.qmp.click()
    time.sleep(0.8)
    s.qmp.chord("ctrl", "x")
    time.sleep(1.0)
    image = s.shot("clip-cut")
    expect_text(image, (0, 0, 1280, 770), "Cut. Paste it where it should go.", TEXT, FACE,
                "Ctrl+X cuts the selected folder")
    s.qmp.chord("ctrl", "v")
    time.sleep(1.0)
    image = s.shot("clip-same-folder")
    expect_text(image, (0, 0, 1280, 770), "It is already in this folder.", TEXT, FACE,
                "pasting a cut entry into its own folder does nothing")


def scenario_filesdrag(s):
    """An entry dragged from Files onto Notepad (docs/desktop/DRAG_AND_DROP.md).

    Files opens on the Win32 fixtures' expected outputs, then Notepad on top
    of it, which is moved right by its caption: the press on cards.out
    raises Files, and Notepad's text must still show beside it. The entry is
    dragged there and released, and Notepad opens it.
    """
    s.run("filesapp /system/win/drive_c/tests/expected")
    s.run("notepad")
    image = s.shot("drag-windows")
    s.qmp.move_to(700, 211)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
    time.sleep(0.3)
    for _ in range(5):
        s.qmp._rel_step(60, 20)
        time.sleep(0.1)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
    time.sleep(1.0)
    image = s.shot("drag-start")
    entry = find_text(image, (0, 0, 1280, 770), "cards.out", TEXT, FIELD)[0]
    if entry is None:
        raise Failure("Files does not show cards.out where Notepad leaves it uncovered")
    s.qmp.move_to(entry[0] + 20, entry[1] - 25)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
    time.sleep(0.5)
    s.qmp._rel_step(12, 0)
    time.sleep(0.8)
    s.qmp.move_to(1150, 450)
    time.sleep(0.8)
    s.shot("drag-over")
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
    time.sleep(2.0)
    image = s.shot("drag-dropped")
    expect_text(image, (0, 0, 1280, 770), "cards.out", TEXT, FACE,
                "Notepad opens the file dropped on it")


def scenario_taskmgrmenu(s):
    """A SUN program's context menu (docs/desktop/DESKTOP_ICONS.md#phase-4).

    Task Manager runs on sxngui, whose frame opens the menu as a popup window
    too. A right click on Notepad's row of the Applications tab opens Switch
    To / End Task; the window keeps the keyboard, so Up and Enter choose End
    Task, and Notepad closes.
    """
    s.open_notepad()
    s.open_task_manager()
    # Task Manager sizes itself after it opens, and the WM places it again:
    # measure only once two shots agree.
    image = s.shot("taskmgr")
    for _ in range(5):
        time.sleep(2.0)
        again = s.shot("taskmgr")
        if list(again.getdata()) == list(image.getdata()):
            break
        image = again
    # The Applications list, measured from its Status header: the row names
    # the program by its presentation, "Notepad". (It read "notepad" when this
    # was written; searching the old spelling made the click land on Task
    # Manager's own row, and End Task closed Task Manager.)
    header = find_text(image, (0, 0, 1280, 770), "Status", TEXT, FACE)[0]
    if header is None:
        raise Failure("Task Manager does not show the Applications tab")
    rows = (max(0, header[0] - 520), header[1] + 10, header[0], header[1] + 200)
    row = None
    for colour, background in ((TEXT, FIELD), (SELECT_TEXT, SELECT)):
        row = find_text(image, rows, "Notepad", colour, background)[0]
        if row is not None:
            break
    if row is None:
        raise Failure("Task Manager does not list Notepad in Applications")
    click = (row[0] + 10, row[1] + 6)
    s.qmp.move_to(*click)
    s.qmp.click("right")
    time.sleep(1.5)
    image = s.shot("taskmgr-menu")
    near = (click[0], click[1], click[0] + 220, click[1] + 90)
    expect_text(image, near, "Switch To", TEXT, FACE,
                "a right click on a task opens its menu at the pointer")
    # Up from nothing wraps to the last row, End Task.
    s.qmp.tap("up", pause=0.6)
    image = s.shot("taskmgr-menu-keyboard")
    expect_text(image, near, "End Task", SELECT_TEXT, SELECT,
                "the window's keys move through its menu")
    s.qmp.tap("ret", pause=4.0)
    # The cursor off the list: over a selected row it could pass for text.
    s.qmp.move_to(1200, 100)
    time.sleep(0.5)
    image = s.shot("taskmgr-ended")
    # Absence is asserted in black only: the UI font has no anti-aliasing,
    # so white text on the selection would match any white part of the list.
    if find_text(image, rows, "Notepad", TEXT, FIELD)[0] or \
            find_text(image, (0, 772, 1280, 800), "Notepad", TEXT, FACE)[0]:
        raise Failure("End Task from the menu left Notepad running")

    # Task Manager's own row, near the list's right edge: the menu has to
    # leave the window, so it is a popup of its own and not drawn inside.
    click = (header[0] + 100, header[1] + 24)
    s.qmp.move_to(*click)
    s.qmp.click("right")
    time.sleep(1.5)
    image = s.shot("taskmgr-menu-outside")
    expect_text(image, (click[0], click[1], click[0] + 220, click[1] + 90), "Switch To", TEXT, FACE,
                "the menu opens at the pointer near the edge")
    outside = (click[0] + 75, click[1] + 8)
    if image.getpixel(outside) != FACE:
        raise Failure("the menu does not reach %r, outside the window: it is not a popup of its own"
                      % (outside,))
    s.qmp.tap("esc", pause=1.0)


def scenario_console(s):
    """Command Prompt: opened with its hotkey, a builtin, a program's output,
    the history, Tab completing a program and a path, scrolling past a screen,
    and Ctrl+C on a program that would never end."""
    s.open_console()
    s.shot("console-open")
    s.qmp.type_line("help")
    time.sleep(1.0)
    s.shot("console-typing")
    s.qmp.tap("ret", pause=3.0)
    s.shot("console-help")
    s.qmp.type_line("ls /bin")
    s.qmp.tap("ret", pause=4.0)
    s.shot("console-ls")
    s.qmp.tap("up", pause=0.8)
    s.qmp.tap("up", pause=0.8)
    s.shot("console-history")
    s.qmp.tap("esc", pause=0.5)
    # Tab: a program name, then a path stepped through with Tab and back with
    # Shift+Tab.
    s.qmp.type_line("sysi")
    s.qmp.tap("tab", pause=1.0)
    s.shot("console-tab-program")
    s.qmp.tap("esc", pause=0.5)
    s.qmp.type_line("ls /system/c")
    s.qmp.tap("tab", pause=1.0)
    s.qmp.tap("tab", pause=1.0)
    s.shot("console-tab-next")
    s.qmp.key("shift", True)
    time.sleep(0.1)
    s.qmp.tap("tab")
    s.qmp.key("shift", False)
    time.sleep(1.0)
    s.shot("console-tab-back")
    s.qmp.tap("esc", pause=0.5)
    s.qmp.tap("pgup", pause=1.0)
    s.shot("console-scrolled")
    s.qmp.type_line("ticker A 1000 300")
    s.qmp.tap("ret", pause=4.0)
    s.shot("console-ticker")
    s.qmp.key("ctrl", True)
    time.sleep(0.1)
    s.qmp.tap("c")
    s.qmp.key("ctrl", False)
    time.sleep(3.0)
    s.shot("console-interrupted")


def scenario_sxbasic(s):
    """SxBASIC's converter sample in a real window: made into an executable
    from the Command Prompt (Make SXE) and started from there, so its caption
    shows the accent and icon it read from its own file; then a ShowModal
    dialog opened from the keyboard, a reading typed into it, and Enter
    pressing its Default button."""
    s.open_console()
    s.qmp.type_line("/system/sxbasic.sxe --make /system/sxbasic/samples/converter/converter.sbp /tmp/Converter.sxe")
    s.qmp.tap("ret", pause=6.0)
    s.qmp.type_line("/tmp/Converter.sxe")
    s.qmp.tap("ret", pause=8.0)
    s.shot("sxbasic-converter")
    s.qmp.tap("tab", pause=0.5)
    s.qmp.tap("tab", pause=0.5)
    s.qmp.tap("spc", pause=3.0)
    s.shot("sxbasic-dialog")
    s.qmp.type_line("21.5")
    time.sleep(1.5)
    s.shot("sxbasic-preview")
    s.qmp.tap("ret", pause=3.0)
    s.shot("sxbasic-reading")


def scenario_sxbide(s):
    """Savan BASIC's environment (docs/userland/SXBASIC_IDE.md) on the greeter
    sample: the form in the designer with the toolbox and the property grid
    on the form's block, then its text (F7) with the gutter and colours, then
    Start (F5) running the program in a window of its own."""
    s.run("/system/sxbide.sxe /system/sxbasic/samples/greeter/greeter.sbp")
    image = s.shot("sxbide")
    # The form is the file shown, so its row is the selected one.
    if find_text(image, (0, 0, 1280, 770), "greeter.sbp", TEXT, FIELD)[0] is None:
        raise Failure("Savan BASIC does not list the project's files")
    if find_text(image, (0, 0, 1280, 770), "Properties - Form MainForm", TEXT, FACE)[0] is None:
        raise Failure("Savan BASIC's property grid is not on the form's block")
    if find_text(image, (0, 0, 1280, 770), "Pointer", SELECT_TEXT, SELECT)[0] is None:
        raise Failure("Savan BASIC opened the form without its designer's toolbox")
    s.qmp.tap("f7", pause=2.0)
    s.shot("sxbide-code")
    s.qmp.tap("f5", pause=8.0)
    s.shot("sxbide-run")


def scenario_sxbide_complete(s):
    """Savan BASIC's completion (docs/userland/SXBASIC_IDE.md#completion) on
    the greeter sample: below its last line, `NameBox.` opens the text box's
    members under the word with the first one selected; typing `Te` narrows
    them to Text, which Enter writes."""
    s.run("/system/sxbide.sxe /system/sxbasic/samples/greeter/greeter.sbp")
    s.qmp.tap("f7", pause=2.0)
    for _ in range(4):
        s.qmp.tap("pgdn", pause=0.3)
    s.qmp.tap("end", pause=0.3)
    s.qmp.tap("ret", pause=0.3)
    s.qmp.type_line("NameBox.")
    time.sleep(1.5)
    image = s.shot("sxbide-complete")
    if find_text(image, (0, 0, 1280, 770), "Enabled", SELECT_TEXT, SELECT)[0] is None:
        raise Failure("Savan BASIC does not list a text box's members after NameBox.")
    if find_text(image, (0, 0, 1280, 770), "SetFocus", TEXT, FIELD)[0] is None:
        raise Failure("Savan BASIC's member list does not offer SetFocus")
    s.qmp.type_line("Te")
    time.sleep(1.0)
    image = s.shot("sxbide-complete-narrowed")
    if find_text(image, (0, 0, 1280, 770), "Text", SELECT_TEXT, SELECT)[0] is None:
        raise Failure("Savan BASIC's member list does not narrow to Text")
    s.qmp.tap("ret", pause=1.5)
    image = s.shot("sxbide-complete-chosen")
    if find_text(image, (0, 0, 1280, 770), "NameBox.Text", TEXT, FIELD)[0] is None:
        raise Failure("Enter did not write the chosen member")


def scenario_sxbide_debug(s):
    """Savan BASIC's debugger on the console sample: Step Into (F8) starts it
    stopped at its first statement, two more steps go on, and the Locals pane
    shows Main's variables beside the marked line."""
    s.run("/system/sxbide.sxe /system/sxbasic/samples/hello/hello.sbp")
    s.qmp.tap("f8", pause=6.0)
    s.qmp.tap("f8", pause=2.0)
    s.qmp.tap("f8", pause=2.0)
    image = s.shot("sxbide-debug")
    if find_text(image, (0, 0, 1280, 770), "total = 0", TEXT, FIELD)[0] is None:
        raise Failure("Savan BASIC's Locals pane does not show Main's variables while stopped")


def scenario_system(s):
    """System Properties (all three pages) and Task Manager.

    Both are opened by name through the console. The pages are walked by
    keyboard, the only way that does not depend on where the WM put the
    window: in System Properties the focus starts on the tab control, so the
    arrow is enough; in Task Manager it starts on the process list and goes up
    to the tabs with SHIFT+TAB.

    No process is ever ended: this harness takes pictures. The dialog is
    opened to see the warning and cancelled with ESC, which is also what its
    default button does.
    """
    s.open_system_properties()
    s.shot("system-general")
    s.qmp.tap("right", pause=2.5)
    s.shot("system-hardware")
    s.qmp.tap("right", pause=2.5)
    s.shot("system-licenses")
    # TAB goes from the tabs to the component list, DOWN selects the second
    # component and loads its notice into the text view.
    s.qmp.tap("tab", pause=1.0)
    s.qmp.tap("down", pause=2.5)
    s.shot("system-licenses-second")
    s.qmp.tap("esc", pause=6.0)

    s.open_task_manager()
    # It opens on Applications, with the focus on the task list.
    s.shot("taskmgr-applications")
    # From the list to the tab control with SHIFT+TAB, which goes to the
    # PREVIOUS widget. Counting TABs forward does not work: a disabled button
    # takes no focus, and which ones are disabled depends on the selection.
    s.qmp.chord("shift", "tab")
    time.sleep(1.0)
    s.qmp.tap("right", pause=3.0)
    s.shot("taskmgr-processes")
    s.qmp.tap("right", pause=3.0)
    s.shot("taskmgr-performance")
    s.qmp.tap("right", pause=3.0)
    s.shot("taskmgr-networking")
    s.qmp.tap("left", pause=1.0)
    s.qmp.tap("left", pause=2.5)
    # Back to the process list (TAB skips the hidden Applications controls)
    # and to its LAST row, the Task Manager itself: on the idle process -- row
    # 0 -- ending is disabled on purpose, and the only risk of one Enter too
    # many here is this window closing itself.
    # The pauses are generous on purpose: under TCG the guest runs much slower
    # than the host clock, and a Del that arrives before the selection moved
    # lands on the idle process, where ending does nothing.
    s.qmp.tap("tab", pause=2.0)
    s.qmp.tap("end", pause=4.0)
    s.qmp.tap("delete", pause=4.0)
    s.shot("taskmgr-end-process")
    s.qmp.tap("esc", pause=2.0)


def scenario_display(s):
    """Display Properties, its three tabs (docs/desktop/DISPLAY_PROPERTIES.md).

    Opened by name through the console. The focus starts on the wallpaper
    list; SHIFT+TAB takes it back to the tab control and the arrow walks to
    Appearance and Settings. ESC is Cancel, so nothing is written.
    """
    s.run("display")
    image = s.shot("display-desktop")
    expect_text(image, (0, 0, image.size[0], image.size[1]), "Background:", TEXT, FACE,
                "the Desktop tab lists the wallpapers")
    s.qmp.chord("shift", "tab")
    time.sleep(1.0)
    s.qmp.tap("right", pause=3.0)
    image = s.shot("display-appearance")
    expect_text(image, (0, 0, image.size[0], image.size[1]), "Menus and window text", TEXT, FIELD,
                "the Appearance tab names the item whose font it shows")
    s.qmp.tap("right", pause=3.0)
    image = s.shot("display-settings")
    expect_text(image, (0, 0, image.size[0], image.size[1]), "Screen resolution", TEXT, FACE,
                "the Settings tab shows the resolution")
    s.qmp.tap("esc", pause=2.0)


def scenario_timedate(s):
    """Date and Time, its two tabs (docs/kernel/TIME.md).

    For looking only: timedate-smoke proves the date path. It opens on Time
    Zone; the Date & Time tab is found by its label and clicked, which shows
    the Set Date and Time box. ESC is Cancel, so nothing is written.
    """
    s.run("timedate")
    image = s.shot("timedate-zone")
    origin = find_text(image, (0, 0, image.size[0], image.size[1]), "Date & Time", TEXT, FACE)[0]
    if origin is None:
        raise RuntimeError("timedate: the Date & Time tab is not on screen")
    s.qmp.move_to(origin[0] + 20, origin[1] + 6)
    s.qmp.click()
    time.sleep(2.0)
    s.shot("timedate-date")
    s.qmp.tap("esc", pause=2.0)


def scenario_image_assoc(s):
    """Open/Edit from Files, real desktop images and document shortcuts.

    The verdict is the WM's own list (tasklist): each action has to leave
    the right program holding the right file, "<file> - Image Viewer" or
    "<file> - Paint". The screen only finds what to click and counts the
    taskbar's buttons, to know when a window came up. The windows stay
    open, so one query per phase reads them all.
    """
    area = (0, 0, 1280, 770)
    menu_point = [0, 0]

    def task_count(image):
        # A button's top-left edge is white (raised) or grey (sunken); the
        # bare strip is face grey.
        count = 0
        while True:
            x, y, w, h = button_rect(image, count)
            if image.getpixel((x, y)) not in (LIGHT, SHADOW):
                return count
            count += 1

    def wait_tasks(count, label):
        deadline = time.time() + 35
        while True:
            got = task_count(s.shot("assoc-tasks"))
            if got == count:
                return
            if time.time() >= deadline:
                raise Failure("%s: the taskbar shows %d windows, expected %d" % (label, got, count))
            time.sleep(1)

    def click_task(index):
        x, y, w, h = button_rect(s.shot("assoc-task-click"), index)
        s.qmp.move_to(x + w // 2, y + h // 2)
        s.qmp.click()
        time.sleep(1.5)

    def documents(text):
        # Only the windows holding a file.
        return sorted(title for title, _ in parse_tasklist(text)
                      if title.endswith(" - Image Viewer") or title.endswith(" - Paint"))

    def expect_documents(text, expected, label):
        got = documents(text)
        if got != sorted(expected):
            raise Failure("%s: the open documents are %s, expected %s" % (label, got, sorted(expected)))

    def select_file(name, right=False):
        # Home selects "..", leaving every fixture name on the white field.
        # White glyphs alone cannot distinguish a selected row from blank paper.
        s.qmp.tap("home", pause=0.5)
        s.qmp.move_to(1100, 80)  # Keep the cursor off the filename glyphs.
        image = s.shot("assoc-files-before-select")
        origin = find_text(image, area, name, TEXT, FIELD)[0]
        if origin is None:
            raise Failure("association fixture is absent from Files: " + name)
        menu_point[:] = [origin[0] + 5, origin[1] + 5]
        s.qmp.move_to(*menu_point)
        s.qmp.click("right" if right else "left")

    def menu_action(label, steps):
        for _ in range(steps):
            s.qmp.tap("down", pause=0.3)
        image = s.shot("assoc-menu-" + label.lower().replace(" ", "-"))
        x, y = menu_point
        popup_area = (x + 2, y + 2, x + 112, y + 75)
        origin = find_text(image, popup_area, label, SELECT_TEXT, SELECT)[0]
        if origin is None or image.getpixel((origin[0] - 2, origin[1] + 4)) != SELECT:
            raise Failure("the popup did not select its enabled " + label + " action")
        s.qmp.tap("ret", pause=2)

    # Files is the first window; every document it opens adds one, and its
    # own button brings it back on top for the next action.
    s.run("filesapp /imgview-test")
    files_choose_view(s, s.shot("assoc-files"), "Details")
    wait_tasks(1, "Files")
    for count, name in enumerate(("01-bitmap.BMP", "03-colour.JpEg"), start=2):
        select_file(name)
        s.qmp.tap("ret", pause=2)
        wait_tasks(count, "Files opened " + name)
        click_task(0)
    select_file("01-bitmap.BMP", right=True)
    menu_action("Edit", 2)
    wait_tasks(4, "Files edited 01-bitmap.BMP")
    click_task(0)
    select_file("01-bitmap.BMP", right=True)
    menu_action("Send To Desktop", 3)

    # Only the disposable run disk changes. Keep short names so the desktop
    # label itself remains a useful target independent of its assigned cell.
    # tasklist and ls in one answer: no tasklist line is a bare file name.
    text = s.query("cd /users/user/Desktop; tasklist; ls; "
                   "cp /imgview-test/02-colour.png Assoc.png; mv 01-bitmap.BMP.sxlnk AssocLink.sxlnk")
    expect_documents(text,
                     ["01-bitmap.BMP - Image Viewer", "03-colour.JpEg - Image Viewer", "01-bitmap.BMP - Paint"],
                     "Files' Open and Edit")
    if "01-bitmap.BMP.sxlnk" not in text.split("\n"):
        raise Failure("Send To Desktop did not create /users/user/Desktop/01-bitmap.BMP.sxlnk")

    # Four windows: the console's exit leaves Files on top, then the rest.
    for _ in range(4):
        s.qmp.chord("alt", "f4")
        time.sleep(1.5)
    wait_tasks(0, "closing Files and its documents")

    def desktop_icon(name, right=False):
        s.qmp.move_to(1100, 80)
        image = s.shot("assoc-desktop")
        origin = None
        for fg, bg in (((255, 255, 255), FACE), (SELECT_TEXT, SELECT)):
            origin = find_text(image, (0, 0, 290, 770), name, fg, bg, solid_only=True)[0]
            if origin is not None:
                break
        if origin is None:
            raise Failure("association fixture is absent from the desktop: " + name)
        # The filename label is itself a hit target; avoid guessing where
        # its centred icon begins from the left edge of a shorter label.
        menu_point[:] = [origin[0] + 5, origin[1] + 4]
        s.qmp.move_to(*menu_point)
        if right:
            s.qmp.click("right")
        return origin

    def opened(count, label):
        # The new window is active: its own button minimizes it, and the
        # desktop's icons are in reach again.
        wait_tasks(count, label)
        click_task(count - 1)

    desktop_icon("Assoc.png")
    for _ in range(2):
        s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
        time.sleep(0.06)
        s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
        time.sleep(0.1)
    opened(1, "double click on Assoc.png")
    desktop_icon("Assoc.png", right=True)
    menu_action("Edit", 2)
    opened(2, "Edit on Assoc.png")
    desktop_icon("AssocLink", right=True)
    menu_action("Open", 1)
    opened(3, "Open on the AssocLink shortcut")
    desktop_icon("AssocLink", right=True)
    menu_action("Edit", 2)
    opened(4, "Edit on the AssocLink shortcut")
    # The shortcut's windows hold its target: 01-bitmap.BMP, not AssocLink.
    expect_documents(s.query("tasklist"),
                     ["Assoc.png - Image Viewer", "Assoc.png - Paint",
                      "01-bitmap.BMP - Image Viewer", "01-bitmap.BMP - Paint"],
                     "the desktop's Open and Edit")


def scenario_imgview(s):
    """Exercise the SUN viewer's pixels and controls on a disposable image."""
    from PIL import ImageChops
    area = lambda im: (0, 0, im.width, im.height - TASKBAR_HEIGHT)

    def label(im, text):
        expect_text(im, area(im), text, TEXT, FACE, "Image Viewer: " + text)

    def canvas(im):
        channels = [channel.point([255 if value == 78 else 0 for value in range(256)]) for channel in im.split()]
        selected = ImageChops.multiply(ImageChops.multiply(channels[0], channels[1]), channels[2])
        box = selected.getbbox()
        if box is None:
            raise Failure("Image Viewer has no dark canvas")
        return box

    def palette(im):
        colours = {(224, 48, 80), (32, 208, 96), (48, 80, 224), (224, 208, 48)}
        histogram = {colour: count for count, colour in (im.getcolors(im.width * im.height) or [])}
        if any(histogram.get(colour, 0) < 16 for colour in colours):
            raise Failure("Image Viewer did not paint all four exact image colours")

    def step(code, name, text):
        s.qmp.tap(code, pause=1.5)
        im = s.shot(name)
        label(im, text)
        return im

    s.run("imgview /imgview-test/03-colour.JpEg", wait=4)
    deadline = time.time() + 40
    while True:
        image = s.shot("imgview-jpeg")
        if find_text(image, area(image), "16 x 16 pixels", TEXT, FACE)[0] is not None:
            break
        if time.time() >= deadline:
            raise Failure("Image Viewer did not open its JPEG")
        time.sleep(1)
    for text in ("Open", "Previous", "Next", "Zoom In", "Zoom Out", "Fit", "Actual Size", "Full Screen", "JPEG", "3 of 8", "100.0%"):
        label(image, text)
    # Compare the enabled toolbar icons against their checked-in source art.
    # Transparent pixels must reveal the native button face without a halo.
    from PIL import Image
    open_label = find_text(image, area(image), "Open", TEXT, FACE)[0]
    for name in ("document-open", "zoom-in", "zoom-out", "zoom-fit-best", "zoom-original", "view-fullscreen"):
        art = Image.open(Path(__file__).resolve().parents[1] / "system/imgview/icons" / (name + ".png")).convert("RGBA")
        expected = Image.new("RGB", art.size, FACE)
        expected.paste(art, mask=art.getchannel("A"))
        anchor = next((x, y) for y in range(20) for x in range(20) if art.getpixel((x, y))[3])
        colour = expected.getpixel(anchor)
        found = False
        for y in range(max(0, open_label[1] - 34), open_label[1]):
            for x in range(image.width - 20):
                if image.getpixel((x + anchor[0], y + anchor[1])) == colour and ImageChops.difference(image.crop((x, y, x + 20, y + 20)), expected).getbbox() is None:
                    found = True
                    break
            if found:
                break
        if not found:
            raise Failure("Image Viewer toolbar does not show its native " + name + " icon")
    palette(image)
    window_canvas = canvas(image)
    palette(step("left", "imgview-png", "PNG"))
    palette(step("left", "imgview-bmp", "BMP"))
    step("left", "imgview-first-boundary", "1 of 8")
    step("pgdn", "imgview-next-png", "2 of 8")
    step("right", "imgview-next-jpeg", "3 of 8")
    image = step("right", "imgview-reduced-jpeg", "4097 x 17 pixels")
    label(image, "Decode 1/2")
    image = step("right", "imgview-fit", "1024 x 768 pixels")
    palette(image)
    image = step("1", "imgview-actual-size", "100.0%")
    # Zoom to 200%, then wheel and drag within the image. Compare a fixed
    # central patch after moving the cursor away, so cursor pixels cannot pass.
    origin = find_text(image, area(image), "Zoom In", TEXT, FACE)[0]
    if origin is None:
        raise Failure("Image Viewer has no Zoom In toolbar button")
    s.qmp.move_to(origin[0] + 8, origin[1] + 5)
    for _ in range(3):
        s.qmp.click()
        time.sleep(0.5)
    s.qmp.move_to(1100, 70)
    image = s.shot("imgview-zoom")
    label(image, "200.0%")
    x = (window_canvas[0] + window_canvas[2]) // 2
    y = (window_canvas[1] + window_canvas[3]) // 2
    patch = (x - 120, y - 100, x + 120, y + 100)
    s.qmp.move_to(1100, 70)
    before = s.shot("imgview-before-wheel")
    s.qmp.move_to(x, y)
    s.qmp.wheel(-1)
    s.qmp.move_to(1100, 70)
    after = s.shot("imgview-wheel")
    if ImageChops.difference(before.crop(patch), after.crop(patch)).getbbox() is None:
        raise Failure("Image Viewer wheel did not scroll the enlarged image")
    s.qmp.move_to(x, y)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
    time.sleep(0.2)
    if s.qmp.abs_pointer:
        s.qmp._abs_move(x + 40, y + 32)
    else:
        s.qmp._rel_step(40, 32)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
    time.sleep(0.6)
    s.qmp.move_to(1100, 70)
    dragged = s.shot("imgview-drag")
    if ImageChops.difference(after.crop(patch), dragged.crop(patch)).getbbox() is None:
        raise Failure("Image Viewer dragging did not pan the enlarged image")
    step("f", "imgview-fit-again", "1024 x 768 pixels")
    image = step("right", "imgview-progressive", "6 of 8")
    label(image, "16 x 16 pixels")
    palette(image)
    image = step("right", "imgview-broken-error", "7 of 8")
    expect_text(image, area(image), "Unable to open image", (255, 255, 255), (78, 78, 78), "late decode error replaces previous pixels")
    image = step("right", "imgview-alpha", "8 of 8")
    histogram = {colour: count for count, colour in image.getcolors(image.width * image.height)}
    if histogram.get((127, 127, 255), 0) < 100:
        raise Failure("Image Viewer did not composite PNG alpha onto white")
    step("right", "imgview-last-boundary", "8 of 8")
    s.qmp.chord("ctrl", "o")
    time.sleep(2)
    image = s.shot("imgview-open-dialog")
    for text in ("Look in:", "File name:"):
        label(image, text)
    s.qmp.tap("esc", pause=1)
    image = s.shot("imgview-open-cancel")
    label(image, "8 of 8")
    s.qmp.chord("ctrl", "o")
    time.sleep(1)
    s.qmp.type_line("/imgview-test/05-pan.bmp")
    s.qmp.tap("ret", pause=2)
    image = s.shot("imgview-open-selected")
    label(image, "1024 x 768 pixels")
    palette(image)
    s.qmp.tap("f11", pause=2)
    image = s.shot("imgview-fullscreen")
    if find_text(image, area(image), "Actual Size", TEXT, FACE)[0] is not None:
        raise Failure("Image Viewer fullscreen kept its toolbar")
    fullscreen_canvas = canvas(image)
    if fullscreen_canvas[2] - fullscreen_canvas[0] < image.width - 10:
        raise Failure("Image Viewer fullscreen did not expand to the screen width")
    expect_text(image, (0, 0, image.width, image.height), "1024 x 768 pixels", TEXT, FACE,
                "fullscreen retains the status below the former taskbar area")
    s.qmp.tap("esc", pause=2)
    image = s.shot("imgview-restored")
    label(image, "Actual Size")
    label(image, "1024 x 768 pixels")
    s.qmp.chord("ctrl", "o")
    time.sleep(1)
    s.qmp.type_line("/system/wallpapers/Mountains.bmp")
    s.qmp.tap("ret", pause=2)
    image = s.shot("imgview-native-design")
    label(image, "Mountains.bmp")
    label(image, "640 x 400 pixels")
    s.qmp.chord("alt", "f4")
    time.sleep(1)


def scenario_wallpaperpng(s):
    """A PNG as the desktop wallpaper (docs/desktop/DISPLAY_PROPERTIES.md).

    Display Properties' Browse takes /system/selftests/paint-test.png, the
    16x16 RGB fixture Paint's selftest reads. An image that small switches the
    position to Tile, OK writes desktop.cfg, and the desktop picks it up within
    DESKTOP_WALLPAPER_CHECK_MS. The tiles start at the screen's corner, so
    every 16th pixel repeats the fixture's corners: black at (0, 0),
    (147, 179, 165) at (15, 0) and (43, 221, 27) at (0, 15). They are read
    away from the icons and the taskbar.
    """
    s.run("display")
    image = s.shot("display-desktop")
    origin = find_text(image, (0, 0, image.size[0], image.size[1]), "Browse...", TEXT, FACE)[0]
    if origin is None:
        raise Failure("Display Properties shows no Browse... button")
    s.qmp.move_to(origin[0] + 8, origin[1] + 5)
    s.qmp.click()
    time.sleep(1.5)
    image = s.shot("browse-prompt")
    for text in ("Look in:", "File name:"):
        expect_text(image, (0, 0, image.size[0], image.size[1]), text, TEXT, FACE,
                    "Browse opens the Open dialog")
    s.qmp.type_line("/system/selftests/paint-test.png")
    s.qmp.tap("ret", pause=2.0)
    s.shot("browse-accepted")
    s.qmp.tap("ret", pause=4.0)  # OK: writes desktop.cfg and closes
    image = s.shot("png-wallpaper")
    expected = {(0, 0): (0, 0, 0), (15, 0): (147, 179, 165), (0, 15): (43, 221, 27)}
    for tile_x, tile_y in ((640, 320), (800, 480), (1024, 160)):
        for (dx, dy), colour in expected.items():
            got = image.getpixel((tile_x + dx, tile_y + dy))
            if got != colour:
                raise Failure("PNG wallpaper pixel (%d, %d) is %r, expected %r" %
                              (tile_x + dx, tile_y + dy, got, colour))


def scenario_wallpaperjpeg(s):
    """JPEG list/Browse, reduced previews, corrupt data and reboot persistence.

    The launchers seed their disposable disk through wallpaper_fixture.py.
    Its RGB DC-only tiles have exact colours; the 4097x17 photo needs 1/4
    decoding to fit the wallpaper's 2048-side budget.
    """
    area = lambda image: (0, 0, image.width, image.height - TASKBAR_HEIGHT)

    def click_label(image, text, field=False):
        colours = ((TEXT, FIELD), (SELECT_TEXT, SELECT)) if field else ((TEXT, FACE),)
        for foreground, background in colours:
            origin = find_text(image, area(image), text, foreground, background)[0]
            if origin is not None:
                s.qmp.move_to(origin[0] + 8, origin[1] + 5)
                s.qmp.click()
                time.sleep(1.5)
                return
        raise Failure("wallpaper: missing control or list entry " + text)

    def open_properties():
        s.run("display", wait=3)
        deadline = time.time() + 40
        while True:
            image = s.shot("jpeg-properties")
            if find_text(image, area(image), "Background:", TEXT, FACE)[0] is not None:
                return image
            if time.time() >= deadline:
                raise Failure("wallpaper: Display Properties did not open")
            time.sleep(1)

    def expect_preview(image):
        label = find_text(image, area(image), "Background:", TEXT, FACE)[0]
        if label is None:
            raise Failure("wallpaper: no Background label beside the preview")
        # The monitor's screen ends 40 pixels above the label, and is 95 high
        # at the default 1280x800. Check inside each half, away from its bezel.
        y = label[1] - 87
        expect_pixel(image, image.width // 2 - 40, y, (224, 48, 80), "JPEG preview left half")
        expect_pixel(image, image.width // 2 + 40, y, (32, 208, 96), "JPEG preview right half")

    def expect_tiles(image):
        for x, y in ((640, 320), (800, 480), (1024, 160)):
            for dx, dy, colour in ((0, 0, (224, 48, 80)), (8, 0, (32, 208, 96)),
                                   (0, 8, (48, 80, 224)), (8, 8, (224, 208, 48))):
                expect_pixel(image, x + dx, y + dy, colour, "JPEG tiled wallpaper")

    def expect_photo(image):
        for y in (200, 400, 600):
            expect_pixel(image, 300, y, (224, 48, 80), "reduced JPEG wallpaper left half")
            expect_pixel(image, 1100, y, (32, 208, 96), "reduced JPEG wallpaper right half")

    def browse(path, accepted):
        image = s.shot("jpeg-before-browse")
        click_label(image, "Browse...")
        image = s.shot("jpeg-browse-prompt")
        for text in ("Look in:", "File name:"):
            expect_text(image, area(image), text, TEXT, FACE, "Browse opens the Open dialog")
        s.qmp.type_line(path)
        s.qmp.tap("ret", pause=2)
        s.qmp.move_to(1000, 100)
        image = s.shot("jpeg-browse-result")
        if not accepted:
            expect_text(image, area(image), "That file is not an image this system can show.", TEXT, FACE,
                        "a valid header with missing EOI is rejected")
            s.qmp.tap("esc", pause=1)
        else:
            expect_text(image, area(image), "Background:", TEXT, FACE, "a valid image closes Browse")

    image = open_properties()
    # Mixed-case .jpeg and .jpg both enter the list; names lose the whole suffix.
    for name in ("00-I5 Photo", "01-I5 RGB"):
        expect_text(image, area(image), name, TEXT, FIELD, "JPEG listed by its name")
    if find_text(image, area(image), "00-I5 Photo.", TEXT, FIELD)[0] is not None:
        raise Failure("wallpaper: .jpeg name retained part of its extension")
    click_label(image, "00-I5 Photo", field=True)
    expect_preview(s.shot("jpeg-reduced-preview"))
    click_label(s.shot("jpeg-position"), "Stretch", field=True)
    s.qmp.tap("up", pause=0.3)
    s.qmp.tap("up", pause=0.3)
    s.qmp.tap("ret", pause=1)
    s.qmp.move_to(1000, 100)
    expect_text(s.shot("jpeg-center-option"), area(image), "Center", TEXT, FIELD, "centred JPEG chosen")
    s.qmp.tap("ret", pause=4)
    image = s.shot("jpeg-reduced-exact-dimensions")
    # 4097x17 becomes 1025x5 at 1/4; this proves the consumer's output budget,
    # which Stretch alone would conceal if full-size decoding were used.
    left, top = (image.width - 1025) // 2, (image.height - 5) // 2
    for x, y in ((left-1,top+2),(left+1025,top+2),(640,top-1),(640,top+5)):
        expect_pixel(image, x, y, (0,128,128), "reduced JPEG exact boundary")
    expect_pixel(image, left, top+2, (224,48,80), "reduced JPEG first column")
    expect_pixel(image, left+1024, top+2, (32,208,96), "reduced JPEG last column")
    image = open_properties()
    click_label(image, "01-I5 RGB", field=True)
    s.qmp.tap("ret", pause=4)
    expect_tiles(s.shot("jpeg-tiled-desktop"))

    open_properties()
    browse("/i5-broken.jpg", accepted=False)
    s.qmp.tap("esc", pause=2)
    expect_tiles(s.shot("jpeg-rejection-keeps-wallpaper"))

    open_properties()
    browse("/i5-picture.png", accepted=True)
    s.qmp.tap("ret", pause=4)
    expect_tiles(s.shot("jpeg-content-not-extension"))

    image = open_properties()
    click_label(image, "00-I5 Photo", field=True)
    expect_preview(s.shot("jpeg-final-preview"))
    s.qmp.tap("ret", pause=4)
    expect_photo(s.shot("jpeg-reduced-desktop"))

    if not s.serial:
        raise Failure("wallpaper persistence needs the guest serial log")
    marker = "handoff: starting /bin/init"
    boots = Path(s.serial).read_text(errors="replace").count(marker)
    s.qmp.cmd("set-action", reboot="reset")
    s.qmp.cmd("system_reset")
    deadline = time.time() + 240
    while Path(s.serial).read_text(errors="replace").count(marker) <= boots:
        if time.time() >= deadline:
            raise Failure("wallpaper persistence: machine did not restart")
        time.sleep(0.5)
    time.sleep(75)
    expect_photo(s.shot("jpeg-wallpaper-after-reboot"))
    image = open_properties()
    expect_text(image, area(image), "00-I5 Photo", SELECT_TEXT, SELECT, "saved JPEG remains selected after reboot")
    expect_preview(image)
    s.qmp.tap("esc", pause=2)


def scenario_effects(s):
    """Apply/Cancel, independent flags and a real restart of saved effects."""
    labels = ("Show shadows under windows", "Show shadow under mouse pointer")

    def click_text(text):
        image = s.shot("find-" + text.split()[0].lower())
        origin = find_text(image, (image.width // 4, image.height // 8, image.width * 3 // 4, image.height * 7 // 8), text, TEXT, FACE)[0]
        if origin is None:
            raise Failure("missing effects control: " + text)
        s.qmp.move_to(origin[0] + 8, origin[1] + 5)
        s.qmp.click()
        time.sleep(1)

    def open_appearance():
        # Effects... is on the Appearance tab, as in the period's sheet.
        s.run("display")
        s.qmp.chord("shift", "tab")
        s.qmp.tap("right", pause=2)

    def open_effects(expected):
        click_text("Effects...")
        image = s.shot("effects-options")
        for label, checked in zip(labels, expected):
            origin = find_text(image, (image.width // 4, image.height // 8, image.width * 3 // 4, image.height * 7 // 8), label, TEXT, FACE)[0]
            if origin is None:
                raise Failure("missing effects checkbox: " + label)
            # 13px checkbox, then the toolkit's 6px gap. Only its interior
            # counts, so the dark sunken border cannot masquerade as a tick.
            x, y = origin
            tick = any(image.getpixel((xx, yy)) == TEXT
                       for yy in range(y + 3, y + 10) for xx in range(x - 16, x - 9))
            if tick != checked:
                raise Failure("unexpected checkbox state: %s = %s" % (label, tick))

    open_appearance()
    open_effects((True, True))
    click_text(labels[0])
    s.qmp.tap("esc", pause=1)
    open_effects((True, True))  # Inner Cancel discards edits.
    click_text(labels[0])
    s.qmp.tap("ret", pause=1)
    s.qmp.tap("esc", pause=2)  # Outer Cancel discards staged edits.
    open_appearance()
    open_effects((True, True))
    current = (True, True)
    applied = {}
    for flags in ((False, True), (False, False), (True, False), (True, True), (False, False)):
        # The preceding dialog is open; change only mismatching options.
        for i, desired in enumerate(flags):
            if desired != current[i]:
                click_text(labels[i])
        s.qmp.tap("ret", pause=1)
        click_text("Apply")
        applied[flags] = s.shot("effects-applied-%d%d" % flags)
        open_effects(flags)
        current = flags
    s.qmp.tap("esc", pause=1)
    s.qmp.tap("esc", pause=2)

    # Compare the same sheet on the same wallpaper, with the pointer shadow
    # disabled in both shots. Inspect only pixels outside its opaque frame.
    off, on = applied[(False, False)], applied[(True, False)]
    face = [(x, y) for y in range(100, off.height - 100)
            for x in range(off.width // 4, off.width * 3 // 4) if off.getpixel((x, y)) == FACE]
    if not face:
        raise Failure("effects: no property sheet found")
    left, right = min(x for x, y in face) - 2, max(x for x, y in face) + 2
    top, bottom = min(y for x, y in face) - 3, max(y for x, y in face) + 2
    darkened = 0
    for y in range(max(0, top - 12), min(off.height, bottom + 16)):
        for x in range(max(0, left - 12), min(off.width, right + 16)):
            if left <= x <= right and top <= y <= bottom:
                continue
            before, after = off.getpixel((x, y)), on.getpixel((x, y))
            darkened += all(a <= b for a, b in zip(after, before)) and after != before
    if darkened < 100:
        raise Failure("effects: enabling window shadows did not darken the outside of the frame")

    marker = "handoff: starting /bin/init"
    with io.open(s.serial, encoding="utf-8", errors="replace") as log:
        boots = log.read().count(marker)
    s.qmp.cmd("set-action", reboot="reset")
    s.qmp.cmd("system_reset")
    deadline = time.time() + 240
    while True:
        with io.open(s.serial, encoding="utf-8", errors="replace") as log:
            if log.read().count(marker) > boots:
                break
        if time.time() > deadline:
            raise Failure("effects persistence: machine did not restart")
        time.sleep(0.5)
    time.sleep(75)
    open_appearance()
    open_effects((False, False))
    s.qmp.tap("esc", pause=1)
    s.qmp.tap("esc", pause=1)


def scenario_appearance(s):
    """The interface's fonts change while programs run (docs/desktop/DISPLAY_PROPERTIES.md#appearance).

    Notepad holds a line of text. Display Properties' Appearance tab, by
    keyboard: TAB to the item, TAB to the font, UP to the face before MS Sans
    Serif in the list (a Liberation one), then TAB through Size, Effects...,
    OK and Cancel to Apply. windowd says it took the new faces, the sheet
    redraws itself with them, and once it closes Notepad's line is drawn in
    them too: the baked body face no longer matches either. A Display
    Properties opened afterwards reads appearance.cfg and starts in them. DOWN
    puts MS Sans Serif back and OK applies it: Notepad's line matches the
    baked face again, pixel for pixel. Last, smoothing: title bars in
    Liberation Sans at 20 pixels per em, 1-bit, then Smooth edges of screen
    fonts from Effects, which draws their edges grey.
    """
    screen = (0, 0, 1280, 800)
    sample = "fontsample"
    item = "Menus and window text"
    marker = "windowd: interface faces changed, 2 from files"

    def changes():
        with io.open(s.serial, encoding="utf-8", errors="replace") as log:
            return log.read().count(marker)

    def open_appearance():
        s.run("display")
        s.qmp.chord("shift", "tab")
        time.sleep(1.0)
        s.qmp.tap("right", pause=3.0)

    def to_font():
        s.qmp.tap("tab", pause=0.5)   # item
        s.qmp.tap("tab", pause=0.5)   # font

    def wait_change(count, what):
        deadline = time.time() + 30
        while changes() < count:
            if time.time() > deadline:
                raise Failure("windowd did not announce the new faces after " + what)
            time.sleep(0.5)
        time.sleep(3.0)

    if s.serial is None:
        raise Failure("the scenario reads windowd's line from the serial log")
    s.open_notepad()
    s.qmp.type_text(sample)
    time.sleep(1.0)
    expect_text(s.shot("notepad-baked"), screen, sample, TEXT, FIELD, "Notepad's line in the default face")

    open_appearance()
    image = s.shot("appearance-default")
    expect_text(image, screen, item, TEXT, FIELD, "the item list in the default face")
    before = changes()
    to_font()
    s.qmp.tap("up", pause=2.0)
    for _ in range(5):                # size, Effects..., OK, Cancel, Apply
        s.qmp.tap("tab", pause=0.5)
    s.qmp.tap("spc")
    wait_change(before + 1, "Apply")
    image = s.shot("appearance-applied")
    if find_text(image, screen, item, TEXT, FIELD)[0] is not None:
        raise Failure("the sheet still draws its item list in the baked face after Apply")
    s.qmp.tap("esc", pause=3.0)
    image = s.shot("notepad-new-face")
    if find_text(image, screen, sample, TEXT, FIELD)[0] is not None:
        raise Failure("Notepad still draws its line in the baked face after the change")

    open_appearance()
    image = s.shot("appearance-reopened")
    if find_text(image, screen, item, TEXT, FIELD)[0] is not None:
        raise Failure("a sheet opened after the change does not start in the new face")
    to_font()
    s.qmp.tap("down", pause=2.0)
    s.qmp.tap("ret")
    wait_change(before + 2, "OK")
    expect_text(s.shot("notepad-restored"), screen, sample, TEXT, FIELD,
                "Notepad's line in the default face once it is back")

    # Smoothing. Title bars in Liberation Sans at 20 pixels per em, whose
    # gasp table asks for grey there: applied 1-bit first, then with Smooth
    # edges of screen fonts. Every title bar is drawn again, and the pixels
    # that changed take colours the 1-bit screen had nowhere: the grey edges.
    # The list is the fonts staged in /system/fonts by name: RetroSans is
    # last and Liberation Sans ninth from it.
    open_appearance()
    s.qmp.tap("tab", pause=0.5)       # item
    s.qmp.tap("down", pause=1.0)      # Title bars
    s.qmp.tap("tab", pause=0.5)       # font
    for _ in range(9):
        s.qmp.tap("up", pause=0.3)
    s.qmp.tap("tab", pause=0.5)       # size, 17
    for _ in range(3):
        s.qmp.tap("down", pause=0.3)
    for _ in range(4):                # Effects..., OK, Cancel, Apply
        s.qmp.tap("tab", pause=0.5)
    s.qmp.tap("spc")
    wait_change(before + 3, "Apply with Liberation Sans in the title bars")
    # The pointer's shadow blends too: it sits in the same place in both
    # shots, so it is no difference.
    s.qmp.move_to(1100, 400)
    time.sleep(1.0)
    mono = s.shot("captions-1bit")
    origin = find_text(mono, screen, "Effects...", TEXT, FACE)[0]
    if origin is None:
        raise Failure("the Effects... button is not on the Appearance tab")
    s.qmp.move_to(origin[0] + 8, origin[1] + 5)
    s.qmp.click()
    time.sleep(2.0)
    image = s.shot("effects-smoothing")
    origin = find_text(image, screen, "Smooth edges of screen fonts", TEXT, FACE)[0]
    if origin is None:
        raise Failure("Effects has no Smooth edges of screen fonts")
    s.qmp.move_to(origin[0] + 8, origin[1] + 5)
    s.qmp.click()
    time.sleep(1.0)
    s.qmp.tap("ret", pause=1.0)       # the dialog's OK
    image = s.shot("smoothing-staged")
    origin = find_text(image, screen, "Apply", TEXT, FACE)[0]
    if origin is None:
        raise Failure("Apply is not enabled once smoothing is staged")
    s.qmp.move_to(origin[0] + 8, origin[1] + 5)
    s.qmp.click()
    wait_change(before + 4, "Apply with smoothing")
    s.qmp.move_to(1100, 400)
    time.sleep(1.0)
    smooth = s.shot("captions-smooth")
    colours = set(mono.getdata())
    grey = sum(1 for a, b in zip(mono.getdata(), smooth.getdata()) if a != b and b not in colours)
    if grey < 40:
        raise Failure("smoothing drew %d new edge pixels in the title bars; expected grey edges" % grey)


def scenario_resolution(s):
    """Changing the resolution (docs/desktop/DISPLAY_PROPERTIES.md).

    Display Properties' Settings tab, by keyboard: SHIFT+TAB to the tabs, two
    arrows to Settings, TAB to the slider, Home and two steps right is
    1024x768, Enter is OK. The screen changes mode at once and asks whether to
    keep it; Enter is Yes. Then once more to 800x600 with Apply, and no answer:
    after the countdown the screen is back at 1024x768. Last, a restart: the
    desktop sets the kept 1024x768 again.
    """
    def open_settings():
        s.run("display")
        s.qmp.chord("shift", "tab")
        time.sleep(1.0)
        s.qmp.tap("right", pause=2.0)
        s.qmp.tap("right", pause=2.0)
        s.qmp.tap("tab", pause=1.0)

    before = s.shot("native")
    open_settings()
    s.qmp.tap("home", pause=1.0)
    s.qmp.tap("right", pause=1.0)
    s.qmp.tap("right", pause=2.0)
    image = s.shot("slider-1024")
    expect_text(image, (0, 0, image.size[0], image.size[1]), "1024 by 768 pixels", TEXT, FACE,
                "the slider names the mode it is on")
    s.qmp.tap("ret", pause=8.0)
    image = s.shot("keep-settings")
    if image.size != (1024, 768):
        raise Failure("after OK the screen should be 1024x768, not %dx%d" % image.size)
    expect_text(image, (0, 0, 1024, 768), "Keep these settings?", TEXT, FACE,
                "a new mode asks to be kept")
    s.qmp.tap("ret", pause=6.0)
    image = s.shot("kept")
    if image.size != (1024, 768):
        raise Failure("Yes should keep 1024x768, the screen is %dx%d" % image.size)
    expect_taskbar_present(image, "the taskbar follows the new width")

    open_settings()
    s.qmp.tap("left", pause=2.0)
    s.qmp.tap("tab", pause=0.5)   # colour quality
    s.qmp.tap("tab", pause=0.5)   # OK
    s.qmp.tap("tab", pause=0.5)   # Cancel
    s.qmp.tap("tab", pause=0.5)   # Apply
    s.qmp.tap("spc", pause=8.0)
    image = s.shot("trial-800")
    if image.size != (800, 600):
        raise Failure("Apply should try 800x600, the screen is %dx%d" % image.size)
    time.sleep(25.0)
    image = s.shot("reverted")
    if image.size != (1024, 768):
        raise Failure("without an answer the screen should go back to 1024x768, not %dx%d" % image.size)
    s.qmp.tap("esc", pause=5.0)

    # The kept mode is the user's: after a restart the desktop sets it again.
    # QEMU runs with -no-reboot, which turns a reset into a stop: set-action
    # makes this one a real restart. The new boot has to reach init, or the
    # shot below would be the old session's last frame.
    if s.serial is None:
        raise Failure("the restart needs the serial log")
    marker = "handoff: starting /bin/init"
    with io.open(s.serial, "r", encoding="utf-8", errors="replace") as fh:
        boots = fh.read().count(marker)
    s.qmp.cmd("set-action", reboot="reset")
    s.qmp.cmd("system_reset")
    deadline = time.time() + 240
    while True:
        with io.open(s.serial, "r", encoding="utf-8", errors="replace") as fh:
            if fh.read().count(marker) > boots:
                break
        if time.time() > deadline:
            raise Failure("the machine did not boot again after the reset")
        time.sleep(0.5)
    time.sleep(75.0)
    image = s.shot("after-restart")
    if image.size != (1024, 768):
        raise Failure("after a restart the saved 1024x768 should be back, the screen is %dx%d" % image.size)
    expect_taskbar_present(image, "the taskbar at the saved width")


def scenario_appwiz(s):
    """Agregar o quitar programas: la ventana que desinstala.

    Se llega por el grupo System del launcher, que es donde la declara su
    .sxres. La lista muestra lo instalado FUERA de la imagen del sistema, asi
    que con Doom instalado tiene exactamente una fila; sin el, la captura seria
    de una lista vacia y no se veria ni el icono, ni el tamano, ni la casilla
    de datos.

    NO se aprieta Remove: este harness saca fotos, no desinstala. El que valida
    el borrado es `build.sh smoke appwiz-smoke`.
    """
    s.open_appwiz()
    s.shot("appwiz")
    # TAB lleva el foco de la lista a la casilla de datos y el espacio la marca:
    # con Doom seleccionado ahi se lee el path de los WAD, que es la mitad
    # interesante de la ventana.
    s.qmp.tap("tab", pause=5.0)
    s.qmp.tap("spc", pause=6.0)
    s.shot("appwiz-datos")
    # Y la confirmacion, que es donde se ve que el dialogo dice exactamente que
    # se va a borrar. Se llega con el mouse y no con TAB porque llegar al boton
    # por teclado no resulto reproducible en este harness; coordenadas fijas,
    # como en el escenario del layout de teclado, que la ventana la ubica el WM
    # siempre en el mismo lugar (1280x800, ver windowd_layout.h).
    s.qmp.move_to(530, 551)
    s.qmp.click()
    time.sleep(6.0)
    s.shot("appwiz-confirmacion")
    # Se cancela con ESC: el boton por defecto del dialogo es Cancel justamente
    # para que un Enter de mas no borre nada. Este harness saca fotos.
    s.qmp.tap("esc", pause=3.0)
    # Un ESC mas cierra appwiz y descubre la grilla del launcher, que es donde
    # se mira el rotulo de dos lineas: un nombre largo tiene que partirse por un
    # espacio y quedar centrado, no recortado por los dos lados.
    s.qmp.tap("esc", pause=8.0)
    s.shot("progman-rotulo")


def scenario_logview(s):
    """Log Viewer (docs/userland/LOG_VIEWER.md): the system log, its
    categories, a kernel subsystem picked from them, and Find."""
    s.run("logview")
    image = s.shot("logview")
    # "All lines" starts selected, so its neighbours are what is on white.
    if find_text(image, (0, 0, 1280, 770), "Problems", TEXT, FIELD)[0] is None:
        raise Failure("Log Viewer does not list its categories")
    kernel = find_text(image, (0, 0, 1280, 770), "Kernel", TEXT, FIELD)[0]
    if kernel is None:
        raise Failure("Log Viewer has no Kernel category")
    if find_text(image, (0, 0, 1280, 770), "Message", TEXT, FACE)[0] is None:
        raise Failure("Log Viewer's list has no header")
    # The row under Kernel is its first subsystem.
    s.qmp.move_to(kernel[0] + 20, kernel[1] + 20)
    s.qmp.click()
    time.sleep(1.5)
    image = s.shot("logview-subsystem")
    if find_text(image, (0, 0, 1280, 770), "Programs", TEXT, FIELD)[0] is None:
        raise Failure("Log Viewer shows no programs: the system's lines are everyone's")
    # The first line of that subsystem: the panel below shows it whole.
    header = find_text(image, (0, 0, 1280, 770), "Message", TEXT, FACE)[0]
    if header is None:
        raise Failure("Log Viewer's list lost its header")
    s.qmp.move_to(header[0] + 40, header[1] + 22)
    s.qmp.click()
    time.sleep(1.5)
    s.qmp.chord("ctrl", "c")
    time.sleep(1.0)
    image = s.shot("logview-copied")
    if find_text(image, (0, 0, 1280, 770), "Copied line", TEXT, FACE)[0] is None:
        raise Failure("Ctrl+C did not copy the selected line")
    # Save Log... (docs/desktop/FILE_DIALOG.md): the Save As dialog lists
    # the profile, Enter saves under the suggested name, and saving it again
    # asks before replacing it.
    s.qmp.chord("ctrl", "s")
    time.sleep(2.0)
    image = s.shot("logview-save-as")
    if find_text(image, (0, 0, 1280, 770), "Save in:", TEXT, FACE)[0] is None:
        raise Failure("Ctrl+S did not open the Save As dialog")
    if find_text(image, (0, 0, 1280, 770), "File name:", TEXT, FACE)[0] is None:
        raise Failure("the Save As dialog has no File name field")
    s.qmp.tap("ret")
    time.sleep(2.0)
    image = s.shot("logview-saved")
    if find_text(image, (0, 0, 1280, 770), "replace it?", TEXT, FACE)[0] is not None:
        # Left from an earlier run: Tab moves from No to Yes.
        s.qmp.tap("tab")
        s.qmp.tap("ret")
        time.sleep(2.0)
        image = s.shot("logview-saved")
    if find_text(image, (0, 0, 1280, 770), "Saved", TEXT, FACE)[0] is None:
        raise Failure("Save Log... did not report the lines saved")
    s.qmp.chord("ctrl", "s")
    time.sleep(2.0)
    s.qmp.tap("ret")
    time.sleep(2.0)
    image = s.shot("logview-replace")
    if find_text(image, (0, 0, 1280, 770), "replace it?", TEXT, FACE)[0] is None:
        raise Failure("saving over an existing file did not ask first")
    # No is the default: back to the Save As dialog, then Esc cancels it.
    s.qmp.tap("ret")
    time.sleep(2.0)
    image = s.shot("logview-save-again")
    if find_text(image, (0, 0, 1280, 770), "Save in:", TEXT, FACE)[0] is None:
        raise Failure("No did not bring the Save As dialog back")
    s.qmp.tap("esc")
    time.sleep(2.0)
    image = s.shot("logview-save-cancelled")
    if find_text(image, (0, 0, 1280, 770), "Save in:", TEXT, FACE)[0] is not None:
        raise Failure("Esc did not close the Save As dialog")


def scenario_sxgldiag(s):
    """SxGL Diagnostic Tool (docs/desktop/SXGL_DIAG.md): the System page, the
    Display page with a software test run to the end, and the Renderer page."""
    whole = (0, 0, 1280, 770)
    s.run("sxgldiag")
    image = s.shot("sxgldiag-system")
    if find_text(image, whole, "System information", TEXT, FACE)[0] is None:
        raise Failure("SxGL Diagnostic Tool did not open on its System page")
    if find_text(image, whole, "1.1 SxGL subset", TEXT, FACE)[0] is None:
        raise Failure("the System page does not show SxGL's version")
    tab = find_text(image, whole, "Display", TEXT, FACE)[0]
    if tab is None:
        raise Failure("SxGL Diagnostic Tool has no Display tab")
    s.qmp.move_to(tab[0] + 10, tab[1] + 6)
    s.qmp.click()
    time.sleep(1.5)
    image = s.shot("sxgldiag-display")
    button = find_text(image, whole, "Test software", TEXT, FACE)[0]
    if button is None:
        raise Failure("the Display page has no Test software button")
    s.qmp.move_to(button[0] + 20, button[1] + 6)
    s.qmp.click()
    # Five seconds of test, plus the frames TCG is slow to present.
    time.sleep(12.0)
    image = s.shot("sxgldiag-tested")
    if find_text(image, whole, "Software test passed", TEXT, FIELD)[0] is None:
        raise Failure("the software test did not report a pass in the Notes")
    # The GPU button is drawn in black only when it is enabled: on a machine
    # with virgl its test has to pass too.
    button = find_text(image, whole, "Test GPU", TEXT, FACE)[0]
    if button is not None:
        s.qmp.move_to(button[0] + 10, button[1] + 6)
        s.qmp.click()
        time.sleep(12.0)
        image = s.shot("sxgldiag-gpu-tested")
        if find_text(image, whole, "GPU test passed", TEXT, FIELD)[0] is None:
            raise Failure("the GPU test did not report a pass in the Notes")
    tab = find_text(image, whole, "Renderer", TEXT, FACE)[0]
    if tab is None:
        raise Failure("SxGL Diagnostic Tool has no Renderer tab")
    s.qmp.move_to(tab[0] + 10, tab[1] + 6)
    s.qmp.click()
    time.sleep(1.5)
    image = s.shot("sxgldiag-renderer")
    if find_text(image, whole, "GL_RENDERER", TEXT, FIELD)[0] is None:
        raise Failure("the Renderer page does not list GL_RENDERER")
    button = find_text(image, whole, "Save All Information...", TEXT, FACE)[0]
    if button is None:
        raise Failure("SxGL Diagnostic Tool has no Save All Information button")
    s.qmp.move_to(button[0] + 20, button[1] + 6)
    s.qmp.click()
    time.sleep(2.0)
    button = find_text(image, whole, "Next Page", TEXT, FACE)[0]
    s.qmp.move_to(button[0] + 10, button[1] + 6)
    s.qmp.click()
    time.sleep(1.5)
    image = s.shot("sxgldiag-help")
    if find_text(image, whole, "Saved to /users/user/SxGLDiag.txt", TEXT, FACE)[0] is None:
        raise Failure("Save All Information did not save the report")
    if find_text(image, whole, "Where to look next:", TEXT, FACE)[0] is None:
        raise Failure("Next Page did not reach More Help")


def scenario_devmgmt(s):
    """Device Manager (docs/userland/DEVICE_MANAGER.md): the tree by type with
    the groups that hold a problem open, the same machine by connection, and
    a device's Properties on its General and Resources tabs."""
    def settle(name):
        image = s.shot(name)
        for _ in range(5):
            time.sleep(2.0)
            again = s.shot(name)
            if list(again.getdata()) == list(image.getdata()):
                break
            image = again
        return image

    s.run("devmgmt")
    image = settle("devmgmt")
    expect_text(image, (0, 0, 1280, 770), "Computer", SELECT_TEXT, SELECT,
                "the tree starts at the computer, selected")
    expect_text(image, (0, 0, 1280, 770), "System devices", TEXT, FIELD, "the devices are grouped by type")
    expect_text(image, (0, 0, 1280, 770), "Storage controllers", TEXT, FIELD,
                "the disk controller has its group")

    # View > Devices by connection: every branch open, the controllers under
    # the computer.
    view = find_text(image, (0, 0, 1280, 770), "View", TEXT, FACE)[0]
    if view is None:
        raise Failure("Device Manager has no View menu")
    s.qmp.move_to(view[0] + 4, view[1] + 4)
    s.qmp.click()
    time.sleep(1.5)
    image = s.shot("devmgmt-view-menu")
    item = find_text(image, (0, 0, 1280, 770), "Devices by connection", TEXT, FACE)[0]
    if item is None:
        raise Failure("the View menu has no Devices by connection")
    s.qmp.move_to(item[0] + 4, item[1] + 4)
    s.qmp.click()
    time.sleep(2.0)
    image = settle("devmgmt-connection")
    row = find_text(image, (0, 0, 1280, 770), "Intel SATA AHCI controller", TEXT, FIELD)[0]
    if row is None:
        raise Failure("by connection does not list the AHCI controller under the computer")

    # Its Properties: General, then Resources.
    s.qmp.move_to(row[0] + 4, row[1] + 4)
    s.qmp.click()
    time.sleep(1.5)
    s.qmp.chord("alt", "ret")
    time.sleep(3.0)
    image = s.shot("devmgmt-properties")
    expect_text(image, (0, 0, 1280, 800), "This device is working properly.", TEXT, FACE,
                "Properties says the controller works")
    tab = find_text(image, (0, 0, 1280, 800), "Resources", TEXT, FACE)[0]
    if tab is None:
        raise Failure("Properties has no Resources tab")
    s.qmp.move_to(tab[0] + 4, tab[1] + 4)
    s.qmp.click()
    time.sleep(1.5)
    image = s.shot("devmgmt-resources")
    expect_text(image, (0, 0, 1280, 800), "Memory range:", TEXT, FACE,
                "Resources lists the controller's memory range")
    s.qmp.tap("esc", pause=2.0)


def scenario_diskmgmt(s):
    """Disk Management (docs/userland/DISK_MANAGEMENT.md): the volume list,
    the disk map, Properties, then Initialize and New Partition on a blank
    disk through the real consent prompt.

    shoot.sh attaches a blank 64 MB disk (serial SXBLANK0) for this scenario
    only; the system's disks are never written. The writes themselves are
    checked by `build.sh smoke diskmgmt-smoke`; this looks at the dialogs and
    the map after each step.
    """
    def settle(name):
        image = s.shot(name)
        for _ in range(5):
            time.sleep(2.0)
            again = s.shot(name)
            if list(again.getdata()) == list(image.getdata()):
                break
            image = again
        return image

    def select_on_map(point, status, image):
        # The pointer is relative and a step can be lost: click, then check
        # the status bar names what was clicked, and try again if not.
        for _ in range(3):
            s.qmp.move_to(*point)
            s.qmp.click()
            time.sleep(1.5)
            image = s.shot("diskmgmt-select")
            if find_text(image, (0, 600, 1280, 680), status, TEXT, FACE)[0] is not None:
                return image
        raise Failure("the map did not select %r" % status)

    def context_item(downs):
        # Shift+F10 opens the selection's menu; each Down moves one item.
        s.qmp.chord("shift", "f10")
        time.sleep(1.5)
        for _ in range(downs):
            s.qmp.tap("down", pause=0.4)
        s.qmp.tap("ret", pause=3.0)

    def consent(name):
        # The prompt arms after a moment; Y is the only answer that counts.
        time.sleep(3.0)
        s.shot(name)
        s.qmp.tap("y", pause=0.0)
        time.sleep(8.0)

    s.run("diskmgmt")
    image = settle("diskmgmt")
    header = find_text(image, (0, 0, 1280, 770), "File System", TEXT, FACE)[0]
    if header is None:
        raise Failure("Disk Management does not show its volume list")
    expect_text(image, (0, header[1], 1280, 770), "Online", TEXT, FACE,
                "each disk's box says it is online")
    expect_text(image, (0, header[1], 1280, 770), "Healthy (System)", TEXT, FIELD,
                "the root volume is drawn on the map as the system's")
    # The root's row, by its mount point, then Alt+Enter for Properties.
    row = find_text(image, (0, header[1] + 8, 1280, header[1] + 120), "/", TEXT, FIELD)[0]
    if row is None:
        raise Failure("Disk Management does not list the root volume")
    s.qmp.move_to(row[0] + 2, row[1] + 6)
    s.qmp.click()
    time.sleep(1.5)
    s.qmp.chord("alt", "ret")
    time.sleep(3.0)
    image = s.shot("diskmgmt-properties")
    expect_text(image, (0, 0, 1280, 800), "Mounted at:", TEXT, FACE,
                "Properties shows where the volume is mounted")
    s.qmp.tap("esc", pause=2.0)

    # The blank disk: select its box, then Initialize from its context menu.
    image = settle("diskmgmt-blank")
    box = find_text(image, (0, header[1], 1280, 770), "Not Initialized", TEXT, FACE)[0]
    if box is None:
        raise Failure("the blank disk is not shown as Not Initialized")
    select_on_map((box[0] + 4, box[1] + 4), "QEMU HARDDISK, 64 MB", image)
    context_item(1)
    image = s.shot("diskmgmt-initialize")
    expect_text(image, (0, 0, 1280, 800), "with a GPT partition table?", TEXT, FACE,
                "Initialize asks before writing")
    # No has the focus; Tab moves it to Yes.
    s.qmp.tap("tab", pause=0.5)
    s.qmp.tap("ret", pause=0.5)
    consent("diskmgmt-initialize-consent")
    image = settle("diskmgmt-initialized")
    expect_text(image, (0, header[1], 1280, 770), "Free space", TEXT, FIELD,
                "the initialized disk shows its free space")

    # New Partition from the same box: second in its menu, after the now
    # disabled Initialize (Down stops on disabled items, as in Windows).
    context_item(2)
    image = s.shot("diskmgmt-new-partition")
    expect_text(image, (0, 0, 1280, 800), "Format as SxFS", TEXT, FACE,
                "New Partition offers to format")
    s.qmp.tap("ret", pause=1.0)
    consent("diskmgmt-new-partition-consent")
    image = settle("diskmgmt-partitioned")
    expect_text(image, (0, header[1], 1280, 770), "New Volume", TEXT, FIELD,
                "the new partition is on the map with its label")

    # Mount it: select its segment, then Mount... (Format, Delete, Mount).
    volume = find_text(image, (0, header[1] + 120, 1280, 770), "New Volume", TEXT, FIELD)[0]
    if volume is None:
        raise Failure("the new partition is not on the map")
    select_on_map((volume[0] + 4, volume[1] + 4), "SavanXP SxFS", image)
    context_item(3)
    image = s.shot("diskmgmt-mount")
    expect_text(image, (0, 0, 1280, 800), "Mount the volume as a folder under /mnt:", TEXT, FACE,
                "Mount asks for the folder")
    s.qmp.tap("ret", pause=1.0)
    consent("diskmgmt-mount-consent")
    image = settle("diskmgmt-mounted")
    # In the list, where its row is the selected one: on the map the pointer
    # and the selection's hatch sit over the text.
    expect_text(image, (0, header[1], 1280, header[1] + 120), "/mnt/new-volume", SELECT_TEXT, SELECT,
                "the mounted volume is named by its mount point")


def scenario_kbdlayout(s):
    """The keyboard layout selector: a click on the taskbar indicator opens
    the anchored popup, and a click on a row applies that layout and closes
    it.

    Fixed geometry (1280x800, see desktop_taskbar.c and windowd.c): the
    indicator is the first cell of the tray; the popup is 160x64, anchored
    above the tray at x=1116..1276, y=708..772, with a row every 20 pixels
    from y=710: English (US), Spanish (Latin America), Spanish (Spain).
    """
    s.shot("desktop")

    # The layout cell is 30 px wide at x=1166..1195, between the network and
    # volume cells (see taskbar_smoke.py).
    s.qmp.move_to(1181, 787)
    s.qmp.click()
    time.sleep(1.0)
    s.shot("popup-abierto")

    # The popup's second row ("Spanish (Latin America)"); the guest starts on
    # the first, English (US), the default. From here on type_line types for
    # ES-LA.
    s.qmp.move_to(1228, 740)
    s.qmp.click()
    time.sleep(1.5)
    s.shot("layout-es-la")
    s.qmp.layout_keys = Qmp.ES_LA_KEYS

    # Check that the core really switched: in Notepad, the physical key that
    # types ';' on US types an N with tilde on ES-LA, just chosen, drawn from
    # its UTF-8 in the editor; then the dead acute (US '[') and an a make an
    # a with acute.
    s.open_notepad()
    s.qmp.tap("semicolon")
    s.qmp.tap("bracket_left")
    s.qmp.tap("a")
    time.sleep(0.5)
    s.shot("notepad-es-la")

    # The third row, Spanish (Spain); back in Notepad, the key left of Enter
    # types a c with cedilla there.
    s.qmp.move_to(1181, 787)
    s.qmp.click()
    time.sleep(1.0)
    s.shot("popup-es-la")
    s.qmp.move_to(1228, 760)
    s.qmp.click()
    time.sleep(1.5)
    s.qmp.move_to(640, 400)
    s.qmp.click()
    time.sleep(0.5)
    s.qmp.tap("backslash")
    time.sleep(0.5)
    s.shot("notepad-es")


def scenario_contextmenu(s):
    """The desktop's context menu (docs/desktop/DESKTOP_ICONS.md).

    A right click on the background opens it with its corner at the pointer;
    near the bottom-right corner it opens to the left of and above the
    pointer instead. Hovering a row highlights it. The right click gave the
    desktop the keyboard, so the arrows and Enter choose Properties, which
    opens Display Properties (docs/desktop/DISPLAY_PROPERTIES.md). There Home
    picks "(None)" and Enter is OK, which leaves the background a plain colour.
    """
    before = s.shot("desktop")
    probe = (300, 200)

    s.qmp.move_to(400, 300)
    s.qmp.click("right")
    time.sleep(1.0)
    image = s.shot("menu-open")
    expect_text(image, (400, 300, 660, 500), "Arrange Icons", TEXT, FACE,
                "the menu opens at the pointer")
    expect_text(image, (400, 300, 660, 500), "Open Command Prompt", TEXT, FACE,
                "the menu lists the Command Prompt")

    # The first row: below the raised border, half a row down, and in the
    # check gutter so the cursor does not cover the text.
    s.qmp.move_to(408, 312)
    time.sleep(1.0)
    image = s.shot("menu-hover")
    expect_text(image, (400, 300, 660, 330), "Arrange Icons", SELECT_TEXT, SELECT,
                "hovering highlights the row")

    # A right click elsewhere closes it and opens it again there; at the
    # corner it has to flip so it stays above the taskbar.
    s.qmp.move_to(1240, 760)
    s.qmp.click("right")
    time.sleep(1.0)
    image = s.shot("menu-flipped")
    expect_text(image, (900, 480, 1240, 760), "Properties", TEXT, FACE,
                "near the corner the menu opens left of and above the pointer")

    # Up from nothing wraps to the last row, Properties.
    s.qmp.tap("up", pause=0.4)
    image = s.shot("menu-keyboard")
    expect_text(image, (900, 480, 1240, 760), "Properties", SELECT_TEXT, SELECT,
                "the arrows move through the menu")
    s.qmp.tap("ret", pause=6.0)
    image = s.shot("display-properties")
    if find_text(image, (900, 480, 1240, 760), "Open Command Prompt", TEXT, FACE)[0]:
        raise Failure("the menu is still open after running an item")
    expect_text(image, (0, 0, image.size[0], image.size[1]), "Background:", TEXT, FACE,
                "Properties opens Display Properties on its Desktop tab")

    # The focus starts on the wallpaper list: Home is "(None)", Enter is OK.
    s.qmp.tap("home", pause=2.0)
    s.qmp.tap("ret", pause=4.0)
    after = s.shot("wallpaper-none")
    if after.getpixel(probe) != (0, 128, 128):
        raise Failure("with no wallpaper the background at %r should be teal, not %r (it was %r)"
                      % (probe, after.getpixel(probe), before.getpixel(probe)))


# The desktop's grid (desktop_view.c): cells of 76x74 from (6, 6), the 32x32
# icon centred at the top of its cell and the label 36 px down.
def desktop_cell_icon(column, row):
    return (6 + column * 76 + 38, 6 + row * 74 + 18)


def desktop_cell_box(column, row):
    x = 6 + column * 76
    y = 6 + row * 74
    return (x, y + 30, x + 76, y + 74)


def scenario_desktopicons(s):
    """The icons on the desktop (docs/desktop/DESKTOP_ICONS.md, phases 2-3).

    The first session gets three shortcuts in the Desktop folder. Click
    selects, double click opens, the background takes the keyboard (arrows,
    F2 to rename), dragging moves an icon to another cell, the icon's menu
    deletes it after a question, and the background's menu makes a folder.
    """
    WHITE = (255, 255, 255)
    image = s.shot("desktop")
    for row, name in enumerate(("Command", "Files", "Notepad")):
        expect_text(image, desktop_cell_box(0, row), name, WHITE, FACE,
                    "the default shortcut %s" % name, solid_only=True)

    # Click selects: the label takes the selection colour.
    s.qmp.move_to(*desktop_cell_icon(0, 2))
    s.qmp.click()
    time.sleep(1.0)
    image = s.shot("notepad-selected")
    expect_text(image, desktop_cell_box(0, 2), "Notepad", SELECT_TEXT, SELECT,
                "a click selects the icon")

    # Double click opens: Notepad's window shows up in the middle.
    centre = (640, 380)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
    time.sleep(0.1)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
    time.sleep(6.0)
    opened = s.shot("notepad-opened")
    if opened.getpixel(centre) == image.getpixel(centre):
        raise Failure("a double click on Notepad opened no window over %r" % (centre,))
    s.qmp.chord("alt", "f4")
    time.sleep(2.0)

    # The background takes the keyboard: Up moves the selection to Files,
    # F2 renames it in place.
    s.qmp.move_to(600, 500)
    s.qmp.click()
    s.qmp.move_to(*desktop_cell_icon(0, 2))
    s.qmp.click()
    time.sleep(0.8)
    s.qmp.tap("up", pause=0.6)
    image = s.shot("keyboard-up")
    expect_text(image, desktop_cell_box(0, 1), "Files", SELECT_TEXT, SELECT,
                "Up moves the selection")
    s.qmp.tap("f2", pause=0.6)
    for _ in range(5):
        s.qmp.tap("backspace", pause=0.1)
    s.qmp.type_text("browse")
    s.qmp.tap("ret", pause=1.0)
    image = s.shot("renamed")
    expect_text(image, desktop_cell_box(0, 1), "browse", SELECT_TEXT, SELECT,
                "F2 renames the icon")

    # Drag it two columns to the right.
    s.qmp.move_to(*desktop_cell_icon(0, 1))
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
    time.sleep(0.3)
    target = desktop_cell_icon(2, 1)
    s.qmp.move_to(target[0], target[1])
    time.sleep(0.5)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
    time.sleep(1.0)
    s.qmp.move_to(600, 500)
    time.sleep(0.5)
    image = s.shot("dragged")
    expect_text(image, desktop_cell_box(2, 1), "browse", SELECT_TEXT, SELECT,
                "dragging moves the icon to the cell it is dropped on")

    # The icon's menu: Delete asks first; Enter answers Yes.
    s.qmp.move_to(*desktop_cell_icon(2, 1))
    s.qmp.click("right")
    time.sleep(1.0)
    image = s.shot("icon-menu")
    expect_text(image, (160, 80, 460, 300), "Delete", TEXT, FACE, "the icon's menu lists Delete")
    s.qmp.tap("up", pause=0.4)
    s.qmp.tap("ret", pause=1.5)
    image = s.shot("delete-question")
    expect_text(image, (400, 250, 900, 550), "Delete 'browse'?", TEXT, FACE,
                "Delete asks before deleting")
    s.qmp.tap("ret", pause=3.0)
    image = s.shot("deleted")
    if find_text(image, (0, 0, 400, 300), "browse", SELECT_TEXT, SELECT)[0] or \
            find_text(image, (0, 0, 400, 300), "browse", WHITE, FACE, solid_only=True)[0]:
        raise Failure("the icon is still there after deleting it")

    # The background's menu makes a folder and starts its name being edited.
    s.qmp.move_to(600, 500)
    s.qmp.click("right")
    time.sleep(1.0)
    s.qmp.tap("down", pause=0.3)
    s.qmp.tap("down", pause=0.3)
    s.qmp.tap("down", pause=0.3)
    image = s.shot("menu-new-folder")
    expect_text(image, (600, 500, 900, 700), "New Folder", SELECT_TEXT, SELECT,
                "the background's menu offers New Folder")
    s.qmp.tap("ret", pause=2.0)
    s.qmp.tap("ret", pause=1.5)
    image = s.shot("new-folder")
    found = False
    for column in range(3):
        for row in range(4):
            if find_text(image, desktop_cell_box(column, row), "New Folder", SELECT_TEXT, SELECT)[0]:
                found = True
    if not found:
        raise Failure("New Folder made no icon")


def scenario_desktoppaste(s):
    """Cut, Copy and Paste on the desktop (docs/desktop/DESKTOP_ICONS.md).

    Ctrl+C on a shortcut and Ctrl+V on the background make "Copy of" it, as
    Files names a copy. Cut fades the copy's icon; Paste on a folder's icon
    (a new folder renamed "moved") moves it in, which Files then lists there. Files' Copy pastes on the
    desktop too, the same formats both ways. A big folder pasted shows the
    progress dialog, and Esc cancels it.

    The screen is read to find where to click, and for what only shows there
    (the faded icon, the menus, the dialog). Whether each paste happened is
    asked of the system: the desktop's own log line for each transfer, and
    the folders listed at the end.
    """
    WHITE = (255, 255, 255)
    desktop = (0, 0, 460, 740)
    background = (600, 500)
    folder_path = "/users/user/Desktop"

    def transfer(verb, source, target, since, label):
        return s.wait_serial(r"^desktop: %s '%s' as '%s'\r?$" % (verb, source, target), since, label)

    def find_label(image, text):
        for fg, bg in ((WHITE, FACE), (SELECT_TEXT, SELECT)):
            origin = find_text(image, desktop, text, fg, bg, solid_only=True)[0]
            if origin is not None:
                return origin
        return None

    def expect_label(name, text, label):
        deadline = time.time() + 20
        while True:
            image = s.shot(name)
            origin = find_label(image, text)
            if origin is not None:
                return image, origin
            if time.time() >= deadline:
                raise Failure(label)
            time.sleep(1.0)

    def menu_item(image, text, label):
        origin = find_text(image, (0, 0, 1280, 770), text, TEXT, FACE)[0]
        if origin is None:
            raise Failure(label)
        s.qmp.move_to(origin[0] + 6, origin[1] + 4)
        s.qmp.click()
        time.sleep(1.5)

    # Copy the Notepad shortcut and paste it on the background.
    s.qmp.move_to(*desktop_cell_icon(0, 2))
    s.qmp.click()
    time.sleep(0.6)
    s.qmp.chord("ctrl", "c")
    s.qmp.move_to(*background)
    s.qmp.click()
    time.sleep(0.6)
    mark = s.serial_mark()
    s.qmp.chord("ctrl", "v")
    copied = transfer("copied", "([^']+)", "(Copy of \\1)", mark, "Ctrl+V on the background made no 'Copy of' it")
    copy_name = copied.group(2)
    print("  pasted: " + copy_name)
    image, copy_label = expect_label("pasted", "Copy of", "no 'Copy of' icon to cut after Ctrl+V")

    # A folder to move it into, from the background's menu: Paste is on it now.
    s.qmp.move_to(*background)
    s.qmp.click("right")
    time.sleep(1.0)
    image = s.shot("menu-paste")
    expect_text(image, (600, 500, 900, 720), "Paste", TEXT, FACE,
                "the background's menu offers Paste while a file is on the clipboard")
    menu_item(image, "New Folder", "the background's menu has no New Folder")
    for _ in range(len("New Folder")):
        s.qmp.tap("backspace", pause=0.08)
    s.qmp.type_text("moved")
    s.qmp.tap("ret", pause=1.5)
    image, folder_label = expect_label("folder", "moved", "no icon named 'moved' to paste on")

    # Cut the copy: its icon fades.
    icon = (copy_label[0] + 6, copy_label[1] - 22)
    s.qmp.move_to(copy_label[0] + 6, copy_label[1] + 4)
    s.qmp.click()
    time.sleep(0.6)
    s.qmp.move_to(*background)
    time.sleep(0.4)
    before = s.shot("before-cut")
    s.qmp.chord("ctrl", "x")
    time.sleep(1.0)
    after = s.shot("cut")
    box = (icon[0] - 24, icon[1] - 20, icon[0] + 40, icon[1] + 20)
    if before.crop(box).tobytes() == after.crop(box).tobytes():
        raise Failure("Cut left the icon as it was; it should fade")

    # Paste on the folder's icon moves it in.
    s.qmp.move_to(folder_label[0] + 6, folder_label[1] + 4)
    s.qmp.click("right")
    time.sleep(1.0)
    image = s.shot("folder-menu")
    mark = s.serial_mark()
    menu_item(image, "Paste", "the folder's menu has no Paste")
    transfer("moved", re.escape(copy_name), re.escape(copy_name), mark, "Paste on the folder did not move the cut icon")
    s.shot("moved")

    # Files lists it in the folder; its Copy pastes back on the desktop.
    s.run("filesapp /users/user/Desktop/moved")
    image = s.shot("files-folder")
    # The icon view wraps the name: "Copy of" is its first line.
    row = find_text(image, (0, 0, 1280, 770), "Copy of", TEXT, FIELD)[0]
    if row is None:
        raise Failure("no 'Copy of' entry to copy in Files")
    s.qmp.move_to(row[0] + 10, row[1] + 6)
    s.qmp.click()
    time.sleep(0.6)
    s.qmp.chord("ctrl", "c")
    time.sleep(0.6)
    s.qmp.chord("alt", "f4")
    time.sleep(2.0)
    s.qmp.move_to(*background)
    s.qmp.click()
    time.sleep(0.6)
    mark = s.serial_mark()
    s.qmp.chord("ctrl", "v")
    # The same name back: the move left the Desktop without it. A copy left
    # behind would have made this one "Copy of Copy of".
    transfer("copied", re.escape(copy_name), re.escape(copy_name), mark,
             "Files' Copy did not paste on the desktop under its own name")
    s.shot("from-files")

    # A big folder: the progress dialog shows, and Esc cancels it.
    s.run("filesapp /")
    image = s.shot("files-root")
    # Right of the desktop's icons: a short word also matches their pixels.
    row = find_text(image, (200, 0, 1280, 770), "bin", TEXT, FIELD)[0]
    if row is None:
        raise Failure("Files does not list /bin")
    # The click on the icon also gives Files the keyboard, whichever window
    # had it when the Command Prompt closed; it must show selected.
    s.qmp.move_to(row[0] + 6, row[1] + 6)
    s.qmp.click()
    time.sleep(1.0)
    image = s.shot("files-bin")
    expect_text(image, (row[0] - 30, row[1] - 6, row[0] + 60, row[1] + 20), "bin", SELECT_TEXT, SELECT,
                "a click selects /bin in Files")
    s.qmp.chord("ctrl", "c")
    time.sleep(0.6)
    s.qmp.chord("alt", "f4")
    time.sleep(2.0)
    # Right of where Files was, in case it is still there.
    s.qmp.move_to(1100, 450)
    s.qmp.click()
    time.sleep(0.6)
    mark = s.serial_mark()
    s.qmp.chord("ctrl", "v")
    time.sleep(2.0)
    image = s.shot("progress")
    expect_text(image, (300, 200, 980, 600), "Copying...", SELECT_TEXT, SELECT,
                "a long paste shows the progress dialog")
    expect_text(image, (300, 200, 980, 600), "Cancel", TEXT, FACE, "the progress dialog has Cancel")
    s.qmp.tap("esc", pause=2.0)
    s.wait_serial(r"^desktop: the copy of 'bin' was cancelled\r?$", mark, "Esc did not cancel the copy of /bin")
    image = s.shot("cancelled")
    if find_text(image, (300, 200, 980, 600), "Copying...", SELECT_TEXT, SELECT)[0] is not None:
        raise Failure("the progress dialog stayed after Esc")

    lists = s.ls(folder_path, folder_path + "/moved")
    desktop_names, moved_names = lists[folder_path], lists[folder_path + "/moved"]
    if not desktop_names:
        raise Failure("the Desktop folder listed empty")
    print("  Desktop: %s; moved: %s" % (sorted(desktop_names), sorted(moved_names)))
    if "moved" not in desktop_names:
        raise Failure("New Folder made no folder named 'moved' on the Desktop")
    if moved_names != {copy_name}:
        raise Failure("the folder 'moved' should hold %r, holds %s" % (copy_name, sorted(moved_names)))
    if sorted(name for name in desktop_names if name.startswith("Copy")) != [copy_name]:
        raise Failure("the Desktop should hold %r once" % copy_name)

    # Cancelling keeps what was already copied: a part of /bin, which no
    # longer grows.
    text = s.query("cd %s; echo P1; ls bin; sleep 5; echo P2; ls bin; echo B; ls /bin" % folder_path)
    lists, current = {}, None
    for line in text.split("\n"):
        if line in ("P1", "P2", "B"):
            current = lists.setdefault(line, set())
        elif current is not None:
            current.add(line)
    partial1, partial2, bin_names = lists.get("P1", set()), lists.get("P2", set()), lists.get("B", set())
    if not bin_names or not partial1 < bin_names:
        raise Failure("the cancelled copy of /bin is not a part of it: %d of %d entries"
                      % (len(partial1), len(bin_names)))
    if partial2 != partial1:
        raise Failure("the copy of /bin kept going after Esc: %d entries, then %d"
                      % (len(partial1), len(partial2)))
    print("  cancel: %d of %d entries of /bin copied, unchanged 5 s later" % (len(partial1), len(bin_names)))


def scenario_desktopdrag(s):
    """Drag and drop on the desktop (docs/desktop/DRAG_AND_DROP.md).

    An icon dropped on a folder's icon moves into it, which Files then
    lists; Files' entry dragged onto the background is copied to the cell it
    was let go on; a document dropped on a program's shortcut opens in it.

    The screen is read to find where to drag from and to. Whether each drop
    did its work is asked of the system: the desktop's log line for each
    transfer, the cells it saves (desktopicons.ini), the folder, and the
    windows (tasklist).
    """
    WHITE = (255, 255, 255)
    desktop = (0, 0, 460, 740)
    background = (600, 500)

    def find_label(image, text, box=desktop):
        for fg, bg in ((WHITE, FACE), (SELECT_TEXT, SELECT)):
            origin = find_text(image, box, text, fg, bg, solid_only=True)[0]
            if origin is not None:
                return origin
        return None

    def drag(start, end):
        s.qmp.move_to(*start)
        time.sleep(0.3)
        s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
        time.sleep(0.5)
        s.qmp._rel_step(12, 0)
        time.sleep(0.8)
        s.qmp.move_to(*end)
        time.sleep(0.6)
        s.qmp.move_to(end[0] + 2, end[1] + 2)
        time.sleep(0.8)
        s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
        time.sleep(2.0)

    def new_item(entry, name):
        s.qmp.move_to(*background)
        s.qmp.click("right")
        time.sleep(1.0)
        image = s.shot("menu-" + name)
        origin = find_text(image, (0, 0, 1280, 770), entry, TEXT, FACE)[0]
        if origin is None:
            raise Failure("the background's menu has no " + entry)
        # Over the item first, then the click, as a hand does.
        s.qmp.move_to(origin[0] + 6, origin[1] + 4)
        time.sleep(0.5)
        s.qmp.click()
        time.sleep(1.5)
        for _ in range(len(entry) + 4):
            s.qmp.tap("backspace", pause=0.08)
        s.qmp.type_text(name)
        s.qmp.tap("ret", pause=1.5)
        # Making the item syncs the volume, which can hold the desktop for
        # some seconds; the keys wait in its queue meanwhile.
        deadline = time.time() + 20
        while True:
            image = s.shot(name)
            origin = find_label(image, name)
            if origin is not None:
                return (origin[0] + 8, origin[1] - 20)
            if time.time() >= deadline:
                raise Failure("%s made no icon named %r" % (entry, name))
            time.sleep(1.0)

    # The Notepad shortcut dropped on a folder's icon moves in. A click on
    # the background first gives the desktop the keyboard for the rename.
    s.qmp.move_to(*background)
    s.qmp.click()
    time.sleep(1.0)
    folder = new_item("New Folder", "dropin")
    mark = s.serial_mark()
    drag(desktop_cell_icon(0, 2), folder)
    moved = s.wait_serial(r"^desktop: moved '(Notepad[^']*)' as '\1'\r?$", mark,
                          "the Notepad shortcut dropped on the folder did not move into it")
    shortcut = moved.group(1)
    print("  into the folder: " + shortcut)
    s.shot("into-folder")

    # Files lists it there; dragged onto the background, it is copied to
    # the cell it was let go on.
    s.run("filesapp /users/user/Desktop/dropin")
    image = s.shot("files-dropin")
    # The Details view: the name on one line, found by its text.
    image = files_choose_view(s, image, "Details")
    row = find_text(image, (200, 0, 1280, 770), "Notepad", TEXT, FIELD)[0]
    if row is None:
        raise Failure("Files does not list the shortcut dropped in the folder")
    # Left of Files' window: a drop on Files itself is not the desktop's.
    target = desktop_cell_icon(2, 8)
    mark = s.serial_mark()
    drag((row[0] + 10, row[1] + 6), target)
    s.wait_serial(r"^desktop: copied '%s' as '%s'\r?$" % (re.escape(shortcut), re.escape(shortcut)), mark,
                  "Files' entry dropped on the background was not copied to the Desktop")
    s.qmp.chord("alt", "f4")
    time.sleep(3.0)
    s.qmp.move_to(*background)
    time.sleep(0.5)
    s.shot("from-files")

    # A document dropped on the program's shortcut opens in it.
    document = new_item("New Text Document", "dropnote")
    s.shot("before-open")
    drag(document, desktop_cell_icon(2, 8))
    time.sleep(6.0)
    image = s.shot("opened")
    # Which file Notepad has shows only in its status bar: its title is just
    # "Notepad", so tasklist (below) proves the window, the screen the file.
    expect_text(image, (300, 100, 1280, 770), "/users/user/Desktop/dropnote", TEXT, FACE,
                "Notepad opened the dropped document")

    text = s.query("cd /users/user; echo I; cat Settings/desktopicons.ini; echo D; ls Desktop/dropin; "
                   "echo T; tasklist")
    sections, current = {}, None
    for line in text.split("\n"):
        if line in ("I", "D", "T"):
            current = sections.setdefault(line, [])
        elif current is not None:
            current.append(line)
    cells = dict(line.split("=", 1) for line in sections.get("I", []) if "=" in line)
    print("  cells: %s" % cells)
    if sections.get("D") != [shortcut]:
        raise Failure("the folder 'dropin' should hold %r, holds %s" % (shortcut, sections.get("D")))
    if cells.get(shortcut) != "2,8":
        raise Failure("Files' entry dropped on cell 2,8 was placed at %s" % cells.get(shortcut))
    if not any(line.split()[-1:] == ["Notepad"] for line in sections.get("T", [])[1:]):
        raise Failure("the document dropped on Notepad's shortcut opened no Notepad window: %s"
                      % sections.get("T"))


def scenario_filesdrop(s):
    """Files as a drop target (docs/desktop/FILES.md, "Dragging"), for the eye.

    The desktop's Notepad shortcut dropped on Files' list moves into the
    folder shown, the profile ("into-profile": gone from the desktop, listed
    in Files); Files' entry dropped on the Desktop folder's row moves back
    ("into-desktop": on the desktop again, gone from the list). The text is
    only searched to know where to drag from; nothing here asserts the moves.
    """
    def drag(start, end):
        s.qmp.move_to(*start)
        time.sleep(0.3)
        s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
        time.sleep(0.5)
        s.qmp._rel_step(12, 0)
        time.sleep(0.8)
        s.qmp.move_to(*end)
        time.sleep(0.6)
        s.qmp.move_to(end[0] + 2, end[1] + 2)
        # Files answers each move; under TCG it can take a moment, and an
        # answer after the release loses the drop.
        time.sleep(2.0)
        s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
        time.sleep(5.0)

    s.open_files_profile()
    files_choose_view(s, s.shot("files"), "Details")
    # The shortcut onto the empty part of the list: into the profile.
    drag(desktop_cell_icon(0, 2), (640, 560))
    s.qmp.move_to(1100, 450)
    time.sleep(1.0)
    s.shot("into-profile")

    # The entry onto the Desktop folder's row: back onto the desktop. A click
    # on Files' caption makes it active; Home selects "..", which leaves the
    # entry's name on the white field.
    s.qmp.move_to(640, 177)
    s.qmp.click()
    time.sleep(1.0)
    s.qmp.tap("home", pause=0.8)
    image = s.shot("files-active")
    box = (300, 290, 980, 600)
    entry = find_text(image, box, "Notepad.sxlnk", TEXT, FIELD)[0]
    folder = find_text(image, box, "Desktop", TEXT, FIELD)[0]
    if entry is None or folder is None:
        raise Failure("Files does not show the moved shortcut and the Desktop folder to drag between")
    drag((entry[0] + 10, entry[1] + 6), (folder[0] + 10, folder[1] + 6))
    s.qmp.move_to(1100, 450)
    time.sleep(1.0)
    s.shot("into-desktop")


def scenario_taskbar(s):
    """Taskbar: real clicks, with pixel VERIFICATION.

    The buttons keep a stable order by slot, so 0 is Calculator (opened
    first) and 1 is Notepad, both through the console, which has closed by
    the time either is captured. The strip is at the bottom,
    window buttons are 160 wide from x=68 (after the 64-wide Start button) and
    the layout indicator sits at the far right.

    Taking screenshots for someone to look at is not enough: the four bugs this
    taskbar had -- two with fds, two with input -- passed every headless
    harness. What is asserted is each button's BEVEL, which encodes which window
    is active, so every check proves the whole chain: click, request to the WM,
    state change, list republication and repaint.
    """
    s.open_calc()
    image = s.shot("calc-only")
    expect_taskbar_present(image, "Calculator only")
    expect_button(image, 0, True, "Calculator only")

    s.open_notepad()
    image = s.shot("dos-ventanas")
    expect_taskbar_present(image, "con dos ventanas")
    # El bloc de notas se acaba de abrir y tiene el foco.
    expect_button(image, 0, False, "con dos ventanas")
    expect_button(image, 1, True, "con dos ventanas")

    # The label of the inactive button is written in these letters, black on
    # the button's plain face. The active one is not checked: it is bold over
    # the dither, and find_text models a single background colour.
    #
    # The window's title is NOT asserted, although it is in the same shot. It
    # sits on a 24-band gradient with an accent blended more on the left than
    # on the right, and predicting it from here means copying the arithmetic of
    # windowd_render.c. Asserting only the glyph pixels with full coverage,
    # which do not depend on the background, leaves too few to notice even a
    # change of font. That is pending work, not coverage that seems to exist.
    bx, by, bw, bh = button_rect(image, 0)
    expect_text(
        image, (bx, by, bx + bw, by + bh), "Calculator", TEXT, FACE,
        "the taskbar label",
    )


    # A click on Calculator's button activates it.
    x, y, w, h = button_rect(image, 0)
    s.qmp.move_to(x + w // 2, y + h // 2)
    s.shot("cursor-sobre-boton")
    s.qmp.click()
    time.sleep(2.0)
    image = s.shot("activado")
    expect_button(image, 0, True, "despues de activar")
    expect_button(image, 1, False, "despues de activar")

    # El mismo boton otra vez -- que sigue en el mismo lugar porque el orden es
    # estable -- ahora minimiza: la ventana se va y el boton se levanta.
    s.qmp.click()
    time.sleep(2.0)
    image = s.shot("minimizado")
    expect_button(image, 0, False, "despues de minimizar")
    expect_taskbar_present(image, "despues de minimizar")

    # A right click on a task button opens its window's menu above the bar,
    # as Windows XP's: Restore, Minimize, Maximize and Close, enabled by the
    # window's state. Calculator is minimized, so Restore is live and
    # Minimize greyed; Restore brings it back active.
    task_menu_restore(s, 0, "Calculator minimized", restore=True, minimize=False)
    image = s.shot("task-menu-restored")
    expect_button(image, 0, True, "Restore from the button's menu")

    # Notepad is neither minimized nor maximized: Restore is greyed.
    # Maximize from the menu maximizes it, which turns Restore live and
    # greys Maximize; Close then asks it to close, and its button goes.
    choose_task_menu_item(s, 1, "Maximize", {"Restore": SHADOW, "Maximize": TEXT, "Close": TEXT},
                          "Notepad on screen")
    image = s.shot("task-menu-maximized")
    expect_button(image, 1, True, "Maximize from the button's menu")
    choose_task_menu_item(s, 1, "Close", {"Restore": TEXT, "Maximize": SHADOW, "Minimize": TEXT},
                          "Notepad maximized")
    time.sleep(3.0)
    image = s.shot("task-menu-closed")
    x1, y1, w1, h1 = button_rect(image, 1)
    expect_pixel(image, x1 + 1, y1 + h1 // 2, FACE, "Close from the button's menu: Notepad's button is gone")


    # With an application open, a right click on blank taskbar space must
    # give the menu the keyboard. Escape dismisses it without launching.
    s.qmp.move_to(1000, 786)
    s.qmp.click("right")
    image = s.shot("taskbar-context-menu")
    expect_text(image, (950, 730, 1280, 772), "Task Manager...", TEXT, FACE,
                "the taskbar context menu offers Task Manager")
    s.qmp.tap("esc", pause=1.0)
    image = s.shot("taskbar-context-dismissed")
    if find_text(image, (950, 730, 1280, 772), "Task Manager...", TEXT, FACE)[0] is not None:
        raise Failure("Escape did not dismiss the taskbar context menu")

    # Open it again and choose the row with the mouse, through to a real
    # Task Manager window with its Applications tab.
    s.qmp.click("right")
    s.qmp.move_to(1040, 758)
    s.qmp.click()
    time.sleep(12.0)
    image = s.shot("taskbar-task-manager")
    expect_text(image, (0, 0, image.size[0], 730), "Applications", TEXT, FACE,
                "the taskbar menu launches Task Manager")


def open_task_menu(s, index, label):
    """Right-clicks task button `index` and returns the shot with its menu
    and the box the menu can be in: above the bar, from the pointer on."""
    probe = s.shot("task-menu-probe")
    x, y, w, h = button_rect(probe, index)
    s.qmp.move_to(x + w // 2, y + h // 2)
    s.qmp.click("right")
    time.sleep(1.5)
    image = s.shot("task-menu-%d" % index)
    width, height = image.size
    box = (x + w // 2, max(0, height - TASKBAR_HEIGHT - 200), min(width, x + w // 2 + 240), height - TASKBAR_HEIGHT)
    if find_text(image, box, "Close", TEXT, FACE)[0] is None:
        raise Failure("%s: a right click on the button opened no menu with Close" % label)
    return image, box


def choose_task_menu_item(s, index, item, states, label):
    """Opens task button `index`'s menu, checks each item's colour in
    `states` (TEXT enabled, SHADOW greyed) and clicks `item`."""
    image, box = open_task_menu(s, index, label)
    for name, colour in states.items():
        expect_text(image, box, name, colour, FACE, "%s: %s is %s" % (
            label, name, "enabled" if colour == TEXT else "greyed"))
    origin = find_text(image, box, item, TEXT, FACE)[0]
    if origin is None:
        raise Failure("%s: no enabled %s in the button's menu" % (label, item))
    s.qmp.move_to(origin[0] + 8, origin[1] + 6)
    time.sleep(0.4)
    s.qmp.click()
    time.sleep(2.5)


def task_menu_restore(s, index, label, restore, minimize):
    choose_task_menu_item(s, index, "Restore", {
        "Restore": TEXT if restore else SHADOW,
        "Minimize": TEXT if minimize else SHADOW,
        "Close": TEXT}, label)


def wait_menu_open(s, stem="menu-abierto"):
    """Polling hasta ver cara en el contenido del menu (ver scenario_startmenu).

    El punto esta a la derecha de la franja lateral y sobre la primera
    cabecera, antes de su texto: el menu lo pinta FACE siempre.
    """
    image = None
    for _ in range(15):
        time.sleep(2.0)
        image = s.shot(stem)
        mx, my, mw, mh = startmenu_rect(image)
        if image.getpixel((mx + 2 + STARTMENU_STRIP_WIDTH + 2, my + 4)) == FACE:
            break
    return image


def check_submenu_arrows(s, opened):
    """The arrow strips of a cascade taller than the work area.

    Such a cascade fills the work area from y 0, and its strips are its first
    and last 12px inside the 2px frame. Freshly opened, the list is at the
    top: the up arrow is etched grey and the down arrow black. Resting the
    pointer on the down strip scrolls on its own (no further pointer events
    arrive) until the end, where the two swap. A cascade that fits has no
    strips, and then there is nothing to check.
    """
    width, height = opened.size
    work = height - TASKBAR_HEIGHT
    up_y = 2 + 7
    down_y = work - 2 - SUBMENU_SCROLL_STRIP_HEIGHT + 4
    row = [opened.getpixel((x, down_y)) for x in range(SUBMENU_X + 4, min(width, SUBMENU_X + SUBMENU_MAX_WIDTH))]
    live = [index for index, pixel in enumerate(row) if pixel == TEXT]
    # A cascade that reaches y 0 shows its up strip, in face grey, inside the
    # frame. Comparing with the desktop beside it instead fails on a gradient
    # wallpaper, whose neighbouring pixels differ.
    if opened.getpixel((SUBMENU_X + 4, 4)) != FACE or not live:
        print("startmenu: the Programs cascade fits, no arrow strips to check")
        return
    # The arrow's 7px base row; its middle is the arrow's centre.
    centre_x = SUBMENU_X + 4 + live[0] + 3
    expect_pixel(opened, centre_x, up_y, SHADOW, "cascade just opened: the up arrow is greyed")
    # On the strip's left end, so the cursor does not cover the arrow.
    s.qmp.move_to(SUBMENU_X + 8, down_y + 2)
    image = None
    for _ in range(10):
        time.sleep(1.0)
        image = s.shot("submenu-down-arrow")
        if image.getpixel((centre_x, down_y)) == SHADOW:
            break
    expect_pixel(image, centre_x, down_y, SHADOW, "rested on the down arrow: the list reached its end")
    expect_pixel(image, centre_x, up_y, TEXT, "rested on the down arrow: the up arrow is live")


# The Shut Down dialog (desktop_shutdown.c): centred over the work area.
SHUTDOWN_WIDTH = 346
SHUTDOWN_HEIGHT = 160


def shutdown_dialog_origin(image):
    width, height = image.size
    return (width - SHUTDOWN_WIDTH) // 2, (height - TASKBAR_HEIGHT - SHUTDOWN_HEIGHT) // 2


def expect_shutdown_option(image, dx, dy, chosen, label):
    # Each radio sits 64px in, its 12px circle centred on an 18px row every
    # 22px from y 58; the chosen one has the black dot, the other a white field.
    for option in (0, 1):
        point = (dx + 64 + 5, dy + 58 + option * 22 + 3 + 5)
        expect_pixel(image, point[0], point[1], TEXT if option == chosen else FIELD,
                     "%s (option %d)" % (label, option))


def expect_shutdown_dialog_closed(image, before, dx, dy, label):
    # What lies under the dialog is not a fixed colour: compare with the shot
    # taken before it opened.
    point = (dx + SHUTDOWN_WIDTH // 2, dy + 10)
    expect_pixel(image, point[0], point[1], before.getpixel(point), label)



def scenario_screen_capture(s):
    """Drive all entry points and inspect the BMPs saved by the guest."""
    left_colour = (211, 28, 102)
    right_colour = (20, 169, 198)

    def snip():
        s.qmp.key("meta_l", True)
        s.qmp.key("shift", True)
        s.qmp.tap("s")
        s.qmp.key("shift", False)
        s.qmp.key("meta_l", False)

    def button(down):
        s.qmp.cmd("input-send-event", events=[
            {"type": "btn", "data": {"down": down, "button": "left"}}])

    def select(first, last, shot):
        s.qmp.move_to(*first)
        button(True)
        time.sleep(0.3)
        s.qmp.move_to(*last)
        s.shot(shot)
        button(False)

    def choose_file(name, shot):
        wait_for_text(s, shot, "Save in:", "capture Save As dialog", 25)
        s.qmp.chord("ctrl", "a")
        s.qmp.type_line(name)
        s.qmp.tap("ret", pause=1)

    def probe(name, samples):
        args = " ".join("%d %d" % point for point in samples)
        mark = s.serial_mark()
        s.open_console()
        s.qmp.type_line(f"capturetest --probe /users/user/{name}.bmp {args} >/dev/serial; exit")
        s.qmp.tap("ret")
        result = s.wait_serial(
            r"^(?:BMP (\d+) (\d+)((?: [0-9a-f]{6})*)|Cannot open BMP .*?)\r?$",
            mark, f"{name}.bmp is missing or invalid", timeout=45)
        time.sleep(1)
        if result[1] is None:
            raise Failure(result[0])
        return (int(result[1]), int(result[2])), result[3].split()

    s.run("capturetest", wait=4)
    image = s.shot("capture-pattern")
    from PIL import Image, ImageChops

    def colour_box(colour):
        diff = ImageChops.difference(image, Image.new("RGB", image.size, colour))
        bands = diff.split()
        mask = ImageChops.lighter(ImageChops.lighter(bands[0], bands[1]), bands[2])
        box = mask.point(lambda value: 255 if value == 0 else 0).getbbox()
        if box is None:
            raise Failure("capture test pattern did not draw")
        return box

    red = colour_box(left_colour)
    blue = colour_box(right_colour)
    y = (red[1] + red[3]) // 2
    x = red[2]
    first, last = (x - 23, y - 14), (x + 25, y + 18)

    # Esc returns input to the focused app, even with a drag held.
    snip()
    s.qmp.move_to(*first)
    button(True)
    s.qmp.tap("esc")
    button(False)
    mark = s.serial_mark()
    s.qmp.tap("x")
    s.wait_serial(r"capturetest: focused", mark, "Esc did not return focus to the application")

    mark = s.serial_mark()
    s.run("capturetest --consent", wait=0)
    snip()
    s.wait_serial(r"windowd: consent prompt shown", mark, "elevation prompt did not open")
    s.qmp.tap("print")
    snip()
    time.sleep(0.7)
    s.qmp.tap("n")
    s.wait_serial(r"capturetest: consent declined", mark, "the captured keys interfered with consent")
    mark = s.serial_mark()
    s.qmp.move_to(*first)
    s.qmp.click()
    s.qmp.tap("x")
    s.wait_serial(r"capturetest: focused", mark, "consent did not dismiss the capture selector")

    # Hold Print Screen through the dialog. The saved file is full size and
    # the point under the mouse still has the original color.
    pointer = (red[0] + 50, y)
    s.qmp.move_to(*pointer)
    s.qmp.key("print", True)
    choose_file("/capture-denied.bmp", "capture-save-as")
    failed, _ = wait_for_text(s, "capture-save-failed", "Save failed", "denied write leaves the capture open", 20)
    retry = find_text(failed, (0, 0, *failed.size), "Save As...", TEXT, FACE)[0]
    if retry is None:
        raise Failure("capture offered no way to retry the save")
    s.qmp.move_to(retry[0] + 12, retry[1] + 4)
    s.qmp.click()
    choose_file("/users/user/full.bmp", "capture-save-retry")
    s.qmp.key("print", False)
    expected = ["d31c66", "14a9c6"]
    actual = probe("full", [pointer, (blue[0] + 30, y)])
    if actual != (image.size, expected):
        raise Failure(f"full capture differs from the pattern: {actual}")

    # A reverse drag must save the same pixels in top-down order.
    snip()
    select(last, first, "capture-region")
    choose_file("region.bmp", "capture-region-save")
    dimensions, colours = probe("region", [(4, 4), (41, 4)])
    if any(abs(got - want) > int(s.qmp.abs_pointer) for got, want in zip(dimensions, (49, 33))) or colours != expected:
        raise Failure(f"unexpected rectangle: {dimensions} {colours}")

    # The Start menu and the selection outline must be absent from the file.
    x, y = start_button_center(image)
    s.qmp.move_to(x, y)
    s.qmp.click()
    menu = wait_menu_open(s, "capture-start-menu")
    mx, my, mw, mh = startmenu_rect(menu)
    if find_text(menu, (mx, my, mx + mw, my + mh), "Screen Capture", TEXT, FACE)[0] is not None:
        raise Failure("Screen Capture still appears in Start's top-level menu")
    s.qmp.move_to(*startmenu_entry_point(menu, STARTMENU_SETTINGS))
    s.qmp.click()
    deadline = time.monotonic() + 15
    while True:
        settings = s.shot("capture-settings-menu")
        label = find_in_submenu(settings, "Screen Capture")
        if label is not None:
            break
        if time.monotonic() >= deadline:
            raise Failure("Settings did not list Screen Capture")
        time.sleep(0.5)
    icon = settings.crop((label[0] - 23, label[1] - 5, label[0] - 4, label[1] + 15))
    if (0x21, 0x78, 0x9b) not in {colour for _, colour in icon.getcolors()}:
        raise Failure("Screen Capture is missing its blue display icon")
    x, y = label[0] + 15, label[1] + 4
    s.qmp.move_to(x, y)
    s.qmp.click()
    select((x - 14, y - 9), (x + 14, y + 9), "capture-from-menu")
    choose_file("menu.bmp", "capture-menu-save")
    dimensions, colours = probe("menu", [(9, 9)])
    background = "%02x%02x%02x" % image.getpixel((x - 5, y))
    if any(abs(got - want) > int(s.qmp.abs_pointer) for got, want in zip(dimensions, (29, 19))) or colours != [background]:
        raise Failure(f"menu capture kept desktop chrome or lost its bounds: {dimensions} {colours}")

    # The application can request composited fullscreen. Capture the live
    # resolution first, then save in a regular desktop dialog.
    s.qmp.move_to(red[0] + 50, (red[1] + red[3]) // 2)
    s.qmp.click()
    s.qmp.tap("f", pause=2)
    fullscreen = s.shot("capture-fullscreen-pattern")
    w, h = fullscreen.size
    if fullscreen.getpixel((w // 4, h // 2)) != left_colour or fullscreen.getpixel((w * 3 // 4, h // 2)) != right_colour:
        raise Failure("test pattern did not enter composited fullscreen")
    s.qmp.tap("print")
    choose_file("fullscreen.bmp", "capture-fullscreen-save")
    actual = probe("fullscreen", [(w // 4, h // 2), (w * 3 // 4, h // 2)])
    if actual != (fullscreen.size, expected):
        raise Failure(f"fullscreen mode was lost before capture: {actual}")


def scenario_startmenu(s):
    """Menu Inicio recortado: boton Start, lista plana y toggle.

    Se abre con click en Start, se verifica un pixel de cara del marco (el
    menu pinta FACE en todo su rect) y se cierra con otro click en Start.
    Sin aserciones de contenido todavia: el catalogo depende de lo instalado
    (Doom, FFmpeg) y las filas no caen en coordenadas fijas -- igual que
    gears, hoy esto es para MIRAR.
    """
    s.shot("sin-menu")
    # El tamano del display sale de una captura cualquiera; el boton Start
    # esta abajo a la izquierda por construccion (taskbar.c).
    probe = s.shot("medida")
    x, y = start_button_center(probe)
    s.qmp.move_to(x, y)
    s.qmp.click()
    # El menu escanea el catalogo antes del primer frame (igual que progman
    # al arrancar); bajo TCG eso tarda. Polling hasta ver su marco en cara,
    # en vez de un sleep fijo que seria lento siempre o corto a veces.
    image = wait_menu_open(s)
    mx, my, mw, mh = startmenu_rect(image)
    expect_pixel(image, mx + 2 + STARTMENU_STRIP_WIDTH + 2, my + 4, FACE, "menu abierto: contenido en cara")
    # A click on Programs opens its level-1 group cascade at once.
    s.qmp.move_to(*startmenu_entry_point(image, STARTMENU_PROGRAMS))
    s.qmp.click()
    time.sleep(STARTMENU_CASCADE_WAIT)
    programs = s.shot("menu-programs")
    acc = find_in_submenu(programs, "Accessories")
    if acc is None:
        raise Failure("the Programs cascade does not list Accessories")
    if find_in_submenu(programs, "Display Properties") is not None:
        raise Failure("the Programs cascade lists Settings items")
    check_submenu_arrows(s, programs)
    # Resting on Accessories opens its level-2 cascade after the hover delay.
    s.qmp.move_to(acc[0] + 12, acc[1] + 6)
    time.sleep(STARTMENU_CASCADE_WAIT)
    acc_open = s.shot("menu-programs-accessories")
    calc = find_in_submenu2(acc_open, "Calculator")
    if calc is None:
        raise Failure("resting on Accessories did not open its level-2 cascade with Calculator")
    # Resting on System swaps the level-2 cascade after the hover delay.
    system_group = find_in_submenu(acc_open, "System")
    if system_group is None:
        raise Failure("the Programs cascade does not list System")
    s.qmp.move_to(system_group[0] + 12, system_group[1] + 6)
    time.sleep(STARTMENU_CASCADE_WAIT)
    sys_open = s.shot("menu-programs-system")
    if find_in_submenu2(sys_open, "Task Manager") is None and find_in_submenu2(sys_open, "Program Manager") is None:
        raise Failure("resting on System did not open its level-2 cascade")
    if find_in_submenu2(sys_open, "Calculator") is not None:
        raise Failure("resting on System left Calculator in the level-2 cascade")
    # Click Accessories to switch back immediately, then launch Calculator.
    s.qmp.move_to(acc[0] + 12, acc[1] + 6)
    s.qmp.click()
    time.sleep(STARTMENU_CASCADE_WAIT)
    acc_again = s.shot("menu-programs-accessories-click")
    calc = find_in_submenu2(acc_again, "Calculator")
    if calc is None:
        raise Failure("clicking Accessories did not reopen its level-2 cascade with Calculator")
    s.qmp.move_to(calc[0] + 20, calc[1] + 6)
    s.qmp.click()
    time.sleep(3.0)
    launched = s.shot("menu-lanzo")
    mlx, mly, mlw, mlh = startmenu_rect(launched)
    if launched.getpixel((mlx + 2 + STARTMENU_STRIP_WIDTH + 2, mly + 4)) == FACE:
        raise Failure("the menu stayed open after clicking Calculator: the launch failed")
    # The app takes a while to present under TCG; this shot is for looking.
    time.sleep(9.0)
    s.shot("calc-desde-menu")
    # Reopening after a launch verifies the menu restarts cleanly.
    x, y = start_button_center(launched)
    s.qmp.move_to(x, y)
    s.qmp.click()
    reopened = wait_menu_open(s, "menu-reabierto")
    rx, ry, rw, rh = startmenu_rect(reopened)
    expect_pixel(reopened, rx + 2 + STARTMENU_STRIP_WIDTH + 2, ry + 4, FACE, "menu reopened: content in face")
    # Resting on Settings opens its cascade after the delay, with no click;
    # resting on Programs then swaps it back to the group list.
    s.qmp.move_to(*startmenu_entry_point(reopened, STARTMENU_SETTINGS))
    time.sleep(STARTMENU_CASCADE_WAIT)
    settings = s.shot("menu-settings")
    if find_in_submenu(settings, "Display Properties") is None:
        raise Failure("resting on Settings did not open its cascade with Display Properties")
    if find_in_submenu(settings, "Accessories") is not None:
        raise Failure("the Settings cascade lists Programs groups")
    s.qmp.move_to(*startmenu_entry_point(reopened, STARTMENU_PROGRAMS))
    time.sleep(STARTMENU_CASCADE_WAIT)
    swapped = s.shot("menu-settings-to-programs")
    if find_in_submenu(swapped, "Accessories") is None or find_in_submenu(swapped, "Display Properties") is not None:
        raise Failure("resting on Programs did not replace the Settings cascade")
    # Shut Down... and Restart... close the menu and open the Shut Down dialog,
    # centred, with that option chosen. S/R switch it, Esc and No dismiss it.
    # The real Yes powers off the VM and is not clicked.
    before_dialog = reopened
    dx, dy = shutdown_dialog_origin(reopened)
    s.qmp.move_to(*startmenu_footer_point(reopened, 0))
    s.qmp.click()
    time.sleep(1.5)
    dialog = s.shot("shutdown-dialog")
    expect_text(dialog, (dx + 56, dy + 28, dx + 300, dy + 54), "Are you sure you want to:", TEXT, FACE,
                "Shut Down opened the dialog", solid_only=True)
    expect_shutdown_option(dialog, dx, dy, 0, "Shut Down... chooses shutting down")
    s.qmp.tap("r")
    time.sleep(0.8)
    expect_shutdown_option(s.shot("shutdown-dialog-r"), dx, dy, 1, "R chooses restarting")
    s.qmp.tap("esc")
    time.sleep(1.5)
    expect_shutdown_dialog_closed(s.shot("shutdown-dialog-esc"), before_dialog, dx, dy, "Esc dismissed the dialog")
    # Restart... opens it with restarting chosen; No dismisses it.
    s.qmp.move_to(*start_button_center(reopened))
    s.qmp.click()
    menu_again = wait_menu_open(s, "menu-restart")
    s.qmp.move_to(*startmenu_footer_point(menu_again, 1))
    s.qmp.click()
    time.sleep(1.5)
    restart = s.shot("restart-dialog")
    expect_shutdown_option(restart, dx, dy, 1, "Restart... chooses restarting")
    s.qmp.move_to(dx + SHUTDOWN_WIDTH - 12 - 37, dy + SHUTDOWN_HEIGHT - 12 - 11)
    s.qmp.click()
    time.sleep(1.5)
    disarmed = s.shot("restart-dialog-no")
    expect_shutdown_dialog_closed(disarmed, before_dialog, dx, dy, "No dismissed the dialog")
    s.qmp.move_to(*start_button_center(disarmed))
    s.qmp.click()
    wait_menu_open(s, "menu-before-toggle")
    # Y el toggle lo vuelve a cerrar.
    s.qmp.move_to(*start_button_center(disarmed))
    s.qmp.click()
    time.sleep(2.0)
    closed = s.shot("menu-cerrado")
    # Ctrl+Esc is a hotkey the desktop registers: it opens the menu with the
    # keyboard, whichever window has the focus, and closes it again. Closed is
    # judged against the shot before opening, since what lies under the menu
    # (the calculator launched above, the wallpaper) is not a fixed colour.
    kx, ky, kw, kh = startmenu_rect(closed)
    probe = (kx + 2 + STARTMENU_STRIP_WIDTH + 2, ky + 4)
    s.qmp.chord("ctrl", "esc")
    by_key = wait_menu_open(s, "menu-ctrl-esc")
    expect_pixel(by_key, probe[0], probe[1], FACE, "Ctrl+Esc opened the menu")
    s.qmp.chord("ctrl", "esc")
    time.sleep(2.0)
    reclosed = s.shot("menu-ctrl-esc-cerrado")
    expect_pixel(reclosed, probe[0], probe[1], closed.getpixel(probe), "Ctrl+Esc again closed the menu")
    # Ctrl+Shift+Esc opens Task Manager (for looking: its window has no fixed
    # place to assert on).
    s.qmp.key("ctrl", True)
    s.qmp.key("shift", True)
    time.sleep(0.15)
    s.qmp.tap("esc")
    time.sleep(0.15)
    s.qmp.key("shift", False)
    s.qmp.key("ctrl", False)
    time.sleep(12.0)
    s.shot("taskmgr-ctrl-shift-esc")


def open_programs_cascade(s, stem):
    """Opens the Start menu, Programs (level 1), and Accessories (level 2);
    returns the shot, where Accessories is drawn, and where Calculator is."""
    x, y = start_button_center(s.shot(stem + "-probe"))
    s.qmp.move_to(x, y)
    s.qmp.click()
    image = wait_menu_open(s, stem + "-menu")
    s.qmp.move_to(*startmenu_entry_point(image, STARTMENU_PROGRAMS))
    s.qmp.click()
    time.sleep(STARTMENU_CASCADE_WAIT)
    programs = s.shot(stem + "-programs")
    acc = find_in_submenu(programs, "Accessories")
    if acc is None:
        raise Failure("%s: the Programs cascade does not list Accessories" % stem)
    s.qmp.move_to(acc[0] + 12, acc[1] + 6)
    s.qmp.click()
    time.sleep(STARTMENU_CASCADE_WAIT)
    acc_open = s.shot(stem + "-accessories")
    calc = find_in_submenu2(acc_open, "Calculator")
    if calc is None:
        raise Failure("%s: the Accessories cascade does not list Calculator" % stem)
    return acc_open, acc, calc


def program_context_menu(s, stem):
    """Right-clicks Calculator in Programs -> Accessories: its context menu
    opens at the pointer, over both cascades, which stay open with both rows
    lit."""
    _, acc, calc = open_programs_cascade(s, stem)
    point = (calc[0] + 20, calc[1] + 6)
    s.qmp.move_to(*point)
    time.sleep(0.5)
    s.qmp.click("right")
    time.sleep(1.5)
    image = s.shot(stem + "-context")
    width, height = image.size
    box = (max(0, point[0] - 220), 0, min(width, point[0] + 220), height - TASKBAR_HEIGHT)
    for name in ("Open", "Pin to Start Menu", "Send To Desktop"):
        expect_text(image, box, name, TEXT, FACE, "%s: the program's menu offers %s" % (stem, name))
    # Both parent and item rows stay in sight in the selection colour.
    expect_pixel(image, SUBMENU_X + 3, acc[1] + 6, SELECT,
                 "%s: level 1 stays open with Accessories lit under the menu" % stem)
    expect_pixel(image, calc[0] - 26, calc[1] + 6, SELECT,
                 "%s: level 2 stays open with Calculator lit under its menu" % stem)
    return image, box


def scenario_programsmenu(s):
    """The context menu of a program in the Start menu's Programs cascade
    (docs/desktop/START_MENU.md, "A program's context menu").

    Send To Desktop makes a shortcut the desktop shows; Pin to Start Menu a
    shortcut the Start menu lists above Programs. Both close the menu.
    """
    WHITE = (255, 255, 255)
    image, box = program_context_menu(s, "send")
    origin = find_text(image, box, "Send To Desktop", TEXT, FACE)[0]
    s.qmp.move_to(origin[0] + 8, origin[1] + 6)
    time.sleep(0.4)
    s.qmp.click()
    time.sleep(2.0)
    desktop = s.shot("send-closed")
    if find_in_submenu(desktop, "Accessories") is not None or find_in_submenu2(desktop, "Calculator") is not None:
        raise Failure("Send To Desktop left the cascades open")
    # The desktop re-reads its folder now and then, which under TCG can take
    # a while: wait for the icon instead of sleeping a fixed time.
    width, height = desktop.size
    labels = (0, 0, 2 * 76 + 6, height - TASKBAR_HEIGHT)
    for _ in range(10):
        if find_text(desktop, labels, "Calculator", WHITE, FACE, solid_only=True)[0] is not None:
            break
        time.sleep(2.0)
        desktop = s.shot("send-desktop")
    expect_text(desktop, labels, "Calculator", WHITE, FACE,
                "Send To Desktop put a Calculator shortcut on the desktop", solid_only=True)

    image, box = program_context_menu(s, "pin")
    origin = find_text(image, box, "Pin to Start Menu", TEXT, FACE)[0]
    s.qmp.move_to(origin[0] + 8, origin[1] + 6)
    time.sleep(0.4)
    s.qmp.click()
    time.sleep(2.0)
    x, y = start_button_center(s.shot("pin-closed"))
    s.qmp.move_to(x, y)
    s.qmp.click()
    time.sleep(4.0)
    menu = s.shot("pin-menu")
    width, height = menu.size
    menu_box = (TASKBAR_MARGIN + STARTMENU_STRIP_WIDTH, 0, TASKBAR_MARGIN + STARTMENU_WIDTH, height - TASKBAR_HEIGHT)
    pinned = find_text(menu, menu_box, "Calculator", TEXT, FACE, solid_only=True)[0]
    programs = find_text(menu, menu_box, "Programs", TEXT, FACE, solid_only=True)[0]
    if pinned is None or programs is None or pinned[1] >= programs[1]:
        raise Failure("Pin to Start Menu did not list Calculator above Programs (%r, %r)" % (pinned, programs))


def scenario_wordpad_shell(s):
    """WordPad started as a person starts it (WIN32_WORDPAD_ROADMAP.md, WP10):
    from its row in the Start menu, then from Files on an .rtf.

    The user's wordpad.exe is installed in the disposable disk by the
    win32-wordpad-shell smoke. The verdict is the WM's own list (tasklist):
    a WordPad window after the Start menu, one holding the document after
    Files. The screen only finds what to click.
    """
    area = (0, 0, 1280, 770)

    def wordpad_titles():
        text = s.query("tasklist")
        return [title for title, _ in parse_tasklist(text) if title.endswith(" - WordPad")]

    def wait_wordpad(label, holding=None):
        # WordPad takes a while to come up under TCG and takes the focus when
        # it does: a console opened before then would end up under it.
        time.sleep(30)
        deadline = time.time() + 90
        while True:
            titles = wordpad_titles()
            if titles and (holding is None or any(holding in title for title in titles)):
                print("wordpadshell: %s: %s" % (label, titles), flush=True)
                return
            if time.time() >= deadline:
                raise Failure("%s: no WordPad window%s (windows: %s)"
                              % (label, "" if holding is None else " holding " + holding, titles))
            time.sleep(10)

    # A profile seeded before WordPad.sxlnk was a default does not have it:
    # the query says which, and such a profile is given it as a pin would.
    listing = s.query('ls "/users/user/Start Menu"')
    print("wordpadshell: Start Menu holds %r" % listing.split("\n"), flush=True)
    if "WordPad.sxlnk" not in listing.split("\n"):
        s.query('cp /system/start/WordPad.sxlnk "/users/user/Start Menu/WordPad.sxlnk"')
    s.query("mkdir /users/user/WP; cp /system/assoc.ini /users/user/WP/Prueba.rtf")

    x, y = start_button_center(s.shot("wordpad-start"))
    s.qmp.move_to(x, y)
    s.qmp.click()
    time.sleep(4.0)
    menu = s.shot("wordpad-menu")
    width, height = menu.size
    menu_box = (TASKBAR_MARGIN + STARTMENU_STRIP_WIDTH, 0, TASKBAR_MARGIN + STARTMENU_WIDTH, height - TASKBAR_HEIGHT)
    row = find_text(menu, menu_box, "WordPad", TEXT, FACE, solid_only=True)[0]
    if row is None:
        raise Failure("the Start menu does not list WordPad")
    s.qmp.move_to(row[0] + 8, row[1] + 6)
    time.sleep(0.4)
    s.qmp.click()
    wait_wordpad("from the Start menu")
    s.shot("wordpad-from-menu")
    s.qmp.chord("alt", "f4")
    time.sleep(3.0)
    if wordpad_titles():
        raise Failure("WordPad started from the Start menu did not close")

    s.run("filesapp /users/user/WP")
    files_choose_view(s, s.shot("wordpad-files"), "Details")
    s.qmp.tap("home", pause=0.5)
    s.qmp.move_to(1100, 80)
    image = s.shot("wordpad-files-before-select")
    origin = find_text(image, area, "Prueba.rtf", TEXT, FIELD)[0]
    if origin is None:
        raise Failure("Prueba.rtf is absent from Files")
    s.qmp.move_to(origin[0] + 5, origin[1] + 5)
    s.qmp.click()
    s.qmp.tap("ret", pause=2)
    wait_wordpad("from Files", holding="Prueba")
    s.shot("wordpad-from-files")


def scenario_bench(s):
    """Carga para windowd-stats: danio chico y continuo, a ritmo de pipeline.

    No asierta nada visual -- mide. Gfx Demo mueve una caja 8 px por flecha y
    presenta solo esa region, y junta en un solo frame todas las flechas que
    llegaron mientras esperaba al compositor. Una rafaga mas rapida de lo que
    drena el pipeline lo deja saturado: lo que sale en la linea de stats es el
    throughput del camino de display, no el ritmo de un humano. Va a pantalla
    completa (launch_flags=fullscreen) pero compuesto, que es el camino a medir.

    Las teclas van sin la pausa de tap(): con 50 ms entre bajar y subir el
    techo serian 20 frames por segundo impuestos por el harness.
    """
    s.run("gfxdemo")
    start = time.time()
    deadline = start + 20.0
    direction = "right"
    sent = 0
    while time.time() < deadline:
        for _ in range(40):
            s.qmp.key(direction, True)
            s.qmp.key(direction, False)
            time.sleep(0.003)
        sent += 40
        direction = "left" if direction == "right" else "right"
    elapsed = time.time() - start
    print("bench: %d pulsaciones en %.1f s (%.0f/s)" % (sent, elapsed, sent / elapsed), flush=True)
    time.sleep(4.0)                  # la ultima linea de stats sale cada 2 s
    s.shot("bench-final")


def scenario_saturate(s):
    """Como bench, pero con la entrada mas rapida que el pipeline.

    bench resulto limitado por la ENTRADA, no por el pipeline: con una tecla
    por comando QMP, windowd pasaba ~98% de cada frame ocioso esperando la
    proxima, asi que ningun cambio en el camino de display podia mover sus
    fps. Aca cada comando lleva 16 pulsaciones: Gfx Demo junta en un frame
    todas las que encuentra, asi que si hay siempre alguna pendiente al
    terminar un frame no duerme nunca y los fps pasan a ser el techo del
    camino de display.

    OJO con la cifra de pulsaciones: son las ENVIADAS. El PS/2 emulado acepta
    ~16 bytes en cola y descarta el resto, asi que las entregadas son menos.
    La prueba de que se salio del regimen limitado por la entrada no es esa
    cifra sino la ocupacion de windowd en la linea de stats.
    """
    s.run("gfxdemo")
    start = time.time()
    deadline = start + 20.0
    direction = "right"
    sent = 0
    commands = 0
    while time.time() < deadline:
        events = []
        for _ in range(16):
            for down in (True, False):
                events.append({"type": "key", "data": {
                    "down": down, "key": {"type": "qcode", "data": direction}}})
        s.qmp.cmd("input-send-event", events=events)
        sent += 16
        commands += 1
        direction = "left" if direction == "right" else "right"
    elapsed = time.time() - start
    print("saturate: %d pulsaciones en %.1f s (%.0f/s), %d comandos QMP (%.0f/s)"
          % (sent, elapsed, sent / elapsed, commands, commands / elapsed), flush=True)
    time.sleep(4.0)                  # la ultima linea de stats sale cada 2 s
    s.shot("saturate-final")


def find_list_area(image, min_width=150, min_height=60):
    """Area util de la lista: el rectangulo blanco mas alto de la pantalla.

    Se busca en la captura en vez de calcular la geometria porque la posicion
    de la ventana la decide el WM (centrada + cascada sobre el area de trabajo)
    y el alto de la lista lo decide el size hint de la app: replicar esa cadena
    aca seria copiar tres archivos de layout para llegar a un punto que el
    propio dibujo ya delata. El campo de texto tambien es blanco, pero mide
    veintipico de alto -- de ahi el min_height.
    """
    width, height = image.size
    pixels = image.load()
    runs = []                        # (y, x0, x1) del tramo blanco mas largo de la fila
    # El texto negro de cada fila parte el blanco en pedazos, asi que los
    # tramos separados por menos que un par de glifos cuentan como uno solo.
    # Sin esto la lista no se encuentra: cada renglon con texto queda hecho
    # tiras de 40 px.
    max_gap = 24

    for y in range(height):
        best = None
        spans = []
        x = 0
        while x < width:
            if pixels[x, y] != LIGHT:
                x += 1
                continue
            start = x
            while x < width and pixels[x, y] == LIGHT:
                x += 1
            if spans and start - spans[-1][1] <= max_gap:
                spans[-1] = (spans[-1][0], x)
            else:
                spans.append((start, x))
        for span in spans:
            if span[1] - span[0] >= min_width and (best is None or span[1] - span[0] > best[2] - best[1]):
                best = (y, span[0], span[1])
        if best is not None:
            runs.append(best)

    # Agrupar filas consecutivas cuyos runs se solapan: cada grupo es un panel.
    best_group = None
    group = []
    for run in runs:
        if group and run[0] == group[-1][0] + 1 and run[1] < group[-1][2] and run[2] > group[-1][1]:
            group.append(run)
        else:
            group = [run]
        if len(group) >= min_height and (best_group is None or len(group) > len(best_group)):
            best_group = list(group)

    if best_group is None:
        raise Failure("no se encontro ningun panel blanco donde probar la rueda")
    x0 = max(run[1] for run in best_group)
    x1 = min(run[2] for run in best_group)
    return (x0, best_group[0][0], x1, best_group[-1][0] + 1)


def scenario_wheel(s):
    """La rueda, de punta a punta: QEMU -> driver -> WM -> toolkit.

    Widgets es la unica ventana con una lista mas larga que su caja (14 items,
    7 filas visibles), asi que es la que puede probar que la rueda scrollea de
    verdad y no solo que el evento llega.

    La asercion fuerte no es "algo cambio" sino la vuelta: girar hacia arriba
    mas muescas de las que se bajo tiene que dejar la lista EXACTAMENTE como
    estaba, porque arriba de todo el scroll clampea en cero. Eso prueba las dos
    direcciones, el signo, y que no se pierde ni se duplica ningun tick -- un
    tick de mas o de menos deja la lista corrida y los pixeles no coinciden.
    """
    s.run("widgetsdemo")
    image = s.shot("wheel-ventana")
    area = find_list_area(image)
    print("  lista en", area)
    s.qmp.move_to((area[0] + area[2]) // 2, (area[1] + area[3]) // 2)

    before = s.shot("wheel-arriba-de-todo").crop(area).tobytes()
    s.qmp.wheel(-2)                  # dos muescas abajo = seis filas
    scrolled = s.shot("wheel-abajo").crop(area).tobytes()
    if scrolled == before:
        raise Failure("la rueda hacia abajo no movio la lista")

    s.qmp.wheel(5)                   # mas de las que bajo: clampea arriba
    back = s.shot("wheel-de-vuelta").crop(area).tobytes()
    if back != before:
        raise Failure("la lista no volvio al tope: ticks perdidos, duplicados o signo al reves")


# Recorta `box` dejando un hueco del color del campo donde el compositor pinta el
# cursor, para comparar el CONTENIDO y no el puntero que esta encima. El cursor
# no se mueve entre las dos capturas, asi que el hueco cae en el mismo sitio en
# ambas y solo come pixeles suyos. Para el por que, ver scenario_notepadwheel.
def crop_without_cursor(image, box, cursor_x, cursor_y, size=40):
    cropped = image.crop(box)
    cropped.paste(
        FIELD,
        (cursor_x - box[0] - size // 2, cursor_y - box[1] - size // 2, size, size),
    )
    return cropped.tobytes()


def scenario_notepadclose(s):
    """Closing Notepad with unsaved changes asks first (docs/kernel/POWER.md#ending-the-session).

    Alt+F4 shows "save changes?"; Esc turns the close down and the window and
    its text stay; a second Alt+F4 asks again, which only happens if windowd
    withdrew the first request; Discard closes it. The same answer is what a
    shutdown gets, so a Cancel here is also a cancelled shutdown.
    """
    screen = (0, 0, 1280, 800)
    question = "The document has unsaved changes."
    s.open_notepad()
    s.qmp.type_text("unsaved")
    time.sleep(1.0)

    s.qmp.chord("alt", "f4")
    time.sleep(1.5)
    image = s.shot("notepad-close-asks")
    expect_text(image, screen, question, TEXT, FACE, "Notepad's question on Alt+F4")

    s.qmp.tap("esc")
    time.sleep(1.5)
    image = s.shot("notepad-close-cancelled")
    if find_text(image, screen, question, TEXT, FACE)[0] is not None:
        raise Failure("the question is still on screen after Esc")
    expect_text(image, screen, "unsaved", TEXT, FIELD, "Notepad's text after a cancelled close")

    s.qmp.chord("alt", "f4")
    time.sleep(1.5)
    image = s.shot("notepad-close-asks-again")
    expect_text(image, screen, question, TEXT, FACE, "Notepad's question on the second Alt+F4")

    # The focus starts on Save; Discard is the next button.
    s.qmp.tap("tab")
    time.sleep(0.5)
    s.qmp.tap("spc")
    time.sleep(2.0)
    image = s.shot("notepad-closed")
    if find_text(image, screen, "unsaved", TEXT, FIELD)[0] is not None:
        raise Failure("Notepad is still open after Discard")


def scenario_notepadwheel(s):
    """Verificacion ad hoc del scroll del editor de Notepad (rueda + barra)."""
    s.open_notepad()
    for i in range(1, 41):
        s.qmp.type_text("linea%02d" % i)
        s.qmp.tap("ret")
    time.sleep(1.0)
    image = s.shot("notepad-lleno")
    area = find_list_area(image)
    print("  editor en", area)
    s.qmp.move_to((area[0] + area[2]) // 2, (area[1] + area[3]) // 2)

    # What was read so far was "something moved". This is "this line is written
    # with these letters, in black, on white": each character's glyph comes from
    # the table libgfx2d ships and is compared pixel by pixel with the screen.
    #
    # Without it, painting the text in SXGUI_COLOR_FACE -- invisible on the white
    # field -- passed: scrolling is checked through the scroll bar's thumb, and
    # the thumb moved all the same. A toolkit that draws the lines in the
    # background colour shows in no other check of this file.
    #
    # Two lines and not the last: the caret sits at the end of "linea40" and
    # covers the zero's last pixel, a coverage-2 grey the caret paints black.
    # That pixel is real and there, but asserting on it means modelling the
    # caret, and a caret model here buys nothing.
    #
    # Two consecutive lines instead of one: besides glyph and colour, this
    # asserts the line spacing, which has to be the toolkit's row. One match
    # could be luck of position; two in a row cannot.
    row_height = fonts()["body"].line_height + SXGUI_ROW_LEADING
    penultimate = expect_text(image, area, "linea39", TEXT, FIELD, "el editor de notepad")
    third_last = expect_text(image, area, "linea38", TEXT, FIELD, "el editor de notepad")
    if penultimate[0] != third_last[0]:
        raise Failure(
            "las lineas del editor no arrancan en la misma x: %d y %d" % (third_last[0], penultimate[0])
        )
    step = penultimate[1] - third_last[1]
    if step != row_height:
        raise Failure(
            "the editor's line spacing is %d and the toolkit's row is %d: the lines are "
            "not painted where libgfx2d's metrics say" % (step, row_height)
        )
    print("  'linea38'/'linea39' en x=%d, interlineado %d" % (penultimate[0], step))

    # Tipear deja el caret al final: el editor ya esta scrolleado al fondo, asi
    # que la rueda hay que probarla subiendo primero -- bajar ya esta clampeado.
    #
    # Las dos aserciones de la rueda afirman TEXTO, no bytes del recorte. El
    # recorte incluye el cursor que el compositor dibuja encima, y ese glifo
    # depende de lo que hay debajo (flecha sobre el campo, I-beam sobre el area
    # de texto): dos capturas con el editor exactamente igual dan bytes
    # distintos y se leian como "la rueda no volvio al fondo". Decir que linea26
    # esta escrita afirma lo mismo -- el editor esta en su ultima pagina -- sin
    # depender de lo que se dibuja encima. Y el fallo dice que linea falta, que
    # es justo lo que distingue ticks perdidos de ticks duplicados.
    #
    # linea26 es la primera de la ultima pagina, y linea20 la primera tras dos
    # muescas: el editor avanza tres lineas por muesca.
    before = s.shot("notepad-abajo")
    expect_text(before, area, "linea26", TEXT, FIELD, "el editor de notepad al fondo")
    s.qmp.wheel(2)                    # dos muescas arriba
    scrolled = s.shot("notepad-rueda-arriba")
    expect_text(
        scrolled, area, "linea20", TEXT, FIELD,
        "el editor de notepad tras dos muescas arriba",
    )

    s.qmp.wheel(-20)                  # de vuelta al fondo, de sobra
    back = s.shot("notepad-rueda-vuelta")
    expect_text(
        back, area, "linea26", TEXT, FIELD,
        "el editor de notepad de vuelta al fondo",
    )

    # Flecha de ARRIBA de la barra incrustada: abajo ya esta clampeado por el
    # mismo motivo que la rueda. find_list_area mide el panel blanco y se pasa
    # un par de pixeles hacia la barra (el borde entre los dos no es un blanco
    # limpio), asi que el punto de click va hacia ADENTRO del area detectada y
    # no area[2] + margen -- eso ultimo cae en el borde de la ventana.
    sb_x = area[2] - 8
    sb_y = area[1] + 6
    s.qmp.move_to(sb_x, sb_y)
    before_click = crop_without_cursor(s.shot("notepad-antes-del-click"), area, sb_x, sb_y)
    s.qmp.click()
    s.qmp.click()
    s.qmp.click()
    clicked = crop_without_cursor(s.shot("notepad-scrollbar-click"), area, sb_x, sb_y)
    if clicked == before_click:
        raise Failure("clickear la barra de scroll no movio el editor")


def scenario_webview(s):
    """Web Viewer v0.1: it starts, opens a local file and paints it.

    Without arguments it shows its welcome screen (synthetic paragraphs, no
    parser); F3 opens the dialog, /system/samples/welcome.html is typed, and
    what appears was produced by the real parser: the h1 in the title font and
    a list item in the body's, asserted pixel by pixel against libgfx2d.

    type_line types the path on the guest's active layout, EN by default.
    """
    s.open_webview()
    welcome = s.shot("webview-bienvenida")
    width, height = welcome.size
    expect_text(welcome, (0, 0, width, height), "Web Viewer", TEXT, FIELD,
                "la bienvenida de webviewer", which="title")
    s.qmp.tap("f3", pause=2.0)
    s.qmp.type_line("/system/samples/welcome.html")
    s.qmp.tap("ret", pause=4.0)
    page = s.shot("webview-pagina")
    width, height = page.size
    expect_text(page, (0, 0, width, height), "Welcome to SavanXP", TEXT, FIELD,
                "el h1 de welcome.html", which="title")
    # solid_only: donde los bordes antialiaseados de dos glifos se solapan, el
    # pintor mezcla en secuencia sobre el framebuffer y el modelo del harness
    # contra el fondo (ver gfx_pixel_blend): esos pixeles difieren en un poco
    # y no distinguen un fallo. El nucleo identifica letra y posicion igual.
    expect_text(page, (0, 0, width, height), "Lists like this one", TEXT, FIELD,
                "un item de lista de welcome.html", solid_only=True)
    # v0.2: la barra de direcciones lleva a una segunda pagina y Back/Forward
    # pasean por el historial. El foco quedo en la barra al cerrar el dialogo,
    # asi que Ctrl+A la selecciona entera antes de tipear la otra ruta.
    s.qmp.chord("ctrl", "a")
    s.qmp.type_line("/system/samples/about.html")
    s.qmp.tap("ret", pause=4.0)
    second = s.shot("webview-segunda")
    width, height = second.size
    expect_text(second, (0, 0, width, height), "Going further", TEXT, FIELD,
                "el h1 de about.html", which="title")
    s.qmp.chord("alt", "left")
    time.sleep(3.0)
    back = s.shot("webview-atras")
    width, height = back.size
    expect_text(back, (0, 0, width, height), "Welcome to SavanXP", TEXT, FIELD,
                "volver atras a welcome.html", which="title")
    s.qmp.chord("alt", "right")
    time.sleep(3.0)
    fwd = s.shot("webview-adelante")
    width, height = fwd.size
    expect_text(fwd, (0, 0, width, height), "Going further", TEXT, FIELD,
                "volver adelante a about.html", which="title")
    webview_favorites(s)
    scenario_webview_http(s)


def webview_favorites(s):
    """The Favorites menu (docs/desktop/WEBVIEWER.md#favorites), on about.html.

    A new profile lists the two default favorites. Add to Favorites puts the
    page on screen in the list; from another page its row opens it again;
    Remove takes it out. The scenario ends where it started, on about.html,
    for the HTTP steps that follow.

    Whether a page was added or removed is the list's file, read back with
    cat; the status bar's message is the drawing check. When the file did
    not change, the same query's tasklist says whether Web Viewer was hung
    or the click never reached it.
    """
    def open_favorites(name):
        image = s.shot(name + "-bar")
        at = expect_text(image, (0, 0, *image.size), "Favorites", TEXT, FACE,
                         "the Favorites menu in the menu bar", solid_only=True)
        s.qmp.move_to(at[0] + 10, at[1] + 6)
        s.qmp.click()
        time.sleep(1.0)
        return s.shot(name)

    def choose(image, text, what):
        at = expect_text(image, (0, 0, *image.size), text, TEXT, FACE, what, solid_only=True)
        s.qmp.move_to(at[0] + 10, at[1] + 6)
        s.qmp.click()

    def wait_status(text, name):
        # How long the window takes to take the click, close the menu and
        # say so: the save runs on its UI thread (sxn_write_file syncs the
        # volume), so this is how long the window was busy.
        clicked = time.time()
        while True:
            image = s.shot(name)
            if find_text(image, (0, 0, *image.size), text, TEXT, FACE, solid_only=True)[0] is not None:
                print("  favorites: '%s' after %.1f s" % (text, time.time() - clicked))
                return image
            if time.time() - clicked > 30:
                return image
            time.sleep(0.25)

    def expect_saved(listed, action):
        # The query's console takes the focus; its exit hands it back.
        text = s.query("cd /users/user/Settings; cat webview-favorites; tasklist")
        names = [line.split("\t", 1)[1] for line in text.split("\n") if "\t" in line]
        if ("Going further" in names) == listed:
            return
        viewer = [words for title, words in parse_tasklist(text) if "Web Viewer" in title]
        state = ("not in tasklist" if not viewer else
                 "not responding" if "not-responding" in viewer[0] else "responding")
        raise Failure("%s did not reach the favorites file (Web Viewer %s); the file lists %s"
                      % (action, state, names))

    menu = open_favorites("webview-favorites-menu")
    expect_text(menu, (0, 0, *menu.size), "Motherfucking Website", TEXT, FACE,
                "the first default favorite", solid_only=True)
    expect_text(menu, (0, 0, *menu.size), "The Acid2 Test", TEXT, FACE,
                "the second default favorite", solid_only=True)
    choose(menu, "Add to Favorites", "Add to Favorites, enabled on a page")
    added = wait_status("Added Going further to Favorites.", "webview-favorites-added")
    expect_saved(True, "Add to Favorites")
    expect_text(added, (0, 0, *added.size), "Added Going further to Favorites.", TEXT, FACE,
                "the status bar after adding", solid_only=True)
    s.qmp.chord("alt", "left")
    time.sleep(3.0)
    menu = open_favorites("webview-favorites-list")
    choose(menu, "Going further", "the added page's row")
    time.sleep(3.0)
    opened = s.shot("webview-favorites-opened")
    expect_text(opened, (0, 0, *opened.size), "Going further", TEXT, FIELD,
                "the favorite opens its page", which="title")
    menu = open_favorites("webview-favorites-remove")
    choose(menu, "Remove from Favorites", "Remove, enabled on a favorite")
    removed = wait_status("Removed Going further from Favorites.", "webview-favorites-removed")
    expect_saved(False, "Remove from Favorites")
    expect_text(removed, (0, 0, *removed.size), "Removed Going further from Favorites.", TEXT, FACE,
                "the status bar after removing", solid_only=True)


def scenario_webview_http(s):
    """Web Viewer v0.3: HTTP fetch, links, source and redirect.

    Starts the host's HTTP fixture (the guest sees it at 10.0.2.2 through
    slirp), types the URL into the bar, follows a link with the mouse, views the
    source with Ctrl+U and goes through a 302. Each step asserts glyphs against
    libgfx2d.
    """
    root = Path(__file__).resolve().parent
    server = subprocess.Popen(
        [sys.executable, str(root / "webview_http_server.py"),
         "--dir", str(root / "webview-test-www")],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    dns = subprocess.Popen(
        [sys.executable, str(root / "webview_dns_server.py")],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    # The https:// steps need the host's openssl for the fixture's PKI; a
    # host without it fails here rather than skipping them.
    from tls_fixture import TlsFixture
    tls = None
    try:
        tls = TlsFixture().start()
        ready = server.stdout.readline().split()
        if len(ready) != 2 or ready[0] != "READY":
            raise Failure("el fixture HTTP no anuncio su puerto: %r" % ready)
        dready = dns.stdout.readline().split()
        if len(dready) != 2 or dready[0] != "READY":
            raise Failure("el fixture DNS no anuncio su puerto: %r" % dready)
        hostport = "10.0.2.2:%s" % ready[1]
        dnsport = dready[1]
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/index.html")
        s.qmp.tap("ret", pause=6.0)
        net = s.shot("webview-http")
        width, height = net.size
        expect_text(net, (0, 0, width, height), "It works over HTTP", TEXT, FIELD,
                    "el h1 traido por HTTP", which="title", solid_only=True)
        # El link: su origen lo da la misma busqueda de glifos, en azul.
        link_at = expect_text(net, (0, 0, width, height), "second page", LINK, FIELD,
                              "el link en azul", solid_only=True)
        s.qmp.move_to(link_at[0] + 30, link_at[1] + 8)
        s.qmp.click()
        time.sleep(5.0)
        second = s.shot("webview-link")
        width, height = second.size
        expect_text(second, (0, 0, width, height), "Second page", TEXT, FIELD,
                    "el h1 tras seguir el link", which="title", solid_only=True)
        # Fuente del documento en red, y vuelta.
        s.qmp.chord("ctrl", "u")
        time.sleep(2.0)
        source = s.shot("webview-fuente")
        width, height = source.size
        expect_text(source, (0, 0, width, height), "Second page", TEXT, FIELD,
                    "el titulo en el fuente", solid_only=True)
        s.qmp.chord("ctrl", "u")
        time.sleep(2.0)
        rendered = s.shot("webview-otra-vez")
        width, height = rendered.size
        expect_text(rendered, (0, 0, width, height), "Second page", TEXT, FIELD,
                    "el h1 al salir del fuente", which="title", solid_only=True)
        # Redirect 302 a /index.html: cae en el destino y el historial guarda
        # la URL final (Back vuelve a second, no a old).
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/old.html")
        s.qmp.tap("ret", pause=6.0)
        redir = s.shot("webview-redirect")
        width, height = redir.size
        expect_text(redir, (0, 0, width, height), "It works over HTTP", TEXT, FIELD,
                    "el destino del redirect", which="title", solid_only=True)
        s.qmp.chord("alt", "left")
        time.sleep(3.0)
        back = s.shot("webview-redirect-atras")
        width, height = back.size
        expect_text(back, (0, 0, width, height), "Second page", TEXT, FIELD,
                    "Back tras el redirect", which="title", solid_only=True)
        # v0.4: una pagina con CSS. El h1 rojo y centrado prueba regla por tag
        # (y de paso el fondo crema del body: el patron exige ese fondo); el
        # verde alineado a la derecha prueba style=""; el resto, runs inline.
        # El bold de doble golpe solo se mira: no hay patron de glifo para el.
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/style.html")
        s.qmp.tap("ret", pause=6.0)
        styled = s.shot("webview-css")
        width, height = styled.size
        CREAM = (255, 255, 204)
        expect_text(styled, (0, 0, width, height), "Styled page", (204, 0, 0), CREAM,
                    "el h1 con regla de tag", which="title", solid_only=True)
        expect_text(styled, (0, 0, width, height), "This paragraph is plain.",
                    (51, 51, 51), CREAM, "el color del body", solid_only=True)
        expect_text(styled, (0, 0, width, height), "Right and green", (0, 128, 0), CREAM,
                    "el style inline", solid_only=True)
        expect_text(styled, (0, 0, width, height), "font color", (128, 0, 128), CREAM,
                    "el color de font", solid_only=True)
        expect_text(styled, (0, 0, width, height), "underline", (51, 51, 51), CREAM,
                    "el subrayado propio", solid_only=True)
        # The toolbar: glyphs over captions, Stop greyed while nothing loads.
        for caption in ("Back", "Refresh", "Home", "Source"):
            expect_text(styled, (0, 0, width, height), caption, TEXT, FACE,
                        "the toolbar's %s caption" % caption, solid_only=True)
        # A link under the pointer shows in the status bar, absolute.
        linked = expect_text(styled, (0, 0, width, height), "linked", LINK, CREAM,
                             "the link to hover", solid_only=True)
        s.qmp.move_to(linked[0] + 10, linked[1] + 6)
        time.sleep(1.5)
        hovered = s.shot("webview-ui-hover")
        expect_text(hovered, (0, 0, *hovered.size), "%s/second.html" % hostport, TEXT, FACE,
                    "the hovered link's absolute URL in the status bar", solid_only=True)
        # A right click on the page opens its context menu; Esc closes it.
        s.qmp.move_to(linked[0] + 200, linked[1] + 120)
        s.qmp.click("right")
        time.sleep(1.0)
        menu = s.shot("webview-ui-context-menu")
        expect_text(menu, (0, 0, *menu.size), "View Source", TEXT, FACE,
                    "the page's context menu", solid_only=True)
        s.qmp.tap("esc", pause=1.0)
        # Change the resolver in the open window, then load by name. Enter
        # leaves address focus, so Tab returns to it before each new location.
        def type_dns_url(url):
            s.qmp.type_text("dns")
            s.qmp.chord("shift", "semicolon")
            s.qmp.tap("slash", pause=0.12)
            s.qmp.tap("slash", pause=0.12)
            for ch in url:
                if ch == ".":
                    s.qmp.tap("dot", pause=0.2)
                elif ch == ":":
                    s.qmp.chord("shift", "semicolon")
                elif ch == "/":
                    s.qmp.tap("slash", pause=0.12)
                else:
                    s.qmp.tap(ch, pause=0.12)
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_dns_url("10.0.2.2:" + dnsport)
        s.qmp.tap("ret", pause=3.0)
        resolver = s.shot("webview-resolver")
        width, height = resolver.size
        expect_text(resolver, (0, 0, width, height), "Resolver:", TEXT, FACE,
                    "el override del resolver")
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, "test.savanxp:" + hostport.split(":")[1], "/index.html")
        s.qmp.tap("ret", pause=6.0)
        named = s.shot("webview-nombre")
        width, height = named.size
        expect_text(named, (0, 0, width, height), "It works over HTTP", TEXT, FIELD,
                    "el h1 por nombre DNS", which="title", solid_only=True)
        # NXDOMAIN: el fixture responde 3 a lo desconocido y la barra lo dice.
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, "nosuch.savanxp", "/")
        s.qmp.tap("ret", pause=5.0)
        nxdomain = s.shot("webview-nxdomain")
        width, height = nxdomain.size
        expect_text(nxdomain, (0, 0, width, height), "No such host", TEXT, FACE,
                    "el aviso de NXDOMAIN", solid_only=True)
        # A failed load keeps the page that was on screen.
        expect_text(nxdomain, (0, 0, *nxdomain.size), "It works over HTTP", TEXT, FIELD,
                    "the page kept after NXDOMAIN", which="title", solid_only=True)
        # N3: loads run on the window's network worker. A request the server
        # never answers leaves the window repainting (the status follows the
        # worker, Go reads Stop) and taking input (Ctrl+U shows the source of
        # the page still on screen); Stop drops it and keeps that page.
        s.qmp.chord("ctrl", "u")
        time.sleep(2.0)
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/stall")
        s.qmp.tap("ret", pause=4.0)
        stalled = s.shot("webview-n3-stalled")
        expect_text(stalled, (0, 0, *stalled.size), "Waiting for", TEXT, FACE,
                    "the worker's progress while the server stalls", solid_only=True)
        expect_text(stalled, (0, 0, *stalled.size), "Stop", TEXT, FACE,
                    "Go reads Stop during a load", solid_only=True)
        expect_text(stalled, (0, 0, *stalled.size), "<p>This page arrived", TEXT, FIELD,
                    "the source of the page on screen, during the load", solid_only=True)
        s.qmp.chord("ctrl", "u")
        time.sleep(2.0)
        responsive = s.shot("webview-n3-input")
        expect_text(responsive, (0, 0, *responsive.size), "It works over HTTP", TEXT, FIELD,
                    "Ctrl+U back to the page while the load waits", which="title", solid_only=True)
        s.qmp.tap("esc", pause=2.0)
        stopped = s.shot("webview-n3-stopped")
        expect_text(stopped, (0, 0, *stopped.size), "Stopped.", TEXT, FACE,
                    "Esc stops the load", solid_only=True)
        expect_text(stopped, (0, 0, *stopped.size), "It works over HTTP", TEXT, FIELD,
                    "the page kept after Stop", which="title", solid_only=True)
        # A name the server never answers: Stop cancels the resolver itself,
        # well before its four seconds of budget run out.
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, "silent.savanxp:" + ready[1], "/index.html")
        s.qmp.tap("ret", pause=1.0)
        resolving = s.shot("webview-n3-resolving")
        expect_text(resolving, (0, 0, *resolving.size), "Resolving silent", TEXT, FACE,
                    "the worker resolving a silent name", solid_only=True)
        s.qmp.tap("esc", pause=1.0)
        dns_stopped = s.shot("webview-n3-dns-stopped")
        expect_text(dns_stopped, (0, 0, *dns_stopped.size), "Stopped.", TEXT, FACE,
                    "Stop during name resolution", solid_only=True)
        # A newer navigation replaces one in flight: the stalled request is
        # dropped, and only the page asked for last appears.
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/stall")
        s.qmp.tap("ret", pause=2.0)
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/second.html")
        s.qmp.tap("ret", pause=6.0)
        replaced = s.shot("webview-n3-replaced")
        expect_text(replaced, (0, 0, *replaced.size), "Second page", TEXT, FIELD,
                    "the newer navigation wins over the stalled one", which="title", solid_only=True)
        # N4: a chunked page sent in small pieces renders; a response with
        # contradictory framing and one cut short fail and keep the page.
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/chunked.html")
        s.qmp.tap("ret", pause=6.0)
        chunked = s.shot("webview-n4-chunked")
        expect_text(chunked, (0, 0, *chunked.size), "Chunked page", TEXT, FIELD,
                    "a chunked page reassembled from pieces", which="title", solid_only=True)
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/contradictory")
        s.qmp.tap("ret", pause=5.0)
        contradictory = s.shot("webview-n4-contradictory")
        expect_text(contradictory, (0, 0, *contradictory.size), "contradictory", TEXT, FACE,
                    "contradictory framing refused", solid_only=True)
        expect_text(contradictory, (0, 0, *contradictory.size), "Chunked page", TEXT, FIELD,
                    "the page kept after a refused response", which="title", solid_only=True)
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/truncated")
        s.qmp.tap("ret", pause=5.0)
        truncated = s.shot("webview-n4-truncated")
        expect_text(truncated, (0, 0, *truncated.size), "dropped before the page ended", TEXT, FACE,
                    "a truncated body refused", solid_only=True)
        expect_text(truncated, (0, 0, *truncated.size), "Chunked page", TEXT, FIELD,
                    "the page kept after a truncated response", which="title", solid_only=True)
        # N5: https:// through the TLS fixture (tools/tls_fixture.py). Web
        # Viewer trusts the system store only, so the fixture's certificates,
        # valid or not, all fail as untrusted -- the chain is checked before
        # names and dates -- and there is nothing to click through: the page
        # on screen stays. (Each failure's own error is https-smoke's.)
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, "good.tls.savanxp:%d" % tls.port, "/", "https")
        s.qmp.tap("ret", pause=6.0)
        untrusted = s.shot("webview-n5-untrusted")
        expect_text(untrusted, (0, 0, *untrusted.size), "not from a trusted authority", TEXT, FACE,
                    "a test root the system does not trust", solid_only=True)
        expect_text(untrusted, (0, 0, *untrusted.size), "Chunked page", TEXT, FIELD,
                    "the page kept after a refused certificate", which="title", solid_only=True)
        webview_downloads(s, hostport)
        # Home, clicked on the toolbar, opens the home page.
        home_at = expect_text(replaced, (0, 0, *replaced.size), "Home", TEXT, FACE,
                              "the Home button", solid_only=True)
        s.qmp.move_to(home_at[0] + 8, home_at[1] - 12)
        s.qmp.click()
        time.sleep(4.0)
        home = s.shot("webview-ui-home")
        expect_text(home, (0, 0, *home.size), "Welcome to SavanXP", TEXT, FIELD,
                    "Home opens the home page", which="title")
        # D1: a download still running when the browser closes leaves no
        # file behind (checked on the disk below). The page window is
        # clicked, so the next step's Alt+F4 closes it, not the download's.
        start_download(s, hostport, "/close.bin", "close.bin")
        address = expect_text(s.shot("webview-d1-close-running"), (0, 0, 1280, 800), "Address", TEXT, FACE,
                              "the address label", solid_only=True)
        s.qmp.move_to(address[0] + 10, address[1] + 6)  # a label: it activates, it takes no focus
        s.qmp.click()
        time.sleep(1.0)
        # Closing the window in the middle of a load (the next step's Alt+F4).
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/stall")
        s.qmp.tap("ret", pause=2.0)
        # N1 also preserves launch arguments, DNS overrides and reload on SUN.
        s.qmp.chord("alt", "f4")
        time.sleep(2.0)
        s.run("webview --dns 10.0.2.2:%s http://test.savanxp:%s/index.html" %
              (dnsport, ready[1]))
        launched = s.shot("webview-sun-dns-argv")
        expect_text(launched, (0, 0, *launched.size), "It works over HTTP", TEXT, FIELD,
                    "SUN DNS override and initial URL arguments", which="title", solid_only=True)
        s.qmp.tap("f5", pause=6.0)
        reloaded = s.shot("webview-sun-reload")
        expect_text(reloaded, (0, 0, *reloaded.size), "It works over HTTP", TEXT, FIELD,
                    "SUN reload", which="title", solid_only=True)
        s.qmp.chord("alt", "f4")
        time.sleep(2.0)
        s.run("/system/webview.sxe /system/samples/welcome.html")
        local = s.shot("webview-sun-file-argv")
        expect_text(local, (0, 0, *local.size), "Welcome to SavanXP", TEXT, FIELD,
                    "SUN absolute executable and local-file argument", which="title")
        s.qmp.chord("ctrl", "a")
        s.qmp.type_line("file:///system/samples/about.html")
        s.qmp.tap("ret", pause=4.0)
        file_url = s.shot("webview-sun-file-url")
        expect_text(file_url, (0, 0, *file_url.size), "Going further", TEXT, FIELD,
                    "SUN file URL", which="title")
        s.qmp.tap("tab", pause=1.0)
        s.qmp.chord("ctrl", "a")
        type_http_url(s, hostport, "/large.html")
        s.qmp.tap("ret", pause=6.0)
        large = s.shot("webview-e2-large")
        expect_text(large, (0, 0, *large.size), "Large document", TEXT, FIELD,
                    "the large HTML document opened", which="title", solid_only=True)
        s.qmp.tap("end", pause=2.0)
        last = s.shot("webview-e2-last-link")
        expect_text(last, (0, 0, *last.size), "Last paragraph &", TEXT, FIELD,
                    "the DOM decoded the entity at the end of the large document", solid_only=True)
        target = expect_text(last, (0, 0, *last.size), "Last link", LINK, FIELD,
                             "the link after 1100 paragraphs", solid_only=True)
        s.qmp.move_to(target[0] + 4, target[1] + 4)
        s.qmp.click()
        time.sleep(5.0)
        followed = s.shot("webview-e2-followed")
        expect_text(followed, (0, 0, *followed.size), "Second page", TEXT, FIELD,
                    "the last link navigated", which="title", solid_only=True)
        webview_e3_styles(s, hostport)
        webview_e5_floats(s, hostport)
        webview_e6_tables(s, hostport)
        webview_e6_images(s, hostport)
        webview_e7_scripts(s, hostport)
        webview_e8_content_process(s, hostport)
        check_downloads_on_disk()
    finally:
        if tls is not None:
            tls.pki.close()
        server.terminate()
        server.wait()
        dns.terminate()
        dns.wait()


def webview_e3_styles(s, hostport):
    """Checks the CSS cascade on the rendered page, including linked sheets."""
    s.qmp.tap("tab", pause=1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, "/cascade.html")
    s.qmp.tap("ret", pause=6.0)
    page = s.shot("webview-e3-cascade")
    area = (0, 0, *page.size)
    for text, color in (
        ("First child", (128, 96, 0)),
        ("Direct child", (0, 96, 48)),
        ("Nested descendant", (160, 48, 112)),
        ("External sheet", (35, 75, 160)),
        ("Later sheet", (0, 85, 102)),
        ("Inline wins", (85, 34, 136)),
        ("Styled link", (128, 16, 128)),
    ):
        expect_text(page, area, text, color, FIELD, "E3 " + text, solid_only=True)
    if find_text(page, area, "Hidden by CSS", TEXT, FIELD, solid_only=True)[0] is not None:
        raise Failure("display:none did not hide its subtree")
    s.qmp.chord("ctrl", "u")
    time.sleep(2.0)
    source = s.shot("webview-e3-source")
    expect_text(source, area, "e3-redirect.css", TEXT, FIELD, "the original source", solid_only=True)
    s.qmp.chord("ctrl", "u")
    time.sleep(2.0)
    rendered = s.shot("webview-e3-restyled")
    link = expect_text(rendered, area, "Styled link", (128, 16, 128), FIELD,
                       "linked CSS survives View Source", solid_only=True)
    s.qmp.move_to(link[0] + 8, link[1] + 4)
    s.qmp.click()
    time.sleep(5.0)
    expect_text(s.shot("webview-e3-link"), area, "Second page", TEXT, FIELD,
                "the CSS-styled link is clickable", which="title", solid_only=True)
    s.qmp.tap("tab", pause=1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, "/pending-style.html")
    s.qmp.tap("ret", pause=2.0)
    wait_for_text(s, "webview-e3-loading", "Loading stylesheets...", "the CSS worker is waiting", 8)
    s.qmp.tap("esc", pause=2.0)
    stopped = s.shot("webview-e3-stopped")
    expect_text(stopped, area, "Stopped.", TEXT, FACE, "Stop cancels the CSS fetch", solid_only=True)
    expect_text(stopped, area, "Second page", TEXT, FIELD,
                "the previous page stays after a cancelled stylesheet fetch", which="title", solid_only=True)


def webview_e5_floats(s, hostport):
    """Text around floats (docs/desktop/WEBVIEWER_ENGINE.md#floats): the text
    inside a float and the text that wraps beside one are both painted; then
    positioned text (#positioning), a relative inline and an absolute box;
    then a box whose overflow clips the lines past its bottom (#overflow)."""
    s.qmp.tap("tab", pause=1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, "/e5-float-text.html")
    s.qmp.tap("ret", pause=6.0)
    page = s.shot("webview-e5-floats")
    area = (0, 0, *page.size)
    expect_text(page, area, "hello world", TEXT, FIELD, "the text inside a float", solid_only=True)
    expect_text(page, area, "aaaa bbbb", TEXT, FIELD, "the text beside a float", solid_only=True)
    s.qmp.tap("tab", pause=1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, "/e5-position-text.html")
    s.qmp.tap("ret", pause=6.0)
    page = s.shot("webview-e5-positioned")
    expect_text(page, area, "bbbb", TEXT, FIELD, "a relative inline", solid_only=True)
    expect_text(page, area, "hello", TEXT, FIELD, "an absolute box in its containing block's corner",
                solid_only=True)
    s.qmp.tap("tab", pause=1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, "/e5-overflow.html")
    s.qmp.tap("ret", pause=6.0)
    page = s.shot("webview-e5-overflow")
    expect_text(page, area, "a link", TEXT, (221, 221, 221), "the first line of a clipped box", solid_only=True)
    if find_text(page, area, "than fit", TEXT, (221, 221, 221), solid_only=True)[0] is not None:
        raise Failure("overflow: hidden did not clip the lines past its box")


def webview_e6_tables(s, hostport):
    """Tables (docs/desktop/WEBVIEWER_ENGINE.md#tables): text in cells with
    a background of their own, in cells over a row's background, and in a
    cell that spans both columns."""
    s.qmp.tap("tab", pause=1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, "/e6-table-cells.html")
    s.qmp.tap("ret", pause=6.0)
    page = s.shot("webview-e6-tables")
    area = (0, 0, *page.size)
    expect_text(page, area, "north", TEXT, (255, 255, 204), "a cell's own background", solid_only=True)
    expect_text(page, area, "east", TEXT, (204, 255, 204), "a row's background under its cell", solid_only=True)
    expect_text(page, area, "wide cell", TEXT, FIELD, "a cell spanning two columns", solid_only=True)


def count_colour(image, area, colour):
    """How many pixels of `area` are exactly `colour`."""
    x, y, width, height = area
    region = image.crop((x, y, x + width, y + height)).convert("RGB")
    return sum(1 for value in region.getdata() if value == colour)


def webview_e6_images(s, hostport):
    """Images (docs/desktop/WEBVIEWER_ENGINE.md#images): a page whose picture
    stalls is shown at once, with its alt text and the pictures that did
    arrive, a GIF's first frame among them; then a page of PNG pictures in a table, beside floats and in
    blocks, painted at their sizes -- loading it while the stalled picture
    is still pending proves the worker drops it."""
    s.qmp.tap("tab", pause=1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, "/e6-image-stall.html")
    s.qmp.tap("ret", pause=8.0)
    page = s.shot("webview-e6-image-stall")
    area = (0, 0, *page.size)
    expect_text(page, area, "still waiting", TEXT, FIELD, "the alt text of a picture that stalls", solid_only=True)
    if count_colour(page, area, (40, 160, 60)) < 200:
        raise Failure("the picture that arrived beside a stalled one was not painted")
    # A GIF through libnsgif: its first frame is yellow, its second cyan.
    if count_colour(page, area, (250, 220, 20)) < 300:
        raise Failure("the GIF's first frame was not painted")
    if count_colour(page, area, (20, 220, 250)) > 0:
        raise Failure("a GIF showed a frame other than its first")
    s.qmp.tap("tab", pause=1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, "/e6-images.html")
    s.qmp.tap("ret", pause=10.0)
    page = s.shot("webview-e6-images")
    # Each picture is its colour with a black frame and a white diagonal:
    # the logo alone leaves over 4000 orange pixels.
    for colour, least, what in (((230, 140, 30), 4000, "the orange logo and its copies"),
                                ((40, 80, 200), 1000, "the blue pictures"),
                                ((200, 50, 40), 2000, "the red pictures"),
                                ((120, 60, 170), 1200, "the purple side picture")):
        found = count_colour(page, area, colour)
        if found < least:
            raise Failure("%s: %d pixels painted, at least %d expected" % (what, found, least))


def webview_e7_scripts(s, hostport):
    """Exercises default-on isolated scripting, callbacks, blocklist and recovery."""
    def focus_address():
        bar = s.shot("webview-e7-address")
        at = expect_text(bar, (0, 0, *bar.size), "Address", TEXT, FACE, "address field", solid_only=True)
        s.qmp.move_to(at[0] + 110, at[1] + 4)
        s.qmp.click()
        s.qmp.chord("ctrl", "a")

    def open_page(path):
        focus_address()
        type_http_url(s, hostport, path)
        s.qmp.tap("ret")

    def trust_command(text):
        bar = s.shot("webview-e7-menu-bar")
        at = expect_text(bar, (0, 0, *bar.size), "View", TEXT, FACE, "View menu", solid_only=True)
        s.qmp.move_to(at[0] + 6, at[1] + 5)
        s.qmp.click()
        _, at = wait_for_text(s, "webview-e7-menu", text, "enabled origin script command", 12)
        s.qmp.move_to(at[0] + 10, at[1] + 6)
        s.qmp.click()

    # E8: with the engine isolated in the content process, remote origins run
    # scripts by default without an upfront allow grant.
    open_page("/e7-script.html")
    loaded, at = wait_for_text(s, "webview-e7-timer", "Run click handler",
                              "script page link", 20, LINK, FIELD)
    loaded, _ = wait_for_text(s, "webview-e7-timer", "Timer fired", "interval callback", 20, TEXT, FIELD)
    expect_text(loaded, (0, 0, *loaded.size), "Script loaded", TEXT, FIELD,
                "DOMContentLoaded updated the DOM", which="title", solid_only=True)
    if find_text(loaded, (0, 0, *loaded.size), "Scripting disabled", TEXT, FIELD, solid_only=True)[0] is not None:
        raise Failure("a script-enabled page displayed noscript")
    s.qmp.move_to(at[0] + 10, at[1] + 4)
    s.qmp.click()
    wait_for_text(s, "webview-e7-click", "Click handled", "click callback prevented navigation", 20, TEXT, FIELD)

    open_page("/e7-memory.html")
    capped, _ = wait_for_text(s, "webview-e7-memory", "A page script reported an error.",
                              "the content process rejected excess allocation", 20)
    expect_text(capped, (0, 0, *capped.size), "Two buffers allocated", TEXT, FIELD,
                "the content process stopped before the third allocation", solid_only=True)

    open_page("/e7-loop.html")
    halted, _ = wait_for_text(s, "webview-e7-limit", "Script stopped: execution limit exceeded.",
                              "loop interrupted in the content process", 20)
    expect_text(halted, (0, 0, *halted.size), "Document still visible", TEXT, FIELD,
                "page rendered after interrupting the loop", which="title", solid_only=True)

    open_page("/e7-script.html")
    wait_for_text(s, "webview-e7-recovered", "Timer fired", "a new page runs scripts after the timeout", 20, TEXT, FIELD)
    trust_command("Block scripts from this origin")
    blocked, _ = wait_for_text(s, "webview-e7-revoked", "Scripting disabled",
                               "blocking the origin reloads with noscript", 20, TEXT, FIELD)
    expect_text(blocked, (0, 0, *blocked.size), "Before scripting", TEXT, FIELD,
                "blocked origin script stayed off", which="title", solid_only=True)
    trust_command("Allow scripts from this origin")
    wait_for_text(s, "webview-e7-reallowed", "Timer fired",
                  "re-allowing the origin reloads with scripts", 20, TEXT, FIELD)

    s.open_console()
    html = "<p>Before</p><script>document.body.textContent=730241859</script>"
    s.qmp.type_line(f'echo "{html}" > /users/user/e7-local.html; exit')
    s.qmp.tap("ret", pause=3.0)
    focus_address()
    s.qmp.type_line("file:///users/user/e7-local.html")
    s.qmp.tap("ret")
    wait_for_text(s, "webview-e7-local", "730241859",
                  "local files run scripts in the content process", 20, TEXT, FIELD)


def webview_e8_content_process(s, hostport):
    """E8: content process crash and hang leave Web Viewer open; Reload recovers."""
    def focus_address():
        bar = s.shot("webview-e8-address")
        at = expect_text(bar, (0, 0, *bar.size), "Address", TEXT, FACE, "address field", solid_only=True)
        s.qmp.move_to(at[0] + 110, at[1] + 4)
        s.qmp.click()
        s.qmp.chord("ctrl", "a")

    focus_address()
    type_http_url(s, hostport, "/index.html")
    s.qmp.tap("ret")
    wait_for_text(s, "webview-e8-before-crash", "It works over HTTP",
                  "page rendered before content crash", 20, TEXT, FIELD, which="title")

    # Fault the content process: Web Viewer stays open with the error page.
    focus_address()
    s.qmp.type_line("about:crash")
    s.qmp.tap("ret")
    crashed, _ = wait_for_text(s, "webview-e8-crashed", "The content process stopped unexpectedly.",
                               "error page after content crash", 20, TEXT, FIELD)
    expect_text(crashed, (0, 0, *crashed.size), "This page could not be displayed", TEXT, FIELD,
                "crash error heading", which="title", solid_only=True)
    hint_at = expect_text(crashed, (0, 0, *crashed.size), "Click Reload or press F5 to try again.",
                          TEXT, FIELD, "crash error hint", solid_only=True)
    reload_at = expect_text(crashed, (0, hint_at[1] + 16, crashed.size[0], crashed.size[1]),
                            "Reload", TEXT, FACE, "error page Reload button", solid_only=True)
    s.qmp.move_to(reload_at[0] + 10, reload_at[1] + 4)
    s.qmp.click()
    wait_for_text(s, "webview-e8-reloaded", "It works over HTTP",
                  "Reload respawned the content process and brought the page back", 20,
                  TEXT, FIELD, which="title")

    # Hang the content process: watchdog kills it after 5 s and shows error page.
    focus_address()
    s.qmp.type_line("about:hang")
    s.qmp.tap("ret")
    hung, _ = wait_for_text(s, "webview-e8-hung", "The content process stopped responding.",
                            "error page after content hang watchdog", 25, TEXT, FIELD)
    expect_text(hung, (0, 0, *hung.size), "This page could not be displayed", TEXT, FIELD,
                "hang error heading", which="title", solid_only=True)
    s.qmp.tap("f5")
    wait_for_text(s, "webview-e8-hung-reloaded", "It works over HTTP",
                  "F5 respawned the content process after a hang", 20,
                  TEXT, FIELD, which="title")


def wait_for_text(s, name, text, label, timeout, colour=None, background=None, which="body"):
    """Shots until `text` is drawn (TEXT on FACE unless told), or fails."""
    deadline = time.time() + timeout
    while True:
        image = s.shot(name)
        origin = find_text(image, (0, 0, *image.size), text, colour or TEXT, background or FACE,
                           which=which, solid_only=True)[0]
        if origin is not None:
            return image, origin
        if time.time() >= deadline:
            expect_text(image, (0, 0, *image.size), text, colour or TEXT, background or FACE, label,
                        which=which, solid_only=True)
        time.sleep(3.0)


def start_download(s, hostport, path, name):
    """Asks the page window for `path`; Save As offers `name`; Enter saves it."""
    s.qmp.tap("tab", pause=1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, path)
    s.qmp.tap("ret", pause=4.0)
    ask = s.shot("webview-d1-save-as")
    expect_text(ask, (0, 0, *ask.size), name, TEXT, FIELD, "Save As suggesting %s" % name, solid_only=True)
    s.qmp.tap("ret", pause=3.0)


def webview_downloads(s, hostport):
    """D1 (docs/desktop/WEBVIEWER.md#downloads): files are saved, not shown.

    A slow file downloads in the modeless download window while the page
    window, clicked, loads another page; the 3 MiB attachment arrives under
    the server's name; Esc cancels a download; one cut short fails. What is
    on the disk is checked at the end of the scenario (check_downloads_on_disk).
    """
    full = (0, 0, 1280, 800)
    start_download(s, hostport, "/slow.bin", "slow.bin")
    running = s.shot("webview-d1-running")
    expect_text(running, full, "Saving slow.bin from 10.0.2.2", TEXT, FACE, "the download window",
                solid_only=True)
    expect_text(running, full, "Cancel", TEXT, FACE, "the download's Cancel", solid_only=True)
    address = expect_text(running, full, "Address", TEXT, FACE, "the address label", solid_only=True)
    s.qmp.move_to(address[0] + 160, address[1] + 6)
    s.qmp.click()
    time.sleep(1.0)
    s.qmp.chord("ctrl", "a")
    type_http_url(s, hostport, "/second.html")
    s.qmp.tap("ret", pause=5.0)
    both = s.shot("webview-d1-page-while-downloading")
    expect_text(both, full, "Second page", TEXT, FIELD, "a page loaded while the download runs",
                which="title", solid_only=True)
    expect_text(both, full, "copied", TEXT, FACE, "the download still running beside it", solid_only=True)
    done, _ = wait_for_text(s, "webview-d1-complete", "Download complete: slow.bin",
                            "the slow download completing", 60.0)
    expect_text(done, full, "Open Folder", TEXT, FACE, "Open Folder once complete", solid_only=True)
    close = expect_text(done, full, "Close", TEXT, FACE, "the download window's Close", solid_only=True)
    s.qmp.move_to(close[0] + 8, close[1] + 6)
    s.qmp.click()
    time.sleep(1.5)

    start_download(s, hostport, "/blob-attachment", "savanxp blob.bin")
    wait_for_text(s, "webview-d1-blob", "Download complete: savanxp blob.bin",
                  "the 3 MiB attachment completing", 120.0)
    s.qmp.tap("esc", pause=1.5)

    start_download(s, hostport, "/cancel.bin", "cancel.bin")
    s.qmp.tap("esc", pause=3.0)
    cancelled = s.shot("webview-d1-cancelled")
    if find_text(cancelled, full, "Saving cancel.bin from", TEXT, FACE, solid_only=True)[0] is not None:
        raise Failure("Esc did not cancel the download and close its window")

    start_download(s, hostport, "/short.bin", "short.bin")
    failed, _ = wait_for_text(s, "webview-d1-truncated", "Download failed: short.bin",
                              "a download cut short failing", 40.0)
    expect_text(failed, full, "dropped before the page ended", TEXT, FACE, "why it failed", solid_only=True)
    s.qmp.tap("esc", pause=1.5)


def check_downloads_on_disk():
    """Reads the guest's disk back: the downloads are byte-exact, and nothing
    cancelled, cut short or abandoned left a file or a .part behind."""
    import hashlib
    import shutil
    import subprocess
    import tempfile
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from http_fixture import BLOB_SHA256, blob_bytes
    from webview_http_server import DOWNLOAD_SLOW_SIZE

    disk = os.environ.get("SAVANXP_SHOOT_DISK")
    cli = os.environ.get("SAVANXP_SXFS_CLI")
    if not disk or not cli:
        raise Failure("the downloads cannot be checked: no SAVANXP_SHOOT_DISK/SAVANXP_SXFS_CLI (run tools/shoot.sh)")
    root = tempfile.mkdtemp(prefix="savanxp-downloads-")
    try:
        subprocess.run([cli, "extract", disk, root], check=True, stdout=subprocess.DEVNULL)
        found = {}
        for directory, _, names in os.walk(os.path.join(root, "users")):
            for name in names:
                found.setdefault(name, os.path.join(directory, name))
        blob = found.get("savanxp blob.bin")
        if blob is None or hashlib.sha256(open(blob, "rb").read()).hexdigest() != BLOB_SHA256:
            raise Failure("the 3 MiB download is missing or not byte-exact: %s" % blob)
        slow = found.get("slow.bin")
        if slow is None or open(slow, "rb").read() != blob_bytes()[:DOWNLOAD_SLOW_SIZE]:
            raise Failure("the slow download is missing or not byte-exact: %s" % slow)
        for name in ("cancel.bin", "short.bin", "close.bin"):
            for left in (name, name + ".part"):
                if left in found:
                    raise Failure("a download that did not finish left %s behind" % found[left])
        print("  downloads on disk: byte-exact, nothing left behind")
    finally:
        shutil.rmtree(root, ignore_errors=True)


def type_http_url(s, hostport, path, scheme="http"):
    """Types scheme://hostport/path with the guest's default layout (EN).

    Symbols go through their keys on that layout (see type_text): "/" is the
    slash key, ":" is Shift+semicolon and "-" is the minus key.
    """
    s.qmp.type_text(scheme)
    s.qmp.chord("shift", "semicolon")
    s.qmp.tap("slash", pause=0.12)
    s.qmp.tap("slash", pause=0.12)
    for ch in hostport + path:
        if ch == ".":
            s.qmp.tap("dot", pause=0.2)
        elif ch == ":":
            s.qmp.chord("shift", "semicolon")
        elif ch == "/":
            s.qmp.tap("slash", pause=0.12)
        elif ch == "-":
            s.qmp.tap("minus", pause=0.12)
        else:
            s.qmp.tap(ch, pause=0.12)


def scenario_gears(s):
    """Captura la demo de engranajes: el consumidor del batch 0 de SxGL.

    No asierta pixeles todavia -- lo que hace falta de este escenario hoy es
    MIRAR el resultado, que es la unica forma de ver si el winding, el backface
    culling y el depth test estan del lado correcto. Un rasterizador con el
    culling invertido no falla: dibuja el interior de la pieza, y eso solo se
    nota a ojo.

    Tres capturas: girando, pausada y rotada, porque las flechas mueven la
    camara y ahi es donde se ve si la silueta se arma bien desde otro angulo.
    """
    # Its .sxres shows on the window it opens: the caption and the taskbar
    # button carry the icon and the name the manifest declares.
    s.run("gears")
    time.sleep(3.0)
    s.shot("gears-girando")
    s.qmp.tap("s")                   # pausa: la captura queda estable
    time.sleep(1.0)
    s.shot("gears-pausada")
    for _ in range(6):
        s.qmp.tap("right", pause=0.3)
    time.sleep(1.5)
    s.shot("gears-rotada")


def scenario_nightwood(s):
    """Nightwood, the SUN game on SxGL: the title, a few steps into the forest,
    and the still pose with the Warden in view.

    Like gears this is for looking: winding, the flashlight's beam, the fog
    and the glow of the eyes are judged by eye. The logic and a rendered frame
    are asserted by nightwood-smoke.
    """
    s.run("nightwood", wait=15)
    time.sleep(3.0)
    s.shot("nightwood-title")
    s.qmp.tap("ret")
    time.sleep(2.0)
    s.qmp.key("w", True)
    time.sleep(2.5)
    s.qmp.key("w", False)
    s.qmp.key("left", True)
    time.sleep(1.0)
    s.qmp.key("left", False)
    time.sleep(1.0)
    s.shot("nightwood-forest")
    # Mouse look: the pointer is captured while playing, so relative motion
    # turns the head and the cursor stays hidden.
    if s.qmp.abs_pointer:
        s.qmp.move_to(400, 400)
        s.qmp.move_to(700, 400)
    else:
        for _ in range(30):
            s.qmp._rel_step(10, 0)
    time.sleep(1.0)
    s.shot("nightwood-mouselook")
    s.qmp.tap("esc")
    time.sleep(1.0)
    s.shot("nightwood-paused")
    s.qmp.tap("esc")
    time.sleep(0.5)
    s.qmp.tap("esc")
    time.sleep(2.0)
    s.run("nightwood --still", wait=15)
    time.sleep(3.0)
    s.shot("nightwood-warden")


def scenario_spin(s):
    """Carga que SI satura el pipeline: el cliente dibuja sin esperar la entrada.

    bench y saturate resultaron limitados por la entrada -- un frame por tecla
    o por comando QMP -- y con windowd ocioso la mayor parte de cada frame no
    distinguen un pipeline rapido de uno lento. Aca Gfx Demo entra en su modo
    automatico (tecla S): la caja avanza en cada vuelta y gfx_present_region
    bloquea hasta que el compositor consumio el frame anterior, asi que los
    fps son el techo del camino de display y nada mas.
    """
    s.run("gfxdemo")
    s.qmp.tap("s")                   # modo automatico: encendido
    time.sleep(20.0)
    s.qmp.tap("s")                   # apagado: la sesion vuelve a quedar quieta
    time.sleep(4.0)                  # la ultima linea de stats sale cada 2 s
    s.shot("spin-final")


def scenario_ccleste(s):
    """Celeste Classic: el port completo sobre el escritorio de verdad.

    Necesita el port y sus assets instalados. Se abre por el launcher, que es
    el unico camino que da una superficie de cliente al compositor, y con
    launch_flags=fullscreen la ventana sale al tamano de la presentacion.

    Lo que hay que mirar: la pantalla de titulo dibujada con la hoja de tiles y
    la fuente del port, escalada por entero y centrada, y la paleta PICO-8 de 16
    colores. Despues se entra a la habitacion para comprobar que el mapa, las
    colisiones y el fondo ya estan.
    """
    s.open_ccleste()
    s.shot("ccleste-titulo")
    # La pantalla de titulo se descarta con jump o dash (celeste.c, is_title),
    # no con Enter: el mismo prompt "x+c" que dibuja arriba es el que dice que
    # tecla apretar. Z es jump.
    s.qmp.tap("z", pause=3.0)
    s.shot("ccleste-habitacion")
    # Un salto a la derecha pega contra la pared de la habitacion, que es donde
    # el dash tiene que dejar al personaje pegado sin atravesarla.
    s.qmp.tap("right", pause=1.0)
    s.qmp.tap("x", pause=1.0)
    s.shot("ccleste-dash")


def scenario_mediaplayer_fullscreen(s):
    """Fullscreen hides chrome and controls, then restores window geometry."""
    from PIL import Image

    icon_dir = Path(__file__).resolve().parents[1] / "subsystems/posix/userland/mediaplayer/icons"
    templates = {}
    for name in ("view-fullscreen", "audio-volume-high"):
        with Image.open(icon_dir / (name + ".png")) as source:
            icon = source.convert("RGBA")
            template = Image.new("RGB", icon.size, FACE)
            template.paste(icon, mask=icon.getchannel("A"))
            templates[name] = list(template.getdata())

    def control_icon(image, name="view-fullscreen"):
        # Match the entire glyph AND its transparent background on the button
        # face, so solid black video cannot impersonate an icon.
        expected = templates[name]
        pixels = image.load()
        for y in range(image.height - 15):
            for x in range(image.width - 15):
                if pixels[x, y] != expected[0] or pixels[x + 2, y + 2] != expected[34]:
                    continue
                if all(pixels[x + i % 16, y + i // 16] == color
                       for i, color in enumerate(expected)):
                    return x, y
        return None

    s.open_mediaplayer()
    image = s.shot("player-window")
    origin = control_icon(image)
    if origin is None:
        raise Failure("Media Player has no fullscreen icon button")
    volume = control_icon(image, "audio-volume-high")
    if volume is None or origin[0] <= volume[0] + 16 + 80 or origin[1] != volume[1]:
        raise Failure("fullscreen icon is not to the right of the volume control")

    def fullscreen(label):
        time.sleep(2)
        image = s.shot(label)
        if control_icon(image) is not None:
            raise Failure("fullscreen still shows playback controls")
        for x, y in ((0, 0), (image.width - 1, 0),
                     (0, image.height - 1), (image.width - 1, image.height - 1)):
            expect_pixel(image, x, y, (0, 0, 0), "fullscreen covers desktop and frame")

    def restored(label):
        time.sleep(2)
        image = s.shot(label)
        if control_icon(image) != origin:
            raise Failure("fullscreen did not restore window geometry and controls")
        expect_taskbar_present(image, "taskbar restored after fullscreen")

    s.qmp.move_to(origin[0] + 8, origin[1] + 8)
    s.qmp.click()
    # Keep the cursor off the icon that must be compared after restoration.
    s.qmp.move_to(image.width // 2, image.height // 2)
    fullscreen("player-button-fullscreen")
    s.qmp.tap("esc")
    restored("player-escape-restored")
    s.qmp.tap("f11")
    fullscreen("player-f11-fullscreen")
    s.qmp.tap("f11")
    restored("player-f11-restored")
    s.qmp.tap("f11")
    fullscreen("player-before-dialog")
    s.qmp.tap("o")
    time.sleep(1)
    s.qmp.tap("esc")
    fullscreen("player-dialog-cancelled")
    s.qmp.tap("esc")
    restored("player-dialog-restored")

    # The port supplies this 4:3 clip; verify actual scaled pixels and bars.
    s.qmp.tap("o")
    time.sleep(1)
    s.qmp.chord("ctrl", "a")
    s.qmp.type_line("/media/clip.mjpeg")
    s.qmp.tap("ret")
    time.sleep(4)
    s.qmp.tap("f11")
    fullscreen("player-video-fullscreen")
    image = s.shot("player-video-aspect")
    expected_width = image.height * 4 // 3
    left = (image.width - expected_width) // 2
    y = image.height // 2
    expect_pixel(image, left - 4, y, (0, 0, 0), "left pillarbox")
    expect_pixel(image, left + expected_width + 4, y, (0, 0, 0), "right pillarbox")
    if image.getpixel((left + 12, y)) == (0, 0, 0):
        raise Failure("decoded video does not fill its fullscreen aspect rectangle")
    s.qmp.tap("esc")
    time.sleep(2)
    image = s.shot("player-video-restored")
    if control_icon(image) is None:
        raise Failure("video controls did not return")


def scenario_mediaplayer_unavailable(s):
    """The player without its engine opens a window and says why.

    The verdict that it survived is the WM's list: the player's window is a
    task and it is not hung (tasklist). What the window says is only on
    screen, so its two lines are the drawing check; the same message on
    stdout, without a window, is mediaplayer-nolib.
    """
    s.open_mediaplayer()
    text = s.query("tasklist")
    players = [words for title, words in parse_tasklist(text) if title == "Media Player"]
    if len(players) != 1:
        raise Failure("tasklist does not list one Media Player window:\n" + text)
    if "not-responding" in players[0]:
        raise Failure("the player without its engine is not responding")
    image = s.shot("mediaplayer-no-engine")
    area = (0, 0, image.width, image.height)
    # The warning is g.message, painted red on the video area's black
    # (gfx_rgb(230, 120, 110) in mediaplayer.c), not the toolkit's text colour.
    WARNING = (230, 120, 110)
    expect_text(
        image, area, "libffmpeg", WARNING, (0, 0, 0),
        "the warning names the missing library",
    )
    expect_text(
        image, area, "reproduccion", WARNING, (0, 0, 0),
        "the warning says there is no playback engine",
    )


def _wav_left(path):
    """Canal izquierdo del PCM crudo que graba QEMU (`-audiodev wav`).

    QEMU escribe el header al abrir y lo finaliza al cerrar, asi que cuando el
    runner todavia no mato la VM el archivo no esta cerrado y `wave` lo rechaza:
    se busca el chunk 'data' a mano en vez de confiar en el tamano declarado.
    Devuelve None si el archivo no esta.
    """
    import array
    try:
        blob = Path(path).read_bytes()
    except OSError:
        return None
    marker = blob.find(b"data")
    pcm = blob[marker + 8:] if marker >= 0 else blob[44:]
    samples = array.array("h")
    samples.frombytes(pcm[: len(pcm) // 2 * 2])
    return samples[0::2]


def _wav_signal(path, seconds=8.0, rate=48000, window_s=0.25):
    """Mayor RMS por ventana en la cola del WAV que graba QEMU."""
    left = _wav_left(path)
    if left is None:
        return None
    span = int(rate * seconds)
    tail = left[-span:] if len(left) > span else left
    window = max(1, int(rate * window_s))
    best = 0.0
    for start in range(0, max(0, len(tail) - window), window):
        seg = tail[start:start + window]
        if not seg:
            continue
        mean = sum((x / 32768.0) ** 2 for x in seg) / len(seg)
        best = max(best, mean ** 0.5)
    return best


def _wav_residue_s(path, seconds=6.0, rate=48000, window_s=0.02, min_crossings=8):
    """Cuanto sigue sonando DESPUES de la ultima musica real, en segundos.

    Un cliente vivo manda musica que se mueve: sus ventanas cruzan por cero. Lo
    que deja un cliente que se fue no: el demonio repite el ultimo frame (PLC),
    o sea una meseta constante, y despues silencio exacto. El residuo es la
    distancia entre la ultima ventana con movimiento y el ultimo sample no nulo
    -- exactamente lo que el demonio sigue inventando para un stream muerto, que
    no es musica de nadie. Devuelve None si no hay WAV.
    """
    left = _wav_left(path)
    if left is None:
        return None
    span = int(rate * seconds)
    tail = left[-span:] if len(left) > span else left
    window = max(1, int(rate * window_s))
    last_active = 0
    for start in range(0, len(tail), window):
        seg = tail[start:start + window]
        if not seg:
            continue
        crossings = 0
        previous = seg[0]
        for value in seg[1:]:
            if (value < 0) != (previous < 0):
                crossings += 1
            previous = value
        if crossings >= min_crossings:
            last_active = start + len(seg)
    last_nonzero = 0
    for index in range(len(tail) - 1, -1, -1):
        if tail[index] != 0:
            last_nonzero = index + 1
            break
    return (last_nonzero - last_active) / float(rate)


def wait_xash3d_swatches(s, name, colors):
    row = bytes(3 * 32).join(bytes(color) * 64 for color in colors)
    deadline = time.monotonic() + 25
    while time.monotonic() < deadline:
        image = s.shot(name)
        offset = image.tobytes().find(row)
        if offset >= 0 and offset % 3 == 0:
            y, x = divmod(offset // 3, image.width)
            region = image.crop((x, y, x + 256, y + 64))
            if region.tobytes() == row * 64:
                return
        time.sleep(1)
    raise Failure("%s: ref_soft did not paint the expected color swatches" % name)


def scenario_xash3d_renderer(s):
    """Check ref_soft pixels and POSIX pointer capture on the composited desktop."""
    s.run("/bin/xash3d-refprobe --capture", wait=0)
    # ref_soft quantizes RGB to five red, six green and five blue bits before blitting.
    red, green, blue = (222, 0, 0), (0, 223, 0), (0, 0, 222)
    wait_xash3d_swatches(s, "xash3d-renderer", (red, green, blue))
    print("  ref_soft: verified red, green and blue swatches and black spacing")

    s.qmp._rel_step(40, -24)
    s.qmp.click()
    s.qmp.wheel(1)
    s.qmp.tap("m")
    wait_xash3d_swatches(s, "xash3d-captured-motion", (blue, green, red))
    print("  POSIX capture: verified relative motion, button and wheel after reading keys")


def scenario_doom(s):
    """DoomGeneric sobre el escritorio real: entra al juego, suena y se cierra.

    Necesita el port y su WAD instalados. Se abre por el launcher, que es el
    unico camino que da una superficie de cliente al compositor. Lo que se
    afirma es la MUSICA, y no se puede ver en una captura: el nivel 1 arranca
    D_E1M1, que el port renderiza con libsxmidi y suena en loop. La evidencia es
    el WAV que graba QEMU, asi que un port que dibuja pero no suena falla aca.

    Y despues se cierra la ventana con Alt+F4, que es el camino del usuario: el
    WM le manda el pedido de cierre y mata al cliente con SIGKILL, asi que no hay
    apagado ordenado de nadie y lo unico que puede acortar la cola es el demonio
    de audio. El WAV tiene que quedar en silencio apenas se va la ultima musica;
    lo que suene despues de eso es audio que ya nadie pidio.
    """
    s.open_doom()
    s.shot("doom-titulo")
    # Enter abre el menu; otro confirma New Game; para Doom 1 quedan el episodio
    # y la dificultad. Cuatro Enter dejan el nivel cargando con su musica.
    for _ in range(4):
        s.qmp.tap("ret", pause=1.5)
    time.sleep(20)
    s.shot("doom-nivel")

    wav = Path(s.out).resolve().parent.parent / "doom-music.wav"
    level = _wav_signal(wav)
    if level is None:
        raise Failure(
            "no quedo el WAV de QEMU en %s: sin el no hay forma de afirmar que "
            "la musica suena" % wav
        )
    if level < 0.01:
        raise Failure(
            "the port is silent: the highest RMS of the last 8 s is %.4f; the "
            "WAV exists and is silent. This scenario needs the DoomGeneric "
            "port installed and a WAD in /games/doom." % level
        )
    print("  musica: RMS %.4f en la cola de %s" % (level, wav.name))

    s.qmp.chord("alt", "f4")
    time.sleep(4.0)
    s.shot("doom-cerrado")

    residue = _wav_residue_s(wav)
    if residue is None:
        raise Failure("el WAV %s desaparecio entre la musica y el cierre" % wav)
    print("  cierre: %.3f s de audio despues de la ultima musica" % residue)
    if residue > 0.15:
        raise Failure(
            "el audio sigue %.3f s despues de cerrar la ventana (tope 0.15 s): "
            "el demonio arrastra el stream de un cliente que ya no existe." % residue
        )


def find_caption(image, text):
    """Origin of `text` drawn in TEXT on FACE, matching the background too.

    The body font is one-bit, so find_text alone also matches any solid black
    area -- a game's HUD behind a dialog. This compares every pixel of the
    text's box, the face colour between the strokes included.
    """
    pattern = glyphs.render(fonts()["body"],0,0,text,TEXT,FACE,(0,0,1 << 20,1 << 20))
    right = max(dx for dx,_ in pattern)+1
    bottom = max(dy for _,dy in pattern)+1
    cells = [((dx,dy),pattern.get((dx,dy),FACE)) for dy in range(bottom) for dx in range(right)]
    # Check the background cells first: in a black area they fail at once.
    cells.sort(key=lambda cell: cell[1] != FACE)
    first = min(pattern, key=lambda k: (k[1],k[0]))
    width,height = image.size
    pixels = image.load()
    for y in range(height-bottom):
        for x in range(width-right):
            if pixels[x,y] != TEXT:
                continue
            ox,oy = x-first[0],y-first[1]
            if ox < 0 or oy < 0:
                continue
            if all(pixels[ox+dx,oy+dy] == colour for (dx,dy),colour in cells):
                return ox,oy
    return None


def open_sound_sheet(s, name, launch=None):
    """Open the Sound property sheet and return its content origin.

    The "Device volume" caption on the Volume page is drawn at content
    (24,87); every other coordinate in the Sound scenarios is relative to it.
    `launch` opens the sheet some other way than the console.
    """
    if launch is None:
        s.run("sound.sxe")
    else:
        launch()
    s.qmp.move_to(1000,120)
    for _ in range(15):
        time.sleep(1.0)
        image = s.shot(name)
        anchor = find_caption(image,"Device volume")
        if anchor is not None:
            return anchor[0]-24,anchor[1]-87
    raise Failure("Sound did not open (%s)" % name)


def sound_tab(s, x, y, label, rel_from=None):
    """Click a tab of the Sound sheet. The labels sit in content row y8..31.

    With `rel_from` the pointer walks there in small relative steps from that
    known position, which is fast enough to use while a 3 s test is playing.
    """
    image = s.shot("sound-tabs-"+label.lower())
    origin = find_text(image,(x+8,y+8,x+432,y+32),label,TEXT,FACE)[0]
    if origin is None:
        raise Failure("Sound has no %s tab" % label)
    target = (origin[0]+8,origin[1]+5)
    if rel_from is None or s.qmp.abs_pointer:
        s.qmp.move_to(*target)
    else:
        dx,dy = target[0]-rel_from[0],target[1]-rel_from[1]
        while dx or dy:
            sx = max(-60,min(60,dx)); sy = max(-60,min(60,dy))
            s.qmp._rel_step(sx,sy); dx -= sx; dy -= sy
    s.qmp.click()
    return target


def sound_app_row(image, x, y, name):
    """Origin of an application row in the Applications page list, or None."""
    for foreground,background in ((TEXT,FIELD),(SELECT_TEXT,SELECT)):
        origin = find_text(image,(x+20,y+63,x+420,y+213),name,foreground,background)[0]
        # White glyph pixels alone can also match an empty white field.
        # A selected row must have the blue selection background as well.
        if origin is not None and (foreground != SELECT_TEXT or
                image.getpixel((origin[0]-2,origin[1]+3)) == SELECT):
            return origin
    return None


def scenario_audio_ports_offline(s):
    """Exercise the installed external binaries, with no network fallback.

    Each game must reach the mixer (the snapshot Sound shows, read with
    `volume list` through the native port) as the only playback client, and
    produce actual output, measured in QEMU's WAV. This catches old embedded
    UDP-only SDK runtimes, which play nothing without a NIC.
    """
    wav = Path(s.out).resolve().parent.parent / "audio-ports-offline.wav"

    def check_port(name):
        _, streams, _ = audio_state(s)
        if name not in streams:
            raise Failure("installed %s is absent from the mixer without a NIC: %s" % (name, sorted(streams)))
        if len(streams) != 1:
            raise Failure("only the real external port should be a playback client: %s" % sorted(streams))
        time.sleep(5.0)
        level = _wav_signal(wav)
        if level is None or level < 0.001:
            raise Failure("installed %s has no audible PCM without a NIC: RMS %s" % (name,level))
        print("  offline %s: in the mixer, captured RMS %.4f" % (name,level))
        # The game has the keyboard again only once it is clicked.
        s.qmp.move_to(640,400)
        s.qmp.click()
        s.qmp.chord("alt","f4")
        time.sleep(3.0)

    s.open_doom()
    for _ in range(4):
        s.qmp.tap("ret",pause=1.5)
    time.sleep(10.0)
    check_port("doomgeneric")
    s.open_ccleste()
    s.qmp.tap("z",pause=3.0)
    check_port("ccleste")
    s.shot("offline-ports-closed")


def audio_state(s, extra="", streams_too=True):
    """The master and every mixer stream, asked of the system in one query.

    `volume` prints the kernel's master level and mute; `volume list` the
    daemon's snapshot through its native port, which needs no NIC. Returns
    (master, streams, extra lines): master as {"volume": int, "muted": bool,
    "input": {"volume", "muted", "peak", "capturing"} where there is one},
    streams as {name: {"volume", "muted", "peak", "pid"}} and the output of
    `extra`, a command run in the same query. Without `streams_too` the
    streams are not listed, which leaves room in sh's 255 characters.
    """
    text = s.query("echo M; volume" + ("; echo S; volume list" if streams_too else "") +
                   ("; echo X; " + extra if extra else ""))
    sections, current = {}, None
    for line in text.split("\n"):
        if line in ("M", "S", "X"):
            current = sections.setdefault(line, [])
        elif current is not None:
            current.append(line)
    master = {}
    for line in sections.get("M", []):
        if line.startswith("volume: "):
            master["volume"] = int(line.split()[1])
        elif line.startswith("muted: "):
            master["muted"] = line.split()[1] == "yes"
        elif line.startswith("input: "):
            fields = line.split()
            left, right = fields[4].split("/")
            master["input"] = {"volume": int(fields[1]), "muted": fields[2] == "muted",
                               "peak": (int(left), int(right)), "capturing": fields[5] == "capturing"}
    streams = {}
    for line in sections.get("S", [])[1:]:
        fields = line.split(None, 5)
        if len(fields) == 6 and fields[0].isdigit():
            left, right = fields[4].split("/")
            streams[fields[5]] = {"volume": int(fields[2]), "muted": fields[3] == "yes",
                                  "peak": (int(left), int(right)), "pid": fields[1]}
    if "volume" not in master or "muted" not in master:
        raise Failure("volume did not report the master: %s" % sections.get("M"))
    print("  audio: master %s, streams %s" % (master, {name: (st["volume"], st["muted"], st["peak"])
                                                         for name, st in streams.items()}))
    return master, streams, sections.get("X", [])


def start_two_tones(s, volume):
    """Starts the ToneA and ToneB sources, in that order.

    The lists show streams in the order their clients reached audiod, and two
    programs `start`ed back to back race for it. The second starts once audiod
    logged the first one's connection.
    """
    if s.serial is None:
        raise Failure("the tones' order needs the guest serial log")
    marker = "audiod: native client pid"
    def connections():
        with io.open(s.serial, encoding="utf-8", errors="replace") as log:
            return log.read().count(marker)
    s.open_console()
    before = connections()
    s.qmp.type_line("volume %d; volume unmute; start nativetest.sxe audio-source ToneA" % volume)
    s.qmp.tap("ret")
    for _ in range(60):
        if connections() > before:
            break
        time.sleep(0.5)
    else:
        raise Failure("ToneA did not connect to audiod")
    s.qmp.type_line("start nativetest.sxe audio-source ToneB; exit")
    s.qmp.tap("ret")


def scenario_webview_system_dns(s):
    """Check which server Web Viewer actually queries on an RNDIS lease."""
    lease = r"net: DHCP ready 10\.0\.2\.15"
    s.wait_serial(lease, 0, "the startup RNDIS adapter never acquired a lease")
    mark = s.serial_mark()
    s.qmp.cmd("device_del", id="usbrndis")
    s.wait_serial(r"usb: .* removed", mark, "the startup RNDIS adapter was never removed")

    # Give DHCP a DNS address distinct from slirp's usual 10.0.2.3. Capture
    # the browser's question without relying on an upstream DNS response.
    server = "10.0.2.53"
    capture = Path(s.out) / "webview-dns.pcap"
    s.qmp.cmd("netdev_add", type="user", id="webdns", dns=server)
    s.qmp.cmd("object-add", **{
        "qom-type": "filter-dump", "id": "webdns-capture",
        "netdev": "webdns", "file": str(capture),
    })
    mark = s.serial_mark()
    s.qmp.cmd("device_add", driver="usb-net", bus="xhci.0", netdev="webdns", id="webdns-adapter")
    s.wait_serial(lease, mark, "the RNDIS adapter with custom DNS never acquired its lease")
    s.run("webview")
    s.qmp.move_to(520, 259)
    s.qmp.click()
    s.qmp.chord("ctrl", "a")
    type_http_url(s, "webview-system-dns.invalid", "/")
    s.shot("webview-address")
    s.qmp.move_to(902, 259)
    s.qmp.click()

    question = b"\x12webview-system-dns\x07invalid\x00"
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        data = capture.read_bytes()
        # pcap has a 24-byte file header and a 16-byte header per packet.
        endian = "<" if data[:4] in (b"\xd4\xc3\xb2\xa1", b"\x4d\x3c\xb2\xa1") else ">"
        offset = 24
        while offset + 16 <= len(data):
            size = struct.unpack_from(endian + "I", data, offset + 8)[0]
            offset += 16
            frame = data[offset:offset + size]
            offset += size
            # Ethernet / IPv4 / UDP. Only inspect the browser's unique question.
            if len(frame) < 42 or frame[12:14] != b"\x08\x00" or frame[23] != 17:
                continue
            udp = 14 + (frame[14] & 0x0f) * 4
            if frame[udp + 2:udp + 4] == b"\x00\x35" and question in frame[udp + 8:]:
                destination = socket.inet_ntoa(frame[30:34])
                if destination != server:
                    raise Failure("Web Viewer queried %s instead of DHCP DNS %s" % (destination, server))
                print("  Web Viewer sent its DNS question to the DHCP server " + destination)
                return
        time.sleep(0.2)
    s.shot("webview-dns-failure")
    raise Failure("Web Viewer did not send its DNS question")


def scenario_network_tray(s):
    """View the RNDIS lease and keep the popup open through a USB replug."""
    lease = r"net: DHCP ready 10\.0\.2\.15"
    s.wait_serial(lease, 0, "the USB adapter never acquired its startup lease")
    image = s.shot("network-tray")
    width, height = image.size
    box = (width - 220, height - 130, width - 4, height - 28)

    s.qmp.move_to(width - 126, height - 13)
    s.qmp.click()
    s.qmp.move_to(width - 242, height - 150)
    image = s.shot("network-connected")
    expect_pixel(image, width - 123, height - 9, (81, 204, 105), "the network icon marks the connection")
    expect_text(image, box, "Network status", TEXT, FACE, "the tray opens Network status", which="title")
    expect_text(image, box, "Connected", TEXT, FACE, "the popup reports the connection")
    expect_text(image, box, "IPv4: 10.0.2.15", TEXT, FACE, "the popup shows the DHCP address")
    expect_text(image, box, "Gateway: 10.0.2.2", TEXT, FACE, "the popup shows the gateway")

    mark = s.serial_mark()
    s.qmp.cmd("device_del", id="usbrndis")
    s.wait_serial(r"usb: .* removed", mark, "the guest never reported USB removal")
    time.sleep(1.5)
    image = s.shot("network-disconnected")
    expect_pixel(image, width - 125, height - 12, (133, 35, 38), "the network icon marks the missing adapter")
    expect_text(image, box, "No network adapter", TEXT, FACE, "the open popup updates on removal")

    mark = s.serial_mark()
    s.qmp.cmd("device_add", driver="usb-net", bus="xhci.0", netdev="net0", id="usbrndis2")
    s.wait_serial(lease, mark, "the replacement USB adapter never acquired a lease")
    time.sleep(1.5)
    image = s.shot("network-reconnected")
    expect_text(image, box, "Connected", TEXT, FACE, "the open popup updates on reconnect")
    expect_text(image, box, "IPv4: 10.0.2.15", TEXT, FACE, "the popup shows the new lease")


def scenario_volume_popup(s):
    """The tray volume popup lists audiod's native streams and adjusts them.

    Run without a NIC by the volume-popup-offline smoke: the legacy UDP census
    needed a configured IPv4 address, so on a host without a supported NIC the
    popup listed nothing while Sound, on the native port, listed everything.
    Each row shows its process's window icon; the installed Doom provides a
    windowed stream, the two console tones fall back to the generic icon.
    """
    start_two_tones(s, 80)
    time.sleep(5.0)
    s.open_doom()
    for _ in range(4):
        s.qmp.tap("ret",pause=1.5)
    time.sleep(8.0)
    s.qmp.move_to(1208,787)
    s.qmp.click()
    s.qmp.move_to(1000,120)
    time.sleep(2.0)
    image = s.shot("volume-popup")
    anchor = find_caption(image,"Applications")
    if anchor is None:
        raise Failure("the volume popup does not show its Applications section")
    # "Applications" is drawn at popup (10,110).
    x,y = anchor[0]-10,anchor[1]-110
    box = (x,y,x+232,y+284)
    expect_text(image,box,"Output device",TEXT,FACE,"popup names the output device")
    expect_text(image,box,"Default output (AC'97)",(128,128,128),FACE,"popup shows the selected connector")
    expect_text(image,box,"80%",TEXT,FACE,"master slider shows the kernel volume")
    expect_text(image,(x,y+130,x+232,y+170),"ToneA",TEXT,FACE,"first application row")
    expect_text(image,(x,y+170,x+232,y+210),"ToneB",TEXT,FACE,"second application row")
    expect_text(image,(x,y+250,x+232,y+284),"Sound settings...",(0,0,255),FACE,"popup links to Sound")
    expect_text(image,(x,y+210,x+232,y+250),"doomgeneric",TEXT,FACE,"windowed application row")
    # Row icons are drawn at popup (10, row_y-2): Doom's is its window icon.
    from PIL import Image
    doom_icon = Image.open(Path(__file__).resolve().parent.parent/"ports/doomgeneric/overlay/icon.png").convert("RGBA")
    for iy in range(16):
        for ix in range(16):
            red,green,blue,alpha = doom_icon.getpixel((ix,iy))
            if alpha == 255:
                expect_pixel(image,x+10+ix,y+208+iy,(red,green,blue),"Doom row shows Doom's window icon")
    if all(image.getpixel((x+10+ix,y+128+iy)) == FACE for ix in range(16) for iy in range(16)):
        raise Failure("a stream without a window has no icon")
    # The wheel over ToneB's row lowers that stream only, and the speaker
    # glyph beside the device mutes the master. What each did is asked of
    # the system; the query's console closes the popup.
    s.qmp.move_to(x+100,y+176)
    s.qmp.wheel(-2)
    time.sleep(1.5)
    s.shot("volume-popup-wheel")
    s.qmp.move_to(x+19,y+49)
    s.qmp.click()
    s.qmp.move_to(x+150,y+20)
    time.sleep(1.0)
    image = s.shot("volume-popup-muted")
    expect_pixel(image,x+22,y+46,(192,0,0),"muted speaker is crossed out")
    master, streams, _ = audio_state(s)
    if not master["muted"]:
        raise Failure("the popup's speaker did not mute the master")
    if streams.get("ToneB", {}).get("volume") != 90:
        raise Failure("the wheel over ToneB did not lower it to 90: %s" % streams.get("ToneB"))
    if streams.get("ToneA", {}).get("volume") != 100:
        raise Failure("the other application did not keep its level: %s" % streams.get("ToneA"))
    # Open again: the speaker unmutes, and the link opens Sound.
    s.qmp.move_to(1208,787)
    s.qmp.click()
    s.qmp.move_to(1000,120)
    time.sleep(2.0)
    image = s.shot("volume-popup-again")
    if find_caption(image,"Applications") != (x+10,y+110):
        raise Failure("the volume popup did not open again where it was")
    s.qmp.move_to(x+19,y+49)
    s.qmp.click()
    s.qmp.move_to(x+150,y+20)
    time.sleep(1.0)
    s.shot("volume-popup-unmuted")
    s.qmp.move_to(x+190,y+264)
    s.qmp.click()
    s.qmp.move_to(1000,120)
    time.sleep(8.0)
    s.shot("volume-popup-sound")
    # And `volume set` levels a stream by name through the native port.
    master, _, extra = audio_state(s, "tasklist; echo V; volume set ToneB 100; volume list", streams_too=False)
    tasks = extra[:extra.index("V")] if "V" in extra else extra
    after = extra[extra.index("V") + 1:] if "V" in extra else []
    if master["muted"]:
        raise Failure("the popup's speaker did not unmute the master")
    if not any(line.split()[-1:] == ["Sound"] for line in tasks[1:]):
        raise Failure("the popup link did not open Sound: %s" % tasks)
    if not any(line.split()[-1:] == ["ToneB"] and line.split()[2] == "100" for line in after):
        raise Failure("volume set did not bring ToneB back to 100: %s" % after)


def scenario_sound(s):
    """Open Sound from the volume popup and exercise live SUN mixer controls.

    Two sustained SUN sources keep the list and meters observable. Sample-level
    independence is asserted separately by audiod's selftest and nativetest.
    """
    start_two_tones(s, 100)
    time.sleep(5.0)
    s.qmp.move_to(1208,787)
    s.qmp.click()
    time.sleep(2.0)
    popup = s.shot("sound-popup")
    expect_text(popup,(1044,740,1276,772),"Sound settings...",(0,0,255),FACE,
                "volume popup offers Sound settings")
    def from_popup():
        s.qmp.move_to(1190,752)
        s.qmp.click()
    x,y = open_sound_sheet(s,"sound-open",launch=from_popup)
    def settle(name):
        s.qmp.move_to(1000,120)
        time.sleep(1.0)
        return s.shot(name)
    # Volume page: the device, its volume and the speaker settings.
    image = settle("sound-volume")
    expect_text(image,(x+64,y+44,x+420,y+68),"AC'97",TEXT,FACE,"Volume page names the playback device")
    expect_text(image,(x+20,y+228,x+420,y+252),"Speaker settings",TEXT,FACE,"Volume page has the speaker settings group")
    expect_text(image,(x+88,y+299,x+420,y+324),"Automatically switch to headphones",(128,128,128),FACE,
                "unsupported jack detection leaves automatic switching disabled")
    expect_text(image,(x+20,y+366,x+420,y+396),"2 applications",TEXT,FACE,
                "control connection does not add a playing application")
    expect_pixel(image,x+84,y+163,SELECT,"device meter shows mixed PCM")
    expect_text(image,(x+160,y+414,x+416,y+444),"Apply",(128,128,128),FACE,
                "changes apply live, so Apply stays disabled")
    # Audio page: the output selector names the effective device and connector.
    sound_tab(s,x,y,"Audio")
    image = settle("sound-audio")
    expect_text(image,(x+20,y+38,x+420,y+60),"Sound playback",TEXT,FACE,"Audio page has a playback group")
    expect_text(image,(x+76,y+83,x+408,y+107),"AC'97 - Default output",TEXT,FIELD,
                "output selector names the effective device and connector")
    s.qmp.move_to(x+398,y+95)
    s.qmp.click()
    time.sleep(1.0)
    image = s.shot("sound-output-list")
    expect_text(image,(x+76,y+105,x+408,y+138),"AC'97 - Default output",SELECT_TEXT,SELECT,
                "output dropdown lists the selected connector")
    s.qmp.tap("ret")
    image = settle("sound-output-selected")
    expect_text(image,(x+76,y+83,x+408,y+107),"AC'97 - Default output",TEXT,FIELD,
                "acknowledged selection preserves the effective connector")
    # Applications page: select B, mute it, and check its meter clears while
    # the device meter still has A.
    sound_tab(s,x,y,"Applications")
    image = settle("sound-clients")
    if sound_app_row(image,x,y,"ToneA") is None:
        raise Failure("Sound does not list ToneA")
    row_b = sound_app_row(image,x,y,"ToneB")
    if row_b is None:
        raise Failure("Sound does not list ToneB")
    s.qmp.move_to(row_b[0]+8,row_b[1]+4)
    s.qmp.click()
    image = settle("sound-selected")
    expect_text(image,(x+32,y+243,x+408,y+266),"ToneB",TEXT,FACE,"selected stream follows list selection")
    # What each control did is asked of the mixer (audio_state): a stream's
    # peak is after its gain and mute, so it is what its meter draws.
    s.qmp.move_to(x+39,y+330)
    s.qmp.click()
    settle("sound-muted-app")
    _, streams, _ = audio_state(s)
    tone_a, tone_b = streams.get("ToneA", {}), streams.get("ToneB", {})
    if not tone_b.get("muted") or tone_b.get("peak") != (0, 0):
        raise Failure("Mute did not silence ToneB: %s" % tone_b)
    if tone_a.get("muted") or max(tone_a.get("peak", (0, 0))) == 0:
        raise Failure("muting ToneB touched ToneA: %s" % tone_a)
    # Unmute preserves gain; keyboard Home/End exercises the native slider.
    s.qmp.move_to(x+39,y+330)
    s.qmp.click()
    s.qmp.move_to(x+190,y+281)
    s.qmp.click()
    s.qmp.tap("home")
    settle("sound-zero-gain")
    _, streams, _ = audio_state(s)
    tone_b = streams.get("ToneB", {})
    if tone_b.get("muted") or tone_b.get("volume") != 0 or tone_b.get("peak") != (0, 0):
        raise Failure("unmuted at zero gain, ToneB should be silent at 0: %s" % tone_b)
    s.qmp.move_to(x+190,y+281)
    s.qmp.click()
    s.qmp.tap("end")
    settle("sound-restored-gain")
    # Volume page: the device mute is the kernel's master.
    sound_tab(s,x,y,"Volume")
    image = settle("sound-volume-again")
    expect_pixel(image,x+84,y+163,SELECT,"the device meter draws the mixed PCM")
    s.qmp.move_to(x+83,y+196)
    s.qmp.click()
    settle("sound-master-muted")
    master, streams, _ = audio_state(s)
    tone_b = streams.get("ToneB", {})
    if not master["muted"]:
        raise Failure("the device's Mute did not mute the master")
    if tone_b.get("volume") != 100 or max(tone_b.get("peak", (0, 0))) == 0:
        raise Failure("End did not bring ToneB back to 100: %s" % tone_b)
    if max(streams.get("ToneA", {}).get("peak", (0, 0))) == 0:
        raise Failure("ToneA stopped playing: %s" % streams.get("ToneA"))
    s.qmp.move_to(x+83,y+196)
    s.qmp.click()
    settle("sound-master-restored")
    master, _, _ = audio_state(s)
    if master["muted"]:
        raise Failure("the device's Mute did not unmute the master")
    # Hardware page lists the connector.
    sound_tab(s,x,y,"Hardware")
    image = settle("sound-hardware")
    expect_text(image,(x+20,y+63,x+420,y+213),"Playback",SELECT_TEXT,SELECT,"Hardware page lists the playback connector")
    expect_text(image,(x+32,y+269,x+408,y+292),"Connector: Default output (default)",TEXT,FACE,
                "Hardware page describes the selected connector")
    s.qmp.move_to(x+200,y+429)
    s.qmp.click()
    settle("sound-closed")


def scenario_sound_capture(s):
    """Record and replay the deterministic stereo microphone through Sound.

    The input's gain, mute and live peaks are asked of the device (`volume`'s
    input line), not read from the meter. The replay lasts three seconds,
    less than a query takes, so it is checked on screen and in QEMU's WAV.
    """
    def expect_input(label, volume, muted, sounding):
        master, _, _ = audio_state(s)
        state = master.get("input")
        if state is None or not state["capturing"]:
            raise Failure("%s: no capture is running: %s" % (label, state))
        if state["volume"] != volume or state["muted"] != muted or (max(state["peak"]) > 0) != sounding:
            raise Failure("%s: expected gain %d, %s, %s; the input is %s" % (
                label, volume, "muted" if muted else "unmuted", "sounding" if sounding else "silent", state))
    s.open_console()
    s.qmp.type_line("volume 100; volume unmute; exit")
    s.qmp.tap("ret")
    time.sleep(3.0)
    s.qmp.move_to(1208,787); s.qmp.click(); time.sleep(1.0)
    popup = s.shot("capture-popup")
    expect_text(popup,(1044,740,1276,772),"Sound settings...",(0,0,255),FACE,"popup opens native recording settings")
    def from_popup():
        s.qmp.move_to(1190,752); s.qmp.click()
    x,y = open_sound_sheet(s,"capture-open",launch=from_popup)
    def settle(name):
        s.qmp.move_to(1000,120)
        time.sleep(1.0)
        return s.shot(name)
    INPUT_METER = (x+84,y+249)
    sound_tab(s,x,y,"Audio")
    image = settle("capture-live")
    expect_text(image,(x+20,y+134,x+420,y+156),"Sound recording",TEXT,FACE,"Audio page has a recording group")
    expect_text(image,(x+76,y+179,x+408,y+203),"HD Audio analog codec",TEXT,FIELD,"input selector names the effective capture device")
    expect_pixel(image,*INPUT_METER,SELECT,"the input meter draws the live microphone")
    s.qmp.move_to(x+398,y+191); s.qmp.click(); time.sleep(1.0)
    image = s.shot("capture-input-list")
    expect_text(image,(x+76,y+201,x+408,y+234),"HD Audio analog codec",SELECT_TEXT,SELECT,
                "input dropdown offers the current capture connector")
    s.qmp.tap("ret")
    image = settle("capture-input-selected")
    expect_text(image,(x+20,y+366,x+420,y+396),"0 applications",TEXT,FACE,"idempotent input selection is acknowledged without a route error")
    expect_input("selecting the current input preserves capture", 100, False, True)
    # Input gain and mute must affect the input without a playback owner.
    s.qmp.move_to(x+216,y+225); s.qmp.click(); s.qmp.tap("home")
    settle("capture-zero")
    expect_input("zero input gain", 0, False, False)
    s.qmp.move_to(x+216,y+225); s.qmp.click(); s.qmp.tap("end")
    settle("capture-gain-restored")
    s.qmp.move_to(x+83,y+278); s.qmp.click()
    settle("capture-muted")
    expect_input("input mute after restoring the gain", 100, True, False)
    s.qmp.move_to(x+83,y+278); s.qmp.click()
    settle("capture-unmuted")
    expect_input("input unmute preserves gain", 100, False, True)
    # Voice page: the hardware test records three seconds.
    sound_tab(s,x,y,"Voice")
    image = settle("capture-voice")
    expect_pixel(image,x+80,y+149,SELECT,"Voice page mirrors the live input meter")
    expect_text(image,(x+76,y+171,x+196,y+197),"Record test",TEXT,FACE,"recording test is available")
    s.qmp.move_to(x+136,y+184); s.qmp.click(); s.qmp.move_to(1000,120)
    time.sleep(4.0)
    image = s.shot("capture-recorded")
    expect_text(image,(x+76,y+207,x+408,y+233),"Recorded 3.0 s.",TEXT,FACE,"test captured three seconds")
    expect_text(image,(x+204,y+171,x+334,y+197),"Play recording",TEXT,FACE,"captured test can be played")
    # Mute the live input first: replay must not depend on it.
    sound_tab(s,x,y,"Audio")
    s.qmp.move_to(x+83,y+278); s.qmp.click()
    sound_tab(s,x,y,"Voice")
    s.qmp.move_to(x+269,y+184); s.qmp.click()
    time.sleep(0.2)
    playing = s.shot("capture-playing")
    # Capture live states before glyph analysis, walking to the next tab in
    # relative steps: a calibrated PS/2 move_to takes seconds.
    sound_tab(s,x,y,"Applications",rel_from=(x+269,y+184))
    time.sleep(0.4)
    listed = s.shot("capture-playing-list")
    time.sleep(3.0)
    expect_text(playing,(x+76,y+207,x+408,y+233),"Playing the recorded test...",TEXT,FACE,"test playback starts")
    expect_pixel(playing,x+80,y+149,FIELD,"the muted live input stays silent during replay")
    origin = find_text(listed,(x+20,y+63,x+420,y+213),"Sound recording test",SELECT_TEXT,SELECT)[0]
    if origin is None or listed.getpixel((origin[0]-2,origin[1]+3)) != SELECT:
        raise Failure("recorded playback does not appear as a selected application")
    expect_text(listed,(x+20,y+366,x+420,y+396),"1 application",TEXT,FACE,"capture monitoring does not register a playback stream")
    expect_pixel(listed,x+40,y+303,SELECT,"recorded PCM reaches the playback meter while input is muted")
    sound_tab(s,x,y,"Voice")
    image = settle("capture-played")
    expect_text(image,(x+76,y+207,x+408,y+233),"Recorded 3.0 s.",TEXT,FACE,"recording remains replayable")
    sound_tab(s,x,y,"Audio")
    s.qmp.move_to(x+83,y+278); s.qmp.click()
    settle("capture-monitor-restored")
    expect_input("live monitoring resumes after the test", 100, False, True)
    s.qmp.move_to(x+200,y+429); s.qmp.click(); settle("capture-closed")


def scenario_cursor_settings(s):
    """Exercise actual native controls, licensing, live changes and reboot."""
    if s.serial is None:
        raise Failure("cursor settings regression requires the guest serial log")
    s.run("mouse.sxe --selftest", wait=1)
    deadline = time.time()+30
    while time.time() < deadline:
        with io.open(s.serial, encoding="utf-8", errors="replace") as log:
            text = log.read()
        if "CURSOR SETTINGS FAIL" in text:
            raise Failure("native cursor settings protocol selftest failed")
        if "CURSOR SETTINGS PASS" in text:
            break
        time.sleep(0.25)
    else:
        raise Failure("native cursor settings protocol selftest timed out")

    def open_panel():
        s.run("mouse.sxe", wait=5)
        image = s.shot("mouse-properties")
        expect_text(image,(0,0,1280,770),"Mouse Properties",SELECT_TEXT,(0,0,128),
                    "the native window publishes its title",which="title",solid_only=True)
        origin = find_text(image,(0,0,1280,770),"Pointers:",TEXT,FACE)[0]
        if origin is None:
            raise Failure("Mouse Properties did not paint its pointer list")
        return origin[0]-22, origin[1]-143, image

    def click(x,y):
        s.qmp.move_to(x,y); s.qmp.click(); s.qmp.move_to(1000,120); time.sleep(0.5)

    x,y,image = open_panel()
    box = (x,y,x+540,y+510)
    expect_text(image,box,"SavanXP Classic",TEXT,FIELD,"classic is the default scheme")
    expect_text(image,box,"Diagonal Resize 2",TEXT,FIELD,"both diagonal roles are listed")
    # Scheme changes preview without changing the applied pack.
    click(x+385,y+88)
    s.qmp.tap("home"); s.qmp.tap("down"); s.qmp.tap("ret")
    image = s.shot("retrosmart-preview")
    expect_text(image,box,"License: GPL-3.0",TEXT,FACE,"Retrosmart GPL notice is visible")
    click(x+460,y+405)
    image = s.shot("retrosmart-license")
    expect_text(image,(0,0,1280,770),"GNU General Public License v3.",TEXT,FACE,"license dialog includes GPLv3")
    s.qmp.tap("esc")
    click(x+475,y+489)
    image = s.shot("retrosmart-applied")
    expect_text(image,box,"Pointer scheme applied and saved.",TEXT,FACE,"Apply saves the chosen pack")
    # Pending Hackneyed preview is discarded by Cancel.
    click(x+385,y+88)
    s.qmp.tap("home"); s.qmp.tap("down"); s.qmp.tap("down"); s.qmp.tap("ret")
    click(x+390,y+489)
    x,y,image = open_panel()
    expect_text(image,(x,y,x+540,y+510),"Retrosmart (Win-ish Classic)",TEXT,FIELD,"Cancel retained the applied pack")
    click(x+390,y+489)

    # The pointer speed (docs/kernel/INPUT.md#pointer-speed), by keyboard only:
    # this scenario's mouse is relative, so a speed other than 10 scales the
    # moves click() makes. Focus order on the Motion tab: tabs, slider, OK,
    # Cancel, Apply.
    def motion_tab():
        x,y,image = open_panel()
        s.qmp.tap("tab"); s.qmp.tap("right", pause=1.0)
        image = s.shot("mouse-motion")
        expect_text(image,(x,y,x+540,y+510),"Pointer speed",TEXT,FACE,"the Motion tab shows the speed slider")
        s.qmp.tap("tab")
        return x,y

    def apply_speed(x,y,name):
        s.qmp.tap("tab"); s.qmp.tap("tab"); s.qmp.tap("tab"); s.qmp.tap("spc", pause=1.0)
        image = s.shot(name)
        expect_text(image,(x,y,x+540,y+510),"Pointer speed applied and saved.",TEXT,FACE,"Apply saves the speed")
        s.qmp.chord("shift","tab"); s.qmp.tap("spc", pause=1.0)

    x,y = motion_tab()
    s.qmp.tap("end", pause=1.0)
    image = s.shot("speed-preview")
    expect_text(image,(x,y,x+540,y+510),"The pointer already moves at this speed. Apply to keep it.",TEXT,FACE,
                "the slider sets the speed live")
    apply_speed(x,y,"speed-applied")

    with io.open(s.serial, encoding="utf-8", errors="replace") as log:
        boots = log.read().count("handoff: starting /bin/init")
    s.qmp.cmd("set-action", reboot="reset")
    s.qmp.cmd("system_reset")
    deadline = time.time()+180
    while time.time() < deadline:
        with io.open(s.serial, encoding="utf-8", errors="replace") as log:
            if log.read().count("handoff: starting /bin/init") > boots:
                break
        time.sleep(0.5)
    else:
        raise Failure("the cursor persistence test did not reboot")
    time.sleep(35)
    with io.open(s.serial, encoding="utf-8", errors="replace") as log:
        if "init: pointer speed 20" not in log.read().split("handoff: starting /bin/init")[-1]:
            raise Failure("init did not apply the saved pointer speed after the reboot")
    # Back to one to one (Home is 1, nine steps right is 10) before clicking.
    x,y = motion_tab()
    s.qmp.tap("home")
    for _ in range(9):
        s.qmp.tap("right")
    apply_speed(x,y,"speed-restored")
    x,y,image = open_panel()
    expect_text(image,(x,y,x+540,y+510),"Retrosmart (Win-ish Classic)",TEXT,FIELD,"the chosen pack survived reboot")
    click(x+355,y+405)
    click(x+475,y+489)
    image = s.shot("classic-restored")
    expect_text(image,(x,y,x+540,y+510),"SavanXP Classic",TEXT,FIELD,"Use Default restores the classic scheme")
    click(x+300,y+489)


def scenario_linux_xclient(s):
    """The unchanged Linux client in the ordinary desktop session."""
    from win32_input import find_run
    from linux_xclient_smoke import reference
    s.run("linux -e DISPLAY=:0 /fixtures/xclient", wait=10)
    s.qmp.move_to(10, 460)
    image = s.shot("linux-xclient-open")
    found = find_run(image.width, image.height, image.tobytes(), (255, 255, 255), 200)
    if found is None:
        raise Failure("the Linux Xlib window did not appear")
    x, y = found
    if image.crop((x, y, x + 200, y + 150)).tobytes() != reference().tobytes():
        raise Failure("the desktop Xlib window differs from the Linux reference")
    expect_taskbar_present(image, "Linux Xlib window")
    s.qmp.move_to(x + 192, y - 12)
    s.qmp.click()
    time.sleep(2)
    closed = s.shot("linux-xclient-closed")
    if closed.crop((x, y, x + 200, y + 150)).tobytes() == reference().tobytes():
        raise Failure("the caption close left the Linux window on screen")
    expect_taskbar_present(closed, "after Linux Xlib close")


def scenario_linux_xeyes(s):
    """Open the original ELF through Start and Files in the normal desktop."""
    from linux_xeyes_smoke import reference
    import math

    if not s.qmp.abs_pointer:
        raise Failure("the Xeyes visual scenario requires the absolute tablet supplied by shoot.sh")

    def exact_move(x, y):
        width, height = s.qmp.screen
        s.qmp.cmd("input-send-event", events=[
            {"type": "abs", "data": {"axis": "x", "value": math.ceil(x * 32767 / (width - 1))}},
            {"type": "abs", "data": {"axis": "y", "value": math.ceil(y * 32767 / (height - 1))}}])
        time.sleep(.2)

    s.qmp.move_to = exact_move

    def locate(image):
        target = reference(0).crop((0, 12, 150, 13)).tobytes()
        rgb = image.tobytes()
        for y in range(20, image.height - 100):
            at = rgb[y * image.width * 3:(y + 1) * image.width * 3].find(target)
            if at >= 0 and at % 3 == 0:
                return at // 3, y - 12
        raise Failure("Xeyes did not draw both eyes")

    def check(name, x, y):
        s.qmp.move_to(x + 399, y + 299)
        deadline = time.time() + 15
        while time.time() < deadline:
            image = s.shot(name)
            if image.crop((x, y, x + 150, y + 100)).tobytes() == reference(4).tobytes():
                expect_taskbar_present(image, name)
                return image
            time.sleep(.2)
        raise Failure("Xeyes differs from Linux after " + name)

    # Start's installed pin targets the original Linux ELF, through the
    # shell's shared open path. No wrapper executable imitates the client.
    image = s.shot("before-xeyes")
    s.qmp.move_to(*start_button_center(image)); s.qmp.click()
    image = wait_menu_open(s)
    pin = find_text(image, (0, 0, 400, image.height - 28), "Xeyes", TEXT, FACE)[0]
    if pin is None:
        raise Failure("the installed Xeyes Start shortcut is missing")
    s.qmp.move_to(pin[0] + 10, pin[1] + 5); s.qmp.click(); time.sleep(8)
    x, y = locate(s.shot("xeyes-from-start"))
    # Move the real caption; the eyes must keep following global coordinates.
    s.qmp.move_to(x + 40, y - 12)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
    time.sleep(.15)
    s.qmp.move_to(104, 52); time.sleep(.3)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
    time.sleep(1)
    x, y = locate(s.shot("xeyes-moved"))
    if (x, y) != (64, 64):
        raise Failure(f"the caption drag did not place Xeyes at 64,64: got {x},{y}")
    check("xeyes-moved-linux-pixels", x, y)
    s.run("calc", wait=5)
    # Bring Calculator over the eye window by dragging its real title bar.
    image = s.shot("cover-open")
    caption = find_text(image, (0, 0, image.width, image.height - 28), "Calculator", SELECT_TEXT, SELECT, which="title", solid_only=True)[0]
    if caption is None:
        raise Failure("the native/POSIX cover window did not open")
    s.qmp.move_to(caption[0] + 30, caption[1] + 5)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
    time.sleep(.15)
    s.qmp.move_to(x + 30, y + 5); time.sleep(.3)
    s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
    time.sleep(1)
    image = s.shot("xeyes-occluded")
    if image.crop((x, y, x + 150, y + 100)).tobytes() == reference(4).tobytes():
        raise Failure("the occlusion check did not cover Xeyes")
    s.qmp.chord("alt", "f4"); time.sleep(2)
    check("xeyes-restored-after-occlusion", x, y)
    s.qmp.move_to(x + 142, y - 12); s.qmp.click(); time.sleep(2)

    s.run("filesapp /system/linux/usr/bin", wait=6)
    image = s.shot("files-original-linux-elf")
    label = find_text(image, (0, 0, image.width, image.height - 28), "xeyes", TEXT, FIELD)[0]
    if label is None:
        raise Failure("Files does not list the original xeyes ELF")
    s.qmp.move_to(label[0] + 10, label[1] + 4)
    # Qmp.click deliberately waits 0.6 s after release for ordinary UI
    # actions. Emit two actual clicks within the toolkit's double-click time.
    for _ in range(2):
        s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "left"}}])
        time.sleep(.05)
        s.qmp.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "left"}}])
        time.sleep(.1)
    time.sleep(8)
    x, y = locate(s.shot("xeyes-from-files"))
    check("xeyes-from-files-linux-pixels", x, y)
    s.qmp.move_to(x + 142, y - 12); s.qmp.click(); time.sleep(2)
    image = s.shot("xeyes-closed-files-remains")
    expect_taskbar_present(image, "Xeyes closed")
    if image.crop((x, y, x + 150, y + 100)).tobytes() == reference(4).tobytes():
        raise Failure("the caption close left Xeyes on screen")


SCENARIOS = {
    "linux-xeyes": scenario_linux_xeyes,
    "linux-xclient": scenario_linux_xclient,
    "cursor_settings": scenario_cursor_settings,
    "sound": scenario_sound,
    "volume_popup": scenario_volume_popup,
    "network_tray": scenario_network_tray,
    "webview_system_dns": scenario_webview_system_dns,
    "logview": scenario_logview,
    "sxgldiag": scenario_sxgldiag,
    "sound_capture": scenario_sound_capture,
    "doom": scenario_doom,
    "xash3d-renderer": scenario_xash3d_renderer,
    "audio_ports_offline": scenario_audio_ports_offline,
    "desktop": scenario_desktop,
    "mediaplayer_unavailable": scenario_mediaplayer_unavailable,
    "mediaplayer_fullscreen": scenario_mediaplayer_fullscreen,
    "alttab": scenario_alttab,
    "clipboard": scenario_clipboard,
    "calc": scenario_calc,
    "mines": scenario_mines,
    "paint": scenario_paint,
    "files": scenario_files,
    "console": scenario_console,
    "sxbasic": scenario_sxbasic,
    "sxbide": scenario_sxbide,
    "sxbide-complete": scenario_sxbide_complete,
    "sxbide-debug": scenario_sxbide_debug,
    "appwiz": scenario_appwiz,
    "system": scenario_system,
    "display": scenario_display,
    "timedate": scenario_timedate,
    "image-assoc": scenario_image_assoc,
    "wordpadshell": scenario_wordpad_shell,
    "imgview": scenario_imgview,
    "wallpaperpng": scenario_wallpaperpng,
    "wallpaperjpeg": scenario_wallpaperjpeg,
    "effects": scenario_effects,
    "appearance": scenario_appearance,
    "resolution": scenario_resolution,
    "taskbar": scenario_taskbar,
    "startmenu": scenario_startmenu,
    "screen-capture": scenario_screen_capture,
    "programsmenu": scenario_programsmenu,
    "wheel": scenario_wheel,
    "webview": scenario_webview,
    "notepadwheel": scenario_notepadwheel,
    "notepadclose": scenario_notepadclose,
    "kbdlayout": scenario_kbdlayout,
    "contextmenu": scenario_contextmenu,
    "desktopicons": scenario_desktopicons,
    "desktoppaste": scenario_desktoppaste,
    "desktopdrag": scenario_desktopdrag,
    "filesdrop": scenario_filesdrop,
    "filesmenu": scenario_filesmenu,
    "filestoolbar": scenario_filestoolbar,
    "filesclipboard": scenario_filesclipboard,
    "filesdrag": scenario_filesdrag,
    "filescomputer": scenario_filescomputer,
    "taskmgrmenu": scenario_taskmgrmenu,
    "diskmgmt": scenario_diskmgmt,
    "devmgmt": scenario_devmgmt,
    "bench": scenario_bench,
    "saturate": scenario_saturate,
    "spin": scenario_spin,
    "nightwood": scenario_nightwood,
    "gears": scenario_gears,
    "ccleste": scenario_ccleste,
}


def wait_for_marker(path, marker, timeout=240):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            with io.open(path, "r", encoding="utf-8", errors="replace") as fh:
                if marker in fh.read():
                    return True
        time.sleep(0.5)
    return False


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--socket", type=Path, required=True, help="QMP Unix socket")
    parser.add_argument("--serial", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--scenario", required=True, choices=sorted(SCENARIOS))
    parser.add_argument("--boot-wait", type=float, default=45.0)
    parser.add_argument("--abs-pointer", action="store_true",
                        help="el guest tiene un puntero absoluto (virtio-tablet), no PS/2")
    opts = parser.parse_args()

    qmp = Qmp(opts.socket, abs_pointer=opts.abs_pointer)
    marker = "handoff: starting /bin/init"
    if not wait_for_marker(opts.serial, marker):
        print("no aparecio '%s' en %s" % (marker, opts.serial), file=sys.stderr)
        return 1
    # El handoff es el arranque de init; la sesion tarda mas en estar pintada.
    time.sleep(opts.boot_wait)

    try:
        SCENARIOS[opts.scenario](Session(qmp, opts.out, opts.serial))
    except Failure as failure:
        print("FALLO: %s" % failure)
        print("Las capturas quedaron en %s para ver que paso." % opts.out)
        return 1
    print("%s: OK" % opts.scenario)
    return 0


if __name__ == "__main__":
    sys.exit(main())


def run_scenario(name, socket_path, out_dir, boot_wait=45.0, abs_pointer=False, serial=None):
    """Ejecuta un escenario visual contra una instancia YA encendida.

    Es el punto de entrada que usa `build.sh smoke` para los escenarios que
    necesitan mirar la pantalla. `main()` hace lo mismo pero ademas levanta
    QEMU, espera el handoff en el log y resuelve las rutas desde argv; aca la
    instancia ya esta corriendo y el que espera el arranque es el runner.

    Devuelve la lista de capturas que el escenario produjo, para que el runner
    pueda reportar cuantas hubo igual que hace con taskbar.
    """
    if name not in SCENARIOS:
        raise Failure("escenario desconocido: %s" % name)
    os.makedirs(out_dir, exist_ok=True)
    qmp = Qmp(Path(socket_path), abs_pointer=abs_pointer)
    # El handoff es el arranque de init; despues la sesion tarda en estar pintada.
    if boot_wait:
        time.sleep(boot_wait)
    session = Session(qmp, out_dir, serial)
    SCENARIOS[name](session)
    return sorted(str(p) for p in Path(out_dir).glob("*.png"))

