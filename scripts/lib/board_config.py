#!/usr/bin/env python3
"""Read QcomMacos board profiles as data shared by Make and the image builders."""
import re
import stat
import sys
from pathlib import Path

from ufs_layout import ALIGN, BLOCK, EARLY_LOG, LAYOUT_VERSION


RESIDENT_NAME = "radxa-q8b-macos"
RESIDENT = RESIDENT_NAME + "_defconfig"
LEGACY_RESIDENT = "radxa_q8b_macos27_edl_adreno_defconfig"
DEFAULT = RESIDENT
STORAGE = ("ufs", "nvme")
DEFAULT_STORAGE = "ufs"


def usb_device_ids(value):
    """USB peripheral descriptor supplied by the product owner."""
    if not re.fullmatch(r"[0-9a-fA-F]{4}:[0-9a-fA-F]{4}", value):
        raise ValueError("QCOM_MACOS_USB_DEVICE_ID must be VVVV:PPPP")
    vendor, product = (int(field, 16) for field in value.split(":"))
    if vendor in (0, 0xffff) or product in (0, 0xffff):
        raise ValueError("QCOM_MACOS_USB_DEVICE_ID needs allocated vendor and product IDs")
    return vendor, product


def config_path(name):
    if name.startswith("q8b_macos27_"):
        name = "radxa_" + name
    if name in (RESIDENT_NAME, "radxa_q8b_macos27_adreno_defconfig"):
        name = RESIDENT
    if not re.fullmatch(r"[a-zA-Z0-9_-]+_defconfig", name):
        raise ValueError(f"Invalid QCOM_MACOS_CONFIG: {name!r}")
    return Path("configs") / name


def read_selection(root=Path(".")):
    """Read one snapshot. Original one-line selections have no disk preference."""
    selected = root / ".qcom-macos-config"
    if not selected.exists():
        selected = root / ".q8b-config"
    try:
        lines = selected.read_text(encoding="utf-8").splitlines()
    except FileNotFoundError:
        return DEFAULT, None
    if not 1 <= len(lines) <= 2:
        raise ValueError("Invalid .qcom-macos-config: expected a defconfig and optional QCOM_MACOS_STORAGE")
    name = config_path(lines[0]).name
    if name == LEGACY_RESIDENT:
        name = RESIDENT
    if len(lines) == 1:
        return name, None
    key, _, storage = lines[1].partition("=")
    if key not in ("QCOM_MACOS_STORAGE", "Q8B_STORAGE") or storage not in STORAGE:
        raise ValueError("Invalid .qcom-macos-config: QCOM_MACOS_STORAGE must be ufs or nvme")
    return name, storage


def selected_config(root=Path(".")):
    return read_selection(root)[0]


# These names select existing release directories. Keep each bound to its role.
ROLE_TARGETS = {
    ("dualboot", "smp"): "radxa-q8b-macos27-dualboot-dev",
    ("standalone", "smp"): "radxa-q8b-macos27-edl-standalone",
    ("standalone", "single"): "radxa-q8b-macos27-edl-singlecore",
    ("standalone", "data-init"): "radxa-q8b-macos27-edl-persistent-data",
    ("standalone", "cpu-metal"): "radxa-q8b-macos27-edl-cpu-metal",
    ("standalone", "adreno-metal"): "radxa-q8b-macos27-edl-adreno",
}


def _board_fields(layout: str, profile: str) -> dict[str, str]:
    from legacy_ufs import FULL

    # The original dual-boot GPT reserves the space between EFI and userdata
    # for Ubuntu. Both standalone GPT versions use the same outer boundaries.
    dual = layout == "dualboot"
    efi_blocks = 256 * ALIGN if dual else FULL.efi_blocks
    userdata_first = 23_658_752 if dual else FULL.system_first
    userdata_end = FULL.total - ALIGN
    fields = {
        "QCOM_MACOS_BOOT_MODE": "oneshot" if dual else "auto",
        "QCOM_MACOS_FLASH_METHOD": "adb-dev" if dual else "edl",
        "QCOM_MACOS_WANT_DATA_RAMDISK": "1" if profile in ("data-init", "cpu-metal") else "0",
        "QCOM_MACOS_LUN0_TOTAL_SECTORS": str(FULL.total),
        "QCOM_MACOS_SECTOR_SIZE": str(BLOCK),
        "QCOM_MACOS_EFI_FIRST_LBA": str(ALIGN),
        "QCOM_MACOS_EFI_LAST_LBA": str(ALIGN + efi_blocks - 1),
        "QCOM_MACOS_ESP_SIZE_MIB": str(efi_blocks // ALIGN),
        "QCOM_MACOS_USERDATA_FIRST_LBA": str(userdata_first),
        "QCOM_MACOS_USERDATA_LAST_LBA": str(userdata_end - 1),
        "QCOM_MACOS_USERDATA_BLOCKS": str(userdata_end - userdata_first),
        "QCOM_MACOS_BOOTLOG_BLOCKS": str(FULL.log_blocks),
        "QCOM_MACOS_EARLYLOG_START_LBA": str(EARLY_LOG),
        "QCOM_MACOS_EARLYLOG_COUNT": str(ALIGN - EARLY_LOG),
    }
    if profile == "adreno-metal":
        fields["QCOM_MACOS_UFS_LAYOUT"] = str(LAYOUT_VERSION)
    return fields


CAPABILITY_KEYS = {"QCOM_MACOS_NETWORK", "QCOM_MACOS_BLUETOOTH",
                   "QCOM_MACOS_TYPEC", "QCOM_MACOS_DISPLAY_AUDIO"}
# Environment validation needs field names, never the geometry of an archived release.
BOARD_KEYS = {"QCOM_MACOS_TARGET_NAME", "QCOM_MACOS_FLASH_LAYOUT", "QCOM_MACOS_BOOT_PROFILE", *CAPABILITY_KEYS,
              "QCOM_MACOS_BOOT_MODE", "QCOM_MACOS_FLASH_METHOD", "QCOM_MACOS_WANT_DATA_RAMDISK", "QCOM_MACOS_LUN0_TOTAL_SECTORS",
              "QCOM_MACOS_SECTOR_SIZE", "QCOM_MACOS_EFI_FIRST_LBA", "QCOM_MACOS_EFI_LAST_LBA", "QCOM_MACOS_ESP_SIZE_MIB",
              "QCOM_MACOS_USERDATA_FIRST_LBA", "QCOM_MACOS_USERDATA_LAST_LBA", "QCOM_MACOS_USERDATA_BLOCKS",
              "QCOM_MACOS_BOOTLOG_BLOCKS", "QCOM_MACOS_EARLYLOG_START_LBA", "QCOM_MACOS_EARLYLOG_COUNT", "QCOM_MACOS_UFS_LAYOUT"}


def ufs_config(cfg):
    """The archived XML packager and verifier use the original LUN 0 geometry."""
    if cfg["QCOM_MACOS_TARGET_NAME"] != RESIDENT_NAME:
        return cfg
    fields = _board_fields("standalone", "adreno-metal")
    if any(key in cfg and cfg[key] != value for key, value in fields.items()):
        raise ValueError("Board fields conflict with the Q8B UFS layout")
    return {**fields, **cfg}


def _read_assignments(path: Path) -> dict[str, str]:
    if ".." in path.parts or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]*", path.name):
        raise ValueError(f"{path}: invalid defconfig path")
    if path.parent.is_symlink() or not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"{path}: expected a regular defconfig file without symlinks")

    try:
        text = path.read_bytes().decode("utf-8")
    except UnicodeDecodeError as error:
        raise ValueError(f"{path}: invalid UTF-8 at byte {error.start}") from error

    cfg: dict[str, str] = {}
    for number, line in enumerate(text.replace("\r\n", "\n").split("\n"), 1):
        if not line.strip(" \t") or line.lstrip(" \t").startswith("#"):
            continue
        key, separator, value = line.partition("=")
        if key.startswith("Q8B_"):
            key = "QCOM_MACOS_" + key[4:]
            if key == "QCOM_MACOS_TARGET_NAME" and value.startswith("q8b-macos27-"):
                value = "radxa-" + value
        if not separator or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", key):
            raise ValueError(f"{path}:{number}: expected KEY=value")
        if key in cfg:
            raise ValueError(f"{path}:{number}: duplicate key {key}")
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", value):
            raise ValueError(f"{path}:{number}: invalid value for {key}")
        cfg[key] = value
    return cfg


def parse_kv_config(path: Path) -> dict[str, str]:
    """Return validated strings in file order. Invalid assignments raise ValueError."""
    cfg = _read_assignments(path)
    selectors = {"QCOM_MACOS_TARGET_NAME", "QCOM_MACOS_FLASH_LAYOUT", "QCOM_MACOS_BOOT_PROFILE"}
    missing = selectors - cfg.keys()
    if missing:
        raise ValueError(f"{path}: missing keys: {', '.join(sorted(missing))}")
    layout = cfg["QCOM_MACOS_FLASH_LAYOUT"]
    profile = cfg["QCOM_MACOS_BOOT_PROFILE"]
    target = cfg["QCOM_MACOS_TARGET_NAME"]
    if len(target) > 255:
        raise ValueError(f"{path}: QCOM_MACOS_TARGET_NAME exceeds the directory name limit")
    expected_target = ROLE_TARGETS.get((layout, profile))
    if expected_target is None:
        raise ValueError(f"{path}: incompatible QCOM_MACOS_FLASH_LAYOUT={layout} and QCOM_MACOS_BOOT_PROFILE={profile}")
    resident = profile == "adreno-metal" and target == RESIDENT_NAME
    reserved = {*ROLE_TARGETS.values(), RESIDENT_NAME}
    if not resident and target != expected_target and (target.lower() in reserved or profile == "adreno-metal"):
        raise ValueError(f"{path}: QCOM_MACOS_TARGET_NAME conflicts with QCOM_MACOS_FLASH_LAYOUT={layout} "
                         f"and QCOM_MACOS_BOOT_PROFILE={profile}")

    if resident:
        fields = {"QCOM_MACOS_BOOT_MODE": "auto", "QCOM_MACOS_ESP_SIZE_MIB": "512", "QCOM_MACOS_WANT_DATA_RAMDISK": "0"}
    else:
        fields = _board_fields(layout, profile)
    for key in CAPABILITY_KEYS:
        if cfg.get(key, "0") not in ("0", "1"):
            raise ValueError(f"{path}: {key} must be 0 or 1")
    unknown = cfg.keys() - selectors - fields.keys() - CAPABILITY_KEYS
    if unknown:
        raise ValueError(f"{path}: unknown keys for {profile}: {', '.join(sorted(unknown))}")
    # Compare canonical decimal strings directly so signs, padding and alternate
    # bases cannot acquire different meanings in Python, Make and the shell.
    for key, expected in fields.items():
        if key not in cfg:
            raise ValueError(f"{path}: missing key {key}")
        if cfg[key] != expected:
            raise ValueError(f"{path}: {layout}/{profile} requires {key}={expected}")
    return cfg


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("Usage: board_config.py <defconfig> | --selected | --storage")
    try:
        if sys.argv[1] in ("--selected", "--storage"):
            root = Path(__file__).resolve().parents[2]
            name, storage = read_selection(root)
            path = config_path(name)
            parse_kv_config(root / path)
            print(path.name if sys.argv[1] == "--selected" else storage or DEFAULT_STORAGE)
            raise SystemExit(0)
        config = parse_kv_config(Path(sys.argv[1]))
    except (OSError, ValueError) as error:
        raise SystemExit(str(error)) from None
    print(" ".join(f"{key}={value}" for key, value in config.items()))
