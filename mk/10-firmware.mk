.PHONY: usb-inputs

usb-inputs:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" python3 ./scripts/10-firmware/usb-fastboot.py --capture "$(ADB_SERIAL)"
