"""RecoveryInstall 反例。只在临时副本中削弱一条约束，要求 TLC 给出指定违例及轨迹。"""
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import verify_tla_conformance as tla  # noqa: E402
from verify_recovery_install import check_recovery_install  # noqa: E402


class RecoveryInstallTests(unittest.TestCase):
    def test_storage_bindings(self):
        check_recovery_install()

    def test_capacities_are_model_inputs(self):
        config = tla.SPECS_DIR / "RecoveryInstall.cfg"
        source = config.read_text(encoding="utf-8")
        for name, value in (("UfsPages", (1 << 26) + 3), ("J3Sectors512", (1 << 29) + 1)):
            source = re.sub(rf"{name} = \d+", f"{name} = {value}", source)
        with tempfile.TemporaryDirectory(prefix="qcom-macos-recovery-capacity-") as tmp:
            folder = Path(tmp)
            (folder / config.name).write_text(source, encoding="utf-8")
            with patch.object(tla, "SPECS_DIR", folder):
                check_recovery_install()

    def test_disabled_protection(self):
        config = tla.SPECS_DIR / "RecoveryInstall.cfg"
        original = config.read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory(prefix="qcom-macos-recovery-config-") as tmp:
            folder = Path(tmp)
            for changed in (original.replace("ExistingData", r"\* ExistingData"),
                            original + "\nCHECK_DEADLOCK FALSE\n"):
                (folder / config.name).write_text(changed, encoding="utf-8")
                with patch.object(tla, "SPECS_DIR", folder), self.assertRaisesRegex(ValueError, "RecoveryInstall.cfg"):
                    check_recovery_install()

    def counterexample(self, mode, fault, site, before, after, invariant):
        source = (tla.SPECS_DIR / "RecoveryInstall.tla").read_text(encoding="utf-8")
        self.assertEqual(source.count(before), 1, before)
        self.assertEqual(source.count("Spec == Init"), 1)
        # Restrict initial states without adding a path absent from the model.
        focus = f'Init /\\ mode = "{mode}" /\\ scenario = <<"{fault}", "{site}">>'
        if fault == "ChangedUnit":
            focus += r' /\ target.bus = "UFS"'
        if fault == "Swap":
            focus += r' /\ target.bus = "NVMe"'
        mutant = source.replace(before, after).replace("Spec == Init", f"Spec == {focus}")
        with tempfile.TemporaryDirectory(prefix="qcom-macos-recovery-mutation-") as tmp:
            folder = Path(tmp)
            (folder / "RecoveryInstall.tla").write_text(mutant, encoding="utf-8")
            config = tla.SPECS_DIR / "RecoveryInstall.cfg"
            (folder / config.name).write_bytes(config.read_bytes())
            with patch.object(tla, "SPECS_DIR", folder):
                errors = tla.run_tlc_specs(("RecoveryInstall",))
        self.assertEqual(len(errors), 1, errors)
        report = errors[0]
        self.assertIn(f"Error: Invariant {invariant} is violated.", report, report[:1800])
        self.assertIn("State 2:", report)

    def test_binding_each_write(self):
        for fault in ("Swap", "Duplicate", "SPI", "ChangedUnit"):
            with self.subTest(fault=fault):
                self.counterexample("Install", fault, "Template",
                                    r"Unique(LiveView) /\ Device(LiveView) = tx.bound",
                                    "TRUE", "TargetIsolation")

    def test_guards(self):
        cases = (
            ("Install", "NoSelection", "Menu", 'IF fault = "NoSelection"', "IF FALSE", "UserConsent"),
            ("Check", "OK", "Menu", 'mode = "Check" -> Move("Inspect")',
             'mode = "Check" -> Update("Compare", [tx EXCEPT !.approved = TRUE])', "UserConsent"),
            ("Install", "OrphanData", "Preview", r'(mode = "Install" /\ ~Blank)', "FALSE", "ExistingData"),
            ("Install", "Digest", "Body", r'IF AtFault /\ fault \in {"Digest", "Truncated"}',
             "IF FALSE", "SegmentSafety"),
            ("Install", "LostPrefix", "Tail", "IF step \\in media\n     THEN AdvancePiece",
             "IF retried \\/ step \\in media\n     THEN AdvancePiece", "SegmentSafety"),
            ("Install", "Overrun", "Newfs", "Within(Request, Data)", "TRUE", "WindowSafety"),
            ("Install", "BadTemplate", "Data", 'fault # "BadTemplate"', "TRUE", "WindowSafety"),
            ("Install", "OK", "Menu", "Header |-> Blocks(DataFirst, DataFirst + 1)",
             "Header |-> Transaction", "ControlWrites"),
            ("Install", "OK", "Menu", '!.item = "Backup"', '!.item = "Primary"', "Publication"),
            ("Repair", "OK", "Menu", "span |-> Request", "span |-> Data", "ExistingData"),
            ("Repair", "FinalNXSB", "Review", "nx = ExpectedNX", "TRUE", "Acceptance"),
            ("Install", "Cut", "Backup", 'fault = "Cut" -> "Recovery"', 'fault = "Cut" -> "Done"', "Acceptance"),
        )
        for case in cases:
            with self.subTest(mode=case[0], fault=case[1], site=case[2]):
                self.counterexample(*case)


if __name__ == "__main__":
    unittest.main()
