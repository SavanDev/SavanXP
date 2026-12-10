#!/usr/bin/env python3
"""SxFS v3 conformance: the C validator and the independent reader agree.

Runs a program that builds images and checks each with the C validator
built on include/sxfs/sxfs3_format.h, writing the images, the expected
verdicts and its reports: the fixture builder (savanxp-sxfs3-fixture-test,
--fixtures) or the libsxfs3 writer test (savanxp-sxfs3-writer-test,
--writer). Then reads every image with tests/host/sxfs3_reader.py, written
from docs/fs/SXFS_V3_FORMAT.md, and requires the expected verdict and, for
every mountable image, the same report.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sxfs3_reader  # noqa: E402


def main() -> int:
    parser = argparse.ArgumentParser()
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--fixtures", help="the savanxp-sxfs3-fixture-test binary")
    source.add_argument("--writer", help="the savanxp-sxfs3-writer-test binary")
    parser.add_argument("--keep", help="write the images here and keep them")
    args = parser.parse_args()
    program = args.fixtures or args.writer

    with tempfile.TemporaryDirectory(prefix="sxfs3-") as scratch:
        out = args.keep or scratch
        built = subprocess.run([program, "--out", out], capture_output=True, text=True)
        sys.stdout.write(built.stdout)
        sys.stderr.write(built.stderr)
        if built.returncode != 0:
            print("FAIL: the C validator disagrees with the fixtures' expected verdicts" if args.fixtures
                  else "FAIL: the writer test failed before the reader ran")
            return 1

        failures = 0
        count = 0
        with open(os.path.join(out, "manifest.txt")) as manifest:
            entries = [line.split() for line in manifest if line.strip()]
        for name, expected in entries:
            count += 1
            lines, why = sxfs3_reader.report(os.path.join(out, name + ".img"))
            with open(os.path.join(out, name + ".c.txt")) as file:
                c_lines = file.read().splitlines()
            if lines[0] != "verdict " + expected:
                failures += 1
                print(f"FAIL {name}: the reader says {lines[0]!r}, expected {expected}" +
                      (f" ({why})" if why else ""))
                continue
            if lines != c_lines:
                failures += 1
                print(f"FAIL {name}: the reader's report differs from the C validator's")
                for ours, theirs in zip(lines, c_lines):
                    if ours != theirs:
                        print(f"  reader: {ours}\n  C:      {theirs}")
                        break
                else:
                    print(f"  {len(lines)} lines against {len(c_lines)}")
        print(f"sxfs3 reader: {count} images, {failures} disagreements")
        return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
