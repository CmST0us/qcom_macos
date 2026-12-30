USB_HOST ?= 0
ifneq ($(USB_HOST),0)
ifneq ($(USB_HOST),1)
$(error USB_HOST must be 0 or 1)
endif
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
