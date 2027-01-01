"""Exercise graph semantics without invoking compilers, containers or hardware."""
from contextlib import redirect_stdout
from dataclasses import replace
import io
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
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

    def test_resident_h4_is_required_only_by_radio_runtime(self):
        recipes = Plan({"radio-runtime", "video-runtime"}, {"Q8B_DL_DIR": str(self.work)}).recipes
        for name in ("radio-runtime", "video-runtime"):
            self.assertIn(Path("board/scripts/q8b_ax210_fw.py"), recipes[name].inputs)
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
        env = {"Q8B_CONFIG": RESIDENT, "Q8B_DL_DIR": str(self.work)}
        blobs = runpy.run_path(str(ROOT / "board/scripts/q8b_ax210_fw.py"))["AX210_BLOBS"]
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
        env.update(Q8B_DL_DIR=str(self.work / "other"), Q8B_AX210_FIRMWARE=str(firmware))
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
        flags = ("Q8B_BACKEND=docker", "Q8B_STORAGE=ufs", "RESIDENT_RELEASE=older", "Q8B_OUT_DIR=out/qa")
        first = self.plan("os-install", "os-package", "os-release", *flags)
        self.assertEqual(first, self.plan("-j4", "os-release", "os-install", "os-package", *flags))
        names = [row["name"] for row in first["tasks"]]
        self.assertEqual(len(names), len(set(names)))
        self.assertEqual(names[-3:], ["edl-bundle", "os-package", "ufs-install"])
        self.assertIn("video-kernel", names)
        self.assertIn("adreno-runtime", names)
        self.assertIn("usb-fastboot", names)
        self.assertIn("out/qa/install/q8b-macos27/Q8B-Install.zip", first["tasks"][-1]["command"])
        self.assertNotIn("older", json.dumps(first))
        self.assertEqual(first["tasks"][-1]["backend"], "host")
        self.assertNotIn("--yes", json.dumps(first))

    def test_native_apfs_is_install_media_only(self):
        tasks = {task["name"]: task for task in self.plan("ufs-release")["tasks"]}
        self.assertNotIn("test-ramblock-store", tasks)
        self.assertNotIn("install-seed", tasks)
        self.assertEqual(tasks["video-kernel"]["environment"]["Q8B_NATIVE_APFS"], "1")
        self.assertEqual(tasks["apfs-data"]["outputs"], ["build/images/macos-data.simg"])
        self.assertIn("mkbom", tasks["apfs-data"]["tools"])
        self.assertEqual([name for name in tasks["apfs-data"]["inputs"] if name.startswith("third_party/")],
                         ["third_party/UniXNU/out/ipsw/26C5035r/141-22233-021.dmg"])
        self.assertEqual([key for key, task in tasks.items() if "apfs-data" in task["dependencies"]],
                         ["edl-bundle"])
        self.assertIn("--data-image", tasks["edl-bundle"]["command"])
        for name in ("video-kernel", "stage", "esp-image", "edl-bundle", "os-package"):
            self.assertNotRegex(json.dumps(tasks[name]), r"data\.dbr|scratch-data\.img|--data-ramdisk")
        trial = self.plan("data-kernel")["tasks"][-1]
        self.assertEqual(trial["environment"]["Q8B_NATIVE_APFS"], "0")
        self.assertIn("test-ramblock-store", trial["dependencies"])
        self.assertIn("dl/q8b-data-seed/data.dbr", trial["inputs"])

    def test_read_only_expansion_and_distinct_device_options(self):
        with tempfile.TemporaryDirectory(prefix="out with spaces ") as directory:
            output = Path(directory) / "qa"
            for mode in ("-n", "--dry-run", "--just-print"):
                command = self.make(mode, "ufs-install", "os-package", f"Q8B_OUT_DIR={output}",
                                    "FLASH_ARGS=--yes", "Q8B_PYTHON=false").stdout
                self.assertLess(command.index("build-install-kit.py"), command.index("--install"))
                self.assertIn("qa/install/q8b-macos27/Q8B-Install.zip", command)
                self.assertFalse(output.exists())
        self.assertNotEqual(self.make("os-update", "os-install", check=False).returncode, 0)

    def test_component_consumption_and_explicit_old_release(self):
        info = self.plan("os-package", "RESIDENT_RELEASE=archived", "OS_INSTALL_DIR=install kit")
        self.assertEqual([row["name"] for row in info["tasks"]], ["os-package"])
        self.assertEqual(info["release"], "archived")
        self.assertEqual(info["installer"], "install kit")
        self.assertEqual(self.plan("os-update", "Q8B_STORAGE=ufs")["tasks"][0]["name"], "ufs-update")
        self.assertTrue(all(row["name"] != "ufs-install" for row in self.plan()["tasks"]))

    def test_boot_and_verify_use_one_shared_image(self):
        graph = self.plan("qemu-boot-health", "Q8B_STORAGE=both")
        tasks = {row["name"]: row for row in graph["tasks"]}
        self.assertNotIn("edl-bundle", tasks)
        self.assertNotIn("apfs-data", tasks)
        for name in ("qemu-ufs", "qemu-nvme"):
            self.assertEqual(tasks[name]["dependencies"], ["esp-image"])
            command = tasks[name]["command"]
            self.assertEqual(command[command.index("--esp") + 1], graph["esp"])
        self.assertIn("--with-ufs", tasks["qemu-nvme"]["command"])
        verify = self.plan("verify-release", "Q8B_STORAGE=both")
        tasks = {row["name"]: row for row in verify["tasks"]}
        self.assertEqual(set(tasks), {"verify-ufs-release", "verify-nvme-release"})
        self.assertEqual(tasks["verify-ufs-release"]["command"][-2:], ["--shared-esp", graph["esp"]])
        self.assertIn("--dry-run", tasks["verify-nvme-release"]["command"])
        self.assertNotIn("--loader", tasks["verify-nvme-release"]["command"])

    def test_make_install_selects_one_channel_without_starting_a_device(self):
        options = "FLASH_ARGS=--transport tcp --board-ip 192.0.2.30 --disk 512:1000215216:" + "12" * 32
        graph = self.plan("install", "Q8B_STORAGE=nvme", options)
        self.assertEqual(graph["transport"], "tcp")
        self.assertEqual(graph["tasks"][-1]["name"], "nvme-install")
        self.assertIn("--dry-run", graph["tasks"][-1]["command"])
        for storage in ("ufs", "both"):
            self.assertNotEqual(self.make("-n", "install", "Q8B_STORAGE=" + storage, options,
                                           check=False).returncode, 0)

    def test_audio_diagnostics_track_firmware_and_use_the_signed_radio_runtime(self):
        plan = Plan({"nvme-audio-esp"}, {})
        kernel = plan.recipes["commissioning-kernel"]
        self.assertEqual(kernel.environment["Q8B_BUILD_AUDIO"], "1")
        self.assertIn("adsp-firmware", kernel.dependencies)
        image = Path("dl/q8b-audio/qcadsp8280.mbn")
        self.assertIn(image, plan.recipes["adsp-firmware"].outputs)
        self.assertNotIn(image, kernel.inputs)  # A clean cache is populated by the dependency.
        runtime = plan.recipes["radio-runtime"]
        self.assertIn(Path("board/runtime/q8b_nvme_load.c"), runtime.inputs)
        self.assertIn(Path("build/adreno/native-runtime/commissioning-audio/kernel.macho.gpuaddon"),
                      runtime.outputs)
        esp = plan.recipes["nvme-audio-esp"]
        self.assertIn("radio-runtime", esp.dependencies)
        self.assertIn(Path("scripts/lib/oneshot_bundle.py"), esp.inputs)
        self.assertIn(Path("scripts/lib/display_log_decoder.py"), esp.inputs)
        self.assertIn(Path("third_party/UniXNU/scripts/unixnu/devicetree.py"), esp.inputs)
        normal = Plan({"nvme-commissioning-esp"}, {}).recipes["commissioning-kernel"]
        self.assertNotIn("Q8B_BUILD_AUDIO", normal.environment)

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
        plan = self.plan(goal, "Q8B_OUT_DIR=out/qa", "RESIDENT_RELEASE=archived-ufs")
        cli = subprocess.check_output([ROOT / "unixnu", "plan", goal, "--out-dir", "out/qa", "--json"],
                                      cwd=ROOT, env={"PATH": os.defpath}, text=True)
        self.assertEqual(plan, json.loads(cli))
        release = "out/qa/release/q8b-macos27-adreno-host-usb-dpu3-vpu"
        self.assertEqual(plan["release"], release)
        self.assertEqual([row["name"] for row in plan["tasks"]], ["xnu-headers", "commissioning-kernel", goal])
        kernel, image = plan["tasks"][-2:]
        self.assertEqual(kernel["environment"]["Q8B_BOOT_BENCH"], "1")
        self.assertEqual(kernel["environment"]["Q8B_NATIVE_APFS"], "1")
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

    def test_conflicts_are_rejected_before_any_recipe(self):
        for flag in ("GPU_MODE=3", "RAM_DATA_SEED=trial", "Q8B_COPY_USERDATA=0", "Q8B_BOOT_PROFILE=single",
                     "Q8B_BACKEND=typo", "Q8B_CONFIG=../configs/bad_defconfig", "Q8B_DATA_RAMDISK=seed"):
            result = self.make("-n", "os-release", flag, check=False)
            self.assertNotEqual(result.returncode, 0, flag)
            self.assertNotIn("build-uefi-apps.sh", result.stdout)
        wrong = self.make("-n", "fastboot-bundle", "verify-release", f"Q8B_CONFIG={RESIDENT}", "Q8B_STORAGE=ufs", "DPU_MODE=2",
                          "VIDEO_CODEC=1", "USB_HOST=1", "Q8B_USB_FASTBOOT=1", check=False)
        self.assertNotEqual(wrong.returncode, 0)
        self.assertIn("verify-release", wrong.stderr)

    def test_cpu_host_and_dual_boot(self):
        config = "Q8B_CONFIG=q8b_macos27_edl_cpu_metal_defconfig"
        cmd = self.make("-n", "qemu-smoke", "USB_HOST=1", config).stdout
        self.assertIn('qemu-smoke.sh --profile "cpu-metal" --usb-host', cmd)
        self.assertIn('build/stage/cpu-metal-host', cmd)
        self.assertNotEqual(self.make("-n", "release", "Q8B_CONFIG=q8b_macos27_dualboot_dev_defconfig",
                                     check=False).returncode, 0)

    def test_legacy_oneshot_selector_is_order_independent(self):
        for order in (("qemu-oneshot", "qemu-delta"), ("qemu-delta", "qemu-oneshot")):
            cmd = self.make("-n", *order, "DATA_BOOT_PROFILE=data-init").stdout
            self.assertEqual(cmd.count('--profile "data-resume"'), 4)

    def test_container_path_mapping_does_not_duplicate_custom_output(self):
        with tempfile.TemporaryDirectory() as directory:
            plan = Plan({"os-package"}, {"Q8B_BACKEND": "docker", "Q8B_OUT_DIR": directory})
            argv, _ = Runner(plan).command(plan.tasks[-1], preview=True)
            self.assertEqual(argv[argv.index("--out") + 1], "/workspace/out/install/q8b-macos27")
            self.assertIn(f"{Path(directory).resolve()}:/workspace/out", argv)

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
