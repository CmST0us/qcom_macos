"""Replay the system Bluetooth goals through the M6 CLI with synthetic RAM captures."""
import unittest

import test_mt7925_radio_verify as replay


HARDWARE = dict(replay.TRIAL, radio_hardware=True, radio_stop_report=True)
USB = dict(HARDWARE, radio_bt_transport="usb",
           boot_args="vmm-hide=bluetoothd bt-transport-override=0 " + replay.ARGS)
LOAD = dict(USB, radio_wmt_only=True, boot_args="q8b-wmt=1 " + USB["boot_args"])
PRELOAD = dict(LOAD, radio_preload=True)
H4 = dict(HARDWARE, radio_bt_transport="h4",
          boot_args="vmm-hide=bluetoothd bt-transport-override=1 " + replay.ARGS)
H4_CURRENT = dict(H4, radio_h4_reopen=True)
MODES = (("load", LOAD), ("h4", H4))


def note(at, text, channel="bt"):
    return f"[{at:12.6f}]: [q8b-helper] pid=303 [q8b-{channel}] {text}\n"


WMT_FIRMWARE = replay.FIRMWARE.replace("resets=1 versions=1", "resets=0 versions=0")
WARM = "queries=0 sections=0 skipped=0 blocks=0 bytes=0 retries=0 warm=1"
DAEMON = "[   24.150000]: exec: pid 97 bluetoothd\n"
FIRST_INTERFACE = note(38.18, "interfaces=7 matches=1 valid=1", "btusb")
FIRST_INTERRUPT = note(38.2, "interrupt=0", "btusb")
LOADED = note(48.201, "load=1 rc=0", "btusb")
HANDOFF = note(48.3, "system=handoff owner=0 rc=0 wmt=1")
USB942 = ("[   22.220000]: [q8b-helper] pid=5 [q8b-bt] system=usb942 rc=0 step=15 usb=0 "
          "cleanup=0 reset=1 version=1 hci=13 vendor=70")
SCO_PROBE = USB942 + " commands=1 idle=8 active=8 max_ms=5\n"
SECOND_INTERFACE = note(48.1, "interfaces=7 matches=1 valid=1", "btusb")
SECOND_INTERRUPT = note(48.11, "interrupt=0", "btusb")
REOPEN = note(48.12, "system=reopen rc=0")
RESUME = note(48.16, "system=resume rc=0 stage=version")
H4_REOPEN = SECOND_INTERFACE + SECOND_INTERRUPT + REOPEN + RESUME
RECIPIENT = note(48.17, "system=recipient device_ms=19 ep0=0 rc=0 intf_ms=5")
LEGACY = note(48.18, "system=legacy ep0=0 rc=0 ms=2")
H4_SETUP = H4_REOPEN + RECIPIENT + LEGACY
ADDRESS = note(48.22, "system=address rc=0")
START = note(48.3, "system=h4 rc=0 hci=13 vendor=70")
COMMANDS = ((49.0, "h4 opcode=0x0c03"), (49.2, "h4 opcode=0x1001"))
EXCHANGE = "".join(note(at, op) + note(at + 0.1, op + " status=0x00") for at, op in COMMANDS)
TRANSFER = note(106.001, "h4 rc=0 commands=2 events=2 acl_in=0 acl_out=0")
CLOSE = note(106.1, "system=h4_close rc=0")
TAKEOVER = note(66.4, "system=takeover samples=20 matched=20 interfaces=20 device=18 interface=18 "
                       "tool=0 other=0 owned=18 first_ms=500 last_ms=18000 device_ms=500 interface_ms=500 "
                       "drops=0 first_drop_ms=0")
BRIDGED = note(66.4, "system=takeover samples=20 matched=20 interfaces=20 device=0 interface=0 "
                      "tool=0 other=20 owned=0 first_ms=0 last_ms=0 device_ms=0 interface_ms=0 "
                      "drops=0 first_drop_ms=0")
BM3 = note(71.1, "system=bm3_usb open=0 config=0 start=0 control=0 interrupt=0 bulk=0 init=0 other=0 "
                 "restart=0 pid_changes=0 timeout=0 stall=0 no_response=0 exclusive=0")
EXIT = "[  110.500000]: exit: pid 303 QcomMacosRadio status 0\n"


def messages(mode, *, network="", reopen=""):
    h4 = mode == "h4"
    firmware = note(48.2, replay.FIRMWARE if h4 else WMT_FIRMWARE, "btusb")
    init = START + EXCHANGE if h4 else LOADED + HANDOFF
    if h4 and reopen:
        init = ADDRESS + init
    transport = "usb=0 uart=1 owner=0" if h4 else "usb=1 uart=0 owner=1"
    profiler = note(70, "system=profiler rc=0 controller=1 on=1 off=0 " + transport)
    stack = note(71, f"system=log valid=1 count=52 vm=0 virtual=0 usb={int(not h4)} h4={int(h4)} "
                     f"found={int(not h4)} absent=0 unsupported=0 open=1 serial={int(h4)} ready=1 failed=0")
    boot = replay.BOOT_MESSAGES.replace("[   38.000000]", DAEMON + "[   38.000000]")
    return (boot + reopen + firmware + init + network + (BRIDGED if h4 else TAKEOVER) + profiler + stack + BM3
            + (TRANSFER + CLOSE if h4 else "") + EXIT)


def preload_messages(probe="", *, network="", loaded=22.21):
    early = ("[   18.000000]: exec: pid 5 QcomMacosRadio\n"
             "[   18.010000]: [q8b-helper] pid=5 [q8b-bt] preload=1\n"
             "[   18.050000]: [q8b-helper] pid=5 [q8b-btusb] interfaces=7 matches=1 valid=1\n"
             "[   18.060000]: [q8b-helper] pid=5 [q8b-btusb] interrupt=0\n"
             f"[{loaded - 0.01:12.6f}]: [q8b-helper] pid=5 [q8b-btusb] {WMT_FIRMWARE}\n"
             f"[{loaded:12.6f}]: [q8b-helper] pid=5 [q8b-btusb] load=1 rc=0\n"
             f"{probe}"
             "[   22.230000]: [q8b-helper] pid=5 [q8b-bt] system=handoff owner=0 rc=0 wmt=1\n"
             "[   22.250000]: exit: pid 5 QcomMacosRadio status 0\n")
    before, _, late = messages("load", network=network).partition(DAEMON + "[   38.000000]: exec:")
    observer = "[   38.000000]: exec:" + late.split("[   38.180000]", 1)[0]
    return before + early + DAEMON + observer + note(39, "system=preload rc=0") + late.partition(HANDOFF)[2]


class SystemBluetoothReplayTests(unittest.TestCase):
    # Reuse the patched capture root and CLI assertions without inheriting the probe tests.
    setUp = replay.RadioReplayTests.setUp
    check = replay.RadioReplayTests.check

    def capture(self, trial, log, *, online=False, **window_options):
        replay.recovery(self.path, trial)
        replay.window(self.path, log, args=trial["boot_args"], online=online, **window_options)
        stop = replay.radio_row(120, online).replace("stage=7", "stage=8")
        (self.path / "radio-stop.log").write_text(f"Q8B {replay.TAG} {stop}")

    def reject_changes(self, trial, log, changes):
        mode = "load" if trial.get("radio_wmt_only") else trial["radio_bt_transport"]
        for old, new in changes:
            with self.subTest(mode=mode, old=old, new=new):
                self.assertEqual(log.count(old), 1)
                self.capture(trial, log.replace(old, new))
                self.assertIn("BLE board=invalid", self.check("system"))

    def test_system_and_system_online(self):
        for mode, trial in MODES:
            for online in (False, True):
                with self.subTest(mode=mode, online=online):
                    network = replay.JOIN + replay.ONLINE if online else ""
                    self.capture(trial, messages(mode, network=network), online=online)
                    report = self.check("system", ok=True)
                    transport = "usb=0 uart=1 owner=0" if mode == "h4" else "usb=1 uart=0 owner=1"
                    self.assertIn("controller=1 on=1 " + transport, report)
                    self.assertIn("stop=valid", report)
                    report = self.check("system-online", ok=online)
                    self.assertEqual("[MT7925 WPA2]" in report, online)
                    (self.path / "radio-stop.log").unlink()
                    self.assertIn("radio-stop.log", self.check("system-online" if online else "system"))

    def test_early_h4_pump_has_a_separate_observer(self):
        trial = dict(H4, radio_h4_reopen=True, radio_h4_relay=True)
        def pump(text):
            return text.replace("pid=303 ", "pid=5 ")

        log = messages("h4", reopen=H4_SETUP, network=replay.JOIN + replay.ONLINE)
        setup = FIRST_INTERFACE + FIRST_INTERRUPT + H4_SETUP + note(48.2, replay.FIRMWARE, "btusb") + ADDRESS + START
        self.assertIn(setup, log)
        early = ("[   18.000000]: exec: pid 5 QcomMacosRadio\n" + pump(note(18.01, "relay=1"))
                 + pump(setup.replace("[   38.", "[   18.").replace("[   48.", "[   22.")))
        ack = note(38.5, "system=relay rc=0")
        done = "[  106.200000]: exit: pid 5 QcomMacosRadio status 0\n"
        log = log.replace(DAEMON, early + DAEMON).replace(setup, ack).replace(EXCHANGE, pump(EXCHANGE))
        log = log.replace(TRANSFER + CLOSE, pump(TRANSFER + CLOSE) + done)
        self.capture(trial, log, online=True)
        self.check("system-online", ok=True)
        for old, new in ((ack, ""), (ack, pump(ack)), (done, ""), (pump(EXCHANGE), EXCHANGE),
                         (done, done.replace("status 0", "status 0x300")), ("relay=1", "helper=1"),
                         ("pid 5 QcomMacosRadio", "pid 303 QcomMacosRadio")):
            with self.subTest(old=old):
                self.capture(trial, log.replace(old, new), online=True)
                self.check("system-online")

    def test_preload_finishes_before_daemon_and_observer(self):
        trial = PRELOAD
        log = preload_messages()
        self.capture(trial, log)
        self.check("system", ok=True)
        probe = USB942 + "\n"
        probed = preload_messages(probe)
        self.capture(trial, probed)
        self.check("system", ok=True)
        extended = USB942 + " commands=1\n"
        self.capture(trial, probed.replace(probe, extended))
        self.check("system", ok=True)
        for entry in (probe + probe, probe.replace("22.220000", "22.200000"),
                      extended.replace("commands=1", "commands=0"), extended.replace("commands=1", "commands=2"),
                      extended.replace("step=15", "step=18"),
                      probe.replace("cleanup=0", "cleanup=1"), probe.replace("pid=5", "pid=303"),
                      probe.replace("reset=1", "reset=0"), probe.replace("vendor=70", "vendor=1")):
            self.capture(trial, probed.replace(probe, entry))
            self.check("system")
        automatic = dict(trial, radio_bt_auto=True,
                         boot_args=trial["boot_args"].replace("bt-transport-override=0 ", ""))
        auto_log = log.replace(note(39, "system=preload rc=0"),
                               note(39, "system=preload rc=0") + note(39.01, "system=auto rc=0"))
        match = "[   22.220000]: [q8b-bt] match=external\n"
        self.capture(automatic, auto_log)
        self.check("system")
        auto_log = auto_log.replace("[   22.230000]", match + "[   22.230000]")
        self.capture(automatic, auto_log)
        self.check("system", ok=True)
        for marker in (match + match, match.replace("external", "external invalid")):
            self.capture(automatic, auto_log.replace(match, marker))
            self.check("system")
        self.capture(trial, auto_log)
        self.check("system")
        self.capture(automatic, log)
        self.check("system")
        self.capture(LOAD, log)
        self.check("system")
        for old, new in (("24.150000", "22.220000"), ("pid 97 bluetoothd", "pid 97 other"),
                         ("pid=5 [q8b-bt] preload", "pid=303 [q8b-bt] preload"),
                         ("exit: pid 5 QcomMacosRadio status 0", "exit: pid 5 QcomMacosRadio status 0x300"),
                         ("system=preload rc=0", "system=preload rc=-6"),
                         ("system=handoff owner=0", "system=handoff owner=1"),
                         ("preload=1", "helper=1")):
            with self.subTest(field=old):
                self.capture(trial, log.replace(old, new))
                self.check("system")

    def test_usb942_sco_success_requires_two_complete_passes(self):
        log = preload_messages(SCO_PROBE)
        self.capture(PRELOAD, log)
        self.assertIn("controller=1 on=1 usb=1", self.check("system", ok=True))
        zero = SCO_PROBE.replace("max_ms=5", "max_ms=0")
        self.capture(PRELOAD, preload_messages(zero, network=replay.JOIN + replay.ONLINE), online=True)
        self.check("system-online", ok=True)
        slow = preload_messages(SCO_PROBE.replace("max_ms=5", "max_ms=2999"), loaded=19.221)
        self.capture(PRELOAD, slow)
        self.check("system", ok=True)
        self.reject_changes(PRELOAD, slow, (("max_ms=2999", "max_ms=3000"), ("max_ms=2999", "max_ms=3001")))
        self.reject_changes(PRELOAD, log, (
            ("rc=0 step=15", "rc=-5 step=15"), ("step=15", "step=25"), ("step=15 usb=0", "step=15 usb=1"),
            ("cleanup=0", "cleanup=-60"), ("reset=1", "reset=0"), ("version=1", "version=0"),
            ("hci=13", "hci=12"), ("vendor=70", "vendor=71"), ("commands=1", "commands=0"),
            (" commands=1", ""), (" idle=8", ""), (" active=8", ""), (" max_ms=5", ""),
            ("idle=8 active=8", "active=8 idle=8"), ("active=8", "active=8 active=8"),
            ("idle=8", "idle=7"), ("idle=8", "idle=9"), ("active=8", "active=7"), ("active=8", "active=9"),
            ("max_ms=5", "max_ms=-1"), ("max_ms=5", "max_ms=4294967296"),
            ("22.220000", "22.210000"), ("22.220000", "22.230000"), (SCO_PROBE, SCO_PROBE * 2),
            (TAKEOVER, ""), ("controller=1", "controller=0"), ("ready=1 failed=0", "ready=0 failed=1"),
        ))

    def test_usb942_sco_failed_probe_must_match_progress_and_drain(self):
        # A failed but drained diagnostic permits an independently verified system takeover.
        for step, idle, active, duration in ((19, 0, 0, 0), (20, 0, 0, 0), (21, 0, 0, 0),
                                             (22, 0, 0, 2), (23, 4, 0, 3), (24, 8, 0, 4), (25, 8, 6, 5)):
            with self.subTest(step=step):
                probe = USB942.replace("rc=0 step=15", f"rc=-5 step={step}")
                probe += f" commands=1 idle={idle} active={active} max_ms={duration}\n"
                self.capture(PRELOAD, preload_messages(probe))
                report = self.check("system", ok=True)
                self.assertIn(f"usb942 rc=-5 step={step} ", report)
        # Trial 179 timed out with seven confirmed active selections and a 65 ms maximum.
        failed = USB942.replace("rc=0 step=15", "rc=-60 step=25") + " commands=1 idle=8 active=7 max_ms=65\n"
        log = preload_messages(failed, loaded=20.65)
        self.capture(PRELOAD, log)
        report = self.check("system", ok=True)
        self.assertIn("usb942 rc=-60 step=25 ", report)
        self.assertIn("idle=8 active=7 max_ms=65", report)
        self.capture(PRELOAD, log.replace("cleanup=0", "cleanup=-60"))
        self.assertIn("未确认管道排空", self.check("system"))
        self.reject_changes(PRELOAD, log, (
            ("commands=1", "commands=0"), ("idle=8", "idle=7"), ("rc=-60", "rc=-2147483649"),
            ("active=7", "active=9"), ("rc=-60", "rc=5"), ("rc=-60", "rc=0"), ("step=25", "step=26"),
            ("step=25", "step=24"), ("step=25", "step=23"), ("step=25", "step=22"),
            ("step=25", "step=21"), ("step=25", "step=18"), ("step=25", "step=14"),
            (" idle=8 active=7 max_ms=65", ""), ("controller=1", "controller=0"),
        ))

    def test_usb942_command_failure_predates_both_sco_passes(self):
        probe = USB942.replace("rc=0 step=15", "rc=-60 step=18") + " commands=0"
        for suffix in ("", " idle=0 active=0 max_ms=0"):
            with self.subTest(suffix=suffix):
                self.capture(PRELOAD, preload_messages(probe + suffix + "\n"))
                self.assertIn("usb942 rc=-60 step=18 ", self.check("system", ok=True))
        self.reject_changes(PRELOAD, preload_messages(probe + " idle=0 active=0 max_ms=0\n"), (
            ("commands=0", "commands=1"), ("idle=0", "idle=1"), ("active=0", "active=1"),
            ("max_ms=0", "max_ms=1"), ("step=18", "step=19"),
        ))

    def test_load_requires_wmt_manifest_boot_flag_and_usb_handoff(self):
        log = messages("load")
        for trial in (replay.TRIAL, USB, H4, dict(USB, boot_args=LOAD["boot_args"]),
                      dict(LOAD, boot_args=USB["boot_args"]), dict(LOAD, radio_wmt_only=1),
                      dict(LOAD, radio_bt_transport="h4"), dict(LOAD, radio_stop_report=False)):
            with self.subTest(args=trial["boot_args"], wmt=trial.get("radio_wmt_only")):
                self.capture(trial, log)
                self.check("system")
        claimed = log.replace("handoff owner=0", "handoff owner=1")
        self.capture(LOAD, claimed.replace(TAKEOVER, TAKEOVER.replace("=18 ", "=20 ")))
        self.check("system", ok=True)
        self.capture(LOAD, claimed)
        self.assertIn("BLE board=invalid", self.check("system"))
        self.reject_changes(LOAD, log, (
            (LOADED, ""), ("load=1 rc=0", "load=0 rc=-5"), (HANDOFF, ""),
            ("owner=0 rc=0 wmt=1", "owner=0 rc=-5 wmt=1"), ("wmt=1", "wmt=0"),
            ("usb=1 uart=0 owner=1", "usb=1 uart=0 owner=0"),
        ))

    def test_firmware_counters_and_order_match_the_selected_transport(self):
        for mode, trial in MODES:
            h4 = mode == "h4"
            cold = replay.FIRMWARE if h4 else WMT_FIRMWARE
            warm = WARM + (" resets=1 versions=2" if h4 else " resets=0 versions=0")
            log = messages(mode)
            with self.subTest(mode=mode, warm=True):
                self.capture(trial, log.replace(cold, warm))
                self.check("system", ok=True)
            # Keep timestamps monotonic while moving the handoff/start ahead of firmware.
            firmware = note(48.2, cold, "btusb")
            ready = START if h4 else HANDOFF
            early = ready.replace("48.300000", "48.100000")
            premature = log.replace(ready, "").replace(firmware, early + firmware)
            with self.subTest(mode=mode, early=True):
                self.capture(trial, premature)
                self.assertIn("BLE board=invalid", self.check("system"))
            self.reject_changes(trial, log, (
                ("matches=1 valid=1", "matches=2 valid=1"), (FIRST_INTERRUPT, note(38.2, "interrupt=-5", "btusb")),
                (firmware, ""), ("48.200000", "38.200000"), ("bytes=447872", "bytes=447871"),
                ("retries=0", "retries=1"), ("warm=0", "warm=1"),
                (cold, WMT_FIRMWARE if h4 else replay.FIRMWARE),
            ))

    def test_controller_and_stack_must_be_on_and_agree_with_transport(self):
        for mode, trial in MODES:
            log = messages(mode)
            profiler = next(line for line in log.splitlines(keepends=True) if "system=profiler " in line)
            stack = next(line for line in log.splitlines(keepends=True) if "system=log " in line)
            port = "usb=0 uart=1" if mode == "h4" else "usb=1 uart=0"
            transport = "usb=0 h4=1" if mode == "h4" else "usb=1 h4=0"
            self.reject_changes(trial, log, (
                (profiler, ""), (profiler, profiler + profiler), ("controller=1", "controller=0"),
                ("on=1 off=0", "on=0 off=1"), ("on=1 off=0", "on=1 off=1"),
                (port, "usb=0 uart=0"), (port, "usb=1 uart=1"),
                (stack, ""), (stack, stack + stack), ("valid=1 count=", "valid=0 count="),
                ("vm=0", "vm=1"), ("virtual=0", "virtual=1"), (transport, "usb=0 h4=0"),
                ("ready=1 failed=0", "ready=0 failed=0"), ("failed=0", "failed=1"),
                (EXIT, EXIT.replace("status 0", "status 0x300")),
            ))

    def test_daemon_lifetime_covers_the_observer_and_the_rest_of_the_trial(self):
        crash = "[   70.500000]: exit: pid 97 bluetoothd status 0xb reason 3:11 flags 0\n"
        restart = "[   70.600000]: exec: pid 99 bluetoothd\n"
        for mode, trial in MODES:
            log = messages(mode)
            stack = next(line for line in log.splitlines(keepends=True) if "system=log " in line)
            self.reject_changes(trial, log, (
                (DAEMON, ""), (DAEMON, DAEMON + DAEMON), ("pid 97 bluetoothd", "pid 303 bluetoothd"),
                (stack, crash + stack), (stack, restart + stack),
                (stack, crash + restart + stack), (stack, crash.replace("0xb", "0") + stack),
                (EXIT, crash.replace("70.500000", "108.500000") + EXIT),
                (EXIT, EXIT + crash.replace("70.500000", "115.500000")),
                (BM3, ""), (BM3, BM3 + BM3), ("pid_changes=0", "pid_changes=1"),
                ("restart=0", "restart=1"), ("control=0", "control=1"),
            ))
            self.capture(trial, log, tail=crash)
            self.check("system", ok=True)
            self.capture(trial, log.replace(DAEMON, "").replace(stack, restart + stack))
            self.check("system")
            online = messages(mode, network=replay.JOIN + replay.ONLINE)
            self.capture(trial, online.replace(stack, crash + stack), online=True)
            self.assertIn("BLE board=invalid", self.check("system-online"))

    def test_observation_requires_the_card_and_continuous_usb_ownership(self):
        for mode, trial, sample in (("load", LOAD, TAKEOVER), ("h4", H4, BRIDGED)):
            self.reject_changes(trial, messages(mode), (
                (sample, ""), (sample, sample + sample),
                ("matched=20", "matched=19"), ("interfaces=20", "interfaces=19"),
                ("drops=0", "drops=1"), ("first_drop_ms=0", "first_drop_ms=1000"),
                ("samples=20", "samples=0"),
                ("usb=1 h4=0" if mode == "load" else "usb=0 h4=1", "usb=1 h4=1"),
            ))
        self.reject_changes(LOAD, messages("load"), (
            ("interface=18", "interface=0"), ("interface=18", "interface=17"), ("owned=18", "owned=0"),
            ("owned=18", "owned=21"), ("last_ms=18000", "last_ms=500"),
            ("interface_ms=500", "interface_ms=18001"), ("other=0 owned", "other=1 owned"),
            ("found=1 absent=0", "found=0 absent=1"),
        ))
        self.reject_changes(H4, messages("h4"), (
            ("device=0 interface=0", "device=1 interface=1"), ("owned=0", "owned=1"),
        ))
        late = DAEMON.replace("24.150000", "64.150000")
        log = messages("load").replace(DAEMON, "").replace(TAKEOVER, late + TAKEOVER)
        self.capture(LOAD, log)
        self.assertIn("BLE board=invalid", self.check("system"))

    def test_usb_role_counts_match_the_claimed_device_and_both_interfaces(self):
        sco = note(66.41, "system=sco samples=20 known=20 mask=3 other_device=0 other_interface=0")
        claims = note(66.42, "system=clients dev_only=2 bt_x=16 bt_c=18 tool_x=0 tool_c=0 "
                             "other_x=0 other_c=0 other_only=0 usbd_x=0 usbd_c=0 proxy_x=0 proxy_c=0 "
                             "comp_x=0 comp_c=0 unk_x=0 unk_c=0 if0_x=18 if0_c=18 if1_n=20 if1_x=18 if1_c=18")
        log = messages("load").replace(TAKEOVER, TAKEOVER + sco + claims)
        self.capture(LOAD, log)
        self.check("system", ok=True)
        self.reject_changes(LOAD, log, (
            (sco, ""), (claims, claims + claims), ("bt_c=18", "bt_c=19"), ("usbd_c=0", "usbd_c=1"),
            ("if1_n=20", "if1_n=17"), ("if0_c=18", "if0_c=20"), ("other_only=0", "other_only=1"),
        ))

    def test_stack_failure_cannot_reuse_a_positive_snapshot(self):
        route = note(71.01, "system=route ext=1 int=0 default=0 never=0 switched=0 init_failed=0 "
                            "reset_sent=1 expired=0 reset_expired=0")
        compat = note(71.02, "system=compat profile_missing=0 boot_errors=0 last=0 mt_unsupported=0")
        power = note(71.03, "system=power off=0 failed=0 timeouts=0 tool_errors=0 usb_events=1")
        first = note(71.11, "system=first window=1 open=0 config=0 start=0 control=0 interrupt=0 bulk=0 "
                            "usb_init=0 usb_other=0 uart=0 hci=0 stack=0 power=0 timeout=0 stall=0 "
                            "no_response=0 exclusive=0 restart=0")
        progress = note(71.04, "system=progress registered=1 configured=1 runloop=1 version=1 commands=1 "
                         "features=1 address=1 stack_lock=0 stack_timeout=0 xpc_timeout=0 rx_timeout=0 heartbeat_lost=0")
        clients = note(71.05, "system=kernel samples=20 controller=20 client=20")
        heartbeat = note(71.06, "system=heartbeat start=1 received=1 setup_failed=0 manager_expired=0 "
                         "fatal=0 orphan=0 complete=1")
        sco = note(71.07, "system=sco samples=20 known=20 mask=3 other_device=0 other_interface=0")
        log = messages("load").replace(BM3, route + compat + power + progress + clients + heartbeat + sco + BM3 + first)
        self.capture(LOAD, log)
        self.check("system", ok=True)
        self.reject_changes(LOAD, log, (
            ("switched=0", "switched=1"), ("init_failed=0", "init_failed=1"),
            ("mt_unsupported=0", "mt_unsupported=1"), ("boot_errors=0", "boot_errors=1"),
            ("system=power off=0", "system=power off=1"), ("stack=0", "stack=1"),
            ("stack_lock=0", "stack_lock=1"), ("heartbeat_lost=0", "heartbeat_lost=1"),
            ("setup_failed=0", "setup_failed=1"), ("fatal=0", "fatal=1"), ("client=20", "client=21"),
            ("mask=3", "mask=128"), ("known=20", "known=21"),
        ))

    def test_usb_presence_and_progress_after_firmware(self):
        # Slot 18 is at 49 s. Firmware has finished and H4 commands occupy [49, 49.3].
        for mode, trial, slots in (("load", LOAD, (19, 27, 29)), ("h4", H4, (19, 27, 29, 42))):
            def slot(i):
                return replay.slot(i, online=False, args=trial["boot_args"])

            for i in slots:
                for old, new in (("dev=3", "dev=0"), ("dev=3", "dev=1"), ("dev=3", "dev=2 rx=1"), ("ifs=8", "ifs=0"),
                                 ("hubs=1", "hubs=0"), ("[q8b-usb]", "[missing]")):
                    with self.subTest(mode=mode, slot=i, field=old, value=new):
                        self.capture(trial, messages(mode), changes={i: slot(i).replace(old, new)})
                        self.assertIn("BLE board=invalid", self.check("system"))
            for counter, scale in (("irq", 1), ("progress", 200)):
                # Keep the firmware interval healthy and stall only the later transaction.
                first = 18
                last = 19 if mode == "h4" else 29
                base = first * scale + int(counter == "irq")
                frozen = {i: slot(i).replace(f"{counter}={base + (i - first) * scale}", f"{counter}={base}")
                          for i in range(first + 1, last + 1)}
                with self.subTest(mode=mode, frozen=counter):
                    self.capture(trial, messages(mode), changes=frozen)
                    self.assertIn("BLE board=invalid", self.check("system"))

    def test_h4_only_clean_absent_interfaces_can_precede_the_first_open(self):
        wait = note(38.18, "interfaces=0 matches=0 valid=1", "btusb")
        again = note(40.18, "interfaces=5 matches=0 valid=1", "btusb")
        opened = (FIRST_INTERFACE + FIRST_INTERRUPT).replace("38.", "42.")
        log = messages("h4", reopen=H4_SETUP).replace(FIRST_INTERFACE + FIRST_INTERRUPT, wait + again + opened)
        self.capture(H4_CURRENT, log)
        self.check("system", ok=True)
        self.reject_changes(H4_CURRENT, log, (
            (wait, wait.replace("valid=1", "valid=0")), (wait, wait.replace("matches=0", "matches=1")),
            (wait, wait.replace("interfaces=0", "interfaces=00")), (again, again.replace("40.180", "40.179")),
            (again, note(40.18, "stage=usb-open rc=-16", "btusb")),
            (again, again + note(40.19, "userclient=e00002c5", "btusb")),
            (SECOND_INTERFACE, note(44.2, "interfaces=0 matches=0 valid=1", "btusb") + SECOND_INTERFACE),
            (SECOND_INTERRUPT, SECOND_INTERRUPT + note(48.11, "interrupt=-5", "btusb")),
        ))

    def test_h4_retry_deadline_applies_to_the_unsuccessful_attempt(self):
        # The final sleep can straddle 75 s. Only the absent attempt must
        # precede that cutoff. Move the remaining helper observations in sync.
        log = messages("h4", reopen=H4_SETUP)
        for before, after in ((48, 77), (49, 78), (66, 95), (70, 99), (71, 100)):
            log = log.replace(f"[{before:5d}.", f"[{after:5d}.")
        opened = note(77, "interfaces=7 matches=1 valid=1", "btusb") + note(77.01, "interrupt=0", "btusb")
        for at, ok in ((74.999999, True), (75, False)):
            with self.subTest(at=at):
                absent = note(at, "interfaces=0 matches=0 valid=1", "btusb")
                self.capture(H4_CURRENT, log.replace(FIRST_INTERFACE + FIRST_INTERRUPT, absent + opened))
                self.check("system", ok=ok)

    def test_h4_each_command_needs_its_own_usb_activity(self):
        # Place Reset and Read Local Version in separate pairs of sampling slots.
        shifted = EXCHANGE.replace("49.200000", "54.200000").replace("49.300000", "54.300000")
        log = messages("h4", reopen=H4_SETUP).replace(EXCHANGE, shifted)
        self.capture(H4_CURRENT, log)
        self.check("system", ok=True)
        for i in (19, 21):
            with self.subTest(slot=i):
                slot = replay.slot(i, online=False, args=H4_CURRENT["boot_args"])
                stalled = slot.replace(f"progress={i * 200}", f"progress={(i - 1) * 200}")
                self.capture(H4_CURRENT, log, changes={i: stalled})
                self.assertIn("BLE board=invalid", self.check("system"))

    def test_manifest_and_helper_version_must_agree(self):
        current = messages("h4", reopen=H4_SETUP)
        self.capture(H4_CURRENT, current)
        self.check("system", ok=True)
        self.capture(H4, current)
        self.check("system", ok=True)
        self.capture(H4_CURRENT, messages("h4", reopen=H4_SETUP, network=replay.JOIN + replay.ONLINE), online=True)
        self.check("system-online", ok=True)
        self.reject_changes(H4_CURRENT, current, (
            (H4_SETUP, ""), (H4_SETUP + note(48.2, replay.FIRMWARE, "btusb") + ADDRESS,
                           note(48.2, replay.FIRMWARE, "btusb")),
            (RECIPIENT, ""), (LEGACY, ""), (RECIPIENT + LEGACY, ""),
            (RECIPIENT, RECIPIENT + RECIPIENT), (LEGACY, LEGACY + LEGACY),
            ("device_ms=19 ep0=0", "device_ms=19 ep0=-60"),
            ("rc=0 intf_ms=5", "rc=-60 intf_ms=5"), ("rc=0 ms=2", "rc=-60 ms=2"),
            ("legacy ep0=0", "legacy ep0=-5"),
        ))
        for wrong in (ADDRESS, RECIPIENT, LEGACY, RECIPIENT + LEGACY):
            self.capture(H4, messages("h4").replace(START, wrong + START))
            self.check("system")
            self.capture(LOAD, messages("load").replace(LOADED, LOADED + wrong.replace("48.1", "48.2")))
            self.check("system")

    def test_equal_clocks_preserve_physical_record_order(self):
        log = messages("h4", reopen=H4_SETUP)
        firmware = note(48.2, replay.FIRMWARE, "btusb")
        profiler, stack = [line for line in log.splitlines(keepends=True)
                           if "system=profiler " in line or "system=log " in line]
        for first, second in ((SECOND_INTERRUPT, REOPEN), (RESUME, RECIPIENT), (RECIPIENT, LEGACY),
                              (LEGACY, firmware), (firmware, ADDRESS), (ADDRESS, START),
                              (profiler, stack), (TRANSFER, CLOSE)):
            with self.subTest(first=first, second=second):
                tied = first.partition("]: ")[0] + "]: " + second.partition("]: ")[2]
                self.capture(H4_CURRENT, log.replace(first + second, first + tied))
                self.check("system", ok=True)
                self.capture(H4_CURRENT, log.replace(first + second, tied + first))
                self.assertIn("BLE board=invalid", self.check("system"))

    def test_daemon_can_start_after_the_bridge_but_must_precede_the_commands(self):
        log = messages("h4", reopen=H4_SETUP).replace(DAEMON, "")
        self.capture(H4_CURRENT, log.replace(EXCHANGE, DAEMON.replace("24.150", "48.350") + EXCHANGE))
        self.check("system", ok=True)
        self.capture(H4_CURRENT, log.replace(EXCHANGE, EXCHANGE + DAEMON.replace("24.150", "49.350")))
        self.assertIn("BLE board=invalid", self.check("system"))

    def test_h4_responses_in_order_and_observer_after_close(self):
        log = messages("h4", reopen=H4_SETUP)
        stack = next(line for line in log.splitlines(keepends=True) if "system=log " in line)
        # The log reader can finish after the pump, while the daemon and helper are both alive.
        late = (stack + BM3).replace("[   71.", "[  107.")
        self.capture(H4_CURRENT, log.replace(stack + BM3, "").replace(CLOSE, CLOSE + late))
        self.check("system", ok=True)
        reset, version = (op for _, op in COMMANDS)
        requests = note(49, reset) + note(49, version)
        replies = note(49.1, reset + " status=0x00") + note(49.1, version + " status=0x00")
        self.capture(H4_CURRENT, log.replace(EXCHANGE, requests + replies))
        self.check("system", ok=True)
        reversed_replies = note(49.1, version + " status=0x00") + note(49.1, reset + " status=0x00")
        self.reject_changes(H4_CURRENT, log, (
            (EXCHANGE, requests + reversed_replies), (EXCHANGE, EXCHANGE + note(49.4, reset + " status=0x00")),
            (BM3, BM3 + note(72, reset + " status=0x0c")),
            (CLOSE, CLOSE + note(107, version)),
        ))

    def test_h4_reopen_and_legacy_single_open(self):
        warm = WARM + " resets=1 versions=2"
        for path, reopen, firmware in (("legacy", "", replay.FIRMWARE),
                                       ("cold", H4_REOPEN, replay.FIRMWARE),
                                       ("warm", H4_REOPEN, warm)):
            with self.subTest(path=path):
                log = messages("h4", reopen=reopen, network=replay.JOIN + replay.ONLINE)
                self.capture(H4, log.replace(replay.FIRMWARE, firmware), online=True)
                self.assertIn("controller=1 on=1 usb=0 uart=1 owner=0", self.check("system", ok=True))
                self.assertIn("[MT7925 WPA2]", self.check("system-online", ok=True))

    def test_h4_reopen_requires_both_usb_and_hci_records(self):
        for malformed in ("system=reopen", "system=resume"):
            self.capture(H4, messages("h4", reopen=note(48.12, malformed)))
            self.assertIn("BLE board=invalid", self.check("system"))
        log = messages("h4", reopen=H4_REOPEN)
        self.reject_changes(H4, log, (
            (ADDRESS, ""), (ADDRESS, ADDRESS + ADDRESS), (ADDRESS, note(48.22, "system=address rc=-6")),
            (SECOND_INTERFACE, ""), (SECOND_INTERRUPT, ""), (SECOND_INTERFACE + SECOND_INTERRUPT, ""),
            (REOPEN, ""), (RESUME, ""), (REOPEN + RESUME, ""),
            (REOPEN, REOPEN + REOPEN), (RESUME, RESUME + RESUME),
            ("system=reopen rc=0", "system=reopen rc=-19"),
            ("system=reopen rc=0", "system=reopen rc=-60"),
            ("system=resume rc=0", "system=resume rc=-60"),
            (RESUME, note(48.16, "system=resume rc=-60 stage=hci-reset")),
            (RESUME, note(48.16, "system=resume rc=-60 stage=reset-event")),
            (" stage=version", ""), ("stage=version", "stage=hci-reset"), ("versions=1", "versions=0"),
        ))
        online = messages("h4", reopen=H4_REOPEN, network=replay.JOIN + replay.ONLINE)
        self.capture(H4, online.replace(RESUME, ""), online=True, tail=RESUME)
        self.assertIn("BLE board=invalid", self.check("system-online"))
        self.capture(LOAD, messages("load", reopen=REOPEN + RESUME))
        self.assertIn("BLE board=invalid", self.check("system"))

    def test_h4_reopen_requires_a_unique_valid_second_interface(self):
        self.reject_changes(H4, messages("h4", reopen=H4_REOPEN), (
            (SECOND_INTERFACE, SECOND_INTERFACE.replace("interfaces=7", "interfaces=0")),
            (SECOND_INTERFACE, SECOND_INTERFACE.replace("matches=1", "matches=0")),
            (SECOND_INTERFACE, SECOND_INTERFACE.replace("matches=1", "matches=2")),
            (SECOND_INTERFACE, SECOND_INTERFACE.replace("valid=1", "valid=0")),
            (SECOND_INTERRUPT, SECOND_INTERRUPT.replace("interrupt=0", "interrupt=-5")),
        ))

    def test_h4_reopen_order(self):
        # Keep the log clock monotonic so the Bluetooth verifier sees each ordering error.
        firmware = note(48.2, replay.FIRMWARE, "btusb")
        self.reject_changes(H4, messages("h4", reopen=H4_REOPEN), (
            (SECOND_INTERFACE, note(38.2, "interfaces=7 matches=1 valid=1", "btusb")),
            (SECOND_INTERRUPT + REOPEN, note(48.105, "system=reopen rc=0") + SECOND_INTERRUPT),
            (SECOND_INTERRUPT + REOPEN, note(48.11, "system=reopen rc=0") + SECOND_INTERRUPT),
            (REOPEN + RESUME, note(48.115, "system=resume rc=0 stage=version") + REOPEN),
            (RESUME, note(48.12, "system=resume rc=0 stage=version")),
            (RESUME + firmware, firmware + note(48.21, "system=resume rc=0 stage=version")),
            (RESUME + firmware, firmware + note(48.2, "system=resume rc=0 stage=version")),
        ))

    def test_h4_requires_a_working_bridge_and_clean_close(self):
        self.reject_changes(H4, messages("h4"), (
            (START, ""), ("system=h4 rc=0", "system=h4 rc=-5"), ("hci=13", "hci=12"),
            ("vendor=70", "vendor=71"), ("uart=1 owner=0", "uart=1 owner=1"),
            (TRANSFER, ""), ("h4 rc=0 commands=", "h4 rc=-5 commands="),
            ("commands=2", "commands=1"), ("events=2", "events=1"),
            (CLOSE, ""), ("h4_close rc=0", "h4_close rc=-5"),
        ))

    def test_h4_requires_matching_command_and_controller_response(self):
        log = messages("h4")
        for at, op in COMMANDS:
            command = note(at, op)
            reply = note(at + 0.1, op + " status=0x00")
            failed = note(at + 0.05, op + " status=0x0c")
            reversed_pair = note(at, op + " status=0x00") + note(at + 0.1, op)
            self.reject_changes(H4, log, (
                (command, ""), (reply, ""), (reply, failed), (reply, note(at + 0.1, "h4 opcode=0x1002 status=0x00")),
                (command + reply, reversed_pair),
            ))
            with self.subTest(uncommitted=op):
                self.capture(H4, log.replace(reply, ""), tail=reply)
                self.check("system")

    def test_h4_initialization_must_precede_the_controller_observation(self):
        log = messages("h4").replace(EXCHANGE, "")
        # Keep both pairs in order and within the bridge lifetime, but after the observations.
        late = EXCHANGE.replace("49.", "72.")
        self.capture(H4, log.replace(TRANSFER, late + TRANSFER))
        self.assertIn("BLE board=invalid", self.check("system"))

    def test_h4_rejects_conflicting_responses_to_one_command(self):
        for at, op in COMMANDS:
            with self.subTest(opcode=op):
                reply = note(at + 0.1, op + " status=0x00")
                failed = note(at + 0.05, op + " status=0x0c")
                log = messages("h4").replace(reply, failed + reply).replace("events=2", "events=3")
                self.capture(H4, log)
                self.check("system")

    def test_system_rejects_mixed_probe_or_other_transport_evidence(self):
        summary = replay.PEER.splitlines(keepends=True)[1]
        for mode, trial, start, other in (("load", LOAD, HANDOFF, START), ("h4", H4, START, HANDOFF)):
            for evidence, extra in (("probe", replay.PEER), ("summary", summary),
                                    ("transport", other.replace("48.300000", "48.250000"))):
                with self.subTest(mode=mode, evidence=evidence):
                    self.capture(trial, messages(mode).replace(start, extra + start))
                    self.check("system")

    def test_probe_replay_requires_a_probe_capable_trial(self):
        log = replay.messages()
        for trial in (replay.TRIAL, USB):
            with self.subTest(transport=trial.get("radio_bt_transport")):
                self.capture(trial, log, online=True)
                self.check("full", ok=True)
                self.check("system")
                self.check("system-online")
        for mode, trial in MODES:
            self.capture(trial, log, online=True)
            for goal in ("system", "system-online", "peer", "online"):
                with self.subTest(mode=mode, goal=goal):
                    self.assertIn("BLE board=invalid", self.check(goal))

    def test_host_receipt_cannot_turn_system_observations_into_a_peer_exchange(self):
        (self.path / "ble-peer.log").write_bytes(replay.HOST)
        for mode, trial in MODES:
            with self.subTest(mode=mode):
                self.capture(trial, messages(mode))
                self.check("peer")
                self.check("system", require=True)

    def test_system_online_requires_a_current_probe_on_the_same_wifi_link(self):
        for mode, trial in MODES:
            for network in (replay.JOIN, replay.JOIN + replay.ONLINE + replay.CHANGED):
                with self.subTest(mode=mode, network=network):
                    self.capture(trial, messages(mode, network=network), online=True)
                    self.check("system", ok=True)
                    self.check("system-online")
            with self.subTest(mode=mode, wifi="unassociated"):
                self.capture(trial, messages(mode, network=replay.ONLINE))
                self.check("system-online")
            with self.subTest(mode=mode, wifi="controller off"):
                log = messages(mode, network=replay.JOIN + replay.ONLINE)
                self.capture(trial, log.replace("on=1 off=0", "on=0 off=1"), online=True)
                self.assertIn("BLE board=invalid", self.check("system-online"))
            with self.subTest(mode=mode, wifi="no scan results"):
                last = replay.slot(60, online=False, args=trial["boot_args"]).replace("bss=5", "bss=0")
                self.capture(trial, messages(mode), changes={60: last})
                self.check("system")


if __name__ == "__main__":
    unittest.main()
