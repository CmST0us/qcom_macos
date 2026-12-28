Q8B_CONFIG_FILE := $(Q8B_TOP)/configs/$(Q8B_CONFIG)
ifeq ($(wildcard $(Q8B_CONFIG_FILE)),)
$(error Missing defconfig: $(Q8B_CONFIG_FILE))
endif

include $(Q8B_CONFIG_FILE)

M4_USB ?= 0
ifneq ($(M4_USB),0)
ifneq ($(M4_USB),1)
$(error M4_USB must be 0 or 1)
endif
endif
Q8B_STAGE_NAME := $(Q8B_BOOT_PROFILE)
ifneq ($(filter m4-init-1 m5-init-1,$(Q8B_BOOT_PROFILE)-$(M4_USB)),)
Q8B_STAGE_NAME := $(Q8B_BOOT_PROFILE)-host
Q8B_TARGET_NAME := $(Q8B_TARGET_NAME)-host
endif

ifeq ($(Q8B_USB_FASTBOOT),1)
Q8B_TARGET_NAME := $(Q8B_TARGET_NAME)-usb
endif

# m4-cycle and its child makes own the one-shot selector, including probe mode 1.
M5_MOTION ?= 0
override Q8B_STANDALONE_DPU :=
ifneq ($(filter stage esp-image edl-bundle fastboot-bundle release flash-edl flash-fastboot \
                 qemu-smoke qemu-fastboot qemu-usb-boot usb-smoke usb-boot-smoke,$(MAKECMDGOALS)),)
M5_DPU ?= 0
ifneq ($(M5_MOTION),0)
$(error M5_MOTION is only valid for a one-shot RAM desktop trial)
endif
ifneq ($(M5_DPU),0)
ifneq ($(M5_DPU),2)
ifneq ($(M5_DPU),3)
$(error Standalone M5_DPU must be 0, 2 or 3; mode 1 is one-shot only)
endif
endif
ifneq ($(Q8B_CONFIG) $(Q8B_BOOT_PROFILE) $(Q8B_BOOT_MODE) $(Q8B_FLASH_LAYOUT),q8b_macos27_edl_m5_defconfig m5-init auto standalone)
$(error Standalone M5_DPU=$(M5_DPU) requires Q8B_CONFIG=q8b_macos27_edl_m5_defconfig)
endif
ifneq ($(origin M5_GPU),undefined)
ifneq ($(M5_GPU),4)
$(error Standalone M5_DPU=$(M5_DPU) requires native M5_GPU=4)
endif
endif
ifneq ($(filter m4-cycle m4-preflight m3b-stage %pack qemu-m3b qemu-m4 qemu-case-m3b%,$(MAKECMDGOALS)),)
$(error Run standalone M5_DPU and one-shot trials in separate make invocations)
endif
ifneq ($(strip $(M4_RAM_SEED) $(M4_SNAPSHOT) $(filter-out persistent,$(M4_SESSION)) \
               $(filter-out 0,$(M4_UART) $(M4_TRACE) $(M4_RAM_FIRST_INSTALL))),)
$(error Standalone M5_DPU=$(M5_DPU) conflicts with one-shot RAM, snapshot or diagnostic settings)
endif
override Q8B_STANDALONE_DPU := --dpu $(M5_DPU)
override Q8B_STAGE_NAME := $(Q8B_STAGE_NAME)-dpu$(M5_DPU)
override Q8B_TARGET_NAME := $(Q8B_TARGET_NAME)-dpu$(M5_DPU)
endif
endif

Q8B_STAGE_DIR := $(Q8B_TOP)/build/stage/$(Q8B_STAGE_NAME)
Q8B_IMAGE_DIR := $(Q8B_TOP)/build/images/$(Q8B_TARGET_NAME)
Q8B_ESP_IMAGE := $(Q8B_IMAGE_DIR)/esp.img
Q8B_RELEASE_DIR := $(Q8B_OUT_DIR)/release/$(Q8B_TARGET_NAME)
Q8B_UNIXNU_WORK := $(Q8B_TOP)/third_party/UniXNU/out/q8b/macos-27.3-26C5035r/q8b_macos
Q8B_USERDATA_IMG := $(Q8B_UNIXNU_WORK)/userdata/userdata-root.img
Q8B_PYTHON ?= $(if $(wildcard $(Q8B_TOP)/build/m3b/python/bin/python3),$(Q8B_TOP)/build/m3b/python/bin/python3,python3.13)
M3B_PYTHON := $(if $(filter docker,$(Q8B_BACKEND)),python3,$(Q8B_PYTHON))
