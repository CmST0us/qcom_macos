"""Exercise make lab-data-seed with the real DBR reader and an unprivileged writer."""
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid

from test_resident_package_policy import ROOT, UNIXNU, seed_fixture
from oneshot_bundle import packed_ramdisk, seed_uuid


# Intercept the complete sudo invocation. Never execute the supplied command.
FAKE_WRITER = """\
import json
import os
import sys
from pathlib import Path

if os.environ["PATH"] != str(Path("bin").resolve()):
    sys.exit("unexpected writer PATH")
tool = Path("third_party/UniXNU/scripts/make-macos-data-seed.py").resolve()
_, output, *options = sys.argv[sys.argv.index(str(tool)) + 1:]
if "--user-stdin" in options and json.load(sys.stdin)["name"] != "fixture":
    sys.exit("unexpected user")
target = Path(output)
target.write_bytes(Path("candidate").read_bytes())
target.chmod(0o644)
print("writer", *options)
if os.environ.get("WRITER_MODE") == "fail":
    sys.exit("simulated partial write")
if os.environ.get("WRITER_MODE") == "directory":
    Path(os.environ["RAM_DATA_SEED"]).mkdir()
"""


class LabSeedTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        for name in ("Makefile", "mk", "configs", "scripts/lib/common.sh",
                     "scripts/30-storage/make-data-seed.sh", "third_party/UniXNU/scripts/unixnu",
                     "third_party/UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py"):
            link = self.root / name
            link.parent.mkdir(parents=True, exist_ok=True)
            link.symlink_to(os.path.relpath(ROOT / name, link.parent))
        image = self.root / "third_party/UniXNU/out/ipsw/26C5035r/141-22233-021.dmg"
        image.parent.mkdir(parents=True)
        image.touch()

        # Only these commands are visible to make and its shell, even if the stub fails.
        self.bin = self.root / "bin"
        self.bin.mkdir()
        for name in ("bash", "dirname", "mkdir", "mktemp", "rm", "rmdir", "ln", "chmod", "shasum"):
            (self.bin / name).symlink_to(os.path.relpath(shutil.which(name, path=os.defpath), self.bin))
        stub = self.bin / "sudo"
        stub.write_text(f"#!{sys.executable} -B\n" + FAKE_WRITER)
        stub.chmod(0o700)

        self.volume = uuid.uuid4()
        self.original = self.root / "dl/q8b-data-seed/data.dbr"
        self.original.parent.mkdir(parents=True)
        self.seed = seed_fixture(self.volume)
        self.original.write_bytes(self.seed)
        self.candidate = self.root / "candidate"
        self.candidate.write_bytes(self.seed[:-1] + b"B")
        self.output = self.root / "trial/lab.dbr"

    def make_seed(self, output, **env):
        before = self.original.stat()
        result = subprocess.run(
            [shutil.which("make", path=os.defpath), "lab-data-seed",
             f"RAM_DATA_SEED={output.relative_to(self.root)}", f"PATH={self.bin}"],
            cwd=self.root, env={**env, "PATH": str(self.bin), "QCOM_MACOS_PYTHON": sys.executable},
            stdin=subprocess.DEVNULL, start_new_session=True, capture_output=True, text=True, timeout=15)
        self.assertEqual(self.original.read_bytes(), self.seed)
        after = self.original.stat()
        self.assertEqual((before.st_ino, before.st_mode), (after.st_ino, after.st_mode))
        return result

    def assert_published(self, user_flag, **env):
        result = self.make_seed(self.output, **env)
        self.assertEqual(result.returncode, 0, result.stderr)
        volume = str(self.volume).upper()
        options = next(line for line in result.stdout.splitlines() if line.startswith("writer "))
        self.assertIn(f"--volume-uuid {volume}", options)
        self.assertCountEqual(options.split(), ["writer", "--gib", "10", "--volume-uuid", volume,
                                                "--skip-setup", user_flag])
        self.assertEqual(seed_uuid(UNIXNU, self.output), volume)
        self.assertNotEqual(packed_ramdisk.seed_identity(*packed_ramdisk.regions(self.seed)),
                            packed_ramdisk.seed_identity(*packed_ramdisk.regions(self.output.read_bytes())))
        self.assertEqual(stat.S_IMODE(self.output.stat().st_mode), 0o600)
        self.assertEqual(list(self.output.parent.iterdir()), [self.output])

    def test_interactive_seed_reuses_original_uuid(self):
        self.assert_published("--interactive-user")

    def test_explicit_user_uses_stdin(self):
        (self.root / "getpass.py").write_text("def getpass():\n    return ''\n")
        self.assert_published("--user-stdin", QCOM_MACOS_LAB_USER="fixture")

    def test_rejects_existing_paths_before_writing(self):
        self.output.parent.mkdir()
        self.output.write_bytes(b"existing")
        dangling = self.output.with_name("dangling")
        dangling.symlink_to("missing")
        for path in (self.original, self.output, self.output.parent, dangling):
            with self.subTest(path=path.name):
                result = self.make_seed(path)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("输出路径必须为空", result.stderr)
                self.assertNotIn("writer", result.stdout)
        self.assertEqual(self.output.read_bytes(), b"existing")
        self.assertEqual(dangling.readlink(), Path("missing"))

    def test_failed_writer_leaves_no_partial_seed(self):
        result = self.make_seed(self.output, WRITER_MODE="fail")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("simulated partial write", result.stderr)
        self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_rejects_invalid_writer_output_before_publication(self):
        # A second, explicit zero page gives the same logical disk a different DBR encoding.
        same = bytearray(self.seed + bytes(4096))
        struct.pack_into("<Q", same, 40, 8192)  # Length of the first extent.
        for name, data in (("empty", b""), ("same identity", same), ("wrong UUID", seed_fixture(uuid.uuid4()))):
            with self.subTest(name=name):
                self.candidate.write_bytes(data)
                result = self.make_seed(self.output)
                self.assertIn("writer", result.stdout, result.stderr)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_directory_created_during_generation_stays_empty(self):
        result = self.make_seed(self.output, WRITER_MODE="directory")
        self.assertEqual(list(self.output.iterdir()), [], result.stderr)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(list(self.output.parent.iterdir()), [self.output])


if __name__ == "__main__":
    unittest.main()
