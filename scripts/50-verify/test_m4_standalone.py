"""Exercise resident M4 staging with a one-page DBR fixture and the cached board DTS."""
from itertools import product
import hashlib
import json
import os
from pathlib import Path
import plistlib
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid

ROOT = Path(__file__).resolve().parents[2]
UNIXNU = ROOT / "third_party/UniXNU"
sys.path.insert(0, str(ROOT / "scripts/lib"))
import m4_standalone  # noqa: E402
from mk_esp_image import parse_kv_config  # noqa: E402


def trust_fixture(counts):
    modules = bytearray()
    offsets = []
    for index, count in enumerate(counts):
        offsets.append(4 * (len(counts) + 1) + len(modules))
        modules.extend(struct.pack("<I16sI", 2, bytes([index]) * 16, count) + bytes(24 * count))
    return struct.pack(f"<{len(counts) + 1}I", len(counts), *offsets) + modules


def diagnostic_fixture(label, program, *, login):
    # A minimal Mach-O header with one CodeDirectory for the pairing check.
    directory = bytearray(44)
    struct.pack_into(">II", directory, 0, 0xFADE0C02, len(directory))
    directory[36:38] = bytes([32, 2])
    directory[40:44] = b"user" if login else b"logs"
    sig = struct.pack(">5I", 0xFADE0CC0, 20 + len(directory), 1, 0, 20) + directory
    binary = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0x81000002, 2, 1, 16, 0, 0)
    binary += struct.pack("<4I", 0x1D, 16, 48, len(sig)) + sig
    item = hashlib.sha256(directory).digest()[:20] + bytes([2, 0, 0, 0])
    trust = trust_fixture([1, 1, 1, 1, 7])[:-24] + item
    job = dict(Label=label, ProgramArguments=["/" + program], RunAtLoad=True,
               ProcessType="Background", LaunchOnlyOnce=True)
    if login:
        job["UserName"] = "nobody"
    return {program: (0o755, binary), f"Library/LaunchDaemons/{label}.plist": (0o644, plistlib.dumps(job))}, trust


class StandaloneM4(unittest.TestCase):
    def test_only_the_selected_ram_diagnostic_can_be_staged(self):
        writer = runpy.run_path(str(UNIXNU / "scripts/addon-add-dir.py"))["write"]
        renderer = "GPUBundles/XnuCpuMetal.bundle/Contents/Helpers/q8b-renderd"
        regular = trust_fixture([1, 1, 1, 1, 6])
        bootlog, log_trust = diagnostic_fixture(m4_standalone.BOOTLOG_JOB, m4_standalone.BOOTLOG_PROGRAM, login=False)
        account, login_trust = diagnostic_fixture(m4_standalone.ACCOUNT_JOB, m4_standalone.ACCOUNT_PROGRAM, login=True)
        probes = {**bootlog, **account}
        with tempfile.TemporaryDirectory() as folder:
            addon = Path(folder) / "kernel.macho.gpuaddon"
            variants = [({}, regular, {}), (bootlog, log_trust, {"activation": True}),
                        (account, login_trust, {"login": True})]
            for mask in product((False, True), repeat=4):
                files = [name for name, present in zip(probes, mask) if present]
                writer(addon, [(renderer, 0o755, b"fixture"), *((name, *probes[name]) for name in files)])
                payload = addon.read_bytes()
                for expected, expected_trust, options in variants:
                    for trust in (regular, log_trust, login_trust):
                        with self.subTest(files=files, options=options, match=trust == expected_trust):
                            if files == list(expected) and trust == expected_trust:
                                m4_standalone.validate_sidecars(payload, trust, **options)
                            else:
                                with self.assertRaises(SystemExit):
                                    m4_standalone.validate_sidecars(payload, trust, **options)
                with self.assertRaises(SystemExit):
                    m4_standalone.validate_sidecars(payload, login_trust, activation=True, login=True)

            (program, (_, executable)), (plist, (_, job_data)) = account.items()
            wrong_user = plistlib.loads(job_data)
            del wrong_user["UserName"]
            for mode, binary, job in ((0o644, executable, job_data), (0o755, executable[:-1], job_data),
                                      (0o755, executable, plistlib.dumps(wrong_user)), (0o755, executable, b"bad")):
                writer(addon, [(renderer, 0o755, b"fixture"), (program, mode, binary), (plist, 0o644, job)])
                with self.assertRaises(SystemExit):
                    m4_standalone.validate_sidecars(addon.read_bytes(), login_trust, login=True)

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
        page = bytearray(4096)
        page[32:36] = b"APSB"
        page[240:256] = volume.bytes
        header = struct.pack("<8sIIQQQQ", b"DBRDISK1", 1, 4096, 10 * 1024**3, 1, 0, 4096)
        (work / "seed").write_bytes(header + page)
        (work / "policy").write_bytes(b"fixture")
        markers = b"data-init-empty [q8b-gop] NativeLegacyDisplay Q8BEthernet Q8BSoftwareMetal q8b-hid aks-keybag"
        (work / "kernel").write_bytes(str(volume).encode() + markers)
        original = work / "original.trustcache"
        original.write_bytes(trust_fixture([1, 1, 1]))
        (work / "kernel.macho.trustcache").write_bytes(trust_fixture([1, 1, 1, 1, 6]))
        bundle = "GPUBundles/XnuCpuMetal.bundle/Contents/"
        names = ["bootshim/apfs_boot_util", bundle + "MacOS/XnuCpuMetal", bundle + "Helpers/q8b-renderd",
                 bundle + "Frameworks/libxnu_m2v.dylib", bundle + "Frameworks/libxnu_renderer.dylib",
                 bundle + "Frameworks/libvulkan_lvp.dylib", "Library/LaunchDaemons/org.unixnu.q8b.renderd.plist"]
        addon = runpy.run_path(str(UNIXNU / "scripts/addon-add-dir.py"))
        addon["write"](work / "kernel.macho.gpuaddon", [(name, 0o755, b"fixture") for name in names])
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
        self.assertEqual((stage / "scratch-data.img").read_bytes(), header + page)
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
        original.write_bytes(trust_fixture([2, 1, 1]))
        with self.assertRaises(SystemExit):
            m4_standalone.validate_runtime(stage, original)
        addon["write"](stage / "kernel.macho.gpuaddon", [("bootshim/apfs_boot_util", 0o755, b"fixture")])
        (stage / "kernel.macho.trustcache").write_bytes(trust_fixture([1, 1, 1, 1]))
        with self.assertRaisesRegex(SystemExit, r"Rebuild m4-runtime \(missing"):
            m4_standalone.validate_runtime(stage, original)


if __name__ == "__main__":
    unittest.main()
