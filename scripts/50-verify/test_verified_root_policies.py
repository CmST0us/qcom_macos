"""用仓内已签名策略和 4 KiB 合成清单核验 OS-1 的固定根镜像。"""
import hashlib
import struct
import unittest

from test_resident_release_verify import release_verify
from extract_raw_windows import inputs
import shngroot


class VerifiedRoot(unittest.TestCase):
    def setUp(self):
        _, windows, policies = inputs()
        header, report = shngroot.layout(windows)
        self.header = bytearray(header)
        self.entries = report["windows"] + report["objects"]
        index = struct.pack("<8s9Q", b"VROOTB01", 1, 3, 1712, 80, 544, 624, 544, 1168, 544)
        self.bundle = index + b"".join(policies[w.name]["manifest.header.bin"] for w in windows)
        self.kernel = b"kernel" + policies["OS"]["trusted-key.bin"]
        self.info = {"storage": {"os_sha256": windows[0].sha256},
                     "sha256": {shngroot.IMAGE: shngroot.IMAGE_SHA256}}

    def check(self, header, bundle):
        header[-32:] = hashlib.sha256(header[:-32]).digest()
        policies = release_verify.verify_root_entries(header, self.info)
        release_verify.verify_vroot(policies, bundle, self.kernel)

    def test_upstream_layout_and_policy_selection_by_capacity(self):
        # 取自 26C5035r 的 userdata-root.json 和历史 M5 kernel.macho.vroot。
        self.assertEqual(hashlib.sha256(self.header).hexdigest(),
                         "d93a00b589d64b7e0757aa40288aaa927a5364382ec5a0dd08faa3629d9a7d8b")
        self.assertEqual(hashlib.sha256(self.bundle).hexdigest(),
                         "6b4f3d0cd8408f1ec112faff0ec9e109f339cc2f62b9949b7a59d5add3b5d280")
        self.check(self.header, self.bundle)
        self.check(self.header, self.bundle[:80] + self.bundle[624:] + self.bundle[80:624])

    def test_release_needs_both_os_and_fixed_system_digests(self):
        self.info["storage"]["os_sha256"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "os_sha256"):
            self.check(self.header, self.bundle)
        self.info["storage"]["os_sha256"] = self.header[80:112].hex()
        self.info["sha256"][shngroot.IMAGE] = hashlib.sha256(self.header + b"other").hexdigest()
        with self.assertRaisesRegex(ValueError, "固定 SHNGROOT"):
            self.check(self.header, self.bundle)

    def test_resealed_manifest_rejects_invalid_layout(self):
        for offset in (12, 24, 27, 24 + 32, 24 + 40, 24 + 48, 24 + 52, 24 + 88,
                       24 + 3 * 128, 24 + 4 * 128 + 48, 24 + 5 * 128 + 52, 4063):
            with self.subTest(offset=offset), self.assertRaisesRegex(ValueError, "SHNGROOT"):
                header = self.header.copy()
                header[offset] ^= 1
                self.check(header, self.bundle)
        for offset in (1 << 20, 1 << 44):
            with self.subTest(offset=offset), self.assertRaisesRegex(ValueError, "SystemOS"):
                header = self.header.copy()
                struct.pack_into("<Q", header, 24 + 128 + 32, offset)
                self.check(header, self.bundle)

    def test_each_window_and_table_must_match_its_policy(self):
        for i, entry in enumerate(self.entries):
            name = entry["name"]
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, name):
                header = self.header.copy()
                header[24 + 128 * i + 56] ^= 1
                self.info["storage"]["os_sha256"] = header[80:112].hex()
                self.check(header, self.bundle)
        # 表长按每个 4096 字节完整性块 32 字节计算，不能包含对齐填充。
        header = self.header.copy()
        struct.pack_into("<Q", header, 24 + 5 * 128 + 40, self.entries[-1]["size"] + 32)
        with self.assertRaisesRegex(ValueError, "App.vroot"):
            self.check(header, self.bundle)

    def test_bundle_directory_and_signed_headers(self):
        for offset in (0, 8, 16, 24, 32, 40, 48, 56, 64, 72):
            with self.subTest(offset=offset), self.assertRaisesRegex(ValueError, "VROOTB01"):
                bundle = bytearray(self.bundle)
                bundle[offset] ^= 1
                self.check(self.header, bundle)
        for bundle in (self.bundle[:31], self.bundle[:-1], self.bundle + b"\0"):
            with self.assertRaisesRegex(ValueError, "VROOTB01"):
                self.check(self.header, bundle)
        duplicate = self.bundle[:624] + self.bundle[80:624] + self.bundle[1168:]
        with self.assertRaisesRegex(ValueError, "容量重复"):
            self.check(self.header, duplicate)
        for field in (0, 8, 12, 16, 20, 24, 32, 40, 56, 88, 120, 152, 160, 543):
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, "VerifiedRoot"):
                bundle = bytearray(self.bundle)
                bundle[624 + field] ^= 1
                self.check(self.header, bundle)

    def test_matching_replacements_still_need_the_board_policy_and_kernel_key(self):
        header = self.header.copy()
        header[24 + 4 * 128 + 56] ^= 1
        bundle = bytearray(self.bundle)
        bundle[624 + 88] ^= 1
        with self.assertRaisesRegex(ValueError, "SystemOS.vroot"):
            self.check(header, bundle)
        with self.assertRaisesRegex(ValueError, "固定签名头"):
            self.check(self.header, bundle)
        self.kernel = self.kernel[:-1]
        with self.assertRaisesRegex(ValueError, "公钥"):
            self.check(self.header, self.bundle)


if __name__ == "__main__":
    unittest.main()
