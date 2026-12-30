Q8B_CONFIG_FILE := $(Q8B_MAKE_TOP)/configs/$(Q8B_CONFIG)
ifeq ($(wildcard $(Q8B_CONFIG_FILE)),)
$(error Missing defconfig: $(Q8B_CONFIG_FILE))
endif

include $(Q8B_CONFIG_FILE)

USB_HOST ?= 0
ifneq ($(USB_HOST),0)
ifneq ($(USB_HOST),1)
$(error USB_HOST must be 0 or 1)
endif
endif
Q8B_STAGE_NAME := $(Q8B_BOOT_PROFILE)
ifneq ($(filter cpu-metal-1 adreno-metal-1,$(Q8B_BOOT_PROFILE)-$(USB_HOST)),)
Q8B_STAGE_NAME := $(Q8B_BOOT_PROFILE)-host
Q8B_TARGET_NAME := $(Q8B_TARGET_NAME)-host
endif

ifeq ($(Q8B_USB_FASTBOOT),1)
Q8B_TARGET_NAME := $(Q8B_TARGET_NAME)-usb
endif

# bench-trial and its child makes own the one-shot selector, including probe mode 1.
AQUA_MOTION ?= 0
export VIDEO_CODEC ?= 0
export VIDEO_4K60 ?= 0
export VIDEO_HDR10 ?= 0
ifneq ($(VIDEO_HDR10),0)
ifneq ($(VIDEO_HDR10),1)
$(error VIDEO_HDR10 must be 0 or 1)
endif
ifneq ($(VIDEO_4K60) $(VIDEO_CODEC),1 1)
$(error VIDEO_HDR10=1 requires VIDEO_4K60=1 VIDEO_CODEC=1)
endif
endif
ifneq ($(VIDEO_4K60),0)
ifneq ($(VIDEO_4K60),1)
$(error VIDEO_4K60 must be 0 or 1)
endif
ifneq ($(VIDEO_CODEC),1)
$(error VIDEO_4K60=1 requires VIDEO_CODEC=1)
endif
# The cycle's QEMU and verification submakes inherit the trial selectors.
ifneq ($(filter-out bench-preflight bench-trial trial-pack _trial-pack qemu-delta uart-slirp \
                    display-verify desktop-verify radio-verify video-verify,$(MAKECMDGOALS)),)
$(error VIDEO_4K60=1 and VIDEO_HDR10=1 are only valid for an VIDEO_CODEC RAM trial)
endif
endif
ifneq ($(VIDEO_CODEC),0)
ifneq ($(VIDEO_CODEC),1)
$(error VIDEO_CODEC must be 0 or 1)
endif
ifneq ($(filter oneshot-stage oneshot-pack _oneshot-pack gop-trial-pack _gop-trial-pack,$(MAKECMDGOALS)),)
$(error VIDEO_CODEC requires a native Metal RAM trial or the adreno-metal standalone profile)
endif
ifneq ($(filter bench-preflight bench-trial trial-pack _trial-pack,$(MAKECMDGOALS)),)
ifneq ($(GPU_MODE) $(AQUA_MOTION),4 0)
$(error VIDEO_CODEC=1 requires GPU_MODE=4 AQUA_MOTION=0)
endif
ifneq ($(strip $(RAM_SNAPSHOT) $(filter-out setup,$(TRIAL_SESSION)) $(filter-out display desktop,$(TRIAL_GOAL))),)
$(error VIDEO_CODEC=1 requires a display or desktop RAM trial without RAM_SNAPSHOT)
endif
endif
endif
RADIO_TRIAL ?= 0
BT_MODE ?= probe
WLAN_PROBE ?= 0
# bench-trial reads its selectors from the recipe environment before invoking _trial-pack.
export LAN_PROBE ?= $(RADIO_TRIAL)
ifneq ($(words $(BT_MODE)),1)
$(error BT_MODE requires one mode)
endif
ifneq ($(filter probe usb load auto h4,$(BT_MODE)),$(BT_MODE))
$(error BT_MODE must be probe, usb, load, auto or h4)
endif
ifneq ($(WLAN_PROBE),0)
ifneq ($(WLAN_PROBE),1)
$(error WLAN_PROBE must be 0 or 1)
endif
endif
ifeq ($(RADIO_TRIAL),0)
ifneq ($(BT_MODE) $(WLAN_PROBE) $(LAN_PROBE),probe 0 0)
$(error BT_MODE hardware modes, WLAN_PROBE=1 and LAN_PROBE=1 require RADIO_TRIAL=1)
endif
else
ifneq ($(RADIO_TRIAL),1)
$(error RADIO_TRIAL must be 0 or 1)
endif
ifneq ($(LAN_PROBE),0)
ifneq ($(LAN_PROBE),1)
$(error LAN_PROBE must be 0 or 1)
endif
endif
ifneq ($(filter oneshot-stage oneshot-pack _oneshot-pack gop-trial-pack _gop-trial-pack,$(MAKECMDGOALS)),)
$(error RADIO_TRIAL requires a one-shot RAM graphics trial)
endif
# Check explicit settings before the storage rules supply their pack defaults.
ifneq ($(filter bench-preflight bench-trial trial-pack _trial-pack,$(MAKECMDGOALS)),)
ifneq ($(GPU_MODE) $(USB_HOST) $(AQUA_MOTION),4 1 0)
$(error RADIO_TRIAL=1 requires GPU_MODE=4 USB_HOST=1 AQUA_MOTION=0)
endif
ifneq ($(strip $(RAM_SNAPSHOT) $(filter-out setup,$(TRIAL_SESSION)) $(filter-out display desktop,$(TRIAL_GOAL))),)
$(error RADIO_TRIAL=1 requires a display or desktop RAM trial without RAM_SNAPSHOT)
endif
endif
endif

override Q8B_STANDALONE_DPU :=
override Q8B_STANDALONE_VIDEO :=
ifneq ($(filter stage esp-image edl-bundle fastboot-bundle release flash-edl flash-fastboot \
                 qemu-smoke qemu-fastboot qemu-usb-boot usb-smoke usb-boot-smoke,$(MAKECMDGOALS)),)
DPU_MODE ?= 0
ifneq ($(AQUA_MOTION),0)
$(error AQUA_MOTION is only valid for a one-shot RAM desktop trial)
endif
ifneq ($(RADIO_TRIAL),0)
$(error RADIO_TRIAL is only valid for a one-shot RAM graphics trial)
endif
ifneq ($(DPU_MODE),0)
ifneq ($(DPU_MODE),2)
ifneq ($(DPU_MODE),3)
$(error Standalone DPU_MODE must be 0, 2 or 3; mode 1 is one-shot only)
endif
endif
endif
ifneq ($(filter 2 3,$(DPU_MODE))$(filter 1,$(VIDEO_CODEC)),)
ifneq ($(Q8B_CONFIG) $(Q8B_BOOT_PROFILE) $(Q8B_BOOT_MODE) $(Q8B_FLASH_LAYOUT),q8b_macos27_edl_adreno_defconfig adreno-metal auto standalone)
$(error Standalone DPU_MODE=$(DPU_MODE) VIDEO_CODEC=$(VIDEO_CODEC) requires Q8B_CONFIG=q8b_macos27_edl_adreno_defconfig)
endif
ifneq ($(origin GPU_MODE),undefined)
ifneq ($(GPU_MODE),4)
$(error Standalone DPU_MODE=$(DPU_MODE) VIDEO_CODEC=$(VIDEO_CODEC) requires native GPU_MODE=4)
endif
endif
ifneq ($(filter bench-trial bench-preflight oneshot-stage %pack qemu-oneshot qemu-delta qemu-case-oneshot%,$(MAKECMDGOALS)),)
$(error Run standalone DPU_MODE or VIDEO_CODEC and one-shot trials in separate make invocations)
endif
ifneq ($(strip $(RAM_DATA_SEED) $(RAM_SNAPSHOT) $(filter-out persistent,$(TRIAL_SESSION)) \
               $(filter-out 0,$(TRIAL_UART) $(TRIAL_TRACE) $(RAM_FIRST_INSTALL))),)
$(error Standalone DPU_MODE=$(DPU_MODE) VIDEO_CODEC=$(VIDEO_CODEC) conflicts with one-shot RAM, snapshot or diagnostic settings)
endif
endif
ifneq ($(DPU_MODE),0)
override Q8B_STANDALONE_DPU := --dpu $(DPU_MODE)
override Q8B_STAGE_NAME := $(Q8B_STAGE_NAME)-dpu$(DPU_MODE)
override Q8B_TARGET_NAME := $(Q8B_TARGET_NAME)-dpu$(DPU_MODE)
endif
ifeq ($(VIDEO_CODEC),1)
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
Q8B_PYTHON ?= $(if $(wildcard $(Q8B_MAKE_TOP)/build/data-boot/python/bin/python3),$(Q8B_TOP)/build/data-boot/python/bin/python3,python3.13)
ENV_PYTHON := $(if $(filter docker,$(Q8B_BACKEND)),python3,$(Q8B_PYTHON))
