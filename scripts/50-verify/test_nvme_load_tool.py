"""Exercise the actual file workload in an isolated macOS home directory."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(sys.platform == "darwin" and os.getuid() != 0, "requires unprivileged Darwin file APIs")
class NvmeLoadToolTests(unittest.TestCase):
    def test_last_partial_round_survives_a_new_process_and_corruption_is_detected(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp).resolve()
            home = work / "account"
            home.mkdir(mode=0o700)
            # Redirect only this test binary's account lookup. Use real APFS
            # file operations, including F_FULLFSYNC and exclusive rename.
            account = work / "account.c"
            account.write_text("""
#include <pwd.h>
#include <stdlib.h>
struct passwd *test_account(uid_t uid) {
    static struct passwd entry;
    entry.pw_uid = uid;
    entry.pw_dir = getenv("TEST_ACCOUNT_DIR");
    return &entry;
}
""")
            exe = work / "QcomMacosIO"
            subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-Dgetpwuid=test_account", ROOT / "board/runtime/qcom_macos_nvme_load.c",
                            account, "-o", exe], check=True, cwd=work, timeout=30)

            def invoke(*args, ok=True):
                result = subprocess.run([exe, *args], cwd=work, capture_output=True, text=True,
                                        env=dict(os.environ, TEST_ACCOUNT_DIR=str(home)), timeout=20)
                self.assertEqual(result.returncode == 0, ok, result.stdout + result.stderr)
                return result.stdout

            invoke("run", "0", "0", ok=False)
            self.assertEqual(list(home.iterdir()), [])
            output = invoke("run", "17", "0")
            match = re.search(r"PASS run id=([a-f0-9]{6}) total=17 MiB sample=1 MiB", output)
            self.assertIsNotNone(match, output)
            run_id = match[1]
            folder = home / ("q8bio" + run_id)
            self.assertIn("PASS check", invoke("check", run_id))
            sample = folder / "sample"
            with sample.open("r+b") as stream:
                value = stream.read(1)[0]
                stream.seek(0)
                stream.write(bytes([value ^ 1]))
            invoke("check", run_id, ok=False)
            extra = folder / "unrelated"
            extra.symlink_to(sample)
            invoke("clean", run_id, ok=False)
            self.assertTrue(sample.exists() and extra.is_symlink())
            extra.unlink()
            self.assertIn("PASS clean", invoke("clean", run_id))
            self.assertEqual(list(home.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
