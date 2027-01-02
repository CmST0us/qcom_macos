"""QcomMacos target selection and recipes shared by build, plan, why and make -n."""
from dataclasses import dataclass
from pathlib import Path
import shlex
import shutil
import sys

import install_options
import installer_tool_sources
import storage_kit
from board_config import (BOARD_KEYS, DEFAULT_STORAGE, LEGACY_RESIDENT,
                          RESIDENT, STORAGE, config_path, parse_kv_config, read_selection, usb_device_ids)
from build_graph import Task, ordered_tasks
from mk_edl_bundle import release_target
from release_names import RECOVERY_EFI, RECOVERY_IMAGES as RECOVERY_FILES, USB_WRITER
from resident_package_policy import RESIDENT_PROFILES, resident_runtime_name
from ufs_layout import ARCHIVE, DATA_IMAGE, LOADER, PACKAGE_FILES


PRODUCT = {"USB_HOST": "1", "QCOM_MACOS_USB_FASTBOOT": "1", "DPU_MODE": "3", "VIDEO_CODEC": "1", "GPU_MODE": "4"}
BUNDLES = {"release", "edl-bundle", "fastboot-bundle"}  # explicit development / archived XML targets
DISTRIBUTIONS = {"os-release", "ufs-release", "nvme-release"}
PACKAGES = DISTRIBUTIONS | {"os-package", "cable-release"}
KIT_CHECKS = {"verify-release", "verify-ufs-release", "verify-nvme-release"}
NVME_PRODUCERS = {"nvme-esp", "nvme-release", "qemu-nvme"}
NVME_TARGETS = NVME_PRODUCERS | {"nvme-commissioning-esp", "nvme-audio-esp", "verify-nvme-release"}
OFFLINE_RECOVERY = {"recovery-media", "recovery-rescue"}
RECOVERY_IMAGES = OFFLINE_RECOVERY | {"recovery-kit", "boot-slots", "boot-update"}
NVME_DEVICE = {"nvme-probe", "nvme-capture"} | {"nvme-" + action for action in install_options.ACTIONS}
UFS_DEVICE = {"flash-edl", "flash-fastboot", "flash-adb-dev"} | {"ufs-" + action for action in install_options.ACTIONS}
CONSUMERS = {"verify-ufs-release", "rehearse-install", "rehearse-esp-upgrade",
             "qemu-ufs", "ufs-commissioning-esp"}
DEPLOY = {prefix + action for prefix in ("", "os-") for action in install_options.ACTIONS}
DEVICE = NVME_DEVICE | UFS_DEVICE | DEPLOY | {"usb-smoke", "usb-boot-smoke"}
STORAGE_GOALS = {
    "commissioning-esp": "{}-commissioning-esp",
    "qemu-boot-health": "qemu-{}",
    **{name: "{}-" + name.removeprefix("os-") for name in DEPLOY},
}
UFS_GOALS = BUNDLES | CONSUMERS | UFS_DEVICE | {"ufs-release", "ufs-esp", "apfs-data"}
NVME_GOALS = NVME_TARGETS | NVME_DEVICE | (RECOVERY_IMAGES - OFFLINE_RECOVERY) | {"nvme-installer"}
ESP_PRODUCERS = BUNDLES | PACKAGES | {"esp-image", "boot-image", "ufs-esp", "nvme-esp", "qemu-smoke"}
ESP_BUILD_GOALS = ESP_PRODUCERS | RECOVERY_IMAGES | {"qemu-ufs", "qemu-nvme"}
UNIXNU = Path("third_party/UniXNU")
PROFILE = "macos-27.3-26C5035r"
WORK = Path("RadxaQ8B") / PROFILE / "RadxaQ8B_macos"
IPSW = UNIXNU / "out/ipsw/26C5035r"
ROOT_DISK = UNIXNU / "out" / WORK / "userdata"
ROOT_POLICY = ("board/board.toml", "board/scripts/policies", "scripts/lib/shngroot.py",
               "scripts/lib/extract_raw_windows.py", "scripts/lib/ufs_layout.py",
               UNIXNU / "profiles/os" / PROFILE, UNIXNU / "scripts")
MOUNT = Path("build/data-boot/runtime")
KERNEL_PYTHON = Path("build/data-boot/python")
SIDECARS = ("kernel.macho.gpuaddon", "kernel.macho.trustcache", "original.trustcache")
TRUST = ("141-22106-021.dmg.trustcache", "141-22145-021.dmg.aea.trustcache", "141-22233-021.dmg.aea.trustcache")
RECEIPTS = ("build-info.json", "SHA256SUMS")
ESP_READ_TOOLS = ("mcopy", "mdir")
SLOT_ESP_TOOLS = (*ESP_READ_TOOLS, "mformat", "mmd", "mshowfat", "mattrib")


def files(directory, names):
    return tuple(Path(directory) / name for name in names)


def local_path(value):
    path = Path(value).resolve()
    try:
        return path.relative_to(Path.cwd())
    except ValueError:
        return path


def resolve_goals(goals, config, preference, storage):
    """Expand generic targets once, before selecting recipes, tools or device paths."""
    if storage is not None and storage not in (*STORAGE, "both"):
        raise ValueError("QCOM_MACOS_STORAGE must be ufs, nvme or both")
    goals = set(goals)
    if len(goals & DEVICE) > 1 or (storage == "both" and goals & DEVICE):
        raise ValueError("Select one storage medium and one device operation per invocation")
    if "release" in goals and config in (RESIDENT, LEGACY_RESIDENT):
        goals.remove("release")
        goals.add("os-release")
    choice = storage or preference or DEFAULT_STORAGE
    # An explicit release also selects unqualified consumers in the same invocation.
    releases = goals & {"ufs-release", "nvme-release"}
    if releases and "os-release" not in goals and storage is None:
        choice = "both" if len(releases) == 2 else next(iter(releases)).split("-")[0]
    media = STORAGE if choice == "both" else (choice,)
    for key in goals & STORAGE_GOALS.keys():
        goals.remove(key)
        goals.update(STORAGE_GOALS[key].format(disk) for disk in media)
    requested = set()
    if goals & UFS_GOALS:
        requested.add("ufs")
    if goals & NVME_GOALS:
        requested.add("nvme")
    if storage and requested and requested != set(media):
        raise ValueError(f"--storage {storage} conflicts with the requested components: {sorted(goals)}")
    if len(requested) == 2:
        if goals & DEVICE:
            raise ValueError("Build and deploy for the same storage medium")
        choice = "both"
    elif requested:
        choice = requested.pop()
    return goals, choice


@dataclass(frozen=True)
class Target:
    config: Path
    profile: str
    boot_mode: str
    stage: str
    name: str
    usb: bool
    host: bool
    dpu: int
    video: bool
    network: bool
    bluetooth: bool
    typec: bool
    display_audio: bool
    full: bool
    gpu: str

    @classmethod
    def resolve(cls, goals, env, name):
        product = bool(goals & (NVME_TARGETS | NVME_DEVICE | RECOVERY_IMAGES | PACKAGES | {"ufs-esp", "boot-image"}))
        consuming = bool(goals & (CONSUMERS | KIT_CHECKS | {"ufs-install", "ufs-update", "ufs-repair", "ufs-reset"})) and not goals & BUNDLES
        standalone = bool(goals & (BUNDLES | PACKAGES | NVME_TARGETS | RECOVERY_IMAGES | {"stage", "esp-image", "boot-image", "ufs-esp",
                                             "qemu-smoke", "qemu-fastboot",
                                             "qemu-usb-boot", "usb-smoke", "usb-boot-smoke",
                                             "flash-edl", "flash-fastboot"}))
        preset = product or (consuming and not standalone)
        if preset:
            if name not in (RESIDENT, LEGACY_RESIDENT) and env.get("QCOM_MACOS_CONFIG_EXPLICIT") == "1":
                raise ValueError(f"The resident profile requires QCOM_MACOS_CONFIG={RESIDENT}")
            name = RESIDENT
        path = config_path(name)
        cfg = parse_kv_config(path)
        override = sorted(set(env) & (BOARD_KEYS | {"QCOM_MACOS_STAGE_NAME", "QCOM_MACOS_RELEASE_DIR", "QCOM_MACOS_ESP_IMAGE",
                                                 "QCOM_MACOS_IMAGE_DIR", "QCOM_MACOS_STAGE_DIR"}))
        if override:
            raise ValueError(f"DPU_MODE/VIDEO_CODEC: derived fields cannot be overridden: {', '.join(override)}")
        if standalone:
            for key in ("RADIO_TRIAL", "AQUA_MOTION", "VIDEO_4K60", "VIDEO_HDR10", "TRIAL_UART",
                        "TRIAL_TRACE", "RAM_FIRST_INSTALL", "LAN_PROBE", "WLAN_PROBE"):
                if env.get(key, "0") != "0":
                    raise ValueError(f"{key} conflicts with standalone DPU_MODE/VIDEO_CODEC")
            if (env.get("RAM_DATA_SEED") or env.get("RAM_SNAPSHOT")
                    or env.get("TRIAL_SESSION", "persistent") != "persistent"):
                raise ValueError("DPU_MODE/VIDEO_CODEC: separate standalone and RAM trial inputs")
        profile = cfg["QCOM_MACOS_BOOT_PROFILE"]
        values = {}
        for key, required in PRODUCT.items():
            default = required if preset or name == RESIDENT or key == "GPU_MODE" else "0"
            value = env.get(key, default)
            allowed = {"DPU_MODE": ("0", "2", "3"), "GPU_MODE": ("0", "1", "2", "3", "4")}
            if value not in allowed.get(key, ("0", "1")) or (preset and value != required):
                raise ValueError(f"Invalid {key}={value!r} for {name} (DPU_MODE/VIDEO_CODEC)")
            values[key] = value
        host = values["USB_HOST"] == "1"
        usb = values["QCOM_MACOS_USB_FASTBOOT"] == "1"
        dpu = int(values["DPU_MODE"])
        video = values["VIDEO_CODEC"] == "1"
        gpu = values["GPU_MODE"]
        native = profile == "adreno-metal"
        if name == RESIDENT and not usb and goals & (BUNDLES | {"esp-image", "qemu-smoke"}):
            raise ValueError("The universal boot image requires QCOM_MACOS_USB_FASTBOOT=1")
        if standalone:
            if host and profile not in ("cpu-metal", "adreno-metal"):
                raise ValueError("USB_HOST=1 requires a graphics profile")
            if ((dpu or video) and name not in (RESIDENT, LEGACY_RESIDENT)) or (native and gpu != "4"):
                raise ValueError("Standalone DPU_MODE/VIDEO_CODEC requires the native Adreno profile and GPU_MODE=4")
        if native and env.get("QCOM_MACOS_DATA_RAMDISK") and (standalone or preset):
            raise ValueError("Native APFS uses the Data partition. Remove QCOM_MACOS_DATA_RAMDISK")
        if "adreno-runtime" in goals and gpu not in ("3", "4"):
            raise ValueError("adreno-runtime requires GPU_MODE=3 or 4")
        if goals & BUNDLES and cfg["QCOM_MACOS_FLASH_LAYOUT"] != "standalone":
            raise ValueError("EDL bundles require a standalone layout")
        full = native and host and usb and dpu == 3 and video
        if goals & BUNDLES and goals & (CONSUMERS | KIT_CHECKS) and not full:
            raise ValueError("verify-release and os-package require the full Adreno USB DPU_MODE=3 VIDEO_CODEC=1 release")
        target = release_target(cfg, usb_host=host, usb_fastboot=usb, dpu_mode=dpu, video=video)
        stage = release_target({"QCOM_MACOS_TARGET_NAME": profile}, usb_host=host, usb_fastboot=False,
                               dpu_mode=dpu, video=video)
        return cls(path, profile, cfg["QCOM_MACOS_BOOT_MODE"], stage, target, usb, host, dpu, video,
                   cfg.get("QCOM_MACOS_NETWORK") == "1", host and cfg.get("QCOM_MACOS_BLUETOOTH") == "1",
                   cfg.get("QCOM_MACOS_TYPEC") == "1", cfg.get("QCOM_MACOS_DISPLAY_AUDIO") == "1",
                   full, gpu)


class Workspace:
    """Resolved paths and tool choices for both recipes and workspace commands."""

    def __init__(self, goals, env):
        selected, preference = read_selection()
        # The old J3-only kit is selected solely by its explicit Data and disk arguments.
        if "recovery-kit" in goals and not (env.get("QCOM_MACOS_RECOVERY_DATA") or env.get("QCOM_MACOS_RECOVERY_DISK")):
            goals = (set(goals) - {"recovery-kit"}) | {"os-package"}
        config = config_path(env.get("QCOM_MACOS_CONFIG") or selected).name
        # A temporary development profile has its own UFS-only layout.
        if config != selected and config not in (RESIDENT, LEGACY_RESIDENT):
            preference = None
        self.goals, self.storage = resolve_goals(goals, config, preference, env.get("QCOM_MACOS_STORAGE"))
        if config == LEGACY_RESIDENT and (self.storage != "ufs" or env.get("QCOM_MACOS_STORAGE")):
            config = RESIDENT
        self.env = env
        self.backend = env.get("QCOM_MACOS_BACKEND", "host")
        if self.backend not in ("host", "docker"):
            raise ValueError("QCOM_MACOS_BACKEND must be host or docker")
        self.image = env.get("QCOM_MACOS_DOCKER_IMAGE", "qcom-macos-builder:sdk-lite")
        self.python = env.get("QCOM_MACOS_PYTHON") or ("python3.13" if shutil.which("python3.13") else "python3")
        self.builder_python = "python3" if self.backend == "docker" else self.python
        self.target = Target.resolve(self.goals, env, config)
        self.transport = None
        self.out = local_path(env.get("QCOM_MACOS_OUT_DIR", "out"))
        self.dl = local_path(env.get("QCOM_MACOS_DL_DIR", "dl"))
        self.seed = local_path(env["QCOM_MACOS_DATA_RAMDISK"]) if env.get("QCOM_MACOS_DATA_RAMDISK") else None
        self.stage = Path("build/stage") / self.target.stage
        self.universal = self.target.config.name == RESIDENT
        if self.storage != "ufs" and not self.universal:
            raise ValueError(f"NVMe requires QCOM_MACOS_CONFIG={RESIDENT}")
        shared = self.out / "release" / self.target.name
        if self.universal and not self.target.full:
            # Keep development images separate from the product and from one another.
            shared = shared.parent / "variants" / self.target.stage
        self.esp = (shared if self.universal else Path("build/images") / self.target.name) / "esp.img"
        self.ufs_release = shared.with_name(shared.name + "-ufs") if self.universal else shared
        if not self.goals & BUNDLES and env.get("RESIDENT_RELEASE"):
            self.ufs_release = local_path(env["RESIDENT_RELEASE"])
        if env.get("QCOM_MACOS_INPUT_RELEASE"):
            # A single universal ESP supplies both offline installation targets.
            offline = bool(self.goals & OFFLINE_RECOVERY) and not self.goals & (UFS_GOALS | NVME_GOALS | KIT_CHECKS)
            if (self.storage == "both" and not offline) or self.goals & ESP_PRODUCERS:
                raise ValueError("--release-dir requires a single existing release")
            if self.goals & {"ufs-install", "ufs-update", "ufs-repair", "ufs-reset", "nvme-repair", "nvme-reset"}:
                raise ValueError("Use --install-dir for a portable installation kit")
            existing = local_path(env["QCOM_MACOS_INPUT_RELEASE"])
            if self.storage == "nvme" or offline or not (existing / "build-info.json").is_file():
                self.esp = existing / "esp.img"
            if self.storage == "ufs":
                self.ufs_release = existing
        if env.get("QCOM_MACOS_INPUT_RELEASE") and env.get("OS_INSTALL_DIR_EXPLICIT") == "1":
            raise ValueError("Choose either --release-dir or --install-dir")
        self.archived = bool(self.goals & BUNDLES or (env.get("RESIDENT_RELEASE") and not self.goals & PACKAGES)
                             or (env.get("QCOM_MACOS_INPUT_RELEASE") and (self.ufs_release / "build-info.json").is_file()
                                 and self.storage == "ufs"))
        self.release = self.ufs_release if self.archived and self.storage == "ufs" else self.esp.parent
        self.kit = local_path(env.get("OS_INSTALL_DIR") or self.out / "install")


class Plan(Workspace):
    def __init__(self, goals, env, *, device_args=None):
        super().__init__(goals, env)
        if self.goals & PACKAGES:
            if any(path.is_relative_to(self.kit) or self.kit.is_relative_to(path)
                   for path in (self.ufs_release, self.esp.parent)):
                raise ValueError("Choose separate release and installer directories")
        self.recipes = {}
        self.firmware()
        self.storage_recipes()
        self.kernels()
        self.graphics()
        self.images()
        self.package()
        self.consumers(device_args)
        self.recovery()
        self.tasks = self.select()

    def add(self, name, command, outputs=(), *, needs=(), sources=(), backend="host",
            environment=None, tools=(), publish=()):
        if name in self.recipes:
            raise ValueError(f"Duplicate task: {name}")
        inputs = list(map(Path, sources))
        if outputs:
            inputs += [Path(arg) for arg in command if str(arg).startswith("scripts/")]
            if command[0] == "bash":
                inputs.append(Path("scripts/lib/common.sh"))
        self.recipes[name] = Task(name, tuple(map(str, command)), tuple(needs), tuple(dict.fromkeys(inputs)),
                                  tuple(map(Path, outputs)), backend, environment or {}, tuple(tools), publish)

    def firmware(self):
        fw = Path("build/firmware")
        lz4 = Path("third_party/lz4/lib")
        publication = "scripts/lib/artifact_publish.py"
        efi_publish = (publication, "scripts/lib/release_names.py")
        # boot_log_reader.h also interprets the on-disk Recovery transaction.
        transaction = "board/package/QcomMacosRecoveryTransaction.h"
        efi_tools = ("clang", "lld-link", "file")
        if self.backend == "host":
            efi_tools += tuple(self.env[key] for key in ("LLVM_CLANG", "LLD_LINK") if self.env.get(key))
        self.add("build-uefi", ["bash", "scripts/10-firmware/build-uefi-apps.sh"],
                 files(fw, ("QcomMacosStart.efi", "QcomMacosFastboot.efi", "RadxaQ8BProbe.efi", "RadxaQ8BUfsProbe.efi", "RadxaQ8BRamTest.efi")),
                 sources=("firmware/loader", "firmware/probe", "firmware/fastboot",
                          "board/package/QcomMacosBootHealth.h", transaction, lz4, *efi_publish),
                 backend=self.backend, tools=("cc", *efi_tools))
        installer = ("firmware/installer", "firmware/recovery", "firmware/probe/uefi.h", "firmware/loader/boot_log_reader.h", transaction,
                     "firmware/loader/slot_extents.c", "firmware/loader/slot_extents.h",
                     "firmware/fastboot/fb_uefi_ext.h", UNIXNU / "drivers/Adreno740/NativeAdrenoSha256.cpp",
                     UNIXNU / "drivers/Adreno740/NativeAdrenoSha256.h", *efi_publish)
        self.add("fastboot-test-efi", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--qemu-fastboot"],
                 [fw / "QcomMacosFastbootTest.efi"], sources=self.recipes["build-uefi"].inputs,
                 backend=self.backend, tools=efi_tools)
        self.add("nvme-installer", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--nvme-installer"],
                 [fw / "Q8BNvmeInstall.efi"], sources=installer, backend=self.backend, tools=efi_tools)
        self.add("storage-installer", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--storage-installer"],
                 [fw / storage_kit.RECEIVER], sources=installer,
                 backend=self.backend, tools=efi_tools)
        self.add("ram-fastboot", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--ram-fastboot"],
                 [fw / "RadxaQ8BRamFastboot.efi"], sources=(*installer, "firmware/fastboot", "firmware/recovery",
                                                       "firmware/loader", "board/package/QcomMacosBootHealth.h"),
                 backend=self.backend, tools=efi_tools)
        self.add("qemu-ram-fastboot", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--qemu-ram-fastboot"],
                 backend=self.backend, tools=(*efi_tools, "qemu-system-aarch64", "mcopy", "mformat"))
        self.add("slot-manager", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--slot-manager"],
                 [fw / "QcomMacosSlotStart.efi"], sources=(*installer, "firmware/loader", "board/package/QcomMacosBootHealth.h",
                                                    "firmware/fastboot/boot_payload.h"),
                 backend=self.backend, tools=efi_tools)
        self.add("qemu-slots", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--qemu-slots"],
                 backend=self.backend, tools=("clang", "lld-link", "qemu-system-aarch64", "mcopy", "mformat"))
        self.add("qemu-slot-update", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--qemu-slot-update"],
                 backend=self.backend, tools=("clang", "lld-link", "qemu-system-aarch64", "mcopy", "mformat"))
        self.add("qemu-nvme-installer", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--qemu-nvme-installer"],
                 backend=self.backend, tools=("clang", "lld-link", "qemu-system-aarch64", "mcopy", "mformat"))
        self.add("recovery", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--recovery"],
                 [fw / RECOVERY_EFI], sources=(*self.recipes["slot-manager"].inputs, "firmware/recovery"),
                 backend=self.backend, tools=efi_tools)
        self.add("qemu-recovery", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--qemu-recovery"],
                 backend=self.backend, tools=("clang", "lld-link", "qemu-system-aarch64", "mcopy", "mformat"))
        self.add("ufs-inventory", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--ufs-inventory"],
                 [fw / "RadxaQ8BUfsInventory.efi"], sources=("firmware/recovery/ufs_probe.h",
                 "firmware/recovery/test_ufs_probe.c", "firmware/probe/uefi.h", *efi_publish),
                 backend=self.backend, tools=("clang", "lld-link"))
        self.add("build-darwinboot", ["bash", "scripts/10-firmware/build-darwinboot.sh"], [fw / "DarwinBoot.efi"],
                 sources=(UNIXNU / "build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi", publication),
                 backend=self.backend)
        usb_backend = self.backend
        if sys.platform == "darwin" and not self.env.get("USB_CC") and not shutil.which("aarch64-linux-gnu-gcc"):
            usb_backend = "docker"
        self.add("usb-fastboot", ["python3", "-B", "scripts/10-firmware/usb-fastboot.py"],
                 files("build/usb-fastboot", ("usb.efi", "usb.dtb", "usb.cpio.gz")),
                 sources=("firmware/fastboot", "firmware/loader/boot_log_reader.h", "firmware/probe/uefi.h", transaction,
                          lz4, self.dl / "q8b-usb"),
                 backend=usb_backend, tools=("aarch64-linux-gnu-gcc", "gcc"))

    def storage_recipes(self):
        self.add("userdata", ["bash", "scripts/30-storage/build-userdata.sh"],
                 files(ROOT_DISK, ("userdata-root.img", "userdata-root.json")), sources=ROOT_POLICY,
                 backend="host" if self.goals & (RECOVERY_IMAGES | PACKAGES) else self.backend)
        self.add("policies", ["bash", "scripts/30-storage/build-policies.sh"],
                 files(Path("build/root-policies") / PROFILE, ("OS/hashes.bin", "SystemOS/hashes.bin", "App/hashes.bin")),
                 sources=ROOT_POLICY, backend=self.backend)
        self.data_image = Path("build/images") / DATA_IMAGE
        self.add("apfs-data", [self.python, "-I", "-B", "scripts/30-storage/build-apfs-data.py",
                               "--output", self.data_image], [self.data_image],
                 sources=("scripts/lib/ufs_layout.py", "scripts/lib/apfs_partition.py",
                          IPSW / "141-22233-021.dmg"),
                 tools=("hdiutil", "diskutil", "fsck_apfs", "newfs_apfs", "mkbom", "ditto"))
        self.add("mount-runtime", ["bash", "scripts/30-storage/build-mount-runtime.sh"], files(MOUNT, SIDECARS),
                 sources=(*files("board/runtime", ("apfs_boot_util.c", "qcom_macos_login_trial.h",
                                                   "qcom_macos_radio_trial.h", "qcom_macos_snapshot_marker.h")),
                          UNIXNU / "scripts", *files(IPSW, TRUST)),
                 tools=("xcrun", "codesign", "python3"))
        self.add("test-ramblock-store", ["bash", "scripts/20-kernel/prepare-ramblock.sh"],
                 ["build/data-boot/RamBlock"], sources=(UNIXNU / "drivers/RamBlock", "board/patches/ramblock",
                 "board/scripts/test_qcom_macos_ram_trial.cpp", "third_party/lz4/lib", "scripts/lib/artifact_publish.py"),
                 tools=("cc", "c++", "patch"), backend="host" if self.goals & PACKAGES else self.backend)

    def ax210_inputs(self, names, *, required=False):
        # Optional firmware is consumed as a matching pair.
        override = self.env.get("QCOM_MACOS_AX210_FIRMWARE")
        directory = local_path(override) if override else self.dl / "q8b-ax210"
        pair = files(directory, names)
        return pair if required or all(path.is_file() for path in pair) else ()

    def kernels(self):
        source = ("scripts/20-kernel/prepare_unixnu.py", "scripts/20-kernel/kernel-workspace.sh",
                  "firmware/loader/slot_format.h", "firmware/loader/boot_slots.h",
                  *files("board", ("board.toml", "configs", "drivers", "dts", "feeds.toml", "package",
                                   "patches", "scripts", "soc-sc8280xp", "unixnu.lock")),
                  "board/runtime/qcom_macos_snapshot_marker.h", "board/runtime/qcom_macos_motion_report.h",
                  "third_party/pins.json", "third_party/UniXNU-sheng/drivers", "third_party/UniXNU-sheng/scripts",
                  "third_party/UniXNU-sheng/patches", "third_party/UniXNU-sheng/package", "third_party/UniXNU-sm8550-common",
                  *files(UNIXNU, ("drivers", "profiles", "scripts", "patches", "kits", "unixnu", "out/feeds",
                                  "components.toml", "feeds.toml")), IPSW / "kernelcache.decompressed")
        outputs = ("kernel/kernel.macho", "kernel/kernel.json", "kernel/kernel.map.json",
                   "tree/build/sheng-source-storage/root-policies.bin", "tree/build/sheng-source-storage/report.json")
        self.add("base-kernel", ["bash", "scripts/20-kernel/build-kernel.sh"], files(UNIXNU / "out" / WORK, outputs),
                 sources=source, needs=("xnu-headers", "test-ramblock-store"), tools=("clang", "xcrun", "dtc", "make"))
        self.add("xnu-headers", [self.python, "-I", "-B", "scripts/20-kernel/prepare_unixnu.py"],
                 [self.dl / "q8b-xnu-headers"])
        wifi = self.ax210_inputs(("iwlwifi-ty-a0-gf-a0-72.ucode", "iwlwifi-ty-a0-gf-a0.pnvm"))
        adsp = self.dl / "q8b-audio/qcadsp8280.mbn"
        self.add("adsp-firmware", [self.python, "-B", "scripts/20-kernel/adsp_firmware.py", adsp],
                 [adsp], tools=("curl",))
        for kind in ("data", "adreno", "radio", "video", "commissioning", "recovery"):
            gpu = kind not in ("data", "recovery")
            radio = kind in ("radio", "video", "commissioning") or (
                kind == "adreno" and (self.target.network or self.target.bluetooth))
            video = kind in ("video", "commissioning")
            full = kind == "commissioning" or (gpu and self.target.profile == "adreno-metal")
            inputs = list(source)
            needs = ["xnu-headers"]
            if gpu:
                inputs.extend(files(self.dl / "q8b-adreno", ("a660_gmu.bin", "a660_sqe.fw", "qcdxkmsuc8280.mbn")))
            if radio:
                inputs.extend(("third_party/WTLWireless", "third_party/QcaBluetooth", *wifi))
            if video:
                inputs.extend(("third_party/QcomIris", self.dl / "q8b-video/vpu20_p4_gen2_s6.mbn"))
            family = "data-boot" if not gpu else "commissioning" if kind == "commissioning" else "adreno"
            if kind == "recovery":
                family = "recovery"
            directory = Path("build") / family / "unixnu" / WORK
            flags = dict(QCOM_MACOS_BUILD_ADRENO=str(int(gpu)), QCOM_MACOS_BUILD_RADIO=str(int(radio)),
                         QCOM_MACOS_BUILD_VIDEO=str(int(video)), QCOM_MACOS_BOOT_BENCH=str(int(kind == "commissioning")),
                         QCOM_MACOS_NATIVE_APFS=str(int(full)))
            if kind == "recovery":
                flags["QCOM_MACOS_RECOVERY_BUILD"] = "1"
            # Recovery uses the firmware's USB services. Desktop kernels
            # discover their connectors and audio paths on the board.
            typec = self.target.typec and kind != "recovery"
            display_audio = self.target.display_audio and kind != "recovery"
            audio_trial = kind == "commissioning" and "nvme-audio-esp" in self.goals
            if typec:
                flags["QCOM_MACOS_BUILD_TYPEC"] = "1"
            if display_audio:
                flags["QCOM_MACOS_DISPLAY_AUDIO"] = "1"
            if audio_trial:
                flags["QCOM_MACOS_BUILD_AUDIO"] = "1"
            if typec or display_audio or audio_trial:
                needs.append("adsp-firmware")
                inputs.append("scripts/20-kernel/adsp_firmware.py")
            artifacts = [*outputs, ".config", "tree/build/xnu/owner-data-volume.h"]
            if not full:
                seed = self.seed or self.dl / "q8b-data-seed/data.dbr"
                needs.extend(("mount-runtime", "test-ramblock-store"))
                inputs.append(seed)
                flags["QCOM_MACOS_DATA_RAMDISK"] = str(seed)
                artifacts.append("runtime/inputs.json")
            kernel_outputs = files(directory, artifacts)
            if kind == "recovery":
                # kernel-workspace.sh prepares the interpreter used by the next recipe.
                kernel_outputs += files(KERNEL_PYTHON, ("bin/python3", "pyvenv.cfg"))
            self.add(kind + "-kernel", ["bash", "scripts/20-kernel/build-data-kernel.sh"], kernel_outputs,
                     needs=needs, sources=inputs, environment=flags, tools=("clang", "xcrun", "dtc", "make"))

    def graphics(self):
        tools = ("xcrun", "codesign", "ninja", "clang")
        metal = Path("build/adreno/nativemetal")
        self.add("adreno-metal-bundle", ["python3.12", "-B", "scripts/30-storage/build-adreno-metal.py"],
                 files(metal, ("NativeAdrenoMetal.bundle", "bundle-receipt.json")),
                 sources=(*files("board/runtime", (f"qcom-macos-nativemetal-{kind}.patch"
                                                  for kind in ("abi", "sysmem", "build", "probe"))),
                          UNIXNU / "drivers/Adreno740/NativeAdrenoABI.h", UNIXNU / "drivers/GopFramebuffer/NativeGOPWire.h"),
                 tools=(*tools, "rustup", "python3.12", "flex"))
        self.add("turnip-driver", ["bash", "scripts/30-storage/build-turnip-driver.sh"],
                 ["build/adreno/turnip/libvulkan_freedreno.dylib"],
                 sources=("scripts/30-storage/build-turnip-driver.py", UNIXNU / "drivers/Adreno740",
                          UNIXNU / "scripts/data/adreno-compiler-inputs.json", UNIXNU / "patches/mesa",
                          UNIXNU / "scripts/requirements-adreno-compiler.txt", "board/runtime/qcom-macos-turnip-darwin.patch"),
                 tools=(*tools, "flex", "glslangValidator"))
        self.add("lavapipe-driver", ["bash", "scripts/30-storage/build-lavapipe.sh"],
                 ["build/cpu-metal/mesa-q8b/src/gallium/targets/lavapipe/libvulkan_lvp.dylib"],
                 sources=("board/runtime/qcom_macos_shader_memory.h", "board/runtime/qcom-macos-lavapipe.patch",
                          "third_party/xnulinux/gpu/xnu-cpu-metal/patches/mesa"), tools=(*tools, "cmake"))
        runtime = [self.python, "-B", "scripts/30-storage/build-graphics-runtime.py"]
        bluetooth_files = ("ibt-0041-0041.sfi", "ibt-0041-0041.ddc")
        for name in ("adreno-runtime", "cpu-metal-runtime", "radio-runtime", "video-runtime"):
            args = runtime.copy()
            sources = ["board/runtime", "board/package/QcomMacosLoginLog.h", "board/package/QcomMacosBootLogSummary.h",
                       "scripts/lib/activation_diagnostics.py", "scripts/lib/resident_package_policy.py",
                       UNIXNU / "scripts", "third_party/xnulinux/gpu"]
            if self.target.display_audio or name in ("radio-runtime", "video-runtime"):
                sources.extend(("board/package/ShengAudioAbi.h", "board/package/RadxaQ8BAudioRing.h",
                                "third_party/UniXNU-sheng/hal/ShengAudioVolume.h"))
            if name == "cpu-metal-runtime":
                driver, root = "lavapipe-driver", Path("build/cpu-metal/runtime")
                variants = ("", "auth", "activation", "login")
                if self.target.display_audio:
                    args.append("--display-audio")
                    variants += (resident_runtime_name(False, False, True),)
            else:
                turnip = name == "adreno-runtime" and self.target.gpu == "3"
                driver = "turnip-driver" if turnip else "adreno-metal-bundle"
                root = Path("build/adreno") / ("turnip-runtime" if turnip else "native-runtime")
                args.extend(("--gpu", "3" if turnip else "4"))
                variants = ("auth",) if turnip else ("", "auth", "motion")
                resident = name == "adreno-runtime" and not turnip
                resident_bt = resident and self.target.bluetooth
                if resident_bt or name in ("radio-runtime", "video-runtime"):
                    sources.extend(("third_party/WTLWireless", "third_party/pins.json",
                                    "third_party/QcaBluetooth", "board/package/QcomMacosBtAddress.h",
                                    "board/scripts/qcom_macos_radio.py", "board/scripts/qcom_macos_ax210_fw.py",
                                    IPSW / "141-22233-021.dmg", *self.ax210_inputs(bluetooth_files, required=resident_bt)))
                if resident:
                    if self.target.network:
                        args.append("--network")
                    if resident_bt:
                        args.append("--bluetooth")
                    if self.target.display_audio:
                        args.append("--display-audio")
                    services = resident_runtime_name(self.target.network, resident_bt, self.target.display_audio)
                    if services:
                        variants += (services,)
                if name in ("radio-runtime", "video-runtime"):
                    args.append("--radio")
                    variants = ("radio", "radio-h4", "resident-radio-h4", "commissioning-login", "commissioning-audio")
                if name == "video-runtime":
                    args.append("--video")
                    variants = tuple(prefix + suffix for prefix in ("video", "video-radio", "video-radio-h4")
                                     for suffix in ("", "-4k60", "-4k60-hdr10"))
                elif name == "radio-runtime":
                    sources.append("board/runtime/qcom_macos_nvme_load.c")
            self.add(name, args, [root / variant / file for variant in variants for file in SIDECARS],
                     needs=("mount-runtime", driver), sources=sources, tools=("xcrun", "codesign"))
        self.add("test-cpu-metal-render", [*runtime, "--host-test"], needs=("lavapipe-driver",))

    def kernel(self):
        if self.target.profile == "adreno-metal":
            return "video-kernel" if self.target.video else "adreno-kernel"
        if self.target.profile in ("data-init", "cpu-metal"):
            return "data-kernel"
        return "base-kernel"

    def images(self):
        t = self.target
        flags = ["--dpu", str(t.dpu)] if t.dpu else []
        if t.video:
            flags.append("--video")
        if t.host and t.profile in ("cpu-metal", "adreno-metal"):
            flags.append("--usb-host")
        self.graphics_flags = flags
        config = ["--config", t.config]
        native = t.profile == "adreno-metal"
        common = ("scripts/lib/ufs_layout.py", "scripts/lib/artifact_publish.py",
                  "scripts/lib/resident_package_policy.py", "scripts/lib/display_log_decoder.py")
        if not native:
            common += ("scripts/lib/apfs_seed_layout.py", UNIXNU / "drivers/DarwinBoot/Test/packed_ramdisk.py")
        payload = [*common, "scripts/lib/stage_payload.py", UNIXNU / "scripts", "board/dts", "board/board.toml",
                   "board/configs", "board/soc-sc8280xp", *files(IPSW, TRUST)]
        if t.profile in RESIDENT_PROFILES:
            payload.append("board/runtime/desktop")
        deps = [self.kernel()]
        stage = ["bash", "scripts/30-storage/stage-payload.sh", "--profile", t.profile, "--boot-mode",
                 t.boot_mode, "--out-dir", self.stage, *flags]
        if t.profile == "adreno-metal":
            deps.append("adreno-runtime")
            stage.extend(("--memory-mib", "12256"))
        if t.network:
            stage.append("--network")
        if t.bluetooth:
            stage.append("--bluetooth")
        if t.display_audio:
            stage.append("--display-audio")
        if t.typec:
            stage.append("--typec")
            usb_id = self.env.get("QCOM_MACOS_USB_DEVICE_ID")
            if usb_id:
                usb_device_ids(usb_id)
                stage.extend(("--usb-device-id", usb_id))
        if t.profile == "cpu-metal":
            deps.append("cpu-metal-runtime")
        if self.seed:
            stage.extend(("--data-ramdisk", self.seed))
            payload.append(self.seed)
        sidecars = ["kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache", "kernel.macho.vroot",
                    "BOOT_ARGS.TXT", "AUTO_BOOT.FLAG" if t.boot_mode == "auto" else "BOOT_XNU.FLAG", "manifest.json"]
        if native:
            sidecars.append("kernel.macho.gpuaddon")
        elif self.kernel() != "base-kernel":
            sidecars.extend(("scratch-data.img", "kernel.macho.gpuaddon"))
        elif self.seed:
            sidecars.append("scratch-data.img")
        self.add("stage", stage, files(self.stage, sidecars), needs=deps, sources=payload,
                 backend=self.backend, tools=("dtc",))
        deps = ["build-uefi", "build-darwinboot", "stage"]
        args = [self.builder_python, "-B", "scripts/lib/mk_esp_image.py", *config, "--stage-dir", self.stage,
                *flags, "--firmware-dir", "build/firmware", "--out", self.esp]
        if t.usb:
            deps.append("usb-fastboot")
            args.extend(("--usb-dir", "build/usb-fastboot"))
        if self.universal:
            args.append("--auto-storage")
        modules = (*common, "scripts/lib/board_config.py")
        policy = ("scripts/lib/stage_payload.py", "board/package/LICENSE.NvmeHost", t.config)
        self.add("esp-image", args, [self.esp, self.esp.with_suffix(".json")], needs=deps, sources=(*modules, *policy),
                 backend=self.backend, tools=(*ESP_READ_TOOLS, "mformat", "mmd"))
        args = [self.builder_python, "-B", "scripts/lib/mk_edl_bundle.py", *config, "--esp-image", self.esp,
                "--userdata-image", ROOT_DISK / "userdata-root.img", "--out-dir", self.ufs_release, *flags]
        if t.usb:
            args.append("--usb-fastboot")
        if self.goals & BUNDLES:
            copy = self.env.get("QCOM_MACOS_COPY_USERDATA", "1" if t.full or t.config.name == RESIDENT else "0")
            if copy not in ("0", "1") or (t.full and copy == "0"):
                raise ValueError("QCOM_MACOS_COPY_USERDATA must be 0 or 1 and must be 1 for a complete XML bundle")
            if copy == "1":
                args.append("--copy-userdata")
        self.esp_readers = (*modules, "scripts/lib/mk_esp_image.py", "scripts/lib/mk_edl_bundle.py",
                            "scripts/lib/release_names.py")
        self.esp_validation = (*ROOT_POLICY, *policy, *self.esp_readers,
                               "scripts/50-verify/verify-resident-release.py", "scripts/10-firmware/usb-fastboot.py")
        self.validation = (*self.esp_validation, "scripts/lib/legacy_ufs.py", "scripts/lib/qcom_macos_edl.py",
                           "scripts/40-deploy/install-ufs.py")
        inputs = [*self.validation, "third_party/lz4/lib/LICENSE"]
        bundle_deps = ["esp-image", "userdata"]
        if native:
            args.extend(("--data-image", self.data_image))
            bundle_deps.append("apfs-data")
            self.validation += ("scripts/lib/apfs_partition.py",)
            inputs.append("scripts/lib/apfs_partition.py")
            inputs.extend([Path("docker/vendor") / ARCHIVE, self.dl / "q8b-261015" / LOADER])
        self.bundle = files(self.ufs_release, (*RECEIPTS, *(PACKAGE_FILES if native else PACKAGE_FILES[:10])))
        self.add("edl-bundle", args, self.bundle, needs=bundle_deps, sources=inputs,
                 backend=self.backend, tools=ESP_READ_TOOLS, publish=(self.ufs_release, "--out-dir", RECEIPTS[::-1]))

    def package(self):
        """Publish once. The board's disk geometry only exists at deployment."""
        receiver = self.recipes["storage-installer"].outputs[0]
        system = self.recipes["userdata"].outputs[0]
        command = [self.builder_python, "-I", "-B", "scripts/30-storage/build-storage-kit.py",
                   "--esp", self.esp, "--system", system, "--receiver", receiver,
                   "--recovery", Path("build/firmware") / storage_kit.RESET,
                   "--menu", self.recipes["recovery"].outputs[0],
                   "--runtime", "build/recovery/runtime/runtime.json", "--out", self.kit]
        if self.env.get("QCOM_MACOS_PUBLISH_URL"):
            from installer_ipsw import published_url
            command.extend(("--system-url", published_url(self.env["QCOM_MACOS_PUBLISH_URL"])))
        sources = [*self.esp_validation,
                   "scripts/30-storage/build-recovery-kit.py", "scripts/30-storage/build-recovery-media.py",
                   "scripts/40-deploy/install-nvme.py", "scripts/lib/recovery_kit.py",
                   "scripts/lib/recovery_fat.py", "scripts/lib/recovery_media.py",
                   UNIXNU / "LICENSE", UNIXNU / "drivers/DarwinBoot/LICENSE", "third_party/lz4/lib/LICENSE"]
        dependencies = ["esp-image", "userdata", "recovery", "recovery-runtime", "recovery-reset", "storage-installer"]
        # The build-time ESP verifier imports the two Firehose modules even for a TCP-only build.
        modules = (*storage_kit.MODULES, *storage_kit.USB_MODULES)
        sources.extend(Path("scripts/lib") / (name + ".py") for name in modules)
        loader = self.dl / "q8b-261015" / LOADER
        tools = Path("docker/vendor") / ARCHIVE
        cable = "cable-release" in self.goals or (loader.is_file() and tools.is_file())
        native_tools = [self.python, "-B", "scripts/lib/installer_tool_sources.py"]
        if cable:
            command.extend(("--loader", loader))
            sources.extend((loader, tools, installer_tool_sources.FASTBOOT_NOTICE))
            native_tools.append("--cable")
        sources.append("scripts/lib/installer_tool_sources.py")
        self.add("installer-tools", native_tools,
                 [item.path for item in installer_tool_sources.sources(cable=cable)],
                 sources=("scripts/lib/installer_tools.py", "scripts/lib/artifact_publish.py"), tools=("curl",))
        dependencies.append("installer-tools")
        receipts = (storage_kit.KIT, "release.json", "SHA256SUMS")
        outputs = files(self.kit, receipts)
        self.add("os-package", command, outputs, needs=dependencies,
                 backend=self.backend, sources=sources, tools=(*ESP_READ_TOOLS, "mshowfat"),
                 publish=(self.kit, "--out", receipts))

    def recovery(self):
        from recovery_media import INDEX, RUNTIME_FILES
        from recovery_kit import ARCHIVE as wired_zip, MANIFEST, PAYLOADS, SUMS

        root = self.out / "recovery"
        loader = self.recipes["recovery"].outputs[0]
        self.add("recovery-writer", [self.python, "-I", "-B", "scripts/40-deploy/write-recovery-usb.py",
                                     "--package", root], [root / USB_WRITER],
                 sources=("scripts/lib/recovery_usb.py", "scripts/lib/release_names.py", "scripts/lib/artifact_publish.py"),
                 publish=(root, "--package", (USB_WRITER,)))
        runtime = Path("build/recovery/runtime")
        seed = self.seed or self.dl / "q8b-data-seed/data.dbr"
        base = [self.python, "-I", "-B"]
        programs = Path("scripts/30-storage")
        suite = programs / "build-recovery-kit.py"
        storage = files("scripts/lib", ("recovery_fat.py", "nvme_layout.py", "storage_geometry.py", "nvme_install.py",
                                       "apfs_partition.py", "ufs_layout.py", "shngroot.py",
                                       "artifact_publish.py"))
        media = (*storage, "scripts/lib/recovery_media.py", "scripts/lib/recovery_content.py",
                 "scripts/lib/recovery_usb.py", "scripts/lib/release_names.py")
        # Runtime generation reads the device tree and runs UniXNU scripts directly,
        # even when a kernel rebuild produces byte-identical artifacts.
        self.add("recovery-runtime", [KERNEL_PYTHON / "bin/python3", "-I", "-B",
                 programs / "build-recovery-runtime.py", "--seed", seed],
                 files(runtime, (*RUNTIME_FILES, "runtime.json")),
                 needs=("recovery-kernel", "build-darwinboot", "mount-runtime"),
                 sources=(*media, "scripts/lib/stage_payload.py", "scripts/lib/apfs_seed_layout.py",
                          "scripts/lib/resident_package_policy.py", "scripts/lib/display_log_decoder.py",
                          programs / "build-graphics-runtime.py", "scripts/lib/activation_diagnostics.py",
                          "scripts/lib/firmware_clock.py", "scripts/lib/persistent_signin_check.py",
                          UNIXNU / "scripts", UNIXNU / "drivers/DarwinBoot/Test/packed_ramdisk.py",
                          UNIXNU / "profiles/os" / PROFILE / "profile.toml", UNIXNU / "profiles/arch/arm64e/profile.toml",
                          UNIXNU / "feeds.toml",
                          "board/board.toml", "board/dts", "board/feeds.toml", "board/soc-sc8280xp/soc.toml",
                          "board/runtime/qcom_macos_recovery_data.c", "board/runtime/qcom_macos_recovery_data.h",
                          "board/package/QcomMacosRecoveryProgress.h", seed),
                 tools=("xcrun", "codesign", "dtc"))
        recovery = self.recipes["recovery"]
        embedded = (*recovery.inputs, "scripts/10-firmware/embed-recovery.py",
                    programs / "build-recovery-media.py", *media, *self.esp_readers)
        self.add("recovery-lab", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--recovery-lab"],
                 ["build/firmware/QcomMacosApfsLab.efi"], needs=("recovery-runtime",), sources=embedded,
                 backend=self.backend, tools=recovery.tools)
        self.add("qemu-reset", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--qemu-reset"],
                 backend=self.backend, tools=("clang", "lld-link", "qemu-system-aarch64", "mcopy", "mformat"))

        # The boot artifacts validate the ESP against signed policies, without opening SHNGROOT.
        existing = bool(self.env.get("QCOM_MACOS_INPUT_RELEASE"))
        esp_needs = () if existing else ("esp-image",)
        esp_inputs = self.recipes["esp-image"].outputs if existing else ()
        slot_modules = ("scripts/lib/boot_slot_media.py", "scripts/lib/recovery_usb.py")
        slot_inputs = (*storage, *self.esp_validation, *esp_inputs, *slot_modules)
        version = self.env.get("QCOM_MACOS_BOOT_VERSION")
        manager = Path("build/firmware/QcomMacosSlotStart.efi")
        if self.goals & {"boot-update", "boot-slots"} and not version:
            raise ValueError("boot-update and boot-slots require --boot-version N")
        for goal, filename in (("boot-update", "UPDATE.BIN"), ("boot-slots", "esp.img")):
            binary = root / "slots" / filename
            command = [*base, programs / "build-boot-update.py", "--esp", self.esp, "--out", binary,
                       "--release", version or "0"]
            dependencies = list(esp_needs)
            tools = ESP_READ_TOOLS
            if goal == "boot-slots":
                dependencies.append("slot-manager")
                command.extend(["--manager", manager])
                tools = SLOT_ESP_TOOLS
            self.add(goal, command, [binary], needs=dependencies, sources=slot_inputs, tools=tools)

        shared = (suite, *media, *self.esp_readers, "scripts/lib/recovery_kit.py",
                  "scripts/lib/storage_plan.py", "scripts/lib/storage_tcp.py")
        needs = ["recovery", *esp_needs]
        sources = [*shared, *self.esp_validation, *esp_inputs, "scripts/40-deploy/install-nvme.py",
                   "scripts/lib/storage_firehose.py", "scripts/lib/qcom_macos_edl.py"]
        raw = self.recipes["userdata"].outputs[0]
        source = local_path(self.env["QCOM_MACOS_RECOVERY_SOURCE"]) if self.env.get("QCOM_MACOS_RECOVERY_SOURCE") else raw
        if source.name == INDEX and "recovery-media" in self.goals:
            raise ValueError(f"{INDEX} is only valid for recovery-rescue or recovery-reset")
        reset_raw = "recovery-reset" in self.goals and "recovery-media" not in self.goals and source == raw
        raw_needs = ("userdata",) if not existing or "userdata" in self.goals or reset_raw else ()
        raw_inputs = () if raw_needs else (raw,)

        def system_for(goal):
            # The embedded reset application always uses the build's own System index.
            if goal == "recovery-reset" and self.goals & PACKAGES:
                if "recovery-media" in self.goals and source == raw:
                    return root / "install" / INDEX, ("recovery-media",), ()
                return raw, ("userdata",), ()
            # Only index consumers can reuse the install disk's authenticated sidecar.
            if goal != "recovery-media" and goal in self.goals:
                if "recovery-media" in self.goals:
                    return root / "install" / INDEX, ("recovery-media",), ()
                if source != raw and source.is_dir() and (source / INDEX).is_file():
                    return source / INDEX, (), (source / INDEX,)
            if source == raw:
                return raw, raw_needs, raw_inputs
            return source, (), (source,)

        reset_source, reset_needs, reset_inputs = system_for("recovery-reset")
        reset_args = () if reset_source == raw else ("--source", reset_source)
        self.add("recovery-reset", ["bash", "scripts/10-firmware/build-uefi-apps.sh", "--recovery-reset", *reset_args],
                 [Path("build/firmware") / storage_kit.RESET], needs=("recovery-runtime", *reset_needs),
                 sources=(*embedded, *reset_inputs), backend=self.backend, tools=recovery.tools)

        data = local_path(self.env["QCOM_MACOS_RECOVERY_DATA"]) if self.env.get("QCOM_MACOS_RECOVERY_DATA") else None
        require_ufs = bool(self.goals & DISTRIBUTIONS or
                           (self.env.get("QCOM_MACOS_STORAGE") in ("ufs", "both") and self.goals & OFFLINE_RECOVERY))
        if require_ufs and (version or (data and "recovery-media" in self.goals)):
            raise ValueError("UFS Recovery requires a single-slot ESP and on-board APFS formatting")
        data_needs, data_inputs = (), ()
        if data == self.data_image and self.goals & (BUNDLES | {"apfs-data"}):
            data_needs = ("apfs-data",)
        elif data:
            data_inputs = (data,)

        def add_disk(goal, kind, options, dependencies, inputs, tools):
            directory = root / kind
            args = [*base, programs / "build-recovery-media.py", kind, "--loader", loader, "--out", directory, *options]
            outputs = (RECOVERY_FILES[kind], "release.json", "SHA256SUMS")
            if kind == "install":
                outputs += (INDEX,)
            if kind != "minimal":
                if require_ufs:
                    args.append("--require-ufs")
                path, system_needs, system_inputs = system_for(goal)
                args.extend(["--system" if path == raw else "--source", path])
                dependencies = (*dependencies, *system_needs)
                inputs = (*inputs, *system_inputs)
            self.add(goal, args, files(directory, outputs), needs=dependencies, sources=inputs, tools=tools)

        add_disk("recovery-minimal", "minimal", ("--require-ufs",), ("recovery",), shared, ())
        dependencies, inputs, tools = list(needs), list(sources), ESP_READ_TOOLS
        options = []
        if version:
            dependencies.append("slot-manager")
            inputs.extend(slot_modules)
            options.extend(["--boot-version", version, "--manager", manager])
            tools = SLOT_ESP_TOOLS
        options.extend(["--esp", self.esp])
        add_disk("recovery-rescue", "rescue", options, dependencies, inputs, tools)
        if data:
            dependencies.extend(data_needs)
            inputs.extend(data_inputs)
            options.extend(["--data-image", data])
        else:
            dependencies.append("recovery-runtime")
            options.extend(["--runtime", runtime])
        add_disk("recovery-media", "install", options, dependencies, inputs, tools)

        if "recovery-kit" in self.goals and (not data or not self.env.get("QCOM_MACOS_RECOVERY_DISK")):
            raise ValueError("recovery-kit requires --recovery-data SIMG and --recovery-disk SECTOR:COUNT")
        if "recovery-kit" not in self.goals:
            self.add("recovery-kit", [])
            return
        disk = self.env["QCOM_MACOS_RECOVERY_DISK"].split(":")
        if len(disk) != 2 or not all(part.isascii() and part.isdigit() for part in disk):
            raise ValueError("Use --recovery-disk SECTOR:COUNT in native sectors")
        from nvme_layout import NvmeLayout
        layout = NvmeLayout(*map(int, disk))
        directory = root / "wired"
        self.add("recovery-kit", [*base, suite, "--esp", self.esp, "--system", raw, "--out", directory,
                 "--recovery-efi", loader, "--sector-size", layout.sector_size,
                 "--sector-count", layout.sector_count, "--data-image", data],
                 files(directory, (*PAYLOADS, wired_zip, MANIFEST, SUMS)),
                 needs=(*needs, *raw_needs, *data_needs),
                 sources=(*sources, *raw_inputs, *data_inputs, UNIXNU / "LICENSE",
                          UNIXNU / "drivers/DarwinBoot/LICENSE", "third_party/lz4/lib/LICENSE"),
                 tools=ESP_READ_TOOLS)

    def consumers(self, device_args):
        env = self.env
        python = self.builder_python
        verify = Path("scripts/50-verify")
        existing = bool(env.get("QCOM_MACOS_INPUT_RELEASE"))
        dual_boot_test = ["--with-ufs"] if "qemu-ufs" in self.goals else []
        self.add("qemu-nvme", [self.python, "-I", "-B", verify / "verify-qemu-nvme.py", "--esp", self.esp,
                              *dual_boot_test],
                 needs=() if existing else ("esp-image",), tools=("qemu-system-aarch64",))
        producing = bool(self.goals & BUNDLES)
        upstream = ("edl-bundle",) if producing else ()
        inputs = list(self.validation)
        if not producing:
            inputs.extend(self.bundle)
        release = ["--release", self.ufs_release]
        self.add("verify-archive", [python, "-B", verify / "verify-resident-release.py", *release],
                 needs=upstream, backend=self.backend)
        installer = self.kit / storage_kit.KIT
        self.installer = installer
        self.add("verify-release", [self.python, "-I", "-B", installer, "verify"],
                 needs=("os-package",) if self.goals & PACKAGES else ())
        nvme_install = [self.python, "-I", "-B", "scripts/40-deploy/install-nvme.py"]
        nvme_files = ["--esp", self.esp, "--system", ROOT_DISK / "userdata-root.img"]
        builds_esp = not existing and self.goals & ESP_BUILD_GOALS
        nvme_upstream = ("esp-image",) if builds_esp else ()
        root_upstream = ("userdata",) if self.goals & (BUNDLES | {"nvme-release", "userdata"}) else ()
        self.add("verify-boot-image", [*nvme_install, "update", *nvme_files, "--dry-run"],
                 needs=nvme_upstream + root_upstream)
        commissioning = [self.python, "-B", "scripts/30-storage/build-commissioning-esp.py"]
        nvme_inputs = () if nvme_upstream else self.recipes["esp-image"].outputs
        archive_copy = self.archived or env.get("RESIDENT_RELEASE") and "ufs-commissioning-esp" in self.goals
        self.add("ufs-commissioning-esp", [*commissioning, "--release", self.ufs_release if archive_copy else self.esp.parent],
                 ["build/commissioning/bench-esp.img"],
                 needs=("commissioning-kernel", *(upstream if archive_copy else nvme_upstream)),
                 sources=inputs if archive_copy else (*self.esp_validation, *nvme_inputs), tools=ESP_READ_TOOLS)
        self.add("nvme-commissioning-esp", [*commissioning, "--release", self.esp.parent, "--nvme"],
                 ["build/commissioning/nvme-esp.img"], needs=("commissioning-kernel", *nvme_upstream),
                 sources=(*self.esp_validation, *nvme_inputs), tools=("mcopy", "mdir"))
        self.add("nvme-audio-esp", [*commissioning, "--release", self.esp.parent, "--nvme",
                                    "--radio", "--login-log", "--audio"],
                 ["build/commissioning/nvme-audio-esp.img"],
                 needs=("commissioning-kernel", "radio-runtime", "nvme-installer", *nvme_upstream),
                 sources=(*self.esp_validation, *nvme_inputs, "scripts/lib/oneshot_bundle.py",
                          UNIXNU / "scripts/unixnu/devicetree.py"),
                 tools=("mcopy", "mdir"))
        boot_source = release if self.archived else ["--esp", self.esp]
        self.add("qemu-ufs", [python, "-B", verify / "verify-qemu-boot-health.py", *boot_source],
                 needs=("verify-archive",) if self.archived else (() if existing else ("esp-image",)), backend=self.backend)
        for goal in ("rehearse-install", "rehearse-esp-upgrade"):
            args = [python, "-B", verify / "rehearse-ufs-install.py", *release]
            if goal == "rehearse-esp-upgrade" and goal in self.goals:
                if not env.get("UPGRADE_BASELINE"):
                    raise ValueError("rehearse-esp-upgrade requires UPGRADE_BASELINE")
                args.extend(("--baseline", local_path(env["UPGRADE_BASELINE"])))
            self.add(goal, args, needs=("verify-archive",), backend=self.backend)
        qemu = ["bash", "scripts/40-deploy/qemu-smoke.sh", "--profile", self.target.profile, *self.graphics_flags]
        self.add("qemu-smoke", [*qemu, "--esp-image", self.esp, "--boot-mode", self.target.boot_mode],
                 needs=("esp-image",), backend=self.backend)
        self.add("qemu-fastboot", ["bash", "scripts/40-deploy/qemu-fastboot-smoke.sh", self.target.stage],
                 needs=("stage", "build-uefi", "fastboot-test-efi", "build-darwinboot"), backend=self.backend)
        for mode in ("usb-boot", "usb-bad-crc"):
            self.add("qemu-" + mode, [*qemu, "--boot-mode", mode, "--timeout", "60"],
                     needs=("stage", "build-uefi", "build-darwinboot"), backend=self.backend)
        if self.goals & DEVICE:
            device = next(iter(self.goals & DEVICE))
            flags = shlex.split(env.get("FLASH_ARGS", "")) if device_args is None else device_args
            action = device.split("-")[-1]
            if action in install_options.ACTIONS:
                self.transport, flags = install_options.resolve(self.storage, action, flags)
            if self.transport == "ram-fastboot":
                self.add(device, [self.python, "-I", "-B", "scripts/40-deploy/install-cable.py",
                                  "--storage", self.storage, *nvme_files, "--ram-efi", "build/firmware/RadxaQ8BRamFastboot.efi",
                                  "--recovery", Path("build/firmware") / storage_kit.RESET, *flags])
            elif device in NVME_DEVICE and (action in ("probe", "capture") or existing or "--data-image" in flags):
                if self.transport == "cable" or "--media" in flags or "--source" in flags or action == "reset":
                    raise ValueError("Use --install-dir for portable installation media")
                loader = []
                if self.transport != "tcp" and "--dry-run" not in flags:
                    loader = ["--loader", self.dl / "q8b-261015" / LOADER]
                self.add(device, [*nvme_install, action, *nvme_files, *loader, *flags])
            elif action in install_options.ACTIONS:
                self.add(device, [self.python, "-I", "-B", installer, action,
                                  "--storage", self.storage, "--transport", self.transport, *flags])
            for action in ("flash-edl", "flash-fastboot"):
                self.add(action, ["bash", self.ufs_release / (action + ".sh"), *flags])
            self.add("flash-adb-dev", ["bash", "scripts/40-deploy/flash-esp.sh", "--profile", self.target.profile, *flags])
            test = ["python3", verify / "usb-smoke.py", env.get("USB_TEST_FILE", self.stage / "kernel.macho")]
            self.add("usb-smoke", test)
            self.add("usb-boot-smoke", [*test, "--boot", env.get("ADB_SERIAL", "")])

    def aliases(self):
        check = "verify-archive" if self.archived else "verify-release"
        return {**{name: ("os-package",) for name in PACKAGES},
                "verify-release": (check,), "verify-ufs-release": (check,),
                "verify-nvme-release": ("verify-boot-image",) if self.env.get("QCOM_MACOS_INPUT_RELEASE") else ("verify-release",),
                "firmware": ("build-uefi", "build-darwinboot"), "kernel": (self.kernel(),),
                "boot-image": ("esp-image",), "ufs-esp": ("esp-image",), "nvme-esp": ("esp-image",),
                "release": ("edl-bundle",), "fastboot-bundle": ("edl-bundle",),
                "qemu-usb-boot": ("qemu-usb-boot", "qemu-usb-bad-crc"),
                "qemu-storage-installer": ("qemu-nvme-installer",)}

    def select(self):
        aliases = self.aliases()
        # A consumer explicitly named alongside a producer sees its new result,
        # independent of command line order or make -j. Device operations run last.
        roots = ["os-package"] if self.goals & PACKAGES else []
        for goal in sorted(self.goals - DEVICE):
            if goal in PACKAGES:
                continue
            roots.extend(aliases.get(goal, (goal,)))
        tasks = ordered_tasks(self.recipes, [*roots, *sorted(self.goals & DEVICE)])
        variants = {"adreno-kernel", "video-kernel", "radio-kernel"} & {task.name for task in tasks}
        if len(variants) > 1:
            raise ValueError(f"These variants share one kernel tree, select one: {sorted(variants)}")
        if self.goals & {"ufs-install", "ufs-update", "ufs-repair", "ufs-reset"} and self.goals & BUNDLES and "os-package" not in roots:
            raise ValueError("Use ufs-release or os-package to install a newly built bundle")
        return tasks
