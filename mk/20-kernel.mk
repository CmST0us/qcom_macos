.PHONY: test-isa kernel m5-firmware m5-kernel m7-firmware m7-kernel m7-runtime

m7-firmware:
	@"$(Q8B_PYTHON)" -B ./scripts/20-kernel/m7_firmware.py --serial "$(ADB_SERIAL)" --directory "$(Q8B_DL_DIR)/q8b-m7"
	@"$(Q8B_PYTHON)" -B ./third_party/QcomIris/tools/fetch-sources.py

m5-firmware:
	@"$(Q8B_PYTHON)" -B ./scripts/20-kernel/m5_firmware.py --serial "$(ADB_SERIAL)" --directory "$(Q8B_DL_DIR)/q8b-m5"

.PHONY: m3b-kernel m3b-runtime test-m3b-store m6-kernel m6-runtime m6-peer
m3b-runtime:
	@bash ./scripts/30-storage/build-m3b-runtime.sh

test-m3b-store:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/prepare-m3b-ramblock.sh)

.PHONY: os2-bench-kernel
ifeq ($(strip $(Q8B_DATA_RAMDISK)),)
INSTALL_KERNELS := os2-bench-kernel $(if $(filter 2,$(Q8B_UFS_LAYOUT)),m5-kernel m6-kernel m7-kernel)
$(INSTALL_KERNELS): install-seed
$(INSTALL_KERNELS): Q8B_DATA_RAMDISK := $(Q8B_DL_DIR)/q8b-install/data.dbr
endif
m3b-kernel m5-kernel m6-kernel m7-kernel os2-bench-kernel: m3b-runtime test-m3b-store
	@Q8B_BUILD_ADRENO="$(if $(filter-out m3b-kernel,$@),1,0)" \
		Q8B_BUILD_RADIO="$(if $(filter m6-kernel m7-kernel os2-bench-kernel,$@),1,0)" \
		Q8B_BUILD_VIDEO="$(if $(filter m7-kernel os2-bench-kernel,$@),1,0)" \
		Q8B_BOOT_BENCH="$(if $(filter os2-bench-kernel,$@),1,0)" \
		Q8B_DL_DIR="$(abspath $(Q8B_DL_DIR))" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" \
		bash ./scripts/20-kernel/build-m3b.sh

m6-runtime: m3b-runtime m5-native
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/build-m4-runtime.py --gpu 4 --radio

m7-runtime: m3b-runtime m5-native
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/build-m4-runtime.py --gpu 4 --radio --video

m6-peer:
	@mkdir -p build/m6
	@xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Foundation -framework CoreBluetooth \
		board/runtime/q8b_ble_peer.m -o build/m6/q8b-ble-peer

test-isa:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/test-isa-emu.sh)

ifeq ($(Q8B_BOOT_PROFILE),m5-init)
kernel: $(if $(filter 1,$(M7_VIDEO)),m7-kernel,m5-kernel)
else ifeq ($(Q8B_WANT_DATA_RAMDISK),1)
kernel: m3b-kernel
else
kernel:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/build-kernel.sh)
endif
