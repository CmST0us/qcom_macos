Q8B_CONFIG_FILE := $(Q8B_MAKE_TOP)/configs/$(Q8B_CONFIG)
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
export M7_VIDEO ?= 0
export M7_4K60 ?= 0
export M7_HDR10 ?= 0
ifneq ($(M7_HDR10),0)
ifneq ($(M7_HDR10),1)
$(error M7_HDR10 must be 0 or 1)
endif
ifneq ($(M7_4K60) $(M7_VIDEO),1 1)
$(error M7_HDR10=1 requires M7_4K60=1 M7_VIDEO=1)
endif
endif
ifneq ($(M7_4K60),0)
ifneq ($(M7_4K60),1)
$(error M7_4K60 must be 0 or 1)
endif
ifneq ($(M7_VIDEO),1)
$(error M7_4K60=1 requires M7_VIDEO=1)
endif
# The cycle's QEMU and verification submakes inherit the trial selectors.
ifneq ($(filter-out m4-preflight m4-cycle m4-pack _m4-pack qemu-m4 m4-slirp \
                    m4-display-verify m4-verify m6-verify m7-verify,$(MAKECMDGOALS)),)
$(error M7_4K60=1 and M7_HDR10=1 are only valid for an M7_VIDEO RAM trial)
endif
endif
ifneq ($(M7_VIDEO),0)
ifneq ($(M7_VIDEO),1)
$(error M7_VIDEO must be 0 or 1)
endif
ifneq ($(filter m3b-stage m3b-pack _m3b-pack m4-gop-pack _m4-gop-pack,$(MAKECMDGOALS)),)
$(error M7_VIDEO requires a native Metal RAM trial or the m5-init standalone profile)
endif
ifneq ($(filter m4-preflight m4-cycle m4-pack _m4-pack,$(MAKECMDGOALS)),)
ifneq ($(M5_GPU) $(M5_MOTION),4 0)
$(error M7_VIDEO=1 requires M5_GPU=4 M5_MOTION=0)
endif
ifneq ($(strip $(M4_SNAPSHOT) $(filter-out setup,$(M4_SESSION)) $(filter-out display desktop,$(M4_GOAL))),)
$(error M7_VIDEO=1 requires a display or desktop RAM trial without M4_SNAPSHOT)
endif
endif
endif
M6_RADIO ?= 0
M6_BT ?= probe
M6_WLAN ?= 0
# m4-cycle reads its selectors from the recipe environment before invoking _m4-pack.
export M6_LAN ?= $(M6_RADIO)
ifneq ($(words $(M6_BT)),1)
$(error M6_BT requires one mode)
endif
ifneq ($(filter probe usb load auto h4,$(M6_BT)),$(M6_BT))
$(error M6_BT must be probe, usb, load, auto or h4)
endif
ifneq ($(M6_WLAN),0)
ifneq ($(M6_WLAN),1)
$(error M6_WLAN must be 0 or 1)
endif
endif
ifeq ($(M6_RADIO),0)
ifneq ($(M6_BT) $(M6_WLAN) $(M6_LAN),probe 0 0)
$(error M6_BT hardware modes, M6_WLAN=1 and M6_LAN=1 require M6_RADIO=1)
endif
else
ifneq ($(M6_RADIO),1)
$(error M6_RADIO must be 0 or 1)
endif
ifneq ($(M6_LAN),0)
ifneq ($(M6_LAN),1)
$(error M6_LAN must be 0 or 1)
endif
endif
ifneq ($(filter m3b-stage m3b-pack _m3b-pack m4-gop-pack _m4-gop-pack,$(MAKECMDGOALS)),)
$(error M6_RADIO requires a one-shot M4 RAM graphics trial)
endif
# Check explicit settings before the storage rules supply their pack defaults.
ifneq ($(filter m4-preflight m4-cycle m4-pack _m4-pack,$(MAKECMDGOALS)),)
ifneq ($(M5_GPU) $(M4_USB) $(M5_MOTION),4 1 0)
$(error M6_RADIO=1 requires M5_GPU=4 M4_USB=1 M5_MOTION=0)
endif
ifneq ($(strip $(M4_SNAPSHOT) $(filter-out setup,$(M4_SESSION)) $(filter-out display desktop,$(M4_GOAL))),)
$(error M6_RADIO=1 requires a display or desktop RAM trial without M4_SNAPSHOT)
endif
endif
endif

override Q8B_STANDALONE_DPU :=
override Q8B_STANDALONE_VIDEO :=
ifneq ($(filter stage esp-image edl-bundle fastboot-bundle release flash-edl flash-fastboot \
                 qemu-smoke qemu-fastboot qemu-usb-boot usb-smoke usb-boot-smoke,$(MAKECMDGOALS)),)
M5_DPU ?= 0
ifneq ($(M5_MOTION),0)
$(error M5_MOTION is only valid for a one-shot RAM desktop trial)
endif
ifneq ($(M6_RADIO),0)
$(error M6_RADIO is only valid for a one-shot RAM graphics trial)
endif
ifneq ($(M5_DPU),0)
ifneq ($(M5_DPU),2)
ifneq ($(M5_DPU),3)
$(error Standalone M5_DPU must be 0, 2 or 3; mode 1 is one-shot only)
endif
endif
endif
ifneq ($(filter 2 3,$(M5_DPU))$(filter 1,$(M7_VIDEO)),)
ifneq ($(Q8B_CONFIG) $(Q8B_BOOT_PROFILE) $(Q8B_BOOT_MODE) $(Q8B_FLASH_LAYOUT),q8b_macos27_edl_m5_defconfig m5-init auto standalone)
$(error Standalone M5_DPU=$(M5_DPU) M7_VIDEO=$(M7_VIDEO) requires Q8B_CONFIG=q8b_macos27_edl_m5_defconfig)
endif
ifneq ($(origin M5_GPU),undefined)
ifneq ($(M5_GPU),4)
$(error Standalone M5_DPU=$(M5_DPU) M7_VIDEO=$(M7_VIDEO) requires native M5_GPU=4)
endif
endif
ifneq ($(filter m4-cycle m4-preflight m3b-stage %pack qemu-m3b qemu-m4 qemu-case-m3b%,$(MAKECMDGOALS)),)
$(error Run standalone M5_DPU or M7_VIDEO and one-shot trials in separate make invocations)
endif
ifneq ($(strip $(M4_RAM_SEED) $(M4_SNAPSHOT) $(filter-out persistent,$(M4_SESSION)) \
               $(filter-out 0,$(M4_UART) $(M4_TRACE) $(M4_RAM_FIRST_INSTALL))),)
$(error Standalone M5_DPU=$(M5_DPU) M7_VIDEO=$(M7_VIDEO) conflicts with one-shot RAM, snapshot or diagnostic settings)
endif
endif
ifneq ($(M5_DPU),0)
override Q8B_STANDALONE_DPU := --dpu $(M5_DPU)
override Q8B_STAGE_NAME := $(Q8B_STAGE_NAME)-dpu$(M5_DPU)
override Q8B_TARGET_NAME := $(Q8B_TARGET_NAME)-dpu$(M5_DPU)
endif
ifeq ($(M7_VIDEO),1)
override Q8B_STANDALONE_VIDEO := --video
override Q8B_STAGE_NAME := $(Q8B_STAGE_NAME)-vpu
override Q8B_TARGET_NAME := $(Q8B_TARGET_NAME)-vpu
endif
endif

Q8B_STAGE_DIR := $(Q8B_TOP)/build/stage/$(Q8B_STAGE_NAME)
Q8B_IMAGE_DIR := $(Q8B_TOP)/build/images/$(Q8B_TARGET_NAME)
Q8B_ESP_IMAGE := $(Q8B_IMAGE_DIR)/esp.img
Q8B_RELEASE_DIR := $(Q8B_OUT_DIR)/release/$(Q8B_TARGET_NAME)
Q8B_UNIXNU_WORK := $(Q8B_TOP)/third_party/UniXNU/out/q8b/macos-27.3-26C5035r/q8b_macos
Q8B_USERDATA_IMG := $(Q8B_UNIXNU_WORK)/userdata/userdata-root.img
Q8B_PYTHON ?= $(if $(wildcard $(Q8B_MAKE_TOP)/build/m3b/python/bin/python3),$(Q8B_TOP)/build/m3b/python/bin/python3,python3.13)
M3B_PYTHON := $(if $(filter docker,$(Q8B_BACKEND)),python3,$(Q8B_PYTHON))
