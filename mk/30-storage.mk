.PHONY: policies userdata make-data-seed stage

M3B_PROFILE ?= m3b-resume
M3B_SECONDS ?= 100
M4_SESSION ?= persistent
M4_UART ?= 0
M4_TRACE ?= 0
M4_TRACE_MODE = $(strip $(M4_TRACE))
M4_RUNTIME = build/m4/runtime$(if $(filter activation login,$(M4_TRACE_MODE)),/$(M4_TRACE_MODE))
M4_MEMORY_MIB ?= 6144
.PHONY: m3b-seed m3b-stage m3b-pack
m3b-seed:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" bash ./scripts/30-storage/make-data-seed.sh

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

m4-gop-pack: override M3B_PROFILE = m3b-resume
m4-gop-pack: m3b-stage
	@$(call RUN_IN_ENV,"$(M3B_PYTHON)" ./scripts/lib/m3b_bundle.py build/m3b/m3b-resume --seconds "$(M3B_SECONDS)" --display)

m4-pack:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/stage-payload.sh --profile m3b-resume \
		--boot-mode oneshot --out-dir build/m3b/m3b-resume --mount-runtime "$(M4_RUNTIME)" --memory-mib "$(M4_MEMORY_MIB)" \
		$(if $(filter activation,$(M4_TRACE_MODE)),--trial-bootlog,) $(if $(filter login,$(M4_TRACE_MODE)),--trial-account,) \
		$(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))
	@$(call RUN_IN_ENV,"$(M3B_PYTHON)" ./scripts/lib/m3b_bundle.py build/m3b/m3b-resume --seconds "$(M3B_SECONDS)" \
		--display --session "$(M4_SESSION)" $(if $(filter 1,$(M4_UART)),--uart,) \
		$(if $(filter 1,$(M4_TRACE_MODE)),--trace,) \
		$(if $(filter network activation login,$(M4_TRACE_MODE)),--trace "$(M4_TRACE_MODE)",) \
		--delta-base build/m4/firmware-base.macho)

m3b-pack: m3b-stage
	@$(call RUN_IN_ENV,"$(M3B_PYTHON)" ./scripts/lib/m3b_bundle.py "build/m3b/$(M3B_PROFILE)" --seconds "$(M3B_SECONDS)")

policies:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/build-policies.sh)

userdata:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/build-userdata.sh)

make-data-seed:
	@bash "$(Q8B_TOP)/scripts/30-storage/make-data-seed.sh" --dry-run

stage:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/stage-payload.sh --profile "$(Q8B_BOOT_PROFILE)" --boot-mode "$(Q8B_BOOT_MODE)" $(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))
