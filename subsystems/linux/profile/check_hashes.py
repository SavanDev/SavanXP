#!/usr/bin/env python3
"""Check that built Linux fixtures hold what the references came from.

    check_hashes.py fixtures.sha256 BUILT_DIR NAME...
    check_hashes.py --print BUILT_DIR NAME...

Each NAME in BUILT_DIR must have the hash that fixtures.sha256 records; with
--print, the lines of that table are written instead. The hash covers the ELF
image without its .comment section, where clang and lld write their version:
a toolchain update that generates the same code is not a change. A mismatch
means the code or the data did change: run profile.sh again and commit what
it produces.
"""

import hashlib
import os
import struct
import sys


def fixture_hash(path):
    """SHA-256 of a 64-bit little-endian ELF file, leaving .comment out."""
    with open(path, "rb") as stream:
        data = stream.read()
    if data[:6] != b"\x7fELF\x02\x01":
        raise ValueError(f"{path}: not a 64-bit little-endian ELF file")
    header = bytearray(data[:64])
    phoff, shoff = struct.unpack_from("<QQ", header, 32)
    phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from("<5H", header, 54)
    # Where the section table lands moves with the length of .comment.
    header[40:48] = bytes(8)
    digest = hashlib.sha256(header)
    digest.update(data[phoff:phoff + phentsize * phnum])
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)]
    names = sections[shstrndx][4]
    for name_at, kind, flags, address, offset, size, link, info, align, entry in sections:
        name = data[names + name_at:data.index(b"\0", names + name_at)]
        if name == b".comment":
            continue
        # Not the file offset: sections after .comment move with its length.
        digest.update(name + b"\0" + struct.pack("<IQQQIIQQ", kind, flags, address, size,
                                                 link, info, align, entry))
        if kind != 8:  # SHT_NOBITS has no bytes in the file.
            digest.update(data[offset:offset + size])
    return digest.hexdigest()


def main():
    table, built, names = sys.argv[1], sys.argv[2], sys.argv[3:]
    if table == "--print":
        for name in names:
            print(f"{fixture_hash(os.path.join(built, name))}  {name}")
        return 0
    want = {}
    for line in open(table):
        digest, name = line.split()
        want[name] = digest
    bad = 0
    for name in names:
        have = fixture_hash(os.path.join(built, name))
        if want.get(name) != have:
            print(f"{name}: built {have}, references taken from {want.get(name)}")
            bad += 1
    if bad:
        print("re-run subsystems/linux/profile/profile.sh and commit its outputs")
        return 1
    print(f"{len(names)} fixtures match their references")
    return 0


if __name__ == "__main__":
    sys.exit(main())
