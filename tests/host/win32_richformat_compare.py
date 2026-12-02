#!/usr/bin/env python3
"""Compares richformat.exe's output on SavanXP with what Windows XP printed
for it with Microsoft's msftedit.dll (docs/userland/WIN32.md, "RichEdit").

Every line must be equal but for one thing SavanXP cannot reproduce: Windows
XP draws a bullet as Symbol's 0xB7, and a bulleted line takes Symbol's
ascent and descent, which no font SavanXP carries shares (19 pixels instead
of 17 at 12 points). So on the layout lines ("   line :" and "  x:") the
vertical positions may differ, and only them: never by more on SavanXP than
on Windows XP, and every index, length and horizontal position equal.

Usable as a module (compare) or a script: compare XP.OUT OURS.OUT.
"""

import re
import sys

LAYOUT = ("   line :", "  x:")
POINT = re.compile(r"(-?\d+),(-?\d+)")


def _split(line):
    """The line with every "x,y" pair's y taken out, and the y values."""
    ys = [int(m.group(2)) for m in POINT.finditer(line)]
    return POINT.sub(lambda m: m.group(1) + ",_", line), ys


def compare(xp_text, ours_text):
    """Returns the problems found, as lines of text; none when they agree."""
    xp = xp_text.replace("\r\n", "\n").split("\n")
    ours = ours_text.replace("\r\n", "\n").split("\n")
    problems = []
    if len(xp) != len(ours):
        problems.append(f"{len(ours)} lines, Windows XP printed {len(xp)}")
    for number, (a, b) in enumerate(zip(xp, ours), 1):
        if a == b:
            continue
        if a.startswith(LAYOUT) and b.startswith(LAYOUT):
            shape_a, ys_a = _split(a)
            shape_b, ys_b = _split(b)
            if shape_a == shape_b and all(y_b <= y_a for y_a, y_b in zip(ys_a, ys_b)):
                continue
        problems.append(f"line {number}: {b!r}, Windows XP printed {a!r}")
    return problems


def main():
    if len(sys.argv) != 3:
        print("usage: win32_richformat_compare.py XP.OUT OURS.OUT", file=sys.stderr)
        return 2
    with open(sys.argv[1], encoding="latin-1") as xp, open(sys.argv[2], encoding="latin-1") as ours:
        problems = compare(xp.read(), ours.read())
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
