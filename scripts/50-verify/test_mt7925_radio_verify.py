"""Exercise the M6 CLI against synthetic, committed SHLOG001 windows and recovery files."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
import runpy
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib


ROOT = Path(__file__).resolve().parents[2]
with patch.object(sys, "path", sys.path.copy()):
    main = runpy.run_path(str(Path(__file__).with_name("verify-mt7925-radio.py")))["main"]
    import boot_observation_timeline as timeline
    import mt7925_radio_verify

READER = runpy.run_path(str(timeline.READER))
BLOCK = READER["BLOCK"]
TAG = "q8b-01234567"
OTHER = "q8b-fedcba98"
BOOT = "BootCurrent: 0001\nBootOrder: 0001,0002"
ARGS = ("q8b-radio=1 q8b-usb=1 q8b-hid=1 q8b-uart=1 ethernet=1 q8b-ram=1 data-persist=0 "
        "q8b-gpu=4 q8b-metal=2 q8b-login-trace=1 vm_compressor=2 window-auto=0 "
        "vm_compression_limit=294912 vm_max_num_swap_files=1 kern.compressor_pool_multiplier=3 "
        f"storage-probe=1 log-sys=1 log-reserve=1024 launchdsuffix=release build-tag={TAG} autoreset=120")
TRIAL = dict(tag=TAG, profile="data-resume", boot_args=ARGS, ram_trial="setup", ram_policy=3,
             display=True, gpu_mode=4, memory_mib=12256, radio_test=True, uart_ethernet=False,
             ram_seed_report=True, ram_io_report=True, login_trace=True, login_log=True,
             account_check=True, account_policy=True, addon_files=14, delta_format="QFD3", delta_blocks=1,
             crc32="12345678", boot_before=BOOT, boot_after=BOOT, changed=["efi/q8b/xnu_preboot.log"],
             boot_id="aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa", boot_id_after="bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb",
             data_uuid="cccccccc-cccc-cccc-cccc-cccccccccccc", host_utc_before=1800000000, host_utc_after=1800000170,
             store_generation=1, store_before="a"*64, store_after="a"*64, esp_before="b"*64, esp_after="c"*64,
             seed_identity="d"*64, sha256="e"*64, kernel_sha256="f"*64, base_sha256="1"*64,
             loader_sha256="2"*64, addon_sha256="3"*64, trustcache="4"*64, vroot="5"*64)
HOST = (f"Q8B {TAG} QCOM_MACOS_BLE_PEER READY\nQ8B {TAG} QCOM_MACOS_BLE_PEER READ\n"
        f"Q8B {TAG} QCOM_MACOS_BLE_PEER PASS\nQ8B {TAG} EXIT 0\n").encode()
BOOT_MESSAGES = """exec: pid 1 launchd
pid 1 kern.initproc_spawned=1
exec: pid 2 xpcproxy
[Event: mount-phase-1] Doing boot task
[Event: mount-phase-2] Doing boot task
[Event: init-with-data-volume] Doing boot task
exit: pid 3 apfs_boot_util status 0
exit: pid 4 apfs_boot_util status 0
owner Data: GPU addon 14 files, 14 written, 0 same, 0 failed (0); GPUBundles stage 5, status 0, protected 41 (0)
exec: pid 211 QcomMacosMetal
[   13.100000]: QcomMacosEthernet: registered=1
[   13.200000]: [q8b-radio] stage=1 rc=0
[   16.210000]: [q8b-mtdma] pool ready pages=256 page_size=16384
[   16.300000]: [q8b-radio] stage=4 rc=0
[   16.420000]: [q8b-pcie] CFG0 +1000 root=10e17cb ep=792514c3
[   16.450000]: [q8b-pcie] MEM +1200 bridge=40204000 command=100002/100002 BAR0=410000000 BAR2=410200000
[   16.510000]: [q8b-radio] stage=5 rc=0
[   16.520000]: [q8b-wifi] own=1/1 chip=7925 lpctl=0
[   16.530000]: [q8b-radio] stage=6 rc=0
[   16.630000]: [q8b-pcie] master=1 ok=1
[   16.660000]: [q8b-wifi] W2 pass: WFDMA rings up
[   17.220000]: [q8b-mtmcu] W3 patch result=0 bytes=187968
[   17.300000]: [q8b-mtmcu] W3 RAM result=0 total=1275712
[   17.320000]: [q8b-mtmcu] W3 N9 ready=1 misc=00000003
[   17.330000]: [q8b-wifi] W3 pass: firmware running (N9 ready)
[   17.850000]: [q8b-wifi] W4 pass: station ready (MAC, domain, power), scanning from the tick
[   17.860000]: [q8b-wifi] W6 interface attached (link down until a network is joined)
[   17.870000]: [q8b-radio] stage=7 rc=0
[   38.000000]: exec: pid 303 QcomMacosRadio
[   38.100000]: [q8b-helper] pid=303 [q8b-bt] helper=1
[   38.170000]: [q8b-helper] pid=303 [q8b-net] stage=link dhcp=0 ipv4=0 dns=0 timeout=0 online=0
[   38.180000]: [q8b-helper] pid=303 [q8b-btusb] interfaces=7 matches=1 valid=1
[   38.200000]: [q8b-helper] pid=303 [q8b-btusb] interrupt=0
"""
FIRMWARE = "queries=3 sections=3 skipped=0 blocks=1792 bytes=447872 retries=0 warm=0 resets=1 versions=1"
PEER = """[   48.210000]: [q8b-helper] pid=303 [q8b-btusb] stage=done rc=0 events=80 reports=84 malformed=0 stopped=1 matches=5 connected=1 nonce_reads=1 write_acks=1 disconnected=1
[   48.220000]: [q8b-helper] pid=303 [q8b-bt] rc=0 hci=13 vendor=70 reports=84 complete=1
"""
SCAN = """[   48.210000]: [q8b-helper] pid=303 [q8b-btusb] stage=scan rc=-2 events=80 reports=84 malformed=0 stopped=1 matches=0 connected=0 nonce_reads=0 write_acks=0 disconnected=0
[   48.220000]: [q8b-helper] pid=303 [q8b-bt] rc=-2 hci=13 vendor=70 reports=84 complete=0
"""
JOIN = """[   51.300000]: [q8b-wifi] W5 joining ch 36 rssi -42
[   51.350000]: [q8b-wifi] W5 associated, 4-way handshake
[   51.480000]: [q8b-wifi] W5 associated ch 36 protected 1
[   51.500000]: QcomMacosEthernet: link=1 ok=1
[   51.700000]: [q8b-wifi] W6 Wi-Fi TX and RX active
"""
ONLINE = "[   59.100000]: [q8b-helper] pid=303 [q8b-net] stage=online dhcp=1 ipv4=1 dns=1 http=200 content=1 tx=106 rx=374 online=1\n"
CHANGED = "[   60.500000]: [q8b-helper] pid=303 [q8b-net] stage=path_changed dhcp=1 ipv4=1 dns=0 timeout=0 online=0\n"


def messages(*, peer=True, online=True, extra=""):
    firmware = f"[   48.200000]: [q8b-helper] pid=303 [q8b-btusb] {FIRMWARE}\n"
    exit_code = "0" if peer else "0x300"
    return (BOOT_MESSAGES + firmware + (PEER if peer else SCAN) + extra + (JOIN + ONLINE if online else "")
            + f"[  110.500000]: exit: pid 303 QcomMacosRadio status {exit_code}\n")


def radio_row(seconds, online=True):
    if seconds == 0:
        return ""
    stage = {2: 1, 4: 6}.get(seconds, 7)
    scanning = min(38, seconds) if online else seconds
    scans = scanning // 16 + 1 if stage == 7 else 0
    if online and seconds >= 40:
        joined = "joins=1 state=5 result=0 ch=36 link=1 port=1 ptk=1 eapol=1/1/1/1"
        traffic = seconds - 38
    else:
        joined = "joins=0 state=0 result=0 ch=0 link=0 port=0 ptk=0 eapol=0/0/0/0"
        traffic = 0
    return (f"[q8b-radio] stage={stage} rc=0 scans={scans} fail=0 bss={5 if scans else 0} "
            f"beacon={scans*10} events={scans*2} {joined} tx={traffic} rx={traffic} freed={traffic} bad=0 mcu=0\n")


def slot(i, *, online=True, args=ARGS):
    seconds = i * 2
    at = seconds + 13
    return (f"#slot {i} t={seconds}s tag={TAG}\n"
            f"[cmdline] len={len(args)} autoreset=1/120 tail={args[-80:]}\n"
            f"[timebase] frequency=19200000 physical={at*19200000} absolute={at*24000000} second=24000000\n"
            "[initproc] pid=1 name=launchd\n[data]\nD st=0 lba=0 pres=0 ld=0 wr=0 cm=0 er=0 pages=0\n"
            "[mem] max=12256MiB actual=12256MiB sane=12000MiB\n[q8b-ram] bytes=4096 wr=1 fail=0\n"
            f"[q8b-seed] identity={TRIAL['seed_identity']}\n[q8b-ram-io] sync=7 invalid=0 offline=0\n"
            "A files=14 wr=14 same=0 fail=0 err=0 mount=5/0\n"
            "[q8b-usb] stage=10 dma=0 pm=3 id=33313130 hcs=6000340 src=7 cmd=40d sts=18 "
            f"fsr=0 storms=0 dev=3 hubs=1 ifs=8 irq={i+1} progress={i*200}\n"
            + radio_row(seconds, online))


def recovery(path, trial=TRIAL):
    (path / "trial.json").write_text(json.dumps(trial))
    (path / "XNU_PREBOOT.LOG").write_text(
        f"QFB2 id=0x{TAG[4:]}\nQFB2 kernel=262144 seed=1\nQFD3 restored kernel blocks=1 base=142950400\n"
        "Verified QFB2 crc32=0x12345678\nBootMode: ONESHOT_BUNDLE\nRamdisk: 1 bytes\n"
        "BOOT_XNU.FLAG consumed: YES\nArgsSource: QFB2\nDarwinBoot read entire QFB2 kernel from memory\n"
        f"Q8B RTC: unavailable\nBootArgs: {trial['boot_args']}\n")
    early = b'vm: "vm_compressor_mode" is 2\n'
    header = f"Q8BLOG01\ntotal_bytes={len(early)}\nsec_pos={len(early)}\ncur_lba=17\nerrs=0\n".encode()
    (path / "early.bin").write_bytes(header.ljust(BLOCK, b"\0") + early.ljust(239 * BLOCK, b"\0"))
    store = bytearray(81 * BLOCK)
    struct.pack_into("<8sIIQ32sI", store, 0, b"SHNGDATA", 1, 64, 2621440, bytes.fromhex(TRIAL["seed_identity"]), 1)
    struct.pack_into("<I", store, 60, zlib.crc32(store[:60]))
    store[BLOCK] = 1
    (path / "store.bin").write_bytes(store)


def window(path, log=None, *, online=True, changes=None, resyncs=0, tail="", args=ARGS, **overrides):
    data = (messages(online=online) if log is None else log).encode()
    blocks = READER["LOG_BLOCKS"]
    header = dict(magic=b"SHLOG001", version=5, header_bytes=168, boot_id=13*19200000-1,
                  first_lba=31246080-blocks, window_blocks=blocks, msg_first=1, msg_blocks=1024,
                  msg_bytes=len(data), slot_first=1025, slot_blocks=16, slot_count=447,
                  slots_written=61, uptime_s=120, rounds=61, write_errors=0, gpt_open=0, gpt_last=0,
                  state=2, tag=TAG.encode())
    header.update(overrides)
    top = bytearray(BLOCK)
    READER["HEADER"].pack_into(top, 0, *(header[key] for key in READER["FIELDS"]))
    struct.pack_into("<4I", top, READER["HEADER"].size + 28, 1, resyncs, len(data), 0)
    with (path / "logwin.bin").open("wb") as stream:
        stream.write(top)
        stream.write(data + tail.encode())
        for i in range(61):
            stream.seek((1025 + i*16) * BLOCK)
            stream.write((changes or {}).get(i, slot(i, online=online, args=args)).encode())
        stream.seek((blocks-1) * BLOCK)
        stream.write(f"SHSTG001\ntag={TAG}\nsequence=1\npid=1\nstage=Data mount returned result=0\n".encode())
        stream.truncate(blocks * BLOCK)


class RadioReplayTests(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(patch.object(sys, "path", sys.path.copy()))
        self.enterContext(patch.object(timeline, "CAPTURES", root))
        self.path = root / TAG
        self.path.mkdir()
        recovery(self.path)

    def check(self, goal="full", *, ok=False, require=False, tag=TAG):
        output = StringIO()
        args = ["--tag", tag, "--goal", goal]
        if require:
            args.append("--require-host")
        with redirect_stdout(output), redirect_stderr(output):
            result = main(args)
        self.assertEqual(result, 0 if ok else 1, output.getvalue())
        self.assertIn("PASS" if ok else "FAIL", output.getvalue())
        return output.getvalue()

    def test_goal_matrix_and_uncommitted_tail(self):
        for peer in (False, True):
            for online in (False, True):
                window(self.path, messages(peer=peer, online=online), online=online, tail=PEER + ONLINE)
                for goal in ("scan", "peer", "online", "full"):
                    with self.subTest(peer=peer, online=online, goal=goal):
                        passed = (peer or goal not in ("peer", "full")) and (online or goal not in ("online", "full"))
                        report = self.check(goal, ok=passed)
                        self.assertIn("board=peer" if peer else "board=scan", report)
                        self.assertIn("host=missing", report)
                        self.assertIn("stop=missing", report)
        self.assertFalse((self.path / "display.png").exists())

    def test_host_is_optional_but_exact_and_never_replaces_board(self):
        window(self.path)
        path = self.path / "ble-peer.log"
        self.check("peer", require=True)
        path.write_bytes(HOST)
        self.assertIn("host=valid", self.check("full", require=True, ok=True))
        for raw in (b"", HOST[:-1], HOST+b"\n", HOST.replace(b"\n", b"\r\n"), HOST.replace(b"0\n", b"1\n"),
                    HOST.replace(b"READ\n", b"PASS\n"), HOST.replace(TAG.encode(), OTHER.encode(), 1),
                    HOST.replace(b"PASS", b"\xffASS"), HOST + HOST):
            with self.subTest(raw=raw):
                path.write_bytes(raw)
                self.assertIn("host=invalid", self.check("peer"))
                self.check("full")
        self.check("scan", ok=True)
        self.check("online", ok=True)
        path.unlink()
        path.symlink_to("missing")
        self.check("peer")
        path.unlink()
        path.write_bytes(HOST)
        window(self.path, messages(peer=False))
        self.check("peer")

    def test_optional_shutdown_is_a_single_bound_stage_eight_row(self):
        window(self.path)
        path = self.path / "radio-stop.log"
        good = f"Q8B {TAG} " + radio_row(120).replace("stage=7", "stage=8")
        path.write_text(good)
        self.assertIn("stop=valid", self.check(ok=True))
        for bad in ("", good[:-1], good+good, good.replace(TAG, OTHER), good.replace("stage=8", "stage=7"),
                    good.replace("rc=0", "rc=-1"), good.replace("scans=3", "scans=2"),
                    good.replace("mcu=0", "mcu=1"), good.replace("rx=82", "rx=1"),
                    good.replace("ch=36", "ch=44"), good.replace("bad=0", "bad=0 bad=0")):
            with self.subTest(bad=bad):
                path.write_text(bad)
                self.check("scan")

    def test_final_link_down_requires_complete_dma_shutdown_after_last_live_slot(self):
        ending = ("[  131.100000]: [q8b-pcie] master=0 ok=1\n"
                  "[  131.110000]: [q8b-mtmcu] stop shutdown drv=1 idle=1 reset=1 masterOff=1\n"
                  "[  131.120000]: QcomMacosEthernet: link=0 ok=1\n"
                  "[  131.130000]: [q8b-radio] stopped=1 chip=1 dma=1\n"
                  "[  131.140000]: [q8b-radio] stage=8 rc=0\n")
        stopped = {60: slot(60).replace("stage=7", "stage=8")}
        window(self.path, messages() + ending, changes=stopped)
        self.check("online", ok=True)
        for failed in (ending.replace("131.", "130."), ending.replace("master=0", "master=1"),
                       ending.replace("reset=1", "reset=0"), ending.replace("link=0 ok=1", "link=0 ok=0"),
                       ending.replace("link=0", "link=1"), ending.rpartition("[  131.140000]")[0]):
            window(self.path, messages() + failed, changes=stopped)
            self.check("online")

    def test_hardware_trial_requires_real_shutdown_file(self):
        args = "q8b-dpu=3 vmm-hide=WindowServer,bluetoothd " + ARGS
        trial = dict(TRIAL, radio_hardware=True, dpu_mode=3, boot_args=args)
        recovery(self.path, trial)
        window(self.path, args=args)
        path = self.path / "radio-stop.log"
        self.assertIn("radio-stop.log", self.check("scan"))
        real = self.path / "copy.log"
        real.write_text(f"Q8B {TAG} " + radio_row(120).replace("stage=7", "stage=8"))
        path.symlink_to(real.name)
        self.check("peer")
        path.unlink()
        real.rename(path)
        (self.path / "ble-peer.log").write_bytes(HOST)
        self.assertIn("stop=valid", self.check("full", require=True, ok=True))
        recovery(self.path, dict(trial, radio_hardware=False))
        self.check("full")

    def test_recovery_provenance(self):
        window(self.path)
        self.check(tag="../" + TAG)
        trial = self.path / "trial.json"
        for change in (dict(tag=OTHER), dict(boot_id_after=TRIAL["boot_id"]), dict(store_after="2"*64),
                       dict(radio_test=1), dict(uart_ethernet=True), dict(boot_after=""), dict(changed=[]),
                       dict(host_utc_after=1800000001), dict(boot_args=ARGS+" q8b-radio=1"),
                       dict(boot_args=ARGS.replace("q8b-radio=1", "q8b-radio=0")), dict(addon_files=12)):
            with self.subTest(change=change):
                trial.write_text(json.dumps(TRIAL | change))
                self.check()
        trial.write_text('{"tag":"' + TAG + '",' + json.dumps(TRIAL)[1:])
        self.check()
        trial.write_text(json.dumps(TRIAL))
        (self.path / "XNU_PREBOOT.LOG").unlink()
        self.check()

    def test_network_event_at_last_microsecond(self):
        row = b"[  133.031447]: [q8b-lan] mac=1 speed=1000 tx=77 rx=102 drop=0\n"
        self.assertEqual(mt7925_radio_verify._events(row, 133.031447)[0].at, 133.031447)
        with self.assertRaises(ValueError):
            mt7925_radio_verify._events(row, 133.031446)
        with self.assertRaises(ValueError):
            mt7925_radio_verify._events(b"tcp continuation" + row.split(b": ", 1)[1], 133.031447)

    def test_committed_bounds_tags_and_clocks(self):
        for overrides in (dict(tag=OTHER.encode()), dict(boot_id=1), dict(slots_written=60), dict(write_errors=1),
                          dict(gpt_last=1), dict(resyncs=1), dict(state=5), dict(uptime_s=100),
                          dict(changes={20: slot(20).replace(TAG, OTHER, 1)}),
                          dict(changes={20: slot(20).replace("len=", "len=1")}),
                          dict(changes={20: slot(20).replace("absolute=", "absolute=1")})):
            with self.subTest(keys=list(overrides)):
                window(self.path, **overrides)
                self.check()
        window(self.path, messages() + f"build-tag={OTHER}\n")
        self.check()
        window(self.path, messages()[:-1], tail="\n")
        self.check()
        window(self.path, messages().replace(PEER, ""), tail=PEER)
        self.check()

    def test_boot_and_helper_forgeries(self):
        for old, new in (("files, 14 written", "files, 13 written"), ("ep=792514c3", "ep=792214c3"),
                         ("BAR2=410200000", "BAR2=410000000"), ("chip=7925", "chip=0"),
                         ("ready=1 misc", "ready=0 misc"), ("stage=6 rc=0", "stage=6 rc=-2"),
                         ("W4 pass:", "W4 fail:"), ("W6 interface attached", "W6 interface missing"),
                         ("[q8b-helper] pid=303", "[q8b-helper] pid=304"), ("exec: pid 303", "exec: pid 304"),
                         ("exit: pid 303", "exit: pid 302"), ("110.500000", "200.500000"),
                         ("[q8b-helper] pid=303 [q8b-bt] rc=", "[q8b-bt] rc="),
                         ("[q8b-bt] helper=1", "[q8b-bt] helper=0"), ("48.210000", "47.110000"),
                         ("QcomMacosRadio status 0", "QcomMacosRadio status 0x300")):
            with self.subTest(old=old):
                window(self.path, messages().replace(old, new, 1))
                self.check("scan")

    def test_dead_or_corrupt_samples(self):
        row = slot(15)
        for bad in (row + radio_row(30), row.replace("beacon=20", "beacon=0"),
                    row.replace("stage=7", "stage=4"), row.replace("scans=2", "scans=0"),
                    row.replace("bad=0", "bad=1"), row.replace("fail=0", "fail=1"),
                    row.replace("mcu=0", "mcu=1"), row.replace("mcu=0", "mcu=0 bad=0"),
                    row.replace("mcu=0", "mcu=4294967296"), row.replace("fsr=0", "fsr=1"),
                    row.replace("bss=5", "bss=129"), row.replace("progress=3000", "progress=1"),
                    row.replace("[q8b-radio]", "\0[q8b-radio]")):
            with self.subTest(bad=bad[-200:]):
                window(self.path, changes={15: bad})
                self.check("scan")
        frozen = {i: slot(i, online=False).replace(radio_row(i*2, False), radio_row(70, False)) for i in range(36, 61)}
        window(self.path, online=False, changes=frozen)
        self.check("scan")

    def test_ble_partial_or_inconsistent(self):
        for old, new in (("matches=1 valid=1", "matches=2 valid=1"), ("interrupt=0", "interrupt=1"),
                         ("resets=1", "resets=0"), ("versions=1", "versions=2"), ("retries=0", "retries=1"),
                         ("bytes=447872", "bytes=1"), ("blocks=1792", "blocks=1"), ("hci=13", "hci=0"),
                         ("vendor=70", "vendor=71"), ("reports=84", "reports=83"), ("events=80", "events=85"),
                         ("malformed=0", "malformed=1"), ("stopped=1", "stopped=0"), ("matches=5", "matches=0"),
                         ("connected=1", "connected=0"), ("nonce_reads=1", "nonce_reads=0"),
                         ("write_acks=1", "write_acks=2"), ("disconnected=1", "disconnected=0"),
                         ("complete=1", "complete=0"), ("stage=done", "stage=att-write"), (PEER, PEER+PEER)):
            with self.subTest(old=old):
                window(self.path, messages().replace(old, new, 1))
                self.check("peer")
        window(self.path, messages(peer=False).replace("rc=-2", "rc=-5"))
        self.check("scan")

    def test_only_clean_wait_for_enumeration_can_precede_usb_open(self):
        waiting = ("[   38.171000]: [q8b-helper] pid=303 [q8b-btusb] interfaces=2 matches=0 valid=1\n"
                   "[   38.172000]: [q8b-helper] pid=303 [q8b-btusb] queries=0 sections=0 skipped=0 blocks=0 "
                   "bytes=0 retries=0 warm=0 resets=0 versions=0\n"
                   "[   38.173000]: [q8b-helper] pid=303 [q8b-btusb] stage=usb-open rc=-19 events=0 reports=0 "
                   "malformed=0 stopped=0 matches=0 connected=0 nonce_reads=0 write_acks=0 disconnected=0\n")
        log = messages().replace("[   38.180000]", waiting + "[   40.180000]").replace("38.200000", "40.200000")
        window(self.path, log)
        self.check("peer", ok=True)
        for old, new in (("queries=0", "queries=1"), ("reports=0", "reports=84"), ("rc=-19", "rc=0"),
                         ("matches=0", "matches=1"), ("40.180000", "38.190000")):
            with self.subTest(old=old):
                window(self.path, log.replace(old, new, 1))
                self.check("scan")

    def test_ble_warm_and_system_observations(self):
        extra = ("[   49.100000]: [q8b-helper] pid=303 [q8b-bt] system=profiler rc=1\n"
                 "[   49.200000]: [q8b-helper] pid=303 [q8b-bt] transport=usb\n"
                 "[   49.300000]: [q8b-helper] pid=303 [q8b-bt] future=1\n")
        warm = "queries=0 sections=0 skipped=0 blocks=0 bytes=0 retries=0 warm=1 resets=1 versions=2"
        window(self.path, messages(extra=extra).replace(FIRMWARE, warm))
        self.assertIn("transport=1 system=1 other=1", self.check(ok=True))
        window(self.path, messages(extra=extra).replace(PEER, ""))
        self.check("peer")

    def test_corewlan_needs_bound_repeated_observations(self):
        a = ("[   49.100000]: [q8b-helper] pid=303 [q8b-net] cw=1 enum_ok=1 interfaces=2 matches=1 "
             "power=1 channels_ok=1 channels=36 cache_ok=1 cached=4\n")
        b = a.replace("49.1", "64.1")
        data = messages(online=False, extra=a + b)
        window(self.path, data, online=False)
        self.check("corewlan")
        self.check("scan")
        args = "q8b-wlan=1 " + ARGS
        recovery(self.path, dict(TRIAL, boot_args=args, radio_wlan=True, radio_stop_report=True))
        (self.path / "radio-stop.log").write_text(f"Q8B {TAG} " + radio_row(120, False).replace("stage=7", "stage=8"))
        window(self.path, data, online=False, args=args)
        self.assertIn("matched=1", self.check("corewlan", ok=True))
        self.check("online")
        scan = "[   49.500000]: [q8b-helper] pid=303 [q8b-net] scan=1 rc=0 count=4\n"
        window(self.path, data.replace(b, scan + b), online=False, args=args)
        self.assertIn("scan=1 rc=0 count=4", self.check("corewlan", ok=True))
        service = "[   49.700000]: [q8b-helper] pid=303 [q8b-net] service=1 active=1 sc_ok=1 ieee=1 enabled=1\n"
        window(self.path, data.replace(b, scan + service + b), online=False, args=args)
        self.assertIn("active=1 ieee=1 enabled=1", self.check("corewlan", ok=True))
        diag = ("[   50.300000]: [q8b-helper] pid=303 [q8b-net] diag=driver attach=1 detach=0 flags=1 "
                "kev_fail=0 callback=2 bsd_init=1 bsd_fail=0 monitor_fail=0 reg_fail=0 event=1 available=1 "
                "unavailable=0 action=1\n")
        window(self.path, data.replace(b, scan + service + diag + b), online=False, args=args)
        self.check("corewlan", ok=True)
        for invalid in (diag + diag, diag.replace(" flags=1", ""), diag.replace("driver", "unknown")):
            window(self.path, data.replace(b, scan + service + invalid + b), online=False, args=args)
            self.check("corewlan")
        frames = ("[   50.000000]: [q8b-helper] pid=303 [q8b-net] diag=frames threads=23 sync=18 reply=1 "
                  "location=0 bluetooth=0 security=0 prefs=0 iokit=0 config=0 wifi=36\n")
        origin = ("[   50.010000]: [q8b-helper] pid=303 [q8b-net] diag=origin rpc "
                  "CoreWiFi -[CWFInterface scan:]\n")
        window(self.path, data.replace(b, scan + service + frames + origin + b), online=False, args=args)
        self.check("corewlan", ok=True)
        for invalid in (origin, frames + origin * 2, frames + origin.replace("rpc", "any")):
            window(self.path, data.replace(b, scan + service + invalid + b), online=False, args=args)
            self.check("corewlan")
        for bad in (service + service, service.replace("active=1", "active=0"),
                    service.replace("ieee=1", "ieee=0"), service.replace("enabled=1", "enabled=0"),
                    service.replace("sc_ok=1", "sc_ok=0"), scan.replace("rc=0 count=4", "rc=-5 count=0")):
            with self.subTest(service=bad):
                window(self.path, data.replace(b, bad + b), online=False, args=args)
                self.check("corewlan")
        for bad in (scan + scan, scan.replace("scan=1", "scan=2"), scan.replace("rc=0", "rc=-5")):
            with self.subTest(scan=bad):
                window(self.path, data.replace(b, bad + b), online=False, args=args)
                self.check("corewlan")
        for bad in ("", b.replace("64.1", "50.1"), b.replace("matches=1", "matches=2"),
                    b.replace("channels_ok=1", "channels_ok=0"), b.replace("power=1", "power=0"),
                    b.replace("cached=4", "cached=0"), b.replace("pid=303", "pid=304")):
            with self.subTest(row=bad):
                window(self.path, data.replace(b, bad), online=False, args=args)
                self.check("corewlan")

    def test_network_path_change_invalidates_old_probe_and_allows_immediate_retry(self):
        sequence = ONLINE + CHANGED
        window(self.path, messages().replace(ONLINE, sequence))
        self.check("online")
        self.check("peer", ok=True)
        fresh = ONLINE.replace("59.100000", "60.600000")
        window(self.path, messages().replace(ONLINE, sequence + fresh))
        self.assertIn("probes=1", self.check(ok=True))
        window(self.path, messages().replace(ONLINE, ONLINE + fresh))
        self.assertIn("probes=2", self.check(ok=True))
        for key in ("dhcp=1", "ipv4=1", "dns=0", "timeout=0", "online=0"):
            with self.subTest(key=key):
                invalid = CHANGED.replace(key, key[:-1] + ("0" if key[-1] == "1" else "1"))
                window(self.path, messages().replace(ONLINE, invalid + fresh))
                self.check("online")

    def test_dns_and_http_retry_need_fresh_success_after_timeout(self):
        fresh = ONLINE.replace("59.100000", "65.000000")
        for stage, dns in (("dns", 0), ("http", 1)):
            timeout = CHANGED.replace("path_changed", stage).replace("dns=0", f"dns={dns}")
            timeout = timeout.replace("timeout=0", "timeout=1")
            window(self.path, messages().replace(ONLINE, ONLINE + timeout))
            self.check("online")
            window(self.path, messages().replace(ONLINE, ONLINE + timeout + fresh))
            self.assertIn("probes=1", self.check("online", ok=True))
            invalid = timeout.replace("timeout=1", "timeout=2")
            window(self.path, messages().replace(ONLINE, invalid + fresh))
            self.check("online")

    def test_wpa2_requires_sustained_link_and_current_probe(self):
        for old, new in (("protected 1", "protected 0"), ("associated ch 36", "associated ch 44"),
                         ("4-way handshake", "no handshake"), ("link=1 ok=1", "link=1 ok=0"),
                         ("W6 Wi-Fi TX and RX active", "W6"), ("dhcp=1", "dhcp=0"), ("dns=1", "dns=0"),
                         ("ipv4=1", "ipv4=0"), ("http=200", "http=302"), ("content=1", "content=0"),
                         ("tx=106", "tx=0"), ("rx=374", "rx=20"), ("online=1", "online=0"),
                         (ONLINE, ONLINE+ONLINE), (ONLINE, ONLINE +
                          "[   61.000000]: [q8b-helper] pid=303 [q8b-net] stage=link dhcp=0 ipv4=0 dns=0 timeout=0 online=0\n")):
            with self.subTest(old=old):
                window(self.path, messages().replace(old, new))
                self.check("online")
        for old, new in (("state=5", "state=4"), ("result=0", "result=1"), ("link=1", "link=0"),
                         ("port=1", "port=0"), ("ptk=1", "ptk=0"), ("1/1/1/1", "1/1/0/1"),
                         ("ch=36", "ch=44"), ("joins=1", "joins=2")):
            with self.subTest(old=old):
                window(self.path, changes={60: slot(60).replace(old, new)})
                self.check("online")
        window(self.path, changes={i: slot(i).replace(f"freed={2*i-38}", "freed=0") for i in range(20, 61)})
        self.check("online")


if __name__ == "__main__":
    unittest.main()
