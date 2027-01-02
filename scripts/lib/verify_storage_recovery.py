"""统一安装、独立 Data 重建和 A/B 启动试用的 TLC 配置及固件约束。"""
from __future__ import annotations

import re
import sys
from pathlib import Path


MENU_STATE = (
    "static UINT32 select_action(",
    "int installed = disk && disk->installed > 0;",
    "int offline = local >= 1 && local <= 4;",
    "int pending = local == 4 || local == QCOM_MACOS_RESET_READY;",
    "int interrupted = disk && disk->recovery_pending && !pending;",
    "int maintenance = installed && !pending && !interrupted;",
)


def _config(model: str, constants: dict[str, int], invariants: str, properties: str,
            *, samples: tuple[str, ...] = ()) -> dict[str, int]:
    from verify_tla_conformance import SPECS_DIR

    text = (SPECS_DIR / f"{model}.cfg").read_text(encoding="utf-8")
    text = re.sub(r"\\\*[^\n]*|\(\*.*?\*\)", "", text, flags=re.S)
    header, _, checks = text.partition("INVARIANTS")
    safety, _, progress = checks.partition("PROPERTIES")
    # Capacities are finite witnesses. Only ABI parameters have prescribed
    # values. Reject extra constraints, overrides and disabled deadlock checks.
    tokens = header.replace("=", " = ").split()
    values = {}
    for name, equal, value in zip(tokens[3::3], tokens[4::3], tokens[5::3]):
        if equal == "=" and value.isdecimal():
            values[name] = int(value)
    if (tokens[:3] != ["SPECIFICATION", "Spec", "CONSTANTS"] or len(tokens) != 3 + 3 * len(values)
            or values.keys() != constants.keys() | set(samples)
            or any(values[name] != value for name, value in constants.items())
            or any(values[name] <= 0 for name in samples)
            or sorted(safety.split()) != sorted(invariants.split())
            or sorted(progress.split()) != sorted(properties.split())):
        raise ValueError(f"{model}.cfg must enable the release constants, invariants, progress and deadlock checks")
    return values


def check_storage_receiver() -> None:
    """Bind the wire ABI and the final Block I/O write fence to StorageInstall."""
    from release_names import INSTALLER_EFI
    from verify_tla_conformance import REPO_ROOT, source_order_checker

    errors = []
    ordered = source_order_checker("StorageInstall", REPO_ROOT, errors)
    installer = "firmware/installer/nvme_install.c"
    plan = "firmware/installer/nvme_plan.h"
    # A second raw call can bypass write_allowed while all expected calls
    # still occur in order. The wired path has a single verified write site.
    source = (REPO_ROOT / installer).read_text(encoding="utf-8")
    source = re.sub(r"/\*.*?\*/|//[^\n]*", "", source, flags=re.S)
    calls = re.findall(r"\b(WriteBlocks|write_part|recovery_write_verified)\s*\(", source)
    if (calls != ["WriteBlocks", "write_part", "recovery_write_verified", "write_part", "write_part"]
            or re.search(r"\bblocks\s*\([^;{}]*,\s*1\s*\)", source)):
        raise ValueError("StorageInstall unexpected raw installer write in nvme_install.c")
    ordered(plan, "NVME_CHUNK (8u << 20)", "struct nvme_plan_header_v2 {", "uint8_t magic[8]",
            "uint32_t mode, count, commit, sector_size", "uint64_t sector_count",
            "uint32_t medium, layout_version", "uint8_t fingerprint[32]",
            "sizeof(struct nvme_plan_header_v2) == 72", "offsetof(struct nvme_plan_header_v2, fingerprint) == 40",
            "sizeof(struct nvme_part) == 48",
            "NVME_PLAN_INSTALL = 1, NVME_PLAN_UPDATE = 2, NVME_PLAN_REPAIR = 3, NVME_PLAN_RESET = 4",
            "NVME_PLAN_UFS = 1, NVME_PLAN_NVME = 2, NVME_PLAN_LAYOUT = 3",
            "NVME_PLAN_CHECK = 2, NVME_PLAN_WRITE = 3, NVME_PLAN_ZERO = 4",
            "return part->lba == lba && part->size == size && part->op == op",
            "return op == NVME_PLAN_WRITE || op == NVME_PLAN_ZERO",
            "bytes == header_size + count * sizeof(struct nvme_part)",
            "part->lba != lba || part->size != n * NVME_PLAN_BLOCK",
            "check_only ? part->op != NVME_PLAN_CHECK : !nvme_plan_write_op(part->op)", "lba += n * scale")
    ordered(plan, "static inline int nvme_plan_records(", "commit >= count", "NVME_PLAN_BLOCK / sector_size",
            "backup = sector_count - backup_size / sector_size", "count - commit != efi_parts + (update ? 0u : 2u)",
            "if (update)", "commit != 2 + root_parts", "parts, 0, primary_size, NVME_PLAN_CHECK",
            "parts + 1, backup, backup_size, NVME_PLAN_CHECK", "else if (v2)", "commit != root_parts + 1",
            "parts + root_parts, data_lba - scale, NVME_PLAN_BLOCK, NVME_PLAN_ZERO",
            "parts + count - 2, backup, backup_size, NVME_PLAN_WRITE",
            "parts + count - 1, 0, primary_size, NVME_PLAN_WRITE",
            "nvme_plan_image(parts + (update ? 2 : 0), root_lba, QCOM_MACOS_ROOT_BLOCKS, scale, update)",
            "nvme_plan_image(parts + commit, efi_lba, efi_blocks, scale, 0)",
            "static inline int nvme_plan_valid(",
            "(header->mode != NVME_PLAN_INSTALL && header->mode != NVME_PLAN_UPDATE)) return 0;",
            '"Q8BNVI01"', "header->mode == NVME_PLAN_UPDATE, 0)",
            "static inline int nvme_plan_v2_valid(", "header->sector_size != sector_size",
            "header->sector_count != sector_count", "header->medium != medium",
            "header->layout_version != NVME_PLAN_LAYOUT", "medium == NVME_PLAN_UFS && (sector_size != NVME_PLAN_BLOCK",
            "header->mode != NVME_PLAN_REPAIR && header->mode != NVME_PLAN_RESET)) return 0;",
            '"Q8BINS02"', "header->mode != NVME_PLAN_INSTALL, 1)")
    ordered("firmware/installer/nvme_install.h", "nvme_shell_parse(", 'nvme_argument(name, u"q8bnvmeinstall.efi")',
            "request->legacy = 1", 'nvme_argument(argv[1], u"ufs")', "request->ufs = 1",
            '!nvme_argument(argv[1], u"nvme")', "if (argc == action) return 1",
            'u"install")) request->mode = NVME_PLAN_INSTALL', 'u"update")) request->mode = NVME_PLAN_UPDATE',
            '!request->legacy && nvme_argument(argv[action], u"repair")) request->mode = NVME_PLAN_REPAIR',
            '!request->legacy && nvme_argument(argv[action], u"reset")) request->mode = NVME_PLAN_RESET;',
            "request->board = argv[action + 1]", "request->host = argv[action + 2]", "request->digest = argv[action + 3]")
    ordered("firmware/installer/nvme_tcp.c", ".StationPort = 54572")
    ordered("scripts/10-firmware/build-uefi-apps.sh", "--storage-installer", f"app={Path(INSTALLER_EFI).stem}",
            "--nvme-installer", "app=Q8BNvmeInstall", "nvme_install.c", "nvme_tcp.c")
    ordered(installer, "static int same_disk(", "current->MediaId == media.MediaId",
            "current->BlockSize == media.BlockSize", "current->LastBlock == media.LastBlock",
            "static EFI_STATUS blocks(", "length / media.BlockSize <= media.LastBlock + 1 - lba",
            "if (!same_disk()) return BOOT_LOG_MEDIA_CHANGED", "disk->WriteBlocks(disk, media.MediaId, lba, bytes, buffer)",
            "lba += bytes / media.BlockSize", "target_ufs ? recovery_ufs_lun0(&candidate)",
            "nvme_j3_namespace(&candidate, &nsid)", "if (found != 1) return EFI_NOT_FOUND",
            "sector != NVME_PLAN_BLOCK || media.RemovableMedia", "identity.sectors = sectors",
            "identity.sector = sector", "identity.nsid = nsid", "identity.path)",
            "recovery_ufs_identify(", "identity.primary)", "identity.backup)",
            "nvme_digest(&identity, sizeof(identity), fingerprint)", "selected->ufs != target_ufs",
            "generation != media.MediaId", "selected->nsid != target_nsid", "selected->sector != media.BlockSize",
            "selected->sectors != media.LastBlock + 1", "!boot_log_equal(selected->fingerprint, fingerprint, 32)",
            "--storage ufs --disk ", "--storage nvme --disk ", "number(selected->sector)",
            "number(selected->sectors)", "hex_digest(selected->fingerprint)")
    ordered(installer, "WIRED_UPDATE_OR_REPAIR = 0", "static int write_allowed(", "length > media.LastBlock + 1 - lba",
            "lba >= edges[QCOM_MACOS_EFI] && lba < edges[QCOM_MACOS_SYSTEM] && length <= edges[QCOM_MACOS_SYSTEM] - lba",
            "if (job.mode != NVME_PLAN_INSTALL) return 0",
            "expected_gpt.backup_lba, expected_gpt.backup_bytes, NVME_PLAN_WRITE",
            "0, expected_gpt.primary_bytes, NVME_PLAN_WRITE",
            "lba >= edges[QCOM_MACOS_SYSTEM] && lba < root_end && length <= root_end - lba",
            "if (job.v2)", "return nvme_plan_exact(part, edges[QCOM_MACOS_DATA] - scale, NVME_PLAN_BLOCK, NVME_PLAN_ZERO)",
            "return !target_ufs &&", "static EFI_STATUS write_part(", "REQUIRE(write_allowed(part) && matches(",
            "TRY(recovery_write_verified(&io, part->lba, part->size, data))", "written += part->size")
    ordered("firmware/recovery/layout.h", "static inline EFI_STATUS recovery_write_verified(",
            "io->transfer(lba, bytes, data, 1)", "if (!status) status = io->flush()",
            "if (!status) status = io->transfer(lba, bytes, io->readback, 0)", "if (status) return status",
            "boot_log_equal(data, io->readback, bytes) ? EFI_SUCCESS : EFI_DEVICE_ERROR")
    ordered(installer, "qcom_macos_slot_extents_probe(read_esp,", "static EFI_STATUS require_single_slot(",
            "TRY(probe_boot_slots(proposed, &found))", "if (!found) return EFI_SUCCESS;", "return EFI_UNSUPPORTED;",
            "static EFI_STATUS check_plan_layout(", "matches(expected_gpt.primary,",
            "matches(expected_gpt.backup,", "data_lba == (QCOM_MACOS_RECOVERY_TXN_BLOCK + 1) * scale",
            "if (install && job.v2)", "job.parts + job.commit - 1",
            "nvme_plan_exact(transaction, data_lba - scale, NVME_PLAN_BLOCK, NVME_PLAN_ZERO)",
            "matches(incoming, NVME_PLAN_BLOCK, transaction->sha)", "if (job.v2 && (install || job.mode == NVME_PLAN_RESET))",
            "if (!recovery_known_controller(&current_identity)) return EFI_UNSUPPORTED;",
            "if (part->op != NVME_PLAN_CHECK) REQUIRE(write_allowed(part))",
            "static EFI_STATUS receive_plan(", "TRY(message('H', 1))", "nvme_tcp_send(fingerprint,",
            "nvme_tcp_send(approved,", "matches(&plan, bytes, approved)", '"Q8BNVI01"', "REQUIRE(!target_ufs",
            "plan.header.fingerprint, fingerprint", "nvme_plan_valid(", "target_ufs ? NVME_PLAN_UFS : NVME_PLAN_NVME",
            "nvme_plan_length(bytes, sizeof(*header), header->count)", "boot_log_equal(header->fingerprint, fingerprint",
            "nvme_plan_v2_valid(header, plan.v2.parts, medium, media.BlockSize, media.LastBlock + 1)",
            "if (mode == WIRED_UPDATE_OR_REPAIR)",
            "REQUIRE(job.mode == NVME_PLAN_UPDATE || job.mode == NVME_PLAN_REPAIR);", "else REQUIRE(job.mode == mode);",
            "TRY(check_plan_layout())")
    ordered(installer, "static EFI_STATUS receive_record(", "TRY(read_part(part))", "if (matches(readback,",
            "return message('S', index)", "if (part->op == NVME_PLAN_CHECK) return EFI_DEVICE_ERROR",
            "if (index >= job.commit)", "if (part->op == NVME_PLAN_ZERO)", "memset(data, 0, part->size)",
            "TRY(message('D', index))", "if (index < job.commit)", "TRY(write_part(part, data))",
            "REQUIRE(matches(data, part->size, part->sha))", "return message('V', index)",
            "static EFI_STATUS data_check(", "nvme_nxsb_valid(readback, data_pages)",
            "memcpy(data_header, readback, sizeof(data_header))", "boot_log_equal(data_header, readback, sizeof(data_header))",
            "static EFI_STATUS require_idle(UINT32 mode)", "TRY(pending_recovery(&pending))", "if (pending)",
            "return EFI_NOT_READY;", "static const UINT8 empty[NVME_PLAN_BLOCK] = {0};",
            "if (mode == NVME_PLAN_RESET && !boot_log_equal(readback, empty, sizeof(empty)))", "return EFI_NOT_READY;",
            "static EFI_STATUS transfer(", "TRY(receive_plan(mode))", "REQUIRE(!legacy || !job.v2)", "mode = job.mode;",
            "onboard = job.v2 && mode == NVME_PLAN_INSTALL;", "TRY(revalidate(selected))", "TRY(require_single_slot(0))",
            "if (!onboard) TRY(require_idle(mode))", "if (mode != NVME_PLAN_INSTALL) TRY(data_check(1))",
            "TRY(receive_record(i))", "if (!onboard) TRY(data_check(mode == NVME_PLAN_INSTALL))",
            "if (mode != NVME_PLAN_INSTALL) TRY(verify_gpt())", "TRY(require_single_slot(1))",
            "TRY(message('R', job.count))", "boot_log_equal(confirmed, approved", "TRY(revalidate(selected))",
            "TRY(require_single_slot(0))", "if (onboard)", "TRY(verify_part(job.parts + job.commit - 1))",
            "TRY(require_idle(mode))", "TRY(data_check(0))",
            "i = job.commit; i < job.count; ++i", "if (stage->zero)", "TRY(write_part(part, data))",
            "TRY(verify_part(part))", "TRY(disk->FlushBlocks(disk))", "TRY(verify_gpt())",
            "if (onboard) TRY(verify_part(job.parts + job.commit - 1))", "else TRY(data_check(0))",
            "if (mode == NVME_PLAN_RESET) TRY(require_idle(mode))",
            "TRY(message('F', job.count))", "nvme_tcp_send(&written, sizeof(written))")
    ordered(installer, "static EFI_STATUS wired(", "if (legacy || mode != NVME_PLAN_INSTALL) TRY(require_idle(mode))",
            "else if (mode == NVME_PLAN_RESET)", "transfer(mode, selected, legacy)",
            "nvme_shell_parse(shell->argc, shell->argv, &request)", "probe_target(request.ufs, &selected)",
            "if (!request.mode) return EFI_SUCCESS", "wired(&selected, request.mode, request.legacy",
            "qcom_macos_recovery_menu(", "TRY(revalidate(&selected))", "pending != selected.recovery_pending",
            "QCOM_MACOS_RECOVERY_TCP_INSTALL ? NVME_PLAN_INSTALL : WIRED_UPDATE_OR_REPAIR", "return wired(&selected, mode,")
    ordered("firmware/recovery/menu.c", *MENU_STATE, "int wired = disk && !internal && !pending",
            "[QCOM_MACOS_RECOVERY_TCP_INSTALL] = wired,", "[QCOM_MACOS_RECOVERY_TCP_UPDATE] = wired && maintenance",
            "if (!wired_source(&ui, &request)) continue", "if (!confirm_write(&ui, target, &request)) continue")
    if errors:
        raise ValueError("\n".join(errors))


def check_boot_slot_update() -> None:
    from verify_tla_conformance import REPO_ROOT, source_order_checker

    _config("BootSlotUpdate", dict(Trials=3, Samples=3),
            "TypeOK TrialBudget CommitIsolation UserspaceReady RollbackSafety", "CommitOrder Resolves")
    errors = []
    ordered = source_order_checker("BootSlotUpdate", REPO_ROOT, errors)
    slots = "firmware/loader/boot_slots.c"
    ordered("firmware/installer/nvme_install.c", "static EFI_STATUS pending_recovery(",
            "QCOM_MACOS_RECOVERY_TXN_BLOCK * (NVME_PLAN_BLOCK / media.BlockSize)",
            "TRY(blocks(lba, NVME_PLAN_BLOCK, readback, 0))",
            "*pending = boot_log_equal(readback, QCOM_MACOS_RECOVERY_MAGIC, sizeof(QCOM_MACOS_RECOVERY_MAGIC) - 1)",
            "pending_recovery(&selected.recovery_pending)", "qcom_macos_recovery_menu(", "TRY(revalidate(&selected))",
            "TRY(pending_recovery(&pending))",
            "if (pending != selected.recovery_pending) return BOOT_LOG_MEDIA_CHANGED",
            "return recovery_local(")
    ordered("firmware/recovery/menu.c", *MENU_STATE,
            "[QCOM_MACOS_RECOVERY_UPDATE_SLOT] = j3 && offline && maintenance && disk->update_release",
            "[QCOM_MACOS_RECOVERY_REVERT_SLOT] = j3 && offline && maintenance && disk->previous_release",
            "static int confirm_write(", "if (!confirm(ui,", 'u"J3", 0)) return 0;',
            "if (request->mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT)", "return confirm(ui,", 'u"UPDATE", 1);',
            "if (request->mode == QCOM_MACOS_RECOVERY_REVERT_SLOT)", "return confirm(ui,", 'u"REVERT", 1);',
            "mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT || mode == QCOM_MACOS_RECOVERY_REVERT_SLOT",
            "if (!confirm_write(&ui, target, &request)) continue", "*choice = request")
    ordered("firmware/recovery/media.c", 'boot_log_equal(m->magic, "Q8BMED02", 8)',
            "REQUIRE(recovery_slot_index_digest(dir, m->boot_index, sealed.checksum))",
            "REQUIRE(recovery_digest_is(&sealed, sizeof(sealed), m->checksum))",
            "disk->slot_media && recovery_boot_preflight(system, io, dir, manifest.boot_index, 1)",
            "return QCOM_MACOS_MEDIA_INCOMPATIBLE", "recovery_probe_slots(system, disk, io, dir, manifest.boot_index)",
            "static EFI_STATUS execute(",
            "if (disk->recovery_pending) REQUIRE(onboard && (install || finish || check_ready))",
            "if (slots) REQUIRE(disk->active_release)",
            "QCOM_MACOS_EFI, shared ? VERIFY_SHARED : VERIFY_SOURCE",
            "system_check = install ? VERIFY_SOURCE : COMPARE_TARGET", "if (install && onboard) system_check = CHECK_LENGTHS",
            "QCOM_MACOS_SYSTEM, system_check", "TRY(io->revalidate(disk))",
            "if (slots || (mode == QCOM_MACOS_RECOVERY_CHECK && disk->active_release))", "TRY(check_gpt(io))",
            "TRY(check_data(io, disk->data_blocks, 0))",
            "TRY(recovery_use_slots(system, disk, io, dir, manifest.boot_index, mode))",
            "TRY(check_gpt(io))", "return check_data(io, disk->data_blocks, 0);")
    ordered("firmware/recovery/slot_media.c", "static EFI_STATUS open_slots(",
            "!boot_log_same_parent(target.path, &part)", "if (esp)", "esp = NULL;", "if (!esp) return EFI_NOT_FOUND;",
            "qcom_macos_slot_manager_open_existing(system, esp, out)",
            "static int read_index(", 'u"SLOTS.IDX", EFI_FILE_MODE_READ', 'boot_log_equal(index->magic, "Q8BUPD01", 8)',
            "boot_log_equal(index->boot_index, boot_index, 32)", "void recovery_probe_slots(",
            "nvme_digest(state, sizeof(*state), disk->state_sha)",
            "state->candidate == QCOM_MACOS_SLOT_NONE && !slots->degraded",
            "disk->previous_release = state->payload[1 - state->stable].release",
            "index.release != disk->active_release", "disk->update_release = index.release",
            "__builtin_memcpy(disk->update_sha, index.payload, sizeof(index.payload))",
            "static EFI_STATUS write_candidate(", "payload->release != request->disk->update_release",
            "!boot_log_equal(payload->sha256, request->disk->update_sha, sizeof(payload->sha256))",
            "request->io->revalidate(request->disk)", "if (status) return status;", "return qcom_macos_slot_manager_write(",
            "EFI_STATUS recovery_use_slots(", "open_slots(system, io, &manager)",
            "nvme_digest(state, sizeof(*state), digest)",
            "!boot_log_equal(digest, disk->state_sha, sizeof(digest))", "status = BOOT_LOG_MEDIA_CHANGED;",
            "slots->degraded || state->candidate != QCOM_MACOS_SLOT_NONE", "status = EFI_NOT_READY;",
            "disk->previous_release == state->payload[1 - state->stable].release", "status = io->revalidate(disk)",
            "if (!status) status = recovery_slot_revert(slots)", "!read_index(source, boot_index, &index)",
            "index.release != disk->update_release",
            "!boot_log_equal(index.payload, disk->update_sha, sizeof(index.payload))",
            'u"UPDATE.BIN", EFI_FILE_MODE_READ',
            "recovery_slot_update(system->BootServices, slots, file, write_candidate,")
    ordered("firmware/recovery/slot_update.c", "static EFI_STATUS inactive_slot(",
            "if (!qcom_macos_slots_select(slots, NULL, 0, &choice))", "*target = 1 - (unsigned)choice.slot;",
            "EFI_STATUS recovery_slot_update(", "slots->state.candidate != QCOM_MACOS_SLOT_NONE",
            "inactive_slot(slots, &payload, &target)", "if (!status) status = write(ctx, target,",
            "if (status) return", "qcom_macos_slots_stage(slots, target, &payload)", "EFI_STATUS recovery_slot_revert(",
            "slots->state.candidate != QCOM_MACOS_SLOT_NONE", "qcom_macos_slots_revert(slots)")
    ordered("firmware/loader/slot_manager.c", "static int disk_identity(", "!nvme_nxsb_valid(",
            "__builtin_memcpy(identity.container, m->buffer + 72, sizeof identity.container)",
            "nvme_digest(&identity, sizeof identity, binding->disk)", "static int probe(",
            "status = boot_log_read_disk(", "if (status || !media.verified", "disk_identity(m, &parent, binding)",
            "static int bound(", "boot_log_equal(&live, binding, sizeof live)",
            "boot_log_equal(&extents, &m->extents, sizeof extents)", "static EFI_STATUS check_payloads(",
            "include_retained || state->candidate == other", "!verify_slot(m, other, &state->payload[other])",
            "return check_payloads(m, 1);", "EFI_STATUS qcom_macos_slot_manager_write(",
            "state->candidate != QCOM_MACOS_SLOT_NONE || state->stable != 1 - slot",
            "check_payloads(m, 0)", "write_esp(m, m->extents.payload[slot] + offset,",
            "!flush_disk(m)", "compare_payload(m, slot, data) != IDENTICAL", "!bound(m, &m->binding)",
            "qcom_macos_slot_manager_boot(", ".health = &m->health, .ready = &m->ready",
            "if (!qcom_macos_slots_select(&m->slots, &ack, force_stable, &choice))", "qcom_macos_slot_boot(")
    ordered("firmware/loader/boot_slots.h", "QCOM_MACOS_SLOT_TRIALS = 3,", "QCOM_MACOS_SLOT_PAGE_BYTES = 4096")
    ordered(slots, "READY_MAGIC = 0x31524251", "static int latest(",
            "if (io->bound(io->ctx, binding) != 1) return 0", "if (io->read(io->ctx, i, page) != 1) return 0",
            "!canonical(page) || !equal(&page->state.binding, binding, sizeof *binding)",
            "page->state.generation == state->generation", "!equal(&page->state, state, sizeof *state)",
            "page->state.generation > state->generation", "*degraded = valid == 1",
            "return valid && io->bound(io->ctx, binding) == 1")
    ordered(slots, "static int commit(", "next->generation <= slots->state.generation", "!unchanged(slots)",
            "unsigned target = 1 - slots->current;", "io->write(io->ctx, target, &slots->scratch) != 1",
            "io->flush(io->ctx, target) != 1", "io->bound(io->ctx, &next->binding) != 1",
            "for (unsigned i = 0; i < 2; ++i)", "i == target ? next : &slots->state",
            "io->read(io->ctx, i, page) != 1 || !canonical(page)", "page->crc != qcom_macos_health_crc(",
            "!equal(&page->state, expected, sizeof *expected)", "io->bound(io->ctx, &next->binding) != 1",
            "slots->state = *next", "slots->current = target", "slots->opened = 1")
    ordered(slots, "int qcom_macos_slots_stage(", "slot != 1 - next.stable || next.candidate != QCOM_MACOS_SLOT_NONE",
            "!valid_payload(&next.binding, payload)", "next.candidate = slot;", "next.remaining = QCOM_MACOS_SLOT_TRIALS;",
            "verified(slots, next.stable, &next.payload[next.stable])",
            "verified(slots, slot, &next.payload[slot]) && commit(slots, &next)")
    ordered(slots, "static int confirmed(", "!state->attempt || !ack || !ack->ready || !ack->health",
            "ready->magic == READY_MAGIC &&", "ready->crc == qcom_macos_health_crc(",
            "ready->boot_id == ack->health->log.boot_id &&",
            "equal(&ready->binding, &state->binding, sizeof state->binding) &&",
            "ready->boot.slot == state->candidate && ready->boot.attempt == state->attempt &&",
            "equal(&ready->boot.payload, &state->payload[state->candidate], sizeof ready->boot.payload) &&",
            "ack->health->data_state == 2 &&",
            "qcom_macos_health_matches(ack->health, state->binding.log_first_4k, state->attempt, QcomMacosHealthAll)")
    ordered(slots, "static int charge(", "++id;", "ack->health->attempt == id", "ack->ready->boot.attempt == id",
            "next->generation = id;", "next->attempt = id;", "--next->remaining;",
            "static int resolve_candidate(", "!force_stable && !slots->degraded && verified(slots, pending,",
            "if (usable && confirmed(next, ack))", "next->stable = pending;",
            "else if (usable && next->remaining && charge(next, ack))", "return 1;",
            "next->payload[pending] = (struct qcom_macos_slot_payload){0}", "++next->generation;", "if (slots->degraded) {",
            "if (next->generation > UINT64_MAX - 2) next->generation = UINT64_MAX;", "else next->generation += 2;",
            "next->candidate = QCOM_MACOS_SLOT_NONE;",
            "next->attempt = 0;", "next->remaining = 0;")
    ordered(slots, "int qcom_macos_slots_select(", ".slot = QCOM_MACOS_SLOT_NONE", "if (!begin(slots)) return 0",
            "if (!verified(slots, next.stable, &next.payload[next.stable])) return 0",
            "if (!resolve_candidate(slots, &next, ack, force_stable) || !commit(slots, &next)) return 0",
            "next.candidate == QCOM_MACOS_SLOT_NONE ? next.stable : next.candidate", "choice->slot = selected;",
            "choice->attempt = next.attempt;", "choice->payload = next.payload[selected];",
            "int qcom_macos_slots_revert(", "next.candidate != QCOM_MACOS_SLOT_NONE", "next.stable = 1 - next.stable;",
            "verified(slots, next.stable, &next.payload[next.stable])", "commit(slots, &next)")

    ordered("board/package/QcomMacosBootHealth.h", "QcomMacosHealthAll = 15,", "QcomMacosHealthSamples = 3,",
            "QcomMacosSlotReceiptOffset = 512, QcomMacosSlotReceiptMagic = 0x31524251", "qcom_macos_health_matches(",
            "record->attempt != attempt", "record->crc != qcom_macos_health_crc(", "log->first_lba != first_lba",
            "log->write_errors", "record->ready_round < QcomMacosHealthSamples", "required == record->required")
    ordered("board/package/QcomMacosSlotHealth.h", "qcom_macos_slot_health_start(", "!property || size !=",
            "boot->attempt != attempt", "binding->log_first_4k != log->first_lba",
            "memcmp(binding->build, qcom_macos_slot_build,", "slot->receipt.binding = *binding;",
            "slot->receipt.boot = *boot;", "slot->receipt.boot_id = log->boot_id;",
            "qcom_macos_slot_health_matches(", "receipt->boot_id == record->log.boot_id && record->data_state == 2",
            "qcom_macos_health_matches(record, receipt->binding.log_first_4k, receipt->boot.attempt, QcomMacosHealthAll)",
            "qcom_macos_slot_ui_pair(", "first > 1 && second > 1 && first != second",
            "qcom_macos_slot_health_sample(", "!writable || observed != QcomMacosHealthAll || !qcom_macos_slot_health_matches(",
            "ui->window == ui->login || ui->setup || ui->chooser",
            "!(qcom_macos_slot_ui_pair(ui, ui->agent, ui->selector) || qcom_macos_slot_ui_pair(ui, ui->finder, ui->dock))",
            "frame <= ui->frame_at_exec", "slot->samples = 0;", "return;",
            "slot->last_round + 1 != record->log.rounds || memcmp(&slot->ui, ui, sizeof *ui)",
            "slot->samples = 0;", "if (++slot->samples == QcomMacosHealthSamples)",
            "slot->receipt.magic = QcomMacosSlotReceiptMagic", "slot->receipt.crc = qcom_macos_health_crc(",
            "qcom_macos_slot_health_encode(", "writable && slot->receipt.magic && record->log.rounds > slot->last_round",
            "qcom_macos_slot_health_matches(&slot->receipt, record)", "memcpy(target, &slot->receipt,", "memset(target, 0,")
    ordered("board/package/BootLog.c", "init_slot_health(", "boot_health.required != QcomMacosHealthAll",
            "QCOM_MACOS_SLOT_PROPERTY", "qcom_macos_slot_health_start(", "static int slot_writable(",
            "native_data_persist_state == 2", "native_data_persist_writes", "native_data_persist_syncs",
            "qcom_macos_slot_health_sample(", "qcom_macos_slot_health_encode(&slot_health, boot_log_buffer, ok && slot_writable())",
            "native_ufs_log_write(0, 1, boot_log_buffer)", "native_ufs_log_sync()",
            "if (!ok || h.write_errors || next_gpt) slot_health.receipt.boot_id = 0;",
            "else sample_slot_health(window, page, observed, frame)")
    if errors:
        raise ValueError("\n".join(errors))


def _reset_calls(media: Path) -> None:
    # The ordinary installer below this region deliberately writes EFI and
    # both GPTs. Count all I/O sites here so an extra write cannot be masked
    # by also retaining the expected calls in the correct order.
    source = media.read_text(encoding="utf-8")
    region = source.partition("static EFI_STATUS prepare_data(")[2].partition("static EFI_STATUS execute(")[0]
    region = re.sub(r"/\*.*?\*/|//[^\n]*", "", region, flags=re.S)
    calls = re.findall(r"\b(write_checked|write_verified|io->transfer|image_range|image_part|prepare_data|blank_data|data_pass|"
                       r"execute|recovery_local|WriteBlocks)\s*\(", region)
    if calls != ["write_checked", "write_checked", "io->transfer", "image_range", "image_part", "io->transfer",
                 "write_checked", "prepare_data", "io->transfer"]:
        raise ValueError(f"RecoveryDataReset unexpected I/O in {media.name}: {calls}")


def _guard_status(reader: Path) -> None:
    # Extra assignments can erase a read error while preserving marker order.
    source = reader.read_text(encoding="utf-8")
    region = source.partition("static EFI_STATUS boot_log_read_disk(")[2].partition('media->stage = "log";')[0]
    region = re.sub(r"/\*.*?\*/|//[^\n]*", "", region, flags=re.S)
    guard = region.partition("QCOM_MACOS_RECOVERY_TXN_BLOCK")[2]
    changes = re.findall(r"\bstatus\s*=(?!=)\s*([^;]+);", guard)
    if changes != ["EFI_NOT_READY"] or re.search(r"\bmedia->verified\s*=(?!=)", region):
        raise ValueError("RecoveryDataReset must preserve guard errors and defer media verification to the log read")


def check_recovery_data_reset() -> None:
    from storage_geometry import native_layout
    from ufs_layout import ALIGN, BLOCK, EFI_BLOCKS, LOG_BLOCKS, ROOT_BLOCKS, ROOT_GUARD
    from verify_tla_conformance import REPO_ROOT, source_order_checker

    system_end = ALIGN + EFI_BLOCKS + ROOT_BLOCKS
    first = system_end + ROOT_GUARD
    config = _config("RecoveryDataReset", dict(SystemEnd=system_end, TxnBlock=first - 1,
                                               DataFirst=first, LogPages=LOG_BLOCKS),
                     "TypeOK WriteBoundary ExplicitConsent MediaBinding MarkerRouting PreparedFirst ReadyOnly BootGuard",
                     "WriteOrder Resolves", samples=("UfsPages", "J3Sectors512"))
    for storage, sector, count in (("ufs", BLOCK, config["UfsPages"]),
                                   ("ufs", BLOCK, config["UfsPages"] + ALIGN + 13),
                                   ("nvme", 512, config["J3Sectors512"]),
                                   ("nvme", BLOCK, config["J3Sectors512"] // (BLOCK // 512))):
        disk = native_layout(storage, sector, count)
        aligned = count // ((1 << 20) // sector) * ALIGN
        if (disk.store_first != config["DataFirst"] or disk.store_first - 1 != config["TxnBlock"]
                or disk.log_first != aligned - ALIGN - config["LogPages"]):
            raise ValueError("RecoveryDataReset Data window does not match the selected disk")

    errors = []
    ordered = source_order_checker("RecoveryDataReset", REPO_ROOT, errors)
    media = "firmware/recovery/media.c"
    _reset_calls(REPO_ROOT / media)
    ordered("board/package/QcomMacosRecoveryTransaction.h", f"QCOM_MACOS_RECOVERY_TXN_BLOCK UINT64_C({first - 1})",
            'QCOM_MACOS_RECOVERY_MAGIC "Q8BREC01"', "QCOM_MACOS_RECOVERY_PREPARED 1u", "QCOM_MACOS_RECOVERY_READY 2u",
            "struct qcom_macos_recovery_transaction {", "uint8_t magic[8];", f"sizeof(qcom_macos_recovery_transaction) == {BLOCK}",
            f"sizeof(struct qcom_macos_recovery_transaction) == {BLOCK}")
    reader = "firmware/loader/boot_log_reader.h"
    _guard_status(REPO_ROOT / reader)
    ordered(reader, "static EFI_STATUS boot_log_read_disk(",
            "const UINT64 scale = 4096 / sector;", "boot_log_disk_read(disk, &original, 1, bytes, data)",
            "!boot_log_check_layout(bs, buffer, data + sector, 1, last, 2, edges, media->nvme)",
            "boot_log_disk_read(disk, &original, backup, bytes, data)",
            "!boot_log_check_layout(bs, header, data, last, 1, backup, edges, media->nvme)",
            "if (status == EFI_SUCCESS) {", 'media->stage = "recovery";',
            "status = boot_log_disk_read(disk, &original, QCOM_MACOS_RECOVERY_TXN_BLOCK * scale,",
            "sizeof(struct qcom_macos_recovery_transaction), data);",
            "if (status == EFI_SUCCESS && boot_log_equal(data, QCOM_MACOS_RECOVERY_MAGIC, sizeof(QCOM_MACOS_RECOVERY_MAGIC) - 1)) {",
            "media->recovery_pending = 1;", "status = EFI_NOT_READY;",
            'if (status == EFI_SUCCESS) {\n        media->stage = "log";',
            "status = boot_log_disk_read(disk, &original, edges[QCOM_MACOS_LOG], 4096, data);",
            "media->verified = status != BOOT_LOG_NO_MEDIA && status != BOOT_LOG_MEDIA_CHANGED;",
            "static inline EFI_STATUS read_boot_log(",
            "*media = (struct boot_log_media){", ".automatic = media->automatic,",
            "status = boot_log_read_disk(", "if (status != EFI_SUCCESS) return EFI_ERROR(status)")
    ordered("firmware/loader/qcom_macos_start.c", "static const char *begin_auto_boot(",
            "st = read_boot_log(bs, esp, block, &first, &media);", "const int nvme = media.nvme || media.nvme_path;",
            "if (media.recovery_pending)", 'return "FASTBOOT_RECOVERY_PENDING";',
            'if (nvme && !media.verified) return "FASTBOOT_NVME_MEDIA";', "if (!store_attempt(root, &next))")
    ordered("firmware/installer/nvme_plan.h", f"NVME_PLAN_BLOCK = {BLOCK},",
            "NVME_PLAN_CHUNK_BLOCKS = NVME_CHUNK / NVME_PLAN_BLOCK")
    ordered("firmware/recovery/layout.h", "static inline EFI_STATUS recovery_write_verified(",
            "io->transfer(lba, bytes, data, 1)", "if (!status) status = io->flush()",
            "if (!status) status = io->transfer(lba, bytes, io->readback, 0)", "if (status) return status",
            "boot_log_equal(data, io->readback, bytes) ? EFI_SUCCESS : EFI_DEVICE_ERROR",
            "table->edges[QCOM_MACOS_LOG] = table->edges[QCOM_MACOS_PARTITIONS] - log_size;",
            "disk->data_blocks != (table->edges[QCOM_MACOS_LOG] - table->edges[QCOM_MACOS_DATA]) / scale")
    ordered("firmware/installer/nvme_install.c", "static EFI_STATUS blocks(",
            "REQUIRE(length && length <= NVME_CHUNK && length % media.BlockSize == 0", "#ifdef QCOM_MACOS_RECOVERY_RESET",
            "if (writing)", "scale = NVME_PLAN_BLOCK / media.BlockSize",
            "REQUIRE(length == NVME_PLAN_BLOCK && (lba == data_lba || lba == data_lba - scale))", "#endif",
            "if (!same_disk()) return BOOT_LOG_MEDIA_CHANGED", "disk->WriteBlocks(disk, media.MediaId,",
            "!boot_log_same_parent(candidate.path, &reset_esp)", "recovery_ufs_lun0(&candidate)",
            "nvme_j3_namespace(&candidate, &nsid)", "if (found != 1) return EFI_NOT_FOUND",
            "first = qcom_macos_full[QCOM_MACOS_DATA].first_4k", "data_pages = (full_mib - 33) * 256 - first;",
            "data_lba = first * (4096 / sector);", "static EFI_STATUS revalidate(", "TRY(identify())",
            "generation != media.MediaId", "selected->nsid != target_nsid",
            "selected->sector != media.BlockSize", "selected->sectors != media.LastBlock + 1",
            "selected->data_blocks != data_pages", "!boot_log_equal(selected->fingerprint, fingerprint, 32)",
            "static EFI_STATUS reset_target(", "boot_log_path(bs, loaded->DeviceHandle, &reset_esp)",
            "parent.hd = NULL", "probe_target(recovery_ufs_lun0(&parent), selected)", "CABLE.RDY",
            "if (status == EFI_NOT_FOUND) {", "*marker = NULL", "return close;", "return status ? status : close;",
            "reset_target(image, &selected, &marker)", "if (marker) {", "recovery_cable(", "return status;",
            "recovery_reset_probe(bs, image, &selected, &io)", "qcom_macos_recovery_menu(",
            "TRY(revalidate(&selected))", "#ifdef QCOM_MACOS_RECOVERY_RESET",
            "recovery_reset_data(system_table, image, choice.mode, local, &selected, &io)", "return result;", "#else")
    ordered("firmware/recovery/menu.c", *MENU_STATE,
            "[QCOM_MACOS_RECOVERY_CHECK] = disk && !interrupted && "
            "(offline || local == QCOM_MACOS_RESET_ALLOWED || local == QCOM_MACOS_RESET_READY)",
            "[QCOM_MACOS_RECOVERY_FINISH] = disk && pending",
            "[QCOM_MACOS_RECOVERY_RESET_DATA] = disk && ((installed && local == QCOM_MACOS_RESET_ALLOWED) "
            "|| local == QCOM_MACOS_RESET_RETRY)",
            "static int confirm(", "if (!read_line(ui, prompt, reply,", "if (ch != expected[i]) return 0;",
            "static int confirm_write(", "if (!confirm(ui,", 'ui->ufs ? u"UFS0" : u"J3", 0)) return 0;',
            "if (request->mode == QCOM_MACOS_RECOVERY_RESET_DATA)", "if (!confirm(ui,", 'u"RESET", 0)) return 0;',
            "return confirm(", 'u"Y", 1);', "if (request->mode == QCOM_MACOS_RECOVERY_FINISH)",
            "return confirm(", 'u"FINISH", 1);', "select_action(&ui, target, local)",
            "mode == QCOM_MACOS_RECOVERY_FINISH || mode == QCOM_MACOS_RECOVERY_RESET_DATA",
            "if (!confirm_write(&ui, target, &request)) continue", "*choice = request",
            forbidden=r"if\s*\(\s*ufs\s*&&\s*local\s*>=\s*QCOM_MACOS_RESET_ALLOWED")
    ordered("firmware/recovery/transaction.h", "job->phase = QCOM_MACOS_RECOVERY_PREPARED;", "job->attempt = attempt;",
            "job->nsid = disk->nsid;", "job->controller, id->controller", "job->primary, id->primary",
            "job->backup, id->backup", "job->system_index, system_index", "job->boot_index, boot_index",
            "recovery_ready(", "!recovery_known_controller(id) || !job->attempt",
            "job->phase != QCOM_MACOS_RECOVERY_READY", "job->sectors != disk->sectors", "job->sector != disk->sector",
            "job->nsid != disk->nsid", "job->blocks != disk->data_blocks", "job->first != qcom_macos_full[QCOM_MACOS_DATA].first_4k",
            "!boot_log_equal(job->controller, id->controller", "!boot_log_equal(job->system_index, system_index",
            "!boot_log_equal(job->boot_index, boot_index", "!recovery_digest_is(job,")
    ordered(media, "return QCOM_MACOS_RECOVERY_TXN_BLOCK * (NVME_PLAN_BLOCK / disk->sector);", "static EFI_STATUS resume_job(",
            "REQUIRE(recovery_ready(job, disk, io->identity, &gpt, manifest.system_index, manifest.boot_index))",
            "#ifdef QCOM_MACOS_RECOVERY_RESET", "REQUIRE(boot_log_equal(job->primary, io->identity->primary, 32) &&",
            "boot_log_equal(job->backup, io->identity->backup, 32))", "#endif",
            "else REQUIRE(boot_log_equal(&transaction, job, sizeof(transaction)))",
            "nvme_nxsb_valid(io->readback, disk->data_blocks) &&",
            "recovery_digest_is(io->readback, NVME_PLAN_BLOCK, transaction.nxsb)",
            "static EFI_STATUS write_verified(", "TRY(recovery_write_verified(io, lba, bytes, io->buffer))",
            "static EFI_STATUS write_checked(", "return write_verified(io, lba, bytes)",
            "static EFI_STATUS image_part(", "if (op == COMPARE_TARGET)",
            "TRY(io->transfer(lba, size, io->readback, 0))", "return recovery_digest_is(io->readback, size, digest)",
            "static EFI_STATUS prepare_data(", "recovery_prepare(&transaction, disk, io->identity, attempt,",
            "manifest.system_index, manifest.boot_index)", "TRY(write_checked(io, transaction_lba(disk), sizeof(transaction)))",
            "__builtin_memset(io->buffer, 0, NVME_PLAN_BLOCK)",
            "TRY(write_checked(io, gpt.edges[QCOM_MACOS_DATA], NVME_PLAN_BLOCK))", "TRY(io->revalidate(disk))",
            "return recovery_runtime_boot(disk->nsid, attempt);")
    ordered(media, "return recovery_runtime_boot(disk->nsid, attempt);", "#ifdef QCOM_MACOS_RECOVERY_RESET",
            "static EFI_STATUS check_reset_esp(", r'u"\\EFI\\Q8B\\STATE0.BIN"', r'u"\\EFI\\Q8B\\STATE1.BIN"',
            r'u"\\EFI\\Q8B\\SLOT0.BIN"', r'u"\\EFI\\Q8B\\SLOT1.BIN"', "i < sizeof(paths) / sizeof(*paths)",
            "root->Open(root, &file, paths[i], EFI_FILE_MODE_READ, 0)", "if (found == EFI_NOT_FOUND) continue;",
            "status = found ? found : EFI_UNSUPPORTED;", "break;", "return status ? status : close;",
            "static EFI_STATUS reset_source(", "recovery_known_controller(io->identity)",
            "boot_log_same_parent(whole.path, &esp)", "TRY(check_reset_esp(bs, loaded->DeviceHandle))",
            "TRY(check_gpt(io))", "esp.hd->PartitionNumber == 1",
            "esp.hd->PartitionStart == gpt.edges[QCOM_MACOS_EFI]", "boot_log_equal(esp.hd->Signature,",
            "#ifndef QCOM_MACOS_NVME_EMULATION", "QCOM_MACOS_RECOVERY_SYSTEM_INDEX",
            "REQUIRE(boot_log_equal(manifest.system_index, expected, 32))", "#endif",
            "nvme_digest(qcom_macos_lab_start, bytes, manifest.boot_index)", "int recovery_reset_probe(",
            "if (reset_source(bs, image, disk, io) ||",
            "io->transfer(transaction_lba(disk), NVME_PLAN_BLOCK, io->readback, 0)",
            "return QCOM_MACOS_RESET_BLOCKED", "if (job->phase == QCOM_MACOS_RECOVERY_READY)",
            "return resume_job(disk, io, 1) ? QCOM_MACOS_RESET_BLOCKED : QCOM_MACOS_RESET_READY;",
            "if (job->phase == QCOM_MACOS_RECOVERY_PREPARED && job->attempt)",
            "recovery_prepare(&transaction, disk, io->identity, job->attempt, "
            "manifest.system_index, job->boot_index)",
            "if (boot_log_equal(&transaction, job, sizeof(transaction))) return QCOM_MACOS_RESET_RETRY;",
            "__builtin_memset(&transaction, 0, sizeof(transaction))",
            "if (!disk->installed || !boot_log_equal(&transaction, job, sizeof(transaction)))",
            "return QCOM_MACOS_RESET_BLOCKED;", "return QCOM_MACOS_RESET_ALLOWED;")
    ordered(media, "EFI_STATUS recovery_reset_data(",
            "REQUIRE(source == QCOM_MACOS_RESET_ALLOWED || source == QCOM_MACOS_RESET_READY || source == QCOM_MACOS_RESET_RETRY)",
            "if (finish) REQUIRE(source == QCOM_MACOS_RESET_READY)", "else if (check) REQUIRE(source != QCOM_MACOS_RESET_RETRY)",
            "else REQUIRE(mode == QCOM_MACOS_RECOVERY_RESET_DATA && source != QCOM_MACOS_RESET_READY)", "if (!finish && !check)",
            "TRY(recovery_embedded_load(", "if (check) {", "TRY(image_range(io, NULL, disk, QCOM_MACOS_SYSTEM, COMPARE_TARGET))",
            "} else {", "TRY(image_part(io, NULL, gpt.edges[QCOM_MACOS_SYSTEM], NVME_CHUNK, system_index[0], COMPARE_TARGET))",
            "TRY(io->revalidate(disk))", "TRY(check_gpt(io))",
            "TRY(io->transfer(transaction_lba(disk), NVME_PLAN_BLOCK, io->readback, 0))",
            "REQUIRE(boot_log_equal(io->readback, &transaction, sizeof(transaction)))",
            "if (source != QCOM_MACOS_RESET_RETRY) TRY(check_data(io, disk->data_blocks, 0))",
            "if (check) return EFI_SUCCESS;", "if (finish)", "TRY(resume_job(disk, io, 0))",
            "__builtin_memset(io->buffer, 0, NVME_PLAN_BLOCK)",
            "TRY(write_checked(io, transaction_lba(disk), NVME_PLAN_BLOCK))",
            "TRY(check_gpt(io))", "return check_data(io, disk->data_blocks, 0);", "GetNextMonotonicCount(&attempt)",
            "REQUIRE(attempt)",
            "return prepare_data(io, disk, attempt);",
            "#endif", "static EFI_STATUS execute(")
    ordered("board/runtime/qcom_macos_recovery_data.c", "if (ok && !fresh) ok = checkpoint(fd, s->request.bytes);",
            "static int install(", "!check_device(s, true)", 'NEWFS, "-b", "4096"', "RESTORE, &count",
            "!check_device(s, false)", 'FSCK, "-n"', "!mount_data(s, true)", "!verify_template(s->source, s->mount)",
            "!release_data(s)", "static bool close_job(", "!current_grant(s)", "!volume_unmounted(s)",
            'success ? CFSTR("Q8BRecoveryComplete")', "static int run_data(", "result = install(s, &stage)",
            "if (!result && !s->request.image && (!s->provider || !close_job(s, true)))")
    ordered("board/drivers/ShengUfs/QcomMacosRecoveryStorage.h", "QCOM_MACOS_RECOVERY_TXN_BLOCK == qcomMacosV3::kSystemLast",
            "QCOM_MACOS_RECOVERY_TXN_BLOCK + 1 == qcomMacosV3::kDataFirst", '{ "q8b-ufs-lun", nvme ? nullptr : "0" }',
            "static bool matchesController (", "hostQueryReadDesc (5, index, descriptor,",
            "matchesDigest (descriptor + 2, descriptor[0] - 2, prepared.controller)",
            "static bool matchesDisk (", "prepared.nsid != boot.nsid",
            "prepared.sectors != (boot.nsid ? gNvme.sectorCount : qcomMacosV3::lunBlocks)",
            "prepared.first != qcomMacosV3::kDataFirst || prepared.blocks != qcomMacosV3::dataBlocks ()",
            "hostLun0Blocks () != qcomMacosV3::lunBlocks", "static bool prepare (",
            "prepared.phase == QCOM_MACOS_RECOVERY_PREPARED", "prepared.attempt == boot.attempt",
            "matchesDigest (&prepared,", "matchesDisk (scratch)", "static bool unchanged (",
            "!memcmp (scratch, &prepared, sizeof (prepared)) && matchesDisk (scratch)")
    ordered("board/drivers/ShengUfs/NativeUfsData.h", "buffer->getDirection () == kIODirectionOut && !gStoreOpen",
            "if (!qcomMacosRecovery::enableWrites (stages[index])) failed = true;", "if (failed)", "nativeApfsTransfer (",
            "job->unsigned64BitValue () != qcomMacosRecovery::boot.attempt",
            "return flush (abort ? Flush::Stop : Flush::Complete)",
            "while (online && available != allocated)", "qcomMacosRecovery::flushTarget ()", "closeNativeApfs ();",
            "purpose == Flush::Complete && (!writable || failed || isInactive () || !qcomMacosRecovery::confirm (stages[0]))")
    ordered("board/drivers/ShengUfs/RootCommands.h", "static bool hostWriteRecoveryReady (",
            "gStoreOpen || gLogOpen || hostSnapshotMode () || ready.nsid", "ready.phase != QCOM_MACOS_RECOVERY_READY",
            "gUfsReceiptIssued = true", "putBe32 (cdb + 2, QCOM_MACOS_RECOVERY_TXN_BLOCK)", "cdb[8] = 1",
            "hostScsiDir (slot, 0, cdb", "hostFlushLun0 ()")
    ordered("board/drivers/ShengUfs/NativeUfs.cpp", "static bool enableWrites (",
            "unchanged (block) &&", "hostStoreOpen (qcomMacosV3::kDataFirst, qcomMacosV3::dataBlocks ())",
            "static bool confirm (", "if (gHostPanic || gStoreOpen || gLogOpen", "!validApfsSuperblock (block)",
            "if (!unchanged (block)) return false;", "ready->phase = QCOM_MACOS_RECOVERY_READY;",
            "memcpy (ready->nxsb, nxsb, sizeof (nxsb))", "digest (ready,",
            "gNvme.write4k (QCOM_MACOS_RECOVERY_TXN_BLOCK, 1, ready) && gNvme.flush ()",
            "hostWriteRecoveryReady (*ready)",
            "hostRead4k (0, QCOM_MACOS_RECOVERY_TXN_BLOCK, 1, readback) == kIOReturnSuccess",
            "!memcmp (ready, readback, sizeof (prepared))",
            "static const char *openNativeApfs (", "if (native_data_persist_gpt)",
            "hostRead4k (0, QCOM_MACOS_RECOVERY_TXN_BLOCK, 1, block) != kIOReturnSuccess",
            'if (!memcmp (block, QCOM_MACOS_RECOVERY_MAGIC, sizeof (QCOM_MACOS_RECOVERY_MAGIC) - 1)) return "Recovery pending";',
            "hostRead4k (0, qcomMacosV3::kDataFirst, 1, block)", "hostStoreOpen (qcomMacosV3::kDataFirst, qcomMacosV3::dataBlocks ())")
    if errors:
        raise ValueError("\n".join(errors))


if __name__ == "__main__":
    from verify_tla_conformance import run_tlc_specs

    check_boot_slot_update()
    check_recovery_data_reset()
    errors = run_tlc_specs(("BootSlotUpdate", "RecoveryDataReset"))
    for error in errors:
        print(error, file=sys.stderr)
    raise SystemExit(bool(errors))
