.PHONY: flash-edl flash-fastboot flash-adb-dev boot-once harvest

flash-edl:
	@test -x "$(Q8B_RELEASE_DIR)/flash-edl.sh" || { echo "ERROR: run make release first ($(Q8B_RELEASE_DIR)/flash-edl.sh missing)" >&2; exit 1; }
	@bash "$(Q8B_RELEASE_DIR)/flash-edl.sh" $(FLASH_ARGS)

flash-fastboot:
	@test -x "$(Q8B_RELEASE_DIR)/flash-fastboot.sh" || { echo "ERROR: run make release first ($(Q8B_RELEASE_DIR)/flash-fastboot.sh missing)" >&2; exit 1; }
	@bash "$(Q8B_RELEASE_DIR)/flash-fastboot.sh" $(FLASH_ARGS)

flash-adb-dev:
	@bash "$(Q8B_TOP)/scripts/40-deploy/flash-esp.sh" --profile "$(Q8B_BOOT_PROFILE)" $(FLASH_ARGS)

boot-once:
	@bash "$(Q8B_TOP)/scripts/40-deploy/boot-once.sh" $(FLASH_ARGS)

harvest:
	@bash "$(Q8B_TOP)/scripts/40-deploy/harvest-logs.sh" $(FLASH_ARGS)
