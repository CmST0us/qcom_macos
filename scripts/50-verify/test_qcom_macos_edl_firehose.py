"""Offline Q8B tests. All USB inventories, tools, paths and storage IDs are synthetic."""
from contextlib import redirect_stderr, redirect_stdout
import io
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import qcom_macos_edl as edl
from legacy_ufs import FULL
from ufs_layout import BLOCK

RUN = subprocess.run

TOTAL = FULL.total
MAC = dict(idVendor=0x05c6, idProduct=0x9008, locationID=42, IORegistryEntryID=7)
STORAGE = dict(mem_type="UFS", block_size=BLOCK, total_blocks=TOTAL, serial_num=123456789)
READ_ACK = "Final ACK received for Read operation."
WRITE_ACK = "Program operation successful (final ACK received)."
SWITCH = "Connecting to re-enumerated device in Firehose mode..."


def transcript(writing, lba, blocks, storage):
    messages = [
        "Configure command ACKed.",
        "Getting Storage Info for LUN 0 (StorageType: Ufs, Slot: 0)",
        "DEVPRG LOG: INFO: " + json.dumps({"storage_info": storage}),
    ]
    if writing:
        messages.extend([
            f"PROGRAM (from stream): LUN0, Slot: 0, StartSector: {lba}, numSectorsForXml: {blocks}, "
            f"TotalBytesToStream: {blocks * BLOCK}, SectorSize: 4096, File: input",
            "Program command ACKed, raw mode enabled.",
            f"Raw data stream ({blocks * BLOCK} bytes) sent in 30 ms.",
            WRITE_ACK,
        ])
    else:
        messages.extend([
            f"ReadToStream: LUN0, Slot: 0, FirstSector: {lba}, LastSector: {lba + blocks - 1}, SectorSize: 4096",
            "Read command ACKed, raw mode enabled.",
            f"Successfully read and wrote {blocks * BLOCK} bytes in 25 ms.",
            READ_ACK,
        ])
    lines = ["12:34:56.123 [DEBUG] " + message for message in messages]
    lines[-2] = "\rReading: 100.0% (1.00 / 1.00 MiB) [1.00 MiB/s]      " + lines[-2]
    return "\n".join(lines) + "\n"


class FirehoseTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="edl-test-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name).resolve()
        self.edl = self.root / "host tool"
        self.loader = self.root / "test loader.elf"
        self.source = self.root / "source image"
        self.source.write_bytes(b"A" * BLOCK)
        self.dest = self.root / "read back"
        self.mac = [MAC.copy()]
        self.storage = STORAGE.copy()
        self.commands = []
        self.change = lambda text: text
        self.during = lambda: None
        self.length_change = 0
        self.status = 0
        for obj, name, value in (
                (edl, "_LOCK", self.root / "lock"),
                (edl, "_SYSFS", self.root / "usb"),
                (sys, "platform", "darwin"),
                (subprocess, "run", self.simulate)):
            mock = patch.object(obj, name, value)
            mock.start()
            self.addCleanup(mock.stop)

    def session(self, location=None):
        return edl.Firehose(self.edl, self.loader, location=location)

    def simulate(self, args, **kwargs):
        self.assertEqual(kwargs["stdin"], subprocess.DEVNULL)
        self.assertEqual(kwargs["stdout"], subprocess.PIPE)
        self.assertEqual(kwargs["stderr"], subprocess.STDOUT)
        self.assertGreater(kwargs["timeout"], 0)
        if args[0] == Path(os.sep, "usr", "sbin", "ioreg"):
            self.assertEqual(args[1:], ["-a", "-r", "-c", "IOUSBHostDevice", "-d", "1"])
            return subprocess.CompletedProcess(args, 0, plistlib.dumps(self.mac))
        self.assertEqual(args[:11], [self.edl, "--loader", self.loader, "--memory", "UFS",
                                     "--vid", "05c6", "--pid", "9008", "--loglevel", "Debug"])
        self.assertEqual(args[-2:], ["--lun", "0"])
        op, start, *params = args[11:-2]
        self.assertIn(op, ("read-sector", "write-sector"))
        self.commands.append((op, int(start)))
        self.during()
        if op == "read-sector":
            count, path = params
            blocks = int(count)
            Path(path).write_bytes(b"B" * (blocks * BLOCK + self.length_change))
        else:
            path, = params
            self.assertIn(int(path.name), kwargs["pass_fds"])
            data = path.read_bytes()
            self.assertEqual(data, b"A" * len(data))
            blocks = len(data) // BLOCK
        output = transcript(op == "write-sector", int(start), blocks, self.storage)
        return subprocess.CompletedProcess(args, self.status, self.change(output).encode())

    def linux_device(self, port, pid="9008"):
        folder = edl._SYSFS / port
        folder.mkdir(parents=True)
        for key, value in (("idVendor", "05C6"), ("idProduct", pid), ("devnum", "23")):
            (folder / key).write_text(value + "\n")
        return folder

    def test_read_write_limits_and_session_lifetime(self):
        session = self.session(42)
        with self.assertRaises(edl.FirehoseError):
            session.read(0, 1, self.dest)
        with session as board:
            self.assertIs(board, session)
            with self.assertRaises(edl.FirehoseError):
                board.write(0, self.source)
            board.read(TOTAL - 2, 2, self.dest)
            self.assertEqual(self.dest.read_bytes(), b"B" * (2 * BLOCK))
            self.assertEqual(self.dest.stat().st_mode & 0o777, 0o600)
            board.write(TOTAL - 1, self.source)
            board.write(0, self.source)
        with self.assertRaises(edl.FirehoseError):
            session.write(0, self.source)
        with session, self.assertRaises(edl.FirehoseError):
            session.write(0, self.source)
        self.assertEqual(self.commands, [("read-sector", TOTAL - 2), ("write-sector", TOTAL - 1),
                                         ("write-sector", 0)])

    def test_exclusion_and_unlock_on_entry_and_exit_errors(self):
        with self.assertRaises(edl.FirehoseError), self.session(43):
            self.fail("wrong port")
        session = self.session()
        with session:
            for attempt in (session, self.session(), edl.Firehose(self.root / "other", self.loader)):
                with self.assertRaises(edl.FirehoseError), attempt:
                    self.fail("overlapping context")
        with self.assertRaises(edl.FirehoseError), session:
            self.mac.clear()
        self.mac = [MAC.copy()]
        with self.assertRaisesRegex(ValueError, "caller"), session:
            self.mac.clear()
            raise ValueError("caller")
        self.mac = [MAC.copy()]
        with session:
            pass
        self.assertFalse(self.commands)

    def test_mac_requires_one_board_even_with_location(self):
        for devices in ([], [dict(MAC, idProduct=0x900e)], [MAC, dict(MAC, locationID=43)],
                        [MAC, dict(MAC, idProduct=0x900e)], [MAC, MAC], [dict(MAC, locationID=0)],
                        [dict(MAC, IORegistryEntryID=0)], [dict(MAC, idVendor=0)]):
            self.mac = devices
            with self.subTest(devices=devices), self.assertRaises(edl.FirehoseError), self.session(42):
                self.fail("ambiguous or absent device")
        self.mac = [MAC]
        for location in ("42", 42.0, True):
            with self.assertRaises(edl.FirehoseError), self.session(location):
                self.fail("invalid location")
        self.assertFalse(self.commands)

    def test_linux_port_and_reconnection(self):
        sys.platform = "linux"
        folder = self.linux_device("2-1.3")
        (edl._SYSFS / "2-1.3:1.0").mkdir()
        with self.assertRaises(edl.FirehoseError), self.session("2-1"):
            self.fail("wrong Linux port")
        with self.assertRaises(edl.FirehoseError), self.session("2-1.3") as device:
            device.read(0, 1, self.dest)
            (folder / "devnum").write_text("24\n")
            device.write(0, self.source)
        self.assertEqual(self.commands, [("read-sector", 0)])
        other = self.linux_device("2-3")
        for product in ("9008", "900e"):
            (other / "idProduct").write_text(product)
            with self.assertRaises(edl.FirehoseError), self.session("2-1.3"):
                self.fail("second device")

    def test_standalone_copy_with_simulated_child_and_process_lock(self):
        sys.platform = "linux"
        self.linux_device("1-3")
        shutil.copyfile(edl.__file__, self.root / "qcom_macos_edl.py")
        # Use this interpreter explicitly, including on hosts with no executable temp mount.
        self.edl.write_text("""
from pathlib import Path
import sys
import qcom_macos_edl

directory = Path(__file__).parent
qcom_macos_edl._LOCK = directory / 'lock'
qcom_macos_edl._SYSFS = directory / 'usb'
sys.platform = 'linux'
try:
    with qcom_macos_edl.Firehose(Path('unused'), Path('unused')):
        raise SystemExit(10)
except qcom_macos_edl.FirehoseError as exc:
    assert 'active' in str(exc)
if sys.argv[11] == 'read-sector':
    Path(sys.argv[14]).write_bytes(b'B' * 4096)
    print((directory / 'receive').read_text())
elif sys.argv[11] == 'write-sector':
    assert Path(sys.argv[13]).read_bytes() == b'A' * 4096
    print((directory / 'send').read_text())
else:
    raise SystemExit(11)
""")
        (self.root / "receive").write_text(transcript(False, 0, 1, STORAGE))
        (self.root / "send").write_text(transcript(True, 1, 1, STORAGE))

        def child(command, **kwargs):
            self.assertEqual(command[0], self.edl)
            return RUN([sys.executable, "-B", *command], cwd=self.root, **kwargs)

        with patch.object(subprocess, "run", child), self.session("1-3") as device:
            device.read(0, 1, self.dest)
            device.write(1, self.source)
        self.assertEqual(self.dest.read_bytes(), b"B" * BLOCK)

    def test_lock_replacement_and_unsupported_host(self):
        with self.assertRaises(edl.FirehoseError), self.session() as device:
            edl._LOCK.rename(self.root / "old")
            edl._LOCK.touch()
            device.read(0, 1, self.dest)
        sys.platform = "unsupported"
        with self.assertRaises(edl.FirehoseError), self.session():
            self.fail("unsupported platform")
        self.assertFalse(self.commands)

    def test_initial_sahara_transition_only(self):
        self.change = lambda log: "01:23:45.123 [DEBUG] " + SWITCH + "\n" + log
        self.during = lambda: self.mac[0].update(IORegistryEntryID=8)
        with self.session() as device:
            device.read(0, 1, self.dest)
            with self.assertRaises(edl.FirehoseError):
                device.write(1, self.source)
            with self.assertRaises(edl.FirehoseError):
                device.write(2, self.source)
        self.assertEqual(len(self.commands), 2)

    def test_changed_device_during_read_never_publishes(self):
        for change in (dict(locationID=43), dict(IORegistryEntryID=8), dict(idProduct=0x900e)):
            self.mac = [MAC.copy()]
            self.during = lambda: self.mac[0].update(change)
            with self.assertRaises(edl.FirehoseError), self.session() as device:
                device.read(0, 1, self.dest)
            self.assertFalse(self.dest.exists())

    def test_same_port_replug_before_write_is_rejected_without_launch(self):
        with self.session() as device:
            device.read(0, 1, self.dest)
            self.mac[0]["IORegistryEntryID"] += 1
            with self.assertRaises(edl.FirehoseError):
                device.write(0, self.source)
            self.mac[0]["IORegistryEntryID"] -= 1
            with self.assertRaises(edl.FirehoseError):
                device.write(0, self.source)
        self.assertEqual(self.commands, [("read-sector", 0)])

    def test_storage_identity_and_geometry_checked_on_every_transfer(self):
        for writing in (False, True):
            for change in (dict(total_blocks=TOTAL + 1), dict(block_size=512), dict(serial_num=1234)):
                self.storage = STORAGE.copy()
                with self.subTest(writing=writing, change=change), self.session() as device:
                    device.read(0, 1, self.root / "probe")
                    (self.root / "probe").unlink()
                    self.storage.update(change)
                    with self.assertRaises(edl.FirehoseError):
                        if writing:
                            device.write(5, self.source)
                        else:
                            device.read(5, 1, self.dest)
                    with self.assertRaises(edl.FirehoseError):
                        device.write(0, self.source)
                self.assertFalse(self.dest.exists())

    def test_invalid_geometry_blocks_first_write(self):
        for change in (dict(total_blocks=TOTAL - 1), dict(total_blocks=float(TOTAL)), dict(lun=1),
                       dict(block_size="4096"), dict(mem_type="eMMC"), dict(serial_num=0),
                       dict(serial_num=True), dict(serial_num=None)):
            self.storage = dict(STORAGE, **change)
            with self.subTest(change=change), self.session() as device:
                with self.assertRaises(edl.FirehoseError):
                    device.read(0, 1, self.dest)
                with self.assertRaises(edl.FirehoseError):
                    device.write(0, self.source)
            self.assertFalse(self.dest.exists())
        self.assertTrue(all(cmd == "read-sector" for cmd, _ in self.commands))

    def test_strict_debug_transcript(self):
        for writing, ack in ((True, WRITE_ACK), (False, READ_ACK)):
            log = transcript(writing, 4, 2, STORAGE)
            start = "StartSector: 4" if writing else "FirstSector: 4"
            for bad in (
                    log.replace("Configure command ACKed.", "Configured"),
                    log.replace(ack, "All done."), log.replace(ack, "DEVPRG LOG: " + ack),
                    log.replace("[DEBUG] " + ack, "[INFO] " + ack),
                    log.replace(ack, ack + " extra"), log + "[DEBUG] " + ack,
                    log.replace(ack, READ_ACK if writing else WRITE_ACK),
                    log.replace("raw mode enabled", "unexpected"), log.replace(start, start + "1"),
                    log.replace("LUN0", "LUN1"), log.replace("Slot: 0", "Slot: 1"),
                    log.replace('"block_size":', '"block_size": 4096, "block_size":'),
                    log.replace('"total_blocks":', '"other":'), log.replace("storage_info", "other"),
                    log.replace('"block_size": 4096', '"block_size": invalid'),
                    log + "[ERROR] test", log + "[DEBUG] DEVPRG LOG: ERROR: failure",
                    log + "[WARN] NAK", log + "[WARN] using default sector size",
                    "\n".join(reversed(log.splitlines())), log + log):
                with self.assertRaises(edl.FirehoseError):
                    edl.Firehose._parse_receipt(bad.encode(), 4, 2, writing)
            with self.assertRaises(edl.FirehoseError):
                edl.Firehose._parse_receipt(log.encode() + b"\xff", 4, 2, writing)

    def test_short_long_and_unsuccessful_reads_discard_partial_files(self):
        for self.length_change, self.status in ((-1, 0), (1, 0), (0, 1)):
            with self.session() as device:
                before = set(self.root.iterdir())
                with self.assertRaises(edl.FirehoseError):
                    device.read(0, 1, self.dest)
                self.assertEqual(set(self.root.iterdir()), before)
                with self.assertRaises(edl.FirehoseError):
                    device.write(0, self.source)

    def test_no_overwrite_or_partial_publication(self):
        with self.session() as device:
            self.dest.touch()
            with self.assertRaises(FileExistsError):
                device.read(0, 1, self.dest)
            self.dest.unlink()
            self.dest.symlink_to("missing")
            with self.assertRaises(FileExistsError):
                device.read(0, 1, self.dest)
            self.dest.unlink()
            self.assertFalse(self.commands)
            self.during = lambda: self.dest.write_bytes(b"racing publisher")
            with self.assertRaises(FileExistsError):
                device.read(0, 1, self.dest)
            self.assertEqual(self.dest.read_bytes(), b"racing publisher")

    def test_bounds_and_regular_sources(self):
        with self.session() as device:
            for lba, count in ((-1, 1), (0, 0), (0, -1), (TOTAL, 1), (TOTAL - 1, 2),
                               (True, 1), (1, True), (1.0, 1), (0, 1 << 64)):
                with self.assertRaises(ValueError):
                    device.read(lba, count, self.dest)
            device.read(0, 1, self.dest)
            for lba in (-1, TOTAL, True, 0.0):
                with self.assertRaises(ValueError):
                    device.write(lba, self.source)
            link = self.root / "link"
            link.symlink_to(self.source)
            fifo = self.root / "fifo"
            os.mkfifo(fifo)
            for path in (link, fifo, self.root):
                with self.assertRaises(ValueError):
                    device.write(0, path)
            for length in (0, 4095, 4097, 2 * BLOCK):
                self.source.write_bytes(bytes(length))
                with self.assertRaises(ValueError):
                    device.write(TOTAL - 1, self.source)
        self.assertEqual(self.commands, [("read-sector", 0)])

    def test_replaced_source_is_not_substituted(self):
        replacement = self.root / "new"
        replacement.write_bytes(b"C" * (2 * BLOCK))
        with self.session() as device:
            device.read(0, 1, self.dest)
            self.during = lambda: replacement.replace(self.source)
            with self.assertRaisesRegex(edl.FirehoseError, "Source changed"):
                device.write(TOTAL - 1, self.source)
            with self.assertRaises(edl.FirehoseError):
                device.write(0, self.source)

    def test_redaction_timeout_and_missing_ack(self):
        captured = io.StringIO()
        for timeout in (True, False):
            if timeout:
                def fail():
                    raise subprocess.TimeoutExpired("fake", 1, output=b"private-marker")
                self.during = fail
            else:
                self.during = lambda: None
                self.change = lambda log: log.replace(READ_ACK, "private-marker")
            with redirect_stdout(captured), redirect_stderr(captured), self.session() as device:
                with self.assertRaises(edl.FirehoseError) as failure:
                    device.read(0, 1, self.dest)
            self.assertNotIn("private-marker", str(failure.exception))
            self.assertNotIn(str(STORAGE["serial_num"]), str(failure.exception))
            self.assertFalse(self.dest.exists())
        self.assertEqual(captured.getvalue(), "")


if __name__ == "__main__":
    unittest.main()
