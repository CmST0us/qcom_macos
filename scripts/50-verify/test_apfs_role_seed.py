"""Exercise the real DBR codec with synthetic APFS pages and simulated disk tools."""
from contextlib import redirect_stderr
import importlib.util
import io
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import uuid

SCRIPT = Path(__file__).resolve().parents[1] / "30-storage/build-apfs-role-seed.py"
spec = importlib.util.spec_from_file_location("m4_role_seed", SCRIPT)
role = importlib.util.module_from_spec(spec)
with patch.object(sys, "path", sys.path.copy()):
    spec.loader.exec_module(role)

SIZE = 10 * 1024**3
CONTAINER = uuid.UUID(int=1)
VOLUME = uuid.UUID(int=2)
CHANGE = ["diskutil", "apfs", "changeVolumeRole", "disk10s1", "D"]
DETACH = ["hdiutil", "detach", "disk9"]
REMOVE = ["diskutil", "apfs", "deleteVolume", "disk10s2"]
CHECK = ["/sbin/fsck_apfs", "-n", "/dev/rdisk9"]
IMAGES = ["hdiutil", "info", "-plist"]
PAIR = ["diskutil", "apfs", "addVolume", "disk10", "APFS", "QcomMacosSystem",
        "-role", "S", "-groupWith", "disk10s1", "-nomount"]
GROUPS = ["diskutil", "apfs", "listVolumeGroups", "-plist", "disk10"]


def fixture():
    pages = bytearray(8192)
    pages[32:36] = b"NXSB"
    pages[72:88] = CONTAINER.bytes
    pages[4096 + 32:4096 + 36] = b"APSB"
    pages[4096 + 240:4096 + 256] = VOLUME.bytes
    return struct.pack("<8sIIQQQQ", b"DBRDISK1", 1, 4096, SIZE, 1, 0, len(pages)) + pages


class RoleSeedTests(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="test-apfs-role-"))).resolve()
        self.enterContext(patch.object(role, "ROOT", root))
        self.enterContext(patch.object(subprocess, "Popen", side_effect=AssertionError("real command")))
        self.enterContext(patch.object(subprocess, "check_output", side_effect=self.simulate))
        self.enterContext(redirect_stderr(io.StringIO()))
        self.source = root / "dl/q8b-data-seed/data.dbr"
        self.source.parent.mkdir(parents=True)
        self.source.write_bytes(fixture())
        self.output = root / "trial/role.dbr"
        self.calls = []
        self.entities = [{"dev-entry": "/dev/disk10", "content-hint": "EF57347C-0000-11AA-AA11-00306543ECAC"},
                         {"dev-entry": "/dev/disk10s1"}, {"dev-entry": "/dev/disk9"}]
        self.attachment = plistlib.dumps({"system-entities": self.entities})
        self.image = {"system-entities": self.entities, "writeable": True}
        self.media = dict(DeviceIdentifier="disk9", ParentWholeDisk="disk9", VirtualOrPhysical="Virtual",
                          BusProtocol="Disk Image", Size=SIZE, TotalSize=SIZE, Writable=True, MountPoint="")
        self.info = dict(DeviceIdentifier="disk10s1", ParentWholeDisk="disk10", VolumeUUID=str(VOLUME),
                         Writable=True, MountPoint="")
        self.volume = dict(DeviceIdentifier="disk10s1", Name="Data", Roles=[], APFSVolumeUUID=str(VOLUME))
        self.container = dict(ContainerReference="disk10", APFSContainerUUID=str(CONTAINER),
                              PhysicalStores=[dict(DeviceIdentifier="disk9")], Volumes=[self.volume])
        self.failure = None
        self.peer = dict(DeviceIdentifier="disk10s2", Roles=[], Encryption=True, Locked=True,
                         APFSVolumeUUID=str(uuid.UUID(int=3)))
        self.peer_info = dict(DeviceIdentifier="disk10s2", ParentWholeDisk="disk10", MountPoint="",
                              VolumeUUID=self.peer["APFSVolumeUUID"])
        self.group = dict(APFSVolumeGroupUUID=str(VOLUME), Volumes=[
            dict(DeviceIdentifier="disk10s1", Role="Data", DiskUUID=str(VOLUME)),
            dict(DeviceIdentifier="disk10s2", Role="System", DiskUUID=self.peer["APFSVolumeUUID"]),
        ])

    def simulate(self, command, **kwargs):
        self.calls.append(command)
        if command == self.failure:
            self.failure = None
            raise subprocess.CalledProcessError(1, command)
        if command[:2] == ["hdiutil", "attach"]:
            options = ["-imagekey", "diskimage-class=CRawDiskImage", "-nomount", "-nobrowse", "-plist"]
            if command[-2] == "-readonly":
                options.append("-readonly")
                self.image["writeable"] = self.media["Writable"] = self.info["Writable"] = False
                self.assertEqual(Path(command[-1]).name, "restored.raw")
            self.assertEqual(command[2:-1], options)
            self.raw = Path(command[-1])
            self.assertEqual(self.raw.parent.parent, self.output.parent)
            self.assertEqual(self.raw.stat().st_nlink, 1)
            self.assertEqual(self.raw.stat().st_size, SIZE)
            return self.attachment
        if command == IMAGES:
            return plistlib.dumps(dict(images=[{"image-path": str(self.raw), **self.image}]))
        if command == ["diskutil", "apfs", "list", "-plist", "disk10"]:
            return plistlib.dumps(dict(Containers=[self.container]))
        if command == ["diskutil", "info", "-plist", "disk9"]:
            return plistlib.dumps(self.media)
        if command == ["diskutil", "info", "-plist", "disk10s1"]:
            return plistlib.dumps(self.info)
        if command == ["diskutil", "info", "-plist", "disk10s2"]:
            return plistlib.dumps(self.peer_info)
        if command == PAIR:
            self.assertEqual(self.volume["Roles"], ["Data"])
            self.peer.update(Name="QcomMacosSystem", Roles=["System"], Encryption=False, Locked=False)
            self.container["Volumes"].append(self.peer)
            return b""
        if command == GROUPS:
            return plistlib.dumps(dict(Containers=[dict(ContainerReference="disk10", APFSContainerUUID=str(CONTAINER),
                                                         VolumeGroups=[self.group])]))
        if command[:3] == ["diskutil", "apfs", "addVolume"]:
            self.assertEqual(command[3:5], ["disk10", "APFS"])
            self.assertRegex(command[5], r"^QcomMacosTrial-[0-9a-f]{24}$")
            self.assertEqual(command[6:], ["-stdinpassphrase", "-nomount"])
            self.assertTrue(kwargs["input"].endswith(b"\n"))
            self.assertGreater(len(kwargs["input"]), 48)
            self.peer["Name"] = command[5]
            self.container["Volumes"] = [self.volume, self.peer]
            with self.raw.open("r+b") as stream:
                stream.seek(1264)
                stream.write(struct.pack("<Q", 4))
            return b""
        if command == REMOVE:
            self.container["Volumes"] = [self.volume]
            return b""
        if command in (CHECK, [*CHECK[:-1], "/dev/rdisk10s1"], [*CHECK[:-1], "-M", CHECK[-1]]):
            self.assertFalse(self.media["Writable"])
            self.assertEqual(self.raw.name, "restored.raw")
            with self.raw.open("rb") as stream:
                stream.seek(1264)
                self.assertEqual(stream.read(8), struct.pack("<Q", 0 if PAIR in self.calls else 4))
            return b""
        if command == CHANGE:
            self.volume["Roles"] = ["Data"]
            with self.raw.open("r+b") as stream:
                stream.seek(8191)
                stream.write(b"D")
            return b""
        if command == DETACH:
            return b""
        self.fail(f"unexpected command {command}")

    def test_only_data_role_changes(self):
        report = role.build(self.output)
        self.assertEqual(self.calls.count(CHANGE), 1)
        self.assertEqual(self.calls[-1], DETACH)
        self.assertEqual(self.source.read_bytes(), fixture())
        self.assertEqual(self.output.read_bytes(), fixture()[:-1] + b"D")
        self.assertEqual(self.output.stat().st_mode & 0o777, 0o600)
        self.assertEqual(self.output.stat().st_nlink, 1)
        self.assertEqual(list(self.output.parent.iterdir()), [self.output])
        self.assertEqual(report["volume_uuid"], str(VOLUME).upper())
        self.assertNotEqual(report["seed_identity"], report["ram_seed_identity"])
        self.assertNotEqual(report["store_seed_sha256"], report["ram_seed_sha256"])

    def container_build(self, retain=False):
        def validate(original, candidate, *, allow_sibling):
            self.assertEqual(allow_sibling, retain)
            self.assertEqual(original, fixture())
            self.assertNotEqual(original, candidate)
            return str(VOLUME).upper()

        layout = SimpleNamespace(validate_container_seed=validate)
        with patch.dict(sys.modules, apfs_seed_layout=layout):
            return role.build(self.output, container_trial=True, retain_sibling=retain)

    def test_retained_sibling_is_locked_and_data_checked_independently(self):
        self.container_build(retain=True)
        self.assertNotIn(REMOVE, self.calls)
        self.assertNotIn(CHANGE, self.calls)
        self.assertEqual(self.calls.count(DETACH), 2)
        self.assertIn([*CHECK[:-1], "/dev/rdisk10s1"], self.calls)
        self.assertIn([*CHECK[:-1], "-M", CHECK[-1]], self.calls)
        self.assertEqual(self.source.read_bytes(), fixture())

    def test_group_checks_both_devices_and_reopens_packed_output(self):
        verify = unittest.mock.Mock(return_value=str(VOLUME).upper())
        with patch.dict(sys.modules, apfs_seed_layout=SimpleNamespace(validate_container_seed=verify)):
            report = role.build(self.output, group_trial=True)
        verify.assert_called_once_with(fixture(), self.output.read_bytes(), allow_group=True)
        self.assertEqual(report["group_uuid"], str(VOLUME).upper())
        self.assertEqual(report["system_uuid"], self.peer["APFSVolumeUUID"])
        self.assertEqual(self.calls.count(PAIR), 1)
        self.assertEqual(self.calls.count(GROUPS), 2)
        self.assertEqual(self.calls.count(DETACH), 2)
        self.assertEqual(self.calls.count(CHECK), 1)

    def test_group_rejects_replaced_member_before_packing(self):
        self.group["Volumes"][1]["DiskUUID"] = str(uuid.UUID(int=4))
        with self.assertRaisesRegex(ValueError, "group membership"):
            role.build(self.output, group_trial=True)
        self.assertEqual(self.calls[-1], DETACH)
        self.assertFalse(self.output.exists())

    def test_group_checks_system_uuid_on_read_only_reopen(self):
        def replaced(*args, **kwargs):
            self.peer_info["VolumeUUID"] = str(uuid.UUID(int=9))
            return str(VOLUME).upper()

        with patch.dict(sys.modules, apfs_seed_layout=SimpleNamespace(validate_container_seed=replaced)):
            with self.assertRaisesRegex(ValueError, "System device"):
                role.build(self.output, group_trial=True)
        self.assertEqual(self.calls.count(DETACH), 2)
        self.assertFalse(self.output.exists())

    def test_locked_sibling_cannot_mask_a_bad_data_volume(self):
        self.failure = [*CHECK[:-1], "/dev/rdisk10s1"]
        with self.assertRaises(subprocess.CalledProcessError):
            self.container_build(retain=True)
        self.assertEqual(self.calls[-1], DETACH)
        self.assertFalse(self.output.exists())

    def test_container_trial_verifies_actual_restored_payload_read_only(self):
        result = self.container_build()
        self.assertEqual(result["role"], "None")
        self.assertEqual(self.calls.count(REMOVE), 1)
        self.assertNotIn(CHANGE, self.calls)
        self.assertEqual(self.calls.count(DETACH), 2)
        self.assertEqual(self.calls[-4:], [CHECK, IMAGES, ["diskutil", "info", "-plist", "disk9"], DETACH])
        self.assertEqual(self.source.read_bytes(), fixture())
        self.assertEqual(self.output.stat().st_mode & 0o777, 0o600)

    def test_sibling_must_be_the_new_locked_volume_on_the_temporary_image(self):
        for obj, change in ((self.peer, {"DeviceIdentifier": "disk10s1"}),
                            (self.peer, {"DeviceIdentifier": "disk7s2"}),
                            (self.peer, {"Locked": False}),
                            (self.peer, {"Encryption": False}),
                            (self.peer, {"APFSVolumeUUID": str(VOLUME)}),
                            (self.peer, {"Roles": ["Data"]}),
                            (self.peer_info, {"ParentWholeDisk": "disk7"}),
                            (self.peer_info, {"Mounted": True})):
            with self.subTest(change=change), patch.dict(obj, change), patch.dict(self.container):
                with self.assertRaises(ValueError):
                    self.container_build()
                self.assertNotIn(REMOVE, self.calls)
                self.assertEqual(self.calls[-1], DETACH)
                self.assertFalse(self.output.exists())

    def test_fsck_failure_prevents_publication(self):
        self.failure = CHECK
        with self.assertRaises(subprocess.CalledProcessError):
            self.container_build()
        self.assertEqual(self.calls[-4:], [CHECK, IMAGES, ["diskutil", "info", "-plist", "disk9"], DETACH])
        self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_rejects_existing_output_and_linked_input_before_attach(self):
        self.output.parent.mkdir()
        self.output.write_bytes(b"existing")
        dangling = self.output.with_name("dangling")
        dangling.symlink_to("missing")
        for path in (self.output, self.source, dangling, self.output.parent):
            with self.assertRaises(FileExistsError):
                role.build(path)
        self.assertEqual(self.output.read_bytes(), b"existing")
        other = self.output.with_name("other")
        os.link(self.source, other)
        with self.assertRaises(ValueError):
            role.build(self.output.with_name("new"))
        self.source.unlink()
        self.source.symlink_to(os.path.relpath(other, self.source.parent))
        with self.assertRaises(ValueError):
            role.build(self.output.with_name("new"))
        self.assertEqual(self.calls, [])

    def test_rejects_ambiguous_or_unrelated_media_before_change(self):
        for obj, key, value in (
            (self.container, "Volumes", [self.volume, self.volume]),
            (self.container, "PhysicalStores", [dict(DeviceIdentifier="disk9"), dict(DeviceIdentifier="disk7")]),
            (self.container, "APFSContainerUUID", str(VOLUME)),
            (self.volume, "DeviceIdentifier", "disk1s1"),
            (self.volume, "Name", "Other"),
            (self.volume, "Roles", ["Data"]),
            (self.volume, "APFSVolumeUUID", str(CONTAINER)),
            (self.info, "Mounted", True),
            (self.info, "MountPoint", "mounted"),
            (self.info, "ParentWholeDisk", "disk7"),
            (self.info, "Writable", False),
            (self.info, "VolumeUUID", str(CONTAINER)),
            (self.media, "Size", SIZE - 4096),
            (self.media, "TotalSize", SIZE + 4096),
            (self.media, "Writable", False),
            (self.image, "writeable", False),
        ):
            with self.subTest(key=key), patch.dict(obj, {key: value}):
                with self.assertRaises((ValueError, SystemExit)):
                    role.build(self.output)
                self.assertNotIn(CHANGE, self.calls)
                self.assertEqual(self.calls[-1], DETACH)
                self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_bad_attach_plist_detaches_only_the_independently_verified_image(self):
        self.attachment = b"invalid"
        with self.assertRaises(plistlib.InvalidFileException):
            role.build(self.output)
        self.assertEqual(self.calls[1:], [IMAGES, ["diskutil", "info", "-plist", "disk9"], DETACH])
        self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_failed_first_image_query_rechecks_binding_for_detach(self):
        self.failure = IMAGES
        with self.assertRaises(subprocess.CalledProcessError):
            role.build(self.output)
        self.assertEqual(self.calls.count(IMAGES), 2)
        self.assertNotIn(CHANGE, self.calls)
        self.assertEqual(self.calls[-1], DETACH)
        self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_unverified_image_is_never_changed_or_detached(self):
        for obj, change in ((self.media, {"BusProtocol": "USB"}),
                            (self.media, {"VirtualOrPhysical": "Physical"}),
                            (self.media, {"ParentWholeDisk": "disk7"}),
                            (self.media, {"Mounted": True}),
                            (self.media, {"MountPoint": "mounted"}),
                            (self.image, {"image-path": "unrelated.raw"}),
                            (self.image, {"system-entities": [{"dev-entry": "/dev/disk7"}]})):
            with self.subTest(change=change), patch.dict(obj, change), self.assertRaises(ValueError):
                role.build(self.output)
        self.assertNotIn(CHANGE, self.calls)
        self.assertNotIn(DETACH, self.calls)

    def test_missing_mount_point_is_not_proof_of_unmounted_media(self):
        del self.info["MountPoint"]
        with self.assertRaises(ValueError):
            role.build(self.output)
        self.assertNotIn(CHANGE, self.calls)
        self.assertEqual(self.calls[-1], DETACH)

    def test_command_failures_prevent_publication(self):
        for command in (CHANGE, DETACH):
            with self.subTest(command=command):
                self.failure = command
                with self.assertRaises(subprocess.CalledProcessError):
                    role.build(self.output)
                self.assertEqual(self.calls[-1], DETACH)
                self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_role_must_be_read_back(self):
        with patch.object(self, "volume", dict(self.volume)):
            with self.assertRaises(ValueError):
                role.build(self.output)
        self.assertIn(CHANGE, self.calls)
        self.assertEqual(self.calls[-1], DETACH)
        self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_rejects_unchanged_or_substituted_packed_seed(self):
        other = fixture().replace(VOLUME.bytes, uuid.UUID(int=3).bytes)
        for candidate in (fixture(), other):
            with self.subTest(unchanged=candidate == fixture()), patch.dict(self.volume, Roles=[]):
                with patch.object(role.packed_ramdisk, "pack", lambda raw, path: path.write_bytes(candidate)):
                    with self.assertRaises(ValueError):
                        role.build(self.output)
                self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_output_created_during_pack_survives(self):
        pack = role.packed_ramdisk.pack

        def race(raw, candidate):
            self.output.write_bytes(b"concurrent")
            return pack(raw, candidate)

        with patch.object(role.packed_ramdisk, "pack", race), self.assertRaises(FileExistsError):
            role.build(self.output)
        self.assertEqual(self.output.read_bytes(), b"concurrent")
        self.assertEqual(list(self.output.parent.iterdir()), [self.output])
