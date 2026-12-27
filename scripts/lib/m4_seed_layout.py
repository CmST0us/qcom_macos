"""Read the active Data superblock of a clean, single-volume Q8B DBRDISK1 seed."""
from bisect import bisect_right
from pathlib import Path
import runpy
from struct import unpack_from
import sys
from uuid import UUID


def _seed_tools():
    scripts = Path(__file__).resolve().parents[2] / "third_party/UniXNU/scripts"
    saved = sys.path.copy()
    try:
        sys.path.insert(0, str(scripts))
        tools = runpy.run_path(str(scripts / "make-macos-data-seed.py"))
        return tools["packed_ramdisk"], tools["fletcher64"]
    finally:
        sys.path[:] = saved


packed_ramdisk, fletcher64 = _seed_tools()
PAGE = 4096
BLOCKS = 10 * 1024**3 // PAGE
ZERO = bytes(PAGE)
NXSB = 0x80000001
CHECKPOINT_MAP = 0x4000000C
BTREE = 0x40000002


def _header(page, oid, kind, subtype=0):
    actual, xid, obj_type, sub = unpack_from("<QQII", page, 8)
    if (not xid or (actual, obj_type, sub) != (oid, kind, subtype) or
            page[:8] != fletcher64(page[8:])):
        raise ValueError(f"Invalid APFS object {oid} (expected type {kind:#x})")
    return xid


def _checkpoint(read, nx, xid):
    # Apple File System Reference, Container. Both areas must be contiguous rings.
    count, capacity, base, data = unpack_from("<IIqq", nx, 104)
    if (not 2 <= count <= BLOCKS - base or not 0 < capacity <= BLOCKS - data or
            min(base, data) <= 0 or not (base + count <= data or data + capacity <= base)):
        raise ValueError("Invalid APFS checkpoint areas")
    current = {}
    for addr in range(base, base + count):
        page = read(addr)
        if page == ZERO:
            continue
        kind, = unpack_from("<I", page, 24)
        if kind == NXSB and page[32:88] == nx[32:88]:
            tx = _header(page, 1, NXSB)
        elif kind == CHECKPOINT_MAP:
            tx = _header(page, addr, CHECKPOINT_MAP)
        else:
            raise ValueError("Unknown APFS checkpoint descriptor")
        if tx > xid or (tx == xid and kind in current):
            raise ValueError("Newer or ambiguous APFS checkpoint")
        if tx == xid:
            current[kind] = addr, page

    if len(current) != 2:
        raise ValueError("Missing current APFS checkpoint")
    addr, checkpoint = current[NXSB]
    map_addr, mapping = current[CHECKPOINT_MAP]
    # The block-zero copy can have different counters and no checkpoint indices.
    if (checkpoint[8:128] != nx[8:128] or checkpoint[152:984] != nx[152:984] or
            (any(nx[128:152]) and nx[128:152] != checkpoint[128:152])):
        raise ValueError("Checkpoint disagrees with block zero")
    next_desc, next_data, index, length, start, used = unpack_from("<6I", checkpoint, 128)
    flags, entries = unpack_from("<II", mapping, 32)
    if (length != 2 or index >= count or map_addr != base + index or
            addr != base + (index + 1) % count or next_desc != (index + length) % count or
            start >= capacity or not 0 < used <= capacity or next_data != (start + used) % capacity or
            flags != 1 or entries != used or entries > (PAGE - 40) // 40):
        raise ValueError("Invalid APFS checkpoint ring or mapping count")
    objects = {}
    for i in range(entries):
        kind, sub, size, pad, fs, oid, addr = unpack_from("<4IQQq", mapping, 40 + i * 40)
        if (kind & 0xFFFF0000 != 0x80000000 or size != PAGE or pad or fs or not oid or oid in objects or
                addr != data + (start + i) % capacity or _header(read(addr), oid, kind, sub) != xid):
            raise ValueError("Invalid APFS checkpoint mapping")
        objects[oid] = kind, sub
    spaceman, _, reaper = unpack_from("<3Q", nx, 152)
    if objects.get(spaceman) != (0x80000005, 0) or objects.get(reaper) != (0x80000011, 0):
        raise ValueError("Missing APFS space manager or reaper")
    return range(base, base + count), range(data, data + capacity)


def _volume(read, omap_addr, xid, slot, oid):
    omap = read(omap_addr)
    omap_xid = _header(omap, omap_addr, 0x4000000B)
    if (omap_xid > xid or unpack_from("<4I", omap, 32) != (1, 0, BTREE, BTREE) or any(omap[56:88])):
        raise ValueError("Unsupported container object map")
    root_addr, = unpack_from("<Q", omap, 48)
    root = read(root_addr)
    tree_xid = _header(root, root_addr, BTREE, 0xB)
    # Fixed-size root/leaf with one mapping. Values count backwards from btree_info_t.
    end = PAGE - 40
    flags, level, keys, toc, length, free, space = unpack_from("<HHI4H", root, 32)
    if (tree_xid > omap_xid or (flags, level, keys, toc) != (7, 0, 1, 0) or
            not length or length % 8 or
            unpack_from("<6IQQ", root, end) != (0x12, PAGE, 16, 16, 16, 16, 1, 1)):
        raise ValueError("Require a single fixed-size APFS object map leaf")
    key, value = unpack_from("<HH", root, 56)
    first = 56 + length
    if (key % 16 or value % 16 or key + 16 > free or value < 16 or
            first + free + space > end - value):
        raise ValueError("Invalid APFS object map offsets")
    mapped_oid, tx = unpack_from("<QQ", root, first + key)
    flags, size, addr = unpack_from("<IIq", root, end - value)
    if mapped_oid != oid or not 0 < tx <= tree_xid or flags or size != PAGE:
        raise ValueError("Invalid Data volume mapping")
    volume = read(addr)
    if (_header(volume, oid, 0xD) != tx or unpack_from("<4sI", volume, 32) != (b"APSB", slot) or
            not any(volume[240:256]) or volume[704:709] != b"Data\0"):
        raise ValueError("Invalid Data volume superblock")
    return volume


def _layout(blob):
    if not isinstance(blob, bytes):
        raise ValueError("Require DBRDISK1 bytes")
    size, extents = packed_ramdisk.regions(blob)
    if size != BLOCKS * PAGE:
        raise ValueError("Require a 10 GiB DBRDISK1 image")
    offsets = [offset for offset, _ in extents]

    def read(addr):
        if not 0 <= addr < BLOCKS:
            raise ValueError("APFS block outside container")
        offset = addr * PAGE
        index = bisect_right(offsets, offset) - 1
        if index < 0:
            return ZERO
        start, data = extents[index]
        pos = offset - start
        return data[pos:pos + PAGE] if pos < len(data) else ZERO

    nx = read(0)
    xid = _header(nx, 1, NXSB)
    next_oid, next_xid = unpack_from("<QQ", nx, 88)
    if (unpack_from("<4sI4Q", nx, 32) != (b"NXSB", PAGE, BLOCKS, 0, 0, 2) or
            not any(nx[72:88]) or next_xid != xid + 1 or unpack_from("<II", nx, 176) != (0, 20)):
        raise ValueError("Invalid Q8B APFS container superblock")
    slots = [(i, oid) for i, oid in enumerate(unpack_from("<100Q", nx, 184)) if oid]
    if len(slots) != 1:
        raise ValueError("Require exactly one active APFS volume")
    slot, oid = slots[0]
    if slot >= 20 or not 1024 <= oid < next_oid:
        raise ValueError("Invalid APFS volume index or identifier")
    descriptors, data = _checkpoint(read, nx, xid)

    def object_page(addr):
        if not addr or addr in descriptors or addr in data:
            raise ValueError("APFS object overlaps reserved blocks")
        return read(addr)

    omap_addr, = unpack_from("<Q", nx, 160)
    return nx[72:88], xid, _volume(object_page, omap_addr, xid, slot, oid)


def validate_container_seed(original: bytes, candidate: bytes) -> str:
    """Require the same container and byte-identical active Data APSB in both packed seeds."""
    container, xid, volume = _layout(original)
    other, tx, active = _layout(candidate)
    if other != container or tx < xid or active != volume:
        raise ValueError("RAM seed changed the APFS container, rolled back, or changed Data")
    return str(UUID(bytes=bytes(volume[240:256]))).upper()
