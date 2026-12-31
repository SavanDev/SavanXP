#!/usr/bin/env python3
"""Unit tests for monitor_smoke_process verdict precedence in tools/run_smoke.py."""

from __future__ import annotations

import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

from run_smoke import monitor_smoke_process  # noqa: E402


def spawn_writer(log_path: Path, script: str) -> subprocess.Popen[bytes]:
    return subprocess.Popen(
        [sys.executable, "-c", script, str(log_path)],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def finish(proc: subprocess.Popen[bytes]) -> None:
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=2.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2.0)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="savanxp-smoke-verdict-") as tmp:
        tmp_path = Path(tmp)

        # 1. PASS then FAIL after 100 ms during settle window -> must fail.
        log = tmp_path / "case1.log"
        proc = spawn_writer(
            log,
            "import sys, time; p = sys.argv[1]; "
            "open(p, 'ab').write(b'FIXTURE PASS\\n'); "
            "time.sleep(0.1); "
            "open(p, 'ab').write(b'FIXTURE FAIL\\n'); "
            "time.sleep(2.0)",
        )
        try:
            status, reason = monitor_smoke_process(
                proc, log, 5.0, "FIXTURE PASS", "FIXTURE FAIL", settle_seconds=0.4
            )
            assert status == 1, f"case1: expected 1, got {status} ({reason})"
            assert "failure token" in reason, f"case1: unexpected reason {reason!r}"
        finally:
            finish(proc)

        # 2. PASS and FAIL in the same write -> failure must win.
        log = tmp_path / "case2.log"
        proc = spawn_writer(
            log,
            "import sys, time; p = sys.argv[1]; "
            "open(p, 'ab').write(b'FIXTURE PASS\\nFIXTURE FAIL\\n'); "
            "time.sleep(2.0)",
        )
        try:
            status, reason = monitor_smoke_process(
                proc, log, 5.0, "FIXTURE PASS", "FIXTURE FAIL", settle_seconds=0.4
            )
            assert status == 1, f"case2: expected 1, got {status} ({reason})"
            assert "failure token" in reason, f"case2: unexpected reason {reason!r}"
        finally:
            finish(proc)

        # 3. PASS then exit 42 during settle window -> must fail.
        log = tmp_path / "case3.log"
        proc = spawn_writer(
            log,
            "import sys, time; p = sys.argv[1]; "
            "open(p, 'ab').write(b'FIXTURE PASS\\n'); "
            "time.sleep(0.1); "
            "sys.exit(42)",
        )
        try:
            status, reason = monitor_smoke_process(
                proc, log, 5.0, "FIXTURE PASS", "FIXTURE FAIL", settle_seconds=0.4
            )
            assert status == 1, f"case3: expected 1, got {status} ({reason})"
            assert "42" in reason, f"case3: unexpected reason {reason!r}"
        finally:
            finish(proc)

        # 4. PASS then clean exit 0 during settle window -> must pass (e.g. ACPI power-off).
        log = tmp_path / "case4.log"
        proc = spawn_writer(
            log,
            "import sys, time; p = sys.argv[1]; "
            "open(p, 'ab').write(b'FIXTURE PASS\\n'); "
            "time.sleep(0.1); "
            "sys.exit(0)",
        )
        try:
            status, reason = monitor_smoke_process(
                proc, log, 5.0, "FIXTURE PASS", "FIXTURE FAIL", settle_seconds=0.4
            )
            assert status == 0, f"case4: expected 0, got {status} ({reason})"
        finally:
            finish(proc)

        # 5a. PASS then kernel panic during settle window -> must fail when allow_panic=False.
        log = tmp_path / "case5a.log"
        proc = spawn_writer(
            log,
            "import sys, time; p = sys.argv[1]; "
            "open(p, 'ab').write(b'FIXTURE PASS\\n'); "
            "time.sleep(0.1); "
            "open(p, 'ab').write(b'*** PANIC ***\\nboom\\n'); "
            "time.sleep(2.0)",
        )
        try:
            status, reason = monitor_smoke_process(
                proc, log, 5.0, "FIXTURE PASS", "FIXTURE FAIL",
                allow_panic=False, settle_seconds=0.4,
            )
            assert status == 1, f"case5a: expected 1, got {status} ({reason})"
            assert "panic" in reason.lower(), f"case5a: unexpected reason {reason!r}"
        finally:
            finish(proc)

        # 5b. PASS then kernel panic during settle window -> must pass when allow_panic=True.
        log = tmp_path / "case5b.log"
        proc = spawn_writer(
            log,
            "import sys, time; p = sys.argv[1]; "
            "open(p, 'ab').write(b'FIXTURE PASS\\n'); "
            "time.sleep(0.1); "
            "open(p, 'ab').write(b'*** PANIC ***\\nintentional\\n'); "
            "time.sleep(2.0)",
        )
        try:
            status, reason = monitor_smoke_process(
                proc, log, 5.0, "FIXTURE PASS", "FIXTURE FAIL",
                allow_panic=True, settle_seconds=0.4,
            )
            assert status == 0, f"case5b: expected 0, got {status} ({reason})"
        finally:
            finish(proc)

        # 6. PASS with child staying alive until settle completes -> must pass.
        log = tmp_path / "case6.log"
        proc = spawn_writer(
            log,
            "import sys, time; p = sys.argv[1]; "
            "open(p, 'ab').write(b'FIXTURE PASS\\n'); "
            "time.sleep(5.0)",
        )
        try:
            start = time.monotonic()
            status, reason = monitor_smoke_process(
                proc, log, 5.0, "FIXTURE PASS", "FIXTURE FAIL", settle_seconds=0.4
            )
            elapsed = time.monotonic() - start
            assert status == 0, f"case6: expected 0, got {status} ({reason})"
            assert elapsed >= 0.35, f"case6: settle ended too early ({elapsed:.3f}s)"
        finally:
            finish(proc)

    print("run-smoke-verdict-test: PASS (6 cases)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
