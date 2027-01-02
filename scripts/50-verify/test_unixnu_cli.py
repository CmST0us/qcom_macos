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
CPU = "radxa_q8b_macos27_edl_cpu_metal"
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
        self.env = dict(PATH=os.defpath, QCOM_MACOS_PYTHON=sys.executable)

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
            ["make", "--no-print-directory", "os-release", "plan", "QCOM_MACOS_OUT_DIR=out dir",
             "QCOM_MACOS_BACKEND=docker", "BUILD_FORMAT=json"], text=True, env=self.env, cwd=self.root)
        self.assertEqual(first, json.loads(legacy))
        self.assertEqual(first["config"], "configs/" + NATIVE)
        self.assertEqual(first["tasks"][-1]["name"], "os-package")
        self.assertEqual(first["installer"], "out dir/install")
        self.assertFalse((self.caller / "out dir").exists())
        self.assertFalse((self.root / "out dir").exists())

    def test_previous_config_selection_and_build_environment_are_accepted(self):
        (self.root / ".q8b-config").write_text("q8b_macos27_adreno_defconfig\nQ8B_STORAGE=nvme\n")
        self.env.update(Q8B_BACKEND="docker", Q8B_OUT_DIR="previous")
        plan = json.loads(self.invoke("plan", "release", "--json"))
        self.assertEqual(plan["storage"], "nvme")
        self.assertEqual(plan["installer"], "previous/install")
        self.assertEqual(plan["tasks"][-1]["backend"], "docker")

    def test_installer_entry_passes_options_to_the_release(self):
        package = self.root / "out/install/QcomMacos-Installer.zip"
        package.parent.mkdir(parents=True)
        with zipfile.ZipFile(package, "w") as archive:
            archive.writestr("__main__.py", "import sys, json\nprint(json.dumps(sys.argv[1:]))")
        args = ("usb", "network", "--image-only", "--output", "USB folder")
        self.assertEqual(json.loads(self.invoke("installer", *args)), list(args))
        cmd = shlex.split(self.invoke("reset", "--storage", "nvme", "--commands"))
        self.assertEqual(cmd[4:7], ["reset", "--storage", "nvme"])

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
        for name in ("build", "dl", "shared dl", ".qcom-macos-config", ".q8b-build.lock", "scripts/lib/__pycache__"):
            self.assertFalse((self.root / name).exists(), name)

    def test_saved_selection_temporary_override_and_invalid_inputs(self):
        names = json.loads(self.invoke("target", "list", "--json"))
        self.assertEqual(names, sorted(p.name for p in (self.root / "configs").glob("*_defconfig")))
        self.invoke("target", "select", CPU)
        choice = self.root / ".qcom-macos-config"
        self.assertEqual(choice.read_text(), CPU + "_defconfig\n")
        self.assertEqual(json.loads(self.invoke("target", "show", "--json"))["settings"]["QCOM_MACOS_BOOT_PROFILE"],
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
                    qcom_macos_lunch radxa_q8b_macos27_edl_cpu_metal --storage ufs >/dev/null
                    test "$QCOM_MACOS_CONFIG" = radxa_q8b_macos27_edl_cpu_metal_defconfig
                    ./unixnu target select radxa_q8b_macos27_edl_adreno --storage nvme >/dev/null
                    unixnu target show
                    qcom_macos_make plan firmware
                    qcom_macos_lunch --storage ufs >/dev/null
                    test "$QCOM_MACOS_STORAGE" = ufs
                    qcom_macos_lunch radxa-q8b-macos --storage nvme >/dev/null
                    test "$QCOM_MACOS_STORAGE" = nvme
                    qcom_macos_make plan QCOM_MACOS_STORAGE=ufs
                """], cwd=self.caller, text=True, capture_output=True,
                    env=dict(self.env, QCOM_MACOS_BACKEND="host"))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("QCOM_MACOS_CONFIG=" + NATIVE, result.stdout)
                self.assertIn("configs/" + NATIVE, result.stdout)
                self.assertIn("QCOM_MACOS_STORAGE=nvme", result.stdout)
                self.assertIn("storage=nvme", result.stdout)
                self.assertIn("storage=ufs", result.stdout)

    def test_saved_disk_is_independent_of_board_and_temporary_overrides(self):
        def result(*args):
            return json.loads(self.invoke(*args, "--json"))

        choice = self.root / ".qcom-macos-config"
        choice.write_text("radxa_q8b_macos27_edl_adreno_defconfig\n")
        previous = result("target", "show")
        self.assertEqual((previous["config"], previous["storage"]), (NATIVE, "ufs"))
        choice.write_text("radxa_q8b_macos27_adreno_defconfig\nQCOM_MACOS_STORAGE=nvme\n")
        self.assertEqual(result("target", "show"), dict(previous, storage="nvme"))
        self.assertEqual(result("target", "select", "radxa_q8b_macos27_adreno")["config"], NATIVE)
        self.assertNotIn("QCOM_MACOS_FLASH_METHOD", previous["settings"])
        self.assertNotIn("QCOM_MACOS_LUN0_TOTAL_SECTORS", previous["settings"])
        self.assertEqual(result("target", "select", "--storage", "nvme")["config"], NATIVE)
        self.assertEqual(result("target", "select", NATIVE)["storage"], "nvme")
        saved = choice.read_bytes()
        self.assertEqual(result("plan")["storage"], "nvme")
        self.assertEqual(result("plan", "os-release")["storage"], "nvme")
        self.assertEqual(result("--storage", "ufs", "plan")["storage"], "ufs")
        self.assertEqual(result("plan", "ufs-release")["storage"], "ufs")
        self.assertEqual(result("plan", "qemu-smoke", "--target", CPU)["storage"], "ufs")
        self.assertEqual(result("plan")["storage"], "nvme")
        self.assertEqual(result("plan", "verify-release")["tasks"][-1]["name"], "verify-release")
        self.assertIn("QcomMacos-Installer.zip install --storage nvme", self.invoke("install", "--commands"))
        self.assertIn("QcomMacos-Installer.zip", self.invoke("update", "--storage", "ufs", "--commands"))
        self.assertIn("--transport edl", self.invoke("prepare", "--dry-run"))
        self.assertIn("--transport edl", self.invoke("prepare", "--transport", "edl", "--dry-run"))
        self.env["QCOM_MACOS_STORAGE"] = "ufs"
        self.assertEqual(result("plan")["storage"], "ufs")
        self.assertEqual(result("plan", "--storage", "nvme")["storage"], "nvme")
        del self.env["QCOM_MACOS_STORAGE"]
        for args in (("target", "select", "--storage", "both"), ("target", "select", CPU, "--storage", "nvme"),
                     ("plan", "--storage", "ufs", "nvme-release"), ("plan", "--storage", "nvme", "ufs-release"),
                     ("target", "select", "missing", "--storage", "ufs")):
            self.invoke(*args, success=False)
        self.assertEqual(choice.read_bytes(), saved)
        self.invoke("target", "select", "--storage", "ufs")
        self.assertEqual(result("target", "show")["storage"], "ufs")
        choice.write_text(NATIVE + "\nQCOM_MACOS_STORAGE=bad\n")
        self.invoke("plan", success=False)
        self.invoke("target", "select", NATIVE, "--storage", "nvme")
        self.assertEqual(result("target", "show")["storage"], "nvme")

    def test_release_without_an_archived_disk_fixture(self):
        (self.root / "scripts/lib/legacy_ufs.py").unlink()
        tasks = json.loads(self.invoke("plan", "release", "--storage", "both", "--json"))["tasks"]
        self.assertEqual(tasks[-1]["name"], "os-package")
        self.assertNotIn("legacy_ufs.py", json.dumps(tasks))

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
            for name in ("esp-image", "video-kernel", "userdata", "stage", "storage-installer", "os-package",
                         "recovery-runtime", "recovery-reset", "recovery"):
                self.assertEqual(tasks.count(name), 1)
            self.assertTrue({"recovery-media", "recovery-minimal", "recovery-rescue", "recovery-writer"}.isdisjoint(tasks))
            self.assertTrue({"edl-bundle", "apfs-data", "nvme-installer", "ram-fastboot"}.isdisjoint(tasks))
            boot = next(row for row in plan["tasks"] if row["name"] == "esp-image")
            self.assertIn("--auto-storage", boot["command"])
            self.assertNotIn("--nvme", boot["command"])
            self.assertEqual(boot["outputs"][0], plan["esp"])
        self.assertEqual({plan["esp"] for plan in plans.values()}, {plans["both"]["esp"]})
        self.assertEqual(set(plans["both"]["releases"]), {"ufs", "nvme"})
        self.assertEqual(plans["ufs"]["tasks"], plans["nvme"]["tasks"])
        self.assertEqual(plans["both"]["tasks"], plans["nvme"]["tasks"])
        self.assertEqual(len(set(plans["both"]["installers"].values())), 1)
        self.assertEqual(plans["both"], json.loads(self.invoke("plan", "nvme-release", "ufs-release",
                                                             "--backend", "docker", "--json")))
        self.assertEqual(plans["nvme"], json.loads(self.invoke("plan", "os-release", "nvme-release",
                                                             "--backend", "docker", "--json")))
        self.assertEqual(plans["nvme"], json.loads(self.invoke("plan", "release", "--storage", "nvme",
                                                               "--target", "radxa_q8b_macos27_edl_adreno",
                                                               "--backend", "docker", "--json")))
        self.invoke("plan", "esp-image", "--storage", "nvme", "--target", CPU, success=False)
        for goal in ("esp-image", "boot-image", "ufs-esp", "nvme-esp"):
            task = json.loads(self.invoke("plan", goal, "--json"))["tasks"][-1]
            self.assertEqual(task["name"], "esp-image")
            self.assertIn("--auto-storage", task["command"])
            self.assertIn("--usb-dir", task["command"])

    def test_other_checkout_defaults_do_not_redirect_outputs(self):
        previous = self.caller / "previous"
        self.env.update(QCOM_MACOS_TOP=str(previous), QCOM_MACOS_OUT_DIR=str(previous / "out"),
                        QCOM_MACOS_DL_DIR=str(previous / "dl"))
        plan = json.loads(self.invoke("plan", "--json"))
        self.assertEqual(plan["downloads"], "dl")
        self.assertEqual(plan["installer"], "out/install")
        self.env["QCOM_MACOS_DL_DIR"] = "shared downloads"
        self.assertEqual(json.loads(self.invoke("plan", "--json"))["downloads"], "shared downloads")

    def test_native_layout_uses_the_actual_last_lba(self):
        unbound = json.loads(self.invoke("ufs-layout"))
        self.assertEqual(unbound["geometry"], "probe")
        self.assertNotIn("total_sectors", unbound)
        for medium, sector, count in (("ufs", 4096, 67_108_875), ("nvme", 512, 1_000_215_216)):
            with self.subTest(medium=medium):
                layout = json.loads(self.invoke("layout", "--storage", medium, "--disk", f"{sector}:{count}"))
                self.assertEqual(layout["backup_header_lba"], count - 1)
                efi, system, data, log = layout["partitions"]
                self.assertEqual(efi["first_lba"] * sector, 1 << 20)
                self.assertEqual(system["last_lba"] + 1, data["first_lba"])
                self.assertEqual(data["last_lba"] + 1, log["first_lba"])
                self.assertEqual(data["sectors"] * sector, layout["data_bytes"])
        self.invoke("layout", "--storage", "ufs", "--disk", "512:250000000", success=False)

    def test_installer_receives_only_explicit_arguments(self):
        # The stub prints argv, including spaces and quotes, and can never touch hardware.
        kit = self.root / "local kit"
        kit.mkdir()
        with zipfile.ZipFile(kit / "QcomMacos-Installer.zip", "w") as stub:
            stub.writestr("__main__.py", "import json, sys\nprint(json.dumps(sys.argv[1:]))\n")
        self.env["FLASH_ARGS"] = "--yes --location stale"
        media = "external drive/system's image.simg.xz"
        args = ["--install-dir", "local kit"]
        install = self.invoke("os-install", *args, "--media", media)
        self.assertEqual(install.splitlines()[0], "[target] radxa-q8b-macos  storage=ufs")
        self.assertEqual(json.loads(install.splitlines()[-1]),
                         ["install", "--storage", "ufs", "--transport", "edl", "--media", media, "--dry-run"])
        update = self.invoke("os-update", "--yes", "--location", "test-port", *args)
        self.assertEqual(json.loads(update.splitlines()[-1]),
                         ["update", "--storage", "ufs", "--transport", "edl", "--location", "test-port", "--yes"])
        preview = self.invoke("os-install", *args, "--commands", "--media", media)
        self.assertIn("local kit/QcomMacos-Installer.zip", shlex.split(preview))
        self.assertEqual(shlex.split(preview)[-2:], [media, "--dry-run"])

    def test_existing_installer_before_and_after_rename(self):
        directory = self.root / "existing"
        directory.mkdir()
        (directory / "Q8B-Install.zip").touch()
        args = ("update", "--install-dir", "existing", "--commands")
        self.assertIn("existing/Q8B-Install.zip", shlex.split(self.invoke(*args)))
        (directory / "QcomMacos-Installer.zip").touch()
        self.assertIn("existing/QcomMacos-Installer.zip", shlex.split(self.invoke(*args)))

    def test_nvme_device_commands_are_isolated_from_ufs_install_flags(self):
        self.env["FLASH_ARGS"] = "--yes --location stale"
        image = "disk images/board's data.simg"
        install = shlex.split(self.invoke("nvme-install", "--commands", "--data-image", image))
        self.assertEqual(install[3:5], ["scripts/40-deploy/install-nvme.py", "install"])
        self.assertEqual(install[install.index("--esp") + 1],
                         json.loads(self.invoke("plan", "--storage", "nvme", "--json"))["esp"])
        self.assertEqual(install[-3:], ["--data-image", image, "--dry-run"])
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
        for action in ("install", "update", "repair"):
            for disk in ("nvme", "ufs"):
                base = (action, "--storage", disk, "--commands")
                self.assertEqual(self.invoke(*base), self.invoke(disk + "-" + action, "--commands"))
                self.assertIn("--dry-run", self.invoke(*base))
                write = shlex.split(self.invoke(*base, "--transport", "edl", *edl, "--yes"))
                self.assertIn("--yes", write)
                self.assertIn("port", write)
                self.assertNotIn("--loader", write)
                self.assertTrue(write[3].endswith("/QcomMacos-Installer.zip"))
                self.assertEqual(write[4:9], [action, "--storage", disk, "--transport", "edl"])
                self.invoke(*base, "--transport", "edl", *tcp, success=False)
                self.invoke(*base, "--transport", "tcp", *edl, success=False)
            self.invoke(action, "--storage", "both", "--commands", success=False)
            ufs = self.invoke(action, "--storage", "ufs", "--tcp", tcp[1], "--disk",
                              "4096:67108864:" + "12" * 32, "--commands")
            self.assertIn("--transport tcp", ufs)
            self.assertIn("--media system.xz", self.invoke(action, "--storage", "nvme", "--media", "system.xz",
                                                           "--commands"))
            self.assertIn("--transport edl", self.invoke(action, "--storage", "nvme", "--yes", "--commands"))
            network = self.invoke(action, "--storage", "nvme", "--transport", "tcp", *tcp, "--commands")
            self.assertNotIn("--loader", network)
            self.assertIn("--dry-run", network)
        self.assertIn("--transport tcp", self.invoke("prepare", "--storage", "ufs", "--transport", "tcp", "--dry-run"))
        self.invoke("install", "--storage", "ufs", "--data-image", "data.simg", "--commands", success=False)
        self.invoke("update", "--storage", "nvme", "--data-image", "data.simg", "--commands", success=False)
        local = self.invoke("update", "--storage", "nvme", "--transport", "tcp", "--commands")
        self.assertIn("--dry-run", local)
        self.assertNotIn("--loader", local)
        for bad in (("--storage", "nvme", "--storage", "ufs"), ("--storage", "ufs", "--release-dir", "old"),
                    ("--storage", "nvme", "--install-dir", "kit", "--release-dir", "old"),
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
            self.assertIn("QcomMacos-Installer.zip install", cable)
            self.assertIn("--transport cable", cable)
            self.assertNotIn("--loader", cable)
            self.assertNotIn("--ram-efi", cable)
            self.invoke("update", *flags, *ram, success=False)
            self.invoke("install", *flags, *ram, "--location", "other", success=False)
            self.invoke("install", *flags, "--transport", "cable", "--ram-manifest", "wrong", success=False)
        self.assertIn("Read-only", self.invoke("ram-boot", "--attach", "--storage", "nvme"))
        self.invoke("ram-boot", "--attach", "--location", "other", success=False)
        self.invoke("ram-boot", "--attach", "--storage", "both", success=False)


if __name__ == "__main__":
    unittest.main()
