.PHONY: esp-image edl-bundle fastboot-bundle test-m4-standalone test-m5-standalone

test-m4-standalone:
	@$(call RUN_IN_ENV,"$(M3B_PYTHON)" -B ./scripts/50-verify/test_m4_standalone.py)

test-m5-standalone:
	@$(call RUN_IN_ENV,"$(M3B_PYTHON)" -B ./scripts/50-verify/test_m4_standalone.py -k m5 -k gpu)

IMAGE_PYTHON = $(if $(filter m5-init,$(Q8B_BOOT_PROFILE)),$(M3B_PYTHON),python3)

ifeq ($(Q8B_USB_FASTBOOT),1)
esp-image: usb-fastboot
endif

esp-image:
	@$(call RUN_IN_ENV,"$(IMAGE_PYTHON)" -B ./scripts/lib/mk_esp_image.py \
		--config "configs/$(Q8B_CONFIG)" \
		--stage-dir "build/stage/$(Q8B_STAGE_NAME)" \
		$(Q8B_STANDALONE_DPU) $(Q8B_STANDALONE_VIDEO) \
		$(if $(filter 1,$(M4_USB)),--usb-host,) \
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
		$(if $(filter 1,$(M4_USB)),--usb-host,) \
		$(if $(filter 1,$(Q8B_USB_FASTBOOT)),--usb-fastboot,) \
		$(if $(filter 1,$(Q8B_COPY_USERDATA)),--copy-userdata,))

fastboot-bundle: edl-bundle

.PHONY: os-package
OS_INSTALL_DIR ?= $(Q8B_OUT_DIR)/install/q8b-macos27
# APFS user templates and the portable kit are always produced on the host.
OS_PACKAGE_SOURCE = $(if $(filter release edl-bundle,$(MAKECMDGOALS)),$(Q8B_RELEASE_DIR),$(OS1_RELEASE))
os-package:
	@"$(Q8B_PYTHON)" -I -B "$(Q8B_TOP)/scripts/30-storage/build-install-kit.py" \
		--release "$(OS_PACKAGE_SOURCE)" --out "$(OS_INSTALL_DIR)" --pack \
		$(if $(OS_IMAGE),--os "$(OS_IMAGE)",)
