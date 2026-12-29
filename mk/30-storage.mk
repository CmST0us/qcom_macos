.PHONY: policies userdata make-data-seed stage

M3B_PROFILE ?= m3b-resume
M3B_SECONDS ?= 100
# Direct radio and video packs use the same RAM diagnostics as m4-cycle.
ifneq ($(filter m4-pack _m4-pack m4-cycle m4-preflight,$(MAKECMDGOALS)),)
ifneq ($(filter 1,$(M6_RADIO) $(M7_VIDEO)),)
M4_SESSION ?= setup
M4_UART ?= 1
M4_TRACE ?= auth
M4_MEMORY_MIB ?= 12256
endif
endif
M4_SESSION ?= persistent
M4_UART ?= 0
M4_TRACE ?= 0
M4_TRACE_MODE = $(strip $(M4_TRACE))
M4_RUNTIME = build/m4/runtime$(if $(filter activation login auth,$(M4_TRACE_MODE)),/$(M4_TRACE_MODE))
M4_MEMORY_MIB ?= 6144
# The dedicated build target defaults to native. M4 trials remain opt-in.
M5_RUNTIME_MODE := $(if $(filter undefined,$(origin M5_GPU)),4,$(M5_GPU))
M5_GPU ?= 0
M5_DPU ?= 0
.PHONY: m3b-seed m3b-stage m3b-pack m4-lab-seed m4-role-seed m4-container-seed m4-sibling-seed m4-group-seed
.PHONY: install-seed ufs-layout
ufs-layout:
	@"$(Q8B_PYTHON)" -B ./scripts/lib/ufs_layout.py

# APFS formatting runs on a Mac. A Linux builder can consume the validated packed input.
install-seed:
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/grow-data-seed.py \
		--base "$(Q8B_DL_DIR)/q8b-m3b/data.dbr" \
		--bytes "$$("$(Q8B_PYTHON)" -B ./scripts/lib/ufs_layout.py --data-bytes)" \
		--output "$(Q8B_DL_DIR)/q8b-install/data.dbr"

m3b-seed:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" bash ./scripts/30-storage/make-data-seed.sh

m4-lab-seed:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" \
		bash ./scripts/30-storage/make-data-seed.sh --lab-output "$(M4_RAM_SEED)"

m4-role-seed m4-container-seed m4-sibling-seed m4-group-seed:
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/m4-role-seed.py --output "$(M4_RAM_SEED)" \
		$(if $(filter m4-container-seed,$@),--initialize-container,) \
		$(if $(filter m4-sibling-seed,$@),--retain-sibling,) \
		$(if $(filter m4-group-seed,$@),--pair-system,)

m3b-stage:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/stage-payload.sh --profile "$(M3B_PROFILE)" \
		--boot-mode oneshot --out-dir "build/m3b/$(M3B_PROFILE)" \
		$(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))

.PHONY: m4-lavapipe test-m4-render m4-baseline m4-runtime m4-pack m4-gop-pack
m4-baseline:
	@Q8B_ADB_SERIAL="$(ADB_SERIAL)" "$(Q8B_PYTHON)" -u ./scripts/40-deploy/m3b-device.py baseline

m4-lavapipe:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_PYTHON="$(Q8B_PYTHON)" bash ./scripts/30-storage/build-m4-lavapipe.sh

test-m4-render: m4-lavapipe
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" "$(Q8B_PYTHON)" ./scripts/30-storage/build-m4-runtime.py --host-test

m4-runtime: m4-lavapipe
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" "$(Q8B_PYTHON)" ./scripts/30-storage/build-m4-runtime.py

.PHONY: m5-turnip m5-native m5-runtime
m5-turnip:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_PYTHON="$(Q8B_PYTHON)" bash ./scripts/30-storage/build-m5-turnip.sh

m5-native:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" python3.12 -B ./scripts/30-storage/build-m5-nativemetal.py

m5-runtime: m3b-runtime $(if $(filter 3,$(M5_RUNTIME_MODE)),m5-turnip,$(if $(filter 4,$(M5_RUNTIME_MODE)),m5-native))
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" "$(Q8B_PYTHON)" -B ./scripts/30-storage/build-m4-runtime.py --gpu "$(M5_RUNTIME_MODE)"

# Hold the host device lock across staging and packing. The child make writes
# a private directory, so it cannot accidentally publish a half-built trial.
M3B_SUBMAKE := $(MAKE)
m3b-pack m4-gop-pack m4-pack:
	@python3 -B ./scripts/lib/m3b_trial.py "$(M3B_SUBMAKE)" --no-print-directory _$@

.PHONY: _m3b-pack _m4-gop-pack _m4-pack
ifneq ($(filter _m3b-pack _m4-gop-pack _m4-pack,$(MAKECMDGOALS)),)
ifeq ($(strip $(M3B_TRIAL_DIR)),)
$(error Use m3b-pack, m4-gop-pack or m4-pack to allocate a private trial directory)
endif
ifneq ($(M5_MOTION),0)
ifneq ($(M5_MOTION),1)
$(error M5_MOTION must be 0 or 1)
endif
ifeq ($(filter desktop-4-2 desktop-4-3,$(M4_GOAL)-$(M5_GPU)-$(M5_DPU)),)
$(error M5_MOTION=1 requires a direct scanout M5 desktop trial)
endif
endif
ifneq ($(M5_DPU),0)
ifneq ($(M5_GPU),4)
$(error M5_DPU requires M5_GPU=4)
endif
ifneq ($(M5_DPU),1)
ifneq ($(M5_DPU),2)
ifneq ($(M5_DPU),3)
$(error M5_DPU must be 0, 1, 2 or 3)
endif
endif
endif
endif
ifneq ($(M5_GPU),0)
M4_GOAL ?= display
ifneq ($(words $(M5_GPU)),1)
$(error M5_GPU must be one of 0, 1, 2, 3 or 4)
endif
ifneq ($(M5_GPU),$(filter 1 2 3 4,$(M5_GPU)))
$(error M5_GPU must be one of 0, 1, 2, 3 or 4)
endif
ifneq ($(MAKECMDGOALS) $(M4_SESSION) $(M4_TRACE_MODE) $(M4_UART) $(M4_MEMORY_MIB),_m4-pack setup auth 1 12256)
$(error M5_GPU requires m4-pack M4_SESSION=setup M4_TRACE=auth M4_UART=1 M4_MEMORY_MIB=12256)
endif
ifeq ($(M4_GOAL),desktop)
ifeq ($(strip $(M4_RAM_SEED)),)
$(error M5_GPU desktop requires M4_RAM_SEED)
endif
else ifneq ($(M4_GOAL),display)
$(error M5_GPU requires M4_GOAL=display or desktop)
endif
ifneq ($(strip $(M4_SNAPSHOT)),)
$(error M5_GPU conflicts with M4_SNAPSHOT)
endif
ifeq ($(M5_GPU),3)
override M4_RUNTIME := build/m5/turnip-runtime/auth
else ifeq ($(M7_VIDEO),1)
override M7_RUNTIME := video$(if $(filter 1,$(M6_RADIO)),$(if $(filter h4,$(M6_BT)),-radio-h4,-radio))
override M7_RUNTIME_SUFFIX := $(if $(filter 1,$(M7_4K60)),-4k60)$(if $(filter 1,$(M7_HDR10)),-hdr10)
override M4_RUNTIME := build/m5/native-runtime/$(M7_RUNTIME)$(M7_RUNTIME_SUFFIX)
else ifeq ($(M6_RADIO),1)
override M4_RUNTIME := build/m5/native-runtime/$(if $(filter h4,$(M6_BT)),radio-h4,radio)
else ifeq ($(M5_GPU),4)
override M4_RUNTIME := build/m5/native-runtime/$(if $(filter 1,$(M5_MOTION)),motion,auth)
else
override M4_RUNTIME := build/m4/runtime/auth
endif
endif
ifeq ($(M4_USB),1)
ifneq ($(MAKECMDGOALS) $(M4_SESSION) $(M4_UART),_m4-pack setup 1)
$(error M4_USB=1 requires m4-pack M4_SESSION=setup M4_UART=1)
endif
ifneq ($(filter-out display desktop,$(M4_GOAL)),)
$(error M4_USB=1 requires M4_GOAL=display or desktop)
endif
ifneq ($(strip $(M4_SNAPSHOT)),)
$(error M4_USB=1 conflicts with M4_SNAPSHOT)
endif
endif
endif
M3B_BUNDLE = "$(M3B_PYTHON)" ./scripts/lib/m3b_bundle.py --out "$(M3B_TRIAL_DIR)" --seconds "$(M3B_SECONDS)"
_m4-gop-pack: override M3B_PROFILE = m3b-resume
_m4-gop-pack: m3b-stage
	@$(call RUN_IN_ENV,$(M3B_BUNDLE) build/m3b/m3b-resume --display)

_m4-pack:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/stage-payload.sh --profile m3b-resume \
		--boot-mode oneshot --out-dir build/m3b/m3b-resume --mount-runtime "$(M4_RUNTIME)" --memory-mib "$(M4_MEMORY_MIB)" \
		$(if $(filter-out 0,$(M5_GPU)),--adreno-kernel,) \
		$(if $(filter activation,$(M4_TRACE_MODE)),--trial-bootlog,) $(if $(filter login,$(M4_TRACE_MODE)),--trial-account,) \
		$(if $(filter auth,$(M4_TRACE_MODE)),--trial-auth,) \
		$(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))
	@$(call RUN_IN_ENV,$(M3B_BUNDLE) build/m3b/m3b-resume \
		--display --session "$(M4_SESSION)" $(if $(filter 1,$(M4_UART)),--uart,) \
		$(if $(filter 1,$(M4_USB)),--usb,) \
		$(if $(filter 1,$(M6_RADIO)),--bt "$(M6_BT)" $(if $(filter 1,$(M6_WLAN)),--wlan,)) \
		$(if $(filter 1,$(M6_LAN)),--lan,) \
		$(if $(filter-out 0,$(M5_GPU)),--gpu "$(M5_GPU)",) \
		$(if $(filter-out 0,$(M5_DPU)),--dpu "$(M5_DPU)",) \
		$(if $(M4_RAM_SEED),--ram-seed "$(M4_RAM_SEED)",) \
		$(if $(M4_SNAPSHOT),--snapshot "$(M4_SNAPSHOT)",) \
		$(if $(filter 1,$(M4_RAM_FIRST_INSTALL)),--first-install,) \
		$(if $(filter 1,$(M4_TRACE_MODE)),--trace,) \
		$(if $(filter network activation login auth,$(M4_TRACE_MODE)),--trace "$(M4_TRACE_MODE)",) \
		--delta-base build/m4/firmware-base.macho)

_m3b-pack: m3b-stage
	@$(call RUN_IN_ENV,$(M3B_BUNDLE) "build/m3b/$(M3B_PROFILE)")

policies:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/build-policies.sh)

userdata:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/build-userdata.sh)

make-data-seed:
	@bash "$(Q8B_TOP)/scripts/30-storage/make-data-seed.sh" --dry-run

ifeq ($(Q8B_UFS_LAYOUT),2)
ifeq ($(strip $(Q8B_DATA_RAMDISK)),)
stage: install-seed
endif
endif
stage:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/stage-payload.sh --profile "$(Q8B_BOOT_PROFILE)" \
		--boot-mode "$(Q8B_BOOT_MODE)" --out-dir "build/stage/$(Q8B_STAGE_NAME)" \
		$(if $(filter m5-init,$(Q8B_BOOT_PROFILE)),--memory-mib 12256,) \
		$(Q8B_STANDALONE_DPU) $(Q8B_STANDALONE_VIDEO) \
		$(if $(filter 1,$(M4_USB)),--usb-host,) \
		$(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))
