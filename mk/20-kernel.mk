.PHONY: test-isa adreno-firmware video-firmware ble-host-peer

video-firmware:
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/20-kernel/iris_firmware.py --serial "$(ADB_SERIAL)" --directory "$(QCOM_MACOS_DL_DIR)/q8b-video"
	@"$(QCOM_MACOS_PYTHON)" -B ./third_party/QcomIris/tools/fetch-sources.py

adreno-firmware:
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/20-kernel/adreno_firmware.py --serial "$(ADB_SERIAL)" --directory "$(QCOM_MACOS_DL_DIR)/q8b-adreno"

ble-host-peer:
	@mkdir -p build/radio
	@xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Foundation -framework CoreBluetooth \
		board/runtime/qcom_macos_ble_peer.m -o build/radio/QcomMacosBLEPeer

test-isa:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/test-isa-emu.sh)
