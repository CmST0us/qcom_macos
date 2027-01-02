"""Replay OS-2 CLI sessions with a fake clock, UART and stdin. No port is opened."""
from contextlib import nullcontext, redirect_stderr, redirect_stdout
import io
from itertools import product
import os
from pathlib import Path
import runpy
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib


ROOT = Path(__file__).resolve().parents[2]
CLI = runpy.run_path(str(ROOT / "scripts/40-deploy/resident-uart-console.py"))
TAG = "q8b-0000abcd"
OTHER = "q8b-0000abce"
RECEIPT = "QBH1 attempt=0x123456780000abcd ready=20 rounds=21 observed=15 data=2 hdr=0 uptime=42"
FRESH = RECEIPT.replace("data=2 hdr=0", "data=3 hdr=1")
POLICY = ("[q8b-policy] up=31 utc=1798750100 local=5305 auth=5305 wait=-1 failed=10 "
          "last=1798740000 limit=-1 denied=0 aks=0 delay=0")
AKS = "[q8b-aks] seq=1 up=0 pid=0 op=1 scope=0 result=0 before=0 after=0 delay=0"
LAN_LIVE = "[q8b-lan] live=poll mask=3 p0=0/0/0 p1=0/0/0"
LAN_STOP = "[q8b-lan] stop=1 ready=3 idle=3 master=0"
LAN_SERVICE = "[q8b-lan] port=1 service=missing up=0 running=0 result=0"
LAN_ONLINE = ("[q8b-lan] port=1 stage=online iface=1 link=1 dhcp=1 ipv4=1 bound=1 dns=1 "
              "http=200 content=1 tx=106 rx=107 timeout=0 online=1 probes=2 errors=0")
RADIO = ("[q8b-radio] stage=7 rc=0 scans=157 fail=0 bss=23 beacon=300 events=42 joins=1 state=5 "
         "result=0 ch=36 link=1 port=1 ptk=1 eapol=1/1/1/1 tx=12 rx=15 freed=10 bad=0 mcu=0")
WLAN = ("[q8b-wlan] kernel=48 ioctl=2 scan_req=4 scan_ok=3 scan_done=157 get11=26 rows=23 end=2 "
        "joins=1 op=20 len=656 rc=0 link=1 port=1 assoc=1/656/0 auth=1/8/6 event=1/0")
WIFI_CLIENT = "[q8b-wifi-client] open=3 clients=2 methods=48 rows=23 end=2 errors=1"
CW = "[q8b-net] cw=1 enum_ok=1 interfaces=2 matches=1 power=1 channels_ok=1 channels=38 cache_ok=1 cached=23"
SCAN = "[q8b-net] scan=1 rc=0 count=23"
SERVICE = "[q8b-net] service=1 active=1 sc_ok=1 ieee=2 enabled=1"
NET_DNS = "[q8b-net] stage=dns dhcp=1 ipv4=1 dns=0 timeout=1 online=0"
NET_ONLINE = "[q8b-net] stage=online dhcp=1 ipv4=1 dns=1 http=200 content=1 tx=106 rx=374 online=1"


def row(body, tag=TAG):
    return f"Q8B {tag} {body}\r\n".encode()


def live(seq=0, tag=TAG):
    return row(f"LIVE {seq} [q8b-ui] ws=106 login=109 usb=10 frame=41 free=6334", tag)


def policy(up, local, auth):
    return row(POLICY.replace("up=31", f"up={up}").replace("local=5305 auth=5305", f"local={local} auth={auth}"))


def pam(up, account, scanned=1):
    return row(f"[q8b-login] up={up} status=0 scanned={scanned} kinds=200 od=0 pam=0 account={account}")


def frame(seq, width=320, *, corrupt=False, payload=None):
    height = width * 9 // 16
    if payload is None:
        payload = zlib.compress(bytes(width * height * 2))
    crc = zlib.crc32(payload) ^ int(corrupt)
    return row(f"FRAME {seq} 47 {width} {height} {len(payload)} {crc:08x}") + payload + b"\r\n"


class ResidentUartConsoleTests(unittest.TestCase):
    def replay(self, *events, short_write=False):
        # Bytes arrive on the wire, strings on stdin. A tuple makes both ready together.
        port = object()
        stdin = SimpleNamespace(isatty=lambda: False)
        events = iter(events)
        transcript = io.StringIO()
        self.packets = []
        self.write_steps = []
        self.images = []
        clock = 0
        step = 0

        def ready(readers, *_):
            nonlocal clock, step
            step += 1
            for path in output.glob("*/preview.png"):
                png = path.read_bytes()
                self.assertTrue(png.startswith(b"\x89PNG"))
                self.images.append(struct.unpack_from(">II", png, 16))
            event = next(events, b"")
            result = []
            for part in event if isinstance(event, tuple) else (event,):
                if isinstance(part, bytes):
                    wire.read = lambda fd, size, chunk=part: chunk
                    result.append(port)
                elif isinstance(part, str):
                    stdin.buffer = io.BytesIO(part.encode())
                    result.append(stdin)
                else:
                    clock += part
            self.assertTrue(set(map(id, result)) <= set(map(id, readers)))
            return result, [], []

        def send(fd, data):
            self.assertIs(fd, port)
            magic, suffix, seq, payload, crc = struct.unpack("<4s8sI8sI", data)
            self.assertEqual((magic, suffix, crc), (b"Q8I1", TAG[4:].encode(), zlib.crc32(data[:24])))
            self.packets.append((seq, payload))
            self.write_steps.append(step)
            return 9 if short_write else len(data)

        wire = SimpleNamespace(write=send, path=os.path)
        self.interactive = False

        def quiet_input(stream):
            self.assertIs(stream, stdin)
            self.assertFalse(self.interactive)
            self.interactive = True
            return nullcontext()

        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "capture"
            with (
                patch.dict(CLI["TRIAL_UART"], serial_port=lambda path: nullcontext(port), quiet_input=quiet_input),
                patch.dict(CLI["main"].__globals__, os=wire, select=SimpleNamespace(select=ready),
                           sys=SimpleNamespace(stdin=stdin, stderr=transcript),
                           time=SimpleNamespace(monotonic=lambda: clock)),
                redirect_stdout(transcript), redirect_stderr(transcript),
            ):
                self.rc = CLI["main"](["--port", "offline", "--output", str(output)])
            self.text = transcript.getvalue()
            self.assertEqual([p.name for p in output.iterdir()], ["boot.log"])
            self.log = (output / "boot.log").read_text()

    def test_passive_health_once_and_no_input(self):
        for receipt in (RECEIPT, FRESH):
            health = f"Q8B {receipt}".encode()
            self.replay(b"UEFI Ver private\r\n", "restart\n", health + b" private\n", health[:15],
                        health[15:] + b"\r\n" + health + b"\n" + live(), "key a\n")
            self.assertEqual(self.text, health.decode() + "\n")
            self.assertEqual(self.log, self.text)
            self.assertEqual(self.rc, 0)
            self.assertFalse(self.packets)
            self.assertFalse(self.interactive)

    def test_typec_receipts_are_independent_of_network_and_wifi(self):
        status = ("[q8b-typec] port=0 glink=1 known=1 connected=1 cc=2 role=1 source=0 power=3 rdo=330011 "
                  "data=1 pin=4 lanes=2 hpd=1 phy=0 dma=0 cb=56 fsr=0 usb=0 hs=3 ss=5 irq=20 src=7 "
                  "dp=0 video=1 events=3")
        second = status.replace("port=0", "port=1").replace("dp=0 video=1", "dp=-5 video=0")
        second += " dev=3 hubs=2 ifs=3 ms=1 media=1 vbus_mv=5000 avg_ma=900 peak_ma=1500"
        self.replay(f"Q8B {status} extra\nQ8B {status}\nQ8B {second}\nQ8B {RECEIPT}\n".encode())
        self.assertEqual(self.log.splitlines(), ["Q8B " + status, "Q8B " + second, "Q8B " + RECEIPT])
        self.assertFalse(self.packets)
        self.replay(live(), row(second), row(status.replace("port=0", "port=2")), "quit\n")
        self.assertIn(second, self.log)
        self.assertNotIn("port=2", self.log)

    def test_health_rejects_malformed_or_inconsistent_fields(self):
        for old, new in (("abcd", "ABCD"), ("123456780000abcd", "0000000000000000"),
                         ("observed=15", "observed=13"), ("hdr=0", "hdr=1"), ("data=2", "data=3"),
                         ("ready=20", "ready=0"), ("rounds=21", "rounds=19")):
            self.replay(f"Q8B {RECEIPT.replace(old, new)}\r\n".encode(), live(), "quit\n")
            self.assertNotIn("QBH1", self.log)
            self.assertIn("LIVE", self.log)

    def test_tagged_receipt_waits_for_live_and_does_not_end_interaction(self):
        for receipt in (RECEIPT, FRESH):
            self.replay(row(receipt), "restart\n", live(9), row(receipt), "key a\n",
                        row("ACK 10 OK"), "quit\n")
            self.assertEqual(self.log.count(receipt), 1)
            self.assertTrue(self.interactive)
            self.assertEqual(self.packets, [(10, bytes((1, 0, 4, 0, 0, 0, 0, 0)))])
            self.assertEqual(self.rc, 0)
        self.replay(live(), row(RECEIPT.replace("abcd", "abce")), "key a\n")
        self.assertFalse(self.packets)
        self.assertEqual(self.rc, 1)
        self.replay(live(), row(RECEIPT), row(RECEIPT.replace("12345678", "22345678")), "key a\n")
        self.assertIn("tag-changed", self.text)
        self.assertFalse(self.packets)

    def test_attach_mid_boot_and_hid(self):
        self.replay(b"partial\r\n" + live(37)[:12], live(37)[12:], "ke", "y tab\n",
                    live(37) + row("ACK 37 OK"), "key b\n", row("ACK 38 OK"),
                    row("ACK 39 OK"), "move 1919 1079\n", row("ACK 40 OK"),
                    "click 0 0\n", row("ACK 41 ERR"), "shift a\n", row("ACK 42 OK"),
                    "right-click 1919 0\n", row("ACK 43 OK"), "quit\n")
        self.assertEqual(self.packets, [
            (38, bytes((1, 0, 43, 0, 0, 0, 0, 0))),
            (39, bytes((1, 0, 5, 0, 0, 0, 0, 0))),
            (40, bytes((2, 0, 255, 127, 255, 127, 0, 0))),
            (41, bytes((2, 1, 0, 0, 0, 0, 0, 0))),
            (42, bytes((1, 2, 4, 0, 0, 0, 0, 0))),
            (43, bytes((2, 2, 255, 127, 0, 0, 0, 0))),
        ])
        self.assertNotIn("ACK 37", self.log)
        self.assertEqual(self.rc, 0)

    def test_keyboard_burst_waits_for_each_ack_and_keeps_fifo_order(self):
        self.replay(live(7), "key A\nshift B\nkey 1\n", "key tab\n",
                    live(8) + row("ACK 7 OK") + row("ACK 9 OK"),
                    row("ACK 8 OK") + row("ACK 9 OK"), row("ACK 8 OK"),
                    (row("ACK 9 OK"), "key enter\n"), row("ACK 10 OK"),
                    row("ACK 11 OK"), row("ACK 12 OK"), "quit\n")
        # Even a future ACK in the same read cannot acknowledge an unsent key.
        self.assertEqual(self.write_steps, [2, 5, 7, 8, 9])
        self.assertEqual([(seq, *data[:3]) for seq, data in self.packets], [
            (8, 1, 0, 4), (9, 1, 2, 5), (10, 1, 0, 30), (11, 1, 0, 43), (12, 1, 0, 40),
        ])
        for text in ("key A", "key a", "shift B", "shift b", "key 1", "key tab", "key enter"):
            self.assertNotIn(text, self.text + self.log)
        self.assertEqual(self.rc, 0)

    def test_keyboard_abort_discards_tail_and_partial_line_without_retry(self):
        for events in ((row("ACK 1 ERR"),), (CLI["TIMEOUT"] + 1, row("ACK 1 OK"), live(1))):
            with self.subTest(events=events):
                self.replay(live(), "key a\nshift b\nkey ", *events, "c\n", row("ACK 1 OK"),
                            "key d\n", row("ACK 2 OK"), "quit\n")
                self.assertEqual([(seq, data[2]) for seq, data in self.packets], [(1, 4), (2, 7)])

    def test_keyboard_requires_fresh_live_even_with_acks(self):
        self.replay(row(RECEIPT), "key z\nkey y\n", (live(), "key x\nkey w\n"),
                    "key a\nkey b\nkey c\n", CLI["TIMEOUT"] - 1, row("ACK 1 OK"),
                    2, row("ACK 2 OK"), "shift e\n", live(2), "key d\n", row("ACK 3 OK"), "quit\n")
        self.assertEqual([(seq, data[2]) for seq, data in self.packets], [(1, 4), (2, 5), (3, 7)])

    def test_keyboard_cannot_cross_focus_commands_in_either_direction(self):
        for command in ("small", "frame", "detail 640 720", "move 1 2", "click 3 4", "right-click 3 4", "restart"):
            with self.subTest(command=command):
                self.replay(live(), "key a\nkey b\n", command + "\nshift c\n", row("ACK 1 OK"), "quit\n")
                self.assertEqual([(seq, data[2]) for seq, data in self.packets], [(1, 4)])
                self.replay(live(), command + "\nkey b\n", "shift c\nkey ", row("ACK 1 OK"), "d\n", "quit\n")
                self.assertEqual(len(self.packets), 1)
                self.assertNotEqual(self.packets[0][1][0], 1)
        self.replay(live(), "key a\nkey b\n", (row("ACK 1 OK"), "click 0 0\n"), row("ACK 2 OK"), "quit\n")
        self.assertEqual([data[0] for _, data in self.packets], [1, 2])
        self.replay(live(), "restart\n", row("ACK 1 OK"), "key ", row("RESTART ERR"),
                    "b\n", "key d\n", row("ACK 2 OK"), "quit\n")
        self.assertEqual([(seq, data[0], data[2]) for seq, data in self.packets], [(1, 6, 0), (2, 1, 7)])

    def test_keyboard_checks_entire_ready_batch_before_sending_next(self):
        for marker in (live(1, OTHER), live(2), b"Exit EBS\n", row("USB point=16"), row("GPU point=55"),
                       row("[q8b-dpu] stop=1"), row("LIVE 1 [q8b-ui] ws=1 frame=2 restart=1"), frame(0)):
            with self.subTest(marker=marker[:40]):
                self.replay(live(), "key a\nshift b\n", row("ACK 1 OK") + marker, "quit\n")
                self.assertEqual(len(self.packets), 1)
        for end in ("quit\n", ""):
            self.replay(live(), "key a\nshift b\n", (row("ACK 1 OK"), end), live(1))
            self.assertEqual(len(self.packets), 1)

    def test_keyboard_overflow_and_invalid_key_cancel_waiting_keys(self):
        for interruption in ("key b\n" * CLI["MAX_KEYS"], "shift invalid_input\n"):
            self.replay(live(), "key a\nkey b\n" + interruption + "key c\n",
                        row("ACK 1 OK"), "key d\n", row("ACK 2 OK"), "quit\n")
            self.assertEqual([(seq, data[2]) for seq, data in self.packets], [(1, 4), (2, 7)])
            self.assertNotIn("invalid_input", self.text + self.log)

    def test_keyboard_limit_includes_inflight_key_and_preserves_quit(self):
        limit = CLI["MAX_KEYS"]
        sequences = list(range(1, limit + 1))
        self.replay(live(), "key a\n" * limit, *(row(f"ACK {seq} OK") for seq in sequences), "quit\n")
        self.assertEqual([seq for seq, _ in self.packets], sequences)
        self.replay(live(), "key a\n" * (limit + 1) + "quit\n", row("ACK 1 OK"), "key b\n")
        self.assertEqual(self.rc, 0)
        self.assertEqual(len(self.packets), 1)

    def test_preview_needs_matching_tag_sequence_size_crc_and_ack(self):
        for width, command in ((320, "small"), (640, "frame")):
            image = frame(6, width)
            self.replay(live(5), command + "\n", image[:18], image[18:-6], image[-6:],
                        row("ACK 5 OK"), row("ACK 6 OK"), "quit\n")
            self.assertEqual(self.images, [(width, width * 9 // 16)])
        for image in (frame(1, 640), frame(1, corrupt=True), frame(1, payload=b"bad"),
                      frame(0, payload=b"\n" + live(5, OTHER)), frame(1).replace(TAG.encode(), OTHER.encode())):
            self.replay(live(), "small\n", image, row("ACK 1 OK"), "quit\n")
            self.assertFalse(self.images)
        self.replay(live(), "small\n", frame(1), row("ACK 1 ERR"), "quit\n")
        self.assertFalse(self.images)

    def test_restart_waits_for_terminal_and_records_stop_only_for_this_tag(self):
        self.replay(live(24), "restart\n", "click 1 2\n", row("ACK 25 OK"), live(25), "restart\n",
                    row("USB point=19"), row("[q8b-gpu] mode=4 stage=55 stop=0/0/0/0 drained=84/84 errors=0"),
                    row("[q8b-dpu] mode=3 rc=0 stop=1 base=c6200000 pin=44/44"),
                    row("GPU point=55") + live(0, OTHER), "key tab\n")
        self.assertEqual(self.packets, [(25, bytes((6, 1, 0, 0, 0, 0, 0, 0)))])
        for marker in ("USB point=19", "stage=55 stop=0/0/0/0", "stop=1 base=c6200000", "GPU point=55"):
            self.assertIn(marker, self.log)
        self.assertNotIn(OTHER, self.log)
        self.assertEqual(self.rc, 0)
        self.replay(live(), "restart\n", row("ACK 1 OK"), row("GPU point=59"))
        self.assertEqual(self.rc, 1)

    def test_restart_scheduling_failure_after_ack_reopens_same_session(self):
        self.replay(live(10), "restart\n", row("ACK 11 OK"), "key a\n",
                    row("RESTART ERR")[:18], row("RESTART ERR")[18:], "key tab\n",
                    row("ACK 12 OK"), "restart\n", row("ACK 13 ERR"), "key enter\n", "quit\n")
        self.assertIn(f"Q8B {TAG} RESTART ERR", self.log)
        self.assertEqual([(seq, data[0]) for seq, data in self.packets], [(11, 6), (12, 1), (13, 6), (14, 1)])
        self.assertEqual(self.rc, 0)
        self.replay(live(), "restart\n", row("ACK 1 OK"), row("RESTART ERR", OTHER), "key a\n")
        self.assertEqual(len(self.packets), 1)
        self.assertNotIn("RESTART ERR", self.log)

    def test_stop_before_input_in_same_burst_or_after_restart(self):
        for marker in (live(0, OTHER), row("ACK 2 OK", OTHER), b"Exit EBS\n", b"UEFI Ver 2.7\n",
                       b"[Q8BStart] Checking boot flags...\n", row("GPU point=55")):
            self.replay(live(), "key ", ("a\n", marker + live(0, OTHER)), "restart\n")
            self.assertFalse(self.packets)
            self.assertNotIn(OTHER, self.log)
            self.assertEqual(self.rc, 0)

    def test_private_text_and_files_never_copied(self):
        self.replay(b"DARWINBOOT: private_argument\n", "key z\n", live(),
                    row("NET 6 private_payload"), row("ACK 1 OK private_text"),
                    row("LIVE 8 [q8b-ui] ws=7 frame=7 private_text=91234"),
                    "move private_input 4\n", "click 1329 700\n", row("ACK 9 OK"), "quit\n")
        self.assertEqual(len(self.packets), 1)
        for token in ("private", "91234", "key z", "click 1329 700", "1329"):
            self.assertNotIn(token, self.text + self.log)

    def test_audio_telemetry_limits_fields_to_device_counters(self):
        report = ("[q8b-audio] step=9 rc=0 hal=1/2/12/2000/2400/0 adsp=14/0/6/7/28/51/1 "
                  "graph=8/0/0/12/11 pcm=15/14/0 vtio=15/13/0/30/-1 "
                  "dp=10000000/0/1/0 clk=7f/1/540/4 rb=1/1/1/0/80004120/1/1/5")
        current = report.replace("adsp=", "client=12 adsp=") + " port=1 played=0/119/210"
        self.replay(live(), row(report), row(current), row(current.replace("12 adsp=", "123 adsp=")),
                    row(report + " private"), row(report.replace("clk=", "key=")),
                    row(report, OTHER), "quit\n")
        self.assertEqual(self.log.count("[q8b-audio]"), 2)
        self.assertIn(current, self.log)
        self.assertIn(report, self.log)
        self.assertNotIn("private", self.log)

    def test_storage_failure_remains_visible_after_the_log_stops(self):
        failure = ("[q8b-nvme] command status q=1 cid=92 op=0x1 nsid=1 "
                   "cdw10=0x123456 cdw11=0 cdw12=0x40000007 sq=0x1000b cqe=0x42005c csts=0x1")
        health = "logstate=3 rounds=161 logerr=3 rooterr=2 dataerr=6 wrmib=5113"
        self.replay(live(), row("LIVE 0 [q8b-ui] ws=27 frame=33 " + health), row(failure),
                    row(failure + " private"), row(failure.replace("q=1", "q=2")), "quit\n")
        self.assertIn(health, self.log)
        self.assertEqual(self.log.count("[q8b-nvme]"), 1)
        self.assertEqual(self.log.count("[q8b-nvme-invalid]"), 2)
        self.assertNotIn("private", self.log)
        self.assertIn(failure, self.log)

    def test_write_count_carries_its_own_clock_bounds(self):
        sample = "wbegin=12345678901 wend=12345678902 wpages=18446744073709551615"
        line = "LIVE 0 [q8b-ui] ws=27 frame=33 " + sample
        self.replay(live(), row(line), row(line.replace("51615", "51616")), "quit\n")
        self.assertEqual(self.log.count("wpages="), 1)
        self.assertIn(sample, self.log)

    def test_nvme_observations_are_bounded_and_scoped_to_one_boot(self):
        health = ("[q8b-nvme-health] seq=71 up=192 k=347 peak=352 sensor=0/0/0 warning=0 limits=353/358"
                  " range=273/358 hctm=338/343 ps=0 apst=-1 mins=553/7 events=38/90 secs=110/424"
                  " unsafe=91 media=0 errors=21 read=1200 written=4670 maxus=512/1234")
        link = ("[q8b-nvme-link] fault=1 checks=80ff csts=ffffffff ltssm=111 irq=2 debug=1/2"
                " parf=0/0/0/0 aer=0/0/0/0 rc=1/2/3/4 up=5/6/7/8 down=0/0/0/0 ep=0/0/0/0 bar=40000004/0")
        error = ("[q8b-nvme] controller q=1 cid=1898 op=0x1 nsid=1 cdw10=0x2dd2cc0 cdw11=0"
                 " cdw12=0x40000007 sq=0 cqe=0x75a csts=0xffffffff phase=wait up=420 us=501")
        paced = health + " ps3=3900/11000 idle=25 pauses=16"
        self.replay(live(), row(health), row(paced), row(link), row(error), row(error.replace("wait", "late")),
                    row(paced + " private"), row(paced.replace("idle=25", "idle=0/1")),
                    row(health.replace("ps=0", "ps=32")), row(link + " private"),
                    row(link.replace("down=0", "down=g")), row(health, OTHER), "quit\n")
        expected = (live() + row(health) + row(paced) + row(link) + row(error)
                    + row("[q8b-nvme-invalid]") * 6)
        self.assertEqual(self.log, expected.decode().replace("\r\n", "\n"))

    def test_login_summary_accepts_only_consistent_numeric_fields(self):
        body = "[q8b-login] up=75 status=0 scanned=4 kinds=c0 od=0 pam=9 account=0"
        self.replay(live(), row(body), row(body + " text=private"), row(body.replace("kinds=c0", "kinds=40")),
                    row(body.replace("up=75", "up=1441")), row(body.replace("scanned=4", "scanned=1")),
                    row(body.replace("status=0", "status=1")), row(body.replace("c0", "400000000")), "quit\n")
        self.assertEqual(self.log, (live() + row(body)).decode().replace("\r\n", "\n"))

    def test_detail_preview_requires_crc_and_ack(self):
        self.replay(live(), "detail 640 720\n", frame(1, width=640), row("ACK 1 OK"), "quit\n")
        self.assertEqual(self.images, [(640, 360)])
        self.assertEqual(self.packets, [(1, struct.pack("<BBHHxx", 3, 1, 640, 720))])

    def test_account_lock_cancels_the_remaining_keys_once(self):
        locked = row("[q8b-login] up=186 status=0 scanned=1 kinds=200 od=0 pam=0 account=1025")
        self.replay(live(), "key a\nkey enter\n", row("ACK 1 OK") + locked, locked, "quit\n")
        self.assertEqual(len(self.packets), 1)
        self.assertEqual(self.text.count("账户已锁定"), 1)
        self.assertNotIn("key a", self.text + self.log)

    def test_policy_requires_a_verified_current_tag(self):
        self.replay(row(POLICY), row(POLICY, OTHER), row(RECEIPT), row(POLICY), row(POLICY, OTHER))
        self.assertEqual(self.log, (row(RECEIPT) + row(POLICY)).decode().replace("\r\n", "\n"))
        self.assertEqual(self.text.count("账户已锁定"), 1)
        self.assertNotIn(OTHER, self.text)
        self.assertIn("tag-changed", self.text)
        self.assertFalse(self.packets)

    def test_policy_allows_boundaries_and_missing_values_without_inferring_lock(self):
        low = ("[q8b-policy] up=1 utc=0 local=-4 auth=-4 wait=-1 failed=-1 last=0 "
               "limit=-1 denied=-1 aks=-1 delay=-1")
        high = ("[q8b-policy] up=1440 utc=4102444799 local=10003 auth=10003 wait=4294967295 "
                "failed=65535 last=4102444799 limit=65535 denied=65535 aks=65535 delay=4294967295")
        allowed = POLICY.replace("5305", "0").replace("failed=10", "failed=5305")
        other = POLICY.replace("local=5305 auth=5305", "local=1024 auth=1025")
        wire = row(low) + row(high) + row(allowed) + row(other)
        self.replay(live(), wire[:41], wire[41:], "quit\n")
        self.assertEqual(self.log, (live() + wire).decode().replace("\r\n", "\n"))
        self.assertNotIn("锁定", self.text)
        self.assertFalse(self.packets)

    def test_policy_rejects_malformed_or_out_of_range_samples_in_full(self):
        invalid = [
            POLICY + " ", POLICY + " extra=0", POLICY + " delay=0", POLICY.removesuffix(" delay=0"),
            POLICY.replace("local=5305 auth=5305", "auth=5305 local=5305"),
            POLICY.replace(" auth=", " local="), POLICY.replace(" utc=", "  utc="),
            POLICY.replace(" utc=", "\tutc="), POLICY.replace("aks=0", "aks=０"),
        ]
        for field, values in (
            ("up=31", ("0", "1441", "031", "+31", "3.1")),
            ("utc=1798750100", ("-1", "4102444800")),
            ("local=5305", ("-5", "10004", "-0", "-01")),
            ("auth=5305", ("-5", "10004", "05305")),
            ("wait=-1", ("-2", "4294967296")),
            ("failed=10", ("-2", "65536")),
            ("last=1798740000", ("-1", "4102444800")),
            ("limit=-1", ("-2", "65536")),
            ("denied=0", ("-2", "65536", "00")),
            ("aks=0", ("-2", "65536")),
            ("delay=0", ("-2", "4294967296", "9" * 100)),
        ):
            name = field.split("=")[0]
            invalid.extend(POLICY.replace(field, f"{name}={value}") for value in values)
        self.replay(live(), *(row(body) for body in invalid), "quit\n")
        self.assertEqual(self.log, live().decode().replace("\r\n", "\n"))
        self.assertNotIn("[q8b-policy]", self.text)
        self.assertNotIn("锁定", self.text)
        self.assertFalse(self.packets)

    def test_policy_lock_clears_unsent_input_and_preserves_inflight_ack(self):
        for local, auth, reason in (
            (5304, 0, "账户暂时锁定"), (-1, 5304, "账户暂时锁定"),
            (5305, 5304, "账户已锁定"), (5304, 5305, "账户已锁定"),
            (5305, 0, "账户已锁定"), (0, 5305, "账户已锁定"),
        ):
            body = POLICY.replace("local=5305 auth=5305", f"local={local} auth={auth}")
            with self.subTest(local=local, auth=auth), redirect_stdout(io.StringIO()) as output:
                console = CLI["Console"](None, io.BytesIO(), None)
                console.receive(live())
                console.pending = 1
                console.keys.extend((object(), object()))
                console.partial.append(0)
                console.receive(row(body))
                self.assertFalse(console.keys)
                self.assertFalse(console.partial)
                self.assertEqual(console.pending, 1)
                console.receive(row("ACK 1 OK") + row(body))
                self.assertIsNone(console.pending)
                self.assertEqual(output.getvalue().count(reason), 1)
                self.assertEqual(output.getvalue().count("已停止待发按键"), 1)

    def test_policy_and_pam_share_alerts_and_allow_diagnostics_and_restart(self):
        pam = "[q8b-login] up=186 status=0 scanned=1 kinds=200 od=0 pam=0 account=1025"
        self.replay(live(), row(POLICY.replace("5305", "5304")), row(pam.replace("1025", "1024")),
                    row(pam), row(POLICY), row(POLICY.replace("up=31", "up=46")),
                    "help\n", "restart\n", row("ACK 1 OK"), row("GPU point=55"))
        self.assertEqual(self.text.count("账户暂时锁定"), 1)
        self.assertEqual(self.text.count("账户已锁定"), 1)
        self.assertIn(CLI["HELP"], self.text)
        self.assertEqual(self.packets, [(1, bytes((6, 1, 0, 0, 0, 0, 0, 0)))])
        self.assertEqual(self.rc, 0)

    def test_older_pam_summary_cannot_rearm_a_policy_lock_alert(self):
        temporary = row("[q8b-login] up=31 status=0 scanned=1 kinds=200 od=0 pam=0 account=1024")
        samples = (temporary + row(POLICY)) * 4
        self.replay(live(), samples, "quit\n")
        self.assertEqual(self.log, (live() + samples).decode().replace("\r\n", "\n"))
        self.assertEqual(self.text.count("账户暂时锁定"), 1)
        self.assertEqual(self.text.count("账户已锁定"), 1)
        self.assertFalse(self.packets)

    def test_policy_relock_clears_new_queue_and_partial_input_but_keeps_ack(self):
        for code in (5304, 5305):
            with self.subTest(code=code):
                self.replay(live(), row(POLICY), pam(32, 1025), policy(46, 0, 0),
                            "key a\nkey b\n", pam(32, 1025) + pam(61, 1025, 8) + row(POLICY),
                            row("ACK 1 OK"), row("ACK 2 OK"), "key c\nkey d\nkey ",
                            policy(76, code, code), row("ACK 3 OK"), "e\n", "key tab\n", row("ACK 4 OK"), "quit\n")
                self.assertEqual(self.text.count("已停止待发按键"), 2)
                self.assertEqual(self.text.count("账户暂时锁定"), int(code == 5304))
                self.assertEqual([(seq, data[2]) for seq, data in self.packets], [(1, 4), (2, 5), (3, 6), (4, 43)])
                self.assertIn("ACK 3 OK", self.log)

    def test_only_newer_explicit_policy_rearms_lock_alerts(self):
        self.replay(live(), pam(45, 1025), policy(31, 0, 0), policy(45, 0, 0), policy(46, 0, -1),
                    policy(61, -4, 0), policy(76, 5305, 5305), policy(76, 0, 0), policy(91, 5305, 5305),
                    "quit\n")
        self.assertEqual(self.text.count("账户已锁定"), 1)
        self.replay(live(), policy(46, 0, 0), pam(31, 1024), pam(46, 1024), pam(61, 1024),
                    pam(76, 1025), "quit\n")
        self.assertNotIn("账户暂时锁定", self.text)
        self.assertEqual(self.text.count("账户已锁定"), 1)
        self.assertEqual(self.log.count("[q8b-login]"), 4)

    def test_unknown_policy_keeps_pam_fallback_and_rescans_do_not_redate_a_lock(self):
        self.replay(live(), policy(31, -1, 0), pam(31, 1024), pam(90, 1024, 8),
                    policy(61, 0, 0), pam(75, 1025), policy(105, 5304, 0), "quit\n")
        self.assertEqual(self.text.count("账户暂时锁定"), 2)
        self.assertNotIn("账户已锁定", self.text)

    def test_timestamped_pam_lock_distinguishes_a_new_event_from_a_rescan(self):
        def event(up, at):
            return pam(up, 1025).replace(b"account=", f"account_at={at} account=".encode())

        self.replay(live(), event(45, 40), policy(50, 0, 0), event(60, 40), event(75, 70),
                    event(90, 100), event(91, "070"), "quit\n")
        self.assertEqual(self.text.count("账户已锁定"), 2)
        self.assertEqual(self.log.count("[q8b-login]"), 3)

    def test_aks_boundaries_and_fragmented_rows_require_current_tag(self):
        high = row("[q8b-aks] seq=4294967295 up=4294967295 pid=2147483647 op=10 scope=4 result=6 "
                   "before=4294967295 after=4294967295 delay=4294967295")
        self.replay(row(AKS), row(AKS, OTHER), row(RECEIPT), row(AKS), live(5),
                    high[:41], high[41:-1], high[-1:] + row(AKS, OTHER))
        expected = row(RECEIPT) + row(AKS) + live(5) + high
        self.assertEqual(self.log, expected.decode().replace("\r\n", "\n"))
        self.assertNotIn(OTHER, self.text)
        self.assertIn("tag-changed", self.text)
        self.assertFalse(self.packets)

    def test_aks_records_all_operation_scope_and_result_codes_without_actions(self):
        codes = product(range(1, 11), range(5), range(8))
        samples = [
            row(f"[q8b-aks] seq={seq} up=31 pid=7 op={op} scope={scope} result={result} "
                "before=5304 after=5305 delay=1025")
            for seq, (op, scope, result) in enumerate(codes, 1)
        ]
        samples.append(row(AKS.replace("seq=1", f"seq={len(samples) + 1}") + " caller=2 role=5"))
        self.replay(live(), *samples, samples[0], samples[-2], "quit\n")
        self.assertEqual(self.log, (live() + b"".join(samples)).decode().replace("\r\n", "\n"))
        self.assertEqual(self.text.count("序号回退"), 1)
        self.assertNotIn("序号冲突", self.text)
        self.assertNotIn("锁定", self.text)
        self.assertFalse(self.packets)

    def test_aks_gaps_duplicates_and_conflicts_are_passive_and_anonymous(self):
        first = row(AKS.replace("seq=1", "seq=3"))
        later = row(AKS.replace("seq=1", "seq=6") + " caller=2 role=5")
        conflict = later.replace(b"role=5", b"role=4")
        invalid = row(AKS.replace("seq=1", "seq=9") + " extra=private")
        self.replay(live(), "key a\nkey b\n", first + first + invalid + later + first,
                    conflict + conflict + row("ACK 1 OK"), row("ACK 2 OK"), "quit\n")
        expected = live() + first + later + row("ACK 1 OK") + row("ACK 2 OK")
        self.assertEqual(self.log, expected.decode().replace("\r\n", "\n"))
        self.assertEqual(self.text.count("缺号"), 2)
        self.assertIn("缺号 1-2", self.text)
        self.assertIn("缺号 4-5", self.text)
        self.assertEqual(self.text.count("序号冲突 seq=6"), 1)
        self.assertNotIn("role=4", self.text)
        self.assertNotIn("private", self.text)
        self.assertNotIn("锁定", self.text)
        self.assertEqual([seq for seq, _ in self.packets], [1, 2])

    def test_aks_rejects_noncanonical_or_out_of_range_rows_in_full(self):
        invalid = [
            AKS + " ", AKS + " extra=1", AKS + " delay=0", AKS.removesuffix(" delay=0"),
            AKS.replace("up=0 pid=0", "pid=0 up=0"), AKS.replace(" pid=", " up="),
            AKS.replace(" op=", "  op="), AKS.replace(" scope=", "\tscope="),
            AKS.replace("result=0", "result=０"), AKS.replace("pid=0", "pid=1.0"),
            AKS.replace("seq=1", "seq=" + "9" * 100), AKS.replace("op=1", "op=0"),
            AKS.replace("seq=1", "seq=0"),
            AKS + " caller=1", AKS + " caller=3 role=1", AKS + " caller=1 role=6",
            AKS + " caller=0 role=2 name=unexpected",
        ]
        for field in AKS.split()[1:]:
            name, value = field.split("=")
            upper = {"pid": 2147483647, "op": 10, "scope": 4, "result": 7}.get(name, 4294967295)
            for bad in ("", "-1", "-0", "+" + value, "0" + value, str(upper + 1)):
                invalid.append(AKS.replace(field, f"{name}={bad}"))
        self.replay(live(), *(row(body) for body in invalid), "quit\n")
        self.assertEqual(self.log, live().decode().replace("\r\n", "\n"))
        self.assertNotIn("[q8b-aks]", self.text)
        self.assertFalse(self.packets)

    def test_aks_sequence_neither_acknowledges_input_nor_changes_lock_alerts(self):
        denied = row("[q8b-aks] seq=1 up=31 pid=7 op=7 scope=1 result=3 before=4 after=5 delay=60")
        with redirect_stdout(io.StringIO()) as output:
            console = CLI["Console"](None, io.BytesIO(), None)
            console.receive(live())
            console.sequence = console.pending = 1
            queued = (object(), object())
            console.keys.extend(queued)
            heartbeat = console.last_live
            console.receive(denied)
            self.assertEqual((console.sequence, console.pending, console.last_live), (1, 1, heartbeat))
            self.assertEqual(tuple(console.keys), queued)
            self.assertEqual(console.lock_level, 0)
            console.receive(row("ACK 1 OK") + row(POLICY) + denied + row(POLICY))
            self.assertIsNone(console.pending)
            self.assertFalse(console.keys)
            self.assertEqual(output.getvalue().count("账户已锁定"), 1)

    def test_bluetooth_receipt_before_health_and_during_interactive_boot(self):
        bt = "[q8b-bt] ready=1 open=1 hci=13 vendor=2 tx=40 rx=88 reset=1 version=1 fail=0"
        self.replay(f"Q8B {bt}\r\nQ8B {FRESH}\r\n".encode())
        self.assertIn(bt, self.log)
        self.assertFalse(self.interactive)
        self.replay(live(), row(bt), row(bt + " name=private"), row(bt.replace("hci=13", "hci=256")),
                    row(bt.replace("rx=88", "rx=18446744073709551616")), "quit\n")
        self.assertEqual(self.log.count("[q8b-bt]"), 1)
        self.assertNotIn("private", self.log)

    def test_wireless_driver_heartbeats_and_failures(self):
        idle = ("[q8b-radio] stage=0 rc=0 scans=0 fail=0 bss=0 beacon=0 events=0 joins=0 state=0 "
                "result=0 ch=0 link=0 port=0 ptk=0 eapol=0/0/0/0 tx=0 rx=0 freed=0 bad=0 mcu=0")
        reports = [idle.replace("stage=0 rc=0", f"stage={stage} rc={rc}") for stage, rc in
                   enumerate((0, 0, -4, -1, 0, -3, -2147483648))]
        reports.extend([
            idle.replace("stage=0", "stage=7").replace("fail=0", "fail=1").replace("mcu=0", "mcu=1"),
            idle.replace("stage=0", "stage=7").replace("result=0", "result=14"),
            RADIO.replace("state=5 result=0", "state=4 result=1").replace("port=1 ptk=1", "port=0 ptk=0"),
            "[q8b-wlan] kernel=0 ioctl=2 scan_req=2 scan_ok=0 scan_done=3 get11=0 rows=0 end=0 "
            "joins=0 op=0 len=0 rc=0 link=0 port=0 assoc=0/0/0 auth=0/0/0 event=0/0",
            "[q8b-wifi-client] open=1 clients=0 methods=0 rows=0 end=0 errors=0",
            "[q8b-wlan] kernel=7 ioctl=1 scan_req=1 scan_ok=1 scan_done=1 get11=3 rows=1 end=1 "
            "joins=2 op=22 len=0 rc=0 link=0 port=0 assoc=1/592/-2147483648 auth=0/16/10 event=9/2147483647",
            "[q8b-wlan] kernel=1 ioctl=0 scan_req=0 scan_ok=0 scan_done=0 get11=0 rows=0 end=0 "
            "joins=1 op=20 len=12 rc=22 link=0 port=0 assoc=1/12/22 auth=0/0/0 event=0/0",
            WLAN.replace("link=1 port=1", "link=0 port=0").replace("event=1/0", "event=21/-1"),
            RADIO, LAN_LIVE, WLAN, WIFI_CLIENT, LAN_ONLINE,
            RADIO.replace("stage=7 rc=0", "stage=8 rc=-1").replace("bad=0", "bad=4294967295"),
        ])
        wire = b"".join(map(row, reports))
        self.replay(live(7) + wire[:31], wire[31:-1], wire[-1:], "quit\n")
        self.assertEqual(self.log, (live(7) + wire).decode().replace("\r\n", "\n"))
        self.assertEqual(self.text, self.log + "Resident quit\n")
        self.assertFalse(self.packets)

    def test_wireless_corewlan_and_network_stages(self):
        reports = [
            "[q8b-net] cw=0 enum_ok=0 interfaces=0 matches=0 power=0 channels_ok=0 channels=0 cache_ok=0 cached=0",
            "[q8b-net] cw=0 enum_ok=1 interfaces=1 matches=1 power=0 channels_ok=0 channels=0 cache_ok=0 cached=0",
            "[q8b-net] cw=0 enum_ok=1 interfaces=2 matches=2 power=0 channels_ok=0 channels=0 cache_ok=0 cached=0",
            "[q8b-net] service=1 active=0 sc_ok=0 ieee=0 enabled=0",
            CW.replace("cached=23", "cached=0"), "[q8b-net] scan=1 rc=-1 count=0",
            "[q8b-net] scan=2 rc=-9223372036854775808 count=0", "[q8b-net] scan=1 rc=9223372036854775807 count=0",
            SCAN, SERVICE, CW, SCAN.replace("scan=1", "scan=2"), NET_DNS,
        ]
        for stage, dhcp, ipv4, dns in (
            ("interface", 0, 0, 0), ("link", 0, 0, 0), ("ipv4", 0, 0, 0), ("dhcp", 0, 1, 0),
            ("resolver", 1, 1, 0), ("path_changed", 1, 1, 0), ("dns", 1, 1, 0), ("http", 1, 1, 1),
            ("content", 1, 1, 1),
        ):
            reports.append(f"[q8b-net] stage={stage} dhcp={dhcp} ipv4={ipv4} dns={dns} timeout=0 online=0")
        reports.extend((NET_DNS.replace("stage=dns", "stage=http").replace("dns=0", "dns=1"),
                        NET_ONLINE, NET_ONLINE.replace("374", "85"), NET_ONLINE.replace("374", "8192")))
        wire = b"".join(map(row, reports))
        self.replay(live(), wire, "quit\n")
        self.assertEqual(self.log, (live() + wire).decode().replace("\r\n", "\n"))
        self.assertEqual(self.text, self.log + "Resident quit\n")
        self.assertFalse(self.packets)

    def test_wireless_rejects_partial_extra_and_private_fields(self):
        bad = [row("[q8b-radio] stage=7 rc=0"), row("[q8b-wlan] get=1 type=11 len=0 rc=0 pid=1"),
               row("[q8b-net] diag=private"), row("[q8b-net] cw_thread=1"), row("[q8b-helper] pid=1 " + CW)]
        for report in (RADIO, WLAN, WIFI_CLIENT, CW, SCAN, SERVICE, NET_DNS, NET_ONLINE):
            prefix, first, rest = report.split(" ", 2)
            bad.extend((row(report + " private=1"), row(report + " " + first), row(report.rsplit(" ", 1)[0]),
                        row(f"{prefix} {rest} {first}"), row(f"{prefix} {first}  {rest}"),
                        row(f"{prefix} {first}\t{rest}"), row(report + " "), row(report + "\0private"),
                        row(report).replace(first.encode(), b"\xff"), row(report.replace(first, "payload=private"))))
        self.replay(live(), b"".join(bad), "quit\n")
        self.assertEqual(self.log, live().decode().replace("\r\n", "\n"))
        self.assertEqual(self.text, self.log + "Resident quit\n")

    def test_wireless_rejects_out_of_range_and_inconsistent_counters(self):
        changes = {
            RADIO: (("stage=7", "stage=9"), ("stage=7", "stage=private"), ("rc=0", "rc=-2147483649"),
                    ("scans=157", "scans=4294967296"), ("fail=0", "fail=-1"), ("bss=23", "bss=129"),
                    ("beacon=300", "beacon=22"), ("result=0", "result=15"), ("state=5", "state=6"),
                    ("ch=36", "ch=35"), ("link=1", "link=0"), ("port=1", "port=2"), ("ptk=1", "ptk=2"),
                    ("1/1/1/1", "1/1/1"), ("1/1/1/1", "1/1/1/2"), ("1/1/1/1", "1/1/4294967296/0")),
            WLAN: (("kernel=48", "kernel=1"), ("scan_ok=3", "scan_ok=5"), ("rows=23", "rows=25"),
                   ("op=20", "op=21"), ("len=656", "len=-1"), ("rc=0", "rc=2147483648"), ("link=1", "link=0"),
                   ("assoc=1/656/0", "assoc=2/656/0"), ("656", "12"), ("1/656/0", "1/656"), ("1/656/0", "1/656/-0"),
                   ("1/8/6", "1/8/6/0"), ("1/8/6", "1/4294967296/6"), ("event=1/0", "event=3/0"),
                   ("event=1/0", "event=0/1"), ("event=1/0", "event=2/-2147483649")),
            WIFI_CLIENT: (("open=3", "open=1"), ("methods=48", "methods=25"), ("rows=23", "rows=023"),
                          ("end=2", "end=+2"), ("errors=1", "errors=4294967296")),
            CW: (("cw=1", "cw=0"), ("matches=1", "matches=2"), ("enum_ok=1", "enum_ok=0"),
                 ("power=1", "power=2"), ("channels_ok=1", "channels_ok=0"), ("cache_ok=1", "cache_ok=0")),
            SCAN: (("scan=1", "scan=3"), ("rc=0", "rc=-1"), ("rc=0", "rc=-0"), ("count=23", "count=4294967296")),
            SERVICE: (("service=1", "service=0"), ("sc_ok=1", "sc_ok=0"), ("enabled=1", "enabled=3")),
            NET_DNS: (("stage=dns", "stage=private"), ("stage=dns", "stage=resolver"), ("online=0", "online=1"),
                      ("ipv4=1", "ipv4=0"), ("timeout=1", "timeout=2")),
            NET_ONLINE: (("dhcp=1", "dhcp=0"), ("http=200", "http=302"), ("content=1", "content=0"),
                         ("tx=106", "tx=105"), ("rx=374", "rx=84"), ("rx=374", "rx=8193"), ("online=1", "online=0")),
        }
        bad = [report.replace(old, new) for report, pairs in changes.items() for old, new in pairs]
        bad.extend(f"[q8b-net] scan=2 rc={rc} count=0" for rc in ("-9223372036854775809", "9223372036854775808"))
        self.replay(live(), b"".join(map(row, bad)), "quit\n")
        self.assertEqual(self.log, live().decode().replace("\r\n", "\n"))
        self.assertEqual(self.text, self.log + "Resident quit\n")

    def test_wireless_is_passive_and_bound_to_the_current_boot(self):
        self.replay(row(RADIO, OTHER), row(RECEIPT), row(WLAN), "key a\n", live(5), 7,
                    (row(WIFI_CLIENT), "key b\n"), frame(0, payload=b"\n" + row(SCAN)),
                    row(NET_ONLINE, OTHER))
        expected = row(RECEIPT) + row(WLAN) + live(5) + row(WIFI_CLIENT)
        self.assertEqual(self.log, expected.decode().replace("\r\n", "\n"))
        self.assertNotIn(OTHER, self.text)
        self.assertIn("tag-changed", self.text)
        self.assertFalse(self.packets)

    def test_lan_live_phy_and_stop_records(self):
        rows = [
            LAN_LIVE.replace("poll mask=3", "init mask=0"),
            LAN_LIVE,
            LAN_LIVE + " phy=0/1000",
            "[q8b-lan] live=poll mask=3 p0=10/1/2 p1=2500/4294967296/18446744073709551615 phy=100/2500",
            LAN_LIVE.replace("poll mask=3", "firmware DBI/link mask=0"),
            "[q8b-lan] stop=0 ready=3 idle=2 master=unknown",
            LAN_STOP,
        ]
        wire = b"".join(map(row, rows))
        self.replay(live(7) + wire[:31], wire[31:-1], wire[-1:] + row("GPU point=55"))
        self.assertEqual(self.log, (live(7) + wire + row("GPU point=55")).decode().replace("\r\n", "\n"))
        self.assertIn(wire.decode().replace("\r\n", "\n"), self.text)
        self.assertEqual(self.rc, 0)

    def test_lan_services_and_probe_stages(self):
        services = ("missing", "created", "dhcp", "manual", "disabled", "unavailable", "failed", "refresh")
        rows = [LAN_SERVICE.replace("missing", service) for service in services]
        rows.extend(("[q8b-lan] port=0 service=failed up=1 running=0 result=-2147483648",
                     "[q8b-lan] port=1 service=refresh up=1 running=1 result=2147483647"))
        # Fields follow note_lan's wire order, including DHCP before IPv4.
        stages = [
            ("interface", 0, 0, 0, 0, 0, 0), ("link", 1, 0, 0, 0, 0, 0),
            ("ipv4", 1, 1, 0, 0, 0, 0), ("dhcp", 1, 1, 0, 1, 0, 0),
            ("resolver", 1, 1, 1, 1, 0, 0), ("path_changed", 1, 1, 1, 1, 0, 0),
            ("dns", 1, 1, 1, 1, 1, 0), ("http", 1, 1, 1, 1, 1, 1),
            ("content", 1, 1, 1, 1, 1, 1),
        ]
        for stage, iface, link, dhcp, ipv4, bound, dns in stages:
            rows.append(f"[q8b-lan] port=0 stage={stage} iface={iface} link={link} dhcp={dhcp} ipv4={ipv4} "
                        f"bound={bound} dns={dns} http=0 content=0 tx=0 rx=0 timeout={int(stage == 'dns')} "
                        "online=0 probes=1 errors=1")
        rows.extend((LAN_ONLINE, LAN_ONLINE + " primary=0", LAN_ONLINE + " primary=1"))
        wire = b"".join(map(row, rows))
        self.replay(live() + wire, "quit\n")
        self.assertEqual(self.log, (live() + wire).decode().replace("\r\n", "\n"))
        self.assertIn(wire.decode().replace("\r\n", "\n"), self.text)
        self.assertFalse(self.packets)

    def test_lan_counters_allow_skipped_heartbeats_and_path_changes(self):
        waiting = ("[q8b-lan] port=1 stage=resolver iface=1 link=1 dhcp=1 ipv4=1 bound=0 dns=0 "
                   "http=0 content=0 tx=0 rx=0 timeout=0 online=0 probes=0 errors=0")
        dns = waiting.replace("resolver", "dns")
        changed = waiting.replace("resolver", "path_changed")
        recovered = changed.replace("probes=0", "probes=2")
        # A failed probe increments both counters. A change between probes increments neither.
        failure = dns.replace("probes=0 errors=0", "probes=5 errors=2")
        self.replay(live(), row(waiting), row(dns), row(changed), row(LAN_ONLINE), row(recovered),
                    row(failure), "quit\n")
        expected = [waiting, LAN_ONLINE, recovered, failure]
        self.assertEqual(self.log.splitlines()[1:], [f"Q8B {TAG} {body}" for body in expected])

    def test_lan_rejects_private_malformed_and_inconsistent_records(self):
        bad = [
            LAN_LIVE.replace("poll", "private"), LAN_LIVE.replace("mask=3", "mask=4"),
            LAN_LIVE.replace("mask=3", "mask=0"), LAN_LIVE.replace("poll", "init"),
            LAN_LIVE.replace("p0=0", "p0=42"), LAN_LIVE.replace("p1=0/0/0", "p1=0/18446744073709551616/0"),
            LAN_LIVE + " phy=0/1000 phy=0/1000", LAN_LIVE + " phy=1000", LAN_LIVE + " phy=0/999",
            LAN_STOP.replace("idle=3", "idle=1"), LAN_STOP.replace("master=0", "master=private"),
            "[q8b-lan] stop=0 ready=1 idle=2 master=unknown",
            LAN_SERVICE.replace("missing", "private"), LAN_SERVICE.replace("up=0", "up=2"),
            LAN_SERVICE.replace("running=0", "running=-1"), LAN_SERVICE.replace("port=1", "port=2"),
            LAN_SERVICE.replace("result=0", "result=-2147483649"), LAN_SERVICE.replace("result=0", "result=2147483648"),
            LAN_SERVICE.replace("result=0", "result=0x10"), LAN_SERVICE + " result=1",
            LAN_ONLINE.replace("online iface", "private iface"), LAN_ONLINE.replace("port=1", "port=2"),
            LAN_ONLINE.replace("dhcp=1", "dhcp=0"), LAN_ONLINE.replace("dns=1", "dns=1 dns=1"),
            LAN_ONLINE.replace("http=200", "http=302"), LAN_ONLINE.replace("tx=106", "tx=105"),
            LAN_ONLINE.replace("rx=107", "rx=8193"), LAN_ONLINE.replace("timeout=0", "timeout=1"),
            LAN_ONLINE.replace("probes=2", "probes=0"), LAN_ONLINE.replace("bound=1 ", ""),
            LAN_ONLINE.replace("probes=2", "probes=4294967296"), LAN_ONLINE.replace("errors=0", "errors=3"),
            LAN_ONLINE + " primary=2", LAN_ONLINE + " primary=1 primary=1", LAN_SERVICE + " primary=0",
        ]
        bad.extend(line + " ssid=private" for line in (LAN_LIVE, LAN_STOP, LAN_SERVICE, LAN_ONLINE))
        self.replay(live(), b"".join(map(row, bad)) + row(LAN_SERVICE).replace(b"missing", b"\xff"), "quit\n")
        self.assertNotIn("[q8b-lan]", self.log + self.text)
        self.assertNotIn("private", self.log + self.text)
        self.assertEqual(self.rc, 0)

    def test_lan_is_passive_and_bound_to_the_current_boot(self):
        self.replay(row(LAN_LIVE, OTHER), row(RECEIPT), row(LAN_SERVICE), "restart\n",
                    live(37), "key a\n", row(LAN_ONLINE), "key b\n", row("ACK 38 OK"),
                    7, (row(LAN_LIVE), "key c\n"), live(38), "key d\n", row("ACK 40 OK"),
                    frame(0, payload=b"\n" + row(LAN_STOP)), (row(LAN_STOP, OTHER), "key e\n"))
        self.assertEqual([(seq, data[2]) for seq, data in self.packets], [(38, 4), (39, 5), (40, 7)])
        for marker in (LAN_SERVICE, LAN_ONLINE, LAN_LIVE):
            self.assertEqual(self.log.count(marker), 1)
        self.assertNotIn(LAN_STOP, self.log)
        self.assertNotIn(OTHER, self.text + self.log)
        self.assertIn("tag-changed", self.text)

    def test_deadlines_and_short_writes(self):
        self.replay(live(), 7, "key a\n", live(), "key b\n", 7, "key c\n",
                    row("ACK 1 OK"), live(1), "key d\n", row("ACK 2 OK"), "quit\n")
        self.assertEqual([p[1][2] for p in self.packets], [5, 7])
        self.replay(live(), "small\n", frame(1)[:-12], 12, live(2, OTHER), "restart\n")
        self.assertEqual(self.rc, 1)
        self.assertFalse(self.images)
        self.replay(live(), "key enter\n", live(), "key a\n", short_write=True)
        self.assertEqual(len(self.packets), 1)
        self.assertEqual(self.rc, 1)

    def test_no_sequence_wrap_or_automatic_restart_retry(self):
        self.replay(live(0xffffffff), "restart\n")
        self.assertFalse(self.packets)
        self.assertEqual(self.rc, 1)
        self.replay(live(), "restart\n", 7, live(1), "restart\n", "key enter\n", row("GPU point=55"))
        self.assertEqual(len(self.packets), 1)
        self.assertEqual(self.rc, 0)

    def test_restart_after_usb_init_failure_and_explicit_idle_confirmation(self):
        idle = row("LIVE 5 [q8b-ui] ws=14 frame=5 restart=0")
        busy = row("LIVE 5 [q8b-ui] ws=14 frame=5 restart=1")
        self.replay(live(4), row("USB point=18"), row("USB point=21"), "restart\n", 7,
                    busy, "restart\n", idle, "restart\n", row("ACK 6 OK"), row("GPU point=55"))
        self.assertEqual([p[0] for p in self.packets], [5, 6])
        self.assertEqual(self.rc, 0)

    def test_volume_trace_counters_and_optional_saved_frames(self):
        self.replay(row("LIVE 3 [q8b-ui] ws=106 setup=211 createerr=0 geterr=0 acctdone=0 acctstatus=0 frame=12"),
                    "quit\n")
        self.assertIn("createerr=0 geterr=0 acctdone=0 acctstatus=0", self.log)
        self.assertEqual(self.rc, 0)


if __name__ == "__main__":
    unittest.main()
