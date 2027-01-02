"""Names shared by the host application, release builder and firmware tools."""

PRODUCT = "QcomMacos"
BOARD = "RadxaQ8B"
INSTALLER_PYZ = f"{PRODUCT}-Installer.pyz"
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
