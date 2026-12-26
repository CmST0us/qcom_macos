.PHONY: esp-image edl-bundle fastboot-bundle

ifeq ($(Q8B_USB_FASTBOOT),1)
esp-image: usb-fastboot
endif

esp-image:
	@$(call RUN_IN_ENV,python3 ./scripts/lib/mk_esp_image.py \
		--config "configs/$(Q8B_CONFIG)" \
		--stage-dir "build/stage/$(Q8B_BOOT_PROFILE)" \
		--firmware-dir "build/firmware" \
		$(if $(filter 1,$(Q8B_USB_FASTBOOT)),--usb-dir build/usb-fastboot,) \
		--out "build/images/$(Q8B_TARGET_NAME)/esp.img")

edl-bundle:
	@$(call RUN_IN_ENV,python3 ./scripts/lib/mk_edl_bundle.py \
		--config "configs/$(Q8B_CONFIG)" \
		--esp-image "build/images/$(Q8B_TARGET_NAME)/esp.img" \
		--userdata-image "third_party/UniXNU/out/q8b/macos-27.3-26C5035r/q8b_macos/userdata/userdata-root.img" \
		--out-dir "out/release/$(Q8B_TARGET_NAME)" \
		$(if $(filter 1,$(Q8B_USB_FASTBOOT)),--usb-fastboot,) \
		$(if $(filter 1,$(Q8B_COPY_USERDATA)),--copy-userdata,))

fastboot-bundle: edl-bundle
