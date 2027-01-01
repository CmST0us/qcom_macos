"""Exercise the USB init's media checks against synthetic sysfs and sparse GPT copies."""
import ctypes
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from nvme_layout import NvmeLayout  # noqa: E402
from legacy_ufs import FULL
from ufs_layout import BLOCK, EFI_ID  # noqa: E402


UNAVAILABLE, UFS, NVME = range(3)
TABLE_BYTES = 128 * 128


class Target(ctypes.Structure):
    _fields_ = [("controller", ctypes.c_char * 32), ("disk", ctypes.c_char * 32),
                ("partition", ctypes.c_char * 36), ("controller_inode", ctypes.c_uint64),
                ("disk_inode", ctypes.c_uint64)]


class UsbFastbootMedia(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        lib = Path(tmp.name) / "media.so"
        mode = "-dynamiclib" if sys.platform == "darwin" else "-shared"
        env = dict(os.environ, TMPDIR=tmp.name, CLANG_MODULE_CACHE_PATH=str(lib.parent / "modules"))
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2", "-fPIC", mode,
                        ROOT / "firmware/fastboot/usb/media.c", "-lz", "-o", lib], env=env, check=True)
        cls.media = ctypes.CDLL(str(lib))
        cls.media.nvme_gpt.argtypes = (ctypes.c_int, ctypes.c_uint, ctypes.c_uint64)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def directory(self, path):
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, fd)
        return fd

    def test_complete_unambiguous_cmdline(self):
        path = self.root / "cmdline"
        self.assertEqual(self.media.esp_selector(os.fsencode(path)), UNAVAILABLE)
        for value, expected in (
                ("rdinit=/init\n", UFS), ("q8b-nvme=0\n", UFS),
                ("other=q8b-nvme=1 q8b-nvme-extra=1\n", UFS),
                ("rdinit=/init\tq8b-nvme=1 quiet\n", NVME), ("q8b-nvme=1\n", NVME),
                ("q8b-nvme=0 q8b-nvme=1\n", UNAVAILABLE), ("q8b-nvme=1 q8b-nvme=1\n", UNAVAILABLE),
                ("q8b-nvme=10\n", UNAVAILABLE), ("q8b-nvme\n", UNAVAILABLE),
                ('"q8b-nvme=1"\n', UNAVAILABLE), ("rdinit=/init", UNAVAILABLE),
                ("quiet\0 q8b-nvme=1\n", UNAVAILABLE), ("quiet\nq8b-nvme=1\n", UNAVAILABLE)):
            with self.subTest(value=value):
                path.write_bytes(value.encode())
                self.assertEqual(self.media.esp_selector(os.fsencode(path)), expected)

    def test_partition_identity_and_legacy_ufs(self):
        fd = self.directory(self.root)
        info = self.root / "uevent"
        info.write_text(f"PARTUUID={EFI_ID}\n")
        self.assertEqual(self.media.esp_identity(fd, UFS), 1)
        self.assertEqual(self.media.esp_identity(fd, NVME), 0)
        event = f"PARTN=1\nPARTNAME=efi\nPARTUUID={EFI_ID}\n"
        attrs = dict(uevent=event, start="2048\n", size="1048576\n", partition="1\n")
        for key, value in attrs.items():
            (self.root / key).write_text(value)
        self.assertEqual(self.media.esp_identity(fd, NVME), 1)
        for key, wrong in (("start", "256\n"), ("size", "524288\n"), ("partition", "2\n"),
                           ("uevent", event.replace("efi", "other")), ("uevent", event.replace("PARTN=1", "PARTN=2")),
                           ("uevent", event.replace(str(EFI_ID), "wrong")), ("uevent", event + "PARTN=2\n"),
                           ("uevent", event + "PARTUUID=wrong\n"), ("uevent", event + "PARTNAME=data\n")):
            with self.subTest(key=key, wrong=wrong):
                (self.root / key).write_text(wrong)
                self.assertEqual(self.media.esp_identity(fd, NVME), 0)
                (self.root / key).write_text(attrs[key])

    def test_cold_enumeration_pins_one_controller_and_namespace(self):
        sysfd = self.directory(self.root)
        controllers = self.root / "class/nvme"
        disks = self.root / "block"
        controllers.mkdir(parents=True)
        (disks / "sda").mkdir(parents=True)
        target = Target()
        self.assertEqual(self.media.observe_nvme(sysfd, ctypes.byref(target)), 0)
        (controllers / "nvme3").mkdir()
        self.assertEqual(self.media.observe_nvme(sysfd, ctypes.byref(target)), 0)
        disk = disks / "nvme9n2"
        disk.mkdir()
        self.assertEqual(self.media.observe_nvme(sysfd, ctypes.byref(target)), 1)
        self.assertEqual(target.partition, b"nvme9n2p1")
        for extra in (controllers / "nvme4", disks / "nvme9n3", disks / "nvme0n1"):
            extra.mkdir()
            self.assertEqual(self.media.observe_nvme(sysfd, ctypes.byref(target)), -1)
            extra.rmdir()
        disk.rename(disks / "retired")
        self.assertEqual(self.media.observe_nvme(sysfd, ctypes.byref(target)), -1)
        disk.mkdir()
        self.assertEqual(self.media.observe_nvme(sysfd, ctypes.byref(target)), -1)
        disk.rename(disks / "nvme9c3n2")
        self.assertEqual(self.media.observe_nvme(sysfd, ctypes.byref(Target())), -1)

    @staticmethod
    def link(dst, src):
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.symlink_to(os.path.relpath(src, dst.parent))

    def pcie_tree(self, switch_port=None, endpoint_bus=3):
        self.pci = self.root / "bus/pci/devices"
        self.host = self.root / "devices/platform/1c20000.pcie"

        def function(parent, address, vendor, device, pci_class, header):
            path = parent / address
            path.mkdir(parents=True)
            self.link(self.pci / address, path)
            for key, value in (("vendor", vendor), ("device", device), ("class", pci_class)):
                (path / key).write_text(f"0x{value}\n")
            config = bytearray(64)
            config[0x0e] = header
            (path / "config").write_bytes(config)
            return path

        self.port = function(self.host / "pci0002:00", "0002:00:00.0", "17cb", "010e", "060400", 1)
        if switch_port is None:
            self.endpoint = function(self.port, "0002:01:00.0", "144d", "a808", "010802", 0)
        else:
            self.upstream = function(self.port, "0002:01:00.0", "1b21", "1182", "060400", 0x81)
            self.downstream = function(self.upstream, "0002:02:03.0", "1b21", "1182", "060400", 1)
            self.sibling = function(self.upstream, "0002:02:07.0", "1b21", "1182", "060400", 1)
            parent = {3: self.downstream, 7: self.sibling}[switch_port]
            self.endpoint = function(parent, f"0002:{endpoint_bus:02x}:00.0", "15b7", "5007", "010802", 0)

        self.ctrl = self.endpoint / "nvme/nvme3"
        self.disk = self.ctrl / "nvme9n2"
        self.disk.mkdir(parents=True)
        driver = self.root / "bus/pci/drivers/nvme"
        driver.mkdir(parents=True)
        node = self.root / "firmware/devicetree/base/soc@0/pcie@1c20000"
        node.mkdir(parents=True)
        self.link(self.root / "class/nvme" / self.ctrl.name, self.ctrl)
        self.link(self.root / "block" / self.disk.name, self.disk)
        self.link(self.disk / "device", self.ctrl)
        self.link(self.ctrl / "device", self.endpoint)
        self.link(self.endpoint / "driver", driver)
        self.link(self.host / "of_node", node)
        (self.ctrl / "address").write_text(self.endpoint.name + "\n")
        (self.ctrl / "transport").write_text("pcie\n")
        (self.ctrl / "state").write_text("live\n")
        self.sysfd, self.diskfd = self.directory(self.root), self.directory(self.disk)
        self.target = Target()
        self.assertEqual(self.media.observe_nvme(self.sysfd, ctypes.byref(self.target)), 1)

    def parent_matches(self):
        return self.media.nvme_parent(self.sysfd, self.diskfd, ctypes.byref(self.target))

    def reject_attribute(self, path, wrong):
        with self.subTest(path=path.relative_to(self.root), wrong=wrong):
            old = path.read_bytes()
            try:
                path.write_bytes(wrong if isinstance(wrong, bytes) else (wrong + "\n").encode())
                self.assertEqual(self.parent_matches(), 0)
            finally:
                path.write_bytes(old)

    def test_pcie_parent_and_driver(self):
        self.pcie_tree()
        self.assertEqual(self.parent_matches(), 1)
        self.reject_attribute(self.ctrl / "address", "0005:01:00.0")
        self.reject_attribute(self.ctrl / "transport", "tcp")
        self.reject_attribute(self.ctrl / "state", "resetting")
        self.reject_attribute(self.endpoint / "class", "0x010601")
        for path in (self.disk / "device", self.ctrl / "device", self.endpoint / "driver",
                     self.host / "of_node", self.pci / self.port.name, self.pci / self.endpoint.name):
            with self.subTest(link=path.relative_to(self.root)):
                old = os.readlink(path)
                path.unlink()
                self.link(path, self.root)
                self.assertEqual(self.parent_matches(), 0)
                path.unlink()
                path.symlink_to(old)

    def test_j3_switch_with_empty_sibling(self):
        self.pcie_tree(switch_port=3)
        self.assertEqual(self.parent_matches(), 1)
        for bridge in (self.port, self.upstream, self.downstream):
            self.reject_attribute(bridge / "class", "0x010802")
            self.reject_attribute(bridge / "vendor", "0xffff")
            self.reject_attribute(bridge / "device", "0xffff")
            self.reject_attribute(bridge / "config", bytes(14))
            self.reject_attribute(bridge / "config", bytes(14) + b"\x80")
            self.reject_attribute(bridge / "config", bytes(14) + b"\x82")
        self.reject_attribute(self.ctrl / "address", "0002:01:00.0")
        self.reject_attribute(self.ctrl / "address", "0005:03:00.0")
        self.reject_attribute(self.endpoint / "class", "0x060400")
        self.reject_attribute(self.endpoint / "config", bytes(14))
        self.reject_attribute(self.endpoint / "config", bytes(14) + b"\x01")
        # A different NVMe controller can occupy the same slot behind the switch.
        (self.endpoint / "vendor").write_text("0x144d\n")
        (self.endpoint / "device").write_text("0xa808\n")
        self.assertEqual(self.parent_matches(), 1)
        (self.pci / self.downstream.name).unlink()
        self.link(self.pci / self.downstream.name, self.sibling)
        self.assertEqual(self.parent_matches(), 0)

    def test_j3_rejects_other_switch_port(self):
        self.pcie_tree(switch_port=7, endpoint_bus=4)
        self.assertEqual(self.parent_matches(), 0)

    def test_j3_requires_physical_parent_even_with_matching_endpoint_bdf(self):
        self.pcie_tree(switch_port=7, endpoint_bus=3)
        self.link(self.downstream / self.endpoint.name, self.endpoint)
        self.assertEqual(self.parent_matches(), 0)

    def test_j3_rejects_redirected_root_bus(self):
        self.pcie_tree()
        bus = self.port.parent
        other = bus.rename(bus.with_name("pci0005:00"))
        self.link(bus, other)
        self.assertEqual(self.parent_matches(), 0)

    def test_j3_controller_device_link_must_match_physical_parent(self):
        self.pcie_tree(switch_port=3)
        nvme = self.ctrl.parent
        moved = nvme.rename(self.sibling / "nvme")
        self.link(nvme, moved)
        device = moved / self.ctrl.name / "device"
        device.unlink()
        self.link(device, self.endpoint)
        self.assertEqual(self.media.observe_nvme(self.sysfd, ctypes.byref(self.target)), 1)
        self.assertEqual(self.parent_matches(), 0)

    def test_gpt_sector_size_capacity_and_both_copies(self):
        for sector in (512, 4096):
            for capacity in (17339 << 20, FULL.total * BLOCK, 4_000_787_030_016):
                with self.subTest(sector=sector, capacity=capacity), tempfile.TemporaryFile(dir=self.root) as disk:
                    fd = disk.fileno()
                    main, backup = NvmeLayout(sector, capacity // sector).gpt()
                    tail = capacity - len(backup)
                    os.pwrite(fd, main, 0)
                    os.pwrite(fd, backup, tail)
                    self.assertEqual(self.media.nvme_gpt(fd, sector, capacity), 1)
                    for size, total in ((2048, capacity), (sector, capacity - sector), (sector, capacity + sector),
                                        (sector, capacity - 1), (sector, 17338 << 20), (sector, 1 << 63)):
                        self.assertEqual(self.media.nvme_gpt(fd, size, total), 0)
                    for offset in (450, 510, sector + 16, sector + 92, 2 * sector, tail, capacity - sector + 16,
                                   capacity - 1):
                        original = os.pread(fd, 1, offset)
                        os.pwrite(fd, bytes([original[0] ^ 1]), offset)
                        self.assertEqual(self.media.nvme_gpt(fd, sector, capacity), 0)
                        os.pwrite(fd, original, offset)
                    if capacity == FULL.total * BLOCK:
                        ufs, other = FULL.gpt(sector)
                        os.pwrite(fd, ufs, 0)
                        os.pwrite(fd, other, tail)
                        self.assertEqual(self.media.nvme_gpt(fd, sector, capacity), 0)

    def test_valid_crcs_cannot_authorize_a_different_layout(self):
        sector = 512
        capacity = (1 << 42) + sector
        layout = NvmeLayout(sector, capacity // sector)
        with tempfile.TemporaryFile(dir=self.root) as disk:
            for region, offset in (("disk", 56), ("table", 0), ("table", 16), ("table", 32), ("table", 56),
                                   ("table", 144), ("table", 288), ("table", 424), ("table", 512)):
                main, backup = map(bytearray, layout.gpt())
                for image, header, table in ((main, sector, 2 * sector), (backup, TABLE_BYTES, 0)):
                    image[(header if region == "disk" else table) + offset] ^= 1
                    struct.pack_into("<I", image, header + 88, zlib.crc32(image[table:table + TABLE_BYTES]))
                    struct.pack_into("<I", image, header + 16, 0)
                    struct.pack_into("<I", image, header + 16, zlib.crc32(image[header:header + 92]))
                os.pwrite(disk.fileno(), main, 0)
                os.pwrite(disk.fileno(), backup, capacity - len(backup))
                self.assertEqual(self.media.nvme_gpt(disk.fileno(), sector, capacity), 0)

    def test_fat_sector_size_and_extent(self):
        bpb = bytearray(512)
        struct.pack_into("<H", bpb, 11, 512)
        struct.pack_into("<I", bpb, 32, 1 << 20)
        bpb[82:90] = b"FAT32   "
        bpb[510:] = b"\x55\xaa"
        with tempfile.TemporaryFile(dir=self.root) as part:
            fd = part.fileno()
            os.pwrite(fd, bpb, 0)
            self.assertEqual(self.media.nvme_fat32(fd), 1)
            for offset in (11, 19, 22, 32, 82, 510):
                os.pwrite(fd, bytes([bpb[offset] ^ 1]), offset)
                self.assertEqual(self.media.nvme_fat32(fd), 0)
                os.pwrite(fd, bpb, 0)


if __name__ == "__main__":
    unittest.main()
