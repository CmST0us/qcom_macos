.PHONY: boot-once harvest

.PHONY: trial-console uart-slirp
UART_NET ?= 0

.PHONY: bench-preflight bench-trial
ifeq ($(BLE_PEER),1)
bench-preflight bench-trial: ble-host-peer
endif
bench-preflight bench-trial:
	@QCOM_MACOS_MAKE="$(TRIAL_SUBMAKE)" RADXA_Q8B_ADB_SERIAL="$(ADB_SERIAL)" "$(QCOM_MACOS_PYTHON)" -u -B \
		./scripts/40-deploy/run-bench-trial.py $(if $(filter bench-preflight,$@),--preflight,)

uart-slirp:
	@pkg-config --atleast-version=4.9 slirp || { echo "需要 libslirp 4.9 或更高版本和 pkg-config" >&2; exit 1; }
	@mkdir -p build/cpu-metal
	@$(CC) -std=c11 -O2 -Wall -Wextra -Werror ./scripts/40-deploy/qcom-macos-slirp.c \
		-o build/cpu-metal/qcom-macos-slirp $$(pkg-config --cflags --libs slirp)

ifeq ($(UART_NET),1)
trial-console: uart-slirp
endif
trial-console:
	@"$(QCOM_MACOS_PYTHON)" -u ./scripts/40-deploy/trial-uart-console.py $(if $(filter 1,$(UART_NET)),--network,)

.PHONY: dualboot-backup dualboot-check dualboot-arm dualboot-capture dualboot-run
dualboot-backup dualboot-check dualboot-arm dualboot-capture dualboot-run:
	@RADXA_Q8B_ADB_SERIAL="$(ADB_SERIAL)" "$(QCOM_MACOS_PYTHON)" -u ./scripts/40-deploy/dualboot-trial-device.py $(patsubst dualboot-%,%,$@)

.PHONY: usb-arm
usb-arm:
	@ADB_SERIAL="$(ADB_SERIAL)" bash ./scripts/40-deploy/arm-usb-fastboot.sh $(FLASH_ARGS)

boot-once:
	@bash "$(QCOM_MACOS_TOP)/scripts/40-deploy/boot-once.sh" $(FLASH_ARGS)

harvest:
	@bash "$(QCOM_MACOS_TOP)/scripts/40-deploy/harvest-logs.sh" $(FLASH_ARGS)

.PHONY: data-diagnose
data-diagnose:
	@RADXA_Q8B_ADB_SERIAL="$(ADB_SERIAL)" QCOM_MACOS_DATA_RAMDISK="$(QCOM_MACOS_DATA_RAMDISK)" "$(QCOM_MACOS_PYTHON)" -u ./scripts/40-deploy/dualboot-trial-device.py diagnose
