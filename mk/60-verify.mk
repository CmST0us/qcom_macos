.PHONY: qemu-smoke qemu-fastboot usb-smoke verify-tla verify-repo

USB_TEST_FILE ?= build/stage/$(Q8B_BOOT_PROFILE)/kernel.macho
usb-smoke:
	@python3 ./scripts/50-verify/usb-smoke.py "$(USB_TEST_FILE)"

qemu-smoke:
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-smoke.sh \
		--profile "$(Q8B_BOOT_PROFILE)" \
		--esp-image "build/images/$(Q8B_TARGET_NAME)/esp.img" \
		--boot-mode "$(Q8B_BOOT_MODE)")

qemu-fastboot:
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-fastboot-smoke.sh)

verify-tla:
	@$(call RUN_IN_ENV,bash ./scripts/50-verify/verify-tla.sh)

verify-repo:
	@$(call RUN_IN_ENV,bash ./scripts/50-verify/verify-repo.sh)
