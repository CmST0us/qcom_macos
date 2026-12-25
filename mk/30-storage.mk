.PHONY: policies userdata make-data-seed stage

policies:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/build-policies.sh)

userdata:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/build-userdata.sh)

make-data-seed:
	@bash "$(Q8B_TOP)/scripts/30-storage/make-data-seed.sh" --dry-run

stage:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/stage-payload.sh --profile "$(Q8B_BOOT_PROFILE)" --boot-mode "$(Q8B_BOOT_MODE)" $(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))
