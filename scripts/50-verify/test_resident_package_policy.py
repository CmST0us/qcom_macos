"""Exercise resident staging and one-shot graphics inputs with small offline fixtures."""
from contextlib import contextmanager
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
import resident_package_policy  # noqa: E402
from mk_esp_image import parse_kv_config  # noqa: E402

RENDERER = "GPUBundles/XnuCpuMetal.bundle/Contents/Helpers/QcomMacosRender"
POLICY_IMPORT = b"_ODRecordAuthenticationAllowed"
PROBE_MARKERS = (b"radxa_q8b_adreno_compute", b"radxa_q8b_adreno_vertex", b"radxa_q8b_adreno_fragment",
                 b"_MTLCopyAllDevices", b"registryID", b"Adreno 690")
SCANOUT_HELPER = b"<key>CAEnableIOSurfaceCompression</key><false/>"
VBLANK_HELPER = SCANOUT_HELPER + b"\0gop-hw-vblank\0"
VIDEO_MARKERS = (b" [q8b-vpu] stage= AppleVideoToolboxParavirtualizationDriver q8b_video_note"
                 b" com.unixnu.videodecoder.iris.avc com.unixnu.videodecoder.iris.hevc"
                 b" com.unixnu.videoencoder.iris.avc com.unixnu.videoencoder.iris.hevc")


def trust_fixture(counts):
    modules = bytearray()
    offsets = []
    for index, count in enumerate(counts):
        offsets.append(4 * (len(counts) + 1) + len(modules))
        modules.extend(struct.pack("<I16sI", 2, bytes([index]) * 16, count) + bytes(24 * count))
    return struct.pack(f"<{len(counts) + 1}I", len(counts), *offsets) + modules


def signed_fixture(label, *, filetype=2, symbol=None, kind=1, entitlement=None, bundle=None, payload=b""):
    # One signed page with an optional LC_SYMTAB and a single nlist_64.
    commands = body = b""
    if symbol:
        strings = b"\0" + symbol + b"\0"
        commands = struct.pack("<6I", 2, 24, 72, 1, 88, len(strings))
        body = struct.pack("<IBBHQ", 1, kind, 0, 0, 0) + strings
    header = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0x81000002, filetype,
                         2 if symbol else 1, 16 + len(commands), 0, 0)
    body += payload
    limit = 48 + len(commands) + len(body)
    identifier = label.encode() + b"\0"
    special = b""
    if bundle:
        info, resources = bundle
        special = hashlib.sha256(resources).digest() + bytes(32) + hashlib.sha256(info).digest()
    hashes = 44 + len(identifier) + len(special)
    slots = 2 if entitlement else 1
    start = 12 + 8 * slots
    length = start + hashes + 32
    binary = header + commands + struct.pack("<4I", 0x1D, 16, limit, length) + body
    directory = struct.pack(">9I4BI", 0xFADE0C02, hashes + 32, 0x20001, 2, hashes, 44,
                            len(special) // 32, 1, limit, 32, 2, 0, 14, 0)
    directory += identifier + special + hashlib.sha256(binary).digest()
    binary += struct.pack(">5I", 0xFADE0CC0, length, slots, 0, start)
    if entitlement:
        binary += struct.pack(">2I", entitlement, start)
    binary += directory
    item = hashlib.sha256(directory).digest()[:20] + bytes([2, 0, 0, 0])
    return binary, item


def diagnostic_fixture(label, program, *, login, symbol=None, kind=1, entitlement=None, payload=b""):
    binary, item = signed_fixture(label, symbol=symbol, kind=kind, entitlement=entitlement, payload=payload)
    trust = trust_fixture([1, 1, 1, 1, 7])[:-24] + item
    job = dict(Label=label, ProgramArguments=["/" + program], RunAtLoad=True,
               ProcessType="Background", LaunchOnlyOnce=True)
    if label == resident_package_policy.VIDEO_JOB:
        job["ProgramArguments"].extend(("--1080p", "--resume"))
    if login:
        job["UserName"] = "nobody"
    return {program: (0o755, binary), f"Library/LaunchDaemons/{label}.plist": (0o644, plistlib.dumps(job))}, trust


def account_fixture(**kwargs):
    return diagnostic_fixture(resident_package_policy.ACCOUNT_JOB, resident_package_policy.ACCOUNT_PROGRAM, login=True, **kwargs)


def loginlog_fixture(**kwargs):
    return diagnostic_fixture(resident_package_policy.LOGINLOG_JOB, resident_package_policy.LOGINLOG_PROGRAM, login=False, **kwargs)


def auth_fixture(account, loginlog):
    files = {**account[0], **loginlog[0]}
    trust = trust_fixture([1, 1, 1, 1, 8])[:-48] + account[1][-24:] + loginlog[1][-24:]
    return files, trust


def hardware_fixture(gpu, *, driver="libvulkan_freedreno.dylib", markers=PROBE_MARKERS, resident=False,
                     mount_payload=b""):
    from test_cpu_metal_renderer_addon import BACKEND, renderd

    files, records = {}, []
    if not resident:
        files, auth_trust = auth_fixture(account_fixture(symbol=POLICY_IMPORT), loginlog_fixture())
        test, test_trust = diagnostic_fixture("org.unixnu.QcomMacos.metal-test", "Library/PrivilegedHelperTools/QcomMacosMetal",
                                             login=False, payload=b"\0".join(markers) if gpu == 4 else b"")
        files.update(test)
        records = [auth_trust[-48:-24], auth_trust[-24:], test_trust[-24:]]
    mount, mount_record = signed_fixture("org.unixnu.QcomMacos.apfs_boot_util", payload=mount_payload)
    files["bootshim/apfs_boot_util"] = 0o755, mount
    name = "XnuCpuMetal" if gpu == 3 else "NativeAdrenoMetal"
    contents = f"GPUBundles/{name}.bundle/Contents/"
    sealed = {}
    if gpu == 3:
        for lib in ("libxnu_renderer", "libxnu_m2v", "libvulkan.1", "libvulkan_freedreno"):
            binary, record = signed_fixture(lib + "-fixture", filetype=6)
            files[contents + "Frameworks/" + lib + ".dylib"] = 0o755, binary
            sealed["Frameworks/" + lib + ".dylib"] = {"cdhash": record[:20]}
            records.append(record)
        # Put the dlopen string after the NUL-terminated LC_LOAD_DYLIB name in this one-page fixture.
        worker, record = renderd(backend=BACKEND + "\0/Library/" + contents + "Frameworks/" + driver)
        records.append(record)
        sealed["Helpers/QcomMacosRender"] = {"cdhash": record[:20]}
        files[RENDERER] = 0o755, worker
        job = dict(Label="org.unixnu.QcomMacos.renderd", UserName="_windowserver", ProcessType="Interactive",
                   RunAtLoad=True, KeepAlive=True, ThrottleInterval=5, ProgramArguments=["/Library/" + RENDERER])
        files["Library/LaunchDaemons/org.unixnu.QcomMacos.renderd.plist"] = 0o644, plistlib.dumps(job)
    else:
        files["GPUBundles/NativeAdrenoMetal.publish"] = 0o644, b"1\n"
        metadata = json.dumps(dict(board="Q8B", backend="native_adreno690", abi_version=2,
                                   m2v_runtime=False, turnip_runtime=False)).encode()
        files[contents + "Resources/gpu-build.json"] = 0o644, metadata
        sealed["Resources/gpu-build.json"] = {"hash2": hashlib.sha256(metadata).digest()}
    label = "org.xnulinux.XnuCpuMetal" if gpu == 3 else "org.unixnu.QcomMacos.NativeAdrenoMetal"
    info = plistlib.dumps(dict(CFBundleIdentifier=label, CFBundleExecutable=name, CFBundlePackageType="BNDL"))
    resources = plistlib.dumps({"files2": sealed})
    plugin, record = signed_fixture(label, filetype=8, bundle=(info, resources))
    records.append(record)
    files[contents + "MacOS/" + name] = 0o755, plugin
    files[contents + "Info.plist"] = 0o644, info
    files[contents + "_CodeSignature/CodeResources"] = 0o644, resources
    trust = bytearray(trust_fixture([1, 1, 1, 1, len(records)]))
    fourth, fifth = struct.unpack_from("<II", trust, 16)
    trust[fourth + 24:fifth] = mount_record
    trust[fifth + 24:] = b"".join(sorted(records))
    return files, bytes(trust)


def addon_fixture(path, files, *, renderer=True):
    writer = runpy.run_path(str(UNIXNU / "scripts/addon-add-dir.py"))["write"]
    if renderer:
        files = {RENDERER: (0o755, b"fixture"), **files}
    writer(path, [(name, *entry) for name, entry in files.items()])
    return path.read_bytes()


def seed_fixture(volume):
    page = bytearray(4096)
    page[32:36] = b"APSB"
    page[240:256] = volume.bytes
    return struct.pack("<8sIIQQQQ", b"DBRDISK1", 1, 4096, 10 * 1024**3, 1, 0, 4096) + page


def adreno_adt(*, ramdisk="PackedRAMDisk", **overrides):
    from stage_payload import devicetree

    properties = {
        "dram-base": struct.pack("<Q", 0x80000000),
        "dram-size": struct.pack("<Q", 0x80000000),
        "darwinboot-memory-size": struct.pack("<Q", 12256 << 20),
        "darwinboot-memory-excluded": bytes(64 * 16),
        "darwinboot-memory-outside": bytes(64 * 16),
        "darwinboot-loader-inputs": bytes(64),
    }
    properties.update(overrides)
    slots = [(name, bytes(16)) for name in ("TrustCache", "RootPolicies", "GpuAddon")]
    if ramdisk:
        slots.insert(0, (ramdisk, bytes(16)))
    memory = devicetree.node("memory-map", slots)
    chosen = devicetree.node("chosen", properties.items(), [memory])
    return devicetree.node("device-tree", children=[chosen])


def legacy_data_payload(payload, volume):
    args = payload["BOOT_ARGS.TXT"].replace(b"q8b-apfs=1", b"data-init-empty=1")
    kernel = payload["kernel.macho"].replace(b"Q8B UFS layout v3 Q8B native APFS Data", b"SHNGDATA data-init-empty")
    return {"BOOT_ARGS.TXT": args.replace(b"log-reserve=32", b"log-reserve=1024"),
            "kernel.macho": kernel + str(volume).encode(), "kernel.macho.adt": adreno_adt(),
            "scratch-data.img": seed_fixture(volume)}


def assert_stage_preserved(test, stage, manifest):
    test.assertEqual(json.loads((stage / "manifest.json").read_bytes()), manifest)
    test.assertEqual({p.name for p in stage.iterdir()}, {*manifest["files"], "manifest.json"})
    for name, entry in manifest["files"].items():
        data = (stage / name).read_bytes()
        test.assertEqual(entry, {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}, name)


@contextmanager
def adreno_stage_fixture(*, usb_host=False, dpu_mode=0, video=False):
    import stage_payload

    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        stage = root / "stage"
        work = root / "unixnu/RadxaQ8B/macos-27.3-26C5035r/RadxaQ8B_macos"
        markers = (b"Q8B UFS layout v3 Q8B native APFS Data [q8b-gop] NativeLegacyDisplay QcomMacosEthernet q8b-hid aks-keybag "
                   b"[q8b-gpu] RadxaQ8BAdrenoClient NativeAdrenoMetal RadxaQ8BUsbXhci [q8b-usb]")
        if dpu_mode:
            markers += b" [q8b-dpu] mode=2 rc=%d vmm-hide"
        if dpu_mode == 3:
            markers += b" [q8b-vb]"
        if video:
            markers += VIDEO_MARKERS + b" q8v\0[q8b-vpu] resident"
        kernel = markers + b"\0"
        original = trust_fixture([1, 1, 1])
        mount = {0: b"", 2: SCANOUT_HELPER, 3: VBLANK_HELPER}[dpu_mode]
        files, trust = hardware_fixture(4, resident=True, mount_payload=mount)
        addon_fixture(root / "kernel.macho.gpuaddon", files, renderer=False)
        (root / "kernel.macho.trustcache").write_bytes(trust)
        (root / "original.trustcache").write_bytes(original)
        (root / "kernel").write_bytes(kernel)
        (root / "policy").write_bytes(b"policy")
        receipts = {
            "kernel/kernel.json": {"candidate_sha256": hashlib.sha256(kernel).hexdigest()},
            "tree/build/sheng-source-storage/report.json": {"policy_bundle_sha256": hashlib.sha256(b"policy").hexdigest()},
        }
        for name, record in receipts.items():
            path = work / name
            path.parent.mkdir(parents=True)
            path.write_text(json.dumps(record))
        base = subprocess.check_output(["bash", "-c", "source ./scripts/lib/common.sh\nboot_args_for_profile data-resume"],
                                       cwd=ROOT, text=True).strip()
        command = ["stage_payload.py", "--profile", "adreno-metal", "--boot-mode", "auto", "--boot-args", base + " q8b-apfs=1",
                   "--kernel", str(root / "kernel"), "--vroot", str(root / "policy"), "--out-dir", str(stage),
                   "--unixnu-out", str(root / "unixnu"), "--mount-runtime", str(root)]
        if usb_host:
            command.append("--usb-host")
        if dpu_mode:
            command.extend(("--dpu", str(dpu_mode)))
        if video:
            command.append("--video")
        adt_config = {"owned_memory_excluded_ranges": 64, "packed_data_ramdisk": True}
        board = {"payload": {"adt": adt_config}}
        tree = adreno_adt(ramdisk=None)
        with (patch.object(stage_payload.config, "Context", return_value=Mock(board=board)),
              patch.object(stage_payload.devicetree, "compile_hardware", return_value=b"fixture"),
              patch.object(stage_payload.devicetree, "generate", return_value=tree),
              patch.object(sys, "argv", command)):
            stage_payload.main()
            yield stage, command, adt_config


class StandaloneM4(unittest.TestCase):
    def test_only_the_selected_ram_diagnostic_can_be_staged(self):
        regular = trust_fixture([1, 1, 1, 1, 6])
        bootlog, log_trust = diagnostic_fixture(resident_package_policy.BOOTLOG_JOB, resident_package_policy.BOOTLOG_PROGRAM, login=False)
        account, login_trust = account_fixture(symbol=POLICY_IMPORT)
        auth_files, auth_trust = auth_fixture((account, login_trust), loginlog_fixture())
        # Match RamDataTrial's independent counts (absent, present, repeated)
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
                                resident_package_policy.validate_sidecars(payload, trust, **options)
                                accepted += 1
                            else:
                                with self.assertRaises(SystemExit):
                                    resident_package_policy.validate_sidecars(payload, trust, **options)
            self.assertEqual(accepted, len(variants))
            for activation, login, auth in product((False, True), repeat=3):
                if sum((activation, login, auth)) > 1:
                    with self.assertRaisesRegex(SystemExit, "one RAM diagnostic mode"):
                        resident_package_policy.validate_sidecars(payload, auth_trust, activation=activation,
                                                        login=login, auth=auth)

            (program, (_, executable)), (plist, (_, job_data)) = account.items()
            wrong_user = plistlib.loads(job_data)
            del wrong_user["UserName"]
            for mode, binary, job in ((0o644, executable, job_data), (0o755, executable[:-1], job_data),
                                      (0o755, executable, plistlib.dumps(wrong_user)), (0o755, executable, b"bad")):
                payload = addon_fixture(addon, {program: (mode, binary), plist: (0o644, job)})
                with self.assertRaises(SystemExit):
                    resident_package_policy.validate_sidecars(payload, login_trust, login=True)

    def test_account_policy_requires_the_signed_account_import(self):
        with tempfile.TemporaryDirectory() as folder:
            addon = Path(folder) / "kernel.macho.gpuaddon"
            for kwargs in ({}, {"symbol": POLICY_IMPORT, "kind": 0xF}, {"symbol": POLICY_IMPORT + b"Extra"},
                           {"symbol": POLICY_IMPORT}):
                with self.subTest(**kwargs):
                    account = account_fixture(**kwargs)
                    payload = addon_fixture(addon, account[0])
                    flags = {}
                    resident_package_policy.validate_sidecars(payload, account[1], login=True, trial_flags=flags)
                    if kwargs == {"symbol": POLICY_IMPORT}:
                        self.assertEqual(flags, {"account_policy": True})
                        continue
                    self.assertEqual(flags, {})
                    files, trust = auth_fixture(account, loginlog_fixture(symbol=POLICY_IMPORT))
                    with self.assertRaisesRegex(SystemExit, "account policy"):
                        resident_package_policy.validate_sidecars(addon_fixture(addon, files), trust, auth=True)

    def test_auth_validates_both_helpers_jobs_and_distinct_hashes(self):
        account = account_fixture(symbol=POLICY_IMPORT)
        loginlog = loginlog_fixture()
        files, trust = auth_fixture(account, loginlog)
        with tempfile.TemporaryDirectory() as folder:
            addon = Path(folder) / "kernel.macho.gpuaddon"
            payload = addon_fixture(addon, files)
            first, second = trust[-48:-24], trust[-24:]
            resident_package_policy.validate_sidecars(payload, trust[:-48] + second + first, auth=True)
            for duplicate in (first, second):
                for bad in (trust[:-48] + duplicate * 2, trust[:-72] + duplicate + first + second):
                    with self.assertRaisesRegex(SystemExit, "trust module"):
                        resident_package_policy.validate_sidecars(payload, bad, auth=True)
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
                        resident_package_policy.validate_sidecars(altered, trust, auth=True)
            a, b = resident_package_policy.ACCOUNT_PROGRAM, resident_package_policy.LOGINLOG_PROGRAM
            swapped = addon_fixture(addon, {**files, a: files[b], b: files[a]})
            with self.assertRaisesRegex(SystemExit, "signing identifier"):
                resident_package_policy.validate_sidecars(swapped, trust, auth=True)
            for slot in (5, 7):
                files, trust = auth_fixture(account, loginlog_fixture(entitlement=slot))
                with self.assertRaisesRegex(SystemExit, "entitlements"):
                    resident_package_policy.validate_sidecars(addon_fixture(addon, files), trust, auth=True)

    def test_trial_cli_is_one_shot_and_mutually_exclusive(self):
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            volume = uuid.UUID(int=1)
            (work / "kernel").write_bytes(str(volume).encode())
            (work / "seed").write_bytes(seed_fixture(volume))
            command = ["bash", ROOT / "scripts/30-storage/stage-payload.sh", "--profile", "data-resume",
                       "--out-dir", work / "stage", "--mount-runtime", work, "--kernel", work / "kernel",
                       "--vroot", work / "kernel", "--data-ramdisk", work / "seed"]
            env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", QCOM_MACOS_PYTHON=sys.executable)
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
        import oneshot_bundle
        from trial_lock import pending_trial, trial_lock

        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            manifest, payload, armed = (out / name for name in ("trial.json", "BOOT_XNU.FLAG", "armed.json"))
            for path in (manifest, payload, armed):
                path.write_bytes(b"previous")
            with trial_lock(out):
                with self.assertRaisesRegex(SystemExit, "in progress"):
                    oneshot_bundle.pack(out, out, 120)
                self.assertEqual(manifest.read_bytes(), b"previous")
            with self.assertRaises(FileNotFoundError):
                oneshot_bundle.pack(out, out, 120)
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
            for name in ("scripts/lib/trial_lock.py", "mk/30-storage.mk"):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / name, root / name)
            (root / "Makefile").write_text("RUN_IN_ENV = false\ninclude mk/30-storage.mk\n")
            out = root / "build/data-boot/trial"
            out.mkdir(parents=True)
            (out / "armed.json").write_text("active")
            for target in ("oneshot-pack", "gop-trial-pack", "trial-pack"):
                with self.subTest(target=target):
                    (out / "trial.json").write_text("old")
                    (out / "BOOT_XNU.FLAG").write_text("old")
                    result = subprocess.run(["make", target], cwd=root, capture_output=True, text=True)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertFalse((out / "trial.json").exists(), result.stderr)
                    self.assertEqual(list(out.iterdir()), [out / "armed.json"])
                    self.assertEqual((out / "armed.json").read_text(), "active")

    def test_adreno_kernel_selects_matching_unixnu_inputs_only_for_one_shot_resume(self):
        # Print the staging arguments without reading any kernel or generating an ADT.
        env = {"PATH": os.defpath, "QCOM_MACOS_PYTHON": "echo"}
        command = ["bash", "./scripts/30-storage/stage-payload.sh", "--profile", "data-resume",
                   "--trial-auth", "--memory-mib", "12256", "--out-dir", "build/data-boot/data-resume"]
        for tree, flags in (("data-boot", []), ("adreno", ["--adreno-kernel"])):
            with self.subTest(tree=tree):
                output = subprocess.check_output([*command, *flags], cwd=ROOT, env=env, text=True)
                out = ROOT / "build" / tree / "unixnu"
                work = out / "RadxaQ8B/macos-27.3-26C5035r/RadxaQ8B_macos"
                self.assertIn(f"--unixnu-out {out} ", output)
                self.assertIn(f"--kernel {work}/kernel/kernel.macho ", output)
                self.assertIn(f"--vroot {work}/tree/build/sheng-source-storage/root-policies.bin ", output)
                self.assertIn("--data-ramdisk ", output)
                self.assertNotIn("q8b-apfs", output)
                self.assertIn("--out-dir build/data-boot/data-resume", output)
        for option, value in (("--profile", "cpu-metal"), ("--profile", "data-init"), ("--boot-mode", "auto"),
                              ("--kernel", "old"), ("--vroot", "old"), ("--unixnu-out", "old")):
            with self.subTest(option=option, value=value):
                result = subprocess.run([*command, "--adreno-kernel", option, value], cwd=ROOT, env=env,
                                        capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("--adreno-kernel", result.stderr)

    @contextmanager
    def trial_packer(self):
        import oneshot_bundle
        from test_apfs_seed_layout import fixture, packed, VOLUME

        volume = uuid.UUID(int=1)
        pages = fixture()
        pages[VOLUME][240:256] = volume.bytes
        source = packed(pages)
        kernel = (str(volume).encode() + b" writable RAM Data online [Q8B] extended RAM trace period="
                  b" process worker stacks= q8b-login-trace kernel_stack_pages=2\0 [q8b-gop]"
                  b" NativeLegacyDisplay [q8b-uart] QcomMacosSoftwareMetal aks-keybag")
        marker = b"[Q8B] loginlog status="
        baseline = Mock()
        baseline.stat.return_value.st_size = 142950400
        baseline.read_bytes.return_value = bytes(4096)
        # Use the complete resume profile so the 990-byte limit covers real trial arguments.
        profile = subprocess.check_output(
            ["bash", "-c", "source ./scripts/lib/common.sh\nboot_args_for_profile data-resume"], cwd=ROOT).strip()
        with tempfile.TemporaryDirectory() as folder, patch.object(oneshot_bundle, "compress", return_value=b"test"), \
                patch.object(oneshot_bundle.secrets, "randbits", return_value=1):
            stage = Path(folder)
            out = stage / "trial"

            def pack(trace, variant, *, status=marker, seconds=1440, uart=True, session="setup",
                     boot_mode="oneshot", extra=b"", ram_seed=None, first_install=False, usb=False, snapshot=None,
                     display=True, delta_base=baseline, gpu=0, dpu=0, memory_mib=12256):
                helpers, trust = variant
                if session == "signin":
                    from test_cpu_metal_renderer_addon import renderer_fixture
                    payload, trust = renderer_fixture(stage / "addon", helpers, trust)
                else:
                    payload = addon_fixture(stage / "addon", helpers, renderer="bootshim/apfs_boot_util" not in helpers)
                files = {
                    "kernel.macho": kernel + status, "kernel.macho.adt": b"adt", "kernel.macho.vroot": b"vroot",
                    "scratch-data.img": source, "kernel.macho.trustcache": trust,
                    "kernel.macho.gpuaddon": payload,
                    "BOOT_ARGS.TXT": profile + b" log-reserve=1024 apfs-boot-shim=1" + extra,
                }
                meta = dict(profile="data-resume", boot_mode=boot_mode, memory_mib=memory_mib, files={},
                            adt_memory_map=["PackedRAMDisk", "GpuAddon", "TrustCache", "RootPolicies"])
                meta["original_trustcache"] = hashlib.sha256(trust_fixture([1, 1, 1])).hexdigest()
                for name, data in files.items():
                    (stage / name).write_bytes(data)
                    meta["files"][name] = {"sha256": hashlib.sha256(data).hexdigest()}
                (stage / "manifest.json").write_text(json.dumps(meta))
                oneshot_bundle.pack(stage, out, seconds, display=display, delta_base=delta_base,
                                session=session, uart=uart, trace=trace, ram_seed=ram_seed, first_install=first_install,
                                usb=usb, snapshot=snapshot, gpu=gpu, dpu=dpu)
                return json.loads((out / "trial.json").read_text())

            yield stage, pack, source, marker

    def test_auth_and_login_trial_manifests(self):
        import oneshot_bundle
        from activation_diagnostics import uses_trial_clock
        from test_apfs_seed_layout import fixture, packed, VOLUME

        volume = uuid.UUID(int=1)
        account = account_fixture(symbol=POLICY_IMPORT)
        auth = auth_fixture(account, loginlog_fixture())
        with self.trial_packer() as (stage, pack, source, marker):
            out = stage / "trial"
            legacy = pack("login", account_fixture(), status=b"")
            self.assertNotIn("account_policy", legacy)
            login = pack("login", account, status=b"")
            self.assertIs(login["account_policy"], True)
            self.assertNotIn("login_log", login)
            trial = pack("auth", auth)
            self.assertNotIn("gpu_mode", trial)
            self.assertNotIn("q8b-gpu", trial["boot_args"])
            self.assertIn("q8b-metal=1", trial["boot_args"].split())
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
            from persistent_signin_check import persistent_login
            from activation_diagnostics import handoff_arguments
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
            self.assertEqual(configured["ram_seed_identity"], oneshot_bundle.packed_ramdisk.seed_identity(
                *oneshot_bundle.packed_ramdisk.regions(test_seed)))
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
                with self.subTest(invalid=invalid), self.assertRaisesRegex(SystemExit, "USB_HOST"):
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

    def test_gpu_auth_modes_share_the_usb_argument_budget(self):
        from activation_diagnostics import handoff_arguments
        from test_apfs_seed_layout import fixture, packed, VOLUME

        auth = auth_fixture(account_fixture(symbol=POLICY_IMPORT), loginlog_fixture())
        with self.trial_packer() as (stage, pack, _, marker):
            status = marker + b" [q8b-seed] identity= [q8b-usb] [q8b-gpu]"
            alternate = stage / "lab.dbr"
            updated = fixture(10)
            updated[VOLUME][240:256] = uuid.UUID(int=1).bytes
            alternate.write_bytes(packed(updated))
            for gpu in range(1, 5):
                files, trust = hardware_fixture(gpu) if gpu >= 3 else auth
                for usb, seed in product((False, True), (None, alternate)):
                    with self.subTest(gpu=gpu, usb=usb, seed=seed):
                        trial = pack("auth", (files, trust), status=status, gpu=gpu, usb=usb, ram_seed=seed)
                        if gpu == 4:
                            self.assertIs(trial["metal_shader_test"], True)
                            self.assertIs(trial["metal_device_check"], True)
                        else:
                            self.assertNotIn("metal_shader_test", trial)
                        if gpu in (3, 4):
                            self.assertEqual(trial["addon_files"], len(files))
                            self.assertIs(trial["account_policy"], True)
                        self.assertIs(type(trial["gpu_mode"]), int)
                        self.assertEqual(trial["gpu_mode"], gpu)
                        words = trial["boot_args"].split()
                        self.assertEqual([w for w in words if w.startswith("q8b-gpu=")], [f"q8b-gpu={gpu}"])
                        self.assertEqual([w for w in words if w.startswith("q8b-metal=")],
                                         ["q8b-metal=2" if gpu == 4 else "q8b-metal=1"])
                        self.assertEqual(words.count("q8b-usb=1"), int(usb))
                        self.assertNotIn("fb-gpu=0", words)
                        self.assertNotIn("offline-legacy-pm=1", words)
                        self.assertIn("offline-legacy-phase=4", words)
                        self.assertLessEqual(len(trial["boot_args"].encode("ascii")), 990)
                        args = handoff_arguments(trial, ["Q8B RTC: utc=1800000000 counter=4294967295 zone=0"])
                        self.assertLess(len(args.encode("ascii")), 1024)
                if gpu in (3, 4):
                    for mode in (0, 1, 2):
                        with self.subTest(unauthorized=mode, gpu=gpu), self.assertRaisesRegex(SystemExit, "GPU_MODE"):
                            pack("auth", (files, trust), status=status if mode else marker, gpu=mode)
                        self.assertFalse((stage / "trial/BOOT_XNU.FLAG").exists())

    def test_dpu_scanout_log_trial_isolation(self):
        with self.trial_packer() as (stage, pack, _, marker):
            status = marker + b" [q8b-usb] [q8b-gpu] [q8b-dpu] mode=2 rc=%d vmm-hide restore=%x/%x shot=%u [q8b-vb]"
            runtime = hardware_fixture(4, mount_payload=VBLANK_HELPER)
            for mode in (1, 2, 3):
                trial = pack("auth", runtime, status=status, gpu=4, dpu=mode, usb=True)
                self.assertEqual(trial["dpu_mode"], mode)
                self.assertIs(trial.get("dpu_export_misr"), True if mode in (2, 3) else None)
                self.assertEqual(trial["addon_files"], 12)
                words = trial["boot_args"].split()
                self.assertNotIn("offline-legacy-transfer=1", words)
                for word in (f"q8b-dpu={mode}", "vmm-hide=WindowServer", "vsync=60", "dpu-scanout=0",
                             "gop-hw-vblank=1" if mode == 3 else "gop-hw-vblank=0"):
                    self.assertEqual(words.count(word), 1)
                self.assertLessEqual(len(trial["boot_args"].encode("ascii")), 990)
                with self.assertRaises(SystemExit):
                    resident_package_policy.validate_boot_args(trial["boot_args"], gpu_mode=4, dpu_mode=mode)
                with self.assertRaisesRegex(SystemExit, "CAEnableIOSurfaceCompression"):
                    pack("auth", hardware_fixture(4), status=status, gpu=4, dpu=mode)
                self.assertFalse((stage / "trial/trial.json").exists())
            for dpu, extra in product((0, 3), (b" q8b-dpu=2", b" vmm-hide=WindowServer", b" dpu-scanout=1",
                                               b" vsync=30", b" gop-hw-vblank=1", b" fb-gpu=1",
                                               b" offline-legacy-transfer=1")):
                with self.subTest(dpu=dpu, extra=extra), self.assertRaisesRegex(SystemExit, "display selectors"):
                    pack("auth", runtime, status=status, gpu=4, dpu=dpu, extra=extra)

    def test_dpu_vblank_trace_trial_requires_both_kernel_markers_and_new_mount_helper(self):
        with self.trial_packer() as (stage, pack, _, marker):
            status = marker + b" [q8b-gpu] [q8b-dpu] mode=2 rc=%d [q8b-vb] vmm-hide"
            runtime = hardware_fixture(4, mount_payload=VBLANK_HELPER)
            for missing in (b"mode=2 rc=", b"[q8b-vb]"):
                with self.subTest(missing=missing), self.assertRaisesRegex(SystemExit, "kernel marker"):
                    pack("auth", runtime, status=status.replace(missing, b""), gpu=4, dpu=3)
                self.assertFalse((stage / "trial/BOOT_XNU.FLAG").exists())
            old = hardware_fixture(4, mount_payload=SCANOUT_HELPER)
            pack("auth", old, status=status.replace(b"[q8b-vb]", b""), gpu=4, dpu=2)
            with self.assertRaisesRegex(SystemExit, "adreno-runtime"):
                pack("auth", old, status=status, gpu=4, dpu=3)
            self.assertFalse((stage / "trial/trial.json").exists())

    def test_gpu_auth_directory_permissions_and_trust_membership(self):
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        for gpu, count, hashes in ((3, 16, 9), (4, 12, 4)):
            files, trust = hardware_fixture(gpu)

            def validate(entries, cache):
                addon = addon_fixture(directory / "addon", entries, renderer=False)
                return resident_package_policy.validate_renderer(addon, cache, gpu_mode=gpu, auth=True)

            self.assertEqual(validate(files, trust), count)
            if gpu == 4:
                with self.assertRaisesRegex(SystemExit, "publication marker"):
                    validate({**files, "GPUBundles/NativeAdrenoMetal.publish": (0o644, b"0\n")}, trust)
            for name, (mode, body) in files.items():
                renamed = files.copy()
                renamed[name + ".old"] = renamed.pop(name)
                with self.subTest(gpu=gpu, missing=name), self.assertRaises(SystemExit):
                    validate(renamed, trust)
                with self.subTest(gpu=gpu, permissions=name), self.assertRaises(SystemExit):
                    validate({**files, name: (mode ^ 0o111, body)}, trust)
                if mode == 0o755 or name.endswith(("CodeResources", "gpu-build.json")):
                    damaged = body[:24] + bytes([body[24] ^ 1]) + body[25:]
                    with self.subTest(gpu=gpu, damaged=name), self.assertRaises(SystemExit):
                        validate({**files, name: (mode, damaged)}, trust)
            for extra in (resident_package_policy.LAVAPIPE_DRIVER, resident_package_policy.METAL_CONTENTS + b"Resources/lvp_icd.aarch64.json",
                          resident_package_policy.NATIVE_PROGRAM if gpu == 3 else resident_package_policy.RENDER_PROGRAM):
                with self.subTest(gpu=gpu, extra=extra), self.assertRaises(SystemExit):
                    validate({**files, extra.decode(): (0o755, b"stale")}, trust)
            fourth, fifth = struct.unpack_from("<II", trust, 16)
            self.assertEqual(len(trust) - fifth, (hashes + 1) * 24)
            for offset in (fourth + 24, *range(fifth + 24, len(trust), 24)):
                with self.subTest(gpu=gpu, offset=offset), self.assertRaisesRegex(SystemExit, "trust module"):
                    validate(files, trust[:offset] + bytes(24) + trust[offset + 24:])
            with self.assertRaisesRegex(SystemExit, "trust module"):
                validate(files, trust[:-24] + trust[-48:-24])
            with self.assertRaisesRegex(SystemExit, "ordered by CDHash"):
                validate(files, trust[:-48] + trust[-24:] + trust[-48:-24])
            job = "Library/LaunchDaemons/org.unixnu.QcomMacos.metal-test.plist"
            wrong = dict(plistlib.loads(files[job][1]), UserName="nobody")
            with self.assertRaisesRegex(SystemExit, "launchd job"):
                validate({**files, job: (0o644, plistlib.dumps(wrong))}, trust)
            addon = addon_fixture(directory / "addon", files, renderer=False)
            for options in (dict(gpu_mode=gpu), dict(gpu_mode=gpu, login=True),
                            dict(gpu_mode=7 - gpu, auth=True), dict(auth=True)):
                with self.subTest(gpu=gpu, options=options), self.assertRaises(SystemExit):
                    resident_package_policy.validate_sidecars(addon, trust, **options)

    def test_gpu_native_auth_requires_device_and_shaders_in_the_signed_helper(self):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        for missing in PROBE_MARKERS:
            for replacement in (b"", missing + b"_old"):
                markers = [replacement if name == missing else name for name in PROBE_MARKERS]
                files, trust = hardware_fixture(4, markers=markers)
                addon = addon_fixture(folder / "addon", files, renderer=False)
                flags = {}
                with (self.subTest(missing=missing, replacement=replacement),
                      self.assertRaisesRegex(SystemExit, missing.decode())):
                    resident_package_policy.validate_sidecars(addon, trust, auth=True, gpu_mode=4, trial_flags=flags)
                self.assertNotIn("metal_shader_test", flags)
        files, trust = hardware_fixture(4)
        addon = addon_fixture(folder / "addon", files, renderer=False)
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_sidecars(addon, trust[:-24], auth=True, gpu_mode=4, trial_flags=flags)
        self.assertNotIn("metal_shader_test", flags)

    def test_gpu_repack_rejects_stale_renderer_and_changed_apple_module(self):
        with self.trial_packer() as (stage, pack, _, marker):
            status = marker + b" [q8b-gpu]"
            with self.assertRaisesRegex(SystemExit, "Turnip driver"):
                pack("auth", hardware_fixture(3, driver="libvulkan_lvp.dylib"), status=status, gpu=3)
            for gpu in (3, 4):
                files, trust = hardware_fixture(gpu)
                wrong = trust[:32] + bytes([trust[32] ^ 1]) + trust[33:]
                with self.subTest(gpu=gpu), self.assertRaisesRegex(SystemExit, "IPSW"):
                    pack("auth", (files, wrong), status=status, gpu=gpu)
                self.assertFalse((stage / "trial/trial.json").exists())

    def test_gpu_stage_validates_consumed_bytes_before_adt_generation(self):
        import stage_payload

        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        adreno_dir = root / "build/adreno"
        out = root / "build/data-boot/data-resume"
        volume = uuid.UUID(int=1)
        (root / "kernel").write_bytes(str(volume).encode() + b" [Q8B] loginlog status= [q8b-gpu]")
        (root / "seed").write_bytes(seed_fixture(volume))
        (root / "policy").write_bytes(b"policy")
        argv = ["stage_payload.py", "--profile", "data-resume", "--boot-mode", "oneshot", "--trial-auth",
                "--memory-mib", "12256", "--boot-args", "native-ufs-coherent=0 window-auto=0 data-persist=2",
                "--kernel", str(root / "kernel"), "--vroot", str(root / "policy"), "--out-dir", str(out),
                "--unixnu-out", str(adreno_dir / "unixnu"), "--data-ramdisk", str(root / "seed")]
        board = {"payload": {"adt": {"owned_memory_excluded_ranges": 64, "packed_data_ramdisk": True}}}
        context = Mock(return_value=Mock(board=board))
        tree = Mock()
        tree.generate.return_value = b"adt"
        keys = {"PackedRAMDisk", "GpuAddon", "TrustCache", "RootPolicies"}
        self.enterContext(patch.object(stage_payload, "REPO_ROOT", root))
        self.enterContext(patch.object(stage_payload.config, "Context", context))
        self.enterContext(patch.object(stage_payload, "devicetree", tree))
        self.enterContext(patch.object(stage_payload, "memory_map_keys", return_value=keys))
        for gpu, folder in ((3, "turnip-runtime"), (4, "native-runtime")):
            runtime = adreno_dir / folder / "auth"
            runtime.mkdir(parents=True)
            command = [*argv, "--mount-runtime", str(runtime)]
            files, trust = hardware_fixture(gpu)
            addon_fixture(runtime / "kernel.macho.gpuaddon", files, renderer=False)
            (runtime / "kernel.macho.trustcache").write_bytes(trust)
            (runtime / "original.trustcache").write_bytes(trust_fixture([1, 1, 1]))
            with self.subTest(gpu=gpu), patch.object(sys, "argv", command):
                self.assertEqual(stage_payload.main(), 0)
                manifest = json.loads((out / "manifest.json").read_bytes())
                self.assertEqual(manifest["files"]["kernel.macho.trustcache"]["sha256"],
                                 hashlib.sha256(trust).hexdigest())
            tree.reset_mock()
            for extra in (["--memory-mib", "6144"], ["--unixnu-out", str(root / "build/data-boot/unixnu")]):
                with patch.object(sys, "argv", command + extra), self.assertRaisesRegex(SystemExit, "GPU_MODE"):
                    stage_payload.main()
            (runtime / "original.trustcache").write_bytes(trust_fixture([1, 2, 1]))
            with patch.object(sys, "argv", command), self.assertRaisesRegex(SystemExit, "IPSW"):
                stage_payload.main()
            assert_stage_preserved(self, out, manifest)
            tree.compile_hardware.assert_not_called()

    def test_gpu_runtime_replay_matches_the_installed_variant(self):
        import test_ram_trial_binding as ram

        for gpu, count in ((3, 16), (4, 12)):
            trial = dict(ram.ORIGINAL_TRIAL, gpu_mode=gpu, addon_files=count, login_log=True,
                         account_check=True, account_policy=True, memory_mib=12256)
            trial["boot_args"] += f" q8b-uart=1 q8b-gpu={gpu} q8b-metal={2 if gpu == 4 else 1}"
            sample = (ram.ram_slot(ram.ORIGINAL) + "[mem] max=12256MiB actual=12256MiB sane=12000MiB\n"
                      f"A files={count} wr={count} same=0 fail=0 err=0 mount=5/0\n")
            report = (f"owner Data: GPU addon {count} files, {count} written, 0 same, 0 failed (0); "
                      "GPUBundles stage 5, status 0, protected 41 (0)\n").encode()
            renderd = b"exec: pid 200 QcomMacosRender\n"
            probe = b"exec: pid 300 QcomMacosMetal\n"
            services = renderd if gpu == 3 else b""
            messages = ram.MESSAGES + report + services + probe
            with self.subTest(gpu=gpu), patch.object(ram, "MESSAGES", messages):
                errors, output = ram.verify_window(trial, sample, sample)
                self.assertEqual(errors, [])
                self.assertIn(f"[Adreno GPU={gpu}]", output)
                for change in (dict(addon_files=count + 1), dict(addon_files=None), dict(login_log=False),
                               dict(gpu_mode=7 - gpu), dict(gpu_mode=str(gpu))):
                    with self.subTest(change=change), self.assertRaises(ValueError):
                        ram.verify_window(dict(trial, **change), sample, sample)
            for bad in (messages.replace(probe, b""), messages + probe, messages.replace(report, b""),
                        ram.MESSAGES + report + probe + (b"" if gpu == 3 else renderd)):
                with patch.object(ram, "MESSAGES", bad), self.assertRaises(ValueError):
                    ram.verify_window(trial, sample, sample)

    def test_gpu_requires_explicit_selection_and_the_one_shot_auth_profile(self):
        auth = auth_fixture(account_fixture(symbol=POLICY_IMPORT), loginlog_fixture())
        with self.trial_packer() as (stage, pack, _, marker):
            status = marker + b" [q8b-gpu]"
            for gpu in (1, 2, 3, 4):
                with self.subTest(gpu=gpu), self.assertRaisesRegex(SystemExit, r"\[q8b-gpu\]"):
                    pack("auth", auth, gpu=gpu)
            for gpu in (0, -1, 5, True, "1", 1.0):
                with self.subTest(gpu=gpu), self.assertRaisesRegex(SystemExit, "GPU_MODE"):
                    pack("auth", auth, status=status, gpu=gpu)
            for invalid in (dict(uart=False), dict(display=False), dict(delta_base=None), dict(memory_mib=6144),
                            dict(session="persistent"), dict(session="signin"), dict(boot_mode="auto"),
                            dict(snapshot="save"), dict(snapshot="restore")):
                with self.subTest(invalid=invalid), self.assertRaisesRegex(SystemExit, "GPU_MODE"):
                    pack("auth", auth, status=status, gpu=1, **invalid)
            for trace in ("login", "activation", False):
                with self.subTest(trace=trace), self.assertRaisesRegex(SystemExit, "GPU_MODE"):
                    pack(trace, auth, status=status, gpu=1)
            for gpu, extra in product((0, 1), (b" q8b-gpu", b" q8b-gpu=0", b" q8b-gpu=1", b" q8b-metal=2")):
                with self.subTest(gpu=gpu, extra=extra), self.assertRaisesRegex(SystemExit, "q8b-gpu"):
                    pack("auth", auth, status=status if gpu else marker, gpu=gpu, extra=extra)
            self.assertFalse((stage / "trial/trial.json").exists())

    def test_persistent_data_requires_a_single_apfs_entry_after_the_apple_modules(self):
        writer = runpy.run_path(str(UNIXNU / "scripts/addon-add-dir.py"))["write"]
        helper = "bootshim/apfs_boot_util"
        with tempfile.TemporaryDirectory() as folder:
            addon = Path(folder) / "kernel.macho.gpuaddon"
            writer(addon, [(helper, 0o755, b"fixture")])
            payload = addon.read_bytes()

        files = resident_package_policy.validate_sidecars(payload, trust_fixture([1, 1, 1, 1]))
        self.assertEqual(files, {helper.encode()})
        for counts in ([1, 1, 1], [1, 1, 1, 1, 6], [1, 1, 1, 1, 7]):
            with self.subTest(counts=counts), self.assertRaisesRegex(SystemExit, "matching trust modules"):
                resident_package_policy.validate_sidecars(payload, trust_fixture(counts))
        with self.assertRaisesRegex(SystemExit, "trust module variants do not match"):
            resident_package_policy.validate_sidecars(payload, trust_fixture([1, 1, 1, 7]))

    def test_layout(self):
        cpu_profile = parse_kv_config(ROOT / "configs/radxa_q8b_macos27_edl_cpu_metal_defconfig")
        old = parse_kv_config(ROOT / "configs/radxa_q8b_macos27_edl_persistent_data_defconfig")
        self.assertEqual(cpu_profile, dict(old, QCOM_MACOS_BOOT_PROFILE="cpu-metal", QCOM_MACOS_TARGET_NAME="radxa-q8b-macos27-edl-cpu-metal"))

    def test_adreno_layout_and_make_entry_points(self):
        from mk_edl_bundle import release_target
        from mk_esp_image import validate_adreno_layout

        config = "radxa_q8b_macos27_edl_adreno_defconfig"
        cfg = parse_kv_config(ROOT / "configs" / config)
        validate_adreno_layout(cfg)
        self.assertEqual(cfg["QCOM_MACOS_UFS_LAYOUT"], "3")
        self.assertEqual(cfg["QCOM_MACOS_WANT_DATA_RAMDISK"], "0")
        for key, value in (("QCOM_MACOS_UFS_LAYOUT", "2"), ("QCOM_MACOS_WANT_DATA_RAMDISK", "1")):
            with self.subTest(key=key), self.assertRaises(SystemExit):
                validate_adreno_layout({**cfg, key: value})
        for key in ("QCOM_MACOS_EFI_LAST_LBA", "QCOM_MACOS_USERDATA_FIRST_LBA", "QCOM_MACOS_USERDATA_LAST_LBA",
                    "QCOM_MACOS_LUN0_TOTAL_SECTORS", "QCOM_MACOS_EARLYLOG_START_LBA", "QCOM_MACOS_SECTOR_SIZE", "QCOM_MACOS_BOOT_MODE"):
            with self.subTest(key=key), self.assertRaises(SystemExit):
                validate_adreno_layout({**cfg, key: "0"})
        for backend, host, rescue, dpu in product(("host", "docker"), (0, 1), (0, 1), (None, 0, 2, 3)):
            with self.subTest(backend=backend, host=host, rescue=rescue, dpu=dpu):
                selection = [] if dpu is None else [f"DPU_MODE={dpu}"]
                output = subprocess.check_output(
                    ["make", "-n", "--no-print-directory", "stage", "esp-image", "edl-bundle", "qemu-smoke",
                     "qemu-usb-boot", "qemu-fastboot",
                     "QCOM_MACOS_CONFIG=" + config, f"QCOM_MACOS_BACKEND={backend}", f"USB_HOST={host}", f"QCOM_MACOS_USB_FASTBOOT={rescue}",
                     *selection],
                    cwd=ROOT, env={"PATH": os.defpath}, text=True)
                suffix = f"-dpu{dpu}" if dpu else ""
                stage = "adreno-metal" + ("-host" if host else "") + suffix
                target = "radxa-q8b-macos27-edl-adreno" + ("-host" if host else "") + ("-usb" if rescue else "") + suffix
                self.assertEqual(release_target(cfg, usb_host=host, usb_fastboot=rescue, dpu_mode=dpu or 0), target)
                self.assertIn(f'--out-dir "build/stage/{stage}"', output)
                self.assertIn(f'--stage-dir "build/stage/{stage}"', output)
                self.assertIn("--memory-mib 12256", output)
                self.assertNotIn("--data-ramdisk", output)
                self.assertEqual(output.count("--usb-host"), 6 * host)
                self.assertIn(f'qemu-fastboot-smoke.sh "{stage}"', output)
                self.assertEqual(output.count("--dpu "), 6 if dpu else 0)
                if dpu:
                    self.assertEqual(output.count(f"--dpu {dpu}"), 6)
                self.assertEqual(output.count(f'--esp-image "build/images/{target}/esp.img"'), 2)
                self.assertIn(f'--out "build/images/{target}/esp.img"', output)
                self.assertIn(f'--out-dir "out/release/{target}"', output)
                self.assertIn('qemu-smoke.sh --profile "adreno-metal"', output)

    def test_adreno_shell_uses_native_apfs(self):
        command = ["bash", "./scripts/30-storage/stage-payload.sh", "--profile", "adreno-metal", "--boot-mode", "auto"]
        env = {"PATH": os.defpath, "QCOM_MACOS_PYTHON": "echo", "QCOM_MACOS_DATA_RAMDISK": "trial.dbr"}
        args = subprocess.check_output(command, cwd=ROOT, env=env, text=True)
        work = ROOT / "build/adreno/unixnu/RadxaQ8B/macos-27.3-26C5035r/RadxaQ8B_macos"
        self.assertIn(f"--kernel {work}/kernel/kernel.macho ", args)
        self.assertIn(f"--vroot {work}/tree/build/sheng-source-storage/root-policies.bin ", args)
        words = args.split()
        self.assertEqual(words[words.index("--mount-runtime") + 1], str(ROOT / "build/adreno/native-runtime"))
        self.assertIn("q8b-apfs=1", words)
        self.assertIn("data-persist=2", words)
        self.assertIn("aks-data-identity=2", words)
        self.assertNotIn("data-init-empty", args)
        self.assertNotIn("--data-ramdisk", args)
        self.assertNotIn("trial.dbr", args)
        self.assertNotIn("--trial-", args)
        result = subprocess.run([*command, "--data-ramdisk", "trial.dbr"], cwd=ROOT, env=env, text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--data-ramdisk", result.stderr)

    def test_dpu_scanout_log_make_and_shell_reject_mixed_inputs(self):
        from mk_esp_image import image_config

        config = "radxa_q8b_macos27_edl_adreno_defconfig"
        cpu_profile = "radxa_q8b_macos27_edl_cpu_metal_defconfig"
        make = ["make", "--no-print-directory", "-n", "QCOM_MACOS_BACKEND=docker"]
        env = {"PATH": os.defpath, "QCOM_MACOS_PYTHON": "echo"}
        invalid = [[f"DPU_MODE={mode}"] for mode in ("", "1", "02", "03", "2 ", "2 0", "3 2", "4", "-1")]
        for mode in (2, 3):
            self.assertEqual(image_config(ROOT / "configs" / config, mode)["QCOM_MACOS_BOOT_PROFILE"], "adreno-metal")
            with self.assertRaisesRegex(SystemExit, "DPU_MODE"):
                image_config(ROOT / "configs" / cpu_profile, mode)
            invalid += [[f"DPU_MODE={mode}", entry] for entry in (
                "QCOM_MACOS_CONFIG=" + cpu_profile, "GPU_MODE=3", "GPU_MODE=0", "QCOM_MACOS_BOOT_MODE=oneshot", "trial-pack",
                "TRIAL_TRACE=auth", "RAM_DATA_SEED=trial.dbr", "RAM_SNAPSHOT=save", "TRIAL_UART=1")]
        for flags in invalid:
            with self.subTest(flags=flags):
                result = subprocess.run([*make, "stage", "QCOM_MACOS_CONFIG=" + config, *flags], cwd=ROOT,
                                        env=env, capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("DPU_MODE", result.stderr)
                self.assertNotIn("stage-payload.sh", result.stdout)
        for mode in (1, 2, 3):
            trial = subprocess.check_output(
                [*make, "_trial-pack", "ONESHOT_TRIAL_DIR=trial", "TRIAL_SESSION=setup", "TRIAL_TRACE=auth", "TRIAL_UART=1",
                 "TRIAL_MEMORY_MIB=12256", "GPU_MODE=4", f"DPU_MODE={mode}", "QCOM_MACOS_CONFIG=" + cpu_profile],
                cwd=ROOT, env=env, text=True)
            self.assertEqual(trial.count("--dpu"), 1)
            self.assertIn(f'--dpu "{mode}"', trial)
            self.assertIn("--out-dir build/data-boot/data-resume ", trial)
        shell = ["bash", "./scripts/30-storage/stage-payload.sh", "--profile", "adreno-metal", "--boot-mode", "auto"]
        for mode in ("2", "3"):
            result = subprocess.check_output([*shell, "--dpu", mode], cwd=ROOT, env=env, text=True)
            self.assertIn(f"--dpu {mode}", result)
        for extra in (["--dpu", "1"], ["--dpu", "02"], ["--dpu", "03"], ["--dpu", "2", "--dpu", "0"],
                      ["--dpu", "3", "--dpu", "2"], ["--profile", "data-resume", "--dpu", "2"],
                      ["--profile", "data-resume", "--dpu", "3"]):
            with self.subTest(extra=extra):
                result = subprocess.run([*shell, *extra], cwd=ROOT, env=env, capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn("stage_payload.py", result.stdout)

    def test_dpu_scanout_log_requires_the_signed_mount_helper_in_both_runtimes(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        marker = b"CAEnableIOSurfaceCompression"
        for resident in (False, True):
            options = dict(gpu_mode=4, resident=resident, auth=not resident)
            files, trust = hardware_fixture(4, resident=resident, mount_payload=VBLANK_HELPER)
            addon = addon_fixture(root / "addon", files, renderer=False)
            old, old_trust = hardware_fixture(4, resident=resident, mount_payload=marker + b"Old",
                                              markers=(*PROBE_MARKERS, marker))
            stale = addon_fixture(root / "stale", old, renderer=False)
            for mode in ((2, 3) if resident else (1, 2, 3)):
                with self.subTest(resident=resident, dpu=mode):
                    count = resident_package_policy.validate_renderer(addon, trust, **options, dpu_mode=mode)
                    self.assertEqual(count, 6 if resident else 12)
                    with self.assertRaisesRegex(SystemExit, "CAEnableIOSurfaceCompression"):
                        resident_package_policy.validate_sidecars(stale, old_trust, **options, dpu_mode=mode)
                    with self.assertRaisesRegex(SystemExit, "trust module"):
                        resident_package_policy.validate_sidecars(addon, old_trust, **options, dpu_mode=mode)
            legacy, legacy_trust = hardware_fixture(4, resident=resident, mount_payload=SCANOUT_HELPER)
            legacy_addon = addon_fixture(root / "legacy", legacy, renderer=False)
            resident_package_policy.validate_renderer(legacy_addon, legacy_trust, **options, dpu_mode=2)
            with self.assertRaisesRegex(SystemExit, "adreno-runtime"):
                resident_package_policy.validate_renderer(legacy_addon, legacy_trust, **options, dpu_mode=3)
            for mode in (True, "2", "3", 2.0, 3.0, -1, 4):
                with self.subTest(dpu=mode), self.assertRaisesRegex(SystemExit, "DPU_MODE"):
                    resident_package_policy.validate_renderer(addon, trust, **options, dpu_mode=mode)
        with self.assertRaisesRegex(SystemExit, "DPU_MODE"):
            resident_package_policy.validate_renderer(addon, trust, gpu_mode=4, resident=True, dpu_mode=1)
        for mode in (2, 3):
            with self.assertRaisesRegex(SystemExit, "DPU_MODE"):
                resident_package_policy.validate_renderer(addon, trust, gpu_mode=3, auth=True, dpu_mode=mode)

    def test_adreno_production_and_auth_are_mutually_exclusive(self):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        files, trust = hardware_fixture(4, resident=True)
        auth_files, auth_trust = hardware_fixture(4)
        self.assertEqual(len(files), 6)
        self.assertEqual(len(auth_files), 12)
        original = trust_fixture([1, 1, 1])
        (folder / "original.trustcache").write_bytes(original)
        (folder / "kernel.macho.trustcache").write_bytes(trust)
        addon = addon_fixture(folder / "kernel.macho.gpuaddon", files, renderer=False)
        resident_package_policy.validate_runtime(folder, folder / "original.trustcache", gpu_mode=4)
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_renderer(addon, trust, gpu_mode=4, auth=True)
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_renderer(addon, auth_trust, gpu_mode=4, resident=True)
        for path in auth_files.keys() - files.keys():
            extra = addon_fixture(folder / "extra", {**files, path: auth_files[path]}, renderer=False)
            with self.subTest(extra=path), self.assertRaises(SystemExit):
                resident_package_policy.validate_renderer(extra, trust, gpu_mode=4, resident=True)
        for path in files:
            reduced = {name: entry for name, entry in files.items() if name != path}
            wrong = addon_fixture(folder / "missing", reduced, renderer=False)
            with self.subTest(missing=path), self.assertRaises(SystemExit):
                resident_package_policy.validate_renderer(wrong, trust, gpu_mode=4, resident=True)
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_renderer(addon, trust, resident=True)
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_renderer(addon, trust, gpu_mode=4, resident=True, auth=True)

    def test_adreno_stage_uses_native_apfs_and_verified_components(self):
        import stage_payload
        from mk_esp_image import ADRENO_PAYLOAD, adreno_metadata, adreno_stage_metadata, validate_staged_files

        for usb_host in (False, True):
            with self.subTest(usb_host=usb_host), adreno_stage_fixture(usb_host=usb_host) as (stage, command, config):
                manifest = json.loads((stage / "manifest.json").read_bytes())
                self.assertEqual(manifest["profile"], "adreno-metal")
                self.assertEqual(manifest["boot_mode"], "auto")
                self.assertEqual(manifest["flag_file"], "AUTO_BOOT.FLAG")
                self.assertFalse((stage / "BOOT_XNU.FLAG").exists())
                self.assertFalse((stage / "scratch-data.img").exists())
                self.assertIs(stage_payload.devicetree.generate.call_args.kwargs["data"], False)
                self.assertEqual(set(manifest["adt_memory_map"]), {"TrustCache", "RootPolicies", "GpuAddon"})
                self.assertEqual(config["owned_memory_size"], hex(12256 << 20))
                payload = {name: (stage / name).read_bytes() for name in ADRENO_PAYLOAD}
                validate_staged_files(payload, manifest["files"], native=True)
                info = adreno_metadata(payload, manifest["original_trustcache"], data_uuid=None, usb_host=usb_host)
                for key in ("data_uuid", "data_volume_uuid", "data_sha256", "seed_identity"):
                    self.assertNotIn(key, manifest)
                    with self.subTest(key=key), self.assertRaises(SystemExit):
                        adreno_stage_metadata(payload, {**manifest, key: "stale"}, usb_host=usb_host, dpu_mode=0)
                with self.assertRaises(SystemExit):
                    adreno_metadata(payload, manifest["original_trustcache"], "stale", usb_host=usb_host)
                entries = {}
                resident_package_policy.addon_files(payload["kernel.macho.gpuaddon"], diagnostics=entries)
                script = "QcomMacosAppleAccount.command"
                source = ROOT / "board/runtime/desktop" / script
                self.assertEqual(entries[f"Library/Scripts/{script}".encode()], (0o755, source.read_bytes()))
                for field, value in (("gpu_mode", 4), ("memory_mib", 12256), ("addon_files", 7)):
                    self.assertEqual(manifest[field], value)
                    self.assertEqual(info[field], value)
                self.assertIs(info["usb_host"], usb_host)
                self.assertNotIn("metal_shader_test", manifest)
                args = info["boot_args"]
                self.assertEqual(manifest["boot_args"], args)
                self.assertLessEqual(len(args), 990)
                self.assertEqual(args.split().count("q8b-usb=1"), int(usb_host))
                for required in ("q8b-gpu=4", "q8b-metal=2", "gpu-addon=1", "q8b-apfs=1", "log-reserve=32",
                                 "aks-data-identity=2", "aks-keybag=1", "apfs-boot-shim=1",
                                 "data-persist=2", "data-fua=1", "native-ufs-coherent=0", "window-auto=0",
                                 "vm_compressor=2", "vm_compression_limit=294912",
                                 "vm_max_num_swap_files=1", "kern.compressor_pool_multiplier=3"):
                    self.assertIn(required, args.split())
                    with self.subTest(missing=required), self.assertRaises(SystemExit):
                        resident_package_policy.validate_boot_args(args.replace(required, ""), gpu_mode=4)
                for extra in ("q8b-uart=1", "serial=3", "autoreset=120", "q8b-login-trace=2", "q8b-ram=1",
                              "q8s=1", "q8b-metal-test=1", "lab=1", "data-reset=1", "data-init-empty=1",
                              "data-init-empty=0", "q8b-apfs=1", "q8b-gpu=4"):
                    with self.subTest(extra=extra), self.assertRaises(SystemExit):
                        resident_package_policy.validate_boot_args(args + " " + extra, gpu_mode=4)
                with self.assertRaises(SystemExit):
                    resident_package_policy.validate_boot_args(args)
                for marker in (b"[q8b-gpu]", b"RadxaQ8BAdrenoClient", b"NativeAdrenoMetal",
                               b"Q8B UFS layout v3", b"Q8B native APFS Data"):
                    with self.subTest(marker=marker), self.assertRaises(SystemExit):
                        resident_package_policy.validate_kernel(payload["kernel.macho"].replace(marker, b""), gpu_mode=4)
                for marker in (b"Q8BINIT2", b"SHNGDATA"):
                    with self.subTest(marker=marker), self.assertRaisesRegex(SystemExit, "overlay"):
                        resident_package_policy.validate_kernel(payload["kernel.macho"] + marker, gpu_mode=4)
                for extra in (["--memory-mib", "6144"], ["--boot-mode", "oneshot"], ["--trial-auth"],
                              ["--data-ramdisk", "missing.dbr"], ["--trust-cache", "other.trustcache"]):
                    with self.subTest(extra=extra), patch.object(sys, "argv", command + extra), self.assertRaises(SystemExit):
                        stage_payload.main()
                    assert_stage_preserved(self, stage, manifest)
                for name, data in payload.items():
                    with self.subTest(name=name), self.assertRaises(SystemExit):
                        validate_staged_files({**payload, name: data + b"x"}, manifest["files"], native=True)
                for name in ("kernel", "policy", "original.trustcache"):
                    path = stage.parent / name
                    body = path.read_bytes()
                    path.write_bytes(body[:-1] + bytes([body[-1] ^ 1]))
                    with self.subTest(stale=name), self.assertRaisesRegex(SystemExit, "SHA-256|IPSW"):
                        stage_payload.main()
                    assert_stage_preserved(self, stage, manifest)
                    path.write_bytes(body)

    def test_adreno_resident_video_requires_matching_kernel_and_boot_args(self):
        from mk_esp_image import ADRENO_PAYLOAD, adreno_stage_metadata

        for host, dpu in product((False, True), (0, 3)):
            with self.subTest(host=host, dpu=dpu), adreno_stage_fixture(usb_host=host, dpu_mode=dpu, video=True) as fixture:
                stage, _, _ = fixture
                manifest = json.loads((stage / "manifest.json").read_bytes())
                payload = {name: (stage / name).read_bytes() for name in ADRENO_PAYLOAD}
                options = dict(usb_host=host, dpu_mode=dpu)
                info = adreno_stage_metadata(payload, manifest, video=True, **options)
                self.assertIs(info["video"], True)
                self.assertEqual(info["addon_files"], resident_package_policy.resident_file_count(False))
                self.assertNotIn("video_test", manifest)
                self.assertEqual(info["boot_args"].split().count("q8v=1"), 1)
                self.assertNotIn(b"q8b-video", payload["kernel.macho.gpuaddon"])
                with self.assertRaisesRegex(SystemExit, "Commissioning"):
                    debug = payload["kernel.macho"] + b"q8b-commission\0"
                    adreno_stage_metadata({**payload, "kernel.macho": debug}, manifest, video=True, **options)
                with self.assertRaises(SystemExit):
                    args = payload["BOOT_ARGS.TXT"].rstrip() + b" q8b-commission=1\n"
                    adreno_stage_metadata({**payload, "BOOT_ARGS.TXT": args}, manifest, video=True, **options)
                with self.assertRaises(SystemExit):
                    adreno_stage_metadata(payload, manifest, **options)
                for marker in (VIDEO_MARKERS, b"q8v\0", b"[q8b-vpu] resident"):
                    with self.assertRaisesRegex(SystemExit, "video-kernel"):
                        wrong = payload["kernel.macho"].replace(marker, b"")
                        adreno_stage_metadata({**payload, "kernel.macho": wrong}, manifest, video=True, **options)
                for bad in (b"", b"q8v=0", b"q8v=1 q8v=1"):
                    args = payload["BOOT_ARGS.TXT"].replace(b"q8v=1", bad)
                    with self.assertRaises(SystemExit):
                        adreno_stage_metadata({**payload, "BOOT_ARGS.TXT": args}, manifest, video=True, **options)

    def test_adreno_video_make_targets_and_trial_isolation(self):
        make = ["make", "-n", "--no-print-directory", "QCOM_MACOS_BACKEND=docker", "VIDEO_CODEC=1", "USB_HOST=1",
                "QCOM_MACOS_CONFIG=radxa_q8b_macos27_edl_adreno_defconfig", "QCOM_MACOS_USB_FASTBOOT=1", "stage"]
        for mode, suffix in ((0, "-vpu"), (3, "-dpu3-vpu")):
            output = subprocess.check_output([*make, "esp-image", "edl-bundle", "qemu-smoke", "qemu-usb-boot",
                                              "qemu-fastboot", f"DPU_MODE={mode}"], cwd=ROOT, env={"PATH": os.defpath},
                                             text=True)
            self.assertEqual(output.count("--video"), 6)
            self.assertEqual(output.count("--usb-host"), 6)
            self.assertIn(f'--out-dir "build/stage/adreno-metal-host{suffix}"', output)
            self.assertIn(f'--out-dir "out/release/radxa-q8b-macos27-edl-adreno-host-usb{suffix}"', output)
            self.assertIn(f'qemu-fastboot-smoke.sh "adreno-metal-host{suffix}"', output)
        for wrong in ("GPU_MODE=3", "RAM_DATA_SEED=trial", "TRIAL_TRACE=auth", "bench-trial",
                      "QCOM_MACOS_CONFIG=radxa_q8b_macos27_edl_cpu_metal_defconfig"):
            result = subprocess.run([*make, wrong], cwd=ROOT, env={"PATH": os.defpath}, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"VIDEO_CODEC", result.stderr)
        for target in ("oneshot-pack", "gop-trial-pack", "oneshot-stage"):
            result = subprocess.run([*make[:-1], target], cwd=ROOT, env={"PATH": os.defpath}, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"VIDEO_CODEC", result.stderr)

    def test_dpu_scanout_log_stage_and_revalidation(self):
        import stage_payload
        from mk_esp_image import ADRENO_PAYLOAD, adreno_stage_metadata

        for host, dpu in product((False, True), (2, 3)):
            selectors = (f"q8b-dpu={dpu}", "vmm-hide=WindowServer", "dpu-scanout=0", "vsync=60",
                         "gop-hw-vblank=1" if dpu == 3 else "gop-hw-vblank=0", "q8b-gpu=4", "q8b-metal=2", "fb-gpu=0")
            other = 2 if dpu == 3 else 3
            with self.subTest(usb_host=host, dpu=dpu), adreno_stage_fixture(usb_host=host, dpu_mode=dpu) as fixture:
                stage, command, _ = fixture
                manifest = json.loads((stage / "manifest.json").read_bytes())
                default = command.copy()
                index = default.index("--out-dir")
                del default[index:index + 2]
                with patch.object(stage_payload, "REPO_ROOT", stage.parent), patch.object(sys, "argv", default):
                    stage_payload.main()
                name = "adreno-metal" + ("-host" if host else "") + f"-dpu{dpu}"
                default_stage = stage.parent / "build/stage" / name
                self.assertEqual(json.loads((default_stage / "manifest.json").read_bytes()), manifest)
                payload = {name: (stage / name).read_bytes() for name in ADRENO_PAYLOAD}
                info = adreno_stage_metadata(payload, manifest, usb_host=host, dpu_mode=dpu)
                self.assertEqual(manifest["dpu_mode"], dpu)
                self.assertEqual(info["dpu_mode"], dpu)
                self.assertEqual(info["addon_files"], resident_package_policy.resident_file_count(False))
                args = info["boot_args"]
                self.assertLessEqual(len(args.encode("ascii")), 990)
                self.assertEqual(args.split().count("q8b-usb=1"), int(host))
                self.assertNotIn("offline-legacy-transfer", args)
                for word in (*selectors, "native-ufs-coherent=0", "data-persist=2"):
                    self.assertEqual(args.split().count(word), 1)
                    for replacement in ("", word + " " + word, word.partition("=")[0] + "=9"):
                        with self.subTest(word=word, replacement=replacement), self.assertRaises(SystemExit):
                            resident_package_policy.validate_boot_args(args.replace(word, replacement), gpu_mode=4, dpu_mode=dpu)
                for extra in ("offline-legacy-transfer=0", "q8b-ram=1", "q8b-dpu=1", "vmm-hide=other"):
                    with self.subTest(extra=extra), self.assertRaises(SystemExit):
                        resident_package_policy.validate_boot_args(args + " " + extra, gpu_mode=4, dpu_mode=dpu)
                for mode in (0, 1, other, True, float(dpu), str(dpu)):
                    with self.subTest(mode=mode), self.assertRaises(SystemExit):
                        adreno_stage_metadata(payload, manifest, usb_host=host, dpu_mode=mode)
                for value in (None, 0, 1, other, float(dpu), str(dpu), True):
                    wrong = dict(manifest, dpu_mode=value)
                    if value is None:
                        del wrong["dpu_mode"]
                    with self.subTest(value=value), self.assertRaisesRegex(SystemExit, "dpu_mode"):
                        adreno_stage_metadata(payload, wrong, usb_host=host, dpu_mode=dpu)
                markers = [b"[q8b-dpu] mode=2 rc=", b"vmm-hide"]
                if dpu == 3:
                    markers.append(b"[q8b-vb]")
                for marker in markers:
                    wrong = {**payload, "kernel.macho": payload["kernel.macho"].replace(marker, b"")}
                    with self.subTest(marker=marker), self.assertRaisesRegex(SystemExit, "kernel marker"):
                        adreno_stage_metadata(wrong, manifest, usb_host=host, dpu_mode=dpu)
                old, old_trust = hardware_fixture(4, resident=True)
                stale = addon_fixture(stage.parent / "old", old, renderer=False)
                wrong = {**payload, "kernel.macho.gpuaddon": stale, "kernel.macho.trustcache": old_trust}
                with self.assertRaisesRegex(SystemExit, "CAEnableIOSurfaceCompression"):
                    adreno_stage_metadata(wrong, manifest, usb_host=host, dpu_mode=dpu)
                for selector in (*selectors, "offline-legacy-transfer=1"):
                    polluted = command.copy()
                    polluted[polluted.index("--boot-args") + 1] += " " + selector
                    with (self.subTest(selector=selector), patch.object(sys, "argv", polluted),
                          self.assertRaisesRegex(SystemExit, "selectors")):
                        stage_payload.main()
                    assert_stage_preserved(self, stage, manifest)

    def test_dpu_scanout_log_legacy_stage_has_no_display_override(self):
        from mk_esp_image import ADRENO_PAYLOAD, adreno_stage_metadata

        with adreno_stage_fixture() as (stage, _, _):
            manifest = json.loads((stage / "manifest.json").read_bytes())
            payload = {name: (stage / name).read_bytes() for name in ADRENO_PAYLOAD}
            info = adreno_stage_metadata(payload, manifest, usb_host=False, dpu_mode=0)
            self.assertNotIn("dpu_mode", manifest)
            self.assertNotIn("dpu_mode", info)
            self.assertIn("offline-legacy-transfer=1", info["boot_args"].split())
            with self.assertRaises(SystemExit):
                adreno_stage_metadata(payload, manifest, usb_host=False, dpu_mode=2)
            for extra in ("q8b-dpu", "q8b-dpu=0", "q8b-dpu=2", "q8b-dpu=3", "vmm-hide=WindowServer"):
                with self.subTest(extra=extra), self.assertRaises(SystemExit):
                    resident_package_policy.validate_boot_args(info["boot_args"] + " " + extra, gpu_mode=4)

    def test_adreno_adt_checks_memory_bytes_and_map_slots(self):
        from stage_payload import memory_map_keys

        tree = adreno_adt(ramdisk=None)
        self.assertEqual(memory_map_keys(tree, 12256, native=True), resident_package_policy.GRAPHICS_MEMORY_MAP)
        for name in ("PackedRAMDisk", "RAMDisk"):
            with self.subTest(name=name), self.assertRaises(RuntimeError):
                memory_map_keys(adreno_adt(ramdisk=name), 12256, native=True)
        for key, value in (("dram-base", bytes(8)), ("dram-size", struct.pack("<Q", 12256 << 20)),
                           ("darwinboot-memory-size", struct.pack("<Q", 6144 << 20)),
                           ("darwinboot-memory-floor", bytes(8)), ("darwinboot-memory-outside-kept", bytes(16)),
                           ("ephemeral-storage", struct.pack("<I", 1)), ("darwinboot-loader-inputs", bytes(63)),
                           ("darwinboot-memory-excluded", bytes(1023) + b"\1"),
                           ("darwinboot-memory-outside", bytes(1023))):
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                memory_map_keys(adreno_adt(ramdisk=None, **{key: value}), 12256, native=True)
        slot = tree.index(b"GpuAddon") + 36
        for altered in (tree[:-1], tree + b"x", tree.replace(b"GpuAddon", b"OtherKey"),
                        tree[:slot] + b"\1" + tree[slot + 1:]):
            with self.assertRaises(RuntimeError):
                memory_map_keys(altered, 12256, native=True)

    def test_adreno_fat_readback_and_edl_metadata(self):
        for mode in (0, 2, 3):
            with self.subTest(dpu_mode=mode):
                self.check_adreno_fat_readback(mode)

    def check_adreno_fat_readback(self, mode):
        from mk_edl_bundle import validate_adreno_esp
        from mk_esp_image import ADRENO_PAYLOAD, adreno_metadata, read_adreno_esp, run_mtools
        from legacy_ufs import FULL

        with adreno_stage_fixture(usb_host=True, dpu_mode=mode) as (stage, _, _):
            manifest = json.loads((stage / "manifest.json").read_bytes())
            payload = {name: (stage / name).read_bytes() for name in ADRENO_PAYLOAD}
            # A small FAT volume exercises mtools without building a release image or a full disk.
            image = stage.parent / "fixture.fat"
            image.write_bytes(bytes(2 << 20))
            run_mtools(["mformat", "-i", str(image), "::"])
            run_mtools(["mmd", "-i", str(image), "::/EFI", "::/EFI/Q8B"])
            for name, data in payload.items():
                run_mtools(["mcopy", "-i", str(image), "-", f"::/EFI/Q8B/{name}"], data)
            self.assertEqual(read_adreno_esp(image), payload)
            graphics = adreno_metadata(payload, manifest["original_trustcache"], data_uuid=None, usb_host=True, dpu_mode=mode)
            data = {**FULL.store(), "kernel_sha256": manifest["files"]["kernel.macho"]["sha256"]}
            meta = dict(storage=data, native_graphics=graphics, usb_fastboot=False, bytes=2 << 20, mib=2, sectors_4k=512)
            validate_adreno_esp(image, meta, usb_host=True, dpu_mode=mode)
            others = {0, 2, 3} - {mode}
            for other in others:
                with self.subTest(other=other), self.assertRaises(SystemExit):
                    validate_adreno_esp(image, meta, usb_host=True, dpu_mode=other)
            for value in (*others, str(mode), float(mode), True):
                with self.subTest(value=value), self.assertRaises(SystemExit):
                    validate_adreno_esp(image, dict(meta, native_graphics=dict(graphics, dpu_mode=value)), usb_host=True, dpu_mode=mode)
            for field in ("bytes", "mib", "sectors_4k"):
                with self.subTest(field=field), self.assertRaisesRegex(SystemExit, "sector size"):
                    validate_adreno_esp(image, {**meta, field: 1}, usb_host=True, dpu_mode=mode)
            with self.assertRaises(SystemExit):
                validate_adreno_esp(image, meta, usb_host=False, dpu_mode=mode)
            for label, key in (("native_graphics", "addon_sha256"), ("native_graphics", "trustcache_sha256"), ("native_graphics", "vroot_sha256"),
                               ("native_graphics", "adt_sha256"), ("native_graphics", "original_trustcache_sha256"),
                               ("storage", "kernel_sha256"), ("storage", "data_mode"), ("storage", "data_pages"),
                               ("storage", "metadata_blocks"), ("storage", "data_sha256")):
                wrong = {**meta, label: {**meta[label], key: "0" * 64}}
                with self.subTest(key=key), self.assertRaises(SystemExit):
                    validate_adreno_esp(image, wrong, usb_host=True, dpu_mode=mode)
            with self.assertRaises(SystemExit):
                read_adreno_esp(image, usb_fastboot=True)
            for name in ("usb.efi", "usb.dtb", "usb.cpio.gz"):
                run_mtools(["mcopy", "-i", str(image), "-", f"::/EFI/Q8B/{name}"], b"fixture")
            self.assertEqual(read_adreno_esp(image, usb_fastboot=True), payload)
            run_mtools(["mcopy", "-i", str(image), "-", "::/EFI/Q8B/USB_FASTBOOT.FLAG"], b"1")
            with self.assertRaisesRegex(SystemExit, "auto boot flag"):
                read_adreno_esp(image, usb_fastboot=True)
            with image.open("r+b") as stream:
                stream.seek(11)
                stream.write(struct.pack("<H", 4096))
            with self.assertRaisesRegex(SystemExit, "sector size"):
                validate_adreno_esp(image, meta, usb_host=True, dpu_mode=mode)

    def test_adreno_qemu_checks_each_handoff_address(self):
        row = ("DARWINBOOT: ARM64 va=0xFFFFFFF007004000 pa=0x49004000 args=0x518A4000 "
               "entry=0x4DCBE490 owned=0x2FE000000\n")
        resident_package_policy.validate_adreno_handoff(row)
        for bad in ("", row * 2, row.replace("0x2FE000000", "0x180000000"),
                    row.replace("0x49004000", "0x39004000"), row.replace("0x49004000", "0x49008000"),
                    row.replace("0x518A4000", "0x400000000"), row.replace("0x4DCBE490", "0x49003FFC")):
            with self.subTest(bad=bad), self.assertRaises(SystemExit):
                resident_package_policy.validate_adreno_handoff(bad)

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
        markers = b"data-init-empty [q8b-gop] NativeLegacyDisplay QcomMacosEthernet QcomMacosSoftwareMetal q8b-hid aks-keybag"
        (work / "kernel").write_bytes(str(volume).encode() + markers)
        original = work / "original.trustcache"
        original.write_bytes(trust_fixture([1, 1, 1]))
        from test_cpu_metal_renderer_addon import renderer_fixture
        _, trust = renderer_fixture(work / "kernel.macho.gpuaddon")
        (work / "kernel.macho.trustcache").write_bytes(trust)
        addon = runpy.run_path(str(UNIXNU / "scripts/addon-add-dir.py"))
        command = ["bash", ROOT / "scripts/30-storage/stage-payload.sh", "--profile", "cpu-metal",
                   "--boot-mode", "auto", "--out-dir", stage, "--unixnu-out", work,
                   "--kernel", work / "kernel", "--vroot", work / "policy",
                   "--data-ramdisk", work / "seed", "--mount-runtime", work]
        subprocess.run(command, check=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
        manifest = json.loads((stage / "manifest.json").read_text())
        self.assertEqual(manifest["profile"], "cpu-metal")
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
                      "q8b-lan=invalid", "q8b-apfs=1",
                      "q8b-ram=1", "exc-name=mobileactivationd", "q8b-rtc=1", "q8b-boot=1", "q8b-login-trace=1", "x" * 991):
            with self.subTest(extra=extra), self.assertRaises(SystemExit):
                resident_package_policy.validate_boot_args(args + " " + extra)
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_boot_args(args.replace("log=1", "log=0"))
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_boot_args(args.replace("q8b-hid=1", "q8b-hid=2"))
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_boot_args(args.replace("aks-keybag=1", "aks-keybag=0"))
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_kernel(markers.replace(b"q8b-hid", b""))
        with self.assertRaisesRegex(SystemExit, "USB host"):
            resident_package_policy.validate_kernel(markers, usb_host=True)
        with self.assertRaisesRegex(SystemExit, "USB host"):
            resident_package_policy.validate_boot_args(args, usb_host=True)
        (work / "kernel").write_bytes(str(volume).encode() + markers + b" RadxaQ8BUsbXhci [q8b-usb]")
        subprocess.run([*command, "--usb-host"], check=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
        usb_args = (stage / "BOOT_ARGS.TXT").read_text().strip()
        self.assertEqual(usb_args.split(), [*args.split(), "q8b-usb=1"])
        resident_package_policy.validate_boot_args(usb_args, usb_host=True)
        with self.assertRaisesRegex(SystemExit, "USB host"):
            resident_package_policy.validate_boot_args(usb_args, usb_host=False)
        with self.assertRaisesRegex(SystemExit, "USB host"):
            resident_package_policy.validate_boot_args(usb_args.replace("q8b-usb=1", "q8b-usb=2"))
        original.write_bytes(trust_fixture([2, 1, 1]))
        with self.assertRaises(SystemExit):
            resident_package_policy.validate_runtime(stage, original)
        addon["write"](stage / "kernel.macho.gpuaddon", [("bootshim/apfs_boot_util", 0o755, b"fixture")])
        (stage / "kernel.macho.trustcache").write_bytes(trust_fixture([1, 1, 1, 1]))
        with self.assertRaisesRegex(SystemExit, r"Rebuild cpu-metal-runtime \(missing"):
            resident_package_policy.validate_runtime(stage, original)


if __name__ == "__main__":
    unittest.main()
