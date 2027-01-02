"""Public filenames shared by the Q8B builders and portable installers."""

INSTALLER_ZIP = "qcom_macos-radxa_q8b-installer.zip"
INSTALLER_EFI = "qcom_macos-installer.efi"
RESET_DATA_EFI = "qcom_macos-reset_data.efi"
RECOVERY_EFI = "qcom_macos-recovery.efi"
RECOVERY_ARCHIVE = "qcom_macos-radxa_q8b-recovery_nvme_tcp.zip"
USB_WRITER = "qcom_macos-radxa_q8b-recovery_usb_writer.zip"
RECOVERY_IMAGES = {
    "install": "qcom_macos-radxa_q8b-recovery_install.img",
    "rescue": "qcom_macos-radxa_q8b-recovery_repair.img",
    "minimal": "qcom_macos-radxa_q8b-recovery_network.img",
}

# Existing releases name the same file in their manifests and checksum lists.
PREVIOUS_IMAGE = "Q8B-Recovery.img"
PREVIOUS_INSTALLER = "Q8B-Install.zip"
PREVIOUS_NAMES = {
    INSTALLER_ZIP: PREVIOUS_INSTALLER,
    INSTALLER_EFI: "Q8BInstall.efi",
    RESET_DATA_EFI: "Q8BResetData.efi",
    RECOVERY_EFI: "Q8BRecovery.efi",
    RECOVERY_ARCHIVE: "Q8B-Recovery.zip",
    USB_WRITER: "Q8B-Recovery-USB.zip",
}


def previous_names(outputs):
    """Retire only the predecessors of files being published in this transaction."""
    return {PREVIOUS_NAMES[name] for name in outputs if name in PREVIOUS_NAMES}
