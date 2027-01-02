"""Exercise the J3 CLI and Firehose transport with an isolated synthetic USB inventory."""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "lib"))
import build_cli
import qcom_macos_edl
import storage_firehose


class NvmeTransportTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        self.port = 42 if sys.platform == "darwin" else "1-2"
        self.instance = 7
        self.info = dict(mem_type="NVMe", block_size=512, total_blocks=1_953_525_168, serial_num=45)
        self.calls = []
        self.ack = True
        self.source = self.work / "block"
        self.source.write_bytes(bytes(4096))
        for key, value in (("_LOCK", self.work / "lock"), ("_run", self.command),
                           ("_usb_devices", lambda: [(0x9008, self.port, self.instance)])):
            mock = patch.object(qcom_macos_edl, key, value)
            mock.start()
            self.addCleanup(mock.stop)

    def session(self):
        return storage_firehose.NvmeFirehose(self.work / "edl", self.work / "loader", location=self.port)

    def command(self, args, timeout, *, pass_fds=()):
        self.assertEqual(args[3:7], ["--memory", "Nvme", "--slot", "0"])
        self.assertEqual(args[-2:], ["--lun", "0"])
        op, start, *data = args[13:-2]
        self.calls.append(op)
        sector = self.info["block_size"]
        events = ["Configure command ACKed.", "Getting Storage Info for LUN 0 (StorageType: Nvme, Slot: 0)",
                  "DEVPRG LOG: INFO: " + json.dumps({"storage_info": self.info})]
        if op == "read-sector":
            blocks, path = data
            path.write_bytes(bytes(int(blocks) * sector))
            events += [f"ReadToStream: LUN0, Slot: 0, FirstSector: {start}, "
                       f"LastSector: {int(start) + int(blocks) - 1}, SectorSize: {sector}",
                       "Read command ACKed, raw mode enabled.", "Final ACK received for Read operation."]
        else:
            self.assertEqual(op, "write-sector")
            self.assertIn(int(data[0].name), pass_fds)
            size = len(data[0].read_bytes())
            events += [f"PROGRAM (from stream): LUN0, Slot: 0, StartSector: {start}, "
                       f"numSectorsForXml: {size // sector}, TotalBytesToStream: {size}, "
                       f"SectorSize: {sector}, File: input", "Program command ACKed, raw mode enabled.",
                       "Program operation successful (final ACK received)."]
        if not self.ack:
            events.pop()
        return "".join(f"[DEBUG] {message}\n" for message in events).encode()

    def test_native_sector_sizes(self):
        for sector in (512, 4096):
            self.info["block_size"] = sector
            with self.subTest(sector=sector), self.session() as session:
                self.calls.clear()
                disk = session.probe(self.work)
                self.assertEqual(disk.layout.sector_size, sector)
                session.write(256, self.source)
                self.assertEqual(self.calls, ["read-sector", "read-sector", "write-sector"])

    def test_swap_before_write(self):
        for field, value in (("serial_num", 123), ("block_size", 4096), ("mem_type", "UFS"),
                             ("total_blocks", 1_953_525_169)):
            with self.subTest(field=field), self.session() as session:
                session.probe(self.work)
                with patch.dict(self.info, {field: value}), self.assertRaises(qcom_macos_edl.FirehoseError):
                    session.write(0, self.source)
        self.assertNotIn("write-sector", self.calls)

    def test_write_binds_the_opened_source_to_the_file_before_probe(self):
        write = qcom_macos_edl.FirehoseSession.write

        def replace():
            other = self.work / "replacement"
            other.write_bytes(b"X" * self.source.stat().st_size)
            other.replace(self.source)

        def probe(args, timeout, *, pass_fds):
            trace = self.command(args, timeout, pass_fds=pass_fds)
            if self.calls[-1] == "read-sector":
                if when == "probe":
                    replace()
                elif when == "in-place":
                    self.source.write_bytes(b"Y" * self.source.stat().st_size)
                    os.utime(self.source, (1, 1))
            return trace

        def before_open(session, lba, source):
            if when == "open":
                replace()
            write(session, lba, source)

        for when in ("probe", "open", "in-place"):
            with self.subTest(when=when), self.session() as session:
                self.calls.clear()
                session.probe(self.work)
                with patch.object(qcom_macos_edl, "_run", probe), patch.object(qcom_macos_edl.FirehoseSession, "write", before_open):
                    with self.assertRaises(qcom_macos_edl.FirehoseError):
                        session.write(1, self.source)
                self.assertEqual(self.calls, ["read-sector", "read-sector"])

    def test_bad_readback_or_geometry_change_never_publishes_or_reuses_session(self):
        dest = self.work / "readback"

        def short_read(args, timeout, *, pass_fds):
            trace = self.command(args, timeout, pass_fds=pass_fds)
            args[-3].write_bytes(bytes(self.info["block_size"] - 1))
            return trace

        for change in ({"block_size": 4096}, {"total_blocks": self.info["total_blocks"] + 1}, {}):
            with self.subTest(change=change), self.session() as session:
                session.probe(self.work)
                command = self.command if change else short_read
                with patch.dict(self.info, change), patch.object(qcom_macos_edl, "_run", command):
                    with self.assertRaises(qcom_macos_edl.FirehoseError):
                        session.read(1, 1, dest)
                self.assertFalse(dest.exists())
                with self.assertRaises(qcom_macos_edl.FirehoseError):
                    session.write(1, self.source)
        self.assertNotIn("write-sector", self.calls)

    def test_port_change_or_missing_serial(self):
        with self.assertRaisesRegex(qcom_macos_edl.FirehoseError, "USB connection changed"), self.session() as session:
            session.probe(self.work)
            self.instance += 1
            session.write(1, self.source)
        self.info["serial_num"] = 0
        with self.session() as session:
            self.assertIsNone(session.probe(self.work).serial)
            with self.assertRaises(qcom_macos_edl.FirehoseError):
                session.write(0, self.source)
        self.assertNotIn("write-sector", self.calls)

    def test_boundaries_and_programmer_fallback(self):
        self.info["total_blocks"] = (1 << 32) + 13
        with self.session() as session:
            session.probe(self.work)
            with self.assertRaises(ValueError):
                session.read(0xffffffff, 2, self.work / "outside")
            with self.assertRaises(qcom_macos_edl.FirehoseError):
                session.write(1, self.source)
        self.assertNotIn("write-sector", self.calls)
        self.ack = False
        with self.session() as session, self.assertRaises(qcom_macos_edl.FirehoseError):
            session.probe(self.work)
        self.ack = True
        trace = self.command([None] * 3 + ["--memory", "Nvme", "--slot", "0"] + [None] * 6 +
                             ["read-sector", "0", "1", self.work / "fake", "--lun", "0"], 1)
        with self.assertRaises(qcom_macos_edl.FirehoseError):
            storage_firehose._nvme_receipt(trace + b"Failed to get the block size for the namespace 1\n", 0, 1, False)

    def test_commands_keep_probe_and_deployment_separate(self):
        with patch.object(build_cli, "show_command") as show:
            build_cli.dispatch(["nvme-probe", "--commands"], {})
            probe = show.call_args.args[1]
            self.assertEqual(probe.name, "nvme-probe")
            self.assertIn("probe", probe.command)
            self.assertEqual(probe.command.index("--loader") + 2, len(probe.command))
        for action, flags in (("update", []), ("repair", []), ("install", ["--location", "0x20120000", "--yes"])):
            with patch.object(build_cli, "show_command") as show:
                name = "nvme-" + action
                build_cli.dispatch([name, *flags, "--commands"], {})
                task = show.call_args.args[1]
                self.assertEqual(task.name, name)
                expected = [action, "--storage", "nvme", "--transport", "edl"]
                self.assertEqual(list(task.command[task.command.index(action):]), expected + (flags or ["--dry-run"]))
        with self.assertRaisesRegex(ValueError, "separately"):
            build_cli.dispatch(["build", "nvme-install"], {})


if __name__ == "__main__":
    unittest.main()
