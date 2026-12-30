.PHONY: test-isa adreno-firmware video-firmware ble-host-peer

video-firmware:
	@"$(Q8B_PYTHON)" -B ./scripts/20-kernel/iris_firmware.py --serial "$(ADB_SERIAL)" --directory "$(Q8B_DL_DIR)/q8b-video"
	@"$(Q8B_PYTHON)" -B ./third_party/QcomIris/tools/fetch-sources.py

adreno-firmware:
	@"$(Q8B_PYTHON)" -B ./scripts/20-kernel/adreno_firmware.py --serial "$(ADB_SERIAL)" --directory "$(Q8B_DL_DIR)/q8b-adreno"

ble-host-peer:
	@mkdir -p build/radio
	@xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Foundation -framework CoreBluetooth \
		board/runtime/q8b_ble_peer.m -o build/radio/q8b-ble-peer

test-isa:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/test-isa-emu.sh)
