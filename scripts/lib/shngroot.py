"""Independent Q8B 26C5035r SHNGROOT v2 expectations for assembly and release checks."""
from dataclasses import dataclass
import hashlib
import json
import struct
from uuid import UUID

from ufs_layout import BLOCK, ROOT_BLOCKS

WINDOWS = ("OS", "SystemOS", "App")
MIB = 1 << 20
IMAGE = "userdata-root.img"
REPORT = "userdata-root.json"
# Same complete image as the resident releases recorded in docs/milestones.md.
IMAGE_SHA256 = "35b1c581c7074c626b4b3750af93901a988425e42671f1aaeafd7fd6e13de199"


@dataclass(frozen=True)
class Window:
    name: str
    size: int
    sha256: str
    table_sha256: str

    @property
    def table_size(self):
        return ((self.size + BLOCK - 1) // BLOCK) * 32


def policy_window(name, files, image_sha, volume):
    """Bind the table to the actual signed header, including its UUID and owner."""
    record = json.loads(files["verification.json"])
    header = files["manifest.header.bin"]
    key_sha = hashlib.sha256(files["trusted-key.bin"]).digest()
    size = record["image_bytes"]
    window = Window(name, size, image_sha, header[88:120].hex())
    prefix = struct.pack("<8s4I2Q16s32s", b"VROOT01\0", 1, 160, BLOCK, 0, size,
                         window.table_size // 32, UUID(volume).bytes, bytes.fromhex(image_sha))
    if (size <= 0 or size % 512 or len(header) != 544 or header[:88] != prefix
            or header[120:152] != key_sha or header[152:160] != struct.pack("<Q", record["generation"])):
        raise ValueError(f"{name}: VerifiedRoot header differs from the OS profile or receipt")
    return window


def layout(windows):
    """Derive the expected six-entry manifest from the three signed policy headers."""
    if tuple(w.name for w in windows) != WINDOWS:
        raise ValueError("Expected OS, SystemOS, App in profile order")
    header = bytearray(BLOCK)
    entries = []
    offset = MIB
    rows = [(w.name, w.size, w.sha256, 512, 1) for w in windows]
    rows += [(w.name + ".vroot", w.table_size, w.table_sha256, BLOCK, 3) for w in windows]
    for i, (name, size, sha, sector, flags) in enumerate(rows):
        struct.pack_into("<32sQQII32s", header, 24 + 128 * i, name.encode("ascii"), offset, size,
                         sector, flags, bytes.fromhex(sha))
        entries.append(dict(name=name, offset=offset, size=size, sha256=sha))
        offset += (size + MIB - 1) // MIB * MIB
    if offset != ROOT_BLOCKS * BLOCK:
        raise ValueError("SHNGROOT layout does not match the Q8B system image capacity")
    struct.pack_into("<8sIIQ", header, 0, b"SHNGROOT", 2, len(entries), offset)
    header[-32:] = hashlib.sha256(header[:-32]).digest()
    report = dict(image_bytes=offset, image_sha256=IMAGE_SHA256, manifest_sha256=hashlib.sha256(header).hexdigest(),
                  windows=entries[:3], objects=entries[3:])
    return bytes(header), report
