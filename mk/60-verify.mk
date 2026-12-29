.PHONY: qemu-smoke qemu-fastboot qemu-usb-boot usb-smoke usb-boot-smoke verify-tla verify-repo

# When building and verifying together, always check the newly built bundle.
.PHONY: os1-verify os1-rehearsal os2-qemu os3-rehearsal
ifneq ($(filter release edl-bundle,$(MAKECMDGOALS)),)
override OS1_RELEASE := $(Q8B_ENV_OUT_DIR)/release/$(Q8B_TARGET_NAME)
os1-verify os3-rehearsal: edl-bundle
os-package: os1-verify
else
OS1_RELEASE ?= $(if $(filter os-package,$(MAKECMDGOALS)),$(Q8B_OUT_DIR),$(Q8B_ENV_OUT_DIR))/release/q8b-macos27-edl-m5-host-usb-dpu3-vpu
endif
os1-verify:
	@$(call RUN_IN_ENV,"$(M3B_PYTHON)" -B ./scripts/50-verify/os1-release.py --release "$(OS1_RELEASE)")

os1-rehearsal: os1-verify
	@$(call RUN_IN_ENV,"$(M3B_PYTHON)" -B ./scripts/50-verify/os1-rehearsal.py --release "$(OS1_RELEASE)")

.PHONY: os1-rollback os2-bench os2-console os2-capture
os1-rollback:
	@test -n "$(OS1_BACKUP)" || { echo "请指定 OS1_BACKUP=原盘备份目录" >&2; exit 1; }
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/os1-rollback.py --backup "$(OS1_BACKUP)"

os2-bench: os2-bench-kernel
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/os2-bench.py --release "$(OS1_RELEASE)"

os2-console:
	@test -n "$(Q8B_UART)" && test -n "$(OS2_OUTPUT)" || { echo "请指定 Q8B_UART 和 OS2_OUTPUT" >&2; exit 1; }
	@"$(Q8B_PYTHON)" -u -B ./scripts/40-deploy/os2-console.py --port "$(Q8B_UART)" --output "$(OS2_OUTPUT)"

os2-capture:
	@test -n "$(OS2_CAPTURE)" || { echo "请指定 OS2_CAPTURE=回读目录" >&2; exit 1; }
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/os2-capture.py --capture "$(OS2_CAPTURE)" \
		$(if $(OS2_PREVIOUS),--previous "$(OS2_PREVIOUS)",) $(if $(OS2_EXPECT),--expect "$(OS2_EXPECT)",)

os2-qemu: os1-verify
	@$(call RUN_IN_ENV,"$(M3B_PYTHON)" -B ./scripts/50-verify/os2-qemu.py --release "$(OS1_RELEASE)")

os3-rehearsal:
	@test -n "$(OS1_BASELINE)" || { echo "请指定 OS1_BASELINE=回退包目录" >&2; exit 1; }
	@$(call RUN_IN_ENV,"$(M3B_PYTHON)" -B ./scripts/50-verify/os1-rehearsal.py \
		--release "$(OS1_RELEASE)" --baseline "$(OS1_BASELINE)")

# Each QEMU mode owns its disk, NVRAM and log directory. A parallel make
# can validate the same immutable trial against independent failure modes.
M3B_QEMU_CASES := qemu-case-m3b qemu-case-m3b-bad-crc qemu-case-m3b-truncated
.PHONY: qemu-m3b m3b-verify $(M3B_QEMU_CASES) qemu-case-m3b-bad-base
qemu-m3b: $(M3B_QEMU_CASES)
$(M3B_QEMU_CASES) qemu-case-m3b-bad-base:
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-smoke.sh --profile "$(M3B_PROFILE)" \
		--boot-mode $(patsubst qemu-case-%,%,$@) --timeout $(if $(filter qemu-case-m3b,$@),60,30))

m3b-verify:
	@"$(Q8B_PYTHON)" ./scripts/50-verify/m3b-logs.py $(if $(M3B_TAG),--tag "$(M3B_TAG)",)

USB_TEST_FILE ?= build/stage/$(Q8B_STAGE_NAME)/kernel.macho
usb-smoke:
	@python3 ./scripts/50-verify/usb-smoke.py "$(USB_TEST_FILE)"

usb-boot-smoke:
	@python3 ./scripts/50-verify/usb-smoke.py "$(USB_TEST_FILE)" --boot "$(ADB_SERIAL)"

Q8B_QEMU_GRAPHICS = $(Q8B_STANDALONE_DPU) $(Q8B_STANDALONE_VIDEO) $(if $(filter m5-init-1,$(Q8B_BOOT_PROFILE)-$(M4_USB)),--usb-host,)
qemu-smoke:
	@$(call RUN_IN_ENV,Q8B_PYTHON="$(IMAGE_PYTHON)" bash ./scripts/40-deploy/qemu-smoke.sh \
		--profile "$(Q8B_BOOT_PROFILE)" \
		$(Q8B_QEMU_GRAPHICS) \
		--esp-image "build/images/$(Q8B_TARGET_NAME)/esp.img" \
		--boot-mode "$(Q8B_BOOT_MODE)")

qemu-fastboot:
	@$(call RUN_IN_ENV,Q8B_PYTHON="$(IMAGE_PYTHON)" bash ./scripts/40-deploy/qemu-fastboot-smoke.sh "$(Q8B_STAGE_NAME)")

qemu-usb-boot: build-uefi
	@$(call RUN_IN_ENV,Q8B_PYTHON="$(IMAGE_PYTHON)" bash ./scripts/40-deploy/qemu-smoke.sh \
		--profile "$(Q8B_BOOT_PROFILE)" $(Q8B_QEMU_GRAPHICS) \
		--boot-mode usb-boot --timeout 60)
	@$(call RUN_IN_ENV,Q8B_PYTHON="$(IMAGE_PYTHON)" bash ./scripts/40-deploy/qemu-smoke.sh \
		--profile "$(Q8B_BOOT_PROFILE)" $(Q8B_QEMU_GRAPHICS) \
		--boot-mode usb-bad-crc --timeout 60)

verify-tla:
	@$(call RUN_IN_ENV,bash ./scripts/50-verify/verify-tla.sh)

verify-repo:
	@$(call RUN_IN_ENV,Q8B_PYTHON="$(M3B_PYTHON)" bash ./scripts/50-verify/verify-repo.sh)

.PHONY: m4-display-verify m4-verify
m4-display-verify m4-verify:
	@"$(Q8B_PYTHON)" ./scripts/50-verify/m3b-logs.py --graphics $(if $(filter m4-verify,$@),desktop,display) $(if $(M3B_TAG),--tag "$(M3B_TAG)",)

.PHONY: m6-verify m6-lan-verify m7-verify
m7-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/m7-video.py --tag "$(M3B_TAG)"

M6_PORT ?= 1
m6-lan-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/m6-lan.py --tag "$(M3B_TAG)" --port "$(M6_PORT)"

M6_GOAL ?= scan
m6-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/m6-radio.py --tag "$(M3B_TAG)" --goal "$(M6_GOAL)" \
		$(if $(filter 1,$(M6_PEER)),--require-host,)

.PHONY: m4-usb-verify
m4-usb-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/m3b-logs.py --graphics usb $(if $(M3B_TAG),--tag "$(M3B_TAG)",)

.PHONY: qemu-m4
qemu-m4: override M3B_PROFILE = m3b-resume
qemu-m4: qemu-m3b qemu-case-m3b-bad-base

.PHONY: m4-volume-state m4-signin-verify m4-snapshot-verify m4-replay
m4-replay:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/m4-replay.py $(if $(filter json,$(M4_FORMAT)),--json,)

m4-volume-state:
	@Q8B_ADB_SERIAL="$(ADB_SERIAL)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" "$(Q8B_PYTHON)" -B ./scripts/50-verify/m4-volume-state.py --tag "$(M3B_TAG)"

m4-signin-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/m4-signin.py --first "$(M4_FIRST)" --second "$(M4_SECOND)" \
		$(if $(M4_OBSERVED_SETUP),--observed-setup "$(M4_OBSERVED_SETUP)",) \
		$(if $(M4_OBSERVED_LOGIN),--observed-login "$(M4_OBSERVED_LOGIN)",)

m4-snapshot-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/m4-signin.py --snapshot --first "$(M4_FIRST)" --second "$(M4_SECOND)" \
		$(if $(M4_OBSERVED_FIRST),--observed-first "$(M4_OBSERVED_FIRST)",) \
		$(if $(M4_OBSERVED_SECOND),--observed-second "$(M4_OBSERVED_SECOND)",)
