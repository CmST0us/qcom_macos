"""Check Data and its optional locked or empty System sibling in a Q8B RAM seed."""
from bisect import bisect_right
from pathlib import Path
import re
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
            checkpoint[1264:1312] != nx[1264:1312] or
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


def _volumes(read, omap_addr, xid, slots):
    omap = read(omap_addr)
    omap_xid = _header(omap, omap_addr, 0x4000000B)
    if (omap_xid > xid or unpack_from("<4I", omap, 32) != (1, 0, BTREE, BTREE) or any(omap[56:88])):
        raise ValueError("Unsupported container object map")
    root_addr, = unpack_from("<Q", omap, 48)
    root = read(root_addr)
    tree_xid = _header(root, root_addr, BTREE, 0xB)
    # One fixed-size leaf. Values count backwards from btree_info_t.
    end = PAGE - 40
    flags, level, keys, toc, length, free, space = unpack_from("<HHI4H", root, 32)
    if (tree_xid > omap_xid or (flags, level, keys, toc) != (7, 0, len(slots), 0) or
            length < keys * 4 or length % 8 or
            unpack_from("<6IQQ", root, end) != (0x12, PAGE, 16, 16, 16, 16, keys, 1)):
        raise ValueError("Require a single fixed-size APFS object map leaf")
    first = 56 + length
    volumes = []
    for index, (slot, oid) in enumerate(slots):
        key, value = unpack_from("<HH", root, 56 + index * 4)
        if (key % 16 or value % 16 or key + 16 > free or value < 16 or
                first + free + space > end - value):
            raise ValueError("Invalid APFS object map offsets")
        mapped_oid, tx = unpack_from("<QQ", root, first + key)
        flags, size, addr = unpack_from("<IIq", root, end - value)
        if mapped_oid != oid or not 0 < tx <= tree_xid or flags or size != PAGE:
            raise ValueError("Invalid APFS volume mapping")
        volume = read(addr)
        if (_header(volume, oid, 0xD) != tx or unpack_from("<4sI", volume, 32) != (b"APSB", slot) or
                not any(volume[240:256])):
            raise ValueError("Invalid APFS volume superblock")
        volumes.append(volume)
    if volumes[0][704:709] != b"Data\0":
        raise ValueError("Missing Data volume")
    return volumes


def _check_group(nx, active, peer):
    # An empty paired System has zero files, directories, links, other
    # objects and snapshots. Container-only commits may advance nx_xid.
    if any(nx[1296:1312]) or unpack_from("<Q", nx, 1264)[0] or any(peer[184:224]):
        raise ValueError("Unexpected allocation or nonempty System volume")
    for page, role in ((active, 64), (peer, 1)):
        if (unpack_from("<H", page, 964)[0] != role or unpack_from("<Q", page, 264)[0] != 1
                or unpack_from("<Q", page, 40)[0] != 0x12 or page[1008:1024] != active[240:256]):
            raise ValueError("Invalid Q8B Data/System group, features or member roles")


def _layout(blob, *, allow_sibling=False, allow_group=False):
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
    if len(slots) != 1 and not ((allow_sibling or allow_group) and len(slots) == 2):
        raise ValueError("Unexpected APFS volume count")
    if any(slot >= 20 or not 1024 <= oid < next_oid for slot, oid in slots):
        raise ValueError("Invalid APFS volume index or identifier")
    descriptors, data = _checkpoint(read, nx, xid)

    def object_page(addr):
        if not addr or addr in descriptors or addr in data:
            raise ValueError("APFS object overlaps reserved blocks")
        return read(addr)

    omap_addr, = unpack_from("<Q", nx, 160)
    volumes = _volumes(object_page, omap_addr, xid, slots)
    if len(volumes) == 1:
        return nx[72:88], xid, volumes[0], "single"
    active, peer = volumes
    if (slots[0][0] != 0 or slots[1][0] != 1 or slots[1][1] <= slots[0][1]
            or active[240:256] == peer[240:256]):
        raise ValueError("Invalid APFS trial volume slots or UUIDs")
    # The APFS volume name field is a NUL-terminated 256-byte array.
    name, terminator, _ = bytes(peer[704:960]).partition(b"\0")
    if not terminator:
        raise ValueError("Unterminated APFS trial volume name")
    if allow_group and name in (b"QcomMacosSystem", b"Q8BSystem"):
        _check_group(nx, active, peer)
        return nx[72:88], xid, active, "group"
    if allow_sibling:
        # diskutil created one empty, encrypted, role-less sibling. Only
        # inspect allocation metadata. Its contents stay locked.
        start, blocks = unpack_from("<qQ", nx, 1296)
        if (not re.fullmatch(rb"(?:QcomMacos|Q8B)Trial-[0-9a-f]{24}", name) or
                unpack_from("<H", peer, 964)[0] or
                unpack_from("<Q", peer, 264)[0] != 8 or not unpack_from("<Q", nx, 1264)[0] & 4 or
                blocks != 1 or not 0 < start < BLOCKS or start in descriptors or start in data):
            raise ValueError("Invalid APFS trial sibling or container allocation")
        return nx[72:88], xid, active, "sibling"
    raise ValueError("Require the paired empty System volume")


def trial_layout(original: bytes, candidate: bytes, *, allow_sibling=False, allow_group=False, allow_role=False):
    """Validate the current Data APSB and return its UUID and the actual RAM layout."""
    container, xid, volume, _ = _layout(original)
    other, tx, active, layout = _layout(candidate, allow_sibling=allow_sibling, allow_group=allow_group)
    if other != container or tx < xid:
        raise ValueError("RAM seed changed the APFS container or rolled back")
    if allow_role and layout == "single" and unpack_from("<H", active, 964)[0] == 64:
        layout = "role"
    if layout in ("role", "group"):
        # diskutil changes the checksum, transaction counters, group feature,
        # role and group UUID. File trees, ownership and all other fields must match.
        stable = ((8, 16), (24, 40), (48, 964), (966, 1008), (1024, 1056), (1064, 1120), (1128, PAGE))
        data_tx = unpack_from("<Q", active, 16)[0]
        if (data_tx <= xid or unpack_from("<Q", volume, 40)[0] != 2 or any(volume[964:966])
                or any(volume[1008:1024]) or any(unpack_from("<Q", active, i)[0] != data_tx for i in (1056, 1120))
                or any(active[a:b] != volume[a:b] for a, b in stable)):
            raise ValueError("Unexpected Data change in the role or group trial")
        if layout == "role" and (active[40:48] != volume[40:48] or any(active[1008:1024])):
            raise ValueError("Unexpected volume group in the Data role trial")
    elif active != volume:
        raise ValueError("RAM seed changed the original Data superblock")
    return str(UUID(bytes=bytes(volume[240:256]))).upper(), layout


def validate_container_seed(original: bytes, candidate: bytes, *, allow_sibling=False, allow_group=False) -> str:
    volume, layout = trial_layout(original, candidate, allow_sibling=allow_sibling, allow_group=allow_group)
    if allow_group and layout != "group":
        raise ValueError("Missing paired System volume")
    return volume
