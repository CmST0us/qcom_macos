"""Names shared by the host application, release builder and firmware tools."""
from pathlib import Path

PRODUCT = "QcomMacos"
BOARD = "RadxaQ8B"
INSTALLER_ZIP = f"{PRODUCT}-Installer.zip"
INSTALLER_EFI = f"{PRODUCT}-Installer.efi"
RECOVERY_EFI = f"{PRODUCT}-Recovery.efi"
RESET_DATA_EFI = f"{PRODUCT}-{BOARD}-ResetData.efi"
USB_WRITER = f"{PRODUCT}-RecoveryUsbWriter.zip"
RECOVERY_ARCHIVE = f"{PRODUCT}-{BOARD}-RecoveryNvmeTcp.zip"
RECOVERY_IMAGES = {
    "install": f"{PRODUCT}-{BOARD}-RecoveryInstall.img",
    "rescue": f"{PRODUCT}-{BOARD}-RecoveryRepair.img",
    "minimal": f"{PRODUCT}-RecoveryNetwork.img",
}

# Firmware paths in existing Boot#### variables and the Fastboot file protocol
# are a persistent ABI. Only the host tool names are product/board names.
ESP_APPLICATIONS = {
    "QcomMacosStart.efi": "Q8BStart.efi",
    "QcomMacosFastboot.efi": "Q8BFastboot.efi",
    "RadxaQ8BProbe.efi": "Q8BProbe.efi",
    "RadxaQ8BUfsProbe.efi": "Q8BUfsProbe.efi",
    "RadxaQ8BRamTest.efi": "Q8BRamTest.efi",
}

# These spellings are already on users' disks and inside older checksum lists.
PREVIOUS_IMAGE = "Q8B-Recovery.img"
PREVIOUS_INSTALLER = "Q8B-Install.zip"
PREVIOUS_DIRECTORY = "q8b-macos27"
PREVIOUS_NAMES = {
    **{name: (alias,) for name, alias in ESP_APPLICATIONS.items()},
    INSTALLER_ZIP: ("qcom_macos-radxa_q8b-installer.zip", PREVIOUS_INSTALLER),
    INSTALLER_EFI: ("qcom_macos-installer.efi", "Q8BInstall.efi"),
    RESET_DATA_EFI: ("qcom_macos-reset_data.efi", "Q8BResetData.efi"),
    RECOVERY_EFI: ("qcom_macos-recovery.efi", "Q8BRecovery.efi"),
    RECOVERY_ARCHIVE: ("qcom_macos-radxa_q8b-recovery_nvme_tcp.zip", "Q8B-Recovery.zip"),
    USB_WRITER: ("qcom_macos-radxa_q8b-recovery_usb_writer.zip", "Q8B-Recovery-USB.zip"),
    RECOVERY_IMAGES["install"]: ("qcom_macos-radxa_q8b-recovery_install.img", PREVIOUS_IMAGE),
    RECOVERY_IMAGES["rescue"]: ("qcom_macos-radxa_q8b-recovery_repair.img", PREVIOUS_IMAGE),
    RECOVERY_IMAGES["minimal"]: ("qcom_macos-radxa_q8b-recovery_network.img", PREVIOUS_IMAGE),
}


def previous_names(outputs):
    """Retire only the predecessors of files being published in this transaction."""
    return {old for name in outputs for old in PREVIOUS_NAMES.get(name, ())}


def existing_installer(directory: Path) -> Path:
    for folder in (directory, directory / PREVIOUS_DIRECTORY):
        for name in (INSTALLER_ZIP, *PREVIOUS_NAMES[INSTALLER_ZIP]):
            candidate = folder / name
            if candidate.is_file():
                return candidate
    return directory / INSTALLER_ZIP
