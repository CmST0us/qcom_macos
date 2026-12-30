.PHONY: test-isa kernel adreno-firmware adreno-kernel video-firmware video-kernel video-runtime

video-firmware:
	@"$(Q8B_PYTHON)" -B ./scripts/20-kernel/iris_firmware.py --serial "$(ADB_SERIAL)" --directory "$(Q8B_DL_DIR)/q8b-video"
	@"$(Q8B_PYTHON)" -B ./third_party/QcomIris/tools/fetch-sources.py

adreno-firmware:
	@"$(Q8B_PYTHON)" -B ./scripts/20-kernel/adreno_firmware.py --serial "$(ADB_SERIAL)" --directory "$(Q8B_DL_DIR)/q8b-adreno"

.PHONY: data-kernel mount-runtime test-ramblock-store radio-kernel radio-runtime ble-host-peer
mount-runtime:
	@bash ./scripts/30-storage/build-mount-runtime.sh

test-ramblock-store:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/prepare-ramblock.sh)

.PHONY: commissioning-kernel
ifeq ($(strip $(Q8B_DATA_RAMDISK)),)
INSTALL_KERNELS := commissioning-kernel $(if $(filter 2,$(Q8B_UFS_LAYOUT)),adreno-kernel radio-kernel video-kernel)
$(INSTALL_KERNELS): install-seed
$(INSTALL_KERNELS): Q8B_DATA_RAMDISK := $(Q8B_DL_DIR)/q8b-install/data.dbr
endif
data-kernel adreno-kernel radio-kernel video-kernel commissioning-kernel: mount-runtime test-ramblock-store
	@Q8B_BUILD_ADRENO="$(if $(filter-out data-kernel,$@),1,0)" \
		Q8B_BUILD_RADIO="$(if $(filter radio-kernel video-kernel commissioning-kernel,$@),1,0)" \
		Q8B_BUILD_VIDEO="$(if $(filter video-kernel commissioning-kernel,$@),1,0)" \
		Q8B_BOOT_BENCH="$(if $(filter commissioning-kernel,$@),1,0)" \
		Q8B_DL_DIR="$(abspath $(Q8B_DL_DIR))" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" \
		bash ./scripts/20-kernel/build-data-kernel.sh

radio-runtime: mount-runtime adreno-metal-bundle
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/build-graphics-runtime.py --gpu 4 --radio

video-runtime: mount-runtime adreno-metal-bundle
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/build-graphics-runtime.py --gpu 4 --radio --video

ble-host-peer:
	@mkdir -p build/radio
	@xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Foundation -framework CoreBluetooth \
		board/runtime/q8b_ble_peer.m -o build/radio/q8b-ble-peer

test-isa:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/test-isa-emu.sh)

ifeq ($(Q8B_BOOT_PROFILE),adreno-metal)
kernel: $(if $(filter 1,$(VIDEO_CODEC)),video-kernel,adreno-kernel)
else ifeq ($(Q8B_WANT_DATA_RAMDISK),1)
kernel: data-kernel
else
kernel:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/build-kernel.sh)
endif
