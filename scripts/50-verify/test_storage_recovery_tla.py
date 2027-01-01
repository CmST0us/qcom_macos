"""Data 重建与 A/B 试启动。源码变体只读入内存，TLC 只运行临时副本。"""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import verify_tla_conformance as tla  # noqa: E402
from verify_storage_recovery import check_boot_slot_update, check_recovery_data_reset  # noqa: E402


class StorageRecoveryTests(unittest.TestCase):
    def test_bindings(self):
        check_boot_slot_update()
        check_recovery_data_reset()

    def test_contract_drift(self):
        slots = "firmware/loader/boot_slots.c"
        slot_media = "firmware/recovery/slot_media.c"
        reader = "firmware/loader/boot_log_reader.h"
        health = "board/package/Q8BSlotHealth.h"
        media = "firmware/recovery/media.c"
        menu = "firmware/recovery/menu.c"
        cases = (
            (check_boot_slot_update, "firmware/recovery/media.c",
             "REQUIRE(recovery_slot_index_digest(dir, m->boot_index, sealed.checksum))", "REQUIRE(1)"),
            (check_boot_slot_update, "firmware/recovery/media.c",
             "Q8B_EFI, shared ? VERIFY_SHARED : VERIFY_SOURCE", "Q8B_EFI, VERIFY_SOURCE"),
            (check_boot_slot_update, "firmware/loader/slot_manager.c",
             "return check_payloads(m, 1);", "return check_payloads(m, 0);"),
            (check_recovery_data_reset, "board/drivers/ShengUfs/NativeUfs.cpp",
             'return "Recovery pending";', 'return nullptr;'),
            (check_boot_slot_update, "specs/tla/BootSlotUpdate.cfg", "Trials = 3", "Trials = 4"),
            (check_boot_slot_update, "specs/tla/BootSlotUpdate.cfg", "UserspaceReady", r"\* UserspaceReady"),
            (check_boot_slot_update, menu, "installed && !pending && !interrupted", "installed && !pending"),
            (check_boot_slot_update, menu, "offline && maintenance && disk->update_release", "disk->update_release"),
            (check_boot_slot_update, menu, "offline && maintenance && disk->previous_release",
             "disk->previous_release"),
            (check_boot_slot_update, menu, 'u"REVERT", 1)', 'u"Y", 1)'),
            (check_boot_slot_update, "firmware/installer/nvme_install.c", "pending != selected.recovery_pending", "0"),
            (check_boot_slot_update, slot_media, "!boot_log_equal(digest, disk->state_sha, sizeof(digest))", "0"),
            (check_boot_slot_update, slot_media,
             "!boot_log_equal(index.payload, disk->update_sha, sizeof(index.payload))", "0"),
            (check_boot_slot_update, slot_media, "payload->release != request->disk->update_release", "0"),
            (check_boot_slot_update, slot_media,
             "disk->previous_release == state->payload[1 - state->stable].release", "1"),
            (check_boot_slot_update, "firmware/recovery/slot_update.c", "*target = 1 - (unsigned)choice.slot;",
             "*target = choice.slot;"),
            (check_boot_slot_update, slots, "--next->remaining;", "next->remaining = 3;"),
            (check_boot_slot_update, slots, "1 - slots->current;", "slots->current;"),
            (check_boot_slot_update, slots, "ready->boot.attempt == state->attempt", "1"),
            (check_boot_slot_update, slots, "else next->generation += 2;", ""),
            (check_boot_slot_update, "board/package/Q8BBootHealth.h", "record->attempt != attempt", "0"),
            (check_boot_slot_update, health, "ui->setup || ui->chooser", "0"),
            (check_boot_slot_update, health, "record->log.rounds > slot->last_round", "1"),
            (check_recovery_data_reset, "specs/tla/RecoveryDataReset.cfg", "Resolves",
             "Resolves\nCHECK_DEADLOCK FALSE"),
            (check_recovery_data_reset, "specs/tla/RecoveryDataReset.cfg", "BootGuard", r"\* BootGuard"),
            (check_recovery_data_reset, reader, "Q8B_RECOVERY_TXN_BLOCK * scale", "Q8B_RECOVERY_TXN_BLOCK"),
            (check_recovery_data_reset, reader, "sizeof(struct q8b_recovery_transaction), data", "sector, data"),
            (check_recovery_data_reset, reader, "sizeof(Q8B_RECOVERY_MAGIC) - 1", "sizeof(Q8B_RECOVERY_MAGIC)"),
            (check_recovery_data_reset, reader, "status = EFI_NOT_READY;", "status = EFI_SUCCESS;"),
            (check_recovery_data_reset, reader, "sizeof(struct q8b_recovery_transaction), data);",
             "sizeof(struct q8b_recovery_transaction), data);\n        status = EFI_SUCCESS;"),
            (check_recovery_data_reset, reader, 'media->stage = "recovery";',
             'media->stage = "recovery";\n        media->verified = 1;'),
            (check_recovery_data_reset, reader, 'if (status == EFI_SUCCESS) {\n        media->stage = "log";',
             'if (!media->recovery_pending) {\n        media->stage = "log";'),
            (check_recovery_data_reset, "firmware/loader/q8b_start.c", "if (media.recovery_pending)", "if (0)"),
            (check_recovery_data_reset, "firmware/loader/q8b_start.c",
             'if (!media.verified) return "FASTBOOT_NVME_MEDIA";', ""),
            (check_recovery_data_reset, menu, "disk && disk->recovery_pending && !pending", "0"),
            (check_recovery_data_reset, menu, "disk && !interrupted && (offline", "disk && (offline"),
            (check_recovery_data_reset, menu, 'u"RESET", 0)', 'u"Y", 0)'),
            (check_recovery_data_reset, media, "TRY(check_reset_esp(bs, loaded->DeviceHandle));", ""),
            (check_recovery_data_reset, media, "if (found == EFI_NOT_FOUND) continue;", "if (found) continue;"),
            (check_recovery_data_reset, media, "boot_log_equal(job->backup, io->identity->backup, 32)", "1"),
            (check_recovery_data_reset, media, "source != Q8B_RESET_READY", "1"),
            (check_recovery_data_reset, media, "if (job->phase == Q8B_RECOVERY_PREPARED && job->attempt)", "if (1)"),
            (check_recovery_data_reset, media, "\n    return prepare_data(io, disk, attempt);",
             "\n    TRY(write_checked(io, 0, NVME_PLAN_BLOCK));\n    return prepare_data(io, disk, attempt);"),
            (check_recovery_data_reset, "firmware/installer/nvme_install.c",
             "lba == data_lba - scale", "lba < data_lba"),
            (check_recovery_data_reset, "board/runtime/q8b_recovery_data.c",
             "!volume_unmounted(s))) return false;", "0)) return false;"),
            (check_recovery_data_reset, "board/drivers/ShengUfs/NativeUfsData.h",
             "if (!scan.complete ())", "if (false)"),
            (check_recovery_data_reset, "board/drivers/ShengUfs/NativeUfs.cpp",
             "gNvme.write4k (Q8B_RECOVERY_TXN_BLOCK, 1, ready) && gNvme.flush ()",
             "gNvme.write4k (Q8B_RECOVERY_TXN_BLOCK, 1, ready)"),
        )
        read = Path.read_text
        for check, filename, before, after in cases:
            with self.subTest(filename=filename, guard=before):
                source = ROOT / filename
                original = read(source, encoding="utf-8")
                self.assertEqual(original.count(before), 1)

                def changed(path, *args, **kwargs):
                    if path == source:
                        return original.replace(before, after)
                    return read(path, *args, **kwargs)

                with patch.object(Path, "read_text", changed), self.assertRaises(ValueError):
                    check()

    def counterexample(self, model, focus, before, after, invariant):
        source = (tla.SPECS_DIR / f"{model}.tla").read_text(encoding="utf-8")
        self.assertEqual(source.count(before), 1)
        self.assertEqual(source.count("Spec == Init"), 1)
        # Restrict Init to one existing path without inventing a transition.
        mutant = source.replace(before, after).replace("Spec == Init", rf"Spec == Init /\ ({focus})")
        with tempfile.TemporaryDirectory(prefix="q8b-storage-mutation-") as tmp:
            folder = Path(tmp)
            (folder / f"{model}.tla").write_text(mutant, encoding="utf-8")
            config = tla.SPECS_DIR / f"{model}.cfg"
            (folder / config.name).write_bytes(config.read_bytes())
            with patch.object(tla, "SPECS_DIR", folder):
                errors = tla.run_tlc_specs((model,))
        self.assertEqual(len(errors), 1, errors)
        self.assertIn(f"Error: Invariant {invariant} is violated.", errors[0])
        self.assertIn("State 2:", errors[0])

    def test_slot_counterexamples(self):
        for event in ("RecoveryPending", "ChangedState", "ChangedIndex", "ChangedPayload"):
            with self.subTest(event=event):
                focus = rf'original = 1 /\ scenario = <<"{event}", 0>>'
                self.counterexample("BootSlotUpdate", focus, r'event \in UpdateRefusals -> Move("Blocked")',
                                    'FALSE -> Move("Blocked")', "CommitIsolation")
        cases = (
            ("Login", "slot |-> 1 - disk.stable", "slot |-> disk.stable", "CommitIsolation"),
            ("CancelRevert", 'IF RevertKeys = <<"J3", "REVERT">>', "IF TRUE", "RollbackSafety"),
            ("ChangedRevert", r'event \in {"OldDamaged", "ChangedRevert"}', 'event = "OldDamaged"', "RollbackSafety"),
            ("Login", 'page |-> 1 - disk.page', 'page |-> disk.page', "CommitIsolation"),
            ("NoAck", 'disk.remaining > 0 -> Move("Charge")', 'TRUE -> Move("Charge")', "TrialBudget"),
            ("Setup", r"ack.receipt /\ ack.health", "ack.health", "UserspaceReady"),
            ("Replay", r"ack.payload /\ ack.attempt = disk.attempt", "ack.payload", "UserspaceReady"),
            ("StaleHealth", r"ack.healthAttempt = disk.attempt /\ ack.data = 2", "ack.data = 2", "UserspaceReady"),
        )
        for event, before, after, invariant in cases:
            with self.subTest(event=event):
                focus = rf'original = 0 /\ scenario = <<"{event}", 2>>'
                self.counterexample("BootSlotUpdate", focus, before, after, invariant)

    def test_reset_counterexamples(self):
        cases = (
            ("Empty", "SlotFiles", "Probe", r'fault \notin {"SlotFiles", "ESPReadFail"}', "TRUE", "MediaBinding"),
            ("Empty", "IncompleteScan", "Format", r'~(phase = "Format" /\ fault = "IncompleteScan")',
             "TRUE", "PreparedFirst"),
            ("Empty", "Underflow", "Head", "IF phase \\in RecordOps THEN r = Record",
             "IF r = Record THEN TRUE", "WriteBoundary"),
            ("Empty", "RetryCancel", "Head", "IF Reply = Required",
             r'IF visit = "Retry" \/ Reply = Required', "ExplicitConsent"),
            ("Empty", "OK", "None", 'cmd.op = "Prepare" -> "PREPARED"',
             'cmd.op = "Prepare" -> "Empty"', "PreparedFirst"),
            ("PREPARED", "OtherBundle", "Probe", r'job = "PREPARED" -> fault \notin BadJob',
             'job = "PREPARED" -> TRUE', "MediaBinding"),
            ("Empty", "Swap", "Tail", r"IF SameDisk /\ InBounds(Range)", "IF InBounds(Range)", "MediaBinding"),
            ("READY", "OK", "None", 'OTHER -> job # "READY"', "OTHER -> TRUE", "ReadyOnly"),
        )
        for initial, fault, site, before, after, invariant in cases:
            with self.subTest(initial=initial, fault=fault):
                focus = (rf'sector = 4096 /\ initial = "{initial}" /\ request = "Reset" '
                         rf'/\ scenario = <<"{fault}", "{site}">>')
                self.counterexample("RecoveryDataReset", focus, before, after, invariant)

    def test_boot_guard_counterexamples(self):
        for initial in ("PREPARED", "READY", "Torn"):
            with self.subTest(initial=initial):
                focus = (rf'sector = 512 /\ initial = "{initial}" /\ request = "Boot" '
                         r'/\ scenario = <<"OK", "None">>')
                self.counterexample("RecoveryDataReset", focus, '-> Move("NotReady")',
                                    '-> Move("ReadLog")', "BootGuard")
        focus = (r'sector = 4096 /\ initial = "Empty" /\ request = "Boot" '
                 r'/\ scenario = <<"GuardReadFail", "ReadGuard">>')
        self.counterexample("RecoveryDataReset", focus, 'fault = "GuardReadFail" -> Move("Blocked")',
                            'fault = "GuardReadFail" -> Move("ReadLog")', "BootGuard")


if __name__ == "__main__":
    unittest.main()
