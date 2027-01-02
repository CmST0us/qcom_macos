"""Exercise the environment entry points against disposable, file-only Git origins."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


SCRIPTS = Path(__file__).resolve().parents[1]


class SourceDependenciesTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.sources = self.root / "third_party"
        self.sources.mkdir()
        self.checkout = self.sources / "example"
        self.manifest = self.sources / "pins.json"
        for name in ("00-env/dependencies.py", "00-env/doctor.sh", "00-env/fetch-deps.sh", "lib/common.sh"):
            destination = self.root / "scripts" / name
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(SCRIPTS / name, destination)

        tools = self.root / "bin"
        tools.mkdir()
        for name in ("dtc", "mformat", "mcopy", "qemu-system-aarch64", "java", "adb", "python3"):
            (tools / name).symlink_to(sys.executable)
        (tools / "xcrun").symlink_to(shutil.which("false"))
        (tools / "uname").write_text('#!/usr/bin/env bash\necho "$TEST_PLATFORM"\n')
        (tools / "uname").chmod(0o755)
        self.env = {name: value for name, value in os.environ.items() if not name.startswith("GIT_")}
        self.env.update(PATH=str(tools) + os.pathsep + os.environ["PATH"], TMPDIR=str(self.root),
                        TEST_PLATFORM="Linux", QCOM_MACOS_BACKEND="host", LLVM_CLANG=sys.executable,
                        LLD_LINK=sys.executable, TLA2TOOLS_JAR=sys.executable, QEMU_EDK2_CODE=sys.executable,
                        GIT_ALLOW_PROTOCOL="file", GIT_CONFIG_NOSYSTEM="1",
                        GIT_CONFIG_GLOBAL=str(self.root / "empty-config"))

    def git(self, directory, *args, data=None):
        return subprocess.run(["git", *args], cwd=directory, env=self.env, text=True, input=data,
                              capture_output=True, check=True).stdout.strip()

    def origin(self, name, child=None):
        directory = self.root / name
        self.git(self.root, "init", "--quiet", "--bare", "-b", "main", name)
        # Import a tiny committed tree directly into the fixture's bare object store.
        data = ("commit refs/heads/main\ncommitter Fixture <fixture@example.invalid> 1 +0000\n"
                f"data {len(name)}\n{name}\nM 100644 inline source\ndata 4\ntest\n")
        if child:
            config = f'[submodule "lib"]\n\tpath = lib\n\turl = ../{child.name}\n'
            commit = self.git(child, "rev-parse", "HEAD")
            data += f"M 100644 inline .gitmodules\ndata {len(config)}\n{config}\nM 160000 {commit} lib\n"
        self.git(directory, "fast-import", "--quiet", data=data + "\n")
        return directory

    def pin(self, origin, *, submodules=False, commit=None):
        entry = dict(name="example", path="third_party/example", url=str(origin),
                     commit=commit or self.git(origin, "rev-parse", "HEAD"), submodules=submodules)
        self.manifest.write_text(json.dumps(dict(schema=1, repositories=[entry])))

    def invoke(self, command, *, success=True):
        script = self.root / "scripts/00-env" / (command + ".sh")
        result = subprocess.run(["bash", script], cwd=self.root, env=self.env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=15)
        self.assertEqual(result.returncode, 0 if success else 1, result.stdout)
        return result.stdout

    def test_doctor_is_offline_and_checks_host_tools_only_on_darwin(self):
        origin = self.origin("upstream")
        self.pin(origin)
        self.assertIn("pin example", self.invoke("doctor", success=False))
        self.assertEqual(list(self.sources.iterdir()), [self.manifest])
        self.git(self.root, "clone", origin, self.checkout)
        index = self.checkout / ".git/index"
        os.utime(self.checkout / "source", (1, 1))
        before = index.stat().st_mtime_ns
        self.invoke("doctor")
        self.assertEqual(index.stat().st_mtime_ns, before)
        self.env["TEST_PLATFORM"] = "Darwin"
        self.assertIn("[MISS] xcode iphoneos sdk", self.invoke("doctor", success=False))
        self.env["TEST_PLATFORM"] = "Linux"
        self.pin(origin, commit="0" * 40)
        self.assertIn("HEAD", self.invoke("doctor", success=False))
        self.assertIn("HEAD", self.invoke("fetch-deps", success=False))
        self.assertEqual(self.git(self.checkout, "rev-parse", "HEAD"), self.git(origin, "rev-parse", "HEAD"))

    def test_failed_preparation_never_publishes_and_can_retry(self):
        origin = self.origin("upstream")
        self.pin(origin, submodules=True)
        self.assertIn("gitlink", self.invoke("fetch-deps", success=False))
        self.assertEqual(list(self.sources.iterdir()), [self.manifest])
        self.pin(origin)
        self.checkout.mkdir()
        caller_index = self.root / "caller-index"
        self.env["GIT_INDEX_FILE"] = str(caller_index)
        self.invoke("fetch-deps")
        self.invoke("doctor")
        self.assertFalse(caller_index.exists())

    def test_interrupted_checkout_and_local_edits_are_preserved(self):
        origin = self.origin("upstream")
        self.pin(origin)
        self.git(self.root, "clone", "--no-checkout", origin, self.checkout)
        source = self.checkout / "source"
        self.invoke("fetch-deps", success=False)
        self.assertFalse(source.exists())
        self.git(self.checkout, "read-tree", "HEAD")
        source.write_text("local edit")
        self.invoke("fetch-deps", success=False)
        self.assertEqual(source.read_text(), "local edit")

    def test_concurrent_preparation_publishes_one_complete_checkout(self):
        origin = self.origin("upstream", self.origin("child"))
        self.pin(origin, submodules=True)
        with ThreadPoolExecutor(max_workers=2) as workers:
            output = "".join(workers.map(self.invoke, ["fetch-deps", "fetch-deps"]))
        self.assertEqual(output.count("[fetch] third_party/example @"), 1, output)
        self.invoke("doctor")
        self.assertEqual(set(self.sources.iterdir()), {self.manifest, self.checkout})

    def test_populated_submodule_with_wrong_head_is_preserved(self):
        origin = self.origin("upstream", self.origin("expected"))
        self.pin(origin, submodules=True)
        self.git(self.root, "clone", origin, self.checkout)
        module = self.checkout / "lib"
        self.git(self.root, "clone", self.origin("other"), module)
        self.git(self.checkout, "config", "submodule.lib.ignore", "all")
        actual = self.git(module, "rev-parse", "HEAD")
        for command in ("doctor", "fetch-deps"):
            self.assertIn(actual, self.invoke(command, success=False))
        self.assertEqual(self.git(module, "rev-parse", "HEAD"), actual)

    def test_feed_repairs_only_the_named_gitlink_and_preserves_local_edits(self):
        origin = self.origin("upstream", self.origin("middle", self.origin("leaf")))
        self.git(self.root, "clone", origin, self.checkout)
        commit = self.git(origin, "rev-parse", "HEAD")
        check = """from dependencies import prepare_feed
from pathlib import Path
import sys
prepare_feed(Path(sys.argv[1]), sys.argv[2], [sys.argv[3]])
"""
        def invoke(name):
            return subprocess.run([sys.executable, "-B", "-c", check, self.checkout, commit, name],
                                  cwd=self.root / "scripts/00-env", env=self.env, capture_output=True, text=True)

        self.assertNotEqual(invoke("absent").returncode, 0)
        result = invoke("lib")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.checkout / "lib/lib/.git").exists())
        source = self.checkout / "lib/source"
        source.write_text("local")
        self.assertNotEqual(invoke("lib").returncode, 0)
        self.assertEqual(source.read_text(), "local")

    def test_existing_checkout_initializes_only_missing_modules_and_checks_nested_gitlinks(self):
        leaf = self.origin("leaf")
        origin = self.origin("upstream", self.origin("middle", leaf))
        self.pin(origin, submodules=True)
        self.git(self.root, "clone", origin, self.checkout)
        local = self.checkout / "untracked"
        local.write_text("keep")
        self.assertIn("lib", self.invoke("doctor", success=False))
        self.assertFalse((self.checkout / "lib/.git").exists())
        self.invoke("fetch-deps")
        self.invoke("doctor")
        self.assertEqual(local.read_text(), "keep")
        nested = self.checkout / "lib/lib"
        self.assertEqual(self.git(nested, "rev-parse", "HEAD"), self.git(leaf, "rev-parse", "HEAD"))
        self.git(self.checkout, "config", "submodule.lib.ignore", "all")
        self.git(self.checkout / "lib", "update-index", "--cacheinfo", "160000," + "1" * 40 + ",lib")
        self.invoke("doctor", success=False)
        self.invoke("fetch-deps", success=False)
        self.assertIn("1" * 40, self.git(self.checkout / "lib", "ls-files", "--stage", "lib"))


if __name__ == "__main__":
    unittest.main()
