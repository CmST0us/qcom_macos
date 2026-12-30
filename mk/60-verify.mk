.PHONY: qemu-smoke qemu-fastboot qemu-usb-boot usb-smoke usb-boot-smoke verify-tla verify-repo

# When building and verifying together, always check the newly built bundle.
.PHONY: verify-release rehearse-install qemu-boot-health rehearse-esp-upgrade
ifneq ($(filter release edl-bundle,$(MAKECMDGOALS)),)
override RESIDENT_RELEASE := $(Q8B_ENV_OUT_DIR)/release/$(Q8B_TARGET_NAME)
verify-release rehearse-esp-upgrade: edl-bundle
else
RESIDENT_RELEASE ?= $(Q8B_ENV_OUT_DIR)/release/q8b-macos27-edl-adreno-host-usb-dpu3-vpu
endif
verify-release:
	@$(call RUN_IN_ENV,"$(ENV_PYTHON)" -B ./scripts/50-verify/verify-resident-release.py --release "$(RESIDENT_RELEASE)")

rehearse-install: verify-release
	@$(call RUN_IN_ENV,"$(ENV_PYTHON)" -B ./scripts/50-verify/rehearse-ufs-install.py --release "$(RESIDENT_RELEASE)")

.PHONY: verify-dualboot-backup commissioning-esp resident-console verify-resident-capture
verify-dualboot-backup:
	@test -n "$(DUALBOOT_BACKUP)" || { echo "请指定 DUALBOOT_BACKUP=原盘备份目录" >&2; exit 1; }
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/verify-dualboot-backup.py --backup "$(DUALBOOT_BACKUP)"

commissioning-esp: commissioning-kernel
	@"$(Q8B_PYTHON)" -B ./scripts/30-storage/build-commissioning-esp.py --release "$(RESIDENT_RELEASE)"

resident-console:
	@test -n "$(Q8B_UART)" && test -n "$(CONSOLE_OUTPUT)" || { echo "请指定 Q8B_UART 和 CONSOLE_OUTPUT" >&2; exit 1; }
	@"$(Q8B_PYTHON)" -u -B ./scripts/40-deploy/resident-uart-console.py --port "$(Q8B_UART)" --output "$(CONSOLE_OUTPUT)"

verify-resident-capture:
	@test -n "$(READBACK_CAPTURE)" || { echo "请指定 READBACK_CAPTURE=回读目录" >&2; exit 1; }
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/verify-resident-capture.py --capture "$(READBACK_CAPTURE)" \
		$(if $(PREVIOUS_CAPTURE),--previous "$(PREVIOUS_CAPTURE)",) $(if $(CAPTURE_EXPECT),--expect "$(CAPTURE_EXPECT)",)

qemu-boot-health: verify-release
	@$(call RUN_IN_ENV,"$(ENV_PYTHON)" -B ./scripts/50-verify/verify-qemu-boot-health.py --release "$(RESIDENT_RELEASE)")

rehearse-esp-upgrade:
	@test -n "$(UPGRADE_BASELINE)" || { echo "请指定 UPGRADE_BASELINE=回退包目录" >&2; exit 1; }
	@$(call RUN_IN_ENV,"$(ENV_PYTHON)" -B ./scripts/50-verify/rehearse-ufs-install.py \
		--release "$(RESIDENT_RELEASE)" --baseline "$(UPGRADE_BASELINE)")

# Each QEMU mode owns its disk, NVRAM and log directory. A parallel make
# can validate the same immutable trial against independent failure modes.
ONESHOT_QEMU_CASES := qemu-case-oneshot qemu-case-oneshot-bad-crc qemu-case-oneshot-truncated
.PHONY: qemu-oneshot boot-log-verify $(ONESHOT_QEMU_CASES) qemu-case-oneshot-bad-base
qemu-oneshot: $(ONESHOT_QEMU_CASES)
$(ONESHOT_QEMU_CASES) qemu-case-oneshot-bad-base:
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-smoke.sh --profile "$(DATA_BOOT_PROFILE)" \
		--boot-mode $(patsubst qemu-case-%,%,$@) --timeout $(if $(filter qemu-case-oneshot,$@),60,30))

boot-log-verify:
	@"$(Q8B_PYTHON)" ./scripts/50-verify/verify-boot-logs.py $(if $(CAPTURE_TAG),--tag "$(CAPTURE_TAG)",)

USB_TEST_FILE ?= build/stage/$(Q8B_STAGE_NAME)/kernel.macho
usb-smoke:
	@python3 ./scripts/50-verify/usb-smoke.py "$(USB_TEST_FILE)"

usb-boot-smoke:
	@python3 ./scripts/50-verify/usb-smoke.py "$(USB_TEST_FILE)" --boot "$(ADB_SERIAL)"

Q8B_QEMU_GRAPHICS = $(Q8B_STANDALONE_DPU) $(Q8B_STANDALONE_VIDEO) $(if $(filter adreno-metal-1,$(Q8B_BOOT_PROFILE)-$(USB_HOST)),--usb-host,)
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
	@$(call RUN_IN_ENV,Q8B_PYTHON="$(ENV_PYTHON)" bash ./scripts/50-verify/verify-repo.sh)

.PHONY: display-verify desktop-verify
display-verify desktop-verify:
	@"$(Q8B_PYTHON)" ./scripts/50-verify/verify-boot-logs.py --graphics $(if $(filter desktop-verify,$@),desktop,display) $(if $(CAPTURE_TAG),--tag "$(CAPTURE_TAG)",)

.PHONY: radio-verify lan-verify video-verify
video-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/verify-iris-video.py --tag "$(CAPTURE_TAG)"

LAN_PORT ?= 1
lan-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/verify-tc9563-lan.py --tag "$(CAPTURE_TAG)" --port "$(LAN_PORT)"

RADIO_GOAL ?= scan
radio-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/verify-mt7925-radio.py --tag "$(CAPTURE_TAG)" --goal "$(RADIO_GOAL)" \
		$(if $(filter 1,$(BLE_PEER)),--require-host,)

.PHONY: usb-input-verify
usb-input-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/verify-boot-logs.py --graphics usb $(if $(CAPTURE_TAG),--tag "$(CAPTURE_TAG)",)

.PHONY: qemu-delta
qemu-delta: override DATA_BOOT_PROFILE = data-resume
qemu-delta: qemu-oneshot qemu-case-oneshot-bad-base

.PHONY: data-volume-state signin-pair-verify ram-snapshot-verify capture-replay
capture-replay:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/replay-boot-captures.py $(if $(filter json,$(REPLAY_FORMAT)),--json,)

data-volume-state:
	@Q8B_ADB_SERIAL="$(ADB_SERIAL)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" "$(Q8B_PYTHON)" -B ./scripts/50-verify/inspect-data-volume.py --tag "$(CAPTURE_TAG)"

signin-pair-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/verify-two-boot-signin.py --first "$(SIGNIN_FIRST)" --second "$(SIGNIN_SECOND)" \
		$(if $(OBSERVED_SETUP),--observed-setup "$(OBSERVED_SETUP)",) \
		$(if $(OBSERVED_LOGIN),--observed-login "$(OBSERVED_LOGIN)",)

ram-snapshot-verify:
	@"$(Q8B_PYTHON)" -B ./scripts/50-verify/verify-two-boot-signin.py --snapshot --first "$(SIGNIN_FIRST)" --second "$(SIGNIN_SECOND)" \
		$(if $(OBSERVED_FIRST),--observed-first "$(OBSERVED_FIRST)",) \
		$(if $(OBSERVED_SECOND),--observed-second "$(OBSERVED_SECOND)",)
