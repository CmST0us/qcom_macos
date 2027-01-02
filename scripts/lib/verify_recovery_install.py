"""Recovery 与统一部署计划的原生 LBA、盘上格式和授权边界。"""
from __future__ import annotations

import ast
import hashlib
import re
import struct
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch
from uuid import UUID

from verify_storage_recovery import _config, check_storage_receiver


def image_geometry() -> dict[str, int]:
    """Shared image ABI. No disk size or prebuilt APFS container participates."""
    from recovery_content import CHUNK, SYSTEM_BYTES
    from ufs_layout import ALIGN, BLOCK, EFI_BLOCKS, LAYOUT_VERSION, LOG_BLOCKS, ROOT_BLOCKS, ROOT_GUARD

    if (LAYOUT_VERSION != 3 or BLOCK != 4096 or ALIGN != 256 or LOG_BLOCKS != 8192 or ROOT_GUARD != 1024
            or CHUNK != 8 << 20 or SYSTEM_BYTES != ROOT_BLOCKS * BLOCK
            or divmod(SYSTEM_BYTES, CHUNK) != (2098, 4 << 20)
            or divmod(EFI_BLOCKS * BLOCK, CHUNK) != (64, 0)):
        raise ValueError("Layout v3 requires 64 EFI and 2099 System records, including the short System tail")
    return dict(SystemPages=ROOT_BLOCKS, SegmentPages=CHUNK // BLOCK,
                DataFirst=ALIGN + EFI_BLOCKS + ROOT_BLOCKS + ROOT_GUARD, LogPages=LOG_BLOCKS)


def _check_geometry(layout, geometry):
    """Calculate both GPTs' edges from the native count, independently of the layout object."""
    from ufs_layout import BLOCK
    from verify_tla_conformance import V3_ROLES

    sector = layout.sector_size
    scale = BLOCK // sector
    usable = (layout.sector_count // (256 * scale) - 1) * 256
    limit = usable - geometry["LogPages"]
    pages = limit - geometry["DataFirst"]
    if (pages <= 0 or layout.data_pages != pages or layout.data_bytes != pages * BLOCK
            or layout.log_first != limit or layout.store_first != geometry["DataFirst"] or layout.system_first != 131328):
        raise ValueError("The probed Data window differs from the APFS container length")
    primary, backup = layout.gpt()
    layout.validate_gpt(primary, backup)
    last = layout.sector_count - 1
    if (len(backup) != 16384 + sector or len(primary) != 16384 + 2 * sector
            or struct.unpack_from("<QQ", primary, sector + 24) != (1, last)
            or struct.unpack_from("<QQ", backup, 16384 + 24) != (last, 1)
            or struct.unpack_from("<Q", backup, 16384 + 72)[0] != last - 16384 // sector):
        raise ValueError("Backup GPT must use the physical last sector")
    edges = (256, 131328, geometry["DataFirst"], limit, usable)
    for image, table, header in ((primary, 2 * sector, sector), (backup, 0, 16384)):
        if struct.unpack_from("<QQ", image, header + 40) != (edges[0] * scale, usable * scale - 1):
            raise ValueError("GPT usable area differs from the aligned partition window")
        for i, (label, kind, ident) in enumerate(V3_ROLES):
            slot = struct.unpack_from("<16s16sQQQ72s", image, table + i * 128)
            if slot != (UUID(kind).bytes_le, UUID(ident).bytes_le, edges[i] * scale, edges[i + 1] * scale - 1,
                        0, label.encode("utf-16le").ljust(72, b"\0")):
                raise ValueError(f"GPT slot {i + 1} differs from the expected role or native range")
    return pages


def _check_manifest(plan, layout, storage, action, identity, system_index, efi_index):
    """Decode independently of the host serializer, including its in-memory record views."""
    from recovery_content import CHUNK, SYSTEM_BYTES
    from ufs_layout import ALIGN, BLOCK

    mode = {"install": 1, "update": 2, "repair": 3, "reset": 4}[action]
    medium = {"ufs": 1, "nvme": 2}[storage]
    sector = layout.sector_size
    install = action == "install"
    count, commit = (2166, 2100) if install else (2165, 2101)
    header = (b"Q8BINS02", mode, count, commit, sector, layout.sector_count, medium, 3, identity)
    if (len(plan.manifest) != 72 + 48 * count or struct.unpack_from("<8sIIIIQII32s", plan.manifest) != header
            or (plan.action, plan.storage, plan.fingerprint, plan.commit, len(plan.records))
            != (action, storage, identity, commit, count)):
        raise ValueError(f"StorageInstall {storage} {action} header or commit mismatch")

    def expect(i, lba, size, op, digest):
        record = plan.records[i]
        native = struct.unpack_from("<QII32s", plan.manifest, 72 + i * 48)
        if (native != (lba, size, op, digest)
                or native != (record.lba, record.size, record.op, record.digest)):
            raise ValueError(f"StorageInstall {storage} {action} invalid native record {i}")

    primary, backup = layout.gpt()
    main, mirror = (count - 1, count - 2) if install else (0, 1)
    table_op = 3 if install else 2
    expect(main, 0, 16384 + 2 * sector, table_op, hashlib.sha256(primary).digest())
    expect(mirror, layout.sector_count - 1 - 16384 // sector, 16384 + sector,
           table_op, hashlib.sha256(backup).digest())
    zeros = {size: hashlib.sha256(bytes(size)).digest() for size in (BLOCK, CHUNK, SYSTEM_BYTES % CHUNK)}
    for i, offset in enumerate(range(0, SYSTEM_BYTES, CHUNK)):
        size = min(CHUNK, SYSTEM_BYTES - offset)
        digest = system_index[i * 32:(i + 1) * 32]
        op = 4 if digest == zeros[size] else 3
        expect(i if install else i + 2, (131328 * BLOCK + offset) // sector, size, op if install else 2, digest)
    if install:
        expect(commit - 1, (layout.store_first - 1) * (BLOCK // sector), BLOCK, 4, zeros[BLOCK])
    for i, digest in enumerate(efi_index):
        expect(commit + i, (ALIGN * BLOCK + i * CHUNK) // sector, CHUNK, 4 if digest == zeros[CHUNK] else 3, digest)


def _check_storage_plans(work: Path) -> None:
    """Exercise real sector conversion and record counts using only local file metadata and an index."""
    import recovery_usb
    from storage_plan import build_storage_plan
    from storage_tcp import storage_target
    from recovery_content import CHUNK, SYSTEM_BYTES, SystemReader
    from ufs_layout import ALIGN, BLOCK, EFI_BLOCKS, LOG_BLOCKS

    # Logical lengths only. No System extent is requested by the plan builder.
    system = work / "system.img"
    with system.open("wb") as source:
        source.truncate(SYSTEM_BYTES)
    reader = SystemReader(system)
    esp = work / "esp.img"
    with esp.open("wb") as image:
        image.write(b"E")
        image.truncate(EFI_BLOCKS * BLOCK)
    zero = hashlib.sha256(bytes(CHUNK)).digest()
    efi = [hashlib.sha256(b"E" + bytes(CHUNK - 1)).digest()] + [zero] * 63
    index = b"".join(zero if i == 1 else hashlib.sha256(struct.pack("<I", i)).digest()
                     for i in range(2099))
    geometry = image_geometry()
    minimum = geometry["DataFirst"] + LOG_BLOCKS + 2 * ALIGN
    # The real release pin is checked against the firmware separately. Substitute
    # only the index here so the verifier needs no release image or test package.
    with patch.object(recovery_usb, "SYSTEM_INDEX", hashlib.sha256(index).hexdigest()), \
            patch.object(reader, "read", side_effect=ValueError("StorageInstall read System while planning")), \
            patch.object(reader, "iter_chunks", side_effect=ValueError("StorageInstall scanned System while planning")):
        for storage, sector, count, action in (
                ("ufs", BLOCK, minimum + ALIGN + 13, "install"),
                ("nvme", 512, (1 << 32) + 1, "install"),
                ("nvme", BLOCK, minimum + ALIGN + 13, "update"),
                ("ufs", BLOCK, minimum, "repair"),
                ("ufs", BLOCK, minimum + 13, "reset"),
                ("nvme", 512, (1 << 32) + 1, "reset")):
            identity = hashlib.sha256(f"{storage}/{sector}/{count}".encode()).digest()
            disk = f"{sector}:{count}:{identity.hex()}"
            layout, probed = storage_target(storage, "192.0.2.1", disk, "192.0.2.2")
            if (layout.medium.lower(), layout.sector_size, layout.sector_count, probed) != (
                    storage, sector, count, identity):
                raise ValueError("StorageInstall did not preserve the selected medium, count or fingerprint")
            _check_geometry(layout, geometry)
            plan = build_storage_plan(layout, probed, action=action, esp=esp,
                                      system=reader if action == "install" else None, digests=index)
            _check_manifest(plan, layout, storage, action, identity, index, efi)
            plan.check_inputs()


def _edl_writes(path: Path) -> None:
    """Count actual write sites too. Ordered markers alone miss an inserted write."""
    tree = ast.parse(path.read_text(encoding="utf-8"))
    metadata = []
    guarded = set()
    batches = 0
    for node in ast.walk(tree):
        if isinstance(node, ast.If) and isinstance(node.test, ast.Name) and node.test.id == "install":
            guarded.update(child for stmt in node.body for child in ast.walk(stmt) if isinstance(child, ast.Call))
        if not isinstance(node, ast.Call):
            continue
        function = node.func
        if isinstance(function, ast.Name) and function.id == "_program":
            batches += 1
        if not isinstance(function, ast.Attribute):
            continue
        if function.attr == "put":
            metadata.append(node)
        if function.attr == "image" or (function.attr == "write" and
                not (isinstance(function.value, ast.Name) and function.value.id == "output")):
            raise ValueError(f"StorageInstall unexpected EDL write in {path.name} at line {node.lineno}")
    raw = [call for call in ast.walk(tree) if isinstance(call, ast.Call)
           and isinstance(call.func, ast.Attribute) and call.func.attr == "_write"]
    if len(raw) != 1 or batches != 2 or len(metadata) != 3 or not set(metadata) <= guarded:
        raise ValueError("StorageInstall EDL must restrict transaction and GPT writes to install")


def _storage_kit(ordered) -> None:
    # These are the release entry points. The actual plan binding above
    # follows the imported API, including when it delegates serialization.
    import storage_kit

    required = {"storage_plan", "storage_tcp", "storage_geometry", "install_boot", "release_names",
                "recovery_usb", "recovery_media", "installer_devices", "installer_media", "installer_ui",
                "installer_system", "installer_ipsw", "installer_tools"}
    if (not required <= set(storage_kit.MODULES)
            or "storage_firehose" not in storage_kit.USB_MODULES
            or "legacy_ufs" in (*storage_kit.MODULES, *storage_kit.USB_MODULES)):
        raise ValueError("StorageInstall package must ship the universal plan and transport modules")
    prebuilt = r"macos-data\.simg|--data-image|\b(?:DATA_IMAGE|DataImage|FULL|legacy_ufs|build_plan)\b"
    ordered("scripts/lib/build_plan.py", 'build-storage-kit.py"', '"--esp", self.esp', '"--system"',
            '"--receiver"', '"--recovery"', 'self.add("os-package",', "installer = self.kit / storage_kit.KIT",
            "installer, action,",
            '"--storage", self.storage, "--transport", self.transport')
    ordered("scripts/30-storage/build-storage-kit.py", "def publish(", "supports_ufs_esp(args.esp)",
            "build_handoff(args.esp, args.recovery, handoff)", "INDEX: table", "from storage_kit import main",
            "hashes[INDEX] != SYSTEM_INDEX", 'hashes["esp.img"]', "storage=list(kit.MEDIA)",
            "layout_version=LAYOUT_VERSION", 'data_mode="on-board"', "_check_inputs(revisions)", forbidden=prebuilt)
    ordered("scripts/lib/storage_kit.py", "INSTALLER_EFI as RECEIVER", 'command.add_argument("--storage"',
            "required=True", "development=False", "def _metadata(", 'info["data_mode"] != "on-board"',
            'info["system"]["sha256"] != IMAGE_SHA256', "files[INDEX] != SYSTEM_INDEX",
            "def _unpack(", 'args.action in ("install", "reset", "export", "verify")', "names.append(HANDOFF)",
            "def _system(", 'args.action in ("update", "repair", "reset", "verify")', "return None",
            'args.source == "installed"', "SystemReader(installer_system.prepare(", "def _tcp(",
            "storage_target(args.storage, args.tcp, args.disk, args.peer_ip)",
            "build_storage_plan(layout, fingerprint, action=args.action, esp=esp, system=system, digests=digests)",
            "if args.yes:", "transfer(args.tcp, plan,", "def _usb(", "if not args.yes:", "return",
            "storage_edl.bootstrap(args.storage,", "cable_fastboot.transfer(", "storage_edl.deploy(args.storage, args.action,",
            "def run(", "return _preview_install(args, info)", "system = _system(args, info, tools)",
            "installer_ui.connect(info, args)", 'esp = work / "esp.img"', 'if args.action in ("install", "reset"):',
            'if args.action == "install":', 'if args.transport == "cable":',
            "session = secrets.token_hex(16)", "materialize(esp, work / HANDOFF, prepared, session=session)",
            "esp = prepared", "_tcp(args, esp, system,", "_usb(args, esp, system,", forbidden=prebuilt)
    ordered("scripts/lib/install_boot.py", "def handoff_index(", "hashlib.sha256(table).hexdigest() != SYSTEM_INDEX",
            "def build_handoff(", "table = handoff_index(esp, recovery)", '"::/EFI/Q8B/CABLE.EFI"',
            '"::/EFI/Q8B/CABLE.RDY"], table', '"::/EFI/Q8B/CABLE.IDX"], table',
            '_add_delta(archive, "ready", esp, ready)', '_add_delta(archive, "cable", ready, cable)',
            "def materialize(", "_copy_esp(esp, image) != archive.comment", "offset + size > ESP_BYTES",
            'if layer == "cable" and session is None:', "continue", "image.seek(offset)", "image.write(data)")


def check_storage_install() -> None:
    import recovery_usb
    from storage_plan import CHUNK, CHECK, WRITE, ZERO
    from storage_tcp import PORT
    from recovery_media import SYSTEM_INDEX_SHA256
    from shngroot import IMAGE_SHA256
    from verify_tla_conformance import REPO_ROOT, source_order_checker

    geometry = image_geometry()
    _config("StorageInstall", dict(geometry, EspParts=64),
            "TypeOK Geometry TargetBinding WriteBoundary ExistingData ResetAuthorization Publication Acceptance",
            "TransferOrder Resolves")
    if (CHUNK, CHECK, WRITE, ZERO, PORT) != (8 << 20, 2, 3, 4, 54572):
        raise ValueError("StorageInstall record ABI or TCP4 port mismatch")
    transaction = (REPO_ROOT / "board/package/QcomMacosRecoveryTransaction.h").read_text(encoding="utf-8")
    pin = transaction.partition("#define QCOM_MACOS_RECOVERY_SYSTEM_INDEX")[2].partition("}")[0]
    digest = bytes(int(byte, 16) for byte in re.findall(r"0x[0-9a-fA-F]+", pin))
    if (digest.hex() != recovery_usb.SYSTEM_INDEX or digest.hex() != SYSTEM_INDEX_SHA256
            or recovery_usb.SYSTEM_SHA != IMAGE_SHA256):
        raise ValueError("StorageInstall and Recovery must use the same System release and SYSTEM.IDX")
    check_storage_receiver()
    errors = []
    ordered = source_order_checker("StorageInstall", REPO_ROOT, errors)
    _storage_kit(ordered)
    _edl_writes(REPO_ROOT / "scripts/lib/storage_edl.py")
    ordered("specs/tla/StorageInstall.tla", "Wire == [install |-> 1, update |-> 2, repair |-> 3, reset |-> 4]",
            "action |-> Wire[mode]", r'fault = "Menu6" => Offer.action \in {Wire.update, Wire.repair}',
            r"mode \in DOMAIN Wire")
    ordered("scripts/lib/storage_tcp.py", 'plan.action == "install"', "record.op == CHECK", "raise ValueError(",
            "def transmit(", "_require_tcp_plan(plan)", "plan.check_inputs()", "hashlib.sha256(plan.manifest)",
            '_message(connection, 1, b"H")', "_receive(connection, 64) != plan.fingerprint + digest",
            "connection.sendall(LENGTH.pack(len(plan.manifest)) + plan.manifest)",
            'CHECK: b"S", WRITE: b"SD", ZERO: b"SV"', "connection.sendall(plan.payload(index))",
            '_message(connection, index, b"V")', "written += record.size", '_message(connection, count, b"R")',
            "plan.check_inputs()", "connection.sendall(digest)", '_message(connection, count, b"F")',
            "TOTAL.unpack(", "if written != actual:", "def transfer(", "Q8BNvmeInstall.efi",
            "{INSTALLER_EFI} {plan.storage}", "mode = plan.action\n", "{mode} {address} {peer} {digest}")
    ordered("scripts/lib/qcom_macos_edl.py", "def _transfer(", "*self._memory_args", '"--lun", "0"',
            "self._parse_receipt(output, lba, blocks, writing)", "serial != self._serial",
            "raise FirehoseError(", forbidden=r'''["']--lun["'](?!,\s*["']0["'])''')
    ordered("scripts/lib/storage_firehose.py", "def _ufs_identity(", "ufs_layout_from_probe(",
            "def _check_range(", "min(1 << 32, self.namespace.layout.sector_count)",
            "def write(", "disk.serial is None", "if self.probe(source.parent) != disk:",
            "super().write(lba, source)", '("--memory", "Nvme", "--slot", "0")', '("--memory", "UFS")',
            "def deployment_session(", "disk = session.probe(work)", "disk.serial is None",
            "yield session", "session.reset()")
    ordered("scripts/lib/storage_edl.py", "def _image_batches(", "record.op not in allowed",
            "record.lba * sector != offset", "offset != (first_block + blocks) * BLOCK",
            "def _program(", "plan.check_inputs()", "target._write(batch.lba, batch.size)",
            "_mismatch(target, plan, batch)", "if mismatch is not None:", "def _require_single_slot(target):",
            "target.fetch(ALIGN * target.scale + first", 'for component in (b"EFI        ", b"Q8B        ")',
            '{b"STATE0  BIN", b"STATE1  BIN", b"SLOT0   BIN", b"SLOT1   BIN"}',
            "if any(name in markers for name, _, _ in entries(root)):", "raise ValueError(",
            "def _execute(", 'install = plan.action == "install"\n', 'reset = plan.action == "reset"\n',
            "transaction = store - target.scale", "_metadata(records[main], WRITE if install else CHECK, 0, primary)",
            "_metadata(records[mirror], WRITE if install else CHECK, tail, backup)",
            "_metadata(records[plan.commit - 1], ZERO, transaction, bytes(BLOCK))",
            "layout.root_blocks, check=not install or system is None", "ALIGN, layout.efi_blocks, check=False",
            "def check_data():", "if reset:", "if target.fetch(transaction, 2 * BLOCK) != headers:",
            "raise ValueError(", "elif target.fetch(store, BLOCK) != nxsb:", "raise ValueError(",
            "check_gpt()", "headers = target.fetch(transaction, 2 * BLOCK)", 'headers.startswith(b"Q8BREC01")',
            "raise ValueError(", "if reset and any(headers[:BLOCK]):",
            "raise ValueError(", "nxsb = headers[BLOCK:]", "validate_superblock(nxsb, layout.data_pages)",
            "if reset:\n            _require_single_slot(target)",
            "enumerate(system_batches", "_mismatch(target, plan, batch)", "if not install", "raise ValueError(",
            "if system is None:", "raise ValueError(", "_program(target, plan, batch)",
            'target.put("Recovery transaction", transaction, bytes(BLOCK))', "elif reset:", "check_data()",
            "for batch in efi_batches:", "_program(target, plan, batch)", "if install:",
            'target.put("backup GPT", tail, plan.payload(mirror))', 'target.put("primary GPT", 0, plan.payload(main))',
            "check_gpt()", "if not install:", "check_data()", "plan.check_inputs()",
            "deployment_session(", "def deploy(", "fingerprint = target.namespace.fingerprint",
            "build_storage_plan(target.layout, fingerprint", "(plan.storage, plan.action, plan.fingerprint) !=",
            "(storage, action, fingerprint)", "return _execute(")
    if errors:
        raise ValueError("\n".join(errors))
    with tempfile.TemporaryDirectory(prefix="qcom-macos-storage-plan-") as work:
        _check_storage_plans(Path(work))


def check_recovery_install() -> None:
    from apfs_partition import validate_superblock
    from nvme_layout import NvmeLayout
    from storage_geometry import ufs_layout_from_probe
    from ufs_layout import BLOCK
    from verify_tla_conformance import REPO_ROOT, sample_nxsb, source_order_checker

    constants = _config("RecoveryInstall", image_geometry(),
                        "TypeOK Geometry UserConsent TargetIsolation ExistingData WindowSafety "
                        "SegmentSafety ControlWrites Publication Acceptance", "WriteOrder RetryOrder Resolves",
                        samples=("UfsPages", "J3Sectors512"))

    # Check the four actual native-LBA extents in both copies. Include
    # unaligned tails and a 64-bit namespace outside TLC's integer range.
    ufs = [ufs_layout_from_probe(mem_type="UFS", lun=0, block_size=BLOCK, total_blocks=blocks)
           for blocks in (constants["UfsPages"], constants["UfsPages"] + 269, 1 << 32)]
    count = constants["J3Sectors512"]
    for layout in (*ufs, NvmeLayout(512, count), NvmeLayout(4096, count // 8), NvmeLayout(512, (1 << 32) + 1)):
        pages = _check_geometry(layout, constants)
        validate_superblock(sample_nxsb(pages=pages), pages)
        try:
            validate_superblock(sample_nxsb(pages=pages - 1), pages)
        except ValueError:
            pass
        else:
            raise ValueError("RecoveryInstall accepted a short NXSB")

    for bus, lun, sector, blocks in (("SPI", 0, BLOCK, constants["UfsPages"]),
                                     ("UFS", 1, BLOCK, constants["UfsPages"]),
                                     ("UFS", 0, 512, constants["UfsPages"]),
                                     ("UFS", 0, BLOCK, (1 << 32) + 1),
                                     ("UFS", 0, BLOCK, constants["DataFirst"] + constants["LogPages"] + 511)):
        try:
            ufs_layout_from_probe(mem_type=bus, lun=lun, block_size=sector, total_blocks=blocks)
        except ValueError:
            continue
        raise ValueError(f"RecoveryInstall accepted {bus} LUN {lun}, {blocks} × {sector}")

    # These are local source bindings. Running the model cannot establish a
    # firmware boot, a real flush or a successful board-side APFS mount.
    errors = []
    ordered = source_order_checker("RecoveryInstall", REPO_ROOT, errors)
    ordered("firmware/recovery/menu.c", "int qcom_macos_recovery_select_disk(", "static int confirm_write(",
            'ui->ufs ? u"UFS0" : u"J3"', 'u"EFI"', 'u"ERASE"',
            "if (!valid_disk(target)) target = NULL", "select_action(&ui, target, local)",
            "mode == QCOM_MACOS_RECOVERY_INSTALL", "mode == QCOM_MACOS_RECOVERY_REPAIR",
            "if (!confirm_write(&ui, target, &request)) continue", "*choice = request")
    ordered("firmware/recovery/layout.h", "whole = disk->sectors / mib",
            "table->edges[QCOM_MACOS_LOG] = table->edges[QCOM_MACOS_PARTITIONS] - log_size",
            "disk->data_blocks != (table->edges[QCOM_MACOS_LOG] - table->edges[QCOM_MACOS_DATA]) / scale",
            "last = disk->sectors - 1", "table->backup_lba = last - BOOT_GPT_BYTES / sector",
            "disk->ufs ? qcom_macos_ufs_disk_guid : qcom_macos_nvme_disk_guid", "boot_log_check_layout(")
    ordered("firmware/recovery/ufs_target.h", "recovery_ufs_lun0(", "target->hd",
            "boot_log_ufs_vendor(node, 0)", "boot_log_ufs_vendor(node, 1)",
            "address[0] == 0 && address[1] == 0", "recovery_ufs_identify(",
            "recovery_serial_digest(bytes + 2, bytes[0] - 2, digest)",
            'boot_log_equal(info.type, "UFS", 3)', "recovery_serial_digest(payload, length, digest)")
    ordered("firmware/recovery/media.c", 'boot_log_equal(m->magic, "Q8BMED03", 8)',
            "if (m->flags == FULL_MEDIA)", "REQUIRE(!universal_media(m))",
            "disk->ufs && !universal_media(&manifest)", "return QCOM_MACOS_MEDIA_INCOMPATIBLE",
            "if (disk->ufs) REQUIRE(universal_media(&manifest) && !lab && !slots && (!install || onboard))")
    ordered("firmware/installer/nvme_install.c", "static EFI_STATUS blocks(",
            "if (!same_disk()) return BOOT_LOG_MEDIA_CHANGED", "disk->WriteBlocks(",
            "recovery_ufs_lun0(&candidate)", "nvme_j3_namespace(&candidate, &nsid)",
            "if (found != 1) return EFI_NOT_FOUND", "sector != NVME_PLAN_BLOCK || media.RemovableMedia",
            "recovery_ufs_identify(bs, &target, current_identity.controller, target_model)",
            "static EFI_STATUS revalidate(", "selected->ufs != target_ufs", "TRY(identify())", "generation != media.MediaId",
            "selected->nsid != target_nsid", "selected->sector != media.BlockSize",
            "selected->sectors != media.LastBlock + 1", "selected->data_blocks != data_pages",
            "!boot_log_equal(selected->fingerprint, fingerprint, 32)", "qcom_macos_recovery_select_disk(",
            "qcom_macos_recovery_menu(",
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
            "write_checked(io, gpt.edges[QCOM_MACOS_DATA], NVME_PLAN_BLOCK)",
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
            "QCOM_MACOS_SYSTEM, system_check", "TRY(io->revalidate(disk))",
            "if (check_ready) return resume_job(disk, io, 0)",
            "if (lab)", "return recovery_runtime_boot(disk->nsid, 0)",
            "if (mode == QCOM_MACOS_RECOVERY_CHECK)", "QCOM_MACOS_EFI, COMPARE_TARGET",
            "return check_data(io, disk->data_blocks, 0)", "if (install)", "if (onboard)",
            "write_checked(io, gpt.edges[QCOM_MACOS_EFI], NVME_PLAN_BLOCK)", "QCOM_MACOS_SYSTEM, APPLY",
            "write_checked(io, 16 * (NVME_PLAN_BLOCK / sector), NVME_PLAN_BLOCK)",
            "write_checked(io, gpt.edges[QCOM_MACOS_LOG], NVME_PLAN_BLOCK)",
            "if (onboard) return prepare_data(", "TRY(blank_data(io, dir, sector, APPLY))",
            "TRY(check_data(io, disk->data_blocks, 0))", "TRY(io->revalidate(disk))",
            "if (finish) TRY(resume_job(", "QCOM_MACOS_EFI, APPLY", "if (install || finish)",
            "if (finish) TRY(resume_job(", "write_checked(io, gpt.backup_lba, gpt.backup_bytes)",
            "write_checked(io, 0, gpt.primary_bytes)", "TRY(check_gpt(io))", "if (finish)",
            "TRY(check_data(io, disk->data_blocks, 0))", "write_checked(io, transaction_lba(disk), NVME_PLAN_BLOCK)",
            "return check_data(io, disk->data_blocks, 0)")
    ordered("board/runtime/qcom_macos_recovery_data.h", f"QCOM_MACOS_BLOCK = {BLOCK}",
            f"QCOM_MACOS_DATA_FIRST = {constants['DataFirst']}", f"QCOM_MACOS_TAIL_BLOCKS = {constants['LogPages']} + 256",
            "r->initialize &&", "r->first == QCOM_MACOS_DATA_FIRST", "static bool allowed_window(",
            "valid_device_request(r)", "w->authorized && w->whole && w->writable && w->idle",
            "w->registry_id == r->registry_id", "w->first == r->first", "w->block_size == QCOM_MACOS_BLOCK",
            "w->size == r->bytes", "w->blocks == r->bytes / QCOM_MACOS_BLOCK")
    ordered("board/runtime/qcom_macos_recovery_data.c", "static bool checkpoint(", "u64(nx + 40) != blocks",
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
