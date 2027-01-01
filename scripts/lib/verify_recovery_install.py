"""RecoveryInstall 的有限样本、盘上格式和授权边界。所有几何与卷头均在内存中验证。"""
from __future__ import annotations

import re
import struct
import sys


def check_recovery_install() -> None:
    from apfs_partition import validate_superblock
    from nvme_layout import NvmeLayout
    from recovery_content import CHUNK, SYSTEM_BYTES
    from storage_geometry import ufs_layout_from_probe
    from ufs_layout import BLOCK, FULL
    from verify_tla_conformance import REPO_ROOT, SPECS_DIR, sample_nxsb, source_order_checker

    config = (SPECS_DIR / "RecoveryInstall.cfg").read_text(encoding="utf-8")
    config = re.sub(r"\\\*.*", "", config)
    invariants = {"TypeOK", "Geometry", "UserConsent", "TargetIsolation", "ExistingData",
                  "WindowSafety", "SegmentSafety", "Publication", "Acceptance"}
    properties = {"WriteOrder", "RetryOrder", "Resolves"}
    header, _, checks = config.partition("INVARIANTS")
    safety, _, temporal = checks.partition("PROPERTIES")
    if (header.split()[:2] != ["SPECIFICATION", "Spec"] or not invariants <= set(safety.split())
            or not properties <= set(temporal.split()) or re.search(r"CHECK_DEADLOCK\s+FALSE", config)):
        raise ValueError("RecoveryInstall.cfg must enable all safety, progress and deadlock checks")
    constants = {key: int(value) for key, value in re.findall(r"^ +(\w+) = (\d+)$", config, re.M)}
    expected = dict(UfsPages=FULL.total, J3Sectors512=512_110_190_592 // 512,
                    SystemPages=FULL.root_blocks, SegmentPages=CHUNK // BLOCK,
                    DataFirst=FULL.store_first, LogPages=FULL.log_blocks)
    if constants != expected or BLOCK != 4096 or SYSTEM_BYTES != FULL.root_blocks * BLOCK:
        raise ValueError("RecoveryInstall geometry differs from the release")
    if divmod(SYSTEM_BYTES, CHUNK) != (2098, 4 << 20):
        raise ValueError("RecoveryInstall expects full 8 MiB chunks followed by a 4 MiB tail")

    # Read the actual Data entry from each GPT copy in native sectors.
    ufs = [ufs_layout_from_probe(mem_type="UFS", lun=0, block_size=BLOCK, total_blocks=blocks)
           for blocks in (FULL.total, FULL.total + 269)]
    count = constants["J3Sectors512"]
    for layout in (*ufs, NvmeLayout(512, count), NvmeLayout(4096, count // 8)):
        sector = layout.sector_size
        scale = BLOCK // sector
        limit = layout.sector_count // (256 * scale) * 256 - 256 - constants["LogPages"]
        pages = limit - constants["DataFirst"]
        if layout.data_pages != pages or layout.data_bytes != pages * BLOCK:
            raise ValueError("RecoveryInstall Data window differs from the APFS container length")
        primary, backup = layout.gpt()
        layout.validate_gpt(primary, backup)
        for image, start in ((primary, 2 * sector), (backup, 0)):
            span = struct.unpack_from("<QQ", image, start + 2 * 128 + 32)
            if span != (constants["DataFirst"] * scale, limit * scale - 1):
                raise ValueError("RecoveryInstall Data partition extends outside its window")
        if struct.unpack_from("<Q", backup, len(backup) - sector + 24)[0] != layout.sector_count - 1:
            raise ValueError("RecoveryInstall backup header must use the physical last sector")
        validate_superblock(sample_nxsb(pages=pages), pages)
        try:
            validate_superblock(sample_nxsb(pages=pages - 1), pages)
        except ValueError:
            pass
        else:
            raise ValueError("RecoveryInstall accepted a short NXSB")

    for bus, lun in (("SPI", 0), ("UFS", 1)):
        try:
            ufs_layout_from_probe(mem_type=bus, lun=lun, block_size=BLOCK, total_blocks=FULL.total)
        except ValueError:
            continue
        raise ValueError(f"RecoveryInstall accepted {bus} LUN {lun}")

    # These are local source bindings. Running the model cannot establish a
    # firmware boot, a real flush or a successful board-side APFS mount.
    errors = []
    ordered = source_order_checker("RecoveryInstall", REPO_ROOT, errors)
    ordered("firmware/recovery/menu.c", "int q8b_recovery_select_disk(", "static int confirm_write(",
            'ui->ufs ? u"UFS0" : u"J3"', 'u"EFI"', 'u"ERASE"',
            "if (!valid_disk(target)) target = NULL", "select_action(&ui, target, local)",
            "mode == Q8B_RECOVERY_INSTALL", "mode == Q8B_RECOVERY_REPAIR",
            "if (!confirm_write(&ui, target, &request)) continue", "*choice = request")
    ordered("firmware/recovery/layout.h", "whole = disk->sectors / mib",
            "table->edges[Q8B_LOG] = table->edges[Q8B_PARTITIONS] - log_size",
            "disk->data_blocks != (table->edges[Q8B_LOG] - table->edges[Q8B_DATA]) / scale",
            "last = disk->sectors - 1", "table->backup_lba = last - BOOT_GPT_BYTES / sector",
            "disk->ufs ? q8b_ufs_disk_guid : q8b_nvme_disk_guid", "boot_log_check_layout(")
    ordered("firmware/recovery/ufs_target.h", "recovery_ufs_lun0(", "target->hd",
            "boot_log_ufs_vendor(node, 0)", "boot_log_ufs_vendor(node, 1)",
            "address[0] == 0 && address[1] == 0", "recovery_ufs_identify(",
            "recovery_serial_digest(bytes + 2, bytes[0] - 2, digest)",
            'boot_log_equal(info.type, "UFS", 3)', "recovery_serial_digest(payload, length, digest)")
    ordered("firmware/recovery/media.c", 'boot_log_equal(m->magic, "Q8BMED03", 8)',
            "if (m->flags == FULL_MEDIA)", "REQUIRE(!universal_media(m))",
            "disk->ufs && !universal_media(&manifest)", "return Q8B_MEDIA_INCOMPATIBLE",
            "if (disk->ufs) REQUIRE(universal_media(&manifest) && !lab && !slots && (!install || onboard))")
    ordered("firmware/installer/nvme_install.c", "static EFI_STATUS blocks(",
            "if (!same_disk()) return BOOT_LOG_MEDIA_CHANGED", "disk->WriteBlocks(",
            "recovery_ufs_lun0(&candidate)", "nvme_j3_namespace(&candidate, &nsid)",
            "if (found != 1) return EFI_NOT_FOUND", "sector != NVME_PLAN_BLOCK || media.RemovableMedia",
            "recovery_ufs_identify(bs, &target, current_identity.controller, target_model)",
            "static EFI_STATUS revalidate(", "selected->ufs != target_ufs", "TRY(identify())", "generation != media.MediaId",
            "selected->nsid != target_nsid", "selected->sector != media.BlockSize",
            "selected->sectors != media.LastBlock + 1", "selected->data_blocks != data_pages",
            "!boot_log_equal(selected->fingerprint, fingerprint, 32)", "q8b_recovery_select_disk(",
            "q8b_recovery_menu(",
            "TRY(revalidate(&selected))", "return recovery_local(")
    ordered("firmware/recovery/layout.h", "static inline EFI_STATUS recovery_write_verified(",
            "io->transfer(lba, bytes, data, 1)", "if (!status) status = io->flush()",
            "if (!status) status = io->transfer(lba, bytes, io->readback, 0)", "if (status) return status",
            "boot_log_equal(data, io->readback, bytes) ? EFI_SUCCESS : EFI_DEVICE_ERROR")
    ordered("firmware/recovery/media.c", "boot_log_equal(source.path, dest.path, dest.parent_bytes)",
            "return EFI_UNSUPPORTED", "static EFI_STATUS write_verified(",
            "TRY(recovery_write_verified(io, lba, bytes, io->buffer))",
            "static EFI_STATUS image_part(", "if (op == APPLY)", "TRY(io->transfer(lba, size, io->readback, 0))",
            "if (recovery_digest_is(io->readback, size, digest)) return skip_part(file, size)",
            "TRY(exact(file, io->buffer, size))", "!recovery_digest_is(io->buffer, size, digest)",
            "write_verified(io, lba, size)")
    ordered("firmware/recovery/media.c", "static EFI_STATUS prepare_data(",
            "recovery_prepare(&transaction", "write_checked(io, transaction_lba(disk)",
            "write_checked(io, gpt.edges[Q8B_DATA], NVME_PLAN_BLOCK)",
            "TRY(io->revalidate(disk))", "if (disk->ufs) return recovery_runtime_boot_ufs(attempt)",
            "return recovery_runtime_boot(disk->nsid, attempt)")
    ordered("firmware/recovery/media.c", "static EFI_STATUS execute(",
            "if (disk->recovery_pending) REQUIRE(onboard && (install || finish || check_ready))",
            "if (finish || check_ready)", "TRY(resume_job(",
            "if (!install)",
            "TRY(check_gpt(io))", "TRY(check_data(io, disk->data_blocks, 1))",
            "TRY(recovery_runtime_load(", "GetNextMonotonicCount(&attempt)",
            "if (finish)", "system_index[0], COMPARE_TARGET", "system_index[SYSTEM_PARTS - 1], COMPARE_TARGET",
            "system_check = install ? VERIFY_SOURCE : COMPARE_TARGET", "if (install && onboard) system_check = CHECK_LENGTHS",
            "Q8B_SYSTEM, system_check", "TRY(io->revalidate(disk))",
            "if (check_ready) return resume_job(disk, io, 0)",
            "if (lab)", "return recovery_runtime_boot(disk->nsid, 0)",
            "if (mode == Q8B_RECOVERY_CHECK)", "Q8B_EFI, COMPARE_TARGET",
            "return check_data(io, disk->data_blocks, 0)", "if (install)", "Q8B_SYSTEM, APPLY",
            "if (onboard) return prepare_data(", "TRY(blank_data(io, dir, sector, APPLY))",
            "TRY(check_data(io, disk->data_blocks, 0))", "TRY(io->revalidate(disk))",
            "if (finish) TRY(resume_job(", "Q8B_EFI, APPLY", "if (install || finish)",
            "if (finish) TRY(resume_job(", "write_checked(io, gpt.backup_lba, gpt.backup_bytes)",
            "write_checked(io, 0, gpt.primary_bytes)", "TRY(check_gpt(io))",
            "return check_data(io, disk->data_blocks, 0)")
    ordered("board/runtime/q8b_recovery_data.h", f"Q8B_BLOCK = {BLOCK}",
            f"Q8B_DATA_FIRST = {constants['DataFirst']}", f"Q8B_TAIL_BLOCKS = {FULL.log_blocks} + 256",
            "r->initialize &&", "r->first == Q8B_DATA_FIRST", "static bool allowed_window(",
            "valid_device_request(r)", "w->authorized && w->whole && w->writable && w->idle",
            "w->registry_id == r->registry_id", "w->first == r->first", "w->block_size == Q8B_BLOCK",
            "w->size == r->bytes", "w->blocks == r->bytes / Q8B_BLOCK")
    ordered("board/runtime/q8b_recovery_data.c", "static bool checkpoint(", "u64(nx + 40) != blocks",
            "checkpoint_objects(fd,", "static bool verify_template(", "VERIFY, &expected", "COUNT, &actual",
            "allowed_window(&s->request, window)", "if (ok && !fresh) ok = checkpoint(fd, s->request.bytes)",
            "static int install(", "PREFLIGHT, &count", "!check_device(s, true)",
            'NEWFS, "-b", "4096"', "!mount_data(s, false)", "RESTORE, &count", "!release_data(s)",
            "!check_device(s, false)", 'FSCK, "-n"', "!mount_data(s, true)",
            "!verify_template(s->source, s->mount)", "!release_data(s)")
    if errors:
        raise ValueError("\n".join(errors))


if __name__ == "__main__":
    from verify_tla_conformance import run_tlc_specs

    check_recovery_install()
    print("[tla-check] PASS RecoveryInstall storage contract")
    errors = run_tlc_specs(("RecoveryInstall",))
    for error in errors:
        print(error, file=sys.stderr)
    raise SystemExit(bool(errors))
