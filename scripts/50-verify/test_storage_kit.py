"""Exercise the portable installer without a board, platform SDK or access to USB."""
from contextlib import redirect_stdout
import hashlib
import importlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

SCRIPTS = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(SCRIPTS / "lib"), str(SCRIPTS / "30-storage"), *sys.path]):
    import cable_fastboot
    import installer_tools
    import storage_edl
    import storage_kit as kit
    from recovery_content import SystemReader
    builder = importlib.import_module("build-storage-kit")
    SYSTEM_RECIPE = builder.system_recipe("26C5035r")


class KitTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.cache = self.root / "cache"
        self.enterContext(patch.dict(os.environ, QCOM_MACOS_CACHE_DIR=str(self.cache), QCOM_MACOS_SYSTEM_URL=""))
        self.report = self.enterContext(redirect_stdout(io.StringIO()))
        self.archive = self.root / kit.KIT
        self.esp = b"clean EFI"
        self.system_data = b"System"
        self.index = hashlib.sha256(self.system_data).digest()
        self.pins = {name: hashlib.sha256(name.encode()).hexdigest() for name in kit.TOOL_PINS}
        self.enterContext(patch.multiple(kit, ESP_BYTES=len(self.esp), TOOL_PINS=self.pins,
                                         SYSTEM_INDEX=hashlib.sha256(self.index).hexdigest()))
        self.contents = {"esp.img": self.esp, kit.INDEX: self.index, kit.HANDOFF: b"boot delta",
                         "esp.json": json.dumps(dict(sha256=hashlib.sha256(self.esp).hexdigest())).encode(),
                         kit.RECEIVER: b"receiver", kit.RECOVERY_EFI: b"recovery",
                         **{name: name.encode() for name in self.pins}}
        for tool, targets in (("ipsw", installer_tools.IPSW_TARGETS), ("fastboot", installer_tools.FASTBOOT_TARGETS)):
            for target in targets:
                self.contents[installer_tools.member(tool, target)] = f"{tool}-{target}".encode()
            self.contents[f"licenses/{tool}/LICENSE"] = b"license"
        self.contents["licenses/fastboot/NOTICE"] = b"notice"
        self.info = dict(format=kit.FORMAT, board="RadxaQ8B", reset_sha256="cd" * 32,
                         storage=list(kit.MEDIA), transports=["tcp", "edl", "cable"],
                         host_tools=dict(ipsw="1", fastboot="2"),
                         layout_version=3, system_build="26C5035r", data_mode="on-board",
                         system=SYSTEM_RECIPE,
                         sha256={name: hashlib.sha256(data).hexdigest() for name, data in self.contents.items()})

    def bundle(self):
        with zipfile.ZipFile(self.archive, "w") as archive:
            archive.writestr("release.json", json.dumps(self.info))
            for name, data in self.contents.items():
                archive.writestr(name, data)

    def invoke(self, *words):
        kit.run(self.archive, kit.arguments(list(words)))

    def install_fixture(self, *, tty=True):
        self.bundle()
        cached = kit.installer_system.image_path(self.info)
        cached.parent.mkdir()

        def prepare(source, info, **kwargs):
            if isinstance(source, Path):
                return source
            cached.write_bytes(self.system_data)
            return cached

        self.enterContext(patch.object(kit.installer_system, "prepare", prepare))
        self.enterContext(patch.object(kit, "SystemReader", lambda path: SystemReader(path, size=len(self.system_data))))
        self.enterContext(patch.object(kit, "materialize"))
        self.enterContext(patch.object(sys.stdin, "isatty", return_value=tty))
        self.enterContext(patch.object(self.report, "isatty", return_value=tty))
        return cached

    def test_verify_distinguishes_a_standalone_pyz_from_empty_disk_media(self):
        self.bundle()
        with redirect_stdout(io.StringIO()) as report, patch.object(kit, "export_reset") as extract:
            self.invoke("verify")
        self.assertEqual(extract.call_args.kwargs["expected"], self.info["reset_sha256"])
        self.assertIn("安装器和 Apple 系统来源清单", report.getvalue())
        self.assertIn("ipsw 1、fastboot 2", report.getvalue())
        self.assertFalse(self.cache.exists())

    def test_verify_covers_tools_for_other_hosts_without_executing_them(self):
        self.contents["tools/windows-arm64/ipsw.exe"] = b"corrupt"
        self.bundle()
        with patch.object(kit, "export_reset"), patch.object(kit.HostTools, "executable") as exe, \
                self.assertRaisesRegex(ValueError, "digest mismatch: tools/windows-arm64/ipsw.exe"):
            self.invoke("verify")
        exe.assert_not_called()

    def test_select_native_ipsw_and_fastboot_independently_of_the_board(self):
        self.bundle()
        for system, machine, target, fastboot in (
                ("darwin", "arm64", "macos-arm64", "macos-universal2"),
                ("linux", "aarch64", "linux-arm64", "linux-arm64"),
                ("linux", "x86_64", "linux-x64", "linux-x64"),
                ("win32", "AMD64", "windows-x64", None),
                ("win32", "ARM64", "windows-arm64", None)):
            with self.subTest(host=target), tempfile.TemporaryDirectory() as folder, \
                    patch.object(sys, "platform", system), \
                    patch.object(installer_tools.platform, "machine", return_value=machine), \
                    zipfile.ZipFile(self.archive) as archive:
                tools = kit.HostTools(archive, Path(folder), self.info)
                path = tools.executable("ipsw")
                self.assertEqual(path.name, "ipsw.exe" if system == "win32" else "ipsw")
                self.assertEqual(path.read_bytes(), f"ipsw-{target}".encode())
                self.assertEqual(list(path.parent.iterdir()), [path])
                if fastboot:
                    self.assertEqual(tools.executable("fastboot").read_bytes(), f"fastboot-{fastboot}".encode())

    def test_tcp_package_includes_only_system_tools(self):
        self.info["transports"] = ["tcp"]
        self.info["host_tools"].pop("fastboot")
        for path in list(self.contents):
            if "fastboot" in path or path in self.pins:
                del self.contents[path]
                del self.info["sha256"][path]
        self.bundle()
        with patch.object(kit, "export_reset"):
            self.invoke("verify")

    def test_cable_uses_bundled_fastboot_before_bootstrap_and_through_transfer(self):
        self.bundle()
        events = []

        def version(client, command, **kwargs):
            path, = client
            self.assertTrue(path.is_absolute())
            self.assertEqual(path.read_bytes(), b"fastboot-linux-arm64")
            self.assertEqual(command, "--version")
            self.assertFalse((path.parent / "ipsw").exists())
            events.append(path)

        with patch.object(installer_tools, "host", return_value=("linux", "arm64")), \
                patch.dict(os.environ, PATH="", FASTBOOT_BIN="other"), \
                patch.object(kit, "_system"), patch.object(kit, "_edl_tool"), patch.object(kit, "materialize"), \
                patch.object(cable_fastboot, "_run", side_effect=version), \
                patch.object(storage_edl, "bootstrap", side_effect=lambda *a, **kw: events.append("bootstrap")), \
                patch.object(cable_fastboot, "transfer", side_effect=lambda *a, **kw: events.append(kw["fastboot"])):
            self.invoke("install", "--storage", "ufs", "--transport", "cable", "--yes")
        path = events[0]
        self.assertEqual(events, [path, "bootstrap", path])
        self.assertFalse(path.exists())

    def test_damaged_fastboot_stops_before_edl_writes(self):
        self.contents["tools/macos-universal2/fastboot"] = b"damaged"
        self.bundle()
        with patch.object(installer_tools, "host", return_value=("macos", "arm64")), \
                patch.object(kit, "_system"), patch.object(kit, "_edl_tool"), patch.object(kit, "materialize"), \
                patch.object(storage_edl, "bootstrap") as write, self.assertRaisesRegex(ValueError, "digest mismatch"):
            self.invoke("install", "--storage", "nvme", "--transport", "cable", "--yes")
        write.assert_not_called()

    def test_maintenance_uses_clean_efi_without_media_or_first_boot(self):
        del self.contents[kit.HANDOFF]
        self.bundle()

        def deploy(storage, action, **kwargs):
            self.assertEqual(kwargs["esp"].read_bytes(), self.esp)
            self.assertEqual(kwargs["digests"], self.index)
            self.assertIsNone(kwargs["system"])
            return dict(written_bytes=len(self.esp), read_bytes=0)

        with patch.object(kit, "_edl_tool", return_value=self.root / "edl"), \
                patch.object(storage_edl, "deploy", side_effect=deploy) as call:
            for storage in kit.MEDIA:
                for action in ("update", "repair"):
                    for transport in ("edl", "cable"):
                        self.invoke(action, "--storage", storage, "--transport", transport, "--yes")
                        self.assertEqual(call.call_args.args, (storage, action))

    def test_only_edl_can_explicitly_reuse_the_installed_system(self):
        self.bundle()
        with patch.object(kit, "materialize") as stage, patch.object(kit, "_usb") as usb:
            for transport in ("cable", "tcp"):
                with self.assertRaisesRegex(ValueError, "installed"):
                    self.invoke("install", "--storage", "ufs", "--transport", transport, "--source", "installed")
            with self.assertRaises(FileNotFoundError):
                self.invoke("install", "--storage", "ufs", "--media", str(self.root / "missing.ipsw"), "--yes")
            stage.assert_not_called()
            self.invoke("install", "--storage", "ufs", "--source", "installed", "--yes")
            self.assertIsNone(stage.call_args.kwargs["session"])
            self.assertIsNone(usb.call_args.args[2])

    def test_preview_only_describes_the_source_and_validates_the_disk(self):
        self.bundle()
        with patch.object(kit.installer_system, "prepare") as prepare, patch.object(kit, "_unpack") as unpack, \
                redirect_stdout(io.StringIO()) as report:
            self.invoke("install", "--storage", "ufs", "--dry-run")
            self.invoke("install", "--storage", "nvme", "--transport", "cable", "--source", "apple")
            self.invoke("install", "--storage", "ufs", "--tcp", "192.0.2.4", "--disk", "4096:16777239:" + "ab" * 32)
            self.assertIn("Apple IPSW", report.getvalue())
            self.assertIn("backup GPT LBA=16777238", report.getvalue())
            with self.assertRaisesRegex(ValueError, "disk"):
                self.invoke("install", "--storage", "nvme", "--tcp", "192.0.2.4", "--disk", "wrong")
            prepare.assert_not_called()
            unpack.assert_not_called()
        self.assertFalse(self.cache.exists())

    def test_wizard_prepares_apple_system_before_requesting_usb(self):
        self.info["transports"] = ["cable"]
        self.bundle()
        events = []

        def prepare(source, info, **kwargs):
            self.assertEqual(source, info["system"]["ipsw"]["url"])
            events.append("prepare")
            return self.root / "prepared.img"

        def discover():
            events.append("discover")
            return dict(edl=["0x01230000"], usb=[], warnings=[])

        with patch("builtins.input", side_effect=["1", "1", "1", "1", "y"]), \
                patch.object(kit.sys, "platform", "linux"), patch.object(kit.installer_system, "prepare", prepare), \
                patch.object(kit.installer_ui, "discover", discover), patch.object(kit, "SystemReader") as reader, \
                patch.object(kit, "materialize"), patch.object(kit, "_usb") as usb:
            kit.run(self.archive, None)
            self.assertEqual(events, ["prepare", "discover"])
            reader.assert_called_once_with(self.root / "prepared.img")
            self.assertIs(usb.call_args.args[2], reader.return_value)
            self.assertTrue(usb.call_args.args[0].yes)
            self.assertEqual(usb.call_args.args[0].location, "0x01230000")

    def test_install_yes_requires_separate_consent_to_remove_the_cache(self):
        cached = self.install_fixture()
        for answer, remove in (("y", True), ("yes", True), ("是", True), ("", False), ("n", False),
                               ("yes please", False), (KeyboardInterrupt, False), (EOFError, False)):
            self.report.seek(0)
            self.report.truncate()
            with self.subTest(answer=answer), patch.object(kit, "_usb") as usb, \
                    patch("builtins.input", side_effect=[answer]) as prompt:
                self.invoke("install", "--storage", "ufs", "--source", "apple", "--yes")
                usb.assert_called_once()
                prompt.assert_called_once()
                output = self.report.getvalue()
                self.assertLess(output.index("传输完成"), output.index(str(cached)))
                self.assertIn(f"{len(self.system_data)} B", output)
                self.assertEqual(cached.exists(), not remove)

    def test_wizard_can_remove_the_reused_cache_after_tcp_install(self):
        self.info["transports"] = ["tcp"]
        cached = self.install_fixture()
        cached.write_bytes(self.system_data)
        answers = ["1", "2", "1", "1", "192.0.2.4", "512:1000215216:" + "12" * 32, "", "y", "是"]
        with patch("builtins.input", side_effect=answers) as prompt, patch.object(kit, "_tcp") as tcp:
            kit.run(self.archive, None)
        self.assertEqual(tcp.call_args.args[2].source, cached)
        self.assertEqual(prompt.call_count, len(answers))
        self.assertFalse(cached.exists())

    def test_noninteractive_install_reports_and_keeps_the_cache(self):
        cached = self.install_fixture(tty=False)
        with patch.object(kit, "_usb"), patch("builtins.input") as prompt:
            self.invoke("install", "--storage", "ufs", "--yes")
        prompt.assert_not_called()
        self.assertIn(str(cached), self.report.getvalue())
        self.assertIn("保留", self.report.getvalue())
        self.assertEqual(cached.read_bytes(), self.system_data)

    def test_cache_cleanup_requires_a_successful_install_using_that_cache(self):
        cached = self.install_fixture()
        original = self.root / cached.name
        with patch.object(kit, "_usb") as usb, patch("builtins.input", return_value="y") as prompt:
            self.invoke("download")
            original.write_bytes(cached.read_bytes())
            self.invoke("install", "--storage", "ufs", "--source", "apple", "--dry-run")
            self.invoke("install", "--storage", "ufs", "--source", "installed", "--yes")
            self.invoke("install", "--storage", "ufs", "--media", str(original), "--yes")
            self.assertEqual(usb.call_args.args[2].source, original)
            self.invoke("install", "--storage", "ufs", "--source", str(cached), "--yes")
            self.invoke("install", "--storage", "ufs", "--media", str(cached), "--yes")
            self.assertEqual(cached.read_bytes(), self.system_data)
            usb.side_effect = RuntimeError("transfer failed")
            with self.assertRaisesRegex(RuntimeError, "transfer failed"):
                self.invoke("install", "--storage", "ufs", "--yes")
        prompt.assert_not_called()
        self.assertEqual(original.read_bytes(), self.system_data)
        self.assertEqual(cached.read_bytes(), self.system_data)

    def test_cache_replaced_while_prompting_is_kept(self):
        cached = self.install_fixture()

        def replace_before_confirming(prompt):
            replacement = self.cache / "new.img"
            replacement.write_bytes(b"Reused")
            replacement.replace(cached)
            return "y"

        with patch.object(kit, "_usb"), patch("builtins.input", side_effect=replace_before_confirming):
            self.invoke("install", "--storage", "ufs", "--yes")
        self.assertIn("已变更", self.report.getvalue())
        self.assertEqual(cached.read_bytes(), b"Reused")

    def test_cache_delete_error_keeps_install_successful(self):
        cached = self.install_fixture()
        with patch.object(kit, "_usb"), patch("builtins.input", return_value="y"), \
                patch.object(kit.installer_system, "remove_cached_image", side_effect=PermissionError("read only")), \
                patch.object(sys, "argv", [str(self.archive)]):
            self.assertEqual(kit.main(["install", "--storage", "ufs", "--yes"]), 0)
        self.assertIn("清理失败", self.report.getvalue())
        self.assertEqual(cached.read_bytes(), self.system_data)

    def test_wrong_index_or_changed_efi_fails_before_transport(self):
        self.contents[kit.INDEX] = bytes(len(self.index))
        self.bundle()
        with patch.object(kit, "_usb") as usb:
            with self.assertRaisesRegex(ValueError, "SYSTEM.IDX"):
                self.invoke("repair", "--storage", "ufs", "--yes")
            self.contents[kit.INDEX] = self.index
            self.contents["esp.img"] = bytes(len(self.esp))
            self.bundle()
            with self.assertRaisesRegex(ValueError, "esp.img"):
                self.invoke("install", "--storage", "nvme", "--yes")
            usb.assert_not_called()

    def test_tcp_plan_gets_exact_geometry_before_any_connection(self):
        self.bundle()
        with patch.object(kit, "build_storage_plan") as plan, patch.object(kit, "transfer") as network:
            for storage, sector, count in (("ufs", 4096, 16_777_239), ("nvme", 512, 1_000_215_216)):
                self.invoke("repair", "--storage", storage, "--tcp", "192.0.2.34",
                            "--disk", f"{sector}:{count}:" + "ab" * 32)
                layout, fingerprint = plan.call_args.args
                self.assertEqual((layout.medium.lower(), layout.backup_header_native_lba), (storage, count - 1))
                self.assertEqual(fingerprint, bytes.fromhex("ab" * 32))
                self.assertIsNone(plan.call_args.kwargs["system"])
            network.assert_not_called()

    def test_cable_streams_prepared_system_from_an_interrupted_batch(self):
        source = self.root / "system.img"
        piece = 4096
        raw = b"A" * piece + bytes(piece) + b"C" * piece
        source.write_bytes(raw)
        sha = hashlib.sha256(raw).hexdigest()
        reader = SystemReader(source, size=len(raw), expected_sha256=sha)
        table = self.root / kit.INDEX
        table.write_bytes(b"".join(hashlib.sha256(raw[n:n + piece]).digest() for n in range(0, len(raw), piece)))
        sent = []

        def flash(_, files):
            sent.extend((name, path.read_bytes()) for name, path in files)

        with patch.multiple(cable_fastboot, CHUNK=piece, COUNT=3, SYSTEM_SIZE=len(raw)), \
                patch.object(cable_fastboot, "_connect"), patch.object(cable_fastboot, "_expect"), \
                patch.object(cable_fastboot, "_get", return_value="1"), \
                patch.object(cable_fastboot, "_flash", side_effect=flash), patch.object(cable_fastboot, "_run"):
            cable_fastboot.transfer(reader, table, storage="ufs", session="03" * 16)
        self.assertEqual(sent, [("q8b-0001", bytes(piece)), ("q8b-0002", b"C" * piece)])

    def test_reset_prepares_onboard_recovery_without_system_or_install_mode(self):
        self.bundle()
        for storage in kit.MEDIA:
            with self.subTest(storage=storage), patch.object(kit, "materialize") as prepare, \
                    patch.object(kit, "_edl_tool"), patch.object(storage_edl, "deploy") as deploy:
                deploy.return_value = dict(written_bytes=1, read_bytes=2)
                self.invoke("reset", "--storage", storage, "--yes")
                self.assertIsNone(prepare.call_args.kwargs["session"])
                self.assertEqual(deploy.call_args.args, (storage, "reset"))
                self.assertIsNone(deploy.call_args.kwargs["system"])
                self.assertEqual(deploy.call_args.kwargs["esp"], prepare.call_args.args[2])

    def test_export_reuses_the_pinned_tool(self):
        self.bundle()
        dest = self.root / "tools"
        self.invoke("export", "receiver", "--output", str(dest))
        self.assertEqual((dest / kit.RECEIVER).read_bytes(), b"receiver")
        self.contents[kit.RECEIVER] = b"changed"
        self.bundle()
        with self.assertRaisesRegex(ValueError, "digest mismatch"):
            self.invoke("export", "receiver", "--output", str(dest))
        self.assertEqual((dest / kit.RECEIVER).read_bytes(), b"receiver")

    def test_download_does_not_unpack_efi_or_discover_targets(self):
        self.bundle()
        with patch.object(kit.installer_system, "prepare") as get, patch.object(kit, "_unpack") as unpack:
            self.invoke("download")
            self.assertEqual(get.call_args.args[0], self.info["system"]["ipsw"]["url"])
            self.assertEqual(get.call_args.kwargs["output"], self.cache)
            self.invoke("download", "--source", "original.ipsw", "--output", "chosen")
            self.assertEqual(get.call_args.args[0], Path("original.ipsw"))
            self.assertEqual(get.call_args.kwargs["output"], Path("chosen"))
            unpack.assert_not_called()

    def test_publisher_records_only_stable_public_download_paths(self):
        apple = self.info["system"]["ipsw"]["url"]
        self.assertEqual(builder.published_url(apple), apple)
        for bad in (apple + "?query=1", "file:///local.ipsw", "https://name@apple.com/a.ipsw",
                    "https://example.invalid/test.ipsw", "https://updates.cdn-apple.com/path"):
            with self.assertRaises(ValueError):
                builder.published_url(bad)

    def test_interactive_usb_selects_one_confirmed_disk(self):
        self.bundle()
        disk = kit.recovery_usb.Disk("disk81", "USB", "demo", 40 << 30, ("port",))
        with patch.object(kit.recovery_usb, "open_release") as opened, \
                patch.object(kit.recovery_usb, "inventory", return_value=[disk]), \
                patch.object(kit.recovery_usb, "deploy") as deploy, patch("builtins.input", side_effect=["1", "y"]):
            release = opened.return_value.__enter__.return_value
            release.metadata = dict(kind="rescue", image="repair.img", bytes=128, sha256="34" * 32)
            self.invoke("usb", "repair", "--release", str(self.root), "--interactive")
            deploy.assert_called_once_with(release, write=True, target=disk.name, confirm_id=disk.identity(release),
                                           confirm_bytes=disk.capacity)
            deploy.reset_mock()
            with self.assertRaisesRegex(ValueError, "用途"):
                self.invoke("usb", "install", "--release", str(self.root), "--interactive")
            deploy.assert_not_called()

    def test_wizard_reuses_explicit_storage_and_excludes_unavailable_transports(self):
        self.info["transports"] = ["tcp"]
        self.bundle()
        disk = "512:1000215216:" + "12" * 32
        with patch("builtins.input", side_effect=["2", "2", "1", "192.0.2.4", disk, "", "y"]), \
                patch.object(kit, "_tcp") as tcp:
            kit.run(self.archive, None)
        args = tcp.call_args.args[0]
        self.assertEqual((args.action, args.storage, args.transport, args.disk, args.yes),
                         ("update", "nvme", "tcp", disk, True))

    def test_user_cancellation_stops_before_any_transport(self):
        with patch("builtins.input", side_effect=["4", "1", "1", "192.0.2.2", "disk", "", "n"]), \
                patch.object(kit, "_tcp") as tcp:
            self.info["transports"] = ["tcp"]
            self.bundle()
            with self.assertRaises(EOFError):
                kit.run(self.archive, None)
            tcp.assert_not_called()


if __name__ == "__main__":
    unittest.main()
