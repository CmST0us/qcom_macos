.PHONY: test-isa kernel m5-firmware m5-kernel

m5-firmware:
	@"$(Q8B_PYTHON)" -B ./scripts/20-kernel/m5_firmware.py --serial "$(ADB_SERIAL)" --directory "$(Q8B_DL_DIR)/q8b-m5"

.PHONY: m3b-kernel m3b-runtime test-m3b-store
m3b-runtime:
	@bash ./scripts/30-storage/build-m3b-runtime.sh

test-m3b-store:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/prepare-m3b-ramblock.sh)

m3b-kernel m5-kernel: m3b-runtime test-m3b-store
	@Q8B_BUILD_ADRENO="$(if $(filter m5-kernel,$@),1,0)" \
		Q8B_DL_DIR="$(abspath $(Q8B_DL_DIR))" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" \
		bash ./scripts/20-kernel/build-m3b.sh

test-isa:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/test-isa-emu.sh)

ifeq ($(Q8B_BOOT_PROFILE),m5-init)
kernel: m5-kernel
else ifeq ($(Q8B_WANT_DATA_RAMDISK),1)
kernel: m3b-kernel
else
kernel:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/build-kernel.sh)
endif
