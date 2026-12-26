Q8B_CONFIG_FILE := $(Q8B_TOP)/configs/$(Q8B_CONFIG)
ifeq ($(wildcard $(Q8B_CONFIG_FILE)),)
$(error Missing defconfig: $(Q8B_CONFIG_FILE))
endif

include $(Q8B_CONFIG_FILE)

ifeq ($(Q8B_USB_FASTBOOT),1)
Q8B_TARGET_NAME := $(Q8B_TARGET_NAME)-usb
endif

Q8B_STAGE_DIR := $(Q8B_TOP)/build/stage/$(Q8B_BOOT_PROFILE)
Q8B_IMAGE_DIR := $(Q8B_TOP)/build/images/$(Q8B_TARGET_NAME)
Q8B_ESP_IMAGE := $(Q8B_IMAGE_DIR)/esp.img
Q8B_RELEASE_DIR := $(Q8B_OUT_DIR)/release/$(Q8B_TARGET_NAME)
Q8B_UNIXNU_WORK := $(Q8B_TOP)/third_party/UniXNU/out/q8b/macos-27.3-26C5035r/q8b_macos
Q8B_USERDATA_IMG := $(Q8B_UNIXNU_WORK)/userdata/userdata-root.img
