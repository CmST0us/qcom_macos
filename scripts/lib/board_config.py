#!/usr/bin/env python3
"""Read Q8B defconfigs as data shared by Make and the image builders."""
import re
import stat
import sys
from pathlib import Path

from ufs_layout import ALIGN, BLOCK, EARLY_LOG, FULL, LAYOUT_VERSION


DEFAULT = "q8b_macos27_edl_standalone_defconfig"


def config_path(name):
    if not re.fullmatch(r"[a-zA-Z0-9_-]+_defconfig", name):
        raise ValueError(f"Invalid Q8B_CONFIG: {name!r}")
    return Path("configs") / name


def selected_config(root=Path(".")):
    selected = root / ".q8b-config"
    return selected.read_text().rstrip("\n") if selected.exists() else DEFAULT


# These names select existing release directories. Keep each bound to its role.
ROLE_TARGETS = {
    ("dualboot", "smp"): "q8b-macos27-dualboot-dev",
    ("standalone", "smp"): "q8b-macos27-edl-standalone",
    ("standalone", "single"): "q8b-macos27-edl-singlecore",
    ("standalone", "data-init"): "q8b-macos27-edl-persistent-data",
    ("standalone", "cpu-metal"): "q8b-macos27-edl-cpu-metal",
    ("standalone", "adreno-metal"): "q8b-macos27-edl-adreno",
}


def _board_fields(layout: str, profile: str) -> dict[str, str]:
    # The original dual-boot GPT reserves the space between EFI and userdata
    # for Ubuntu. Both standalone GPT versions use the same outer boundaries.
    dual = layout == "dualboot"
    efi_blocks = 256 * ALIGN if dual else FULL.efi_blocks
    userdata_first = 23_658_752 if dual else FULL.system_first
    userdata_end = FULL.total - ALIGN
    fields = {
        "Q8B_BOOT_MODE": "oneshot" if dual else "auto",
        "Q8B_FLASH_METHOD": "adb-dev" if dual else "edl",
        "Q8B_WANT_DATA_RAMDISK": "1" if profile in ("data-init", "cpu-metal") else "0",
        "Q8B_LUN0_TOTAL_SECTORS": str(FULL.total),
        "Q8B_SECTOR_SIZE": str(BLOCK),
        "Q8B_EFI_FIRST_LBA": str(ALIGN),
        "Q8B_EFI_LAST_LBA": str(ALIGN + efi_blocks - 1),
        "Q8B_ESP_SIZE_MIB": str(efi_blocks // ALIGN),
        "Q8B_USERDATA_FIRST_LBA": str(userdata_first),
        "Q8B_USERDATA_LAST_LBA": str(userdata_end - 1),
        "Q8B_USERDATA_BLOCKS": str(userdata_end - userdata_first),
        "Q8B_BOOTLOG_BLOCKS": str(FULL.log_blocks),
        "Q8B_EARLYLOG_START_LBA": str(EARLY_LOG),
        "Q8B_EARLYLOG_COUNT": str(ALIGN - EARLY_LOG),
    }
    if profile == "adreno-metal":
        fields["Q8B_UFS_LAYOUT"] = str(LAYOUT_VERSION)
    return fields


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
    selectors = {"Q8B_TARGET_NAME", "Q8B_FLASH_LAYOUT", "Q8B_BOOT_PROFILE"}
    missing = selectors - cfg.keys()
    if missing:
        raise ValueError(f"{path}: missing keys: {', '.join(sorted(missing))}")
    layout = cfg["Q8B_FLASH_LAYOUT"]
    profile = cfg["Q8B_BOOT_PROFILE"]
    target = cfg["Q8B_TARGET_NAME"]
    if len(target) > 255:
        raise ValueError(f"{path}: Q8B_TARGET_NAME exceeds the directory name limit")
    expected_target = ROLE_TARGETS.get((layout, profile))
    if expected_target is None:
        raise ValueError(f"{path}: incompatible Q8B_FLASH_LAYOUT={layout} and Q8B_BOOT_PROFILE={profile}")
    if target != expected_target and (target.lower() in ROLE_TARGETS.values() or profile == "adreno-metal"):
        raise ValueError(f"{path}: Q8B_TARGET_NAME conflicts with Q8B_FLASH_LAYOUT={layout} "
                         f"and Q8B_BOOT_PROFILE={profile}")

    fields = _board_fields(layout, profile)
    unknown = cfg.keys() - selectors - fields.keys()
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
        raise SystemExit("Usage: board_config.py <defconfig> | --selected")
    try:
        if sys.argv[1] == "--selected":
            root = Path(__file__).resolve().parents[2]
            path = config_path(selected_config(root))
            parse_kv_config(root / path)
            print(path.name)
            raise SystemExit(0)
        config = parse_kv_config(Path(sys.argv[1]))
    except (OSError, ValueError) as error:
        raise SystemExit(str(error)) from None
    print(" ".join(f"{key}={value}" for key, value in config.items()))
