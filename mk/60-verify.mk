.PHONY: qemu-smoke verify-tla verify-repo

qemu-smoke:
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-smoke.sh \
		--profile "$(Q8B_BOOT_PROFILE)" \
		--esp-image "build/images/$(Q8B_TARGET_NAME)/esp.img" \
		--boot-mode "$(Q8B_BOOT_MODE)")

verify-tla:
	@$(call RUN_IN_ENV,bash ./scripts/50-verify/verify-tla.sh)

verify-repo:
	@$(call RUN_IN_ENV,bash ./scripts/50-verify/verify-repo.sh)
