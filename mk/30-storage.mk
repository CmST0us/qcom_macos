.PHONY: policies userdata make-data-seed stage

DATA_BOOT_PROFILE ?= data-resume
TRIAL_SECONDS ?= 100
# Direct radio and video packs use the same RAM diagnostics as bench-trial.
ifneq ($(filter trial-pack _trial-pack bench-trial bench-preflight,$(MAKECMDGOALS)),)
ifneq ($(filter 1,$(RADIO_TRIAL) $(VIDEO_CODEC)),)
TRIAL_SESSION ?= setup
TRIAL_UART ?= 1
TRIAL_TRACE ?= auth
TRIAL_MEMORY_MIB ?= 12256
endif
endif
TRIAL_SESSION ?= persistent
TRIAL_UART ?= 0
TRIAL_TRACE ?= 0
TRIAL_TRACE_MODE = $(strip $(TRIAL_TRACE))
TRIAL_RUNTIME = build/cpu-metal/runtime$(if $(filter activation login auth,$(TRIAL_TRACE_MODE)),/$(TRIAL_TRACE_MODE))
TRIAL_MEMORY_MIB ?= 6144
# The dedicated build target defaults to native Adreno Metal. RAM trials remain opt-in.
GPU_RUNTIME_MODE := $(if $(filter undefined,$(origin GPU_MODE)),4,$(GPU_MODE))
GPU_MODE ?= 0
DPU_MODE ?= 0
.PHONY: data-seed oneshot-stage oneshot-pack lab-data-seed apfs-role-seed apfs-container-seed apfs-sibling-seed apfs-group-seed
.PHONY: install-seed ufs-layout
ufs-layout:
	@"$(Q8B_PYTHON)" -B ./scripts/lib/ufs_layout.py

# APFS formatting runs on a Mac. A Linux builder can consume the validated packed input.
install-seed:
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/grow-data-seed.py \
		--base "$(Q8B_DL_DIR)/q8b-data-seed/data.dbr" \
		--bytes "$$("$(Q8B_PYTHON)" -B ./scripts/lib/ufs_layout.py --data-bytes)" \
		--output "$(Q8B_DL_DIR)/q8b-install/data.dbr"

data-seed:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" bash ./scripts/30-storage/make-data-seed.sh

lab-data-seed:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" \
		bash ./scripts/30-storage/make-data-seed.sh --lab-output "$(RAM_DATA_SEED)"

apfs-role-seed apfs-container-seed apfs-sibling-seed apfs-group-seed:
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/build-apfs-role-seed.py --output "$(RAM_DATA_SEED)" \
		$(if $(filter apfs-container-seed,$@),--initialize-container,) \
		$(if $(filter apfs-sibling-seed,$@),--retain-sibling,) \
		$(if $(filter apfs-group-seed,$@),--pair-system,)

oneshot-stage:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/stage-payload.sh --profile "$(DATA_BOOT_PROFILE)" \
		--boot-mode oneshot --out-dir "build/data-boot/$(DATA_BOOT_PROFILE)" \
		$(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))

.PHONY: lavapipe-driver test-cpu-metal-render delta-baseline cpu-metal-runtime trial-pack gop-trial-pack
delta-baseline:
	@Q8B_ADB_SERIAL="$(ADB_SERIAL)" "$(Q8B_PYTHON)" -u ./scripts/40-deploy/dualboot-trial-device.py baseline

lavapipe-driver:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_PYTHON="$(Q8B_PYTHON)" bash ./scripts/30-storage/build-lavapipe.sh

test-cpu-metal-render: lavapipe-driver
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" "$(Q8B_PYTHON)" ./scripts/30-storage/build-graphics-runtime.py --host-test

cpu-metal-runtime: lavapipe-driver
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" "$(Q8B_PYTHON)" ./scripts/30-storage/build-graphics-runtime.py

.PHONY: turnip-driver adreno-metal-bundle adreno-runtime
turnip-driver:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_PYTHON="$(Q8B_PYTHON)" bash ./scripts/30-storage/build-turnip-driver.sh

adreno-metal-bundle:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" python3.12 -B ./scripts/30-storage/build-adreno-metal.py

adreno-runtime: mount-runtime $(if $(filter 3,$(GPU_RUNTIME_MODE)),turnip-driver,$(if $(filter 4,$(GPU_RUNTIME_MODE)),adreno-metal-bundle))
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" "$(Q8B_PYTHON)" -B ./scripts/30-storage/build-graphics-runtime.py --gpu "$(GPU_RUNTIME_MODE)"

# Hold the host device lock across staging and packing. The child make writes
# a private directory, so it cannot accidentally publish a half-built trial.
TRIAL_SUBMAKE := $(MAKE)
oneshot-pack gop-trial-pack trial-pack:
	@python3 -B ./scripts/lib/trial_lock.py "$(TRIAL_SUBMAKE)" --no-print-directory _$@

.PHONY: _oneshot-pack _gop-trial-pack _trial-pack
ifneq ($(filter _oneshot-pack _gop-trial-pack _trial-pack,$(MAKECMDGOALS)),)
ifeq ($(strip $(ONESHOT_TRIAL_DIR)),)
$(error Use oneshot-pack, gop-trial-pack or trial-pack to allocate a private trial directory)
endif
ifneq ($(AQUA_MOTION),0)
ifneq ($(AQUA_MOTION),1)
$(error AQUA_MOTION must be 0 or 1)
endif
ifeq ($(filter desktop-4-2 desktop-4-3,$(TRIAL_GOAL)-$(GPU_MODE)-$(DPU_MODE)),)
$(error AQUA_MOTION=1 requires a direct scanout Adreno desktop trial)
endif
endif
ifneq ($(DPU_MODE),0)
ifneq ($(GPU_MODE),4)
$(error DPU_MODE requires GPU_MODE=4)
endif
ifneq ($(DPU_MODE),1)
ifneq ($(DPU_MODE),2)
ifneq ($(DPU_MODE),3)
$(error DPU_MODE must be 0, 1, 2 or 3)
endif
endif
endif
endif
ifneq ($(GPU_MODE),0)
TRIAL_GOAL ?= display
ifneq ($(words $(GPU_MODE)),1)
$(error GPU_MODE must be one of 0, 1, 2, 3 or 4)
endif
ifneq ($(GPU_MODE),$(filter 1 2 3 4,$(GPU_MODE)))
$(error GPU_MODE must be one of 0, 1, 2, 3 or 4)
endif
ifneq ($(MAKECMDGOALS) $(TRIAL_SESSION) $(TRIAL_TRACE_MODE) $(TRIAL_UART) $(TRIAL_MEMORY_MIB),_trial-pack setup auth 1 12256)
$(error GPU_MODE requires trial-pack TRIAL_SESSION=setup TRIAL_TRACE=auth TRIAL_UART=1 TRIAL_MEMORY_MIB=12256)
endif
ifeq ($(TRIAL_GOAL),desktop)
ifeq ($(strip $(RAM_DATA_SEED)),)
$(error GPU_MODE desktop requires RAM_DATA_SEED)
endif
else ifneq ($(TRIAL_GOAL),display)
$(error GPU_MODE requires TRIAL_GOAL=display or desktop)
endif
ifneq ($(strip $(RAM_SNAPSHOT)),)
$(error GPU_MODE conflicts with RAM_SNAPSHOT)
endif
ifeq ($(GPU_MODE),3)
override TRIAL_RUNTIME := build/adreno/turnip-runtime/auth
else ifeq ($(VIDEO_CODEC),1)
override VIDEO_RUNTIME := video$(if $(filter 1,$(RADIO_TRIAL)),$(if $(filter h4,$(BT_MODE)),-radio-h4,-radio))
override VIDEO_RUNTIME_SUFFIX := $(if $(filter 1,$(VIDEO_4K60)),-4k60)$(if $(filter 1,$(VIDEO_HDR10)),-hdr10)
override TRIAL_RUNTIME := build/adreno/native-runtime/$(VIDEO_RUNTIME)$(VIDEO_RUNTIME_SUFFIX)
else ifeq ($(RADIO_TRIAL),1)
override TRIAL_RUNTIME := build/adreno/native-runtime/$(if $(filter h4,$(BT_MODE)),radio-h4,radio)
else ifeq ($(GPU_MODE),4)
override TRIAL_RUNTIME := build/adreno/native-runtime/$(if $(filter 1,$(AQUA_MOTION)),motion,auth)
else
override TRIAL_RUNTIME := build/cpu-metal/runtime/auth
endif
endif
ifeq ($(USB_HOST),1)
ifneq ($(MAKECMDGOALS) $(TRIAL_SESSION) $(TRIAL_UART),_trial-pack setup 1)
$(error USB_HOST=1 requires trial-pack TRIAL_SESSION=setup TRIAL_UART=1)
endif
ifneq ($(filter-out display desktop,$(TRIAL_GOAL)),)
$(error USB_HOST=1 requires TRIAL_GOAL=display or desktop)
endif
ifneq ($(strip $(RAM_SNAPSHOT)),)
$(error USB_HOST=1 conflicts with RAM_SNAPSHOT)
endif
endif
endif
ONESHOT_BUNDLE_CMD = "$(ENV_PYTHON)" ./scripts/lib/oneshot_bundle.py --out "$(ONESHOT_TRIAL_DIR)" --seconds "$(TRIAL_SECONDS)"
_gop-trial-pack: override DATA_BOOT_PROFILE = data-resume
_gop-trial-pack: oneshot-stage
	@$(call RUN_IN_ENV,$(ONESHOT_BUNDLE_CMD) build/data-boot/data-resume --display)

_trial-pack:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/stage-payload.sh --profile data-resume \
		--boot-mode oneshot --out-dir build/data-boot/data-resume --mount-runtime "$(TRIAL_RUNTIME)" --memory-mib "$(TRIAL_MEMORY_MIB)" \
		$(if $(filter-out 0,$(GPU_MODE)),--adreno-kernel,) \
		$(if $(filter activation,$(TRIAL_TRACE_MODE)),--trial-bootlog,) $(if $(filter login,$(TRIAL_TRACE_MODE)),--trial-account,) \
		$(if $(filter auth,$(TRIAL_TRACE_MODE)),--trial-auth,) \
		$(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))
	@$(call RUN_IN_ENV,$(ONESHOT_BUNDLE_CMD) build/data-boot/data-resume \
		--display --session "$(TRIAL_SESSION)" $(if $(filter 1,$(TRIAL_UART)),--uart,) \
		$(if $(filter 1,$(USB_HOST)),--usb,) \
		$(if $(filter 1,$(RADIO_TRIAL)),--bt "$(BT_MODE)" $(if $(filter 1,$(WLAN_PROBE)),--wlan,)) \
		$(if $(filter 1,$(LAN_PROBE)),--lan,) \
		$(if $(filter-out 0,$(GPU_MODE)),--gpu "$(GPU_MODE)",) \
		$(if $(filter-out 0,$(DPU_MODE)),--dpu "$(DPU_MODE)",) \
		$(if $(RAM_DATA_SEED),--ram-seed "$(RAM_DATA_SEED)",) \
		$(if $(RAM_SNAPSHOT),--snapshot "$(RAM_SNAPSHOT)",) \
		$(if $(filter 1,$(RAM_FIRST_INSTALL)),--first-install,) \
		$(if $(filter 1,$(TRIAL_TRACE_MODE)),--trace,) \
		$(if $(filter network activation login auth,$(TRIAL_TRACE_MODE)),--trace "$(TRIAL_TRACE_MODE)",) \
		--delta-base build/cpu-metal/firmware-base.macho)

_oneshot-pack: oneshot-stage
	@$(call RUN_IN_ENV,$(ONESHOT_BUNDLE_CMD) "build/data-boot/$(DATA_BOOT_PROFILE)")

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
		$(if $(filter adreno-metal,$(Q8B_BOOT_PROFILE)),--memory-mib 12256,) \
		$(Q8B_STANDALONE_DPU) $(Q8B_STANDALONE_VIDEO) \
		$(if $(filter 1,$(USB_HOST)),--usb-host,) \
		$(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))
