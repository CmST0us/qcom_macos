"""Offline two-boot checks with synthetic captures and optional local log replays."""
from contextlib import redirect_stdout
import hashlib
import importlib
from io import StringIO
import json
from pathlib import Path
import runpy
import struct
import tempfile
import unittest
from unittest.mock import patch
from uuid import UUID
import zlib

from test_login_diagnostics import DIRECT, DIRECT_MESSAGES, RAM, SLOTS, configured_slot
from test_login_event_summary import EVENT as PAM_FAILURE, HEADER as PAM_HEADER
from test_setup_assistant_frames import TAG, capture_slots, graphics
from test_boot_observation_timeline import CREATE


signin = importlib.import_module("verify-two-boot-signin")
SECOND = "q8b-87654321"
ARGS = ["--first", TAG, "--second", SECOND]
OBSERVED = ["--observed-setup", TAG, "--observed-login", SECOND]
SNAPSHOT_OBSERVED = ["--observed-first", TAG, "--observed-second", SECOND]
BLOCK = graphics.BLOCK
STORE = "[data]\nD st=2 hdr=0 gpt=0/0 lba=1b0c6af pres=1 ld=1 wr=2 cm=1 er=0 pages=2621440"
RAM_ID = "b" * 64
RAM_STORE = ("[data]\nD st=0 hdr=9 gpt=ff/ff lba=0 pres=0 ld=0 wr=0 cm=0 er=0 pages=0\n"
             f"{RAM}\n[q8b-seed] identity={RAM_ID}\n[q8b-ram-io] sync=7 invalid=0 offline=0")
SUMMARY = b"[Q8B] loginlog status=0 up=90 scanned=0 count=0 od=0 host=0 agent=0 login=0\n"
SUCCESS = (b"[Q8B] loginlog status=0 up=63 scanned=1 count=1 od=0 host=0 agent=0 login=1\n"
           b"[Q8B] loginlog pid=217 kind=20 code=0 n=1 first=57 last=57\n")
ACCOUNT = b"exec: pid 251 QcomMacosUser\nexit: pid 251 QcomMacosUser status "
PRESET_LOGIN = DIRECT_MESSAGES + ACCOUNT + b"0x1100\n"


def desktop_slot(second):
    return configured_slot(second, stack="").replace("finder=0 dock=0", "finder=755 dock=753")


DESKTOP = desktop_slot(58)


def trial(index, *, seconds=100):
    tag = (TAG, SECOND)[index]
    args = (f"build-tag={tag} data-persist=2 data-fua=1 q8b-login-trace=2 storage-probe=1 "
            "log-reserve=1024 launchdsuffix=release vm_compressor=2 q8b-uart=1 q8b-hid=1 "
            f"boot-ui-trace=1 ethernet=1 aks-keybag=1 window-auto=0 autoreset={seconds} q8b-shot={seconds - 30} "
            + " ".join(graphics.LARGE_TRIAL_ARGS))
    boot = "BootCurrent: 0001\nBootOrder: 0001,000A"
    return dict(tag=tag, boot_args=args, profile="data-resume", persistent_login=True, memory_mib=12256,
                display=True, login_trace=True, account_check=True, account_policy=True, login_log=True,
                uart_ethernet=True, delta_format="QFD3", delta_blocks=1, base_sha256="c" * 64,
                kernel_sha256="d" * 64, loader_sha256="e" * 64, addon_sha256="f" * 64,
                trustcache="7" * 64, vroot="8" * 64,
                boot_before=boot, boot_after=boot, crc32="12345678", changed=["efi/q8b/xnu_preboot.log"],
                boot_id=str(UUID(int=index + 1)), boot_id_after=str(UUID(int=index + 2)),
                store_before=str(index + 1) * 64, store_after=str(index + 2) * 64,
                data_uuid=str(UUID(int=4)), store_generation=1, seed_identity="a" * 64)


def snapshot_trial(index, *, seconds=140):
    info = trial(index, seconds=seconds)
    del info["persistent_login"]
    args = info["boot_args"].replace("data-persist=2 data-fua=1 q8b-login-trace=2",
                                     f"data-persist=0 q8b-ram=1 lab=1 q8b-login-trace=1 log=1 q8s={index + 1}")
    result = dict(source_tag=TAG, seed=RAM_ID, payload_sha256="9" * 64, records=1, payload_bytes=4096)
    return dict(info, boot_args=args, ram_trial="setup", ram_policy=3, ram_io_report=True, ram_seed_report=True,
                ram_seed_identity=RAM_ID, ram_seed_sha256="5" * 64, store_seed_sha256="6" * 64,
                store_before="1" * 64, store_after="1" * 64, snapshot=("save", "restore")[index],
                snapshot_result=result)


def desktop_timing(tag):
    times = dict(packed=1, preflight=2, published=3, poweroff=4, kernel_poweroff=5, usb_gone=6,
                 uart=21, adb=216, log=217, saved=230, finished=231)
    if tag == TAG:
        times.update(firmware_restart=7, auto_boot=7.1)
    else:
        times["power_on"] = 17
    return dict(tag=tag, goal="desktop", passed=True, elapsed_s=times)


def session(first, *, rows=None, messages=None, autoreset=None, snapshot=False, **changes):
    if rows is None:
        rows = (*(SLOTS if first and not snapshot else DIRECT), *(desktop_slot(t) for t in range(58, 91, 2)))
    if messages is None:
        if snapshot:
            messages = PRESET_LOGIN + SUMMARY
        else:
            messages = (b"" if first else DIRECT_MESSAGES) + ACCOUNT + (b"0\n" if first else b"0x1200\n") + SUMMARY
    storage = RAM_STORE if snapshot else STORE
    window, header, tag = capture_slots(*(row.replace(RAM, storage) for row in rows), messages=messages)
    header.update(magic=b"SHLOG001", boot_id=123, tag=tag.encode(), write_errors=0,
                  msg_mode=1, msg_head=len(messages), msg_resyncs=0)
    header.update(changes)
    signin.check_session(window, header, messages, tag, first, identity=RAM_ID if snapshot else "a" * 64,
                         autoreset=autoreset, snapshot=snapshot)


class SigninPairTests(unittest.TestCase):
    def test_ufs_chain_requires_three_successive_boot_ids_and_data_states(self):
        first, second = trial(0), trial(1)
        signin.check_pair(first, second)
        for key in signin.COMPONENTS:
            with self.subTest(component=key), self.assertRaises(ValueError):
                signin.check_pair(first, {**second, key: "9" * 64})
        with self.assertRaisesRegex(ValueError, "静态启动参数"):
            signin.check_pair(first, dict(second, boot_args=second["boot_args"] + " test-option=1"))
        for key, value in (("store_before", "f" * 64), ("store_after", first["store_before"]),
                           ("store_after", first["store_after"]), ("seed_identity", "b" * 64),
                           ("store_generation", 2), ("data_uuid", str(UUID(int=5))),
                           ("boot_id", str(UUID(int=5))), ("boot_id_after", first["boot_id"]),
                           ("boot_id_after", second["boot_id"]), ("boot_before", "changed")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                signin.check_pair(first, {**second, key: value})
        with self.assertRaises(ValueError):
            signin.check_pair(second, first)
        with self.assertRaises(ValueError):
            signin.verify(TAG, TAG)

    def test_host_clock_must_agree_with_boot_order_when_present(self):
        first = dict(trial(0), host_utc_before=100, host_utc_after=200)
        second = dict(trial(1), host_utc_before=200, host_utc_after=300)
        signin.check_pair(first, second)
        for invalid in (trial(1), dict(second, host_utc_before=199), dict(second, host_utc_after=True)):
            with self.assertRaisesRegex(ValueError, "采集时间"):
                signin.check_pair(first, invalid)

    def test_manifest_rejects_ram_lab_auto_login_and_incomplete_evidence(self):
        base = trial(0)
        for change in (dict(ram_trial="setup"), dict(ram_seed_identity="b" * 64), dict(autoLoginUser=True),
                       dict(ram_layout="group"),
                       dict(persistent_login=1), dict(login_log=False), dict(account_policy=False),
                       dict(store_before="a" * 12), dict(store_generation=True), dict(data_uuid=""),
                       dict(boot_id="invalid"), dict(boot_after="changed"), dict(tag=SECOND),
                       *(dict(boot_args=base["boot_args"] + " " + word)
                         for word in ("q8b-ram=1", "lab=1", "data-reset=1", "data-persist=0", "autologin=1")),
                       *(dict(boot_args=base["boot_args"].replace(word, ""))
                         for word in ("data-fua=1", "data-persist=2", "q8b-login-trace=2"))):
            with self.subTest(change=change), patch.object(Path, "read_text", return_value=json.dumps(base | change)):
                with self.assertRaises(ValueError):
                    signin.manifest(TAG)
        with patch.object(Path, "read_text", return_value='{"tag":"wrong", "tag":"q8b-12345678"}'):
            with self.assertRaisesRegex(ValueError, "重复"):
                signin.manifest(TAG)

    def test_account_exit_roles_and_pairing(self):
        session(True)
        session(False)
        for first, status in ((True, b"0x1200"), (False, b"0"), (False, b"0x1209"),
                              (False, b"0x1100"), (True, b"0x1100"), (True, b"0x9")):
            with self.subTest(first=first, status=status), self.assertRaisesRegex(ValueError, "QcomMacosUser"):
                session(first, messages=ACCOUNT + status + b"\n" + SUMMARY)
        good = ACCOUNT + b"0x1200\n"
        for bad in (good.rstrip(), good * 2, good.replace(b"exit: pid 251", b"exit: pid 252"), b""):
            with self.assertRaisesRegex(ValueError, "QcomMacosUser"):
                session(False, messages=SUMMARY + bad)

    def test_setup_must_precede_desktop_and_be_absent_on_resume(self):
        for rows in ((*DIRECT, DESKTOP), (DESKTOP, *SLOTS)):
            with self.assertRaisesRegex(ValueError, "首次桌面"):
                session(True, rows=rows)
        for extra in (SLOTS[0], DIRECT[0].replace("setupstatus=0", "setupstatus=15"),
                      DIRECT[0] + "\nSTKB p705", DIRECT[0].replace("chooser=0", "chooser=401")):
            with self.assertRaisesRegex(ValueError, "初始设置"):
                session(False, rows=(extra, *DIRECT, DESKTOP))
        with self.assertRaisesRegex(ValueError, "初始设置"):
            session(False, messages=DIRECT_MESSAGES + b"exec: pid 701 Setup Assistant\n" +
                    ACCOUNT + b"0x1200\n" + SUMMARY)

    def test_processes_alone_wrong_peers_and_different_sessions_fail(self):
        for rows in ((*DIRECT[:3], DESKTOP), (*DIRECT, DESKTOP.replace("login=217", "login=333")),
                     (*DIRECT[:-1], DIRECT[-1].replace("p198(authd)", "p199(authd)"), DESKTOP),
                     (*DIRECT, DESKTOP + "\n" + RAM), (*DIRECT, DESKTOP.replace(RAM, "[data]\nD st=0 er=0"))):
            with self.assertRaises(ValueError):
                session(False, rows=rows)
        with self.assertRaisesRegex(ValueError, "直接登录"):
            session(False, messages=DIRECT_MESSAGES.replace(b"authorizationhos", b"other") +
                    ACCOUNT + b"0x1200\n" + SUMMARY)

    def test_ring_loss_and_missing_diagnostics_are_unproven(self):
        for changed in (dict(msg_head=10000), dict(msg_resyncs=1), dict(slot_count=2),
                        dict(write_errors=1), dict(tag=SECOND.encode()), dict(boot_id=0)):
            with self.subTest(changed=changed), self.assertRaisesRegex(ValueError, "SHLOG001"):
                session(False, **changed)
        for bad in (b"", SUMMARY.rstrip(), SUMMARY * 2, SUMMARY.replace(b"status=0", b"status=1")):
            with self.assertRaisesRegex(ValueError, "登录汇总"):
                session(True, messages=ACCOUNT + b"0\n" + bad)

    def test_raw_apfs_errors_are_independent_of_the_login_summary(self):
        for first, prefix in ((True, ACCOUNT + b"0\n"), (False, DIRECT_MESSAGES + ACCOUNT + b"0x1200\n")):
            messages = prefix + SUMMARY
            session(first, messages=messages + CREATE[:-1] + b"0\n")
            for error in (CREATE + b"\n", b"[ 57.1]: " + CREATE + b"0\r\n", CREATE[:-1] + b"-5\n",
                          b"apfs_keybag_get:2822: failed to get apfs volume keybag, err = 6\n",
                          CREATE, CREATE[:-1], CREATE + b"junk\n", CREATE.partition(b", err")[0]):
                with self.subTest(first=first, error=error), self.assertRaisesRegex(ValueError, "APFS"):
                    session(first, messages=messages + error)
        for code in ("6", "22", ""):
            row = DESKTOP.replace("setupstatus=0", f"setupstatus=0 createerr={code}")
            with self.subTest(code=code), self.assertRaisesRegex(ValueError, "APFS"):
                session(True, rows=(*SLOTS, row, desktop_slot(60)),
                        messages=ACCOUNT + b"0\n" + SUMMARY.replace(b"up=90", b"up=60"))

    def test_summary_must_cover_a_complete_desktop_on_both_boots(self):
        # The desktop at system uptime 58s has BootLog t=8s or t=10s.
        for first, prefix in ((True, ACCOUNT + b"0\n"), (False, DIRECT_MESSAGES + ACCOUNT + b"0x1200\n")):
            for uptime in (b"52", b"57"):
                with self.subTest(first=first, uptime=uptime), self.assertRaisesRegex(ValueError, "登录汇总"):
                    session(first, messages=prefix + SUMMARY.replace(b"up=90", b"up=" + uptime))
            session(first, messages=prefix + SUMMARY.replace(b"up=90", b"up=58"))
        partial = DESKTOP.replace("finder=755", "finder=0")
        complete = desktop_slot(60)
        with self.assertRaisesRegex(ValueError, "登录汇总"):
            session(False, rows=(*DIRECT, partial, complete),
                    messages=DIRECT_MESSAGES + ACCOUNT + b"0x1200\n" + SUMMARY.replace(b"up=90", b"up=59"))
        fractional = DESKTOP.replace(f"absolute={58 * 24_000_000}", f"absolute={58 * 24_000_000 + 1}")
        with self.assertRaisesRegex(ValueError, "登录汇总"):
            session(True, rows=(*SLOTS, fractional), messages=ACCOUNT + b"0\n" + SUMMARY.replace(b"up=90", b"up=58"))
        for invalid in (DESKTOP.replace("[timebase]", "[missing]"), DESKTOP + "\n[timebase]"):
            with self.assertRaisesRegex(ValueError, "登录汇总"):
                session(True, rows=(*SLOTS, invalid))

    def test_summary_covers_the_final_uninterrupted_desktop_and_ends_within_the_boot(self):
        for first, earlier, prefix in ((True, SLOTS, ACCOUNT + b"0\n"),
                                       (False, DIRECT, DIRECT_MESSAGES + ACCOUNT + b"0x1200\n")):
            for middle in (desktop_slot(60).replace("finder=755", "finder=777"),
                           desktop_slot(60).replace("dock=753", "dock=0")):
                rows = (*earlier, DESKTOP, middle, desktop_slot(62), desktop_slot(64))
                for up in (b"61", b"65"):
                    with self.subTest(first=first, up=up), self.assertRaisesRegex(ValueError, "登录汇总"):
                        session(first, rows=rows, messages=prefix + SUMMARY.replace(b"up=90", b"up=" + up))
                session(first, rows=rows, messages=prefix + SUMMARY.replace(b"up=90", b"up=62"))
            for tail in (DESKTOP, desktop_slot(60).replace("second=24000000", "second=12000000"),
                         desktop_slot(60).replace("dock=753", "dock=0")):
                with self.subTest(first=first, tail=tail), self.assertRaisesRegex(ValueError, "登录汇总"):
                    session(first, rows=(*earlier, DESKTOP, tail),
                            messages=prefix + SUMMARY.replace(b"up=90", b"up=58"))

    def test_desktop_must_be_present_when_the_query_can_start(self):
        # A query starting at 60s and finishing at 63s cannot establish coverage of a replacement at 62s.
        for first, earlier, prefix in ((True, SLOTS, ACCOUNT + b"0\n"),
                                       (False, DIRECT, DIRECT_MESSAGES + ACCOUNT + b"0x1200\n")):
            messages = prefix + SUMMARY.replace(b"up=90", b"up=63")
            changed = desktop_slot(60).replace("finder=755", "finder=777")
            rows = (*earlier, DESKTOP, changed, desktop_slot(62), desktop_slot(64))
            session(first, rows=rows, messages=messages, autoreset=112)
            for timer in (110, 114):
                with self.subTest(first=first, timer=timer), self.assertRaisesRegex(ValueError, "登录汇总"):
                    session(first, rows=rows, messages=messages, autoreset=timer)

    def test_shutdown_does_not_replace_the_desktop_or_extend_summary_coverage(self):
        reset = "\n[reset]\nq8b-psci off=1 reset=1\nautoreset: orderly reboot started"
        rows = (*DIRECT, DESKTOP, desktop_slot(60), configured_slot(62, stack="") + reset)
        prefix = DIRECT_MESSAGES + ACCOUNT + b"0x1200\n"
        session(False, rows=rows, messages=prefix + SUMMARY.replace(b"up=90", b"up=60"))
        with self.assertRaisesRegex(ValueError, "登录汇总"):
            session(False, rows=rows, messages=prefix + SUMMARY.replace(b"up=90", b"up=61"))

    def test_ordinary_authorization_rejects_unrelated_or_ambiguous_success(self):
        prefix = DIRECT_MESSAGES + ACCOUNT + b"0x1200\n"
        session(False, messages=prefix + SUCCESS)
        repeated = SUCCESS.replace(b"scanned=1", b"scanned=2").replace(b"login=1", b"login=2")
        for bad in (SUCCESS.replace(b"pid=217", b"pid=218"), SUCCESS.replace(b"=57", b"=53"),
                    SUCCESS.replace(b"=57", b"=58"), SUCCESS.replace(b"agent=0 login=1", b"agent=1 login=0"),
                    repeated.replace(b"n=1 first", b"n=2 first")):
            with self.subTest(summary=bad), self.assertRaisesRegex(ValueError, "直接登录"):
                session(False, messages=prefix + bad)
        with self.assertRaisesRegex(ValueError, "直接登录"):
            session(False, messages=prefix + b"[ 57.000000]: exec: pid 406 authorizationhos\n" + SUCCESS)
        with self.assertRaisesRegex(ValueError, "登录汇总"):
            session(False, messages=prefix + SUCCESS.replace(b"up=63", b"up=91"))
        with self.assertRaisesRegex(ValueError, "失败事件"):
            session(False, messages=prefix + SUCCESS.replace(b"kind=20", b"kind=29"))

    def test_authorization_between_last_wait_and_desktop_needs_same_session_success(self):
        # Leave the earlier UserSelector launch in place and keep events in time order.
        events = DIRECT_MESSAGES.partition(b"[ 56.000000]")[0] + ACCOUNT + b"0x1200\n"
        session(False, messages=events.replace(b"53.500000", b"56.000000") + SUMMARY)
        late = events.replace(b"53.500000", b"56.000001")
        session(False, messages=late + SUCCESS)
        for bad in (SUMMARY, SUCCESS.replace(b"pid=217", b"pid=218"), SUCCESS.replace(b"kind=20", b"kind=8"),
                    SUCCESS.replace(b"agent=0 login=1", b"agent=1 login=0"),
                    SUCCESS.replace(b"=57", b"=56"), SUCCESS.replace(b"=57", b"=58")):
            with self.subTest(summary=bad), self.assertRaisesRegex(ValueError, "直接登录"):
                session(False, messages=late + bad)
        for invalid in (late.replace(b"56.000001", b"58.000001"), late.replace(b"SecurityAgent", b"other"),
                        late.replace(b"UserSelector", b"other")):
            with self.subTest(events=invalid), self.assertRaisesRegex(ValueError, "直接登录"):
                session(False, messages=invalid + SUCCESS)

    def test_ambiguous_authentication_failures_and_unknown_build_are_unproven(self):
        failure = (PAM_HEADER + PAM_FAILURE).encode()
        with self.assertRaisesRegex(ValueError, "失败事件"):
            session(False, messages=DIRECT_MESSAGES + ACCOUNT + b"0x1200\n" + failure)
        with self.assertRaisesRegex(ValueError, "26C5035r"):
            session(False, messages=DIRECT_MESSAGES.replace(b"26C5035r", b"other") + ACCOUNT + b"0x1200\n" + SUMMARY)
        unrelated = failure.replace(b"kind=7 code=9", b"kind=20 code=0")
        with self.assertRaises(ValueError):
            session(False, messages=DIRECT_MESSAGES + ACCOUNT + b"0x1200\n" + unrelated)
        with self.assertRaisesRegex(ValueError, "直接登录"):
            session(False, rows=(*DIRECT[:3], DESKTOP), messages=DIRECT_MESSAGES + ACCOUNT + b"0x1200\n" + SUCCESS)

    def test_observer_must_confirm_both_matching_tags(self):
        with patch.object(signin, "verify"), redirect_stdout(StringIO()) as output:
            for observers in ([], OBSERVED[:2], OBSERVED[2:],
                              ["--observed-setup", SECOND, "--observed-login", TAG]):
                self.assertEqual(signin.main(ARGS + observers), 1)
            self.assertNotIn("PASS", output.getvalue())
            self.assertIn("未证实", output.getvalue())
        with patch.object(signin, "verify", side_effect=ValueError("缺少桌面")), redirect_stdout(StringIO()):
            self.assertEqual(signin.main(ARGS + OBSERVED), 1)


class SnapshotPairTests(unittest.TestCase):
    def test_snapshot_manifest_requires_auth_on_a_separate_preset_volume(self):
        initial = snapshot_trial(0)
        args = initial["boot_args"]
        display = {k: v for k, v in initial.items() if k not in signin.RAM_SEEDS}
        display["boot_args"] = args.replace("lab=1 ", "")
        self.assertEqual(signin.ram.snapshot_mode(display), "save")
        with patch.object(Path, "read_text", return_value=json.dumps(initial)):
            self.assertEqual(signin.manifest(TAG, snapshot=True), initial)
            with self.assertRaises(ValueError):
                signin.manifest(TAG)
        invalid = (display, trial(0), dict(initial, goal="display"), dict(initial, account_policy=False),
                   dict(initial, login_log=False), dict(initial, ram_first_install=True),
                   dict(initial, autoLoginUser=True), dict(initial, snapshot="restore"),
                   dict(initial, ram_seed_identity=initial["seed_identity"]), dict(initial, ram_seed_sha256="0" * 64),
                   dict(initial, boot_args=args.replace("q8s=1", "")), dict(initial, boot_args=args + " q8s=1"),
                   dict(initial, boot_args=args + " auto-login=1"),
                   dict(initial, boot_args=args.replace("q8b-shot=110", "")))
        for data in invalid:
            with self.subTest(data=data), patch.object(Path, "read_text", return_value=json.dumps(data)):
                with self.assertRaises(ValueError):
                    signin.manifest(TAG, snapshot=True)

    def test_snapshot_pair_binds_order_original_store_and_both_seeds(self):
        first, second = snapshot_trial(0), snapshot_trial(1, seconds=112)
        signin.check_pair(first, second, snapshot=True)
        with self.assertRaises(ValueError):
            signin.check_pair(first, second)
        for key in (*signin.COMPONENTS, *signin.RAM_SEEDS, "seed_identity", "data_uuid", "store_generation",
                    "delta_blocks", "boot_id", "boot_before"):
            with self.subTest(key=key), self.assertRaises(ValueError):
                signin.check_pair(first, {**second, key: "4" * 64}, snapshot=True)
        for index in (0, 1):
            for key in ("store_before", "store_after", "snapshot"):
                pair = [first, second]
                pair[index] = {**pair[index], key: ("restore", "save")[index] if key == "snapshot" else "4" * 64}
                with self.subTest(index=index, key=key), self.assertRaises(ValueError):
                    signin.check_pair(*pair, snapshot=True)
        with self.assertRaisesRegex(ValueError, "静态启动参数"):
            signin.check_pair(first, dict(second, boot_args=second["boot_args"] + " test=1"), snapshot=True)

    def test_snapshot_result_is_well_formed_on_both_sides_and_identical(self):
        first, second = snapshot_trial(0), snapshot_trial(1)
        result = first["snapshot_result"]
        for change in (dict(source_tag=SECOND), dict(seed=first["seed_identity"]), dict(payload_sha256="A" * 64),
                       dict(payload_sha256="f" * 63), dict(payload_sha256=None), dict(records=0), dict(records=163841),
                       dict(records=True), dict(payload_bytes=4096.0), dict(payload_bytes=0), dict(extra=1)):
            bad = result | change
            with self.subTest(change=change), self.assertRaises(ValueError):
                signin.check_pair(dict(first, snapshot_result=bad), dict(second, snapshot_result=bad), snapshot=True)
        for changed in (None, {}, dict(result, records=2), dict(result, records=True), dict(result, payload_bytes=4097),
                        dict(result, payload_sha256="c" * 64)):
            with self.subTest(result=changed), self.assertRaises(ValueError):
                signin.check_pair(first, dict(second, snapshot_result=changed), snapshot=True)
        maximum = dict(result, records=163840, payload_bytes=2 * 1024**2)
        signin.check_pair(dict(first, snapshot_result=maximum), dict(second, snapshot_result=maximum), snapshot=True)

    def test_both_boots_require_preset_account_authorization_and_desktop(self):
        for first in (True, False):
            session(first, snapshot=True)
            session(first, snapshot=True, messages=PRESET_LOGIN + SUCCESS)
            for status in (b"0", b"0x1200", b"0x1109"):
                with self.subTest(first=first, status=status), self.assertRaisesRegex(ValueError, "QcomMacosUser"):
                    session(first, snapshot=True, messages=DIRECT_MESSAGES + ACCOUNT + status + b"\n" + SUMMARY)
            for rows in ((*SLOTS, DESKTOP), DIRECT, (*DIRECT[:3], DESKTOP)):
                with self.assertRaises(ValueError):
                    session(first, snapshot=True, rows=rows)
            for bad in (PRESET_LOGIN.replace(b"authorizationhos", b"other") + SUMMARY,
                        PRESET_LOGIN + (PAM_HEADER + PAM_FAILURE).encode(), PRESET_LOGIN + SUMMARY + CREATE + b"\n",
                        PRESET_LOGIN + SUCCESS.replace(b"pid=217", b"pid=999"), PRESET_LOGIN):
                with self.assertRaises(ValueError):
                    session(first, snapshot=True, messages=bad)

    def test_ram_evidence_must_cover_every_slot(self):
        good = (0, {}, {}, RAM_STORE)
        for bad in (STORE, RAM_STORE.replace("wr=1", "wr=0"), RAM_STORE.replace("cm=0", "cm=1"),
                    RAM_STORE.replace("fail=0", "fail=1"),
                    RAM_STORE.replace("invalid=0", "invalid=1"), RAM_STORE.replace("offline=0", "offline=1"),
                    RAM_STORE.replace(RAM_ID, "a" * 64), RAM_STORE + "\n" + RAM):
            with self.subTest(sample=bad), self.assertRaises(ValueError):
                signin.check_storage([good, (2, {"login": "217"}, {}, bad), good], RAM_ID, snapshot=True)

    def test_timing_needs_successful_desktop_and_unambiguous_supply(self):
        with tempfile.TemporaryDirectory() as scratch, patch.object(signin, "CAPTURES", Path(scratch)):
            path = Path(scratch) / TAG / "timing.json"
            path.parent.mkdir()
            report = desktop_timing(TAG)
            times = report["elapsed_s"]
            no_marker = {key: value for key, value in times.items() if key != "auto_boot"}
            no_restart = {key: value for key, value in times.items() if key != "firmware_restart"}
            for change in (dict(tag=SECOND), dict(goal="display"), dict(passed=False), dict(passed=1),
                           dict(elapsed_s=no_marker), dict(elapsed_s=no_restart), dict(elapsed_s=dict(times, power_on=7.2)),
                           dict(elapsed_s=dict(times, auto_boot=4)), dict(elapsed_s=dict(times, firmware_restart=8)),
                           dict(elapsed_s=dict(times, kernel_poweroff=True)), dict(elapsed_s=dict(times, adb=2))):
                path.write_text(json.dumps(report | change))
                with self.subTest(change=change), self.assertRaises(ValueError):
                    signin.snapshot_power(TAG)

    def test_each_round_requires_its_own_manual_confirmation(self):
        with patch.object(signin, "verify", return_value=("auto_boot", "power_on")), redirect_stdout(StringIO()) as out:
            for observers in ([], OBSERVED, SNAPSHOT_OBSERVED[:2], SNAPSHOT_OBSERVED[2:],
                              ["--observed-first", SECOND, "--observed-second", TAG]):
                self.assertEqual(signin.main(ARGS + ["--snapshot"] + observers), 1)
            self.assertEqual(signin.main(ARGS + SNAPSHOT_OBSERVED), 1)
            self.assertNotIn("PASS", out.getvalue())


def write_capture(root, index, *, snapshot=False):
    """Build synthetic inputs for the actual m3b-logs subprocess, including a GOP test pattern."""
    # Different observation windows require the verifier to use each boot's own timer.
    seconds = 112 if index else 140
    rounds = 1 + seconds // 2
    info = snapshot_trial(index, seconds=seconds) if snapshot else trial(index, seconds=seconds)
    tag = info["tag"]
    path = root / tag
    path.mkdir()
    (path / "trial.json").write_text(json.dumps(info))
    (path / "XNU_PREBOOT.LOG").write_text(
        f"QFB2 id=0x{tag[4:]}\nQFB2 kernel=262144 seed=1\nQFD3 restored kernel blocks=1 base=142950400\n"
        "Verified QFB2 crc32=0x12345678\nBootMode: ONESHOT_BUNDLE\nRamdisk: 1 bytes\n"
        "BOOT_XNU.FLAG consumed: YES\nArgsSource: QFB2\nDarwinBoot read entire QFB2 kernel from memory\n"
        f"Q8B RTC: unavailable\nBootArgs: {info['boot_args']}\n")
    early = b'vm: "vm_compressor_mode" is 2\n'
    prefix = f"Q8BLOG01\ntotal_bytes={len(early)}\nsec_pos={len(early)}\ncur_lba=17\nerrs=0\n".encode()
    (path / "early.bin").write_bytes(prefix.ljust(BLOCK, b"\0") + early.ljust(239 * BLOCK, b"\0"))
    store = bytearray(81 * BLOCK)
    struct.pack_into("<8sIIQ32sI", store, 0, b"SHNGDATA", 1, 64, 2621440, bytes.fromhex(info["seed_identity"]), 1)
    struct.pack_into("<I", store, 60, zlib.crc32(store[:60]))
    store[BLOCK] = 1
    (path / "store.bin").write_bytes(store)
    if snapshot:
        (path / "timing.json").write_text(json.dumps(desktop_timing(tag)))
    else:
        volume = {key: info[key] for key in ("tag", "boot_id_after", "store_after", "store_generation")}
        volume.update(header_sha256=hashlib.sha256(store).hexdigest(), setup_done=True,
                      first_home=dict(uid=501, file_id=1212))
        (path / "volume-state.json").write_text(json.dumps(volume))
    pixels = b"\0\0\0\0\xff\xff\xff\0" * (graphics.STRIDE * graphics.HEIGHT // 8)
    frame = graphics.FRAME_HEADER.pack(b"SHEXR001", graphics.FRAME_BYTES - 16, 0, b"M2VCACH1", 1,
                                       b"/", 1, 17, 0o600, 0, 0, len(pixels) + 16, (tag + ".bgrx").encode(),
                                       b"SHOT", graphics.WIDTH, graphics.HEIGHT, graphics.STRIDE)
    (path / "display.bin").write_bytes(frame + pixels)

    reader = runpy.run_path(str(signin.ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
    messages = (b"exec: pid 1 launchd\npid 1 kern.initproc_spawned=1\nexec: pid 2 xpcproxy\n"
                b"[Event: mount-phase-1] Doing boot task\n[Event: mount-phase-2] Doing boot task\n"
                b"[Event: init-with-data-volume] Doing boot task\n"
                b"exit: pid 3 apfs_boot_util status 0\nexit: pid 4 apfs_boot_util status 0\n"
                b"owner Data: GPU addon 16 files, 0 written, 16 same, 0 failed (0); "
                b"GPUBundles stage 5, status 0, protected 41 (0)\nexec: pid 200 QcomMacosRender\n")
    if snapshot:
        result = info["snapshot_result"]
        source = result["source_tag"]
        event = f"armed source={source}"
        if index:
            event = f"restored source={source} records={result['records']} bytes={result['payload_bytes']}"
        messages = f"[Q8B] snapshot {event}\n".encode() + messages
        messages += f"exit: pid 8 apfs_boot_util status 0x5{index + 1}00\n".encode()
        messages += f"[Q8B] snapshot marker mode={index + 1} source={source}\n".encode()
        messages += PRESET_LOGIN + (SUCCESS if index else SUMMARY)
    else:
        messages += b"[Q8B] persistent login period=2000 ms\n"
        if index:
            messages += DIRECT_MESSAGES + ACCOUNT + b"0x1200\n" + SUCCESS
        else:
            messages += b"exec: pid 705 Setup Assistant\n" + ACCOUNT + b"0\n" + SUMMARY
    blocks = reader["LOG_BLOCKS"]
    window = bytearray(blocks * BLOCK)
    header_bytes = sum(reader[name].size for name in ("HEADER", "EXPORT", "EXPORT3", "DIAG4", "MSG5"))
    header = dict(magic=b"SHLOG001", version=5, header_bytes=header_bytes, boot_id=index + 1,
                  first_lba=31246080 - blocks, window_blocks=blocks, msg_first=1, msg_blocks=1,
                  msg_bytes=len(messages), slot_first=2, slot_blocks=1, slot_count=rounds,
                  slots_written=rounds, uptime_s=seconds, rounds=rounds, write_errors=0, gpt_open=0,
                  gpt_last=0, state=2, tag=tag.encode())
    reader["HEADER"].pack_into(window, 0, *(header[key] for key in reader["FIELDS"]))
    struct.pack_into("<11I", window, reader["HEADER"].size, 0, graphics.EXPORT_BLOCKS, graphics.FRAME_BYTES,
                     12, graphics.EXPORT_BLOCKS, 0, 0, 1, 0, len(messages), 0)
    window[BLOCK:BLOCK + len(messages)] = messages
    rows = DIRECT if index or snapshot else SLOTS
    storage = RAM_STORE if snapshot else STORE
    published = f"1/12/{zlib.adler32(pixels):08x}"
    for number in range(header["slots_written"]):
        ui = rows[number] if number < len(rows) else desktop_slot(58 + 2 * (number - len(rows)))
        ws = ui.split("ws=")[1].split()[0]
        exported = 2 * number >= seconds - 30
        shot = published if exported else "0/0/00000000"
        copies = 12 if exported else 11
        slot = (f"#slot {number} t={2 * number}s tag={tag}\n[initproc] pid=1 name=launchd\n"
                "[mem] max=12256MiB actual=12256MiB sane=12000MiB\n"
                "A files=16 wr=0 same=16 fail=0 err=0 mount=5/0 mount2=0/-1\n"
                f"{ui.replace(RAM, storage)}\n[q8b-gop] stage=10 reg=1 ws={ws} open=1/1 copy={copies} "
                f"surface=1 cpu=0/1 retire=1 fail=0 shot={shot}\n").encode()
        start = (2 + number) * BLOCK
        window[start:start + BLOCK] = slot.ljust(BLOCK, b"\0")
    checkpoint = f"SHSTG001\ntag={tag}\nsequence=1\npid=1\nstage=Data mount returned result=0\n"
    window[-BLOCK:] = checkpoint.encode().ljust(BLOCK, b"\0")
    (path / "logwin.bin").write_bytes(window)


class SigninIntegrationTests(unittest.TestCase):
    def test_snapshot_pair_with_independent_boot_and_power_evidence(self):
        with tempfile.TemporaryDirectory() as scratch, patch.object(signin, "CAPTURES", Path(scratch)):
            root = Path(scratch)
            for index in (0, 1):
                write_capture(root, index, snapshot=True)
            before = {p: p.stat().st_mtime_ns for p in root.glob("*/*")}
            with redirect_stdout(StringIO()) as output:
                code = signin.main(["--snapshot", *ARGS, *SNAPSHOT_OBSERVED])
            self.assertEqual(code, 0, output.getvalue())
            self.assertIn(f"{TAG} save，自动重启（auto_boot）", output.getvalue())
            self.assertIn(f"{SECOND} restore，外部断电后上电（power_on）", output.getvalue())
            self.assertIn("[RAM snapshot] PASS", output.getvalue())
            self.assertNotIn("冷启动", output.getvalue())
            self.assertEqual(before, {p: p.stat().st_mtime_ns for p in root.glob("*/*")})
            # Change just the recovered file marker in SHLOG001, keeping both manifests intact.
            with (root / SECOND / "logwin.bin").open("r+b") as stream:
                stream.seek(BLOCK)
                messages = stream.read(BLOCK)
                marker = f"snapshot marker mode=2 source={TAG}".encode()
                self.assertIn(marker, messages)
                stream.seek(BLOCK)
                stream.write(messages.replace(marker, f"snapshot marker mode=2 source={SECOND}".encode()))
            with self.assertRaisesRegex(ValueError, "desktop"):
                signin.verify(TAG, SECOND, snapshot=True)
            with (root / SECOND / "store.bin").open("r+b") as stream:
                stream.seek(BLOCK)
                stream.write(b"\x03")
            with self.assertRaisesRegex(ValueError, "位图"):
                signin.check_volumes(TAG, SECOND, snapshot=True)

    def test_round_35_direct_login_with_empty_summary(self):
        tag = "m3b-efc4bda1"
        path = signin.CAPTURES / tag / "logwin.bin"
        if not path.is_file():
            self.skipTest("Requires local round 35 RAM login capture")
        reader = runpy.run_path(str(signin.ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
        blob = path.read_bytes()
        header = reader["header"](blob)
        messages = reader["messages"](blob, header)
        self.assertIn(b"loginlog status=0 up=798 scanned=0 count=0 ", messages)
        slots = list(graphics._slots(blob, header, tag))
        signin.check_direct(slots, messages)
        signin.check_desktop_transition(slots, first=False, uptime=798, autoreset=840)
        # Round 35 is evidence for one provisioned RAM login, predating the snapshot selector.
        info = signin.timeline.read_manifest(path.with_name("trial.json"))
        self.assertIsNone(signin.ram.snapshot_mode(info))
        with self.assertRaises(ValueError):
            signin.manifest(tag, snapshot=True)
        self.assertIn(b"exec: pid 488 authorizationhos\n", messages)
        signin.check_session(blob, header, messages, tag, True, identity=info["ram_seed_identity"],
                             autoreset=840, snapshot=True)

    def test_round_37_38_home_persists_even_when_password_login_fails(self):
        tags = ("m3b-ada15515", "m3b-eb49e8af")
        if not all((signin.CAPTURES / tag / "volume-state.json").is_file() for tag in tags):
            self.skipTest("Requires both local UFS login captures")
        trials = signin.check_volumes(*tags)
        reader = runpy.run_path(str(signin.ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
        for index, trial in enumerate(trials):
            tag, autoreset = signin.timeline._metadata(trial)
            trial_identity = trial["seed_identity"]
            blob = (signin.CAPTURES / tag / "logwin.bin").read_bytes()
            header = reader["header"](blob)
            messages = reader["messages"](blob, header)
            signin.check_account(messages, (0, 18)[index])
            self.assertEqual(messages.count(b"kind=7 code=9 "), 2 - index)
            self.assertEqual(messages.count(b"kind=23 code=5103 "), 1 - index)
            slots = list(graphics._slots(blob, header, tag))
            if index == 0:
                with self.assertRaisesRegex(ValueError, "APFS"):
                    signin.check_apfs(messages, slots)
            else:
                signin.check_apfs(messages, slots)
            signin.check_storage(slots, trial_identity)
            when, ui, gop, early = slots[0]
            damaged = early.replace("wr=0 fail=0", "wr=1 fail=0")
            with self.assertRaisesRegex(ValueError, "接管前"):
                signin.check_storage([(when, ui, gop, damaged), *slots[1:]], trial_identity)
            self.assertEqual(len(slots), (415, 241)[index])
            self.assertEqual(any(ui["setup"] != "0" for _, ui, _, _ in slots), index == 0)
            self.assertTrue(all(ui["finder"] == ui["dock"] == "0" for _, ui, _, _ in slots))
            with self.assertRaisesRegex(ValueError, "失败事件"):
                signin.check_session(blob, header, messages, tag, index == 0,
                                     identity=trial_identity, autoreset=autoreset)

    def test_partial_runtime_is_rejected_even_if_renderd_started(self):
        check = runpy.run_path(str(signin.VERIFY))["check_login_runtime"]
        row = "A files=16 wr=4 same=12 fail=0 err=0 mount=5/0"
        events = ("owner Data: GPU addon 16 files, 4 written, 12 same, 0 failed (0); "
                  "GPUBundles stage 5, status 0, protected 41 (0)\nexec: pid 249 QcomMacosRender\n")
        with redirect_stdout(StringIO()):
            check(row, events, 16)
        for field in ("wr=4", "same=12", "fail=0", "err=0", "mount=5/0"):
            with self.subTest(field=field), self.assertRaises(ValueError):
                check(row.replace(field, field + "1"), events, 16)
        for missing in ("protected 41 (0)", "QcomMacosRender", "12 same"):
            with self.subTest(missing=missing), self.assertRaises(ValueError):
                check(row, events.replace(missing, ""), 16)

    def test_read_only_pair_with_real_desktop_parser_and_replayed_boot_id(self):
        with tempfile.TemporaryDirectory() as scratch, patch.object(signin, "CAPTURES", Path(scratch)):
            root = Path(scratch)
            for index in (0, 1):
                write_capture(root, index)
            before = {p: p.stat().st_mtime_ns for p in root.glob("*/*")}
            with redirect_stdout(StringIO()) as output:
                code = signin.main(ARGS + OBSERVED)
            self.assertEqual(code, 0, output.getvalue())
            self.assertIn("PASS", output.getvalue())
            self.assertEqual(before, {p: p.stat().st_mtime_ns for p in root.glob("*/*")})
            state = root / SECOND / "volume-state.json"
            original = state.read_bytes()
            changed = json.loads(original)
            changed["first_home"]["file_id"] += 1
            state.write_text(json.dumps(changed))
            with self.assertRaisesRegex(ValueError, "主目录文件标识"):
                signin.verify(TAG, SECOND)
            state.write_bytes(original)
            with (root / SECOND / "logwin.bin").open("r+b") as stream:
                stream.seek(16)
                stream.write(struct.pack("<Q", 1))
            with self.assertRaisesRegex(ValueError, "启动标识"):
                signin.verify(TAG, SECOND)
            (root / TAG / "display.bin").write_bytes(b"")
            with self.assertRaisesRegex(ValueError, "desktop"):
                signin.verify(TAG, SECOND)


if __name__ == "__main__":
    unittest.main()
