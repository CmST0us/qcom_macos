"""Exercise the public executable in a checkout with no SDK, devices or prior build."""
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[2]
CPU = "q8b_macos27_edl_cpu_metal"
NATIVE = "radxa-q8b-macos_defconfig"


class UnixnuTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="unixnu cli ")
        self.addCleanup(scratch.cleanup)
        self.caller = Path(scratch.name).resolve()
        self.root = self.caller / "source tree"
        for directory in ("mk", "configs", "scripts/lib"):
            shutil.copytree(ROOT / directory, self.root / directory, ignore=shutil.ignore_patterns("__pycache__"))
        for name in ("unixnu", "Makefile", "envsetup.sh", "scripts/00-env/build.py"):
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / name, self.root / name)
        self.cli = self.caller / "unixnu"
        self.cli.symlink_to(self.root.relative_to(self.caller) / "unixnu")
        self.env = dict(PATH=os.defpath, Q8B_PYTHON=sys.executable)

    def invoke(self, *args, success=True):
        result = subprocess.run([self.cli, *args], env=self.env, cwd=self.caller, text=True, capture_output=True)
        if success:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertNotIn("Traceback", result.stderr)
        return result.stdout

    def test_executable_and_make_have_one_product_plan_from_any_directory(self):
        self.assertIn("unixnu", self.invoke())
        self.assertIn("os-release", self.invoke("build", "--help"))
        first = json.loads(self.invoke("--json", "plan", "--out-dir", "out dir", "--backend", "docker"))
        legacy = subprocess.check_output(
            ["make", "--no-print-directory", "os-release", "plan", "Q8B_OUT_DIR=out dir",
             "Q8B_BACKEND=docker", "BUILD_FORMAT=json"], text=True, env=self.env, cwd=self.root)
        self.assertEqual(first, json.loads(legacy))
        self.assertEqual(first["config"], "configs/" + NATIVE)
        self.assertEqual(first["tasks"][-1]["name"], "os-package")
        self.assertEqual(first["installer"], "out dir/install/q8b-macos27")
        self.assertFalse((self.caller / "out dir").exists())
        self.assertFalse((self.root / "out dir").exists())

    def test_read_only_graph_and_cache_explanation(self):
        # Python is the only tool visible. A recursive Make launcher would fail.
        (self.caller / "python3").symlink_to(sys.executable)
        self.env["PATH"] = str(self.caller)
        components = json.loads(self.invoke("components", "--json"))
        self.assertIn("firmware", components)
        self.assertIn("os-package", components)
        self.assertNotIn("os-install", components)
        plan = json.loads(self.invoke("why", "firmware", "--json"))
        self.assertTrue(all(task["reasons"] for task in plan["tasks"]))
        dry = self.invoke("build", "firmware", "build-uefi", "--dry-run")
        self.assertEqual(dry.count("build-uefi-apps.sh"), 1)
        self.assertEqual(dry, self.invoke("--commands", "firmware"))
        self.assertIn("--pull=never", self.invoke("--backend", "docker", "doctor", "--dry-run"))
        self.assertIn("full-xnu", self.invoke("docker", "build", "full-xnu", "--dry-run"))
        prepare = self.invoke("prepare", "--backend", "docker", "--firmware-dir", "../q8b inputs",
                              "--system-dir", "../system images", "--dry-run")
        self.assertEqual(shlex.split(prepare), [sys.executable, "-I", "-B", "scripts/00-env/prepare_release.py",
                                                "--firmware-dir", "../q8b inputs", "--system-dir", "../system images",
                                                "--transport", "edl"])
        self.assertIn("--firmware-dir 'shared dl'", self.invoke("prepare", "--dl-dir", "shared dl", "--commands"))
        self.invoke("clean-build", "--dry-run")
        for name in ("build", "dl", "shared dl", ".q8b-config", ".q8b-build.lock", "scripts/lib/__pycache__"):
            self.assertFalse((self.root / name).exists(), name)

    def test_saved_selection_temporary_override_and_invalid_inputs(self):
        names = json.loads(self.invoke("target", "list", "--json"))
        self.assertEqual(names, sorted(p.name for p in (self.root / "configs").glob("*_defconfig")))
        self.invoke("target", "select", CPU)
        choice = self.root / ".q8b-config"
        self.assertEqual(choice.read_text(), CPU + "_defconfig\n")
        self.assertEqual(json.loads(self.invoke("target", "show", "--json"))["settings"]["Q8B_BOOT_PROFILE"],
                         "cpu-metal")
        plan = json.loads(self.invoke("plan", "stage", "--target", NATIVE, "--json"))
        self.assertEqual(plan["config"], "configs/" + NATIVE)
        self.assertEqual(json.loads(self.invoke("plan", "stage", "--json"))["config"], "configs/" + CPU + "_defconfig")
        for args in (("target", "select", "../bad"), ("target", "select", "missing"),
                     ("build", "--config", CPU), ("plan", "--backend", "wrong"),
                     ("build", "unknown"), ("build", "firmware", "os-install"),
                     ("build", "os-update"), ("build", "flash-adb-dev"), ("build", "--yes"),
                     ("os-install", "--y"), ("os-update", "--yes", "--dry-run")):
            with self.subTest(args=args):
                self.invoke(*args, success=False)
        self.assertEqual(choice.read_text(), CPU + "_defconfig\n")
        self.assertFalse((self.root / ".q8b-build.lock").exists())

    def test_shell_selection_and_external_changes(self):
        for shell in ("bash", "zsh"):
            if not shutil.which(shell):
                continue
            with self.subTest(shell=shell):
                result = subprocess.run([shell, "-c", """
                    set -eu
                    source "./source tree/envsetup.sh" >/dev/null
                    q8b_lunch q8b_macos27_edl_cpu_metal --storage ufs >/dev/null
                    test "$Q8B_CONFIG" = q8b_macos27_edl_cpu_metal_defconfig
                    ./unixnu target select q8b_macos27_edl_adreno --storage nvme >/dev/null
                    unixnu target show
                    q8b_make plan firmware
                    q8b_lunch --storage ufs >/dev/null
                    test "$Q8B_STORAGE" = ufs
                    q8b_lunch radxa-q8b-macos --storage nvme >/dev/null
                    test "$Q8B_STORAGE" = nvme
                    q8b_make plan Q8B_STORAGE=ufs
                """], cwd=self.caller, text=True, capture_output=True,
                    env=dict(self.env, Q8B_BACKEND="host"))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("Q8B_CONFIG=" + NATIVE, result.stdout)
                self.assertIn("configs/" + NATIVE, result.stdout)
                self.assertIn("Q8B_STORAGE=nvme", result.stdout)
                self.assertIn("storage=nvme", result.stdout)
                self.assertIn("storage=ufs", result.stdout)

    def test_saved_disk_is_independent_of_board_and_temporary_overrides(self):
        def result(*args):
            return json.loads(self.invoke(*args, "--json"))

        choice = self.root / ".q8b-config"
        choice.write_text("q8b_macos27_edl_adreno_defconfig\n")
        previous = result("target", "show")
        self.assertEqual((previous["config"], previous["storage"]), (NATIVE, "ufs"))
        choice.write_text("q8b_macos27_adreno_defconfig\nQ8B_STORAGE=nvme\n")
        self.assertEqual(result("target", "show"), dict(previous, storage="nvme"))
        self.assertEqual(result("target", "select", "q8b_macos27_adreno")["config"], NATIVE)
        self.assertNotIn("Q8B_FLASH_METHOD", previous["settings"])
        self.assertNotIn("Q8B_LUN0_TOTAL_SECTORS", previous["settings"])
        self.assertEqual(result("target", "select", "--storage", "nvme")["config"], NATIVE)
        self.assertEqual(result("target", "select", NATIVE)["storage"], "nvme")
        saved = choice.read_bytes()
        self.assertEqual(result("plan")["storage"], "nvme")
        self.assertEqual(result("plan", "os-release")["storage"], "nvme")
        self.assertEqual(result("--storage", "ufs", "plan")["storage"], "ufs")
        self.assertEqual(result("plan", "ufs-release")["storage"], "ufs")
        self.assertEqual(result("plan", "qemu-smoke", "--target", CPU)["storage"], "ufs")
        self.assertEqual(result("plan")["storage"], "nvme")
        self.assertEqual(result("plan", "verify-release")["tasks"][-1]["name"], "verify-nvme-release")
        self.assertIn("install-nvme.py", self.invoke("install", "--commands"))
        self.assertIn("Q8B-Install.zip", self.invoke("update", "--storage", "ufs", "--commands"))
        self.assertIn("--transport tcp", self.invoke("prepare", "--dry-run"))
        self.assertIn("--transport edl", self.invoke("prepare", "--transport", "edl", "--dry-run"))
        self.env["Q8B_STORAGE"] = "ufs"
        self.assertEqual(result("plan")["storage"], "ufs")
        self.assertEqual(result("plan", "--storage", "nvme")["storage"], "nvme")
        del self.env["Q8B_STORAGE"]
        for args in (("target", "select", "--storage", "both"), ("target", "select", CPU, "--storage", "nvme"),
                     ("plan", "--storage", "ufs", "nvme-release"), ("plan", "--storage", "nvme", "ufs-release"),
                     ("target", "select", "missing", "--storage", "ufs")):
            self.invoke(*args, success=False)
        self.assertEqual(choice.read_bytes(), saved)
        self.invoke("target", "select", "--storage", "ufs")
        self.assertEqual(result("target", "show")["storage"], "ufs")
        choice.write_text(NATIVE + "\nQ8B_STORAGE=bad\n")
        self.invoke("plan", success=False)
        self.invoke("target", "select", NATIVE, "--storage", "nvme")
        self.assertEqual(result("target", "show")["storage"], "nvme")

    def test_universal_boot_image_across_release_graphs(self):
        plans = {}
        for storage in ("ufs", "nvme", "both"):
            plan = json.loads(self.invoke("plan", "--storage", storage, "--backend", "docker", "--json"))
            plans[storage] = plan
            self.assertEqual(plan["config"], "configs/" + NATIVE)
            self.assertEqual(plan["storage"], storage)
            self.assertEqual(plan["target"], "radxa-q8b-macos")
            self.assertEqual(plan["esp"], "out/release/radxa-q8b-macos/esp.img")
            stage = next(row for row in plan["tasks"] if row["name"] == "stage")
            self.assertIn("--network", stage["command"])
            self.assertIn("--bluetooth", stage["command"])
            runtime = next(row for row in plan["tasks"] if row["name"] == "adreno-runtime")
            self.assertIn("--bluetooth", runtime["command"])
            if storage != "both":
                self.assertEqual(plan, json.loads(self.invoke("plan", storage + "-release",
                                                             "--backend", "docker", "--json")))
            tasks = [row["name"] for row in plan["tasks"]]
            for name in ("esp-image", "video-kernel", "userdata", "stage"):
                self.assertEqual(tasks.count(name), 1)
            self.assertEqual("edl-bundle" in tasks, storage != "nvme")
            self.assertEqual("nvme-installer" in tasks, storage != "ufs")
            self.assertEqual("apfs-data" in tasks, storage != "nvme")
            self.assertEqual("os-package" in tasks, storage != "nvme")
            boot = next(row for row in plan["tasks"] if row["name"] == "esp-image")
            self.assertIn("--auto-storage", boot["command"])
            self.assertNotIn("--nvme", boot["command"])
            self.assertEqual(boot["outputs"][0], plan["esp"])
        self.assertEqual({plan["esp"] for plan in plans.values()}, {plans["both"]["esp"]})
        self.assertEqual(set(plans["both"]["releases"]), {"ufs", "nvme"})
        self.assertEqual(plans["both"], json.loads(self.invoke("plan", "nvme-release", "ufs-release",
                                                             "--backend", "docker", "--json")))
        self.assertEqual(plans["both"], json.loads(self.invoke("plan", "os-release", "nvme-release",
                                                             "--backend", "docker", "--json")))
        self.assertEqual(plans["nvme"], json.loads(self.invoke("plan", "release", "--storage", "nvme",
                                                               "--target", "q8b_macos27_edl_adreno",
                                                               "--backend", "docker", "--json")))
        self.invoke("plan", "esp-image", "--storage", "nvme", "--target", CPU, success=False)
        for goal in ("esp-image", "boot-image", "ufs-esp", "nvme-esp"):
            task = json.loads(self.invoke("plan", goal, "--json"))["tasks"][-1]
            self.assertEqual(task["name"], "esp-image")
            self.assertIn("--auto-storage", task["command"])
            self.assertIn("--usb-dir", task["command"])

    def test_other_checkout_defaults_do_not_redirect_outputs(self):
        previous = self.caller / "previous"
        self.env.update(Q8B_TOP=str(previous), Q8B_OUT_DIR=str(previous / "out"),
                        Q8B_DL_DIR=str(previous / "dl"))
        plan = json.loads(self.invoke("plan", "--json"))
        self.assertEqual(plan["downloads"], "dl")
        self.assertEqual(plan["installer"], "out/install/q8b-macos27")
        self.env["Q8B_DL_DIR"] = "shared downloads"
        self.assertEqual(json.loads(self.invoke("plan", "--json"))["downloads"], "shared downloads")

    def test_installer_receives_only_explicit_arguments(self):
        # The stub prints argv, including spaces and quotes, and can never touch hardware.
        kit = self.root / "local kit"
        kit.mkdir()
        with zipfile.ZipFile(kit / "Q8B-Install.zip", "w") as stub:
            stub.writestr("__main__.py", "import json, sys\nprint(json.dumps(sys.argv[1:]))\n")
        self.env["FLASH_ARGS"] = "--yes --location stale"
        media = "external drive/system's image.simg.xz"
        args = ["--install-dir", "local kit"]
        install = self.invoke("os-install", *args, "--media", media)
        self.assertEqual(install.splitlines()[0], "[target] radxa-q8b-macos  storage=ufs")
        self.assertEqual(json.loads(install.splitlines()[-1]), ["--install", "--dry-run", "--media", media])
        update = self.invoke("os-update", "--yes", "--location", "test-port", *args)
        self.assertEqual(json.loads(update.splitlines()[-1]), ["--update", "--yes", "--location", "test-port"])
        preview = self.invoke("os-install", *args, "--commands", "--media", media)
        self.assertIn("local kit/Q8B-Install.zip", shlex.split(preview))
        self.assertEqual(shlex.split(preview)[-1], media)

    def test_nvme_device_commands_are_isolated_from_ufs_install_flags(self):
        self.env["FLASH_ARGS"] = "--yes --location stale"
        image = "disk images/board's data.simg"
        install = shlex.split(self.invoke("nvme-install", "--commands", "--data-image", image))
        self.assertEqual(install[3:5], ["scripts/40-deploy/install-nvme.py", "install"])
        self.assertEqual(install[install.index("--esp") + 1],
                         json.loads(self.invoke("plan", "--storage", "nvme", "--json"))["esp"])
        self.assertEqual(install[-3:], ["--dry-run", "--data-image", image])
        self.assertNotIn("--yes", install)
        self.assertNotIn("stale", install)
        capture = shlex.split(self.invoke("nvme-capture", "--commands", "--location", "board",
                                          "--output", "next boot", "--previous", "first boot"))
        self.assertEqual(capture[4], "capture")
        self.assertEqual(capture[-6:], ["--location", "board", "--output", "next boot",
                                        "--previous", "first boot"])
        self.assertNotIn("--yes", capture)
        self.invoke("nvme-capture", "--commands", "--output", "new", "--yes", success=False)
        self.invoke("nvme-update", "--commands", "--data-image", image, success=False)

    def test_nvme_tcp_requires_the_local_probe_and_is_exclusive_with_edl(self):
        peer = ("--tcp", "192.0.2.21")
        disk = ("--disk", "512:1000215216:" + "12" * 32)
        for action in ("nvme-install", "nvme-update"):
            for flag in ("--dry-run", "--yes"):
                cmd = shlex.split(self.invoke(action, "--commands", *peer, *disk, flag))
                self.assertEqual(cmd[-5:], [*peer, *disk, flag])
            nat = ("--peer-ip", "192.0.2.105")
            routed = shlex.split(self.invoke(action, "--commands", *peer, *disk, *nat))
            self.assertEqual(routed[-7:], [*peer, *disk, *nat, "--dry-run"])
            for bad in (peer, disk, nat, (*peer, *disk, "--location", "42")):
                self.invoke(action, "--commands", *bad, "--yes", success=False)
        self.invoke("nvme-probe", "--commands", *peer, *disk, success=False)

    def test_installation_mode_and_channel_do_not_change_the_disk(self):
        tcp = ("--tcp", "192.0.2.10", "--disk", "512:1000215216:" + "12" * 32)
        edl = ("--location", "port")
        for action in ("install", "update"):
            for disk in ("nvme", "ufs"):
                base = (action, "--storage", disk, "--commands")
                self.assertEqual(self.invoke(*base), self.invoke(disk + "-" + action, "--commands"))
                self.assertIn("--dry-run", self.invoke(*base))
                write = shlex.split(self.invoke(*base, "--transport", "edl", *edl, "--yes"))
                self.assertIn("--yes", write)
                self.assertIn("port", write)
                self.assertEqual("--loader" in write, disk == "nvme")
                self.invoke(*base, "--transport", "edl", *tcp, success=False)
                self.invoke(*base, "--transport", "tcp", *edl, success=False)
            self.invoke(action, "--storage", "both", "--commands", success=False)
            self.invoke(action, "--storage", "ufs", *tcp, "--commands", success=False)
            self.invoke(action, "--storage", "nvme", "--media", "system.xz", "--commands", success=False)
            self.invoke(action, "--storage", "nvme", "--yes", "--commands", success=False)
            network = self.invoke(action, "--storage", "nvme", "--transport", "tcp", *tcp, "--commands")
            self.assertNotIn("--loader", network)
            self.assertIn("--dry-run", network)
        self.invoke("prepare", "--storage", "ufs", "--transport", "tcp", "--dry-run", success=False)
        self.invoke("install", "--storage", "ufs", "--data-image", "data.simg", "--commands", success=False)
        self.invoke("update", "--storage", "nvme", "--data-image", "data.simg", "--commands", success=False)
        local = self.invoke("update", "--storage", "nvme", "--transport", "tcp", "--commands")
        self.assertIn("--dry-run", local)
        self.assertNotIn("--loader", local)
        for bad in (("--storage", "nvme", "--storage", "ufs"), ("--storage", "ufs", "--release-dir", "old"),
                    ("--storage", "nvme", "--install-dir", "old"),
                    ("--storage", "nvme", "--transport", "edl", "--transport", "tcp", *tcp),
                    ("--storage", "nvme", *tcp, "--board-ip", "192.0.2.11"),
                    ("--storage", "nvme", *edl, "--location", "other")):
            self.invoke("install", *bad, "--yes", "--commands", success=False)

    def test_ram_boot_and_firehose_are_separate_install_paths(self):
        plan = json.loads(self.invoke("plan", "cable-release", "--storage", "both", "--json"))
        names = [row["name"] for row in plan["tasks"]]
        for name in ("usb-fastboot", "esp-image", "recovery-reset", "userdata"):
            self.assertEqual(names.count(name), 1)
        self.assertNotIn("ram-fastboot", names)
        self.assertNotIn("apfs-data", names)
        for disk in ("nvme", "ufs"):
            flags = ("--storage", disk, "--commands")
            ram = ("--transport", "ram-fastboot")
            direct = shlex.split(self.invoke("install", *flags, *ram))
            self.assertIn("scripts/40-deploy/install-cable.py", direct)
            self.assertEqual(direct[direct.index("--storage") + 1], disk)
            self.assertIn("--dry-run", direct)
            self.assertIn("--ram-efi", direct)
            self.assertNotIn("--loader", direct)
            self.assertNotIn("--ram-manifest", direct)
            launch = self.invoke("install", *flags, *ram, "--ram-manifest", "vendor/bsp.json", "--yes")
            self.assertIn("--ram-manifest vendor/bsp.json", launch)
            self.assertNotIn("--loader", launch)
            cable = self.invoke("install", *flags, "--transport", "cable")
            self.assertIn("--loader", cable)
            self.assertNotIn("--ram-efi", cable)
            self.invoke("update", *flags, *ram, success=False)
            self.invoke("install", *flags, *ram, "--location", "other", success=False)
            self.invoke("install", *flags, "--transport", "cable", "--ram-manifest", "wrong", success=False)
        self.assertIn("Read-only", self.invoke("ram-boot", "--attach", "--storage", "nvme"))
        self.invoke("ram-boot", "--attach", "--location", "other", success=False)
        self.invoke("ram-boot", "--attach", "--storage", "both", success=False)


if __name__ == "__main__":
    unittest.main()
