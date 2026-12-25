.PHONY: firmware build-uefi build-darwinboot

build-uefi:
	@$(call RUN_IN_ENV,bash ./scripts/10-firmware/build-uefi-apps.sh)

build-darwinboot:
	@$(call RUN_IN_ENV,bash ./scripts/10-firmware/build-darwinboot.sh)

firmware: build-uefi build-darwinboot
