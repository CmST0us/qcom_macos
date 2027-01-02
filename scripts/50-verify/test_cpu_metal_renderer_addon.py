"""Check the NGPUADD2 renderer package without running any guest program."""
import hashlib
from pathlib import Path
import plistlib
import runpy
import struct
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import resident_package_policy as policy  # noqa: E402

ADDON = runpy.run_path(str(ROOT / "third_party/UniXNU/scripts/addon-add-dir.py"))
CONTENTS = "GPUBundles/XnuCpuMetal.bundle/Contents/"
PROGRAM = CONTENTS + "Helpers/QcomMacosRender"
LABEL = "org.unixnu.QcomMacos.renderd"
PLIST = f"Library/LaunchDaemons/{LABEL}.plist"
BACKEND = "/Library/" + CONTENTS + "Frameworks/libxnu_renderer.dylib"
JIT = "com.apple.security.cs.allow-jit"


def renderd(*, label=LABEL, backend=BACKEND, jit=True):
    """Model a one-page signed arm64e executable with one LC_LOAD_DYLIB."""
    path = backend.encode() + b"\0"
    path += bytes(-len(path) % 8)
    load = struct.pack("<6I", 12, 24 + len(path), 24, 0, 0, 0) + path
    header = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0x81000002, 2, 2, len(load) + 16, 0, 0)
    limit = len(header) + len(load) + 16
    xml = plistlib.dumps({JIT: jit})
    der = b"\x70\x2b\x02\x01\x01\xb0\x26\x30\x24\x0c\x1f" + JIT.encode() + b"\x01\x01\xff"
    xml = struct.pack(">II", 0xFADE7171, len(xml) + 8) + xml
    der = struct.pack(">II", 0xFADE7172, len(der) + 8) + der
    special = hashlib.sha256(der).digest() + bytes(32) + hashlib.sha256(xml).digest() + bytes(4 * 32)
    identifier = label.encode() + b"\0"
    hashes = 44 + len(identifier) + len(special)
    primary = 12 + 3 * 8
    xml_offset = primary + hashes + 32
    der_offset = xml_offset + len(xml)
    size = der_offset + len(der)
    code = header + load + struct.pack("<4I", 0x1D, 16, limit, size)
    directory = struct.pack(">9I4BI", 0xFADE0C02, hashes + 32, 0x20001, 2, hashes, 44,
                            7, 1, limit, 32, 2, 0, 14, 0)
    directory += identifier + special + hashlib.sha256(code).digest()
    index = struct.pack(">9I", 0xFADE0CC0, size, 3, 0, primary, 5, xml_offset, 7, der_offset)
    record = struct.pack("<20sI", hashlib.sha256(directory).digest()[:20], 2)
    return code + index + directory + xml + der, record


def renderer_fixture(path, helpers=None, trust=None, *, job=None, worker=None):
    """Add the resident renderer to an optional diagnostic fixture and its trust cache."""
    if trust is None:
        from test_resident_package_policy import trust_fixture
        trust = trust_fixture([1, 1, 1, 1, 6])
    binary, record = worker or renderd()
    launch = dict(Label=LABEL, UserName="_windowserver", ProcessType="Interactive",
                  RunAtLoad=True, KeepAlive=True, ThrottleInterval=5, ProgramArguments=["/Library/" + PROGRAM])
    if job:
        launch.update(job)
    files = {
        "bootshim/apfs_boot_util": (0o755, b"mount"),
        PROGRAM: (0o755, binary),
        PLIST: (0o644, plistlib.dumps(launch)),
        CONTENTS + "MacOS/XnuCpuMetal": (0o755, b"metal"),
        CONTENTS + "Frameworks/libvulkan.1.dylib": (0o755, b"vulkan"),
        CONTENTS + "Frameworks/libvulkan_lvp.dylib": (0o755, b"lavapipe"),
        CONTENTS + "Frameworks/libxnu_m2v.dylib": (0o755, b"bridge"),
        CONTENTS + "Frameworks/libxnu_renderer.dylib": (0o755, b"backend"),
        CONTENTS + "Info.plist": (0o644, b"metadata"),
        CONTENTS + "Resources/lvp_icd.aarch64.json": (0o644, b"driver"),
        CONTENTS + "Resources/vulkan/icd.d/lvp_icd.aarch64.json": (0o644, b"driver"),
        CONTENTS + "_CodeSignature/CodeResources": (0o644, b"resources"),
    }
    files.update(helpers or {})
    ADDON["write"](path, [(name, *entry) for name, entry in files.items()])
    first = struct.unpack_from("<I", trust, 20)[0] + 24
    return path.read_bytes(), trust[:first] + record + trust[first + 24:]


class CpuMetalRendererTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.stage = Path(directory.name)
        self.path = self.stage / "kernel.macho.gpuaddon"

    def test_resident_and_signin_install_counts(self):
        from test_resident_package_policy import POLICY_IMPORT, account_fixture, auth_fixture, loginlog_fixture, trust_fixture
        addon, trust = renderer_fixture(self.path)
        self.assertEqual(policy.validate_renderer(addon, trust), 12)
        original = self.stage / "original.trustcache"
        original.write_bytes(trust_fixture([1, 1, 1]))
        (self.stage / "kernel.macho.trustcache").write_bytes(trust)
        policy.validate_runtime(self.stage, original)
        renderer_fixture(self.path, job={"UserName": "root"})
        with self.assertRaisesRegex(SystemExit, "renderd launchd"):
            policy.validate_runtime(self.stage, original)
        probes = auth_fixture(account_fixture(symbol=POLICY_IMPORT), loginlog_fixture())
        addon, trust = renderer_fixture(self.path, *probes)
        flags = {}
        self.assertEqual(policy.validate_renderer(addon, trust, auth=True, trial_flags=flags), 16)
        self.assertEqual(flags, {"account_policy": True})
        with self.assertRaises(SystemExit):
            policy.validate_renderer(addon, trust)

    def test_job_identity_arguments_and_types(self):
        for key, value in (("Label", "other"), ("UserName", "root"), ("KeepAlive", 1),
                           ("RunAtLoad", 1), ("ThrottleInterval", 5.0), ("ProcessType", "Background"),
                           ("ProgramArguments", ["/Library/" + PROGRAM, "--worker"]),
                           ("ProgramArguments", ["/" + PROGRAM]), ("Program", "/other"),
                           ("EnvironmentVariables", {"QCOM_MACOS_TRIAL_CACHE": "1"})):
            with self.subTest(key=key, value=value), self.assertRaisesRegex(SystemExit, "renderd launchd"):
                policy.validate_renderer(*renderer_fixture(self.path, job={key: value}))

    def test_trial_cache_only_belongs_to_activation(self):
        from test_resident_package_policy import account_fixture, diagnostic_fixture
        activation = diagnostic_fixture(policy.BOOTLOG_JOB, policy.BOOTLOG_PROGRAM, login=False)
        cache = {"EnvironmentVariables": {"QCOM_MACOS_TRIAL_CACHE": "1"}}
        for mode, probes, expected, wrong in (("activation", activation, cache, None),
                                              ("login", account_fixture(), None, cache)):
            options = {mode: True, "require_renderer": True}
            with self.subTest(mode=mode):
                pair = renderer_fixture(self.path, *probes, job=expected)
                self.assertEqual(len(policy.validate_sidecars(*pair, **options)), 14)
                with self.assertRaisesRegex(SystemExit, "renderd launchd"):
                    policy.validate_sidecars(*renderer_fixture(self.path, *probes, job=wrong), **options)

    def test_install_directory_and_modes(self):
        _, trust = renderer_fixture(self.path)
        files = ADDON["read"](self.path)
        for index, (name, mode, body) in enumerate(files):
            for replacement in ([], [(name, mode ^ 0o111, body)], [(name, mode, b"")]):
                with self.subTest(name=name, entries=len(replacement)), self.assertRaises(SystemExit):
                    ADDON["write"](self.path, files[:index] + replacement + files[index + 1:])
                    policy.validate_renderer(self.path.read_bytes(), trust)
        for extra in (files[0], ("Library/" + PROGRAM, 0o755, b"alias")):
            with self.subTest(extra=extra[0]), self.assertRaises(SystemExit):
                ADDON["write"](self.path, files + [extra])
                policy.validate_renderer(self.path.read_bytes(), trust)

    def test_renderer_signature_and_trust(self):
        for changes in (dict(label="other"), dict(backend="@rpath/libxnu_renderer.dylib"),
                        dict(backend="/wrong/backend"), dict(jit=False), dict(jit=1)):
            with self.subTest(changes=changes), self.assertRaises(SystemExit):
                policy.validate_renderer(*renderer_fixture(self.path, worker=renderd(**changes)))
        binary, record = renderd()
        for offset in (24, -1):
            damaged = bytearray(binary)
            damaged[offset] ^= 1
            with self.subTest(offset=offset), self.assertRaisesRegex(SystemExit, "hash|entitlements"):
                policy.validate_renderer(*renderer_fixture(self.path, worker=(bytes(damaged), record)))
        addon, trust = renderer_fixture(self.path)
        for bad in (trust.replace(record, bytes(24)), trust[:-24] + record,
                    trust.replace(record, record[:20] + bytes(4))):
            with self.assertRaisesRegex(SystemExit, "trust module"):
                policy.validate_renderer(addon, bad)

    def test_bad_job_and_program_payloads(self):
        for path, mode in ((PLIST, 0o644), (PROGRAM, 0o755)):
            with self.subTest(path=path), self.assertRaises(SystemExit):
                policy.validate_renderer(*renderer_fixture(self.path, {path: (mode, b"invalid")}))
            addon, trust = renderer_fixture(self.path)
            name = path.encode() + b"\0"
            start = addon.index(name) + len(name) + (-len(name) % 8)
            damaged = addon[:start] + b"\0" + addon[start + 1:]
            with self.subTest(compressed=path), self.assertRaisesRegex(SystemExit, "Damaged"):
                policy.validate_renderer(damaged, trust)


if __name__ == "__main__":
    unittest.main()
