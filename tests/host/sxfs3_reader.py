#!/usr/bin/env python3
"""An independent reader of SxFS v3 images.

Written from docs/fs/SXFS_V3_FORMAT.md alone, without the C header or the C
validator, so that agreement between the two says the specification is
complete enough to implement. It replays the journal, applies the rules of
"What a reader checks" and prints the same report as
tests/host/sxfs3_fixture_test.c:

    verdict ok|readonly|refused|corrupt
    inodes N, orphans N, unreachable N, leaked N, replayed N   (mountable only)
    tree
    <path> <f|d|l> <perm> <uid> <gid> <size> <links> <ino> <gen> <mtime>.<ns> <crc|->

Usage: sxfs3_reader.py IMAGE [--why]
"""

from __future__ import annotations

import mmap
import struct
import sys

BLOCK = 4096
PER_GROUP = 32768
HEADER = 32

KINDS = {name: int.from_bytes(name.encode(), "little") for name in
         ("SX3C", "SX3E", "SX3D", "SX3I", "SX3X", "SX3J", "SX3T", "SX3K")}

S_IFMT, S_IFREG, S_IFDIR, S_IFLNK = 0o170000, 0o100000, 0o040000, 0o120000
INLINE, INDEXED = 1, 2
UNWRITTEN = 1
TREE_MAGIC = 0x3358


def _crc_table() -> list[int]:
    table = []
    for byte in range(256):
        value = byte
        for _ in range(8):
            value = (value >> 1) ^ (0x82F63B78 if value & 1 else 0)
        table.append(value)
    return table


_TABLE = _crc_table()


def crc(seed: int, data: bytes) -> int:
    """CRC32C continued from `seed`; crc(0, x) is the standard CRC32C."""
    value = ~seed & 0xFFFFFFFF
    table = _TABLE
    for byte in data:
        value = table[(value ^ byte) & 0xFF] ^ (value >> 8)
    return ~value & 0xFFFFFFFF


def crc_zeroed(seed: int, data: bytes, at: int) -> int:
    """CRC of `data` with the 4-byte field at `at` read as zero."""
    return crc(seed, data[:at] + b"\0\0\0\0" + data[at + 4:])


class Refused(Exception):
    pass


class Corrupt(Exception):
    pass


# Superblock fields, in on-disk order (docs: "Superblock").
SB_FORMAT = "<8sIIQQQIIQQIIQQIIQQQ16s16s64sQQQIIIIQQQ"
SB_FIELDS = ("magic version checksum compat ro_compat incompat block_size blocks_per_group "
             "total_blocks free_blocks group_count gdt_blocks gdt_block journal_block "
             "journal_blocks flags root_ino orphan_head sequence uuid hash_seed label created "
             "last_mount last_write inode_size chunk_inodes max_name error_policy used_inodes "
             "backup0 backup1").split()
assert struct.calcsize(SB_FORMAT) == 280

INODE_FORMAT = "<IHHQIIIIQQqIIqqIIqQQ16s128s"
INODE_FIELDS = ("checksum mode flags ino generation link_count uid gid size allocated mtime "
                "mtime_ns ctime_ns ctime atime atime_ns btime_ns btime parent xattr reserved "
                "data").split()
assert struct.calcsize(INODE_FORMAT) == 256

GD_FORMAT = "<QQIIIIII20sI"
GD_FIELDS = ("bitmap chunk_table free_blocks free_inodes chunk_count largest flags "
             "bitmap_checksum reserved checksum").split()
assert struct.calcsize(GD_FORMAT) == 64


def ceil_div(a: int, b: int) -> int:
    return -(-a // b)


def parse_superblock(raw: bytes) -> dict:
    sb = dict(zip(SB_FIELDS, struct.unpack_from(SB_FORMAT, raw)))
    sb["raw"] = bytes(raw[:512])
    return sb


def superblock_class(sb: dict, volume_blocks: int) -> str:
    """'writable', 'readonly' or 'refused', by rule 1."""
    if sb["magic"] != b"SXFS\0\0\0\0" or sb["version"] != 3:
        return "refused"
    if sb["checksum"] != crc_zeroed(0, sb["raw"], 12):
        return "refused"
    if (sb["block_size"], sb["blocks_per_group"], sb["inode_size"], sb["chunk_inodes"],
            sb["max_name"]) != (4096, 32768, 256, 64, 255):
        return "refused"
    if sb["error_policy"] > 2 or sb["flags"] & ~3:
        return "refused"
    total = sb["total_blocks"]
    if total < 4096 or total > 1 << 48 or total > volume_blocks:
        return "refused"
    groups = ceil_div(total, PER_GROUP)
    if sb["group_count"] != groups or sb["gdt_blocks"] != ceil_div(groups, 64) or sb["gdt_block"] != 1:
        return "refused"
    journal_end = sb["journal_block"] + sb["journal_blocks"]
    if (sb["journal_blocks"] < 64 or sb["journal_block"] < 1 + sb["gdt_blocks"]
            or journal_end > PER_GROUP or journal_end > total):
        return "refused"
    if sb["root_ino"] == 0:
        return "refused"
    if sb["backup0"] != (PER_GROUP if total > PER_GROUP else 0) or sb["backup1"] != total - 1:
        return "refused"
    if sb["incompat"]:
        return "refused"
    if sb["ro_compat"]:
        return "readonly"
    return "writable"


class Volume:
    def __init__(self, data: bytes):
        self.image = bytearray(data)
        self.blocks = len(data) // BLOCK
        self.replayed = 0

    # ---- raw access --------------------------------------------------------

    def block(self, number: int) -> bytes:
        if number < 0 or number >= self.total:
            raise Corrupt("a block outside the volume")
        return bytes(self.image[number * BLOCK:(number + 1) * BLOCK])

    def header_ok(self, data: bytes, kind: str, where: int, owner: int) -> bool:
        magic, checksum, block, _sequence, block_owner = struct.unpack_from("<IIQQQ", data)
        return (magic == KINDS[kind] and block == where and block_owner == owner
                and checksum == crc_zeroed(self.seed, data, 4))

    def descriptor(self, group: int) -> dict:
        offset = (1 + group // 64) * BLOCK + (group % 64) * 64
        raw = bytes(self.image[offset:offset + 64])
        gd = dict(zip(GD_FIELDS, struct.unpack_from(GD_FORMAT, raw)))
        gd["raw"] = raw
        return gd

    def group_size(self, group: int) -> int:
        return min(PER_GROUP, self.total - group * PER_GROUP)

    def marked(self, number: int) -> bool:
        bitmap = self.descriptor(number // PER_GROUP)["bitmap"]
        bit = number % PER_GROUP
        return bool(self.image[bitmap * BLOCK + bit // 8] >> (bit % 8) & 1)

    # ---- the journal -------------------------------------------------------

    def replay(self) -> None:
        sb = self.sb
        start, count = sb["journal_block"], sb["journal_blocks"]
        head = self.block(start)
        first_sequence, first_block, blocks = struct.unpack_from("<QII", head, HEADER)
        if not self.header_ok(head, "SX3J", start, 0) or blocks != count or not 1 <= first_block < count:
            raise Refused("journal superblock")

        def advance(position: int) -> int:
            return 1 if position + 1 == count else position + 1

        position, sequence = first_block, first_sequence
        for _ in range(count):
            writes = []
            checksum = self.seed
            cursor = position
            used = 0
            committed = False
            while True:
                data = self.block(start + cursor)
                if struct.unpack_from("<Q", data, 16)[0] != sequence:
                    break
                if self.header_ok(data, "SX3T", start + cursor, 0):
                    tags = struct.unpack_from("<I", data, HEADER)[0]
                    if not 1 <= tags <= 507:
                        break
                    checksum = crc(checksum, data)
                    homes = struct.unpack_from(f"<{tags}Q", data, HEADER + 8)
                    if any(h >= self.total or start <= h < start + count for h in homes):
                        break
                    for home in homes:
                        cursor = advance(cursor)
                        used += 1
                        payload = self.block(start + cursor)
                        checksum = crc(checksum, payload)
                        writes.append((home, payload))
                    cursor = advance(cursor)
                    used += 1
                    if used >= count:
                        break
                    continue
                if writes and self.header_ok(data, "SX3K", start + cursor, 0):
                    commit_sequence, _time, commit_checksum = struct.unpack_from("<QQI", data, HEADER)
                    committed = commit_sequence == sequence and commit_checksum == checksum
                break
            if not committed:
                return
            for home, payload in writes:
                self.image[home * BLOCK:(home + 1) * BLOCK] = payload
            self.replayed += 1
            sequence += 1
            position = advance(cursor)

    # ---- inodes ------------------------------------------------------------

    def raw_inode(self, ino: int) -> bytes:
        chunk = (ino // 64) * 4
        slot = ino % 64
        offset = (chunk + slot // 16) * BLOCK + (slot % 16) * 256
        return bytes(self.image[offset:offset + 256])

    def inode_ok(self, ino: int, raw: bytes) -> dict | None:
        node = dict(zip(INODE_FIELDS, struct.unpack_from(INODE_FORMAT, raw)))
        if node["checksum"] != crc_zeroed(self.seed, raw, 0) or node["ino"] != ino:
            return None
        kind = node["mode"] & S_IFMT
        if kind not in (S_IFREG, S_IFDIR, S_IFLNK) or node["flags"] & ~3:
            return None
        if max(node["mtime_ns"], node["ctime_ns"], node["atime_ns"], node["btime_ns"]) >= 10**9:
            return None
        if any(node["reserved"]):
            return None
        if kind == S_IFDIR:
            if node["flags"] & INLINE or node["size"] % BLOCK or node["link_count"] > 1:
                return None
        else:
            if node["flags"] & INDEXED:
                return None
            if kind == S_IFLNK and not 1 <= node["size"] <= 4095:
                return None
            if node["flags"] & INLINE:
                if node["size"] > 128 or any(node["data"][node["size"]:]):
                    return None
        return node

    # ---- ownership ---------------------------------------------------------

    def own(self, first: int, count: int) -> None:
        if first < 0 or first + count > self.total:
            raise Corrupt("a claim outside the volume")
        for number in range(first, first + count):
            if number in self.owned:
                raise Corrupt("a block with two owners")
            self.owned.add(number)
            if not self.marked(number):
                raise Corrupt("an owned block marked free")

    # ---- extent trees ------------------------------------------------------

    def tree(self, ino: int, data: bytes, offset: int, capacity: int, low: int, high: int,
             depth_wanted: int | None, out: list, nodes: list) -> None:
        magic, count, cap, depth = struct.unpack_from("<HHHH", data, offset)
        if magic != TREE_MAGIC or cap != capacity or count > capacity or depth > 4:
            raise Corrupt("a tree header")
        if depth_wanted is not None and (depth != depth_wanted or count == 0):
            raise Corrupt("a node at the wrong depth")
        entries = [struct.unpack_from("<QQQ", data, offset + 8 + 24 * i) for i in range(count)]
        if depth == 0:
            for logical, physical, rest in entries:
                length, flags = rest & 0xFFFFFFFF, rest >> 32
                if (length == 0 or flags & ~UNWRITTEN or physical == 0 or physical >= self.total
                        or length > self.total - physical):
                    raise Corrupt("an extent")
                if logical < low or logical + length > high:
                    raise Corrupt("an extent outside its range")
                out.append((logical, physical, length, flags))
            return
        if count == 0:
            raise Corrupt("an empty index")
        for i, (logical, child, reserved) in enumerate(entries):
            end = entries[i + 1][0] if i + 1 < count else high
            if reserved or logical < low or logical >= end or end > high:
                raise Corrupt("index order")
            node = self.block(child)
            if not self.header_ok(node, "SX3E", child, ino):
                raise Corrupt("an extent node")
            self.own(child, 1)
            nodes.append(child)
            self.tree(ino, node, HEADER, 169, logical, end, depth - 1, out, nodes)

    def contents(self, ino: int) -> None:
        """Takes ownership of what an inode holds; checks its tree."""
        node = self.inodes[ino]
        if "extents" in node:
            return
        held = 0
        if node["xattr"]:
            self.xattr(ino, node["xattr"])
            self.own(node["xattr"], 1)
            held += 1
        extents: list = []
        nodes: list = []
        if not node["flags"] & INLINE:
            self.tree(ino, node["data"], 0, 5, 0, (2**64 - 1) // BLOCK, None, extents, nodes)
            previous_end = None
            for logical, physical, length, _flags in extents:
                if previous_end is not None and logical < previous_end:
                    raise Corrupt("extents overlap")
                previous_end = logical + length
                self.own(physical, length)
                held += length
            held += len(nodes)
        node["extents"] = extents
        if held != node["allocated"]:
            raise Corrupt("allocated_blocks")

    def xattr(self, ino: int, where: int) -> None:
        data = self.block(where)
        if not self.header_ok(data, "SX3X", where, ino):
            raise Corrupt("an xattr block")
        count, used = struct.unpack_from("<II", data, HEADER)
        area = data[HEADER + 8:]
        if used > len(area) or used % 4:
            raise Corrupt("xattr used")
        offset, found = 0, 0
        while offset < used:
            if used - offset < 4:
                raise Corrupt("xattr entry")
            namespace, name_length, value_length = struct.unpack_from("<BBH", area, offset)
            size = (4 + name_length + value_length + 3) & ~3
            if not 1 <= namespace <= 3 or name_length == 0 or size > used - offset:
                raise Corrupt("xattr entry")
            offset += size
            found += 1
        if any(area[used:]) or found != count:
            raise Corrupt("xattr block")

    def read(self, ino: int) -> bytes:
        node = self.inodes[ino]
        if node["flags"] & INLINE:
            return node["data"][:node["size"]]
        out = bytearray()
        size = node["size"]
        for logical in range(ceil_div(size, BLOCK)):
            chunk = bytes(BLOCK)
            for first, physical, length, flags in node["extents"]:
                if first <= logical < first + length:
                    if not flags & UNWRITTEN:
                        chunk = self.block(physical + logical - first)
                    break
            out += chunk
        return bytes(out[:size])

    # ---- directories -------------------------------------------------------

    def name_hash(self, name: bytes) -> int:
        return crc(crc(0, self.sb["hash_seed"]), name) & ~1

    def dir_block(self, ino: int, logical: int) -> tuple[int, bytes]:
        for first, physical, length, _flags in self.inodes[ino]["extents"]:
            if first <= logical < first + length:
                where = physical + logical - first
                return where, self.block(where)
        raise Corrupt("a directory block missing")

    def index(self, ino: int, logical: int, depth_wanted: int | None) -> list:
        where, data = self.dir_block(ino, logical)
        if not self.header_ok(data, "SX3I", where, ino):
            raise Corrupt("an index block")
        count, capacity, depth = struct.unpack_from("<HHB", data, HEADER)
        if (capacity != 507 or not 1 <= count <= capacity or depth > 1 or any(data[HEADER + 5:HEADER + 8])
                or (depth_wanted is not None and depth != depth_wanted)):
            raise Corrupt("an index header")
        entries = [struct.unpack_from("<II", data, HEADER + 8 + 8 * i) for i in range(count)]
        if entries[0][0] != 0:
            raise Corrupt("index entry 0")
        for (previous, _), (current, _) in zip(entries, entries[1:]):
            if (current & ~1) < (previous & ~1) or ((current & ~1) == (previous & ~1) and not current & 1):
                raise Corrupt("index hashes")
        return [depth] + entries

    @staticmethod
    def covers(entries: list, i: int, value: int) -> bool:
        low = entries[i][0] & ~1
        if value < low:
            return False
        if i + 1 == len(entries):
            return True
        high, continues = entries[i + 1][0] & ~1, entries[i + 1][0] & 1
        return value < high or (value == high and bool(continues))

    def leaf(self, ino: int, logical: int, route: list, names: list) -> list:
        where, data = self.dir_block(ino, logical)
        if not self.header_ok(data, "SX3D", where, ino):
            raise Corrupt("a leaf")
        offset = HEADER
        found = []
        while offset < BLOCK:
            if offset + 12 > BLOCK:
                raise Corrupt("a record")
            target, length, name_length, kind = struct.unpack_from("<QHBB", data, offset)
            if length < 12 or length % 8 or length > BLOCK - offset:
                raise Corrupt("a record length")
            if target:
                name = data[offset + 12:offset + 12 + name_length]
                if (length < (12 + name_length + 7) & ~7 or name_length == 0 or b"/" in name
                        or b"\0" in name or name in (b".", b"..") or not 1 <= kind <= 3
                        or any(data[offset + 12 + name_length:offset + length])):
                    raise Corrupt("a record")
                value = self.name_hash(name)
                for entries, i in route:
                    if not self.covers(entries, i, value):
                        raise Corrupt("a name in the wrong leaf")
                names.append(name)
                found.append((name, target, kind))
            offset += length
        return found

    def directory(self, ino: int, path: str) -> None:
        node = self.inodes[ino]
        if node["link_count"] != 1:
            raise Corrupt("a directory's links")
        self.contents(ino)
        self.emit(path, ino)
        blocks = node["size"] // BLOCK
        expected = 0
        for logical, _physical, length, flags in node["extents"]:
            if logical != expected or flags & UNWRITTEN:
                raise Corrupt("a directory with a hole")
            expected += length
        if expected != blocks:
            raise Corrupt("a directory's size")
        names: list = []
        records: list = []
        if not node["flags"] & INDEXED:
            if blocks > 1:
                raise Corrupt("an unindexed directory of several blocks")
            if blocks == 1:
                records += self.leaf(ino, 0, [], names)
        else:
            if blocks < 2:
                raise Corrupt("an indexed directory too short")
            root = self.index(ino, 0, None)
            depth, entries = root[0], root[1:]
            reached = {0}
            for i, (_hash, target) in enumerate(entries):
                if target == 0 or target >= blocks or target in reached:
                    raise Corrupt("an index target")
                reached.add(target)
                if depth == 0:
                    records += self.leaf(ino, target, [(entries, i)], names)
                    continue
                inner = self.index(ino, target, 0)[1:]
                for j, (_h, leaf) in enumerate(inner):
                    if leaf == 0 or leaf >= blocks or leaf in reached:
                        raise Corrupt("an index target")
                    reached.add(leaf)
                    records += self.leaf(ino, leaf, [(entries, i), (inner, j)], names)
            if len(reached) != blocks:
                raise Corrupt("an unreached directory block")
        if len(set(names)) != len(names):
            raise Corrupt("a name twice")
        for name, target, kind in records:
            child = self.inodes.get(target)
            if child is None or child["link_count"] == 0:
                raise Corrupt("an entry naming nothing")
            mode = child["mode"] & S_IFMT
            if kind != {S_IFREG: 1, S_IFDIR: 2, S_IFLNK: 3}[mode]:
                raise Corrupt("an entry's type")
            child_path = ("" if path == "/" else path) + "/" + name.decode("latin-1")
            if mode == S_IFDIR:
                if target in self.reached or child["parent"] != ino:
                    raise Corrupt("a directory's name or parent")
                self.reached.add(target)
                self.directory(target, child_path)
            else:
                self.names[target] = self.names.get(target, 0) + 1
                self.reached.add(target)
                self.contents(target)
                self.emit(child_path, target)

    def emit(self, path: str, ino: int) -> None:
        node = self.inodes[ino]
        mode = node["mode"] & S_IFMT
        letter = {S_IFREG: "f", S_IFDIR: "d", S_IFLNK: "l"}[mode]
        digest = "-" if mode == S_IFDIR else f"{crc(0, self.read(ino)):08x}"
        self.lines.append(
            f"{path} {letter} {node['mode'] & 0o7777:04o} {node['uid']} {node['gid']} {node['size']} "
            f"{node['link_count']} {ino} {node['generation']} {node['mtime']}.{node['mtime_ns']:09d} {digest}")

    # ---- the whole volume --------------------------------------------------

    def check(self) -> list[str]:
        if self.blocks < 1:
            raise Refused("empty")
        self.total = self.blocks
        self.sb = parse_superblock(self.image[:512])
        if superblock_class(self.sb, self.blocks) == "refused":
            raise Refused("superblock")
        self.total = self.sb["total_blocks"]
        self.seed = crc(0, self.sb["uuid"])
        self.replay()
        self.sb = parse_superblock(self.image[:512])
        mount = superblock_class(self.sb, self.blocks)
        if mount == "refused":
            raise Refused("superblock after replay")
        self.total = self.sb["total_blocks"]
        self.seed = crc(0, self.sb["uuid"])
        groups = self.sb["group_count"]
        for g in range(groups):
            gd = self.descriptor(g)
            first, size = g * PER_GROUP, self.group_size(g)
            index = g.to_bytes(4, "little")
            if (gd["checksum"] != crc_zeroed(crc(self.seed, index), gd["raw"], 60) or gd["flags"]
                    or any(gd["reserved"]) or not first <= gd["bitmap"] < first + size
                    or (gd["chunk_table"] and not first <= gd["chunk_table"] < first + size)
                    or gd["free_blocks"] > size or gd["largest"] > gd["free_blocks"]
                    or gd["free_inodes"] > gd["chunk_count"] * 64):
                raise Refused("group descriptor")
            if gd["bitmap_checksum"] != crc(self.seed, self.block(gd["bitmap"])):
                raise Refused("bitmap")

        self.owned: set[int] = set()
        for which, where in enumerate((self.sb["backup0"], self.sb["backup1"])):
            if where == 0:
                continue
            copy = parse_superblock(self.block(where)[:512])
            if superblock_class(copy, self.blocks) == "refused" or copy["uuid"] != self.sb["uuid"]:
                raise Corrupt("a backup superblock")
            self.own(where, 1 + self.sb["gdt_blocks"] if which == 0 else 1)
        self.own(0, 1)
        self.own(1, self.sb["gdt_blocks"])
        self.own(self.sb["journal_block"], self.sb["journal_blocks"])
        for g in range(groups):
            self.own(self.descriptor(g)["bitmap"], 1)

        self.inodes: dict[int, dict] = {}
        for g in range(groups):
            gd = self.descriptor(g)
            first, size = g * PER_GROUP, self.group_size(g)
            chunks = free = 0
            table, hops = gd["chunk_table"], 0
            while table:
                hops += 1
                if hops > size or not first <= table < first + size:
                    raise Corrupt("a chunk table chain")
                data = self.block(table)
                if not self.header_ok(data, "SX3C", table, 0):
                    raise Corrupt("a chunk table")
                following, count, reserved = struct.unpack_from("<QII", data, HEADER)
                if count > 253 or reserved:
                    raise Corrupt("a chunk table")
                self.own(table, 1)
                for i in range(count):
                    relative, entry_reserved, mask = struct.unpack_from("<IIQ", data, HEADER + 16 + 16 * i)
                    if entry_reserved or relative % 4 or relative + 4 > size:
                        raise Corrupt("a chunk entry")
                    self.own(first + relative, 4)
                    chunks += 1
                    for slot in range(64):
                        ino = (first + relative) // 4 * 64 + slot
                        raw = self.raw_inode(ino)
                        if mask >> slot & 1:
                            free += 1
                            if any(raw[:16]) or any(raw[20:]):
                                raise Corrupt("a free slot in use")
                            continue
                        node = self.inode_ok(ino, raw)
                        if node is None:
                            raise Corrupt("an inode")
                        self.inodes[ino] = node
                table = following
            if chunks != gd["chunk_count"] or free != gd["free_inodes"]:
                raise Corrupt("inode counts")

        orphans: set[int] = set()
        cursor = self.sb["orphan_head"]
        while cursor:
            node = self.inodes.get(cursor)
            if node is None or node["link_count"] != 0 or cursor in orphans:
                raise Corrupt("the orphan list")
            orphans.add(cursor)
            cursor = node["parent"]

        root_ino = self.sb["root_ino"]
        root = self.inodes.get(root_ino)
        if root is None or root["mode"] & S_IFMT != S_IFDIR or root["parent"] != root_ino:
            raise Corrupt("the root")
        self.reached = {root_ino}
        self.names: dict[int, int] = {}
        self.lines: list[str] = []
        self.directory(root_ino, "/")

        unreachable = 0
        for ino in sorted(self.inodes):
            node = self.inodes[ino]
            if ino in self.reached:
                if node["mode"] & S_IFMT != S_IFDIR and self.names.get(ino, 0) != node["link_count"]:
                    raise Corrupt("a link count")
                continue
            if ino not in orphans:
                if node["link_count"] == 0:
                    raise Corrupt("a zero link count off the orphan list")
                unreachable += 1
            self.contents(ino)

        leaked = 0
        for g in range(groups):
            gd = self.descriptor(g)
            bits = self.block(gd["bitmap"])
            size = self.group_size(g)
            clear = run = longest = 0
            for bit in range(PER_GROUP):
                marked = bits[bit // 8] >> (bit % 8) & 1
                if bit >= size:
                    if not marked:
                        raise Corrupt("padding bits")
                    continue
                if marked:
                    run = 0
                    if g * PER_GROUP + bit not in self.owned:
                        leaked += 1
                else:
                    clear += 1
                    run += 1
                    longest = max(longest, run)
            if clear != gd["free_blocks"] or gd["largest"] > longest:
                raise Corrupt("free-space summary")

        return ["verdict " + ("readonly" if mount == "readonly" else "ok"),
                f"inodes {len(self.inodes)}", f"orphans {len(orphans)}", f"unreachable {unreachable}",
                f"leaked {leaked}", f"replayed {self.replayed}", "tree"] + sorted(self.lines)


def report(path: str) -> tuple[list[str], str]:
    """The report for an image, and why it was refused or corrupt."""
    with open(path, "rb") as file:
        with mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as data:
            volume = Volume(data)
    try:
        return volume.check(), ""
    except Refused as error:
        return ["verdict refused"], str(error)
    except Corrupt as error:
        return ["verdict corrupt"], str(error)


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 2
    lines, why = report(sys.argv[1])
    print("\n".join(lines))
    if why and "--why" in sys.argv[2:]:
        print(f"({why})", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
