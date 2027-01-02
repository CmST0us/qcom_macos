"""用合成的 SHLOG001 和同轮回收文件回放 TC9563 有线验收入口。"""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
import runpy
import sys
import unittest
from unittest.mock import patch


VERIFY = Path(__file__).resolve().parent
with patch.object(sys, "path", [str(VERIFY), *sys.path]):
    import test_mt7925_radio_verify as replay
    main = runpy.run_path(str(VERIFY / "verify-tc9563-lan.py"))["main"]
    import tc9563_lan_verify

TAG = replay.TAG
ARGS = "q8b-lan=1 " + replay.ARGS
TRIAL = dict(replay.TRIAL, radio_lan=True, radio_stop_report=True, boot_args=ARGS)
STOP = f"Q8B {TAG} [q8b-lan] stop=1 ready=3 idle=3 master=0\n".encode()
BOOT = replay.BOOT_MESSAGES.partition("[   38.000000]")[0]
HELPER = "[q8b-helper] pid=303 "
ONLINE = ("stage=online iface=1 link=1 dhcp=1 ipv4=1 bound=1 dns=1 http=200 content=1 "
          "tx=106 rx=107 timeout=0 online=1")
LINK = ("stage=link iface=1 link=0 dhcp=0 ipv4=0 bound=0 dns=0 http=0 content=0 "
        "tx=0 rx=0 timeout=0 online=0")
DNS = ("stage=dns iface=1 link=1 dhcp=1 ipv4=1 bound=1 dns=0 http=0 content=0 "
       "tx=0 rx=0 timeout=1 online=0")
CHANGED = ("stage=path_changed iface=1 link=1 dhcp=1 ipv4=1 bound=0 dns=0 http=0 content=0 "
           "tx=0 rx=0 timeout=0 online=0")


def line(at, text):
    return f"[{at:12.6f}]: {text}\n"


def note(at, probes, *, errors=0, port=1, status=ONLINE):
    return line(at, f"{HELPER}[q8b-lan] port={port} {status} probes={probes} errors={errors}")


def mac(at, port=1):
    return line(at, f"[q8b-lan] mac={port} speed=1000 tx={2*at} rx={2*at+1} drop=0")


def freeze(log, key, begin, end, port=1):
    offset = int(key == "rx")
    for at in range(begin + 5, end + 1, 5):
        sample = mac(at, port)
        frozen = sample.replace(f"{key}={2*at+offset}", f"{key}={2*begin+offset}")
        log = log.replace(sample, frozen)
    return log


BRIDGE = line(18, "[q8b-lan] bridge=1 ports=2")
READY = line(19, "[q8b-lan] mac=1 ready=1")
START = line(38, "exec: pid 303 QcomMacosRadio")
MARK = line(38.1, HELPER + "[q8b-bt] helper=1")
EXIT = line(110.5, "exit: pid 303 QcomMacosRadio status 0")
FIRST = note(43, 1)
SECOND = note(104, 2)


def messages(port=1, *, reports=None, extra=(), start=38, exit_record=EXIT):
    if reports is None:
        reports = [note(43, 1, port=port), note(104, 2, port=port)]
    rows = [BRIDGE, line(19, f"[q8b-lan] mac={port} ready=1"),
            line(start, "exec: pid 303 QcomMacosRadio"), line(start + 0.1, HELPER + "[q8b-bt] helper=1"),
            *reports, *extra, exit_record]
    rows.extend(mac(at, port) for at in range(20, 131, 5))
    return BOOT + "".join(sorted(rows, key=lambda row: float(row[1:13])))


class LanReplayTests(unittest.TestCase):
    def setUp(self):
        replay.RadioReplayTests.setUp(self)
        replay.recovery(self.path, TRIAL)
        self.stop = self.path / "lan-stop.log"
        self.stop.write_bytes(STOP)

    def check(self, log=None, *, ok=False, port=None, tag=TAG, args=ARGS, **options):
        replay.window(self.path, messages() if log is None else log, args=args, online=False, **options)
        argv = ["--tag", tag]
        if port is not None:
            argv += ["--port", str(port)]
        output = StringIO()
        with redirect_stderr(output), redirect_stdout(output):
            result = main(argv)
        report = output.getvalue()
        self.assertEqual(result, 0 if ok else 1, report)
        self.assertIn("PASS" if ok else "FAIL", report)
        return report

    def test_default_and_explicit_ports_are_independent(self):
        other = [line(19.1, "[q8b-lan] mac=0 ready=1"), note(39, 0, port=0, status=LINK),
                 line(44, "[q8b-lan] mac=0 speed=0 tx=0 rx=0 drop=0"), note(105, 0, port=0, status=LINK)]
        log = messages(extra=other)
        report = self.check(log, ok=True)
        self.assertIn("TC9563 port=1 speed=1000", report)
        self.assertIn("bound=1 dns=1 http=200 content=1 probes=2 errors=0 stop=valid", report)
        self.check(log, port=0)
        self.check(messages(0), port=0, ok=True)
        self.check(messages(0), port=1)
        self.assertFalse((self.path / "display.png").exists())

    def test_port_and_tag_inputs(self):
        self.check(tag="../" + TAG)
        for port in ("2", "-1", "01", "any"):
            with self.subTest(port=port), redirect_stderr(StringIO()), self.assertRaises(SystemExit) as error:
                main(["--tag", TAG, "--port", port])
            self.assertEqual(error.exception.code, 2)
        for port in (True, None, 2, "1"):
            with self.assertRaises(ValueError):
                tc9563_lan_verify.verify(TAG, port)

    def test_requires_matching_trial_and_firmware_handoff(self):
        for trial in (replay.TRIAL, dict(TRIAL, radio_lan=1), dict(TRIAL, radio_lan=False),
                      dict(TRIAL, boot_args=replay.ARGS), dict(TRIAL, boot_args="q8b-lan=0 " + ARGS),
                      dict(TRIAL, boot_args="q8b-lan=1 " + ARGS), dict(TRIAL, tag=replay.OTHER),
                      dict(TRIAL, store_after="3"*64), dict(TRIAL, uart_ethernet=True)):
            with self.subTest(keys=trial.keys()):
                replay.recovery(self.path, trial)
                self.check(args=trial["boot_args"])
        replay.recovery(self.path, TRIAL)
        uefi = self.path / "XNU_PREBOOT.LOG"
        uefi.write_text(uefi.read_text().replace("q8b-lan=1", "q8b-lan=0"))
        self.check()

    def test_only_committed_records_and_same_clock_count(self):
        for options in (dict(resyncs=1), dict(state=1), dict(boot_id=1), dict(write_errors=1),
                        dict(changes={20: replay.slot(20, args=ARGS).replace(TAG, replay.OTHER)})):
            with self.subTest(keys=options.keys()):
                self.check(**options)
        self.check(messages().replace(SECOND, ""), tail=SECOND)
        self.check(messages().replace(BRIDGE, ""), tail=BRIDGE)
        self.check(messages() + f"build-tag={replay.OTHER}\n")
        self.check(messages() + mac(140))
        self.check(messages()[:-1], tail="\n")

    def test_bridge_registration_and_physical_counter_integrity(self):
        for old, new in ((BRIDGE, ""), (BRIDGE, BRIDGE * 2), ("ports=2", "ports=1"), (READY, ""),
                         (READY, READY * 2), (READY, READY.replace("mac=1", "mac=0")),
                         (READY, READY.replace("ready=1", "ready=0")), (BRIDGE + READY, READY + BRIDGE),
                         (mac(55), mac(55) * 2), ("tx=110 ", "tx=99 "), ("rx=111 ", "rx=1 "),
                         ("tx=110 ", "tx=0110 "), ("rx=111 ", "rx=111 rx=111 "),
                         (mac(55), mac(55).replace("drop=0", "drop=1")),
                         (mac(55), mac(55).replace("speed=1000", "speed=0")),
                         (mac(130), mac(130).replace("speed=1000", "speed=0")),
                         (mac(130), mac(130).replace("speed=1000", "speed=999")),
                         (mac(75) + mac(80), ""), (mac(125) + mac(130), "")):
            with self.subTest(old=old, new=new):
                self.assertEqual(messages().count(old), 1)
                self.check(messages().replace(old, new))
        late_bridge = line(19.5, "[q8b-lan] bridge=1 ports=2")
        self.check(messages().replace(BRIDGE, "").replace(READY, READY + late_bridge))

    def test_carrier_and_probe_gaps_use_the_logged_microseconds(self):
        log = messages().replace(mac(60), "").replace("55.000000", "55.000003")
        self.check(log.replace("65.000000", "65.000003"), ok=True)
        self.check(log.replace("65.000000", "65.000004"))

        # 超过 128 秒时，浮点时间相减可能将正好 72 秒判为超时。
        notes = [(57.000006, FIRST.partition(HELPER)[2].strip()),
                 (129.000006, SECOND.partition(HELPER)[2].strip())]
        tc9563_lan_verify._probes(notes, 1, 132, 38.1)
        notes[1] = (129.000007, notes[1][1])
        with self.assertRaises(ValueError):
            tc9563_lan_verify._probes(notes, 1, 132, 38.1)

    def test_mac_reconfiguration_requires_two_new_successes(self):
        for change, ok in ((35, True), (55, False), (115, False)):
            with self.subTest(change=change):
                log = messages()
                for at in range(change, 131, 5):
                    log = log.replace(mac(at), mac(at).replace("speed=1000", "speed=100"))
                self.check(log, ok=ok)

    def test_physical_counters_have_the_driver_width(self):
        for key, value in (("tx", 260), ("rx", 261), ("drop", 0)):
            with self.subTest(key=key):
                field = f"{key}={value}"
                for limit, ok in ((2**32, True), (2**64 - 1, True), (2**64, False)):
                    last = mac(130).replace(field, f"{key}={limit}")
                    self.check(messages().replace(mac(130), last), ok=ok)

    def test_each_probe_requires_distinct_physical_tx_and_rx_on_its_port(self):
        for port in (0, 1):
            other = [line(19.1, f"[q8b-lan] mac={1-port} ready=1")]
            other.extend(mac(at, 1-port) for at in range(20, 131, 5))
            for key in ("tx", "rx"):
                for end in (45, 105):
                    with self.subTest(port=port, key=key, end=end):
                        log = messages(port, extra=other)
                        self.check(freeze(log, key, end - 15, end, port), port=port)
        self.check(messages(reports=[FIRST, note(44, 2)]))

    def test_old_frames_cannot_supply_the_current_probe(self):
        # 只在启动、失败、换路或下次轮询到期前增长，直到成功报告后的第一个样本仍未增加。
        failed = [note(41, 1, errors=1, status=DNS), note(44, 2, errors=1), note(105, 3, errors=1)]
        changed = [FIRST, note(48, 1, status=CHANGED), note(48.1, 2), note(104, 3)]
        for reports, begin, end in (([FIRST, SECOND], 35, 45), (failed, 40, 45), (changed, 45, 50),
                                    ([FIRST, note(92.2, 2)], 90, 95)):
            log = messages(reports=reports)
            self.check(log, ok=True)
            for key in ("tx", "rx"):
                with self.subTest(key=key, begin=begin):
                    self.assertIn("TX/RX", self.check(freeze(log, key, begin, end)))

        # 慢探测的收发可以早于完成前的最后一次 MAC 采样。
        slow = messages(reports=[FIRST, note(102, 2)])
        self.check(freeze(freeze(slow, "tx", 95, 105), "rx", 95, 105), ok=True)

    def test_recheck_applies_to_both_retained_probes(self):
        reports = [note(21, 1), note(70.2, 2), note(119.3, 3)]
        log = messages(start=19.5, reports=reports, exit_record=line(119.5, "exit: pid 303 QcomMacosRadio status 0"))
        self.check(log, ok=True)
        self.check(freeze(log, "tx", 70, 75))
        self.check(messages(reports=[FIRST, note(91.5, 2)]))
        self.check(messages(reports=[FIRST, note(92, 2)]), ok=True)

    def test_helper_identity_lifetime_and_source(self):
        for old, new in ((START, ""), (MARK, ""), (EXIT, ""), (START, START * 2), (MARK, MARK * 2),
                         (EXIT, EXIT.replace("303", "304")), (EXIT, EXIT.replace("status 0", "status 1")),
                         (SECOND, SECOND.replace("pid=303", "pid=304")), (FIRST, FIRST.replace(HELPER, "")),
                         (FIRST, FIRST.replace("43.000000", "37.000000")),
                         (FIRST, FIRST.replace("43.000000", "104.000000")),
                         (SECOND, SECOND.replace("port=1", "port=0")),
                         (SECOND, SECOND.replace("[q8b-lan]", "[q8b-net]")),
                         (SECOND, SECOND.replace("[q8b-lan]", "[q8b-lan] [q8b-lan]"))):
            with self.subTest(old=old, new=new):
                self.check(messages().replace(old, new))
        self.check(messages(reports=[note(38.05, 1), SECOND]))
        self.check(messages(reports=[FIRST, note(111, 2)]))
        self.check(messages(extra=[line(38.2, HELPER + "[q8b-net] lan_thread=2")]))

    def test_preload_process_cannot_supply_observer_probes(self):
        args = "q8b-wmt=1 vmm-hide=bluetoothd " + ARGS
        trial = dict(TRIAL, radio_hardware=True, radio_bt_transport="usb", radio_bt_auto=True,
                     radio_wmt_only=True, radio_preload=True, boot_args=args)
        replay.recovery(self.path, trial)
        loader = "[q8b-helper] pid=5 "
        log = messages(extra=[
            line(18.1, "exec: pid 5 QcomMacosRadio"), line(18.2, loader + "[q8b-bt] preload=1"),
            line(18.3, loader + "[q8b-btusb] interfaces=7 matches=1 valid=1"),
            line(18.4, loader + "[q8b-btusb] interrupt=0"),
            line(22.1, loader + "[q8b-btusb] " + replay.FIRMWARE.replace("resets=1", "resets=0")),
            line(22.2, loader + "[q8b-btusb] load=1 rc=0"), line(22.3, "[q8b-bt] match=external"),
            line(22.4, loader + "[q8b-bt] system=handoff owner=0 rc=0 wmt=1"),
            line(22.5, "exit: pid 5 QcomMacosRadio status 0"), line(39, HELPER + "[q8b-bt] system=preload rc=0"),
        ])
        self.check(log, args=args, ok=True)
        self.check(log.replace(FIRST, FIRST.replace(HELPER, loader)), args=args)

    def test_relay_only_the_network_observer_can_report_lan(self):
        args = "vmm-hide=bluetoothd bt-transport-override=1 " + ARGS
        trial = dict(TRIAL, radio_hardware=True, radio_bt_transport="h4", radio_h4_reopen=True,
                     radio_h4_relay=True, boot_args=args)
        replay.recovery(self.path, trial)
        log = messages(extra=[line(18.2, "exec: pid 5 QcomMacosRadio"), line(18.3, "[q8b-helper] pid=5 [q8b-bt] relay=1"),
                              line(39, HELPER + "[q8b-bt] system=relay rc=0"),
                              line(106.2, "exit: pid 5 QcomMacosRadio status 0")])
        self.check(log, args=args, ok=True)
        self.check(log.replace(FIRST, FIRST.replace("pid=303", "pid=5")), args=args)

    def test_success_fields_are_exact_and_private(self):
        for old, new in (("stage=online", "stage=unknown"), ("iface=1", "iface=0"), ("link=1", "link=0"),
                         ("dhcp=1", "dhcp=0"), ("ipv4=1", "ipv4=0"), ("bound=1", "bound=0"),
                         ("dns=1", "dns=0"), ("http=200", "http=302"), ("content=1", "content=0"),
                         ("tx=106", "tx=105"), ("rx=107", "rx=84"), ("rx=107", "rx=8193"),
                         ("timeout=0", "timeout=1"), ("online=1", "online=0"), ("probes=2", "probes=1"),
                         ("probes=2", "probes=3"), ("probes=2", "probes=4294967296"), ("errors=0", "errors=1"),
                         ("bound=1", "bound=1 bound=1"), ("dns=1 ", ""), ("port=1", "port=2"),
                         ("errors=0", "errors=0 extra=private-value")):
            with self.subTest(old=old, new=new):
                report = self.check(messages().replace(SECOND, SECOND.replace(old, new)))
                self.assertNotIn("private-value", report)

    def test_waiting_for_interface_carrier_and_lease(self):
        interface = LINK.replace("stage=link iface=1", "stage=interface iface=0")
        ipv4 = LINK.replace("stage=link", "stage=ipv4").replace("link=0", "link=1")
        dhcp = ipv4.replace("stage=ipv4", "stage=dhcp").replace("ipv4=0", "ipv4=1")
        resolver = dhcp.replace("stage=dhcp", "stage=resolver").replace("dhcp=0", "dhcp=1")
        waiting = [note(38.5 + n, 0, status=status)
                   for n, status in enumerate((interface, LINK, ipv4, dhcp, resolver))]
        log = messages(extra=waiting).replace(mac(35), mac(35).replace("speed=1000", "speed=0"))
        self.check(log, ok=True)
        self.check(log.replace(resolver, resolver.replace("bound=0", "bound=1")))
        self.check(log.replace(dhcp, dhcp.replace("timeout=0", "timeout=1")))

    def test_failure_and_path_change_require_two_new_successes(self):
        http = DNS.replace("stage=dns", "stage=http").replace("dns=0", "dns=1")
        content = http.replace("stage=http", "stage=content").replace("timeout=1", "timeout=0")
        for status in (DNS, CHANGED, LINK, http, content):
            with self.subTest(status=status):
                failure = note(41, 1, errors=1, status=status)
                recovered = [failure, note(44, 2, errors=1), note(105, 3, errors=1)]
                self.check(messages(reports=recovered), ok=True)
                self.check(messages(reports=[failure, note(44, 2, errors=1), note(105, 3)]))
                self.check(messages(extra=[note(107, 3, errors=1, status=status)]))
                self.check(messages(reports=[FIRST, note(50, 2, errors=1, status=status), note(104, 3, errors=1)]))
        self.check(messages(reports=[FIRST, SECOND, note(106, 2, status=LINK)]))
        self.check(messages(reports=[FIRST]))
        self.check(messages(start=21, reports=[note(24, 1), note(36, 2)]))
        self.check(messages(start=21, reports=[note(24, 1), SECOND]))

    def test_poll_change_breaks_the_streak_without_counting_a_probe(self):
        old = [note(39, 1, errors=1, status=DNS), note(43, 2, errors=1), note(45, 0, port=0, status=LINK)]
        change = note(48, 2, errors=1, status=CHANGED)
        self.check(messages(reports=[*old, change, note(104, 3, errors=1)]))
        recovered = [*old, change, note(48.1, 3, errors=1), note(104, 4, errors=1)]
        self.assertIn("probes=4 errors=1", self.check(messages(reports=recovered), ok=True))
        self.check(messages(reports=[*recovered, note(106, 4, errors=1, status=CHANGED)]))

        # 探测过程中换路，探测数和失败数各加一。
        failed = note(48, 3, errors=2, status=CHANGED)
        self.check(messages(reports=[*old, failed, note(48.1, 4, errors=2), note(104, 5, errors=2)]), ok=True)

    def test_path_change_requires_consistent_predecessor_and_counters(self):
        # 后续两次成功也不能掩盖前序状态或计数错误。
        for previous, probes, errors in (
            ([], 0, 0),
            ([note(39, 1, port=0)], 0, 0),
            ([note(39, 1), note(40, 1, status=LINK)], 1, 0),
            ([note(39, 1), note(40, 1, status=CHANGED)], 1, 0),
            ([note(39, 1, errors=1, status=DNS)], 1, 1),
            ([note(39, 1)], 1, 1),
            ([note(39, 1)], 2, 0),
            ([note(39, 1)], 3, 2),
        ):
            with self.subTest(previous=previous, probes=probes, errors=errors):
                change = note(41, probes, errors=errors, status=CHANGED)
                recovered = [note(44, probes + 1, errors=errors), note(105, probes + 2, errors=errors)]
                self.check(messages(reports=[*previous, change, *recovered]))

    def test_stop_requires_exact_same_boot_and_matching_port_masks(self):
        self.stop.unlink()
        self.check()
        copy = self.path / "copy.log"
        copy.write_bytes(STOP)
        self.stop.symlink_to(copy.name)
        self.check()
        self.stop.unlink()
        for raw in (b"", STOP[:-1], STOP + STOP, STOP.replace(b"\n", b"\r\n"), STOP + b" ",
                    STOP.replace(TAG.encode(), replay.OTHER.encode()), STOP.replace(b"stop=1", b"stop=0"),
                    STOP.replace(b"master=0", b"master=1"), STOP.replace(b"idle=3", b"idle=2"),
                    STOP.replace(b"=3", b"=1"), STOP.replace(b"=3", b"=7"), STOP.replace(b"=3", b"=03")):
            with self.subTest(raw=raw):
                self.stop.write_bytes(raw)
                self.assertIn("lan-stop.log", self.check())
        for port in (0, 1):
            self.stop.write_bytes(STOP.replace(b"=3", f"={1 << port}".encode()))
            self.check(messages(port), port=port, ok=True)
            self.check(messages(1-port), port=1-port)

    def test_stop_must_cover_both_registered_ports_even_when_one_is_unplugged(self):
        for port in (0, 1):
            with self.subTest(port=port):
                other = line(19.1, f"[q8b-lan] mac={1-port} ready=1")
                log = messages(port, extra=[other])
                self.stop.write_bytes(STOP)
                self.check(log, port=port, ok=True)
                self.stop.write_bytes(STOP.replace(b"=3", f"={1 << port}".encode()))
                self.assertIn("lan-stop.log", self.check(log, port=port))


if __name__ == "__main__":
    unittest.main()
