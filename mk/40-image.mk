.PHONY: esp-image edl-bundle fastboot-bundle test-resident-policy test-adreno-resident-policy

test-resident-policy:
	@$(call RUN_IN_ENV,"$(ENV_PYTHON)" -B ./scripts/50-verify/test_resident_package_policy.py)

test-adreno-resident-policy:
	@$(call RUN_IN_ENV,"$(ENV_PYTHON)" -B ./scripts/50-verify/test_resident_package_policy.py -k adreno -k gpu)

IMAGE_PYTHON = $(if $(filter adreno-metal,$(Q8B_BOOT_PROFILE)),$(ENV_PYTHON),python3)

ifeq ($(Q8B_USB_FASTBOOT),1)
esp-image: usb-fastboot
endif

esp-image:
	@$(call RUN_IN_ENV,"$(IMAGE_PYTHON)" -B ./scripts/lib/mk_esp_image.py \
		--config "configs/$(Q8B_CONFIG)" \
		--stage-dir "build/stage/$(Q8B_STAGE_NAME)" \
		$(Q8B_STANDALONE_DPU) $(Q8B_STANDALONE_VIDEO) \
		$(if $(filter 1,$(USB_HOST)),--usb-host,) \
		--firmware-dir "build/firmware" \
		$(if $(filter 1,$(Q8B_USB_FASTBOOT)),--usb-dir build/usb-fastboot,) \
		--out "build/images/$(Q8B_TARGET_NAME)/esp.img")

edl-bundle:
	@$(call RUN_IN_ENV,"$(IMAGE_PYTHON)" -B ./scripts/lib/mk_edl_bundle.py \
		--config "configs/$(Q8B_CONFIG)" \
		--esp-image "build/images/$(Q8B_TARGET_NAME)/esp.img" \
		--userdata-image "third_party/UniXNU/out/q8b/macos-27.3-26C5035r/q8b_macos/userdata/userdata-root.img" \
		--out-dir "$(Q8B_ENV_OUT_DIR)/release/$(Q8B_TARGET_NAME)" \
		$(Q8B_STANDALONE_DPU) $(Q8B_STANDALONE_VIDEO) \
		$(if $(filter 1,$(USB_HOST)),--usb-host,) \
		$(if $(filter 1,$(Q8B_USB_FASTBOOT)),--usb-fastboot,) \
		$(if $(filter 1,$(Q8B_COPY_USERDATA)),--copy-userdata,))

fastboot-bundle: edl-bundle

.PHONY: os-package
OS_INSTALL_DIR ?= $(Q8B_ENV_OUT_DIR)/install/q8b-macos27
os-package: verify-release
	@$(call RUN_IN_ENV,"$(ENV_PYTHON)" -I -B ./scripts/30-storage/build-install-kit.py \
		--release "$(RESIDENT_RELEASE)" --out "$(OS_INSTALL_DIR)" --pack)
