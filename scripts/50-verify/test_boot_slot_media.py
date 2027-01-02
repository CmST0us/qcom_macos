"""在文件后端核对 Q8BSLOT1、QBS1 和双槽 FAT。EFI 与 USB 均为显式模拟夹具。"""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "scripts/lib"), str(Path(__file__).resolve().parent)]
import boot_slot_media as media  # noqa: E402
import test_resident_release_verify as resident  # noqa: E402
from shngroot import IMAGE_SHA256  # noqa: E402


def simulated_manager():
    data = resident.efi_fixture(bytes(64))
    struct.pack_into("<H", data, 64 + 92, 10)
    return data + "SLOT0.BIN\0SLOT1.BIN\0".encode("utf-16le")


class BootSlotMedia(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(work.cleanup)
        cls.root = Path(work.name)
        # 正式 ESP 夹具已有 q8b-boot，双槽内核还需 q8b-slot。
        fixture = resident.Release()
        fixture.release = cls.root / "source"
        policy = resident.release_verify.policy
        with patch.object(policy, "NVME_MARKERS", (*policy.NVME_MARKERS, b"q8b-slot\0")):
            cls.esp, pins = fixture.build_resident_esp("auto")
        cls.enterClassContext(patch.dict(media.VERIFIER["USB_BLOBS"], pins))
        cls.manager = cls.root / "simulated-manager.efi"
        cls.manager.write_bytes(simulated_manager())

    def setUp(self):
        self.out = Path(self.enterContext(tempfile.TemporaryDirectory(dir=self.root)))

    def test_raw_slot_and_initial_esp(self):
        slot = self.out / "SLOT1.BIN"
        release = (1 << 64) - 1
        info = media.build_slot(self.esp, slot, release=release)
        self.assertEqual(slot.stat().st_size, 192 << 20)
        self.assertEqual(info["sha256"], media.sha256_file(slot))
        with slot.open("rb") as stream:
            header = stream.read(4096)
            self.assertEqual(struct.unpack_from("<8sIIQ32sII", header),
                             (b"Q8BSLOT1", 1, 4096, release, bytes.fromhex(IMAGE_SHA256), 7, 0))
            self.assertFalse(any(header[64 + 7 * 48:]))
            files = ("Q8B/kernel.macho", "Q8B/kernel.macho.adt", "Q8B/kernel.macho.vroot",
                     "Q8B/kernel.macho.trustcache", "Q8B/kernel.macho.gpuaddon", "Q8B/BOOT_ARGS.TXT",
                     "UniXNU/Drivers/DarwinBoot.efi")
            for index, name in enumerate(files):
                original = media.edl.read_efi_file(self.esp, name)
                record = struct.unpack_from("<QQ32s", header, 64 + 48 * index)
                self.assertEqual(record, (stream.tell(), len(original), hashlib.sha256(original).digest()))
                self.assertEqual(stream.read(len(original)), original)
                self.assertFalse(any(stream.read(-len(original) % 4096)))
            self.assertEqual(stream.tell(), info["used_bytes"])
            for block in iter(lambda: stream.read(1 << 20), b""):
                self.assertTrue(block == bytes(len(block)))

        image = self.out / "esp.img"
        result = media.build_slot_esp(self.esp, self.manager, image, release=release)
        self.assertEqual(result["slot"], info)
        self.assertEqual(image.stat().st_size, 512 << 20)
        self.assertEqual(result["sha256"], media.sha256_file(image))
        offsets = result["offsets"]
        public = {"Q8B/Q8BFastboot.efi", "Q8B/usb.efi", "Q8B/usb.dtb", "Q8B/usb.cpio.gz",
                  "Q8B/NVME-LICENSE.TXT", "Q8B/AUTO_BOOT.FLAG"}
        managers = {"BOOT/BOOTAA64.EFI", "Q8B/Q8BStart.efi"}
        expected = {"EFI/" + name for name in public | managers} | set(media.SLOTS + media.STATES)
        self.assertEqual(set(offsets), expected)
        listing = media.run_mtools(["mdir", "-a", "-b", "-/", "-i", str(image), "::/"])
        self.assertEqual({line[3:] for line in listing.splitlines() if not line.endswith("/")}, expected)
        for name in managers:
            self.assertEqual(media.edl.read_efi_file(image, name), self.manager.read_bytes())
        for name in public:
            self.assertEqual(media.edl.read_efi_file(image, name), media.edl.read_efi_file(self.esp, name))
        attr = media.run_mtools(["mattrib", "-i", str(image), "::/EFI/Q8B/AUTO_BOOT.FLAG"])
        self.assertIn("R", attr.partition("::")[0])
        with image.open("rb") as stream:
            bpb = stream.read(512)
            self.assertEqual(struct.unpack_from("<HBHB", bpb, 11), (512, 8, 32, 2))
            # Independent media for the same release must carry identical
            # BOOT.IDX bytes, even when assembled at different wall times.
            stream.seek(32 * 512 + 2 * 1024 * 512)
            entries = stream.read(4 * 4096)
            ordinary = 0
            for start in range(0, len(entries), 32):
                if entries[start] in (0, 0xe5) or entries[start + 11] == 0x0f:
                    continue
                ordinary += 1
                self.assertEqual(struct.unpack_from("<BHHH", entries, start + 13), (0, 0, 0x21, 0x21))
                self.assertEqual(struct.unpack_from("<HH", entries, start + 22), (0, 0x21))
            self.assertGreater(ordinary, len(expected))
            self.assertEqual(struct.unpack_from("<II", bpb, 32), (1 << 20, 1024))
            self.assertEqual([offsets[name] for name in media.SLOTS + media.STATES],
                             [1081344, 202407936, 403734528, 403738624])
            self.assertTrue(all(offset % 4096 == 0 for offset in offsets.values()))
            stream.seek(offsets[media.SLOTS[0]])
            with slot.open("rb") as source:
                for block in iter(lambda: source.read(1 << 20), b""):
                    self.assertTrue(stream.read(len(block)) == block)
            self.assertEqual(stream.tell(), offsets[media.SLOTS[1]])
            for _ in range(192):
                self.assertTrue(stream.read(1 << 20) == bytes(1 << 20))
            self.assertEqual(stream.read(8192), bytes(8192))
            self.assertEqual(result["free_bytes"], (512 << 20) - max(offsets.values()) - 4096)

    def test_c_extent_probe_and_explicit_binding_match(self):
        loader = ROOT / "firmware/loader"
        seed = self.out / "seed"
        # 用板端探测得到的偏移读取槽头，再由生产 C 实现生成整页已知答案。
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", loader,
                        loader / "boot_slots.c", loader / "slot_extents.c", "-x", "c", "-", "-o", seed],
                       check=True, input=br"""
#include <stdio.h>
#include <string.h>
#include "slot_format.h"
#include "slot_extents.h"
static int read_sectors(void *file, uint32_t sector, uint32_t count, void *data) {
    return fseek(file, sector * 512L, SEEK_SET) == 0 && fread(data, 512, count, file) == count;
}
int main(int argc, char **argv) {
    static struct qcom_macos_slot_extent_work work;
    struct qcom_macos_slot_extents positions;
    FILE *esp = argc == 2 ? fopen(argv[1], "rb") : NULL;
    if (!esp || !qcom_macos_slot_extents_probe(read_sectors, esp, QCOM_MACOS_SLOT_ESP_BYTES, &work, &positions)) return 3;
    struct qcom_macos_slot_binding binding = {.device = {1}, .disk = {2}, .installation = 3, .log_first_4k = 4};
    struct qcom_macos_slot_header header;
    struct qcom_macos_slot_page page;
    struct qcom_macos_slot_payload payload;
    if (sizeof header != 4096 || fseek(esp, positions.payload[0], SEEK_SET) ||
        fread(&header, sizeof header, 1, esp) != 1 || fclose(esp) ||
        memcmp(header.magic, QCOM_MACOS_SLOT_MAGIC, 8) || memcmp(header.build, qcom_macos_slot_build, 32) ||
        header.version != 1 || header.count != QCOM_MACOS_SLOT_COUNT || header.header_bytes != sizeof header ||
        header.entries[QCOM_MACOS_SLOT_KERNEL].offset != sizeof header ||
        fread(payload.sha256, 32, 1, stdin) != 1) return 1;
    payload.release = header.release;
    memcpy(payload.build, header.build, 32);
    memcpy(binding.build, header.build, 32);
    if (!qcom_macos_slots_seed(&page, &binding, QCOM_MACOS_SLOT_A, &payload)) return 2;
    return fwrite(&positions, sizeof positions, 1, stdout) != 1 || fwrite(&page, sizeof page, 1, stdout) != 1;
}
""")
        binding = media.TestBinding(b"\1" + bytes(31), b"\2" + bytes(31), 3, 4)
        image = self.out / "bound.img"
        result = media.build_slot_esp(self.esp, self.manager, image, release=5, test_binding=binding)
        reply = subprocess.check_output([seed, image], input=bytes.fromhex(result["slot"]["sha256"]))
        self.assertEqual(struct.unpack_from("<4Q", reply),
                         tuple(result["offsets"][name] for name in media.STATES + media.SLOTS))
        expected = reply[32:]
        self.assertEqual(len(expected), 4096)
        with image.open("rb") as stream:
            for state in media.STATES:
                stream.seek(result["offsets"][state])
                self.assertEqual(stream.read(4096), expected)

    def test_sizes_and_binding_are_bounded(self):
        parts = {name: bytes(minimum) for name, (minimum, _) in media.LIMITS.items()}
        parts["BOOT_ARGS.TXT"] = bytes(990)
        with patch.object(media, "SLOT_BYTES", 8 * 4096):
            self.assertEqual(media._slot_header(parts, 1)[1], 8 * 4096)
            for name, bad in (("kernel.macho", bytes(4097)), ("BOOT_ARGS.TXT", bytes(991)),
                              ("DarwinBoot.efi", b"")):
                with self.subTest(name=name), patch.dict(parts, {name: bad}), self.assertRaises(ValueError):
                    media._slot_header(parts, 1)
        with self.assertRaisesRegex(ValueError, "512 MiB"):
            media._layout({media.LOADER: 512 << 20})
        for device, disk, installation, log in ((bytes(32), b"b" * 32, 1, 1), (b"a" * 32, b"x", 1, 1),
                                               (b"a" * 32, b"b" * 32, 0, 1), (b"a" * 32, b"b" * 32, 1, 1 << 64)):
            with self.assertRaises(ValueError):
                media._state(media.TestBinding(device, disk, installation, log), 1, b"a" * 32)

    def test_invalid_inputs_and_interrupted_write_keep_previous_output(self):
        output = self.out / "previous"
        output.write_bytes(b"original")
        for release in (0, -1, True, 1 << 64):
            with self.subTest(release=release), self.assertRaises(ValueError):
                media.build_slot(self.esp, output, release=release)
        for build in (bytes(32), b"x" * 32, b"short"):
            with self.subTest(build=build), self.assertRaises(ValueError):
                media.build_slot(self.esp, output, release=1, build=build)
        with self.assertRaisesRegex(ValueError, "input"):
            media.build_slot(self.esp, self.esp, release=1)
        with self.assertRaisesRegex(ValueError, "slot paths"):
            media.build_slot_esp(self.esp, output, output.with_suffix(".img"), release=1)

        def corrupt(fd):
            os.pwrite(fd, b"!", (192 << 20) - 1)

        with patch.object(os, "fsync", corrupt), self.assertRaisesRegex(OSError, "readback"):
            media.build_slot(self.esp, output, release=1)
        self.assertEqual(output.read_bytes(), b"original")
        self.assertEqual(list(self.out.iterdir()), [output])

    def test_qbr1_rejection_preserves_previous_output(self):
        parts = media._release(self.esp)
        builders = ((media.build_slot, (self.esp,)), (media.build_slot_esp, (self.esp, self.manager)))
        output = self.out / "previous"
        output.write_bytes(b"previous")
        # 在正式 ESP 校验后注入异常，槽头与组件摘要仍由打包器生成。
        for name, invalid in (
            ("kernel.macho", parts["kernel.macho"].replace(b"q8b-slot\0", b"old-slot\0")),
            ("BOOT_ARGS.TXT", parts["BOOT_ARGS.TXT"].replace(b"data-fua=1", b"data-fua=0")),
        ):
            candidate = {**parts, name: invalid}
            for build, inputs in builders:
                with (self.subTest(component=name, builder=build.__name__),
                      patch.object(media, "_release", return_value=candidate)):
                    with self.assertRaisesRegex(ValueError, "QBR1"):
                        build(*inputs, output, release=1)
                    self.assertEqual(output.read_bytes(), b"previous")
                    self.assertEqual(list(self.out.iterdir()), [output])

    def test_resealed_diagnostic_args_are_rejected(self):
        fixture = resident.Release()
        fixture.release = self.out / "source"
        image, _ = fixture.build_resident_esp("auto")
        receipt = image.with_suffix(".json")
        info = json.loads(receipt.read_bytes())
        graphics = info["native_graphics"]
        graphics["boot_args"] = graphics["boot_args"].replace("-enable_kprintf_spam", "q8b-commission=1")
        media.run_mtools(["mcopy", "-o", "-i", str(image), "-", "::/EFI/Q8B/BOOT_ARGS.TXT"],
                         graphics["boot_args"].encode("ascii") + b"\n")
        output = self.out / "slot.bin"
        with self.assertRaisesRegex(ValueError, "receipt"):
            media.build_slot(image, output, release=1)
        info["sha256"] = media.sha256_file(image)
        receipt.write_text(json.dumps(info))
        with self.assertRaisesRegex(ValueError, "trial|unsafe"):
            media.build_slot(image, output, release=1)
        self.assertFalse(output.exists())

    def test_damaged_second_fat_preserves_previous_image(self):
        image = self.out / "old.img"
        image.write_bytes(b"previous")

        def damage_mirror(fd):
            if os.fstat(fd).st_size == 512 << 20:
                # 第二张 FAT 中槽 A 的首簇，第一张及其目录仍可正常读取。
                os.pwrite(fd, bytes(4), (32 + 1024) * 512 + 6 * 4)

        with patch.object(os, "fsync", damage_mirror), self.assertRaisesRegex(ValueError, "FAT copies"):
            media.build_slot_esp(self.esp, self.manager, image, release=9)
        self.assertEqual(image.read_bytes(), b"previous")
        self.assertEqual(list(self.out.iterdir()), [image])


if __name__ == "__main__":
    unittest.main()
