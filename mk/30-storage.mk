.PHONY: policies userdata make-data-seed stage

M3B_PROFILE ?= m3b-resume
M3B_SECONDS ?= 100
.PHONY: m3b-seed m3b-stage m3b-pack
m3b-seed:
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" bash ./scripts/30-storage/make-data-seed.sh

m3b-stage:
	@$(call RUN_IN_ENV,bash ./scripts/30-storage/stage-payload.sh --profile "$(M3B_PROFILE)" \
		--boot-mode oneshot --out-dir "build/m3b/$(M3B_PROFILE)" \
		$(if $(Q8B_DATA_RAMDISK),--data-ramdisk "$(Q8B_DATA_RAMDISK)",))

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
