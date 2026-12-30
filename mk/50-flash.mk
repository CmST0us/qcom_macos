.PHONY: flash-edl flash-fastboot flash-adb-dev boot-once harvest os-install os-update

OS_HOST_INSTALL_DIR = $(if $(filter /%,$(OS_INSTALL_DIR)),$(OS_INSTALL_DIR),$(if $(filter out/%,$(OS_INSTALL_DIR)),$(Q8B_OUT_DIR)/$(patsubst out/%,%,$(OS_INSTALL_DIR)),$(Q8B_TOP)/$(OS_INSTALL_DIR)))
os-install os-update:
	@"$(Q8B_PYTHON)" -I -B "$(OS_HOST_INSTALL_DIR)/Q8B-Install.zip" \
		$(if $(filter os-install,$@),--install,--update) $(FLASH_ARGS)

.PHONY: trial-console uart-slirp
UART_NET ?= 0

.PHONY: bench-preflight bench-trial
ifeq ($(BLE_PEER),1)
bench-preflight bench-trial: ble-host-peer
endif
bench-preflight bench-trial:
	@Q8B_MAKE="$(TRIAL_SUBMAKE)" Q8B_ADB_SERIAL="$(ADB_SERIAL)" "$(Q8B_PYTHON)" -u -B \
		./scripts/40-deploy/run-bench-trial.py $(if $(filter bench-preflight,$@),--preflight,)

uart-slirp:
	@pkg-config --atleast-version=4.9 slirp || { echo "需要 libslirp 4.9 或更高版本和 pkg-config" >&2; exit 1; }
	@mkdir -p build/cpu-metal
	@$(CC) -std=c11 -O2 -Wall -Wextra -Werror ./scripts/40-deploy/q8b-slirp.c \
		-o build/cpu-metal/q8b-slirp $$(pkg-config --cflags --libs slirp)

ifeq ($(UART_NET),1)
trial-console: uart-slirp
endif
trial-console:
	@"$(Q8B_PYTHON)" -u ./scripts/40-deploy/trial-uart-console.py $(if $(filter 1,$(UART_NET)),--network,)

.PHONY: dualboot-backup dualboot-check dualboot-arm dualboot-capture dualboot-run
dualboot-backup dualboot-check dualboot-arm dualboot-capture dualboot-run:
	@Q8B_ADB_SERIAL="$(ADB_SERIAL)" "$(Q8B_PYTHON)" -u ./scripts/40-deploy/dualboot-trial-device.py $(patsubst dualboot-%,%,$@)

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

.PHONY: data-diagnose
data-diagnose:
	@Q8B_ADB_SERIAL="$(ADB_SERIAL)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" "$(Q8B_PYTHON)" -u ./scripts/40-deploy/dualboot-trial-device.py diagnose
