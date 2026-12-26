.PHONY: firmware build-uefi build-darwinboot usb-inputs usb-fastboot

build-uefi:
	@$(call RUN_IN_ENV,bash ./scripts/10-firmware/build-uefi-apps.sh)

build-darwinboot:
	@$(call RUN_IN_ENV,bash ./scripts/10-firmware/build-darwinboot.sh)

firmware: build-uefi build-darwinboot

usb-inputs:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" python3 ./scripts/10-firmware/usb-fastboot.py --capture "$(ADB_SERIAL)"

usb-fastboot:
	@$(call RUN_IN_ENV,python3 ./scripts/10-firmware/usb-fastboot.py)
