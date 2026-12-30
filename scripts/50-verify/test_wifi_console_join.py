"""Replay M6 Wi-Fi input, cleanup and system scan delivery using synthetic captures."""
from contextlib import nullcontext, redirect_stderr, redirect_stdout
import hashlib
import io
from pathlib import Path
from runpy import run_path
import struct
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import zlib

VERIFY = Path(__file__).resolve().parent
DEPLOY = VERIFY.parent / "40-deploy"
with patch.object(sys, "path", [str(VERIFY), *sys.path]):
    import test_mt7925_radio_verify as replay
    from test_trial_uart_console import TAG, live, monitor, row
    # Skip the cycle's nested device, console and report loaders. All its I/O is injected below.
    with patch("runpy.run_path", return_value={}):
        CYCLE = run_path(str(DEPLOY / "run-bench-trial.py"))

TRIAL = dict(tag=TAG, radio_test=True, uart_ethernet=False, ram_trial="setup", gpu_mode=4,
             boot_args="q8b-radio=1 ethernet=1 q8b-uart=1 q8b-hid=1 q8b-usb=1 q8b-gpu=4 "
                       "q8b-metal=2 q8b-ram=1 data-persist=0 q8b-login-trace=1")
SSID = "q8b-合成网络".encode()
PASSWORD = bytes(range(65, 81))
PMK = hashlib.pbkdf2_hmac("sha1", PASSWORD, SSID, 4096, 32)
PAYLOAD = SSID + PMK
RADIO = row("[q8b-radio] stage=7 rc=0 scans=1 fail=0 bss=3 beacon=2 events=7")
READY = row("READY 11")
TIMEOUT = monitor.__globals__["REQUEST_TIMEOUT"]


class WifiTestCase(unittest.TestCase):
    def setUp(self):
        self.output = io.StringIO()
        self.log = io.BytesIO()
        self.enterContext(redirect_stdout(self.output))
        self.enterContext(redirect_stderr(self.output))

    def tearDown(self):
        transcript = self.output.getvalue().encode() + self.log.getvalue()
        for value in (SSID, PASSWORD, PMK):
            self.assertNotIn(value, transcript)
            self.assertNotIn(repr(value).encode(), transcript)
            self.assertNotIn(value.hex().encode(), transcript.lower())

    def assert_wiped(self):
        self.assertEqual(len(self.wifi), len(PAYLOAD))
        self.assertFalse(any(self.wifi), "SSID/PMK buffer still contains nonzero bytes")


class WifiInputTests(WifiTestCase):
    def test_pipe_owned_before_subprocesses_and_wiped_on_preflight_failure(self):
        stream = io.BytesIO(SSID + b"\n" + PASSWORD + b"\n")
        pipe = CYCLE["wifi_pipe"]
        with patch.dict(CYCLE["wifi_request"].__globals__,
                        sys=SimpleNamespace(stdin=SimpleNamespace(buffer=stream, isatty=lambda: False)),
                        os=SimpleNamespace(getenv={"WIFI_JOIN": "stdin"}.get)):
            with pipe({"RADIO_TRIAL": 1}, True) as unused:
                self.assertIsNone(unused)
                self.assertEqual(stream.tell(), 0)
            with self.assertRaises(OSError), pipe({"RADIO_TRIAL": 1}, False) as self.wifi:
                self.assertEqual(stream.read(), b"")
                self.assertEqual(self.wifi, PAYLOAD)
                raise OSError("synthetic preflight failure")
            self.assert_wiped()

    def read(self, name=SSID, password=PASSWORD, *, source="stdin", tty=False, trial=TRIAL):
        self.pipe = io.BytesIO(name + b"\r\n" + password + b"\n")
        self.prompt = Mock(side_effect=[name.decode(), password.decode()] if tty else AssertionError)
        stdin = SimpleNamespace(buffer=self.pipe, isatty=lambda: tty)
        request = CYCLE["wifi_request"]
        with patch.dict(request.__globals__, os=SimpleNamespace(getenv={"WIFI_JOIN": source}.get),
                        sys=SimpleNamespace(stdin=stdin), getpass=SimpleNamespace(getpass=self.prompt)):
            return request(trial)

    def test_pipe_and_hidden_prompt_produce_only_ssid_and_pmk(self):
        for source in ("stdin", "prompt"):
            with self.subTest(source=source):
                result = self.read(source=source, tty=source == "prompt")
                self.assertIsInstance(result, bytearray)
                self.assertEqual(result, PAYLOAD)
                self.assertEqual(self.prompt.call_count, 2 if source == "prompt" else 0)
                self.assertEqual(self.pipe.tell(), 0 if source == "prompt" else len(self.pipe.getvalue()))

    def test_disabled_or_incompatible_source_never_consumes_input(self):
        self.assertIsNone(self.read(source=""))
        self.assertEqual(self.pipe.tell(), 0)
        self.prompt.assert_not_called()
        for source, tty, trial in (("prompt", False, TRIAL), ("stdin", True, TRIAL),
                                   (PASSWORD.decode(), False, TRIAL), ("stdin", False, {}),
                                   ("prompt", True, dict(TRIAL, radio_test=False))):
            with self.subTest(source=source, tty=tty):
                with self.assertRaises(ValueError) as error:
                    self.read(source=source, tty=tty, trial=trial)
                self.assertNotIn(PASSWORD, str(error.exception).encode())
                self.assertEqual(self.pipe.tell(), 0)
                self.prompt.assert_not_called()

    def test_lengths_are_checked_in_bytes_and_spaces_are_preserved(self):
        for name, password in ((b"x", b" 123456 "), ("界".encode() * 10 + b"  ", b"p" * 63)):
            with self.subTest(lengths=(len(name), len(password))):
                expected = name + hashlib.pbkdf2_hmac("sha1", password, name, 4096, 32)
                self.assertEqual(self.read(name, password), expected)
        for name, password in ((b"", PASSWORD), ("界".encode() * 11, PASSWORD),
                               (SSID, b""), (SSID, b"p" * 7), (SSID, b"p" * 64)):
            with self.subTest(lengths=(len(name), len(password))):
                with self.assertRaises(ValueError) as error:
                    self.read(name, password)
                for value in (name, password):
                    if value:
                        self.assertNotIn(value, str(error.exception).encode())


class WifiConsoleTests(WifiTestCase):
    def replay(self, *events, network=None, write_header=len, write_block=len):
        # Bytes arrive from the board, strings are HID input, numbers advance the clock.
        events = iter(events)
        board, stdin = object(), SimpleNamespace()
        clock = 0
        self.wifi = bytearray(PAYLOAD)
        self.headers, self.blocks = [], []

        def poll(readers, writers, errors, timeout):
            nonlocal clock
            if writers:
                return [], writers, []
            event = next(events, b"")
            if isinstance(event, bytes):
                port.read.return_value = event
                return [board], [], []
            if isinstance(event, str):
                stdin.buffer = io.BytesIO(event.encode())
                return [stdin], [], []
            clock += event
            return [], [], []

        def header(fd, data):
            self.assertIs(fd, board)
            self.headers.append(bytes(data))
            return write_header(data)

        def payload(fd, data):
            self.assertIs(fd, board)
            self.blocks.append(bytes(data))
            return write_block(data)

        port = SimpleNamespace(read=Mock(), write=header)
        timer = SimpleNamespace(monotonic=lambda: clock, sleep=lambda seconds: None)
        selector = SimpleNamespace(select=poll)
        write_payload = monitor.__globals__["write_payload"]
        with (
            patch.dict(monitor.__globals__, os=port, sys=SimpleNamespace(stdin=stdin), time=timer, select=selector),
            patch.dict(write_payload.__globals__, os=SimpleNamespace(write=payload), time=timer, select=selector),
            patch.object(Path, "open", return_value=nullcontext(self.log)),
        ):
            monitor(board, TAG, Path("fixture"), network, wifi=self.wifi)

    def test_fragmented_join_is_tagged_checksummed_and_sent_once(self):
        self.replay(b"UEFI Ver 1\r\nExit EBS\r\n", live(10) + RADIO[:13], RADIO[13:], live(10), row("ACK 9 OK"),
                    READY[:-3], READY[-3:] + READY, row("ACK 11 OK"), live(11) + RADIO,
                    row("NET 42 00000000 " + PAYLOAD.hex()))
        packet, = self.headers
        magic, tag, sequence, op, version, size, crc, checksum = struct.unpack("<4s8sIBBHII", packet)
        self.assertEqual((magic, tag, sequence, op, version), (b"Q8I1", TAG[4:].encode(), 11, 5, 1))
        self.assertEqual((size, crc, checksum), (len(PAYLOAD), zlib.crc32(PAYLOAD), zlib.crc32(packet[:-4])))
        self.assertEqual(b"".join(self.blocks), PAYLOAD.hex().encode())
        self.assert_wiped()
        self.assertIn(RADIO.rstrip(), self.log.getvalue())
        self.assertNotIn(b"READY ", self.log.getvalue())

    def test_requires_current_live_and_successful_radio_stage(self):
        other = b"q8b-fedcba98"
        for events in ((RADIO,), (live(10).replace(TAG.encode(), other), RADIO),
                       (live(10), RADIO.replace(TAG.encode(), other)), (live(10), TIMEOUT, RADIO),
                       (live(10), RADIO.replace(b"stage=7", b"stage=6")),
                       (live(10), RADIO.replace(b"rc=0", b"rc=-1"))):
            with self.subTest(events=events):
                self.replay(*events, READY)
                self.assertFalse(self.headers)
                self.assertFalse(self.blocks)

    def test_ready_requires_an_outstanding_join_for_this_tag_and_sequence(self):
        self.replay(row("READY None"), READY)
        self.assertFalse(self.blocks)
        self.replay(live(10), RADIO, READY.replace(TAG.encode(), b"q8b-fedcba98"),
                    row("READY 10"), row("READY 12"), row("READY 11 extra"))
        self.assertEqual(len(self.headers), 1)
        self.assertFalse(self.blocks)

    def test_hid_ready_cannot_trigger_a_join(self):
        self.replay(live(10), "key tab\n", RADIO, READY, row("ACK 11 OK"), live(11) + RADIO, READY)
        self.assertEqual([struct.unpack_from("<IB", p, 12) for p in self.headers], [(11, 1), (12, 5)])
        self.assertFalse(self.blocks)

    def test_rejects_serial_network_before_any_io(self):
        with self.assertRaises(ValueError):
            self.replay(live(10), RADIO, READY, network=object())
        self.assertFalse(self.headers)
        self.assertFalse(self.blocks)
        self.assertFalse(self.log.getvalue())

    def test_cancelled_join_wipes_buffer_and_ignores_late_ready(self):
        for event in (TIMEOUT, b"Exit EBS\r\n", b"UEFI Ver 1\n", row("ACK 11 ERR"), row("ACK 11 OK")):
            with self.subTest(event=event):
                self.replay(live(10), RADIO, event, READY, live(11) + RADIO, row("READY 12"))
                self.assertEqual(len(self.headers), 1)
                self.assertFalse(self.blocks)
                self.assert_wiped()

    def test_short_header_discards_request(self):
        for write in (lambda packet: len(packet) - 1, Mock(side_effect=BlockingIOError)):
            with self.subTest(write=write):
                self.replay(live(10), RADIO, READY, live(11) + RADIO, write_header=write)
                self.assertEqual(len(self.headers), 1)
                self.assertFalse(self.blocks)
                self.assert_wiped()

    def test_short_payload_cannot_be_retried(self):
        self.replay(live(10), RADIO, READY, READY, live(11) + RADIO, write_block=lambda block: 0)
        self.assertEqual(len(self.headers), 1)
        self.assertEqual(len(self.blocks), 1)
        self.assert_wiped()

    def test_write_exception_wipes_buffer(self):
        for step in ("write_header", "write_block"):
            with self.subTest(step=step):
                with self.assertRaises(OSError):
                    self.replay(live(10), RADIO, READY, **{step: Mock(side_effect=OSError)})
                self.assert_wiped()


def wlan(at, text):
    return f"[{at:12.6f}]: [q8b-wlan] {text}\n"


LAUNCH = "[   49.000000]: exec: pid 133 airportd\n"
GET_POWER = wlan(49.1, "get=1 type=19 len=24 rc=0 pid=133")
SET_POWER = wlan(49.2, "set=19 on=1 cached=0 rc=0 pid=133")
AVAILABLE = wlan(49.3, "available=1 post=0 manager=133 retry=0")
LIVE = wlan(50, "set=10 on=0 cached=0 rc=0 pid=133")
CACHED = wlan(51, "set=10 on=0 cached=1 rc=0 pid=133")
GET_RESULT = wlan(51.1, "get=1 type=11 len=2280 rc=0 pid=133")
BASELINE = wlan(51.2, "manager=133 lists=1 delivered=2")
FIRST_SCAN = wlan(55, "scan=3 post=0 cache=0")
FIRST_LIST = wlan(55.1, "manager=133 lists=2 delivered=6")
MULTIPLE = wlan(60, "set=86 on=0 cached=0 rc=0 pid=133")
SECOND_SCAN = wlan(64, "scan=4 post=0 cache=0")
SECOND_LIST = wlan(64.1, "manager=133 lists=3 delivered=11")
MANAGER = (LAUNCH + GET_POWER + SET_POWER + AVAILABLE + LIVE + CACHED + GET_RESULT + BASELINE
           + FIRST_SCAN + FIRST_LIST + MULTIPLE + SECOND_SCAN + SECOND_LIST)


class WifiManagerTests(unittest.TestCase):
    check = replay.RadioReplayTests.check

    def setUp(self):
        replay.RadioReplayTests.setUp(self)
        self.args = "q8b-wlan=1 " + replay.ARGS
        replay.recovery(self.path, dict(replay.TRIAL, radio_wlan=True, radio_stop_report=True, boot_args=self.args))
        stop = replay.radio_row(120, False).replace("stage=7", "stage=8")
        (self.path / "radio-stop.log").write_text(f"Q8B {TAG} {stop}")

    def capture(self, data, **options):
        replay.window(self.path, replay.messages(online=False, extra=data), args=self.args, online=False, **options)

    def test_manager_counts_live_lists_separately_from_cache_and_corewlan(self):
        sample = ("[   70.000000]: [q8b-helper] pid=303 [q8b-net] cw=1 enum_ok=1 interfaces=1 matches=1 "
                  "power=1 channels_ok=1 channels=38 cache_ok=1 cached=0\n")
        scan = "[   71.000000]: [q8b-helper] pid=303 [q8b-net] scan=1 rc=0 count=0\n"
        self.capture(MANAGER + sample + scan + sample.replace("70.0", "86.0"))
        self.assertIn("airportd=133 lists=3 delivered=11 batches=2 records=9", self.check("manager", ok=True))
        self.assertIn("主动扫描未返回网络", self.check("corewlan"))
        self.check("peer", ok=True)
        self.check("manager", require=True)
        (self.path / "ble-peer.log").write_bytes(replay.HOST)
        self.check("manager", ok=True, require=True)

    def test_other_live_requests_can_overlap_a_list_in_progress(self):
        other = wlan(52, "set=86 on=0 cached=0 rc=0 pid=411")
        overlap = MULTIPLE.replace("60.000000", "55.050000")
        data = MANAGER.replace(MULTIPLE, "").replace(FIRST_SCAN, other + FIRST_SCAN + overlap)
        self.capture(data)
        self.assertIn("batches=2 records=9", self.check("manager", ok=True))
        self.capture(data.replace(overlap, overlap.replace("pid=133", "pid=411")))
        self.check("manager")

    def test_unclocked_completion_requires_a_fresh_request(self):
        gap = "fragment[q8b-wlan] scan=2 post=0 cache=0\n"
        self.capture(MANAGER.replace(LIVE, gap + LIVE))
        self.check("manager", ok=True)
        self.capture(MANAGER.replace(FIRST_SCAN, gap + FIRST_SCAN))
        self.check("manager")

    def test_requires_one_airportd_and_successful_startup_and_get11(self):
        for missing in (LAUNCH, GET_POWER, SET_POWER, AVAILABLE, GET_RESULT):
            with self.subTest(missing=missing):
                self.capture(MANAGER.replace(missing, ""))
                self.check("manager")
        for old, new in ((LAUNCH, LAUNCH.replace("133", "303")), (LAUNCH, LAUNCH.replace("133", "1")),
                         (GET_POWER, GET_POWER.replace("pid=133", "pid=134")),
                         (SET_POWER, SET_POWER.replace("on=1", "on=0")),
                         (AVAILABLE, AVAILABLE.replace("manager=133", "manager=134")),
                         (GET_RESULT, GET_RESULT.replace("pid=133", "pid=134")),
                         (GET_RESULT, GET_RESULT.replace("rc=0", "rc=5")),
                         (GET_RESULT, GET_RESULT.replace("len=2280", "len=8")),
                         (GET_RESULT, GET_RESULT.replace("51.100000", "51.200000")),
                         (GET_RESULT, GET_RESULT + GET_RESULT)):
            with self.subTest(replacement=new):
                self.capture(MANAGER.replace(old, new))
                self.check("manager")
        for extra in ("exec: pid 134 airportd", "exec: pid 133 airportd", "exit: pid 133 airportd status 0"):
            with self.subTest(extra=extra):
                self.capture(MANAGER + f"[   70.000000]: {extra}\n")
                self.check("manager")
                self.check("peer", ok=True)

    def test_no_cached_empty_reordered_or_reused_transaction(self):
        for old, new in ((LIVE, ""), (MULTIPLE, ""), (FIRST_SCAN, ""), (SECOND_SCAN, ""), (SECOND_LIST, ""),
                         (LIVE, LIVE.replace("pid=133", "pid=134")),
                         (MULTIPLE, MULTIPLE.replace("cached=0", "cached=1")),
                         (MULTIPLE, MULTIPLE.replace("rc=0", "rc=22")), ("scan=3 post=0", "scan=3 post=5"),
                         ("scan=4 post=0 cache=0", "scan=4 post=0 cache=1"), ("scan=4", "scan=3"),
                         ("scan=4", "scan=8"), ("64.000000", "60.000000"), ("64.100000", "64.000000"),
                         (SECOND_SCAN, "fragment[q8b-wlan] scan=4 post=0 cache=0\n"),
                         (SECOND_LIST, SECOND_LIST.replace("manager=133", "manager=134")),
                         ("lists=2", "lists=1"), ("lists=3", "lists=4"), ("delivered=6", "delivered=2"),
                         ("delivered=11", "delivered=6"), ("delivered=11", "delivered=5"),
                         ("delivered=11", "delivered=135"), ("delivered=11", "delivered=4294967296")):
            with self.subTest(old=old, new=new):
                self.assertEqual(MANAGER.count(old), 1)
                self.capture(MANAGER.replace(old, new))
                self.check("manager")

    def test_requires_native_mode_and_one_committed_boot(self):
        self.capture(MANAGER.removesuffix(SECOND_LIST), tail=SECOND_LIST)
        self.check("manager")
        self.capture(MANAGER, tag=replay.OTHER.encode())
        self.check("manager")
        self.capture(MANAGER, resyncs=1)
        self.check("manager")
        self.capture(MANAGER)
        (self.path / "radio-stop.log").unlink()
        self.check("manager")
        replay.recovery(self.path)
        replay.window(self.path, replay.messages(online=False, extra=MANAGER), online=False)
        self.assertIn("WLAN_PROBE=1", self.check("manager"))
        self.check("peer", ok=True)


class WifiCycleTests(WifiTestCase):
    def setUp(self):
        super().setUp()
        self.wifi = bytearray(PAYLOAD)
        self.request = Mock(return_value=self.wifi)
        self.session = Mock(return_value=nullcontext(()))
        self.monitor = Mock()
        self.pool = Mock()
        self.shutdown = Mock()
        self.run_board = CYCLE["run_board"]
        self.enterContext(patch.dict(
            self.run_board.__globals__, os=SimpleNamespace(getenv={}.get), wifi_request=self.request,
            CONSOLE={"session": self.session, "monitor": self.monitor},
            DEVICE={"BenchShutdown": self.shutdown, "execute": Mock()},
            ThreadPoolExecutor=Mock(return_value=nullcontext(self.pool))))

    def test_cycle_uses_radio_only_and_wipes_unsent_input(self):
        self.run_board(TRIAL, Mock(), None, None)
        self.session.assert_called_once_with(TRIAL, None, False)
        self.assertIs(self.monitor.call_args.kwargs["wifi"], self.wifi)
        self.assert_wiped()

    def test_no_wifi_keeps_the_existing_serial_network_call(self):
        trial = dict(tag=TAG, uart_ethernet=True)
        self.request.return_value = None
        self.run_board(trial, Mock(), None, None)
        self.session.assert_called_once_with(trial, None, True)
        self.assertNotIn("wifi", self.monitor.call_args.kwargs)

    def test_interrupted_monitor_wipes_before_waiting_for_worker(self):
        self.monitor.side_effect = KeyboardInterrupt
        worker = self.pool.submit.return_value
        worker.result.side_effect = self.assert_wiped
        self.run_board(TRIAL, Mock(), None, None)
        worker.result.assert_called_once()

    def assert_cleanup_on_failure(self, operation):
        operation.side_effect = OSError("synthetic failure")
        with self.assertRaises(OSError):
            self.run_board(TRIAL, Mock(), None, None)
        operation.assert_called_once()
        if self.request.called:
            self.assert_wiped()

    def test_shutdown_setup_failure(self):
        self.assert_cleanup_on_failure(self.shutdown)

    def test_submit_failure(self):
        self.assert_cleanup_on_failure(self.pool.submit)

    def test_monitor_failure(self):
        self.assert_cleanup_on_failure(self.monitor)


if __name__ == "__main__":
    unittest.main()
