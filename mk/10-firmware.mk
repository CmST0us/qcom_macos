.PHONY: usb-inputs

usb-inputs:
	@QCOM_MACOS_DL_DIR="$(QCOM_MACOS_DL_DIR)" python3 ./scripts/10-firmware/usb-fastboot.py --capture "$(ADB_SERIAL)"
