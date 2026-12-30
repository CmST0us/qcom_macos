"""Exercise Adreno work directories without downloading or building Mesa."""
from collections import Counter
from contextlib import ExitStack, redirect_stdout
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch


def load_builder(filename):
    script = Path(__file__).resolve().parents[1] / "30-storage" / filename
    spec = importlib.util.spec_from_file_location(script.stem, script)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


metal = load_builder("build-adreno-metal.py")


def write(path, text="fixture"):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return path


class AdrenoMetalBuildTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        root = Path(stack.enter_context(tempfile.TemporaryDirectory())).resolve()
        stack.enter_context(redirect_stdout(io.StringIO()))
        stack.enter_context(patch.dict(os.environ))
        self.build = root / "build"
        self.build.mkdir()
        self.tools = root / "tools"
        self.requirements = write(self.tools / "scripts/requirements-adreno-compiler.txt", "meson==1.9.1\n")
        write(self.tools / "scripts/data/adreno-compiler-inputs.json",
              json.dumps({"mesa": {"commit": metal.MESA}, "patches": []}))
        self.recipe = write(self.tools / "scripts/build-native-metal-plugin.py")
        self.patch = write(self.tools / "patches/mesa-ir3-spill-oom.patch")
        self.plugin = SimpleNamespace(EXPECTED_MESA_COMMIT=metal.MESA, MESA_COMPILER_ARCHIVES=("libir3.a",))
        self.cache = root / "downloads"
        self.bison = write(self.cache / "bison.tar.xz")
        write(root / "drivers/Adreno740/NativeAdrenoABI.h")
        stack.enter_context(patch.multiple(metal, BUILD=self.build, TOP=root, CACHE=self.cache,
                                           DRIVERS=root / "drivers", RUNTIME=root / "runtime", run=self.run_tool,
                                           download=lambda *args: self.bison, archive=lambda *args: None,
                                           unpack=lambda tar, src: write(src / "meson.build"),
                                           apply=lambda *args: None))
        if not hasattr(hashlib, "file_digest"):
            stack.enter_context(patch.object(metal, "digest", lambda p: hashlib.sha256(p.read_bytes()).hexdigest()))
        stack.enter_context(patch.object(subprocess, "check_output", self.tool_output))
        self.calls = Counter()
        self.sdk = "sdk"
        self.interrupt = None

    def tool_output(self, args, **kwargs):
        name = Path(args[0]).name
        if name == "python":
            return (self.build / "venv/installed").read_text()
        if name == "meson":
            return self.requirements.read_text().split("==")[1]
        return self.sdk if args[-1] == "--show-sdk-path" else "version"

    def run_tool(self, command, *args, **kwargs):
        name = args[1] if args[0] == "-m" else Path(command).name
        self.calls[name] += 1
        venv = self.build / "venv"
        if name == "venv":
            write(venv / "pyvenv.cfg")
            python = venv / "bin/python"
            python.parent.mkdir()
            python.symlink_to(os.path.relpath(sys.executable, python.parent))
            for alias in ("python3", f"python3.{sys.version_info.minor}"):
                (venv / "bin" / alias).symlink_to("python")
        elif name == "pip":
            write(venv / "bin/meson", f"#!{venv}/bin/python").chmod(0o755)
            write(venv / "installed", self.requirements.read_text())
        elif args == ("install",):
            write(self.build / "host/bin/bison").chmod(0o755)
            write(self.build / "host/share/bison/skeletons/yacc.c")
        elif name == "meson":
            self.assertEqual(command, venv / "bin/meson")
            out, src = args[1:3]
            for file in ("build.ninja", "meson-private/build.dat", "meson-private/coredata.dat",
                         "meson-private/cmd_line.txt"):
                write(out / file)
            write(out / "meson-info/meson-info.json", json.dumps({
                "error": False, "directories": {"source": str(src), "build": str(out)}}))
        elif name == "ninja":
            write(args[1] / "libir3.a")
        if name == self.interrupt:
            raise InterruptedError(name)

    def compile(self):
        identity = metal.compiler_tools(self.tools)
        return metal.build_mesa(self.tools, self.tools, self.plugin, identity)[1]

    def test_only_valid_inputs_and_outputs_reuse_a_setup(self):
        out = self.compile()
        self.compile()
        self.assertEqual((self.calls["meson"], self.calls["ninja"]), (1, 2))
        for path in (out / "build.ninja", out / "meson-private/coredata.dat",
                     out / "meson-info/meson-info.json", out / "libir3.a",
                     self.patch, self.recipe, self.requirements):
            with self.subTest(path=path.name):
                previous = self.calls["meson"]
                path.write_text("meson==1.9.2\n" if path == self.requirements else "changed")
                self.compile()
                self.assertEqual(self.calls["meson"], previous + 1)
        previous = self.calls["meson"]
        self.sdk = "other-sdk"
        self.compile()
        self.assertEqual(self.calls["meson"], previous + 1)
        self.assertEqual(self.calls["pip"], 2)

    def test_interrupted_init_and_damaged_tools_recover_from_empty_directories(self):
        for name in ("pip", "meson", "ninja"):
            self.interrupt = name
            with self.assertRaises(InterruptedError):
                self.compile()
        self.interrupt = None
        self.compile()
        self.assertEqual((self.calls["pip"], self.calls["meson"]), (2, 3))
        (self.build / "host/bin/bison").unlink()
        (self.build / "venv/bin/python3").unlink()
        self.compile()
        write(self.build / "venv/installed", "meson==0\n")
        self.compile()
        self.assertEqual((self.calls["configure"], self.calls["pip"]), (2, 4))

    def test_migration_and_redirected_directories_leave_external_files_intact(self):
        self.compile()
        moved = self.build.with_name("moved build")
        self.build.rename(moved)
        self.build = metal.BUILD = moved
        out = self.compile()
        self.assertEqual((self.calls["configure"], self.calls["pip"], self.calls["meson"]), (2, 2, 2))
        outside = self.cache / "source"
        outside.mkdir()
        for directory in (self.build / "venv", out.parent):
            target = directory.rename(outside / directory.name)
            directory.symlink_to(os.path.relpath(target, directory.parent))
        (self.build / "stage").symlink_to("missing")
        metal.work_directory("stage", fresh=True)
        self.compile()
        self.assertEqual((self.calls["pip"], self.calls["meson"]), (3, 3))
        self.assertTrue((outside / "venv/bin/meson").is_file())
        self.assertTrue((outside / "mesa-compiler/build/build.ninja").is_file())
        self.assertEqual(self.bison.read_text(), "fixture")

    def test_discard_is_limited_to_the_private_work_directory(self):
        data = write(self.build / "stage/downloads/archive")
        with patch.object(metal, "CACHE", data.parent), self.assertRaises(SystemExit):
            metal.work_directory("stage", fresh=True)
        with self.assertRaises(ValueError):
            metal.work_directory("../downloads", fresh=True)
        self.assertEqual((data.read_text(), self.bison.read_text()), ("fixture", "fixture"))

    def test_publish_replaces_a_dangling_link_and_can_roll_it_back(self):
        dest = self.build / metal.BUNDLE
        dest.symlink_to("previous-checkout")
        candidate = self.build / "candidate"
        write(candidate / metal.BUNDLE / "binary")
        with self.assertRaises(FileNotFoundError):
            metal.publish(candidate)
        self.assertEqual(os.readlink(dest), "previous-checkout")
        write(candidate / "bundle-receipt.json", "{}")
        metal.publish(candidate)
        self.assertFalse(dest.is_symlink())
        self.assertTrue((dest / "binary").is_file())


class TurnipToolTests(unittest.TestCase):
    def test_moved_launchers_are_outside_the_compile_stage(self):
        driver = load_builder("build-turnip-driver.py")
        with ExitStack() as stack:
            stack.enter_context(redirect_stdout(io.StringIO()))
            stack.enter_context(patch.dict(os.environ))
            driver.WORK = Path(stack.enter_context(tempfile.TemporaryDirectory())).resolve()
            write(driver.WORK / "venv/bin/python3")
            stale = write(driver.WORK / "venv/bin/meson", "#!old-interpreter")
            stage = driver.WORK / "compile"
            stage.mkdir()
            stack.enter_context(patch.object(driver, "fetch"))
            stack.enter_context(patch.object(driver, "cross_file"))
            run = stack.enter_context(patch.object(subprocess, "run"))
            logged = stack.enter_context(patch.object(driver, "logged"))
            driver.prepare_tools(stage, {"version": "fixture", "url": "", "sha256": ""})
            driver.build(stage, [], "fixture")
            run.assert_any_call([sys.executable, "-m", "venv", stage / "venv"], check=True)
            self.assertIn(f"--prefix={stage / 'host'}", logged.call_args_list[0].args)
            setup = next(call.args for call in logged.call_args_list if call.args[0] == "configure.log")
            self.assertEqual(setup[1:3], (stage / "venv/bin/meson", "setup"))
            self.assertEqual(stale.read_text(), "#!old-interpreter")


if __name__ == "__main__":
    unittest.main()
