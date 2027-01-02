"""Exercise a relocated Python ZIP with small, file-backed J3 release fixtures."""
from contextlib import ExitStack, nullcontext, redirect_stdout
import errno
import hashlib
import importlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
import zipfile

SCRIPTS = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(SCRIPTS / name) for name in ("lib", "30-storage", "50-verify")] + sys.path):
    import apfs_partition as apfs
    import recovery_kit as kit
    import storage_plan as stream
    import storage_tcp as tcp
    import test_apfs_partition as partition
    from nvme_install import _revision
    from nvme_layout import NvmeLayout
    from test_nvme_tcp import Peer, msg
    from test_ufs_sparse_installer import apfs_image, system_image
    from ufs_layout import BLOCK
    builder = importlib.import_module("build-recovery-kit")


BOARD = "192.0.2.30"
PEER = "192.0.2.31"
IDENTITY = bytes(range(32))
SLICE = 6 * BLOCK


def recovery_image():
    image = bytearray(512)
    image[:2] = b"MZ"
    image[60] = 64
    image[64:70] = b"PE\0\0\x64\xaa"
    image[88:90] = b"\x0b\x02"
    image[156] = 10
    image.extend("Q8B Recovery started\0Wired install\0Wired update\0Q8B listening 54572".encode("utf-16le"))
    return bytes(image) + bytes.fromhex(builder.SYSTEM_INDEX_SHA256)


class ProductionGeometryTests(unittest.TestCase):
    def test_sn530_native_sectors_and_data_bytes(self):
        layout = NvmeLayout(512, 1_000_215_216)
        self.assertEqual(layout.data_bytes, 493_929_627_648)


class RecoveryKitTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.work = Path(stack.enter_context(tempfile.TemporaryDirectory())).resolve()
        self.source = self.work / "source"
        self.source.mkdir()
        self.out = self.work / "portable kit"
        self.system = self.source / kit.IMAGE
        self.esp = self.source / kit.ESP
        self.data = self.source / "blank.simg"
        self.efi = self.source / kit.RECOVERY
        self.efi.write_bytes(recovery_image())
        self.esp.write_bytes(b"E" * (64 * SLICE))
        self.esp.with_suffix(".json").write_text('{"local_only":"never ship this"}')
        self.system.write_bytes(system_image(15))
        sha = hashlib.sha256(self.system.read_bytes()).hexdigest()
        stack.enter_context(patch.multiple(NvmeLayout, root_blocks=15, efi_blocks=64 * SLICE // BLOCK))
        stack.enter_context(patch.multiple(stream, CHUNK=SLICE, IMAGE_SHA256=sha))
        stack.enter_context(patch.object(kit, "IMAGE_SHA256", sha))
        stack.enter_context(patch.object(builder, "IMAGE_SHA256", sha))
        stack.enter_context(patch.object(apfs, "TEMPLATE_DIGEST", partition.template_digest()))
        self.layout = NvmeLayout(512, (41 << 20) // 512 + 13)
        self.disk = f"512:{self.layout.sector_count}:{IDENTITY.hex()}"
        self.data.write_bytes(apfs_image(self.layout.data_pages))
        self.args = dict(system=self.system, esp=self.esp, recovery_efi=self.efi, data_image=self.data,
                         layout=self.layout)

        # Use the real ZIP import graph with identical miniature constants in the child.
        # No fixture switch or arbitrary module search path exists in the shipped CLI.
        overrides = {
            "apfs_partition": f"TEMPLATE_DIGEST = {apfs.TEMPLATE_DIGEST!r}",
            "shngroot": f"IMAGE_SHA256 = {sha!r}",
            "storage_plan": f"CHUNK = {SLICE}",
            "nvme_layout": f"NvmeLayout.root_blocks = 15\nNvmeLayout.efi_blocks = {NvmeLayout.efi_blocks}",
        }
        for module in builder.MODULES:
            name = module + ".py"
            text = (builder.LIB / name).read_text(encoding="utf-8")
            (self.source / name).write_text(text + "\n" + overrides.get(module, "") + "\n", encoding="utf-8")
        stack.enter_context(patch.object(builder, "LIB", self.source))
        stack.enter_context(patch.object(builder, "ROOT", self.source))
        for path in builder.LICENSES.values():
            license_file = self.source / path
            license_file.parent.mkdir(parents=True, exist_ok=True)
            license_file.write_bytes(b"license")
        self.output = stack.enter_context(redirect_stdout(io.StringIO()))
        self.socket = stack.enter_context(patch.object(tcp.socket, "socket", side_effect=AssertionError("network")))

    def build(self, **options):
        def release(system, esp):
            return {p: _revision(p) for p in (system, esp, esp.with_suffix(".json"))}

        run = subprocess.run
        with patch.object(builder, "verify_release", side_effect=release), \
                patch.object(subprocess, "run", side_effect=lambda *a, **kw: run(*a, **kw, capture_output=True)):
            builder.build(self.out, **self.args, **options)
        self.files = json.loads((self.out / kit.MANIFEST).read_bytes())["files"]

    def launch(self, *argv):
        with patch.object(sys, "argv", [str(self.out / kit.ARCHIVE), *argv]):
            kit.main(self.layout.sector_size, self.layout.sector_count, self.files)

    def test_relocated_zip_without_source_or_site_packages(self):
        self.build()
        self.assertFalse(self.system.samefile(self.out / kit.IMAGE))
        self.assertEqual({p.name for p in self.out.iterdir()}, set(builder.OUTPUTS))
        self.source.rename(self.work / "moved")
        self.out = self.out.rename(self.work / "moved kit")
        with zipfile.ZipFile(self.out / kit.ARCHIVE) as archive:
            names = {"__main__.py", *(f"{module}.py" for module in builder.MODULES),
                     *(f"licenses/{key}.txt" for key in builder.LICENSES)}
            self.assertEqual(set(archive.namelist()), names)
        for path in self.out.iterdir():
            contents = path.read_bytes()
            for secret in (b"never ship this", str(self.work).encode(), IDENTITY.hex().encode()):
                self.assertNotIn(secret, contents)
        archive_path = self.out.relative_to(self.work) / kit.ARCHIVE
        for command in (["verify"], ["install", "--dry-run"], ["update", "--dry-run", "--tcp", BOARD,
                                                               "--disk", self.disk, "--peer-ip", PEER]):
            result = subprocess.run([sys.executable, "-I", "-B", "-S", archive_path, *command],
                                    cwd=self.work, stdin=subprocess.DEVNULL, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("PASS", result.stdout)
        for line in (self.out / kit.SUMS).read_text().splitlines():
            digest, name = line.split("  ")
            self.assertEqual(digest, hashlib.sha256((self.out / name).read_bytes()).hexdigest())

    def test_only_production_recovery_and_dedicated_output(self):
        self.efi.write_bytes(recovery_image()[:-32])
        with self.assertRaisesRegex(ValueError, r"qcom_macos-recovery\.efi"):
            self.build()
        self.assertFalse(self.out.exists())
        self.efi.write_bytes(recovery_image())
        self.data.write_bytes(apfs_image(self.layout.data_pages + 1))
        with self.assertRaisesRegex(ValueError, "capacity mismatch"):
            self.build()
        self.out.mkdir()
        extra = self.out / "other.file"
        extra.write_bytes(b"user")
        with self.assertRaisesRegex(ValueError, "unrelated"):
            self.build()
        self.assertEqual(extra.read_bytes(), b"user")

    def test_cross_filesystem_copy_and_rebuild_have_identical_checksums(self):
        with patch.object(builder, "clone_system", side_effect=OSError(errno.EXDEV, "different filesystem")):
            self.build()
        self.assertFalse(self.system.samefile(self.out / kit.IMAGE))
        self.assertIn("SHNGROOT copied", self.output.getvalue())
        expected = (self.out / kit.SUMS).read_bytes()
        self.build()
        self.assertEqual((self.out / kit.SUMS).read_bytes(), expected)
        self.launch("verify")
        copied = self.out / kit.IMAGE
        self.assertFalse(self.system.samefile(copied))
        original = self.system.read_bytes()
        with copied.open("r+b") as writer:
            writer.write(b"modified")
        self.assertEqual(self.system.read_bytes(), original)

    def test_space_check_includes_all_payloads_and_preserves_previous_kit(self):
        self.build()
        before = (self.out / kit.SUMS).read_bytes()
        free = sum(path.stat().st_size for path in (self.esp, self.efi, self.data, self.system)) - 1
        with patch.object(builder, "clone_system", return_value=False), \
                patch.object(builder.shutil, "disk_usage", return_value=Mock(free=free)), \
                patch.object(builder.shutil, "copyfile", side_effect=AssertionError("insufficient space")):
            with self.assertRaisesRegex(OSError, f"Insufficient free space.*available {free}") as failure:
                self.build()
        self.assertEqual(failure.exception.errno, errno.ENOSPC)
        self.assertEqual((self.out / kit.SUMS).read_bytes(), before)
        self.launch("verify")

    def test_linux_unsupported_reflink_falls_back_to_independent_copy(self):
        import fcntl

        destination = self.work / kit.IMAGE
        with patch.object(builder.sys, "platform", "linux"), patch.object(fcntl, "FICLONE", 1, create=True), \
                patch.object(fcntl, "ioctl", side_effect=OSError(errno.EOPNOTSUPP, "no reflink")) as ioctl:
            builder.stage_system(self.system, destination, self.system.stat().st_size, False, 0)
        ioctl.assert_called_once()
        self.assertEqual(destination.read_bytes(), self.system.read_bytes())
        self.assertFalse(destination.samefile(self.system))

    def test_windows_volume_shortage_before_copy_and_during_write(self):
        with patch.object(builder.sys, "platform", "win32"), \
                patch.object(builder.shutil, "disk_usage", return_value=Mock(free=1)), \
                patch.object(builder.shutil, "copyfile", side_effect=AssertionError("insufficient space")), \
                self.assertRaisesRegex(OSError, "Insufficient free space"):
            builder.stage_system(self.system, self.work / kit.IMAGE, self.system.stat().st_size, False, 0)

        error = OSError(errno.EIO, "disk full")
        error.winerror = 112
        argv = ["build-recovery-kit.py", "--out", "kit", "--system", kit.IMAGE, "--esp", kit.ESP,
                "--recovery-efi", kit.RECOVERY, "--data-image", kit.DATA_IMAGE,
                "--sector-size", str(self.layout.sector_size), "--sector-count", str(self.layout.sector_count)]
        with patch.object(sys, "argv", argv), patch.object(builder, "build", side_effect=error), \
                patch.object(sys, "stderr", new_callable=io.StringIO) as errors, self.assertRaises(SystemExit):
            builder.main()
        self.assertIn("Output volume full", errors.getvalue())

    def test_release_validator_and_fat_allowlist(self):
        release = Mock(return_value={self.esp: _revision(self.esp)})
        with patch.object(builder.runpy, "run_path", return_value={"verify_media": release}), \
                patch.object(builder, "run_mtools", return_value="::/EFI/\n::/EFI/Q8B/Q8BStart.efi\n") as listing:
            builder.verify_release(self.system, self.esp)
            release.assert_called_once_with(self.system, self.esp, full_hash=False)
            listing.return_value += "::/EFI/Q8B/PRIVATE.LOG\n"
            with self.assertRaisesRegex(ValueError, "Unexpected files"):
                builder.verify_release(self.system, self.esp)

    def test_failed_dry_run_preserves_previous_kit(self):
        self.build(copy_system=True)
        self.assertFalse(self.system.samefile(self.out / kit.IMAGE))
        before = (self.out / kit.SUMS).read_bytes()
        self.system.write_bytes(bytes(self.system.stat().st_size))
        with self.assertRaises(subprocess.CalledProcessError) as failure:
            self.build()
        self.assertIn(b"SHNGROOT", failure.exception.stderr)
        self.system.write_bytes(system_image(15))
        self.data.write_bytes(self.data.read_bytes()[:-1])
        with self.assertRaises(subprocess.CalledProcessError) as failure:
            self.build()
        self.assertIn(b"APFS", failure.exception.stderr)
        self.assertEqual((self.out / kit.SUMS).read_bytes(), before)
        self.launch("verify")

    def test_missing_swapped_or_corrupt_inputs_rejected_before_connection(self):
        self.build()
        args = ["--tcp", BOARD, "--disk", self.disk, "--yes"]
        with patch("builtins.input", side_effect=AssertionError("confirmation")), \
                patch.object(sys, "stderr", new_callable=io.StringIO) as errors:
            for name in builder.OUTPUTS:
                original = self.out / name
                saved = original.rename(self.work / name)
                if name == kit.RECOVERY:
                    with self.assertRaises(SystemExit):
                        self.launch("install", *args)
                    self.assertIn(name, errors.getvalue())
                content = saved.read_bytes()
                original.write_bytes(content[:-1] + bytes([content[-1] ^ 1]))
                for action in ("install", "update"):
                    with self.subTest(name=name, action=action), self.assertRaises(SystemExit):
                        self.launch(action, *args)
                saved.replace(original)
            self.socket.assert_not_called()

    def test_exact_geometry_identity_and_dry_run(self):
        self.build()
        for action in ("install", "update"):
            self.launch(action, "--dry-run", "--tcp", BOARD, "--disk", self.disk)
            self.launch(action)
        count = self.layout.sector_count
        self.assertEqual(self.layout.data_bytes, NvmeLayout(512, count + 1).data_bytes)
        with patch.object(sys, "stderr", io.StringIO()):
            for args in (["--yes"], ["--yes", "--dry-run"], ["--tcp", BOARD], ["--peer-ip", PEER],
                         ["--tcp", BOARD, "--disk", f"512:{count + 1}:{IDENTITY.hex()}"],
                         ["--tcp", BOARD, "--disk", f"512:{count}:" + "0" * 64],
                         ["--tcp", BOARD, "--disk", self.disk, "--peer-ip", BOARD]):
                with self.subTest(args=args), self.assertRaises(SystemExit):
                    self.launch("install", *args)
        with patch.object(sys, "stderr", new_callable=io.StringIO) as errors, self.assertRaises(SystemExit):
            self.launch("update", "--yes", "--tcp", BOARD, "--disk", "512:1:abc")
        self.assertIn(kit.RECOVERY, errors.getvalue())
        self.socket.assert_not_called()

    def test_cancel_and_change_after_approval(self):
        self.build()
        with patch.object(sys, "stderr", io.StringIO()):
            for action, reply in (("install", "UPDATE EFI"), ("update", "ERASE J3")):
                with patch("builtins.input", return_value=reply), self.assertRaises(SystemExit):
                    self.launch(action, "--yes", "--tcp", BOARD, "--disk", self.disk)

            def change(_):
                (self.out / kit.MANIFEST).write_bytes(b"changed")
                return "UPDATE EFI"

            with patch("builtins.input", side_effect=change), self.assertRaises(SystemExit):
                self.launch("update", "--yes", "--tcp", BOARD, "--disk", self.disk)
        self.socket.assert_not_called()

    def test_menu_and_tcp_handshake_preserve_efi_only_update(self):
        self.build()
        for action, confirmation in (("install", "ERASE J3"), ("update", "UPDATE EFI")):
            update = action == "update"
            plan = stream.build_plan(self.layout, IDENTITY, self.out / kit.IMAGE, self.out / kit.ESP,
                                     None if update else self.out / kit.DATA_IMAGE, update=update,
                                     verified_inputs={path: _revision(path) for path in self.out.iterdir()})
            if update:
                self.assertTrue(all(r.op == stream.CHECK for r in plan.records[:plan.commit]))
                self.assertEqual(len(plan.records) - plan.commit, 64)
            digest = hashlib.sha256(plan.manifest).digest()
            count = len(plan.records)
            requested = plan.commit if update else 0
            payload = plan.payload(requested)
            replies = [msg("S", i) for i in range(count)]
            replies[requested] = msg("D", requested) + msg("V", requested)
            peer = Peer(msg("H", 1) + IDENTITY + digest + b"".join(replies)
                        + msg("R", count) + msg("F", count) + tcp.TOTAL.pack(len(payload)))
            route = Mock()
            route.getsockname.return_value = ("192.0.2.10", 1234)
            connection = Mock(recv=peer.recv, sendall=peer.sendall)
            with patch.object(tcp.socket, "socket", return_value=nullcontext(route)), \
                    patch.object(tcp, "_connect", return_value=nullcontext(connection)) as connect, \
                    patch("builtins.input", side_effect=[confirmation, ""]):
                self.launch(action, "--yes", "--tcp", BOARD, "--disk", self.disk, "--peer-ip", PEER)
            connect.assert_called_once_with(BOARD, "192.0.2.10")
            self.assertEqual(peer.received, [tcp.LENGTH.pack(len(plan.manifest)) + plan.manifest, payload, digest])
            self.assertEqual(payload, (self.esp if update else self.system).read_bytes()[:SLICE])
            self.assertIn(f"Select Wired {action}", self.output.getvalue())
            self.assertIn(PEER, self.output.getvalue())
            self.assertIn(digest.hex(), self.output.getvalue())
            self.assertNotIn("UEFI Shell", self.output.getvalue())


if __name__ == "__main__":
    unittest.main()
