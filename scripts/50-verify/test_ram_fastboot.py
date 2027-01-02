"""Exercise Sahara receipts and the two USB services without a connected board."""
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import cable_fastboot as cable
import qcom_macos_edl
import ram_boot


class RamBootTests(unittest.TestCase):
    def test_manifest_needs_board_firmware_and_pinned_payload(self):
        # Deliberately synthetic mapping. No board IDs or firmware shipped.
        with tempfile.TemporaryDirectory() as folder, ExitStack() as files:
            root = Path(folder)
            manifest = root / "sample.json"
            app = root / "RadxaQ8BRamFastboot.efi"
            prefix = bytearray(192)
            prefix[0:2] = b"MZ"
            prefix[60] = 64
            prefix[64:70] = b"PE\0\0\x64\xaa"
            prefix[88:90] = b"\x0b\x02"
            prefix[156] = 10
            app.write_bytes(prefix + "Q8B RAM Fastboot - connect USB-C".encode("utf-16le"))
            loader = root / "fixture.bin"
            loader.write_bytes(b"fixture")
            spec = dict(board="Q8B", soc="SC8280XP", boot="flashless", bsp="fixture", images=[])
            for index, (path, role) in enumerate(((app, "efi"), (loader, "firmware"))):
                spec["images"].append(dict(id=index, role=role, path=path.name,
                                           sha256=hashlib.sha256(path.read_bytes()).hexdigest()))
                manifest.write_text(json.dumps(spec))
                if not index:
                    with self.assertRaises(ValueError):
                        ram_boot.launch(manifest, app)
            stages, payload, raw = ram_boot._mappings(files, manifest, app)
            self.assertEqual(([list(s) for s in stages], payload, raw), ([[0, 1]], 0, True))
            spec["images"][0].update(stage=2, id=1)
            manifest.write_text(json.dumps(spec))
            stages, payload, raw = ram_boot._mappings(files, manifest, app)
            self.assertEqual(([list(s) for s in stages], payload, raw), ([[1], [1]], 1, True))
            spec["images"][1].update(stage=2, id=2)
            manifest.write_text(json.dumps(spec))
            with self.assertRaisesRegex(ValueError, "stage"):
                ram_boot.launch(manifest, app)
            spec["images"][1].update(stage=1)
            manifest.write_text(json.dumps(spec))
            loader.write_bytes(b"different")
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                ram_boot.launch(manifest, app)
            with self.assertRaises(ValueError):
                ram_boot.launch(root / "missing", app)

    def test_kickstart_needs_request_success_and_complete(self):
        def image(number):
            return (f"SAHARA: RX: READ_DATA64 image: {number} offset: 0x0 length: 0x11\n"
                    f"SAHARA: RX: END_OF_IMAGE image: {number} status: 0x0 (success)\n").encode()
        done = b"12:01:06.000 SAHARA: RX: DONE status: 1 (complete)\n"
        for output in (b"", b"Firehose", image(0) + done, image(1) + done,
                       image(1) + image(0), image(1) + image(2) + image(0) + done):
            with self.assertRaises(RuntimeError):
                ram_boot._receipt(output, {0, 1}, 0, True)
        ram_boot._receipt(image(1) + image(0) + done, {0, 1}, 0, True)
        ram_boot._receipt(image(0) + done, {0}, 0, False)
        pending = b"SAHARA: RX: DONE status: 0 (pending)\n"
        ram_boot._receipt(image(1) + pending, {1}, None, True)
        with self.assertRaises(RuntimeError):
            ram_boot._receipt(image(1) + pending, {1}, 1, False)

    def test_interface_listing_and_fastboot_failure_with_zero_exit(self):
        for label in ("fastboot", "Fastboot\n"):
            line = f"{cable.SERIAL}     {label} usb:1-2.1\n"
            with patch.object(cable, "_run", return_value=line):
                self.assertEqual(cable._usb_target(["fastboot"]), "usb:1-2.1")
            with patch.object(cable, "_run", return_value=line + line), self.assertRaises(RuntimeError):
                cable._usb_target(["fastboot"])
        result = subprocess.CompletedProcess([], 0, stdout="Q8B-mode: ram\nFAILED (remote: 'failed')\n")
        with patch.object(subprocess, "run", return_value=result), self.assertRaises(RuntimeError):
            cable._get(["fastboot"], "Q8B-mode")

    def test_attach_to_edl_reports_missing_board_package_immediately(self):
        with ExitStack() as stack:
            stack.enter_context(patch.object(cable, "_binary", return_value=["fastboot"]))
            stack.enter_context(patch.object(cable, "_usb_target", return_value=None))
            stack.enter_context(patch.object(qcom_macos_edl, "_usb_devices", return_value=[(0x9008, 123, 1)]))
            connect = stack.enter_context(patch.object(cable, "_connect"))
            with self.assertRaisesRegex(ValueError, "9008.*--ram-manifest"):
                cable.start_ram(Path("RadxaQ8BRamFastboot.efi"), None, dry_run=False)
            connect.assert_not_called()

    def test_sahara_handoff_requires_a_new_instance_on_the_same_port(self):
        old = (0x9008, 123, 3)
        new = (0x9008, 123, 4)
        with patch.object(ram_boot.time, "sleep"), patch.object(qcom_macos_edl, "_usb_devices") as usb:
            usb.side_effect = [[old], FileNotFoundError(), [], [new], [new]]
            self.assertEqual(ram_boot._next_device(old[1:]), new[1:])
            usb.side_effect = [[(0x9008, 456, 4)]]
            with self.assertRaisesRegex(RuntimeError, "下载口"):
                ram_boot._next_device(old[1:])

    def test_wrong_writer_session_stops_before_system_transfer(self):
        values = {"is-userspace": "yes", "Q8B-session": "other"}
        with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
            system = Path(folder) / "system"
            index = Path(folder) / "index"
            system.write_bytes(b"test")
            index.write_bytes(hashlib.sha256(b"test").digest())
            stack.enter_context(patch.multiple(cable, SYSTEM_SIZE=4, COUNT=1))
            stack.enter_context(patch.object(cable, "_connect", return_value=["fastboot"]))
            stack.enter_context(patch.object(cable, "_get", side_effect=lambda client, key: values[key]))
            flash = stack.enter_context(patch.object(cable, "_flash"))
            with self.assertRaisesRegex(RuntimeError, "Q8B-session"):
                cable.transfer(system, index, storage="nvme", session="expected")
            flash.assert_not_called()

    def test_old_efi_leaves_during_system_writer_handshake(self):
        with patch.object(cable, "_binary", return_value=["fastboot"]), \
                patch.object(cable, "_usb_target", side_effect=["usb:old", None, "usb:new"]), \
                patch.object(cable.time, "sleep"), \
                patch.object(cable, "_get", side_effect=[
                    "Q8B-SC8280XP", TimeoutError(), "Q8B-SC8280XP", "cable", str(cable.CHUNK)]):
            self.assertEqual(cable._connect("cable"), ["fastboot", "-s", "usb:new"])

    def test_system_transfer_pins_bundled_fastboot_across_reconnect_and_reboot(self):
        with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
            root = Path(folder).resolve()
            fastboot = root / "platform tools" / "fastboot"
            system = root / "system"
            index = root / "index"
            chunks = [bytes([n]) for n in range(10)]
            system.write_bytes(b"".join(chunks))
            index.write_bytes(b"".join(hashlib.sha256(chunk).digest() for chunk in chunks))
            stack.enter_context(patch.multiple(cable, CHUNK=1, SYSTEM_SIZE=10, COUNT=10))
            stack.enter_context(patch.object(cable.shutil, "which", side_effect=AssertionError("PATH lookup")))

            target = "usb:old"
            progress = iter(("0", "1", "10"))
            values = {"product": "Q8B-SC8280XP", "Q8B-mode": "cable", "max-download-size": "1",
                      "is-userspace": "yes", "Q8B-session": "job", "Q8B-storage": "ufs"}
            batches = []

            def run(argv, **kwargs):
                nonlocal target
                self.assertEqual(argv[0], str(fastboot))
                if argv[1:] == ["-l", "devices"]:
                    return subprocess.CompletedProcess(argv, 0, stdout=f"{cable.SERIAL} fastboot {target}\n")
                self.assertEqual(argv[1:3], ["-s", target])
                if argv[3] == "getvar":
                    key = argv[4]
                    value = next(progress) if key == "Q8B-next" else values[key]
                    return subprocess.CompletedProcess(argv, 0, stdout=f"{key}: {value}\n")
                if argv[3] == "-S":
                    # Each flash argument group is "flash", partition, file.
                    batches.append(argv[6::3])
                    if target == "usb:old":
                        target = "usb:new"
                        raise subprocess.TimeoutExpired(argv, kwargs["timeout"])
                return subprocess.CompletedProcess(argv, 0, stdout="")

            process = stack.enter_context(patch.object(subprocess, "run", side_effect=run))
            with self.assertRaisesRegex(ValueError, "absolute"):
                cable.transfer(system, index, storage="ufs", session="job", fastboot=Path("fastboot"))
            process.assert_not_called()
            cable.transfer(system, index, storage="ufs", session="job", fastboot=fastboot)
            names = [f"q8b-{n:04d}" for n in range(10)]
            self.assertEqual(batches, [names[:8], names[1:9], names[9:]])
            self.assertEqual(process.call_args.args[0], [str(fastboot), "-s", "usb:new", "reboot"])

    def test_reconnect_resumes_after_last_ack_and_keeps_new_usb_path(self):
        first = ["fastboot", "-s", "usb:old"]
        second = ["fastboot", "-s", "usb:new"]
        with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
            root = Path(folder)
            image = stack.enter_context((root / "system").open("wb+"))
            image.write(b"abcdef")
            image.flush()
            hashes = b"".join(hashlib.sha256(part).digest() for part in (b"ab", b"cd", b"ef"))
            stack.enter_context(patch.object(cable, "CHUNK", 2))
            stack.enter_context(patch.object(cable, "_connect", return_value=second))
            get = stack.enter_context(patch.object(cable, "_get", side_effect=["job", "2"]))
            flash = stack.enter_context(patch.object(cable, "_flash", side_effect=[TimeoutError(), None]))
            self.assertEqual(cable._send_image(first, image, hashes, "System", root, "job"), second)
            self.assertEqual(get.call_args_list[0].args, (second, "Q8B-session"))
            self.assertEqual(get.call_args_list[1].args, (second, "Q8B-next"))
            self.assertEqual(flash.call_args.args, (second, [("q8b-0002", root / "chunk-0.img")]))
            self.assertEqual((root / "chunk-0.img").read_bytes(), b"ef")
            get.side_effect = ["other"]
            flash.side_effect = TimeoutError()
            with self.assertRaisesRegex(RuntimeError, "Q8B-session"):
                cable._send_image(first, image, hashes, "System", root, "job")
            self.assertEqual(flash.call_count, 3)
