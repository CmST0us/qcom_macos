.PHONY: flash-edl flash-fastboot flash-adb-dev boot-once harvest os-install os-update

os-install os-update:
	@"$(Q8B_PYTHON)" -I -B "$(OS_INSTALL_DIR)/Q8B-Install.zip" \
		$(if $(filter os-install,$@),--install,--update) $(FLASH_ARGS)

.PHONY: m4-console m4-slirp
M4_NET ?= 0

.PHONY: m4-preflight m4-cycle
ifeq ($(M6_PEER),1)
m4-preflight m4-cycle: m6-peer
endif
m4-preflight m4-cycle:
	@Q8B_MAKE="$(M3B_SUBMAKE)" Q8B_ADB_SERIAL="$(ADB_SERIAL)" "$(Q8B_PYTHON)" -u -B \
		./scripts/40-deploy/m4-cycle.py $(if $(filter m4-preflight,$@),--preflight,)

m4-slirp:
	@pkg-config --atleast-version=4.9 slirp || { echo "需要 libslirp 4.9 或更高版本和 pkg-config" >&2; exit 1; }
	@mkdir -p build/m4
	@$(CC) -std=c11 -O2 -Wall -Wextra -Werror ./scripts/40-deploy/q8b-slirp.c \
		-o build/m4/q8b-slirp $$(pkg-config --cflags --libs slirp)

ifeq ($(M4_NET),1)
m4-console: m4-slirp
endif
m4-console:
	@"$(Q8B_PYTHON)" -u ./scripts/40-deploy/m4-console.py $(if $(filter 1,$(M4_NET)),--network,)

.PHONY: m3b-backup m3b-check m3b-arm m3b-capture m3b-run
m3b-backup m3b-check m3b-arm m3b-capture m3b-run:
	@Q8B_ADB_SERIAL="$(ADB_SERIAL)" "$(Q8B_PYTHON)" -u ./scripts/40-deploy/m3b-device.py $(patsubst m3b-%,%,$@)

.PHONY: usb-arm
usb-arm:
	@ADB_SERIAL="$(ADB_SERIAL)" bash ./scripts/40-deploy/arm-usb-fastboot.sh $(FLASH_ARGS)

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

.PHONY: m4-diagnose
m4-diagnose:
	@Q8B_ADB_SERIAL="$(ADB_SERIAL)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" "$(Q8B_PYTHON)" -u ./scripts/40-deploy/m3b-device.py diagnose
