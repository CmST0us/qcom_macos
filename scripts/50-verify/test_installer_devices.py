"""QcomMacos Installer device discovery with synthetic OS inventories."""
from contextlib import ExitStack
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

with patch.object(sys, "path", [str(Path(__file__).resolve().parents[1] / "lib"), *sys.path]):
    import installer_devices
    import recovery_usb


class InstallerDevicesTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.ports = Mock(return_value=[])
        self.disks = Mock(return_value=[])
        edl = SimpleNamespace(_usb_devices=self.ports)
        stack.enter_context(patch.dict(sys.modules, {"qcom_macos_edl": edl, "recovery_usb": recovery_usb}))
        stack.enter_context(patch.object(sys, "argv", [__file__]))
        stack.enter_context(patch.object(sys, "platform", "linux"))
        stack.enter_context(patch.multiple(
            recovery_usb, _linux_disks=self.disks, _mac_disks=self.disks, _windows_disks=self.disks,
            open_release=Mock(side_effect=AssertionError("opened a release")),
            _exclusive=Mock(side_effect=AssertionError("locked a disk"))))

    def test_macos_without_media_shows_only_public_fields_and_eligible_disks(self):
        self.ports.return_value = [(0x9008, 0x20120000, 7)]
        self.disks.return_value = [
            recovery_usb.Disk("disk4", "USB Flash", "SERIAL42", 32 << 30, (13, 7)),
            recovery_usb.Disk("disk5", "Unknown", "", 16 << 30, (14, 8)),
        ]
        with patch.object(sys, "platform", "darwin"):
            result = installer_devices.discover()
        self.assertEqual(result, {"edl": ["0x20120000"], "warnings": [],
                                  "usb": [{"name": "disk4", "model": "USB Flash", "capacity": 32 << 30}]})
        self.ports.assert_called_once_with()
        self.disks.assert_called_once()

    def test_linux_keeps_all_download_ports_and_reports_crashdump(self):
        self.ports.return_value = [(0x9008, "3-1", 1), (0x900E, "2-2", 2), (0x9008, "1-2.3", 3)]
        result = installer_devices.discover()
        self.assertEqual(result["edl"], ["1-2.3", "3-1"])
        self.assertTrue(any("900E" in message for message in result["warnings"]))
        self.assertTrue(any("多个" in message for message in result["warnings"]))

    def test_skip_edl_and_keep_release_inputs_for_writer(self):
        self.assertEqual(installer_devices.discover(include_edl=False), {"edl": [], "usb": [], "warnings": []})
        self.ports.assert_not_called()
        host_paths = self.disks.call_args.args[0]
        source = Path("source.img")
        recovery_usb.inventory(SimpleNamespace(revisions={source: ()}))
        self.assertEqual(self.disks.call_args.args[0], host_paths | {source})

    def test_windows_lists_usb_without_posix_edl(self):
        self.disks.return_value = [recovery_usb.Disk("PhysicalDrive3", "Flash", "AB12", 8 << 30, (4,))]
        with patch.object(sys, "platform", "win32"):
            result = installer_devices.discover()
        self.ports.assert_not_called()
        self.assertEqual(result["edl"], [])
        self.assertEqual(result["usb"], [{"name": "PhysicalDrive3", "model": "Flash", "capacity": 8 << 30}])
        self.assertIn("EDL", result["warnings"][0])

    def test_zip_without_edl_module_keeps_usb(self):
        self.disks.return_value = [recovery_usb.Disk("sdb", "Flash", "AB12", 8 << 30, (4,))]
        with patch.dict(sys.modules, {"qcom_macos_edl": None}):
            result = installer_devices.discover()
        self.assertEqual(result["edl"], [])
        self.assertEqual(result["usb"][0]["name"], "sdb")
        self.assertIn("EDL", result["warnings"][0])

    def test_disk_query_failure_keeps_edl_and_omits_raw_errors(self):
        self.ports.return_value = [(0x9008, "2-1.3", 4)]
        self.disks.side_effect = PermissionError("private path")
        result = installer_devices.discover()
        self.assertEqual(result["edl"], ["2-1.3"])
        self.assertEqual(result["usb"], [])
        self.assertIn("USB", result["warnings"][0])
        self.assertNotIn("private path", result["warnings"][0])


if __name__ == "__main__":
    unittest.main()
