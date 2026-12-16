"""A one-line progress bar for the host tools that read or write a whole volume.

Reading a USB stick's 1 GiB root and writing it back block by block takes
minutes, and before this the tools said nothing while it ran. The bar is drawn
only on a terminal: a log, CI or an agent running with SAVANXP_QUIET sees the
same output as before.
"""

from __future__ import annotations

import sys
import time
from typing import Callable, TextIO

MIB = 1 << 20
BAR_WIDTH = 30
REDRAW_SECONDS = 0.1


class Progress:
    """Counts bytes towards a known total and redraws one line in place."""

    def __init__(self, label: str, total: int, stream: TextIO | None = None,
                 enabled: bool | None = None, clock: Callable[[], float] = time.monotonic):
        self.label = label
        self.total = max(total, 0)
        self.stream = stream if stream is not None else sys.stderr
        if enabled is None:
            isatty = getattr(self.stream, "isatty", None)
            enabled = bool(isatty and isatty())
        self.enabled = enabled
        self.clock = clock
        self.done = 0
        self.started = clock()
        self.drawn_at: float | None = None

    def __enter__(self) -> "Progress":
        return self

    def __exit__(self, kind, value, traceback) -> None:
        # An error leaves the line as it stood, ended, so the message after it
        # starts on a line of its own.
        self.finish(complete=kind is None)

    def render(self, done: int) -> str:
        fraction = done / self.total if self.total else 1.0
        fraction = min(max(fraction, 0.0), 1.0)
        filled = int(fraction * BAR_WIDTH)
        elapsed = self.clock() - self.started
        rate = done / MIB / elapsed if elapsed > 0 else 0.0
        return (f"{self.label} [{'#' * filled}{'.' * (BAR_WIDTH - filled)}] "
                f"{int(fraction * 100):3d}%  {done // MIB}/{self.total // MIB} MiB  "
                f"{rate:.1f} MiB/s")

    def advance(self, amount: int) -> None:
        self.done = min(self.done + amount, self.total)
        if not self.enabled:
            return
        now = self.clock()
        if self.drawn_at is not None and now - self.drawn_at < REDRAW_SECONDS and self.done < self.total:
            return
        self.drawn_at = now
        self.stream.write("\r\x1b[2K" + self.render(self.done))
        self.stream.flush()

    def finish(self, complete: bool = True) -> None:
        if not self.enabled or self.drawn_at is None and not complete:
            return
        shown = self.total if complete else self.done
        self.stream.write("\r\x1b[2K" + self.render(shown) + "\n")
        self.stream.flush()
        self.enabled = False
