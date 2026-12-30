"""Portable checks for Q8B first-install Android sparse media and live APFS headers."""
from bisect import bisect_left
from collections import defaultdict
from functools import lru_cache
import hashlib
from itertools import chain
import os
from pathlib import Path
import stat
from struct import Struct, error as StructError, iter_unpack, pack, unpack_from
import unicodedata
import zlib

from ufs_layout import BLOCK

HEADER = Struct("<I4H4I")
CHUNK = Struct("<HHII")
MAGIC = 0xED26FF3A
RAW = 0xCAC1
DONT_CARE = 0xCAC3
ZERO = bytes(BLOCK)
MAX_IMAGE = 512 << 20  # Bound the compact installation file, including its chunk table.
MAX_BLOCKS = 0xffffffff  # Android sparse v1 total_blks, in APFS blocks.
NXSB = 0x80000001
SPACEMAN = 0x80000005
PHYSICAL = 0x40000000
OMAP = 11
FSTREE = 14

# Independent of APFS UUIDs, object IDs, transactions, allocation and timestamps.
# Derived from the 26C5035r OS DMG's System/Library/Templates/Data after applying
# UniXNU's KEEP and READONLY link rules. See _check_template for serialization.
TEMPLATE_DIGEST = "1c69340c75ca59a9912b96ac16112bdd37a7f602ce4b6844c22a946531f509c3"
SETUP_MARKERS = (b".applesetupdone", b".skipbuddy", b"shadowhashdata", b"skipsetupitems",
                 b"kcpassword", b"autologinuser", b"com.apple.setupassistant.managed.plist")


def _apply(columns, value):
    result = 0
    while value:
        bit = value & -value
        result ^= columns[bit.bit_length() - 1]
        value ^= bit
    return result


@lru_cache(maxsize=32)
def _zero_power(power):
    """Linear update of the internal CRC register for 2**power zero blocks."""
    if not power:
        return tuple(zlib.crc32(ZERO, 0xffffffff ^ (1 << bit)) ^ 0xffffffff for bit in range(32))
    half = _zero_power(power - 1)
    return tuple(_apply(half, column) for column in half)


def crc_zeros(crc, blocks):
    """Android image_checksum includes holes as zeros. Skip them in logarithmic time."""
    value = crc ^ 0xffffffff
    for bit in range(blocks.bit_length()):
        if blocks & (1 << bit):
            value = _apply(_zero_power(bit), value)
    return value ^ 0xffffffff


def _index(stream, blocks):
    fields = HEADER.unpack(stream.read(HEADER.size))
    count, checksum = fields[-2:]
    if (fields[:-2] != (MAGIC, 1, 0, HEADER.size, CHUNK.size, BLOCK, blocks)
            or not 2 <= count <= blocks):
        raise ValueError("Expected a sparse v1.0 image of the full Data partition")
    extents = []
    position = crc = 0
    tail = b""
    overlap = max(map(len, SETUP_MARKERS)) - 1
    for index in range(count):
        kind, reserved, length, size = CHUNK.unpack(stream.read(CHUNK.size))
        # The producer emits maximal runs, beginning with the container at LBA 0.
        if (kind != (DONT_CARE if index % 2 else RAW) or reserved or not length
                or position + length > blocks
                or size != CHUNK.size + (length * BLOCK if kind == RAW else 0)):
            raise ValueError("Invalid APFS sparse chunk type, length or range")
        if kind == DONT_CARE:
            crc = crc_zeros(crc, length)
            tail = b""
        else:
            extents.append((position, length, stream.tell()))
            for _ in range(length):
                page = stream.read(BLOCK)
                if len(page) != BLOCK:
                    raise ValueError("Truncated APFS RAW block")
                crc = zlib.crc32(page, crc)
                text = tail + page.lower()
                if any(marker in text for marker in SETUP_MARKERS):
                    raise ValueError("Data contains account or Setup Assistant overrides")
                tail = text[-overlap:]
        position += length
    if position != blocks or stream.read(1) or crc != checksum:
        raise ValueError("APFS sparse coverage, end of file or CRC32 mismatch")
    return extents


def _object(page, oid, kind, subtype=0, *, continuation=()):
    actual, xid, obj_type, sub = unpack_from("<QQII", page, 8)
    if not xid or (actual, obj_type, sub) != (oid, kind, subtype):
        raise ValueError("Unexpected APFS object or transaction")
    low = high = 0
    # Only the first block has a header. Carry both sums across ring wrap.
    for chunk in chain((page[8:],), continuation):
        for (word,) in iter_unpack("<I", chunk):
            low += word
            high += low
    check = 0xffffffff - (low + high) % 0xffffffff
    if page[:8] != pack("<II", check, 0xffffffff - (low + check) % 0xffffffff):
        raise ValueError("APFS object checksum mismatch")
    return xid


def validate_superblock(page, blocks):
    """Check only block zero. A live container may have new transactions and volumes."""
    if (type(blocks) is not int or blocks <= 0 or len(page) != BLOCK
            or unpack_from("<4sIQ", page, 32) != (b"NXSB", BLOCK, blocks)):
        raise ValueError("Expected APFS NXSB with the exact Data block size and capacity")
    _object(page, 1, NXSB)
    if not any(page[72:88]):
        raise ValueError("Missing APFS container UUID")


def checkpoint_descriptors(nx, blocks):
    """Return the complete descriptor ring of a newly formatted, single-store container."""
    count, capacity, base, data = unpack_from("<IIqq", nx, 104)
    if (not 2 <= count <= min(4096, blocks - base) or not 0 < capacity <= blocks - data
            or capacity & 0x80000000  # Fragmented checkpoint stores use a tree.
            or min(base, data) <= 0 or not (base + count <= data or data + capacity <= base)):
        raise ValueError("Invalid APFS checkpoint areas")
    return base, base + count


def checkpoint_data(nx, checkpoint):
    """Physical blocks of this transaction in logical order, including zero continuations."""
    # Apple File System Reference (2020-06-22), pp. 30–31, 40–42.
    # https://developer.apple.com/support/downloads/Apple-File-System-Reference.pdf
    capacity, _, data = unpack_from("<Iqq", nx, 108)
    following, = unpack_from("<I", checkpoint, 132)
    start, used = unpack_from("<II", checkpoint, 144)
    if (start >= capacity or not 0 < used <= min(capacity, MAX_IMAGE // BLOCK)
            or following != (start + used) % capacity):
        raise ValueError("Invalid APFS checkpoint data ring")
    return tuple(data + (start + i) % capacity for i in range(used))


def _checkpoint(read, nx, blocks):
    """A clean single-store image has a current checkpoint matching block zero."""
    xid, = unpack_from("<Q", nx, 16)
    base, end = checkpoint_descriptors(nx, blocks)
    count = end - base
    current = {}
    for addr in range(base, end):
        page = read(addr)
        if page == ZERO:
            continue
        kind, = unpack_from("<I", page, 24)
        if kind not in (NXSB, PHYSICAL | 12):
            raise ValueError("Invalid APFS checkpoint descriptor")
        tx = _object(page, 1 if kind == NXSB else addr, kind)
        if tx > xid or (tx == xid and kind in current):
            raise ValueError("Newer or ambiguous APFS checkpoint")
        if tx == xid:
            current[kind] = addr, page

    if len(current) != 2:
        raise ValueError("Missing APFS checkpoint")
    addr, copy = current[NXSB]
    map_addr, mapping = current[PHYSICAL | 12]
    # Block zero may omit the ring indices and have updated I/O counters.
    next_desc, _, index, length = unpack_from("<4I", copy, 128)
    flags, entries = unpack_from("<II", mapping, 32)
    if (copy[8:128] != nx[8:128] or copy[152:984] != nx[152:984] or
            (any(nx[128:152]) and nx[128:152] != copy[128:152]) or
            length != 2 or index >= count or map_addr != base + index or
            addr != base + (index + 1) % count or next_desc != (index + length) % count or
            flags != 1 or not 0 < entries <= (BLOCK - 40) // 40):
        raise ValueError("Inconsistent APFS checkpoint")
    # cpm_count counts objects, cpm_size counts bytes and nx_xp_data_len
    # counts blocks. A large container's spaceman can span several blocks.
    # Format cross-check: linux-apfs/apfsprogs, apfsck/super.c, parse_cpoint_map (GPLv2).
    pages = checkpoint_data(nx, copy)
    spaceman, _, reaper = unpack_from("<3Q", nx, 152)
    covered = 0
    objects = {}
    for i in range(entries):
        kind, sub, size, pad, fs, oid, addr = unpack_from("<4IQQq", mapping, 40 + 40 * i)
        span, remainder = divmod(size, BLOCK)
        if (kind >> 16 != 0x8000 or pad or fs or not oid or oid in objects
                or remainder or not 0 < span <= len(pages) - covered or addr != pages[covered]
                or (span > 1 and (oid, kind, sub) != (spaceman, SPACEMAN, 0))):
            raise ValueError("Invalid APFS checkpoint mapping")
        tail = (read(pages[j]) for j in range(covered + 1, covered + span))
        if _object(read(addr), oid, kind, sub, continuation=tail) != xid:
            raise ValueError("Invalid APFS checkpoint transaction")
        objects[oid] = kind, sub
        covered += span
    if covered != len(pages):
        raise ValueError("Incomplete APFS checkpoint data coverage")
    if objects.get(spaceman) != (SPACEMAN, 0) or objects.get(reaper) != (0x80000011, 0):
        raise ValueError("Missing APFS space manager or reaper")


def _records(read, root, xid, objects=None):
    """Walk physical fixed-size object maps or the virtual, variable-size file tree."""
    physical = objects is None
    seen = set()
    pending = [(root, None)]
    total = 0
    while pending:
        oid, expected_level = pending.pop()
        if oid in seen:
            raise ValueError("Repeated APFS tree node")
        seen.add(oid)
        is_root = expected_level is None
        kind = 2 if is_root else 3
        tx, addr = (xid, oid) if physical else objects[oid]
        page = read(addr)
        actual = _object(page, oid, kind | PHYSICAL if physical else kind, OMAP if physical else FSTREE)
        flags, level, keys, toc, length, free, space = unpack_from("<HHI4H", page, 32)
        stride = 4 if physical else 8
        first = 56 + length
        end = BLOCK - 40 if is_root else BLOCK
        if (actual > tx or (not physical and actual != tx) or flags != is_root + 2 * (level == 0) + 4 * physical
                or (not is_root and level != expected_level) or toc or not keys or keys * stride > length
                or first + free + space > end):
            raise ValueError("Invalid APFS tree node")
        if is_root:
            node_size, = unpack_from("<I", page, end + 4)
            expected_keys, expected_nodes = unpack_from("<QQ", page, end + 24)
            if node_size != BLOCK:
                raise ValueError("Invalid APFS tree block size")
        for offset in range(56, 56 + keys * stride, stride):
            if physical:
                key, value = unpack_from("<HH", page, offset)
                klen, vlen = 16, 8 if level else 16
            else:
                key, klen, value, vlen = unpack_from("<4H", page, offset)
            if (klen < 8 or key + klen > free or not 0 < vlen <= value
                    or end - value < first + free + space):
                raise ValueError("Invalid APFS tree offsets")
            start = end - value
            if level:
                if vlen != 8:
                    raise ValueError("Invalid APFS child reference")
                child, = unpack_from("<Q", page, start)
                pending.append((child, level - 1))
            else:
                total += 1
                yield page[first + key:first + key + klen], page[start:start + vlen]
    if total != expected_keys or len(seen) != expected_nodes:
        raise ValueError("Incomplete APFS tree")


def _object_map(read, addr, xid):
    page = read(addr)
    tx = _object(page, addr, PHYSICAL | OMAP)
    _, snapshots, kind, _, root = unpack_from("<4IQ", page, 32)
    if tx > xid or snapshots or kind != PHYSICAL | 2:
        raise ValueError("Invalid APFS object map")
    objects = {}
    for key, value in _records(read, root, tx):
        oid, version = unpack_from("<QQ", key)
        flags, size, block = unpack_from("<IIq", value)
        if not 0 < version <= tx or oid in objects or not oid or flags or size != BLOCK or block <= 0:
            raise ValueError("Invalid APFS object mapping")
        objects[oid] = version, block
    return objects


def _template_records(read, blocks):
    nx = read(0)
    validate_superblock(nx, blocks)
    xid, = unpack_from("<Q", nx, 16)
    next_oid, next_xid = unpack_from("<QQ", nx, 88)
    omap, = unpack_from("<Q", nx, 160)
    volume, = unpack_from("<Q", nx, 184)
    if (next_xid != xid + 1 or not 1024 <= volume < next_oid
            or any(nx[192:984]) or any(nx[1296:1312])):
        raise ValueError("Expected a single fresh APFS volume")
    _checkpoint(read, nx, blocks)
    volumes = _object_map(read, omap, xid)
    if volumes.keys() != {volume}:
        raise ValueError("Unexpected APFS volume mapping")
    tx, addr = volumes[volume]
    ap = read(addr)
    if (_object(ap, volume, 13) != tx or ap[32:40] != b"APSB\0\0\0\0" or not any(ap[240:256])
            or ap[704:709] != b"Data\0" or any(ap[964:966]) or any(ap[72:88]) or any(ap[216:224])
            or unpack_from("<Q", ap, 264)[0] != 1):
        raise ValueError("Expected a single unencrypted Data volume without quotas or snapshots")
    omap, root = unpack_from("<QQ", ap, 128)
    yield from _records(read, root, tx, _object_map(read, omap, tx))


def _text(raw):
    if b"\0" in raw:
        raise ValueError("Embedded NUL in APFS name")
    return unicodedata.normalize("NFD", raw.decode("utf-8"))


def _check_template(read, records):
    """Compare the live file tree with the clean OS template, including dslocal."""
    inodes = {}
    entries = defaultdict(dict)
    attrs = defaultdict(dict)
    extents = defaultdict(list)
    for key, value in records:
        tag, = unpack_from("<Q", key)
        kind, oid = tag >> 60, tag & ((1 << 60) - 1)
        if kind == 3:  # inode
            parent, stream = unpack_from("<QQ", value)
            if oid in inodes or stream != oid:
                raise ValueError("Invalid template inode")
            inodes[oid] = parent, unpack_from("<IIH", value, 72)
        elif kind == 9:  # hashed directory record
            name = _text(key[12:-1])
            if (not name or "/" in name or key[-1] or name in entries[oid]
                    or unpack_from("<I", key, 8)[0] & 1023 != len(key) - 12):
                raise ValueError("Invalid template directory entry")
            entries[oid][name], = unpack_from("<Q", value)
        elif kind == 4:  # extended attribute
            name = key[10:-1]
            flags, size = unpack_from("<HH", value)
            if key[-1] or size != len(value) - 4 or name in attrs[oid]:
                raise ValueError("Invalid template attribute")
            if name == b"com.apple.ResourceFork" and flags == 1:
                attrs[oid][name], = unpack_from("<Q", value, 4)
            elif name == b"com.apple.fs.symlink" and flags == 6 and not value[-1]:
                attrs[oid][name] = _text(value[4:-1]).encode()
            elif name == b"com.apple.decmpfs" and flags == 2:
                attrs[oid][name] = value
            elif name != b"com.apple.rootless":
                raise ValueError("Unexpected template attribute")
        elif kind == 8:  # file extent
            offset, = unpack_from("<Q", key, 8)
            length, block, crypto = unpack_from("<3Q", value)
            if not length or length % BLOCK or crypto or not block:
                raise ValueError("Invalid template file extent")
            extents[oid].append((offset, length, block))
        elif kind != 6:  # data stream reference
            raise ValueError("Unexpected template record")

    def fork_digest(oid):
        digest = hashlib.sha256()
        position = 0
        for offset, size, addr in sorted(extents.pop(oid, ())):
            if offset != position or size > MAX_IMAGE:
                raise ValueError("Invalid template file range")
            for block in range(addr, addr + size // BLOCK):
                digest.update(read(block))
            position += size
        return digest.digest()

    paths = {}
    pending = [("", 2)]
    while pending:
        prefix, parent = pending.pop()
        for name, oid in entries.pop(parent, {}).items():
            path = prefix + name
            owner, metadata = inodes.pop(oid)
            if owner != parent or len(path) > 1024:
                raise ValueError("Invalid template path")
            paths[path] = oid, metadata
            if stat.S_ISDIR(metadata[2]):
                pending.append((path + "/", oid))

    # For each NFD path, hash owner, mode, link target and the regular file's
    # block-padded data, inline compression attribute and resource fork, in order.
    digest = hashlib.sha256()
    for path, (oid, (uid, gid, mode)) in sorted(paths.items()):
        extra = attrs[oid]
        target = extra.get(b"com.apple.fs.symlink", b"")
        digest.update(path.encode() + b"\0" + pack("<IIH", uid, gid, mode) + target + b"\0")
        if stat.S_ISREG(mode):
            digest.update(fork_digest(oid))
            digest.update(hashlib.sha256(extra.get(b"com.apple.decmpfs", b"")).digest())
            digest.update(fork_digest(extra.get(b"com.apple.ResourceFork")))
    if (inodes.keys() != {2, 3} or entries != {1: {"root": 2, "private-dir": 3}}
            or extents or digest.hexdigest() != TEMPLATE_DIGEST):
        raise ValueError("Data differs from the unconfigured 26C5035r template")


def validate_image(path, blocks) -> list[tuple[int, int, int]]:
    """Return (relative LBA, blocks, file byte offset) for each checked RAW run."""
    path = Path(path)
    before = path.lstat()
    if (type(blocks) is not int or not 0 < blocks <= MAX_BLOCKS or not stat.S_ISREG(before.st_mode)
            or not HEADER.size < before.st_size <= MAX_IMAGE):
        raise ValueError("Invalid APFS partition size or sparse file")

    with path.open("rb") as stream:
        if not os.path.samestat(before, os.fstat(stream.fileno())):
            raise ValueError("APFS image changed while opening")
        try:
            extents = _index(stream, blocks)

            def read(addr):
                if not 0 <= addr < blocks:
                    raise ValueError("APFS block outside partition")
                first, count, offset = extents[bisect_left(extents, (addr + 1,)) - 1]
                if addr >= first + count:
                    # The installer leaves holes intact on used disks. Every
                    # descriptor slot and every referenced block must be RAW.
                    raise ValueError("APFS metadata or file data falls in a sparse hole")
                stream.seek(offset + (addr - first) * BLOCK)
                page = stream.read(BLOCK)
                if len(page) != BLOCK:
                    raise ValueError("Truncated APFS image")
                return page

            _check_template(read, _template_records(read, blocks))
        except (StructError, KeyError) as error:
            raise ValueError("Truncated or incomplete APFS objects") from error
    after = path.lstat()
    if (not os.path.samestat(before, after) or before.st_size != after.st_size
            or before.st_mtime_ns != after.st_mtime_ns or before.st_ctime_ns != after.st_ctime_ns):
        raise ValueError("APFS image changed during verification")
    return extents
