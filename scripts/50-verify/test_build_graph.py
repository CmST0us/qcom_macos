"""Exercise graph semantics without invoking compilers, containers or hardware."""
from contextlib import redirect_stdout
from dataclasses import replace
import hashlib
import io
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
import zipfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from build_cli import dispatch  # noqa: E402
from build_graph import Digests, Engine, Task, ordered_tasks  # noqa: E402
from build_plan import Plan, RESIDENT  # noqa: E402
from build_runner import Runner  # noqa: E402


class Fixture(Runner):
    def __init__(self):
        self.calls = []
        self.hook = None

    def toolchain(self, task, digests):
        return task.backend

    def run(self, task, staging=None):
        self.calls.append(task.name)
        if self.hook:
            self.hook(task)
        for file in task.outputs:
            target = staging / file.name if staging else file
            target.write_text(task.command[0])


class GraphTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="build graph ")
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name).resolve()
        self.source = self.work / "input"
        self.source.write_text("one")
        self.cache = self.work / "receipts"
        self.first = Task("compile", ("obj",), inputs=(self.source,), outputs=(self.work / "object",))
        self.last = Task("link", ("bin",), dependencies=("compile",), outputs=(self.work / "bin",))
        self.runner = Fixture()

    def run_tasks(self, *tasks, explain=False):
        self.runner.calls.clear()
        with redirect_stdout(io.StringIO()):
            return Engine(self.cache, self.runner).process(tasks or (self.first, self.last), explain=explain)

    def test_native_publish_retires_only_the_known_v2_marker(self):
        directory = self.work / "release"
        directory.mkdir()
        marker = directory / "init-data-v2.bin"
        unrelated = directory / "other"
        unrelated.write_bytes(b"keep")
        task = Task("edl-bundle", ("build", "--data-image", "macos-data.simg"),
                    outputs=(directory / "manifest",), publish=(directory, "--out-dir", ("manifest",)))
        marker.write_bytes(b"unknown")
        with self.assertRaisesRegex(ValueError, "retired Data marker"):
            self.run_tasks(task)
        self.assertEqual(marker.read_bytes(), b"unknown")
        marker.write_bytes(b"Q8BINIT2".ljust(4096, b"\0"))
        with self.assertRaisesRegex(RuntimeError, "abort"), self.runner.destination(task):
            raise RuntimeError("abort")
        self.assertTrue(marker.exists())
        self.run_tasks(task)
        self.assertFalse(marker.exists())
        self.assertEqual(unrelated.read_bytes(), b"keep")

    def test_reuse_follows_content_not_dates(self):
        self.run_tasks()
        self.assertEqual(self.runner.calls, ["compile", "link"])
        stamp = self.source.stat().st_mtime_ns
        self.source.write_text("two")
        os.utime(self.source, ns=(stamp, stamp))
        reasons = self.run_tasks(explain=True)
        self.assertIn("inputs: " + str(self.source), reasons["compile"])
        self.assertIn("recheck after compile", reasons["link"])
        self.run_tasks()
        self.assertEqual(self.runner.calls, ["compile"])
        self.run_tasks()
        self.assertFalse(self.runner.calls)
        self.run_tasks(replace(self.first, command=("new",)), self.last)
        self.assertEqual(self.runner.calls, ["compile", "link"])

    def test_boot_log_consumers_track_recovery_transactions(self):
        recipes = Plan({"recovery-reset"}, {}).recipes
        header = Path("board/package/QcomMacosRecoveryTransaction.h")
        for name in ("build-uefi", "fastboot-test-efi", "nvme-installer", "usb-fastboot", "ram-fastboot",
                     "slot-manager", "recovery", "recovery-lab", "recovery-reset"):
            with self.subTest(name=name):
                self.assertIn(header, recipes[name].inputs)

    def test_recovery_writer_repackages_changed_scripts_and_reuses_the_zip(self):
        plan = Plan({"recovery-writer"}, {"QCOM_MACOS_OUT_DIR": str(self.work), "QCOM_MACOS_PYTHON": sys.executable})
        writer, = plan.tasks
        copies = {path: self.work / path.name for path in writer.inputs}
        for path, copy in copies.items():
            copy.write_bytes((ROOT / path).read_bytes())
        command = tuple(str(copies.get(Path(arg), arg)) for arg in writer.command)
        task = replace(writer, command=command, inputs=tuple(copies.values()))
        engine = Engine(self.cache, Runner(plan))
        directory = task.outputs[0].parent
        directory.mkdir(parents=True)
        unrelated = directory / "user.zip"
        unrelated.write_bytes(b"user data")
        with redirect_stdout(io.StringIO()):
            engine.process([task])
            self.assertEqual(unrelated.read_bytes(), b"user data")
            for name in ("recovery_usb.py", "release_names.py", "write-recovery-usb.py"):
                self.assertEqual(engine.process([task])[task.name], [])
                source = self.work / name
                source.write_bytes(source.read_bytes() + b"\n# updated\n")
                self.assertEqual(engine.process([task])[task.name], [f"inputs: {source}"])
                with zipfile.ZipFile(task.outputs[0]) as archive:
                    self.assertEqual(archive.read(name), source.read_bytes())

    def test_release_outputs_are_distinct_by_purpose(self):
        tasks = Plan({"os-release"}, {}).recipes
        expected = {
            "storage-installer": "QcomMacos-Installer.efi",
            "recovery-reset": "QcomMacos-RadxaQ8B-ResetData.efi",
            "recovery": "QcomMacos-Recovery.efi",
            "recovery-writer": "QcomMacos-RecoveryUsbWriter.zip",
            "recovery-media": "QcomMacos-RadxaQ8B-RecoveryInstall.img",
            "recovery-rescue": "QcomMacos-RadxaQ8B-RecoveryRepair.img",
            "recovery-minimal": "QcomMacos-RecoveryNetwork.img",
            "os-package": "QcomMacos-Installer.pyz",
        }
        for task, filename in expected.items():
            with self.subTest(task=task):
                self.assertIn(filename, [path.name for path in tasks[task].outputs])

    def test_boot_packages_read_only_the_esp_and_signed_policies(self):
        for name in ("boot-update", "boot-slots"):
            with self.subTest(name=name):
                options = {"QCOM_MACOS_BOOT_VERSION": "9"}
                plan = Plan({name}, options)
                self.assertIn("esp-image", plan.recipes[name].dependencies)
                self.assertNotIn("userdata", [task.name for task in plan.tasks])
                plan = Plan({name}, dict(options, QCOM_MACOS_INPUT_RELEASE="saved"))
                task = plan.recipes[name]
                self.assertEqual(task.dependencies, ("slot-manager",) if name == "boot-slots" else ())
                self.assertEqual("--manager" in task.command, name == "boot-slots")
                self.assertEqual(task.command[task.command.index("--release") + 1], "9")
                for path in ("saved/esp.img", "saved/esp.json", "scripts/30-storage/build-boot-update.py",
                             "scripts/lib/boot_slot_media.py", "scripts/lib/recovery_fat.py",
                             "scripts/lib/extract_raw_windows.py", "scripts/50-verify/verify-resident-release.py"):
                    self.assertIn(Path(path), task.inputs)
                self.assertNotIn("userdata-root.img", {path.name for path in task.inputs})
                self.assertIn(Path("scripts/lib/recovery_usb.py"), task.inputs)
                tools = {"mcopy", "mdir"}
                if name == "boot-slots":
                    tools.update(("mformat", "mmd", "mshowfat", "mattrib"))
                self.assertCountEqual(task.tools, tools)

    def test_recovery_usb_change_rechecks_all_slot_consumers(self):
        consumers = ("boot-update", "boot-slots", "recovery-media", "recovery-rescue", "recovery-writer",
                     "recovery-reset", "recovery-minimal", "recovery-runtime")
        goals = set(consumers)
        plan = Plan(goals, {"QCOM_MACOS_BOOT_VERSION": "7"})
        usb = Path("scripts/lib/recovery_usb.py")
        copy = self.work / usb.name
        copy.write_bytes((ROOT / usb).read_bytes())
        # Isolate the shared input, so a rebuilt ZIP or manager cannot mask a missing edge.
        tasks = [replace(task, inputs=(copy,) if usb in task.inputs else (), dependencies=(),
                         outputs=(self.work / task.name,), publish=()) for task in plan.tasks if task.name in goals]
        self.run_tasks(*tasks)
        self.run_tasks(*tasks)
        self.assertFalse(self.runner.calls)
        copy.write_bytes(copy.read_bytes() + b"\n# updated\n")
        self.run_tasks(*tasks)
        self.assertCountEqual(self.runner.calls, consumers)

    def test_recovery_tracks_the_programs_used_by_each_mode(self):
        goals = {"recovery-media", "recovery-rescue", "recovery-minimal", "recovery-reset"}
        plan = Plan(goals, {"QCOM_MACOS_BOOT_VERSION": "7"})
        self.assertNotIn("recovery-writer", [task.name for task in plan.tasks])
        usb = Path("scripts/lib/recovery_usb.py")
        for name in ("recovery-media", "recovery-rescue"):
            task = plan.recipes[name]
            self.assertIn(usb, task.inputs)
            self.assertIn(Path("scripts/lib/boot_slot_media.py"), task.inputs)
            self.assertIn(Path("scripts/30-storage/build-recovery-kit.py"), task.inputs)
            self.assertIn("slot-manager", task.dependencies)
            self.assertEqual(task.command[task.command.index("--boot-version") + 1], "7")
            self.assertCountEqual(task.tools, ("mcopy", "mdir", "mformat", "mmd", "mshowfat", "mattrib"))
            plain = Plan({name}, {})
            self.assertNotIn("recovery-writer", [item.name for item in plain.tasks])
            self.assertNotIn("recovery-writer", plain.recipes[name].dependencies)
            self.assertNotIn("slot-manager", plain.recipes[name].dependencies)
            self.assertNotIn(Path("scripts/lib/boot_slot_media.py"), plain.recipes[name].inputs)
            self.assertCountEqual(plain.recipes[name].tools, ("mcopy", "mdir"))
        self.assertIn("recovery-runtime", plan.recipes["recovery-media"].dependencies)
        self.assertNotIn("recovery-runtime", plan.recipes["recovery-rescue"].dependencies)
        reset = plan.recipes["recovery-reset"]
        self.assertCountEqual(reset.dependencies, ("recovery-runtime", "recovery-media"))
        default = Plan({"recovery-reset"}, {}).recipes["recovery-reset"]
        self.assertCountEqual(default.dependencies, ("recovery-runtime", "userdata"))
        self.assertNotIn("--source", default.command)
        for path in ("scripts/10-firmware/embed-recovery.py", "scripts/30-storage/build-recovery-media.py",
                     "scripts/lib/mk_edl_bundle.py", "scripts/lib/recovery_content.py"):
            self.assertIn(Path(path), reset.inputs)
        runtime = plan.recipes["recovery-runtime"]
        self.assertIn(Path(runtime.command[0]), plan.recipes["recovery-kernel"].outputs)
        for path in ("scripts/30-storage/build-graphics-runtime.py", "scripts/lib/display_log_decoder.py",
                     "third_party/UniXNU/scripts", "third_party/UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py",
                     "third_party/UniXNU/profiles/arch/arm64e/profile.toml", "board/dts"):
            self.assertIn(Path(path), runtime.inputs)
        for name in ("recovery-minimal", "recovery-runtime", "recovery-reset"):
            self.assertIn(usb, plan.recipes[name].inputs)

    def test_universal_recovery_uses_one_existing_esp_for_both_targets(self):
        options = {"QCOM_MACOS_INPUT_RELEASE": "saved", "QCOM_MACOS_STORAGE": "both"}
        goals = {"recovery-media", "recovery-rescue"}
        plan = Plan(goals, options)
        for goal in goals:
            task = plan.recipes[goal]
            self.assertIn("--require-ufs", task.command)
            self.assertEqual(task.command[task.command.index("--esp") + 1], "saved/esp.img")
            self.assertNotIn("esp-image", task.dependencies)
        with self.assertRaisesRegex(ValueError, "single existing release"):
            Plan(goals | {"verify-release"}, options)
        with self.assertRaisesRegex(ValueError, "single-slot"):
            Plan(goals, {**options, "QCOM_MACOS_BOOT_VERSION": "1"})

    def test_recovery_preflight_uses_the_selected_data_and_system_producers(self):
        data = "build/images/macos-data.simg"
        plan = Plan({"recovery-media", "apfs-data", "nvme-commissioning-esp"}, {"QCOM_MACOS_RECOVERY_DATA": data})
        install = plan.recipes["recovery-media"]
        self.assertIn("apfs-data", install.dependencies)
        self.assertNotIn(Path(data), install.inputs)
        self.assertNotIn("recovery-runtime", install.dependencies)
        self.assertIn("esp-image", plan.recipes["nvme-commissioning-esp"].dependencies)
        options = {"QCOM_MACOS_INPUT_RELEASE": "saved"}
        for goals in ({"recovery-rescue"}, {"recovery-rescue", "recovery-reset"}):
            task = Plan(goals, options).recipes["recovery-rescue"]
            system = Path(task.command[task.command.index("--system") + 1])
            self.assertEqual("userdata" in task.dependencies, "recovery-reset" in goals)
            self.assertEqual(system in task.inputs, "recovery-reset" not in goals)

    def test_recovery_source_replaces_only_the_disk_raw_dependency(self):
        for name, source in (("recovery-rescue", "saved/SYSTEM.IDX"), ("recovery-media", "segments"),
                             ("recovery-media", "external.img")):
            with self.subTest(name=name, source=source):
                options = {"QCOM_MACOS_INPUT_RELEASE": "saved", "QCOM_MACOS_RECOVERY_SOURCE": source}
                plan = Plan({name}, options)
                task = plan.recipes[name]
                self.assertTrue({"esp-image", "userdata"}.isdisjoint(t.name for t in plan.tasks))
                self.assertNotIn("--system", task.command)
                self.assertEqual(task.command[task.command.index("--source") + 1], source)
                self.assertNotIn("userdata-root.img", {p.name for p in task.inputs})
                for path in ("saved/esp.img", "saved/esp.json", source, "board/scripts/policies",
                             "scripts/40-deploy/install-nvme.py", "scripts/50-verify/verify-resident-release.py"):
                    self.assertIn(Path(path), task.inputs)

        with self.assertRaisesRegex(ValueError, "recovery-rescue"):
            Plan({"recovery-media"}, {"QCOM_MACOS_RECOVERY_SOURCE": "saved/SYSTEM.IDX"})

    def test_reset_accepts_the_pinned_index_without_a_system_image(self):
        index = self.work / "SYSTEM.IDX"
        payload = bytes(67168)
        index.write_bytes(payload)
        with patch("recovery_media.SYSTEM_INDEX_SHA256", hashlib.sha256(payload).hexdigest()), \
                patch("recovery_media.SystemReader") as reader:
            embed = runpy.run_path(str(ROOT / "scripts/10-firmware/embed-recovery.py"))
            self.assertEqual(embed["system_index"](index, {}), payload)
            for invalid in (payload[:-1], payload + b"x", b"x" + payload[1:]):
                index.write_bytes(invalid)
                with self.assertRaises(ValueError):
                    embed["system_index"](index, {})
            reader.assert_not_called()

    def test_reset_tracks_the_explicit_source_and_reuses_a_directory_index(self):
        index = self.work / "SYSTEM.IDX"
        with patch("build_cli.run_graph") as graph:
            dispatch(["build", "recovery-reset", "--recovery-source", str(index), "--backend", "host"], {})
        plan = Plan(*graph.call_args.args)
        reset = plan.recipes["recovery-reset"]
        self.assertEqual(reset.dependencies, ("recovery-runtime",))
        self.assertEqual(reset.command[-2:], ("--source", str(index)))
        self.assertIn(index, reset.inputs)
        self.assertNotIn("userdata", {task.name for task in plan.tasks})
        self.assertNotIn("userdata-root.img", {p.name for task in plan.tasks for p in task.inputs})
        options = {"QCOM_MACOS_RECOVERY_SOURCE": str(self.work)}
        segments = Plan({"recovery-reset"}, options).recipes["recovery-reset"]
        self.assertIn(self.work, segments.inputs)
        index.write_bytes(bytes(67168))
        self.assertEqual(Plan({"recovery-reset"}, options).recipes["recovery-reset"], reset)

    def test_install_exports_the_index_for_selected_repair_targets(self):
        options = {"QCOM_MACOS_OUT_DIR": str(self.work), "QCOM_MACOS_BACKEND": "docker",
                   "QCOM_MACOS_RECOVERY_SOURCE": "external.img"}
        plan = Plan({"recovery-media", "recovery-rescue", "recovery-reset"}, options)
        install = plan.recipes["recovery-media"]
        index = self.work / "recovery/install/SYSTEM.IDX"
        self.assertIn(index, install.outputs)
        self.assertIn(Path("external.img"), install.inputs)
        for name in ("recovery-rescue", "recovery-reset"):
            task = plan.recipes[name]
            self.assertIn("recovery-media", task.dependencies)
            self.assertLess(plan.tasks.index(install), plan.tasks.index(task))
            self.assertEqual(task.command[-2:], ("--source", str(index)))
            self.assertTrue({index, Path("external.img")}.isdisjoint(task.inputs))
            standalone = Plan({name}, options).recipes[name]
            self.assertNotIn("recovery-media", standalone.dependencies)
            self.assertIn(Path("external.img"), standalone.inputs)
        command, _ = Runner(plan).command(plan.recipes["recovery-reset"], preview=True)
        self.assertEqual(command[-2:], ["--source", "/workspace/out/recovery/install/SYSTEM.IDX"])

    def test_recovery_source_keeps_raw_inputs_only_for_the_wired_kit(self):
        options = {"QCOM_MACOS_INPUT_RELEASE": "saved", "QCOM_MACOS_RECOVERY_SOURCE": "external.img",
                   "QCOM_MACOS_RECOVERY_DATA": "blank.simg", "QCOM_MACOS_RECOVERY_DISK": "512:1000215216"}
        wired = Plan({"recovery-media", "recovery-kit"}, options).recipes["recovery-kit"]
        self.assertIn("userdata-root.img", {p.name for p in wired.inputs})
        plan = Plan({"recovery-media", "recovery-kit", "recovery-reset"}, options)
        self.assertNotIn("userdata", {task.name for task in plan.tasks})
        wired = plan.recipes["recovery-kit"]
        self.assertIn("userdata-root.img", {p.name for p in wired.inputs})
        self.assertIn("--system", wired.command)
        self.assertNotIn("--source", wired.command)

    def test_installer_publishes_only_the_app_and_receipts(self):
        options = {"OS_INSTALL_DIR": str(self.work)}
        package = Plan({"os-package"}, options).recipes["os-package"]
        self.assertEqual({path.name for path in package.outputs},
                         {"QcomMacos-Installer.pyz", "release.json", "SHA256SUMS"})
        self.assertTrue({"installer_ipsw.py", "installer_system.py", "installer_tools.py",
                         "installer_tool_sources.py"} <= {path.name for path in package.inputs})
        self.assertIn("installer-tools", package.dependencies)
        cable = Plan({"cable-release"}, options).recipes["installer-tools"]
        self.assertIn("--cable", cable.command)
        self.assertTrue(any("ipsw_" in path.name for path in cable.outputs))
        self.assertTrue(any("android-tools-static-" in path.name for path in cable.outputs))
        source = self.work / "external.img"
        options["QCOM_MACOS_RECOVERY_SOURCE"] = str(source)
        for name in ("recovery-media", "recovery-rescue"):
            plan = Plan({name, "os-package"}, options)
            task = plan.recipes[name]
            self.assertNotIn("os-package", task.dependencies)
            self.assertNotIn("userdata", task.dependencies)
            self.assertNotIn("--system", task.command)
            self.assertIn(source, task.inputs)
            self.assertEqual(task.command[task.command.index("--source") + 1], str(source))

        # The portable installer creates USB media on demand. Its own reset
        # utility must still come from the original System producer.
        for producer in ("ufs-release", "nvme-release", "os-release"):
            plan = Plan({producer}, options)
            self.assertIn(source, plan.recipes["recovery-media"].inputs)
            self.assertIn("userdata", plan.recipes["recovery-reset"].dependencies)
            self.assertIn("recovery-reset", plan.recipes["os-package"].dependencies)
            self.assertNotIn("recovery-rescue", plan.recipes["os-package"].dependencies)
            self.assertIn("recovery", plan.recipes["os-package"].dependencies)
            self.assertEqual(plan.tasks[-1].name, "os-package")
        reset = Plan({"os-package", "recovery-reset"}, options).recipes["recovery-reset"]
        self.assertIn("userdata", reset.dependencies)

        external = Plan({"recovery-rescue"}, options).recipes["recovery-rescue"]
        self.assertNotIn("os-package", external.dependencies)
        self.assertNotIn("userdata", external.dependencies)
        self.assertNotIn("--system", external.command)
        self.assertIn(source, external.inputs)
        other = dict(options, OS_INSTALL_DIR=str(self.work / "other"))
        other_plan = Plan({"recovery-rescue", "os-package"}, other)
        self.assertNotIn("os-package", other_plan.recipes["recovery-rescue"].dependencies)
        task = replace(external, dependencies=(), inputs=(source,), outputs=(self.work / "image",))
        source.write_bytes(b"one")
        self.run_tasks(task)
        self.run_tasks(task)
        self.assertFalse(self.runner.calls)
        source.write_bytes(b"two")
        self.run_tasks(task)
        self.assertEqual(self.runner.calls, ["recovery-rescue"])

    def test_resident_h4_is_required_only_by_radio_runtime(self):
        recipes = Plan({"radio-runtime", "video-runtime"}, {"QCOM_MACOS_DL_DIR": str(self.work)}).recipes
        for name in ("radio-runtime", "video-runtime"):
            self.assertIn(Path("board/scripts/qcom_macos_ax210_fw.py"), recipes[name].inputs)
            self.assertIn(Path("third_party/WTLWireless"), recipes[name].inputs)
            self.assertIn(Path("third_party/pins.json"), recipes[name].inputs)
        resident = Path("build/adreno/native-runtime/resident-radio-h4")
        radio = recipes["radio-runtime"]
        outputs = [path for path in radio.outputs if path.parent == resident]
        self.assertCountEqual([path.name for path in outputs],
                              ["kernel.macho.gpuaddon", "kernel.macho.trustcache", "original.trustcache"])
        self.assertNotIn(resident, {path.parent for path in recipes["video-runtime"].outputs})

        task = replace(radio, dependencies=(), inputs=(), outputs=tuple(self.work / path.name for path in outputs))
        self.run_tasks(task)
        self.run_tasks(task)
        self.assertFalse(self.runner.calls)
        for path in task.outputs:
            with self.subTest(missing=path.name):
                path.unlink()
                self.run_tasks(task)
                self.assertEqual(self.runner.calls, ["radio-runtime"])

    def test_optional_ax210_pairs_invalidate_their_consumers(self):
        firmware = self.work / "q8b-ax210"
        env = {"QCOM_MACOS_CONFIG": RESIDENT, "QCOM_MACOS_DL_DIR": str(self.work)}
        blobs = runpy.run_path(str(ROOT / "board/scripts/qcom_macos_ax210_fw.py"))["AX210_BLOBS"]
        wifi = [firmware / blobs[key][0] for key in ("ucode", "pnvm")]
        bluetooth = [firmware / blobs[key][0] for key in ("bt_sfi", "bt_ddc")]
        kernels = ["radio-kernel", "video-kernel", "commissioning-kernel"]
        runtimes = ["radio-runtime", "video-runtime"]

        def rebuild():
            recipes = Plan({"commissioning-kernel", "radio-runtime", "video-runtime"}, env).recipes
            tasks = []
            for name in kernels + runtimes:
                recipe = recipes[name]
                inputs = tuple(path for path in recipe.inputs if (ROOT / path).parent == firmware)
                tasks.append(replace(recipe, dependencies=(), inputs=inputs, outputs=(self.work / name,)))
            self.run_tasks(*tasks)
            return self.runner.calls

        self.assertEqual(rebuild(), kernels + runtimes)
        self.assertEqual(rebuild(), [])
        firmware.mkdir()
        wifi[0].write_bytes(b"wifi")
        bluetooth[0].write_bytes(b"bluetooth")
        self.assertEqual(rebuild(), [])
        wifi[1].write_bytes(b"pnvm")
        self.assertEqual(rebuild(), kernels)
        bluetooth[1].write_bytes(b"ddc")
        self.assertEqual(rebuild(), runtimes)
        env.update(QCOM_MACOS_DL_DIR=str(self.work / "other"), QCOM_MACOS_AX210_FIRMWARE=str(firmware))
        self.assertEqual(rebuild(), [])
        wifi[0].write_bytes(b"edit")
        self.assertEqual(rebuild(), kernels)
        bluetooth[1].write_bytes(b"new")
        self.assertEqual(rebuild(), runtimes)
        wifi[1].unlink()
        bluetooth[0].unlink()
        self.assertEqual(rebuild(), kernels + runtimes)
        self.assertEqual(rebuild(), [])

    def test_why_does_not_create_cache_and_detects_broken_receipts(self):
        self.run_tasks(explain=True)
        self.assertFalse(self.cache.exists())
        self.assertFalse(self.runner.calls)
        self.run_tasks()
        path = next(self.cache.glob("link-*.json"))
        for contents in ("{", "null", '{"schema":1,"inputs":[],"outputs":[]}', '{"digest":"bad"}'):
            path.write_text(contents)
            self.run_tasks()
            self.assertEqual(self.runner.calls, ["link"])
        self.last.outputs[0].unlink()
        self.run_tasks()
        self.assertEqual(self.runner.calls, ["link"])

    def test_same_size_corruption_and_changed_toolchain(self):
        self.run_tasks()
        binary = self.last.outputs[0]
        stamp = binary.stat().st_mtime_ns
        binary.write_text("bad")
        os.utime(binary, ns=(stamp, stamp))
        self.run_tasks()
        self.assertEqual(self.runner.calls, ["link"])
        self.assertEqual(binary.read_text(), "bin")
        self.run_tasks(replace(self.first, backend="docker"), self.last)
        self.assertEqual(self.runner.calls, ["compile"])

    def test_tree_follows_symlink_content_permissions_and_target(self):
        folder = self.work / "inputs"
        folder.mkdir()
        link = folder / "source"
        link.symlink_to("../input")
        snapshots = Digests()
        values = [snapshots.tree(folder)]
        self.source.write_text("new")
        values.append(snapshots.tree(folder))
        self.source.chmod(0o700)
        values.append(snapshots.tree(folder))
        link.unlink()
        link.symlink_to(".././input")
        values.append(snapshots.tree(folder))
        self.assertEqual(len(set(values)), len(values))
        link.unlink()
        link.symlink_to(".")
        with self.assertRaisesRegex(ValueError, "loop"):
            snapshots.tree(folder)

    def test_failure_and_mid_build_edit_keep_previous_release(self):
        out = self.work / "out"
        task = Task("package", ("old",), inputs=(self.source,), outputs=(out / "receipt",),
                    publish=(out, "--out", ("receipt",)))
        self.run_tasks(task)
        next_task = replace(task, command=("new",))
        self.runner.hook = lambda _: self.source.write_text("edited")
        with self.assertRaisesRegex(ValueError, "Inputs changed"):
            self.run_tasks(next_task)
        self.assertEqual((out / "receipt").read_text(), "old")

        def interrupt(_):
            raise KeyboardInterrupt

        self.runner.hook = interrupt
        with self.assertRaises(KeyboardInterrupt):
            self.run_tasks(next_task)
        self.assertEqual((out / "receipt").read_text(), "old")
        self.assertFalse(list(self.work.glob(".publish-*")))
        self.runner.hook = None
        self.run_tasks(next_task)
        self.assertEqual((out / "receipt").read_text(), "new")

    def test_upstream_change_during_downstream_build_is_rejected(self):
        def change(task):
            if task == self.last:
                self.first.outputs[0].write_text("replacement")
        self.runner.hook = change
        with self.assertRaisesRegex(ValueError, "Dependency compile changed"):
            self.run_tasks()
        self.assertFalse(list(self.cache.glob("link-*")))

    def test_first_release_relative_link_is_checked_at_the_final_depth(self):
        directory = self.work / "out" / "board"
        link = directory / "userdata-root.img"
        task = Task("edl-bundle", ("unused",), inputs=(self.source,), outputs=(link,),
                    publish=(directory, "--out-dir", (link.name,)))

        def stage(task, staging):
            (staging / link.name).symlink_to(os.path.relpath(self.source, directory))

        self.runner.run = stage
        self.run_tasks(task)
        self.assertTrue(link.samefile(self.source))
        self.assertEqual(self.run_tasks(task, explain=True), {"edl-bundle": []})

    def test_invalid_graph_and_shared_prerequisites(self):
        tasks = {"compile": self.first, "link": self.last}
        self.assertEqual(ordered_tasks(tasks, ["link", "compile", "link"]), [self.first, self.last])
        for deps, message in ((("compile",), "cycle"), (("bad",), "Unknown"), (("link", "link"), "Duplicate")):
            tasks["compile"] = replace(self.first, dependencies=deps)
            with self.assertRaisesRegex(ValueError, message):
                ordered_tasks(tasks, ["compile"])


class MakeTests(unittest.TestCase):
    def make(self, *args, check=True):
        return subprocess.run(["make", "--no-print-directory", *args], cwd=ROOT,
                              env={"PATH": os.defpath}, text=True, capture_output=True, check=check)

    def plan(self, *args):
        return json.loads(self.make("plan", "BUILD_FORMAT=json", *args).stdout)

    def test_os_release_closure_matches_producer_consumer_order(self):
        flags = ("QCOM_MACOS_BACKEND=docker", "QCOM_MACOS_STORAGE=ufs", "RESIDENT_RELEASE=older", "QCOM_MACOS_OUT_DIR=out/qa")
        first = self.plan("os-install", "os-package", "os-release", *flags)
        self.assertEqual(first, self.plan("-j4", "os-release", "os-install", "os-package", *flags))
        names = [row["name"] for row in first["tasks"]]
        self.assertEqual(len(names), len(set(names)))
        self.assertEqual(names[-2:], ["os-package", "ufs-install"])
        self.assertNotIn("edl-bundle", names)
        self.assertIn("video-kernel", names)
        self.assertIn("adreno-runtime", names)
        self.assertIn("usb-fastboot", names)
        self.assertIn("out/qa/install/QcomMacos-Installer.pyz", first["tasks"][-1]["command"])
        self.assertNotIn("older", json.dumps(first))
        self.assertEqual(first["tasks"][-1]["backend"], "host")
        self.assertNotIn("--yes", json.dumps(first))

    def test_native_apfs_is_formatted_on_the_board(self):
        tasks = {task["name"]: task for task in self.plan("ufs-release")["tasks"]}
        self.assertNotIn("install-seed", tasks)
        self.assertEqual(tasks["video-kernel"]["environment"]["QCOM_MACOS_NATIVE_APFS"], "1")
        self.assertNotIn("apfs-data", tasks)
        self.assertNotIn("edl-bundle", tasks)
        self.assertNotIn("--data-image", json.dumps(tasks))
        self.assertIn("recovery-runtime", tasks["recovery-reset"]["dependencies"])
        self.assertIn("dl/q8b-data-seed/data.dbr", tasks["recovery-runtime"]["inputs"])
        self.assertIn("storage-installer", tasks["os-package"]["dependencies"])
        for name in ("video-kernel", "stage", "esp-image", "os-package"):
            self.assertNotRegex(json.dumps(tasks[name]), r"data\.dbr|scratch-data\.img|--data-ramdisk")
        trial = self.plan("data-kernel")["tasks"][-1]
        self.assertEqual(trial["environment"]["QCOM_MACOS_NATIVE_APFS"], "0")
        self.assertIn("test-ramblock-store", trial["dependencies"])
        self.assertIn("dl/q8b-data-seed/data.dbr", trial["inputs"])

    def test_read_only_expansion_and_distinct_device_options(self):
        with tempfile.TemporaryDirectory(prefix="out with spaces ") as directory:
            output = Path(directory) / "qa"
            for mode in ("-n", "--dry-run", "--just-print"):
                command = self.make(mode, "ufs-install", "os-package", f"QCOM_MACOS_OUT_DIR={output}",
                                    "FLASH_ARGS=--yes", "QCOM_MACOS_PYTHON=false").stdout
                self.assertLess(command.index("build-storage-kit.py"), command.index("QcomMacos-Installer.pyz"))
                self.assertIn("qa/install/QcomMacos-Installer.pyz", command)
                self.assertFalse(output.exists())
        self.assertNotEqual(self.make("os-update", "os-install", check=False).returncode, 0)

    def test_component_consumption_and_explicit_old_release(self):
        info = self.plan("os-package", "RESIDENT_RELEASE=archived", "OS_INSTALL_DIR=install kit")
        self.assertEqual(info["tasks"][-1]["name"], "os-package")
        self.assertNotIn("archived", json.dumps(info))
        self.assertEqual(info["installer"], "install kit")
        self.assertEqual(self.plan("os-update", "QCOM_MACOS_STORAGE=ufs")["tasks"][0]["name"], "ufs-update")
        self.assertTrue(all(row["name"] != "ufs-install" for row in self.plan()["tasks"]))

    def test_boot_and_verify_use_one_shared_image(self):
        graph = self.plan("qemu-boot-health", "QCOM_MACOS_STORAGE=both")
        tasks = {row["name"]: row for row in graph["tasks"]}
        self.assertNotIn("edl-bundle", tasks)
        self.assertNotIn("apfs-data", tasks)
        for name in ("qemu-ufs", "qemu-nvme"):
            self.assertEqual(tasks[name]["dependencies"], ["esp-image"])
            command = tasks[name]["command"]
            self.assertEqual(command[command.index("--esp") + 1], graph["esp"])
        self.assertIn("--with-ufs", tasks["qemu-nvme"]["command"])
        verify = self.plan("verify-release", "QCOM_MACOS_STORAGE=both")
        tasks = {row["name"]: row for row in verify["tasks"]}
        self.assertEqual(set(tasks), {"verify-release"})
        self.assertIn("verify", tasks["verify-release"]["command"])
        self.assertNotIn("--media", tasks["verify-release"]["command"])
        self.assertIn(verify["installers"]["nvme"], tasks["verify-release"]["command"])
        self.assertEqual(verify["installers"]["nvme"], verify["installers"]["ufs"])

    def test_make_install_selects_one_channel_without_starting_a_device(self):
        options = "FLASH_ARGS=--transport tcp --board-ip 192.0.2.30 --disk 512:1000215216:" + "12" * 32
        graph = self.plan("install", "QCOM_MACOS_STORAGE=nvme", options)
        self.assertEqual(graph["transport"], "tcp")
        self.assertEqual(graph["tasks"][-1]["name"], "nvme-install")
        self.assertIn("--dry-run", graph["tasks"][-1]["command"])
        ufs = self.plan("repair", "QCOM_MACOS_STORAGE=ufs", options.replace("512:", "4096:"))
        self.assertEqual(ufs["transport"], "tcp")
        self.assertIn("repair", ufs["tasks"][-1]["command"])
        self.assertNotEqual(self.make("-n", "install", "QCOM_MACOS_STORAGE=both", options, check=False).returncode, 0)

    def test_usb_device_id_is_an_optional_board_descriptor(self):
        # Private test values, not unique and not for production devices.
        key = "QCOM_MACOS_USB_DEVICE_ID"
        custom = Plan({"boot-image"}, {key: "1209:0001"})
        stage = custom.recipes["stage"].command
        self.assertEqual(stage[stage.index("--usb-device-id") + 1], "1209:0001")
        self.assertNotIn("--usb-device-id", Plan({"boot-image"}, {}).recipes["stage"].command)
        for text in ("FFFF:0001", "1234:0000", "0000:2222", "none", "1234:ab1!"):
            with self.assertRaisesRegex(ValueError, key):
                Plan({"boot-image"}, {key: text})

    def test_typec_and_display_audio_use_one_adsp_on_both_media(self):
        for medium in ("ufs", "nvme"):
            plan = Plan({"boot-image"}, {"QCOM_MACOS_STORAGE": medium})
            for name in ("video-kernel", "commissioning-kernel", "adreno-kernel"):
                recipe = plan.recipes[name]
                self.assertEqual(recipe.environment["QCOM_MACOS_BUILD_TYPEC"], "1")
                self.assertEqual(recipe.environment["QCOM_MACOS_DISPLAY_AUDIO"], "1")
                self.assertEqual(recipe.dependencies.count("adsp-firmware"), 1)
            runtime = plan.recipes["adreno-runtime"]
            self.assertIn(Path("board/package/RadxaQ8BAudioRing.h"), runtime.inputs)
            self.assertIn(Path("build/adreno/native-runtime/network-bluetooth-display-audio/kernel.macho.gpuaddon"),
                          runtime.outputs)
            self.assertNotIn("adsp-firmware", plan.recipes["recovery-kernel"].dependencies)

    def test_audio_diagnostics_track_firmware_and_use_the_signed_radio_runtime(self):
        plan = Plan({"nvme-audio-esp"}, {})
        kernel = plan.recipes["commissioning-kernel"]
        self.assertEqual(kernel.environment["QCOM_MACOS_BUILD_AUDIO"], "1")
        self.assertIn("adsp-firmware", kernel.dependencies)
        image = Path("dl/q8b-audio/qcadsp8280.mbn")
        self.assertIn(image, plan.recipes["adsp-firmware"].outputs)
        self.assertNotIn(image, kernel.inputs)  # A clean cache is populated by the dependency.
        runtime = plan.recipes["radio-runtime"]
        self.assertIn(Path("board/runtime/qcom_macos_nvme_load.c"), runtime.inputs)
        self.assertIn(Path("build/adreno/native-runtime/commissioning-audio/kernel.macho.gpuaddon"),
                      runtime.outputs)
        esp = plan.recipes["nvme-audio-esp"]
        self.assertIn("radio-runtime", esp.dependencies)
        self.assertIn(Path("scripts/lib/oneshot_bundle.py"), esp.inputs)
        self.assertIn(Path("scripts/lib/display_log_decoder.py"), esp.inputs)
        self.assertIn(Path("third_party/UniXNU/scripts/unixnu/devicetree.py"), esp.inputs)
        normal = Plan({"nvme-commissioning-esp"}, {}).recipes["commissioning-kernel"]
        self.assertNotIn("QCOM_MACOS_BUILD_AUDIO", normal.environment)

    def test_commissioning_tracks_shared_runtime_headers(self):
        recipes = Plan({"nvme-audio-esp"}, {}).recipes
        for name, source in (("mount-runtime", "board/runtime/apfs_boot_util.c"),
                             ("commissioning-kernel", "board/package/BootDiagExport.c")):
            for line in (ROOT / source).read_text().splitlines():
                if line.startswith('#include "'):
                    header = Path(os.path.normpath(Path(source).parent / line.split('"')[1]))
                    if header.parent == Path("board/runtime"):
                        self.assertIn(header, recipes[name].inputs)

    def test_nvme_commissioning_uses_only_the_existing_nvme_release(self):
        goal = "nvme-commissioning-esp"
        plan = self.plan(goal, "QCOM_MACOS_OUT_DIR=out/qa", "RESIDENT_RELEASE=archived-ufs")
        cli = subprocess.check_output([ROOT / "unixnu", "plan", goal, "--out-dir", "out/qa", "--json"],
                                      cwd=ROOT, env={"PATH": os.defpath}, text=True)
        self.assertEqual(plan, json.loads(cli))
        release = "out/qa/release/radxa-q8b-macos"
        self.assertEqual(plan["release"], release)
        self.assertEqual([row["name"] for row in plan["tasks"]],
                         ["xnu-headers", "adsp-firmware", "commissioning-kernel", goal])
        kernel, image = plan["tasks"][-2:]
        self.assertEqual(kernel["environment"]["QCOM_MACOS_BOOT_BENCH"], "1")
        self.assertEqual(kernel["environment"]["QCOM_MACOS_NATIVE_APFS"], "1")
        self.assertEqual(image["command"][-3:], ["--release", release, "--nvme"])
        self.assertEqual(image["outputs"], ["build/commissioning/nvme-esp.img"])
        for name in ("esp.img", "esp.json"):
            self.assertIn(f"{release}/{name}", image["inputs"])
        self.assertNotIn("archived-ufs", json.dumps(plan))

    def test_commissioning_shares_kernel_and_orders_explicit_nvme_production(self):
        goals = ("nvme-release", "ufs-commissioning-esp", "nvme-commissioning-esp")
        plan = self.plan(*goals, "RESIDENT_RELEASE=archived-ufs")
        self.assertEqual(plan, self.plan("-j4", *reversed(goals), "RESIDENT_RELEASE=archived-ufs"))
        names = [row["name"] for row in plan["tasks"]]
        self.assertEqual(names.count("commissioning-kernel"), 1)
        self.assertEqual(names.count("esp-image"), 1)
        self.assertLess(names.index("esp-image"), names.index("nvme-commissioning-esp"))
        tasks = {row["name"]: row for row in plan["tasks"]}
        nvme = tasks["nvme-commissioning-esp"]
        self.assertIn("esp-image", nvme["dependencies"])
        self.assertEqual(tasks["esp-image"]["outputs"][0], nvme["command"][-2] + "/esp.img")
        ufs = tasks["ufs-commissioning-esp"]
        self.assertEqual(ufs["command"][-2:], ["--release", "archived-ufs"])
        self.assertEqual(ufs["outputs"], ["build/commissioning/bench-esp.img"])

    def test_legacy_copy_flag_does_not_affect_portable_installers(self):
        self.assertEqual(self.plan("os-release"), self.plan("os-release", "QCOM_MACOS_COPY_USERDATA=0"))

    def test_conflicts_are_rejected_before_any_recipe(self):
        for flag in ("GPU_MODE=3", "RAM_DATA_SEED=trial", "QCOM_MACOS_BOOT_PROFILE=single",
                     "QCOM_MACOS_BACKEND=typo", "QCOM_MACOS_CONFIG=../configs/bad_defconfig", "QCOM_MACOS_DATA_RAMDISK=seed"):
            result = self.make("-n", "os-release", flag, check=False)
            self.assertNotEqual(result.returncode, 0, flag)
            self.assertNotIn("build-uefi-apps.sh", result.stdout)
        wrong = self.make("-n", "fastboot-bundle", "verify-release", f"QCOM_MACOS_CONFIG={RESIDENT}", "QCOM_MACOS_STORAGE=ufs", "DPU_MODE=2",
                          "VIDEO_CODEC=1", "USB_HOST=1", "QCOM_MACOS_USB_FASTBOOT=1", check=False)
        self.assertNotEqual(wrong.returncode, 0)
        self.assertIn("verify-release", wrong.stderr)

    def test_cpu_host_and_dual_boot(self):
        config = "QCOM_MACOS_CONFIG=radxa_q8b_macos27_edl_cpu_metal_defconfig"
        cmd = self.make("-n", "qemu-smoke", "USB_HOST=1", config).stdout
        self.assertIn('qemu-smoke.sh --profile "cpu-metal" --usb-host', cmd)
        self.assertIn('build/stage/cpu-metal-host', cmd)
        self.assertNotEqual(self.make("-n", "release", "QCOM_MACOS_CONFIG=radxa_q8b_macos27_dualboot_dev_defconfig",
                                     check=False).returncode, 0)

    def test_legacy_oneshot_selector_is_order_independent(self):
        for order in (("qemu-oneshot", "qemu-delta"), ("qemu-delta", "qemu-oneshot")):
            cmd = self.make("-n", *order, "DATA_BOOT_PROFILE=data-init").stdout
            self.assertEqual(cmd.count('--profile "data-resume"'), 4)

    def test_container_path_mapping_does_not_duplicate_custom_output(self):
        with tempfile.TemporaryDirectory() as directory:
            plan = Plan({"os-package"}, {"QCOM_MACOS_BACKEND": "docker", "QCOM_MACOS_OUT_DIR": directory})
            argv, _ = Runner(plan).command(plan.tasks[-1], preview=True)
            self.assertEqual(argv[argv.index("--out") + 1], "/workspace/out/install")
            self.assertIn(f"{Path(directory).resolve()}:/workspace/out", argv)

    def test_standalone_efi_recipes_fingerprint_the_resolved_host_llvm(self):
        plan = Plan({"recovery"}, {"QCOM_MACOS_BACKEND": "host"})
        runner = Runner(plan)
        with patch("shutil.which", return_value=None), patch("subprocess.check_output") as resolve:
            for name in ("recovery", "slot-manager", "recovery-reset", "nvme-installer"):
                with self.subTest(name=name):
                    resolve.return_value = "local-clang\nlocal-lld-link\n"
                    tools = runner.toolchain(plan.recipes[name], Digests())
                    self.assertIn("local-clang", tools)
                    self.assertIn("local-lld-link", tools)

    def test_kernel_receipt_tracks_the_target_sdk_separately_from_host_tools(self):
        plan = Plan({"video-kernel"}, {})
        versions = {"macosx": "host", "iphoneos": "first"}

        def signature(name):
            return Runner(plan).toolchain(plan.recipes[name], Digests())

        with patch.object(sys, "platform", "darwin"), patch("shutil.which", return_value=None), \
                patch("subprocess.check_output", side_effect=lambda argv, **kw: versions[argv[2]]):
            kernel = signature("video-kernel")
            helper = signature("mount-runtime")
            versions["iphoneos"] = "second"
            self.assertNotEqual(kernel, signature("video-kernel"))
            self.assertEqual(helper, signature("mount-runtime"))


if __name__ == "__main__":
    unittest.main()
