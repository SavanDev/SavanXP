#!/usr/bin/env python3
"""The host tools' progress bar: drawn only on a terminal, throttled, and
always ended on a line of its own."""

from __future__ import annotations

import argparse
import io
import sys
from pathlib import Path

MIB = 1 << 20


class Terminal(io.StringIO):
    def isatty(self) -> bool:
        return True


class Clock:
    def __init__(self) -> None:
        self.now = 0.0

    def __call__(self) -> float:
        return self.now


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--tools", required=True, type=Path)
    sys.path.insert(0, str(parser.parse_args().tools.resolve()))
    from progress import Progress

    # A pipe or a log gets nothing at all.
    quiet = io.StringIO()
    with Progress("reading", 4 * MIB, stream=quiet) as progress:
        for _ in range(4):
            progress.advance(MIB)
    assert quiet.getvalue() == "", quiet.getvalue()

    # A terminal gets one redrawn line, finished with a newline at 100%.
    clock = Clock()
    terminal = Terminal()
    with Progress("writing", 4 * MIB, stream=terminal, clock=clock) as progress:
        for _ in range(4):
            clock.now += 1.0
            progress.advance(MIB)
    text = terminal.getvalue()
    assert text.endswith("\n") and text.count("\n") == 1, repr(text)
    last = text.rstrip("\n").split("\r\x1b[2K")[-1]
    assert last.startswith("writing [" + "#" * 30 + "]"), last
    assert "100%  4/4 MiB  1.0 MiB/s" in last, last
    assert "  25%  1/4 MiB" in text, text

    # Redraws are throttled: many small steps in no time draw once, plus the end.
    clock = Clock()
    terminal = Terminal()
    with Progress("reading", 1000, stream=terminal, clock=clock) as progress:
        for _ in range(999):
            progress.advance(1)
    assert terminal.getvalue().count("\r") == 2, repr(terminal.getvalue())

    # An error ends the line where it stood instead of claiming 100%.
    clock = Clock()
    terminal = Terminal()
    try:
        with Progress("writing", 4 * MIB, stream=terminal, clock=clock) as progress:
            clock.now += 1.0
            progress.advance(MIB)
            raise OSError("injected")
    except OSError:
        pass
    text = terminal.getvalue()
    assert text.endswith("\n") and "100%" not in text and " 25%" in text, repr(text)

    # Advancing past the total, or a zero total, never overflows the bar.
    terminal = Terminal()
    with Progress("empty", 0, stream=terminal) as progress:
        progress.advance(5)
    assert "100%  0/0 MiB" in terminal.getvalue(), terminal.getvalue()

    print("progress bar: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
