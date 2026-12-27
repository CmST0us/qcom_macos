"""Exercise resident M4 staging with a one-page DBR fixture and the cached board DTS."""
from itertools import combinations, product
import hashlib
import json
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
import uuid

ROOT = Path(__file__).resolve().parents[2]
UNIXNU = ROOT / "third_party/UniXNU"
sys.path.insert(0, str(ROOT / "scripts/lib"))
import m4_standalone  # noqa: E402
from mk_esp_image import parse_kv_config  # noqa: E402

RENDERER = "GPUBundles/XnuCpuMetal.bundle/Contents/Helpers/q8b-renderd"
POLICY_IMPORT = b"_ODRecordAuthenticationAllowed"


def trust_fixture(counts):
    modules = bytearray()
    offsets = []
    for index, count in enumerate(counts):
        offsets.append(4 * (len(counts) + 1) + len(modules))
        modules.extend(struct.pack("<I16sI", 2, bytes([index]) * 16, count) + bytes(24 * count))
    return struct.pack(f"<{len(counts) + 1}I", len(counts), *offsets) + modules


def diagnostic_fixture(label, program, *, login, symbol=None, kind=1, entitlement=None):
    # One signed page with an optional LC_SYMTAB and a single nlist_64.
    commands = body = b""
    if symbol:
        strings = b"\0" + symbol + b"\0"
        commands = struct.pack("<6I", 2, 24, 72, 1, 88, len(strings))
        body = struct.pack("<IBBHQ", 1, kind, 0, 0, 0) + strings
    header = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0x81000002, 2,
                         2 if symbol else 1, 16 + len(commands), 0, 0)
    limit = 48 + len(commands) + len(body)
    identifier = label.encode() + b"\0"
    hashes = 44 + len(identifier)
    slots = 2 if entitlement else 1
    start = 12 + 8 * slots
    length = start + hashes + 32
    binary = header + commands + struct.pack("<4I", 0x1D, 16, limit, length) + body
    directory = struct.pack(">9I4BI", 0xFADE0C02, hashes + 32, 0x20001, 2, hashes, 44,
                            0, 1, limit, 32, 2, 0, 14, 0) + identifier + hashlib.sha256(binary).digest()
    binary += struct.pack(">5I", 0xFADE0CC0, length, slots, 0, start)
    if entitlement:
        binary += struct.pack(">2I", entitlement, start)
    binary += directory
    item = hashlib.sha256(directory).digest()[:20] + bytes([2, 0, 0, 0])
    trust = trust_fixture([1, 1, 1, 1, 7])[:-24] + item
    job = dict(Label=label, ProgramArguments=["/" + program], RunAtLoad=True,
               ProcessType="Background", LaunchOnlyOnce=True)
    if login:
        job["UserName"] = "nobody"
    return {program: (0o755, binary), f"Library/LaunchDaemons/{label}.plist": (0o644, plistlib.dumps(job))}, trust


def account_fixture(**kwargs):
    return diagnostic_fixture(m4_standalone.ACCOUNT_JOB, m4_standalone.ACCOUNT_PROGRAM, login=True, **kwargs)


def loginlog_fixture(**kwargs):
    return diagnostic_fixture(m4_standalone.LOGINLOG_JOB, m4_standalone.LOGINLOG_PROGRAM, login=False, **kwargs)


def auth_fixture(account, loginlog):
    files = {**account[0], **loginlog[0]}
    trust = trust_fixture([1, 1, 1, 1, 8])[:-48] + account[1][-24:] + loginlog[1][-24:]
    return files, trust


def addon_fixture(path, files):
    writer = runpy.run_path(str(UNIXNU / "scripts/addon-add-dir.py"))["write"]
    writer(path, [(RENDERER, 0o755, b"fixture"), *((name, *entry) for name, entry in files.items())])
    return path.read_bytes()


def seed_fixture(volume):
    page = bytearray(4096)
    page[32:36] = b"APSB"
    page[240:256] = volume.bytes
    return struct.pack("<8sIIQQQQ", b"DBRDISK1", 1, 4096, 10 * 1024**3, 1, 0, 4096) + page


class StandaloneM4(unittest.TestCase):
    def test_only_the_selected_ram_diagnostic_can_be_staged(self):
        regular = trust_fixture([1, 1, 1, 1, 6])
        bootlog, log_trust = diagnostic_fixture(m4_standalone.BOOTLOG_JOB, m4_standalone.BOOTLOG_PROGRAM, login=False)
        account, login_trust = account_fixture(symbol=POLICY_IMPORT)
        auth_files, auth_trust = auth_fixture((account, login_trust), loginlog_fixture())
        # Match M4RamTrial's independent counts (absent, present, repeated)
        # for all three probes, with or without one unrelated trust entry.
        trusts = []
        for boot, user, log, other in product(range(3), range(3), range(3), range(2)):
            records = (log_trust[-24:] * boot + login_trust[-24:] * user + auth_trust[-24:] * log
                       + struct.pack("<20sI", b"other", 2) * other)
            count = len(records) // 24
            base = trust_fixture([1, 1, 1, 1, 6 + count])
            trusts.append(base[:len(regular)] + records)
        probes = {**bootlog, **auth_files}
        with tempfile.TemporaryDirectory() as folder:
            addon = Path(folder) / "kernel.macho.gpuaddon"
            variants = [({}, regular, {}), (bootlog, log_trust, {"activation": True}),
                        (account, login_trust, {"login": True}), (auth_files, auth_trust, {"auth": True})]
            accepted = 0
            for mask in product((False, True), repeat=len(probes)):
                files = {name: probes[name] for name, present in zip(probes, mask) if present}
                payload = addon_fixture(addon, files)
                for expected, expected_trust, options in variants:
                    for index, trust in enumerate(trusts):
                        with self.subTest(mask=mask, options=options, trust=index):
                            if files == expected and trust == expected_trust:
                                m4_standalone.validate_sidecars(payload, trust, **options)
                                accepted += 1
                            else:
                                with self.assertRaises(SystemExit):
                                    m4_standalone.validate_sidecars(payload, trust, **options)
            self.assertEqual(accepted, len(variants))
            for activation, login, auth in product((False, True), repeat=3):
                if sum((activation, login, auth)) > 1:
                    with self.assertRaisesRegex(SystemExit, "one RAM diagnostic mode"):
                        m4_standalone.validate_sidecars(payload, auth_trust, activation=activation,
                                                        login=login, auth=auth)

            (program, (_, executable)), (plist, (_, job_data)) = account.items()
            wrong_user = plistlib.loads(job_data)
            del wrong_user["UserName"]
            for mode, binary, job in ((0o644, executable, job_data), (0o755, executable[:-1], job_data),
                                      (0o755, executable, plistlib.dumps(wrong_user)), (0o755, executable, b"bad")):
                payload = addon_fixture(addon, {program: (mode, binary), plist: (0o644, job)})
                with self.assertRaises(SystemExit):
                    m4_standalone.validate_sidecars(payload, login_trust, login=True)

    def test_account_policy_requires_the_signed_account_import(self):
        with tempfile.TemporaryDirectory() as folder:
            addon = Path(folder) / "kernel.macho.gpuaddon"
            for kwargs in ({}, {"symbol": POLICY_IMPORT, "kind": 0xF}, {"symbol": POLICY_IMPORT + b"Extra"},
                           {"symbol": POLICY_IMPORT}):
                with self.subTest(**kwargs):
                    account = account_fixture(**kwargs)
                    payload = addon_fixture(addon, account[0])
                    flags = {}
                    m4_standalone.validate_sidecars(payload, account[1], login=True, trial_flags=flags)
                    if kwargs == {"symbol": POLICY_IMPORT}:
                        self.assertEqual(flags, {"account_policy": True})
                        continue
                    self.assertEqual(flags, {})
                    files, trust = auth_fixture(account, loginlog_fixture(symbol=POLICY_IMPORT))
                    with self.assertRaisesRegex(SystemExit, "account policy"):
                        m4_standalone.validate_sidecars(addon_fixture(addon, files), trust, auth=True)

    def test_auth_validates_both_helpers_jobs_and_distinct_hashes(self):
        account = account_fixture(symbol=POLICY_IMPORT)
        loginlog = loginlog_fixture()
        files, trust = auth_fixture(account, loginlog)
        with tempfile.TemporaryDirectory() as folder:
            addon = Path(folder) / "kernel.macho.gpuaddon"
            payload = addon_fixture(addon, files)
            first, second = trust[-48:-24], trust[-24:]
            m4_standalone.validate_sidecars(payload, trust[:-48] + second + first, auth=True)
            for duplicate in (first, second):
                for bad in (trust[:-48] + duplicate * 2, trust[:-72] + duplicate + first + second):
                    with self.assertRaisesRegex(SystemExit, "trust module"):
                        m4_standalone.validate_sidecars(payload, bad, auth=True)
            for helper, other in ((account, loginlog), (loginlog, account)):
                program, plist = helper[0]
                other_program, other_plist = other[0]
                mode, binary = files[program]
                damaged = binary[:24] + bytes([binary[24] ^ 1]) + binary[25:]
                job = plistlib.loads(files[plist][1])
                job["UserName"] = "nobody" if helper is loginlog else "root"
                for name, entry in ((program, (0o644, binary)), (program, (mode, damaged)),
                                    (program, files[other_program]), (plist, files[other_plist]),
                                    (plist, (0o755, files[plist][1])), (plist, (0o644, plistlib.dumps(job)))):
                    with self.subTest(name=name), self.assertRaises(SystemExit):
                        altered = addon_fixture(addon, {**files, name: entry})
                        m4_standalone.validate_sidecars(altered, trust, auth=True)
            a, b = m4_standalone.ACCOUNT_PROGRAM, m4_standalone.LOGINLOG_PROGRAM
            swapped = addon_fixture(addon, {**files, a: files[b], b: files[a]})
            with self.assertRaisesRegex(SystemExit, "signing identifier"):
                m4_standalone.validate_sidecars(swapped, trust, auth=True)
            for slot in (5, 7):
                files, trust = auth_fixture(account, loginlog_fixture(entitlement=slot))
                with self.assertRaisesRegex(SystemExit, "entitlements"):
                    m4_standalone.validate_sidecars(addon_fixture(addon, files), trust, auth=True)

    def test_trial_cli_is_one_shot_and_mutually_exclusive(self):
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            volume = uuid.UUID(int=1)
            (work / "kernel").write_bytes(str(volume).encode())
            (work / "seed").write_bytes(seed_fixture(volume))
            command = ["bash", ROOT / "scripts/30-storage/stage-payload.sh", "--profile", "m3b-resume",
                       "--out-dir", work / "stage", "--mount-runtime", work, "--kernel", work / "kernel",
                       "--vroot", work / "kernel", "--data-ramdisk", work / "seed"]
            env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", Q8B_PYTHON=sys.executable)
            for pair in combinations(("--trial-bootlog", "--trial-account", "--trial-auth"), 2):
                result = subprocess.run([*command, *pair], env=env, capture_output=True, text=True)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn("not allowed with argument", result.stderr)
            for mode, error in (("auto", "one-shot"), ("oneshot", "loginlog")):
                result = subprocess.run([*command, "--trial-auth", "--boot-mode", mode],
                                        env=env, capture_output=True, text=True)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(error, result.stderr)

    def test_repack_invalidation_and_device_lock(self):
        import m3b_bundle
        from m3b_trial import pending_trial, trial_lock

        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            manifest, payload, armed = (out / name for name in ("trial.json", "BOOT_XNU.FLAG", "armed.json"))
            for path in (manifest, payload, armed):
                path.write_bytes(b"previous")
            with trial_lock(out):
                with self.assertRaisesRegex(SystemExit, "in progress"):
                    m3b_bundle.pack(out, out, 120)
                self.assertEqual(manifest.read_bytes(), b"previous")
            with self.assertRaises(FileNotFoundError):
                m3b_bundle.pack(out, out, 120)
            self.assertFalse(manifest.exists())
            self.assertFalse(payload.exists())
            with pending_trial(out) as work:
                for path in (manifest, payload):
                    (work / path.name).write_bytes(b"next")
                with self.assertRaisesRegex(SystemExit, "in progress"):
                    with trial_lock(out):
                        self.fail("device acquired the packer's lock")
                self.assertFalse(manifest.exists())
            self.assertEqual(armed.read_bytes(), b"previous")
            for path in (manifest, payload):
                self.assertEqual(path.read_bytes(), b"next")
                self.assertEqual(path.stat().st_mode & 0o777, 0o600)

    def test_make_stage_failure_cannot_reuse_a_previous_bundle(self):
        # Exercise the normal make entry points in an isolated staging tree.
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name in ("scripts/lib/m3b_trial.py", "mk/30-storage.mk"):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / name, root / name)
            (root / "Makefile").write_text("RUN_IN_ENV = false\ninclude mk/30-storage.mk\n")
            out = root / "build/m3b/trial"
            out.mkdir(parents=True)
            (out / "armed.json").write_text("active")
            for target in ("m3b-pack", "m4-gop-pack", "m4-pack"):
                with self.subTest(target=target):
                    (out / "trial.json").write_text("old")
                    (out / "BOOT_XNU.FLAG").write_text("old")
                    result = subprocess.run(["make", target], cwd=root, capture_output=True, text=True)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertFalse((out / "trial.json").exists(), result.stderr)
                    self.assertEqual(list(out.iterdir()), [out / "armed.json"])
                    self.assertEqual((out / "armed.json").read_text(), "active")

    def test_auth_and_login_trial_manifests(self):
        import m3b_bundle
        from m4_activation import uses_trial_clock
        from test_m4_seed_layout import fixture, packed, VOLUME

        volume = uuid.UUID(int=1)
        pages = fixture()
        pages[VOLUME][240:256] = volume.bytes
        source = packed(pages)
        kernel = (str(volume).encode() + b" writable RAM Data online [Q8B] extended RAM trace period="
                  b" process worker stacks= q8b-login-trace kernel_stack_pages=2\0 [q8b-gop]"
                  b" NativeLegacyDisplay [q8b-uart] Q8BSoftwareMetal aks-keybag")
        marker = b"[Q8B] loginlog status="
        baseline = Mock()
        baseline.stat.return_value.st_size = 142950400
        baseline.read_bytes.return_value = bytes(4096)
        account = account_fixture(symbol=POLICY_IMPORT)
        auth = auth_fixture(account, loginlog_fixture())
        # Use the complete resume profile so the 990-byte limit covers real trial arguments.
        profile = subprocess.check_output(
            ["bash", "-c", "source ./scripts/lib/common.sh\nboot_args_for_profile m3b-resume"], cwd=ROOT).strip()
        with tempfile.TemporaryDirectory() as folder, patch.object(m3b_bundle, "compress", return_value=b"test"), \
                patch.object(m3b_bundle.secrets, "randbits", return_value=1):
            stage = Path(folder)
            out = stage / "trial"

            def pack(trace, variant, *, status=marker, seconds=1440, uart=True, session="setup",
                     boot_mode="oneshot", extra=b"", ram_seed=None, first_install=False, usb=False, snapshot=None,
                     display=True, delta_base=baseline):
                helpers, trust = variant
                if session == "signin":
                    from test_m4_renderer import renderer_fixture
                    payload, trust = renderer_fixture(stage / "addon", helpers, trust)
                else:
                    payload = addon_fixture(stage / "addon", helpers)
                files = {
                    "kernel.macho": kernel + status, "kernel.macho.adt": b"adt", "kernel.macho.vroot": b"vroot",
                    "scratch-data.img": source, "kernel.macho.trustcache": trust,
                    "kernel.macho.gpuaddon": payload,
                    "BOOT_ARGS.TXT": profile + b" log-reserve=1024 apfs-boot-shim=1" + extra,
                }
                meta = dict(profile="m3b-resume", boot_mode=boot_mode, memory_mib=12256, files={},
                            adt_memory_map=["PackedRAMDisk", "GpuAddon", "TrustCache", "RootPolicies"])
                for name, data in files.items():
                    (stage / name).write_bytes(data)
                    meta["files"][name] = {"sha256": hashlib.sha256(data).hexdigest()}
                (stage / "manifest.json").write_text(json.dumps(meta))
                m3b_bundle.pack(stage, out, seconds, display=display, delta_base=delta_base,
                                session=session, uart=uart, trace=trace, ram_seed=ram_seed, first_install=first_install,
                                usb=usb, snapshot=snapshot)
                return json.loads((out / "trial.json").read_text())

            legacy = pack("login", account_fixture(), status=b"")
            self.assertNotIn("account_policy", legacy)
            login = pack("login", account, status=b"")
            self.assertIs(login["account_policy"], True)
            self.assertNotIn("login_log", login)
            trial = pack("auth", auth)
            for key in ("login_trace", "account_check", "account_policy", "login_log"):
                self.assertIs(trial[key], True)
            self.assertTrue(uses_trial_clock(trial))
            self.assertEqual(trial["ram_trial"], "setup")
            self.assertEqual(trial["boot_args"], login["boot_args"])
            ufs_kernel = marker + b" [Q8B] persistent login period= net=%u ntx=%u nrx=%u nerr=%u"
            ufs = pack("auth", auth, session="signin", status=ufs_kernel)
            self.assertTrue(ufs["persistent_login"])
            self.assertEqual(ufs["addon_files"], 16)
            self.assertNotIn("ram_trial", ufs)
            self.assertFalse(any(word.startswith("q8b-ram=") for word in ufs["boot_args"].split()))
            for word in ("data-persist=2", "data-fua=1", "q8b-login-trace=2", "vm_compressor=2"):
                self.assertEqual(ufs["boot_args"].split().count(word), 1)
            from m4_signin import persistent_login
            from m4_activation import handoff_arguments
            self.assertEqual(handoff_arguments(ufs, ["Q8B RTC: unavailable"]), ufs["boot_args"])
            for bad in ("data-reset=1", "data-init-empty=1", "lab=1", "q8b-ram=1", "data-fua=1", "autoreset=80"):
                with self.subTest(conflict=bad), self.assertRaises(ValueError):
                    persistent_login(dict(ufs, boot_args=ufs["boot_args"] + " " + bad))
            for key in ("persistent_login", "login_log", "account_policy", "profile", "base_sha256"):
                with self.subTest(missing=key), self.assertRaises(ValueError):
                    persistent_login({k: v for k, v in ufs.items() if k != key})
            for word in ("q8b-ram=1", "data-persist=0", "q8b-uart=1", "q8b-login-trace=1",
                         "q8b-shot=1410", "autoreset=1440"):
                self.assertEqual(trial["boot_args"].split().count(word), 1)
            for kwargs in ({"status": b""}, {"uart": False, "seconds": 100}, {"session": "persistent"}, {"seconds": 1441},
                           {"boot_mode": "auto"}, {"extra": b" q8b-ram=0"}, {"extra": b" q8b-rtc=0"},
                           {"extra": b" exc-name=mobileactivationd"}):
                with self.subTest(**kwargs), self.assertRaises(SystemExit):
                    pack("auth", auth, **kwargs)
            for trace, variant in (("login", auth), ("auth", account)):
                with self.assertRaises(SystemExit):
                    pack(trace, variant)
            # Both disks have the UUID compiled into this kernel, but only
            # the logical identity of the original belongs in SHNGDATA.
            alternate = stage / "lab.dbr"
            updated = fixture(10)
            updated[VOLUME][240:256] = volume.bytes
            test_seed = packed(updated)
            alternate.write_bytes(test_seed)
            reporting = marker + b" [q8b-seed] identity="
            configured = pack("auth", auth, status=reporting, ram_seed=alternate)
            self.assertEqual(configured["seed_identity"], trial["seed_identity"])
            self.assertEqual(configured["store_seed_sha256"], hashlib.sha256(source).hexdigest())
            self.assertEqual(configured["ram_seed_sha256"], hashlib.sha256(test_seed).hexdigest())
            self.assertEqual(configured["ram_seed_identity"], m3b_bundle.packed_ramdisk.seed_identity(
                *m3b_bundle.packed_ramdisk.regions(test_seed)))
            self.assertIn("lab=1", configured["boot_args"].split())

            usb_kernel = reporting + b" [q8b-usb]"
            for options in (dict(seconds=180), dict(seconds=1440), dict(ram_seed=alternate, first_install=True),
                            dict(ram_seed=alternate)):
                with self.subTest(usb_trial=options):
                    original = pack("auth", auth, status=usb_kernel, **options)["boot_args"].split()
                    self.assertNotIn("q8b-usb=1", original)
                    original.remove("fb-gpu=0")
                    original.remove("offline-legacy-pm=1")
                    enabled = pack("auth", auth, status=usb_kernel, usb=True, **options)
                    words = enabled["boot_args"].split()
                    self.assertCountEqual(words, [*original, "q8b-usb=1"])
                    self.assertTrue({"q8b-hid=1", "q8b-uart=1", "data-persist=0", "q8b-ram=1",
                                     "offline-legacy-phase=4"} <= set(words))
                    self.assertLessEqual(len(enabled["boot_args"].encode("ascii")), 990)
                    args = handoff_arguments(enabled, ["Q8B RTC: utc=1800000000 counter=4294967295 zone=0"])
                    self.assertLess(len(args.encode("ascii")), 1024)
            with self.assertRaisesRegex(SystemExit, r"\[q8b-usb\]"):
                pack("auth", auth, usb=True)
            for invalid in (dict(uart=False), dict(display=False), dict(delta_base=None),
                            dict(session="persistent"), dict(session="signin"),
                            dict(boot_mode="auto"), dict(snapshot="save"), dict(snapshot="restore")):
                with self.subTest(invalid=invalid), self.assertRaisesRegex(SystemExit, "M4_USB"):
                    pack("auth", auth, status=usb_kernel, usb=True, **invalid)
            for usb in (False, True):
                with self.assertRaisesRegex(SystemExit, "q8b-usb"):
                    pack("auth", auth, status=usb_kernel, usb=usb, extra=b" q8b-usb=1")

            fresh = pack("auth", auth, status=reporting, ram_seed=alternate, first_install=True)
            self.assertEqual(fresh["ram_layout"], "single")
            self.assertEqual(fresh["ram_seed_identity"], configured["ram_seed_identity"])
            self.assertTrue(fresh["ram_first_install"])
            self.assertNotIn("lab=1", fresh["boot_args"].split())
            self.assertEqual((stage / "scratch-data.img").read_bytes(), source)
            self.assertEqual((out / "BOOT_XNU.FLAG").stat().st_mode & 0o777, 0o600)
            with self.assertRaises(SystemExit):
                pack("auth", auth, status=reporting, first_install=True)
            self.assertFalse((out / "BOOT_XNU.FLAG").exists())
            for options in ({"status": marker}, {"session": "persistent"}, {"extra": b" lab=1"}):
                with self.subTest(options=options), self.assertRaises(SystemExit):
                    pack("auth", auth, ram_seed=alternate, **{"status": reporting, **options})
            for invalid in (source, seed_fixture(uuid.UUID(int=2)), test_seed[:-1]):
                alternate.write_bytes(invalid)
                with self.assertRaises((SystemExit, ValueError)):
                    pack("auth", auth, status=reporting, ram_seed=alternate)

    def test_m3b_requires_a_single_apfs_entry_after_the_apple_modules(self):
        writer = runpy.run_path(str(UNIXNU / "scripts/addon-add-dir.py"))["write"]
        helper = "bootshim/apfs_boot_util"
        with tempfile.TemporaryDirectory() as folder:
            addon = Path(folder) / "kernel.macho.gpuaddon"
            writer(addon, [(helper, 0o755, b"fixture")])
            payload = addon.read_bytes()

        files = m4_standalone.validate_sidecars(payload, trust_fixture([1, 1, 1, 1]))
        self.assertEqual(files, {helper.encode()})
        for counts in ([1, 1, 1], [1, 1, 1, 1, 6], [1, 1, 1, 1, 7]):
            with self.subTest(counts=counts), self.assertRaisesRegex(SystemExit, "matching trust modules"):
                m4_standalone.validate_sidecars(payload, trust_fixture(counts))
        with self.assertRaisesRegex(SystemExit, "trust module variants do not match"):
            m4_standalone.validate_sidecars(payload, trust_fixture([1, 1, 1, 7]))

    def test_layout(self):
        m4 = parse_kv_config(ROOT / "configs/q8b_macos27_edl_m4_defconfig")
        old = parse_kv_config(ROOT / "configs/q8b_macos27_edl_m3b_defconfig")
        self.assertEqual(m4, dict(old, Q8B_BOOT_PROFILE="m4-init", Q8B_TARGET_NAME="q8b-macos27-edl-m4"))

    def test_stage(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        work = Path(temp.name)
        (work / "feeds").symlink_to(os.path.relpath(UNIXNU / "out/feeds", work))
        stage = work / "stage"
        volume = uuid.UUID(int=1)
        seed = seed_fixture(volume)
        (work / "seed").write_bytes(seed)
        (work / "policy").write_bytes(b"fixture")
        markers = b"data-init-empty [q8b-gop] NativeLegacyDisplay Q8BEthernet Q8BSoftwareMetal q8b-hid aks-keybag"
        (work / "kernel").write_bytes(str(volume).encode() + markers)
        original = work / "original.trustcache"
        original.write_bytes(trust_fixture([1, 1, 1]))
        from test_m4_renderer import renderer_fixture
        _, trust = renderer_fixture(work / "kernel.macho.gpuaddon")
        (work / "kernel.macho.trustcache").write_bytes(trust)
        addon = runpy.run_path(str(UNIXNU / "scripts/addon-add-dir.py"))
        command = ["bash", ROOT / "scripts/30-storage/stage-payload.sh", "--profile", "m4-init",
                   "--boot-mode", "auto", "--out-dir", stage, "--unixnu-out", work,
                   "--kernel", work / "kernel", "--vroot", work / "policy",
                   "--data-ramdisk", work / "seed", "--mount-runtime", work]
        subprocess.run(command, check=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
        manifest = json.loads((stage / "manifest.json").read_text())
        self.assertEqual(manifest["profile"], "m4-init")
        self.assertEqual(manifest["flag_file"], "AUTO_BOOT.FLAG")
        self.assertFalse((stage / "BOOT_XNU.FLAG").exists())
        self.assertEqual(set(manifest["adt_memory_map"]), {"GpuAddon", "PackedRAMDisk", "RootPolicies", "TrustCache"})
        self.assertEqual((stage / "scratch-data.img").read_bytes(), seed)
        args = (stage / "BOOT_ARGS.TXT").read_text().strip()
        self.assertEqual(manifest["boot_args"], args)
        for required in ("q8b-hid=1", "data-init-empty=1", "vc-text=0", "offline-legacy-gop=1",
                         "q8b-metal=1", "aks-keybag=1", "data-fua=1"):
            self.assertIn(required, args.split())
        self.assertFalse({"autoreset", "q8b-shot", "build-tag", "data-reset"} & {s.split("=")[0] for s in args.split()})
        for extra in ("autoreset=120", "q8b-shot=90", "data-reset=1", "passcode-reset=1", "vc-text=1",
                      "q8b-ram=1", "exc-name=mobileactivationd", "q8b-rtc=1", "q8b-login-trace=1", "x" * 991):
            with self.subTest(extra=extra), self.assertRaises(SystemExit):
                m4_standalone.validate_boot_args(args + " " + extra)
        with self.assertRaises(SystemExit):
            m4_standalone.validate_boot_args(args.replace("q8b-hid=1", "q8b-hid=2"))
        with self.assertRaises(SystemExit):
            m4_standalone.validate_boot_args(args.replace("aks-keybag=1", "aks-keybag=0"))
        with self.assertRaises(SystemExit):
            m4_standalone.validate_kernel(markers.replace(b"q8b-hid", b""))
        with self.assertRaisesRegex(SystemExit, "USB host"):
            m4_standalone.validate_kernel(markers, usb_host=True)
        with self.assertRaisesRegex(SystemExit, "USB host"):
            m4_standalone.validate_boot_args(args, usb_host=True)
        (work / "kernel").write_bytes(str(volume).encode() + markers + b" Q8BUsbXhci [q8b-usb]")
        subprocess.run([*command, "--usb-host"], check=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
        usb_args = (stage / "BOOT_ARGS.TXT").read_text().strip()
        self.assertEqual(usb_args.split(), [*args.split(), "q8b-usb=1"])
        m4_standalone.validate_boot_args(usb_args, usb_host=True)
        with self.assertRaisesRegex(SystemExit, "USB host"):
            m4_standalone.validate_boot_args(usb_args, usb_host=False)
        with self.assertRaisesRegex(SystemExit, "USB host"):
            m4_standalone.validate_boot_args(usb_args.replace("q8b-usb=1", "q8b-usb=2"))
        original.write_bytes(trust_fixture([2, 1, 1]))
        with self.assertRaises(SystemExit):
            m4_standalone.validate_runtime(stage, original)
        addon["write"](stage / "kernel.macho.gpuaddon", [("bootshim/apfs_boot_util", 0o755, b"fixture")])
        (stage / "kernel.macho.trustcache").write_bytes(trust_fixture([1, 1, 1, 1]))
        with self.assertRaisesRegex(SystemExit, r"Rebuild m4-runtime \(missing"):
            m4_standalone.validate_runtime(stage, original)


if __name__ == "__main__":
    unittest.main()
