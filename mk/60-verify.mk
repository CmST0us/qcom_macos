.PHONY: qemu-smoke qemu-fastboot qemu-usb-boot usb-smoke usb-boot-smoke verify-tla verify-repo

USB_TEST_FILE ?= build/stage/$(Q8B_BOOT_PROFILE)/kernel.macho
usb-smoke:
	@python3 ./scripts/50-verify/usb-smoke.py "$(USB_TEST_FILE)"

usb-boot-smoke:
	@python3 ./scripts/50-verify/usb-smoke.py "$(USB_TEST_FILE)" --boot "$(ADB_SERIAL)"

qemu-smoke:
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-smoke.sh \
		--profile "$(Q8B_BOOT_PROFILE)" \
		--esp-image "build/images/$(Q8B_TARGET_NAME)/esp.img" \
		--boot-mode "$(Q8B_BOOT_MODE)")

qemu-fastboot:
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-fastboot-smoke.sh "$(Q8B_BOOT_PROFILE)")

qemu-usb-boot: build-uefi
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-smoke.sh \
		--profile "$(Q8B_BOOT_PROFILE)" --boot-mode usb-boot --timeout 60)
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-smoke.sh \
		--profile "$(Q8B_BOOT_PROFILE)" --boot-mode usb-bad-crc --timeout 60)

verify-tla:
	@$(call RUN_IN_ENV,bash ./scripts/50-verify/verify-tla.sh)

verify-repo:
	@$(call RUN_IN_ENV,bash ./scripts/50-verify/verify-repo.sh)
