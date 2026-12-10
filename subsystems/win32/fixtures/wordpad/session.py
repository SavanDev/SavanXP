#!/usr/bin/env python3
"""Writes session-1.txt, session-2.txt and session-3.txt, the WP10 session
of the user's WordPad (WIN32_WORDPAD_ROADMAP.md, WP10), next to this file.

The same scripts drive WordPad in the harness (tests/host/win32_harness_test.py,
win32-wordpad-test), on SavanXP (tools/win32_wordpad_smoke.py, the
win32-wordpad smoke) and on Windows XP, where the references were taken.
Coordinates are the dump's: WordPad's client area, menu bar included, at
632x454, the size its window has with FrameRect 0,0,640,480.

Accented letters carry their character on the key: the harness types it as
given, the QMP player types it the guest's way (tools/win32_input.py,
--accents). `clipload` and `clipsave` are the other program's part, the
harness's stand-in for it; on SavanXP win32test plays that part, on Windows
XP a helper of the reference run did.
"""

from pathlib import Path

CTRL, SHIFT, ALT = 0x11, 0x10, 0x12
KEYS = {" ": 0x20, ",": 0xBC, ".": 0xBE, "-": 0xBD}
ACCENTED = {"á": "a", "é": "e", "í": "i", "ó": "o", "ú": "u", "ñ": "n"}


class Script:
    def __init__(self) -> None:
        self.lines: list[str] = []

    def w(self, *words: object) -> None:
        self.lines.append(" ".join(str(x) for x in words))

    def note(self, text: str) -> None:
        self.lines.append("# " + text)

    def key(self, vk: int, char: int | None = None) -> None:
        self.w("keydown", hex(vk), *([hex(char)] if char is not None else []))
        self.w("keyup", hex(vk))

    def combo(self, *vks: int, char: int | None = None) -> None:
        for vk in vks[:-1]:
            self.w("keydown", hex(vk))
        self.key(vks[-1], char)
        for vk in reversed(vks[:-1]):
            self.w("keyup", hex(vk))

    def type(self, text: str) -> None:
        for ch in text:
            if ch in KEYS:
                self.key(KEYS[ch], ord(ch))
            elif ch.isdigit():
                self.key(ord(ch), ord(ch))
            elif ch.lower() in ACCENTED:
                self.key(ord(ACCENTED[ch.lower()].upper()), ord(ch))
            elif ch.isupper():
                self.w("keydown", hex(SHIFT))
                self.key(ord(ch), ord(ch))
                self.w("keyup", hex(SHIFT))
            else:
                self.key(ord(ch.upper()), ord(ch))

    def enter(self) -> None:
        self.key(0x0D, 0x0D)

    def menu(self, letter: str, item: str) -> None:
        """A menu and one of its items by their mnemonics."""
        self.combo(ALT, ord(letter), char=ord(letter.lower()))
        self.w("wait 300")
        self.key(ord(item), ord(item.lower()))
        self.w("wait 800")

    def click(self, x: int, y: int, wait: int = 400) -> None:
        self.w("move", x, y)
        self.w("down left", x, y)
        self.w("up left", x, y)
        self.w("wait", wait)

    def dump(self, name: str) -> None:
        # The pointer rests over the document, which is masked as text,
        # before a capture: Windows XP draws it into the screen.
        self.w("move 400 300")
        self.w("wait 300")
        self.w("dump", name)

    def text(self) -> str:
        return "\n".join(self.lines) + "\n"


def first() -> Script:
    s = Script()
    s.note("WP10 session, first start (WIN32_WORDPAD_ROADMAP.md, WP10), written by session.py.")
    s.w("wait 1500")
    s.dump("01-start.ppm")
    s.note("three lines with accents")
    s.type("Primera línea del documento.")
    s.enter()
    s.type("Segunda línea, con formato.")
    s.enter()
    s.type("Tercera línea, año nuevo.")
    s.w("wait 300")
    s.dump("02-typed.ppm")
    s.note("from the keyboard: the first word bold, the second line italic")
    s.combo(CTRL, 0x24)
    s.combo(CTRL, SHIFT, 0x27)
    s.combo(CTRL, ord("N"))
    s.w("wait 200")
    s.key(0x28)
    s.key(0x24)
    s.combo(SHIFT, 0x23)
    s.combo(CTRL, ord("K"))
    s.w("wait 200")
    s.note("from the bars: underlined and centred")
    s.click(417, 66)
    s.click(494, 66)
    s.dump("03-bars.ppm")
    s.note("from the dialogs: the third line at 14 points, indented an inch")
    s.key(0x28)
    s.key(0x24)
    s.combo(SHIFT, 0x23)
    s.menu("F", "F")
    s.w("wait 700")
    s.combo(ALT, ord("S"), char=ord("s"))
    s.type("14")
    s.enter()
    s.w("wait 600")
    s.menu("F", "P")
    s.w("wait 700")
    s.type("1")
    s.enter()
    s.w("wait 600")
    s.note("a tab stop set on the ruler and dragged, and a tab typed before the third line")
    s.click(208, 100, 600)
    s.w("move 208 100")
    s.w("down left 208 100")
    s.w("wait 200")
    s.w("move 230 100")
    s.w("wait 200")
    s.w("move 256 100")
    s.w("wait 200")
    s.w("up left 256 100")
    s.w("wait 600")
    s.key(0x24)
    s.key(0x09, 0x09)
    s.w("wait 300")
    s.dump("06-tabs.ppm")
    s.note('find and replace: every "línea" becomes "fila"; Escape closes the')
    s.note("message that the search is over, then the dialog")
    s.combo(CTRL, ord("H"))
    s.w("wait 800")
    s.type("línea")
    s.combo(ALT, ord("P"), char=ord("p"))
    s.type("fila")
    s.w("wait 300")
    s.combo(ALT, ord("A"), char=ord("a"))
    s.w("wait 800")
    s.key(0x1B, 0x1B)
    s.w("wait 500")
    s.key(0x1B, 0x1B)
    s.w("wait 500")
    s.note("paste the text the other program copied, then copy everything, which")
    s.note("it reads and answers with formatted text, pasted at the end")
    s.w("clipload clip-text.bin")
    s.w("wait 500")
    s.combo(CTRL, 0x23)
    s.enter()
    s.combo(CTRL, ord("V"))
    s.w("wait 500")
    s.combo(CTRL, ord("T"))
    s.combo(CTRL, ord("C"))
    s.w("wait 1500")
    s.w("clipsave clip-wordpad.bin")
    s.w("clipload clip-rtf.bin")
    s.w("wait 1500")
    s.combo(CTRL, 0x23)
    s.enter()
    s.combo(CTRL, ord("V"))
    s.w("wait 600")
    s.dump("08-pasted.ppm")
    s.note("saved as RTF over the name WordPad offers")
    s.menu("A", "M")
    s.w("wait 2500")
    s.type("Sesion")
    s.enter()
    s.w("wait 2000")
    s.note("saved as text: Down opens the type list (its extended UI), Down and")
    s.note("Enter pick the text type; the name is typed with its extension, as")
    s.note("Windows XP keeps the hidden .rtf of the name it shows; then WordPad")
    s.note("asks whether to drop the formatting (Yes)")
    s.menu("A", "M")
    s.w("wait 5000")
    s.combo(ALT, ord("T"), char=ord("t"))
    s.w("wait 300")
    s.key(0x28)
    s.w("wait 500")
    s.key(0x28)
    s.w("wait 300")
    s.enter()
    s.w("wait 800")
    s.combo(ALT, ord("N"), char=ord("n"))
    s.w("wait 300")
    s.type("Sesion.txt")
    s.w("wait 300")
    s.enter()
    s.w("wait 2000")
    s.enter()
    s.w("wait 2000")
    s.dump("09-text.ppm")
    s.note("the RTF opened again")
    s.combo(CTRL, ord("A"))
    s.w("wait 2500")
    s.type("Sesion.rtf")
    s.enter()
    s.w("wait 2500")
    s.dump("10-reopened.ppm")
    s.note("the ruler hidden, and out")
    s.menu("V", "R")
    s.w("wait 500")
    s.dump("11-noruler.ppm")
    s.menu("A", "S")
    s.w("wait 1000")
    return s


def second() -> Script:
    s = Script()
    s.note("WP10 session, second start: the window and the bars as the first left them.")
    s.w("wait 1500")
    s.dump("12-second.ppm")
    s.menu("V", "R")
    s.w("wait 500")
    s.dump("13-ruler.ppm")
    s.menu("A", "S")
    s.w("wait 1000")
    return s


def third() -> Script:
    s = Script()
    s.note("WP10 session, third start: WordPad given Sesion.rtf, as Files opens it.")
    s.w("wait 2500")
    s.dump("14-opened.ppm")
    s.menu("A", "S")
    s.w("wait 1000")
    return s


if __name__ == "__main__":
    here = Path(__file__).resolve().parent
    (here / "session-1.txt").write_text(first().text())
    (here / "session-2.txt").write_text(second().text())
    (here / "session-3.txt").write_text(third().text())
