.PHONY: verify-tla verify-repo verify-dualboot-backup resident-console verify-resident-capture

verify-dualboot-backup:
	@test -n "$(DUALBOOT_BACKUP)" || { echo "请指定 DUALBOOT_BACKUP=原盘备份目录" >&2; exit 1; }
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/verify-dualboot-backup.py --backup "$(DUALBOOT_BACKUP)"

resident-console:
	@test -n "$(RADXA_Q8B_UART)" && test -n "$(CONSOLE_OUTPUT)" || { echo "请指定 RADXA_Q8B_UART 和 CONSOLE_OUTPUT" >&2; exit 1; }
	@"$(QCOM_MACOS_PYTHON)" -u -B ./scripts/40-deploy/resident-uart-console.py --port "$(RADXA_Q8B_UART)" --output "$(CONSOLE_OUTPUT)"

verify-resident-capture:
	@test -n "$(READBACK_CAPTURE)" || { echo "请指定 READBACK_CAPTURE=回读目录" >&2; exit 1; }
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/verify-resident-capture.py --capture "$(READBACK_CAPTURE)" \
		$(if $(PREVIOUS_CAPTURE),--previous "$(PREVIOUS_CAPTURE)",) $(if $(CAPTURE_EXPECT),--expect "$(CAPTURE_EXPECT)",)

# Each QEMU mode owns its disk, NVRAM and log directory. A parallel make
# can validate the same immutable trial against independent failure modes.
ONESHOT_QEMU_CASES := qemu-case-oneshot qemu-case-oneshot-bad-crc qemu-case-oneshot-truncated
.PHONY: qemu-oneshot boot-log-verify $(ONESHOT_QEMU_CASES) qemu-case-oneshot-bad-base
qemu-oneshot: $(ONESHOT_QEMU_CASES)
$(ONESHOT_QEMU_CASES) qemu-case-oneshot-bad-base:
	@$(call RUN_IN_ENV,bash ./scripts/40-deploy/qemu-smoke.sh --profile "$(DATA_BOOT_PROFILE)" \
		--boot-mode $(patsubst qemu-case-%,%,$@) --timeout $(if $(filter qemu-case-oneshot,$@),60,30))

boot-log-verify:
	@"$(QCOM_MACOS_PYTHON)" ./scripts/50-verify/verify-boot-logs.py $(if $(CAPTURE_TAG),--tag "$(CAPTURE_TAG)",)

verify-tla verify-repo:
	@$(UNIXNU_CLI) $@

.PHONY: display-verify desktop-verify
display-verify desktop-verify:
	@"$(QCOM_MACOS_PYTHON)" ./scripts/50-verify/verify-boot-logs.py --graphics $(if $(filter desktop-verify,$@),desktop,display) $(if $(CAPTURE_TAG),--tag "$(CAPTURE_TAG)",)

.PHONY: radio-verify lan-verify video-verify
video-verify:
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/verify-iris-video.py --tag "$(CAPTURE_TAG)"

LAN_PORT ?= 1
lan-verify:
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/verify-tc9563-lan.py --tag "$(CAPTURE_TAG)" --port "$(LAN_PORT)"

RADIO_GOAL ?= scan
radio-verify:
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/verify-mt7925-radio.py --tag "$(CAPTURE_TAG)" --goal "$(RADIO_GOAL)" \
		$(if $(filter 1,$(BLE_PEER)),--require-host,)

.PHONY: usb-input-verify
usb-input-verify:
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/verify-boot-logs.py --graphics usb $(if $(CAPTURE_TAG),--tag "$(CAPTURE_TAG)",)

.PHONY: qemu-delta
ifneq ($(filter qemu-delta,$(MAKECMDGOALS)),)
override DATA_BOOT_PROFILE := data-resume
endif
qemu-delta: qemu-oneshot qemu-case-oneshot-bad-base

.PHONY: data-volume-state signin-pair-verify ram-snapshot-verify capture-replay
capture-replay:
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/replay-boot-captures.py $(if $(filter json,$(REPLAY_FORMAT)),--json,)

data-volume-state:
	@RADXA_Q8B_ADB_SERIAL="$(ADB_SERIAL)" QCOM_MACOS_DATA_RAMDISK="$(QCOM_MACOS_DATA_RAMDISK)" "$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/inspect-data-volume.py --tag "$(CAPTURE_TAG)"

signin-pair-verify:
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/verify-two-boot-signin.py --first "$(SIGNIN_FIRST)" --second "$(SIGNIN_SECOND)" \
		$(if $(OBSERVED_SETUP),--observed-setup "$(OBSERVED_SETUP)",) \
		$(if $(OBSERVED_LOGIN),--observed-login "$(OBSERVED_LOGIN)",)

ram-snapshot-verify:
	@"$(QCOM_MACOS_PYTHON)" -B ./scripts/50-verify/verify-two-boot-signin.py --snapshot --first "$(SIGNIN_FIRST)" --second "$(SIGNIN_SECOND)" \
		$(if $(OBSERVED_FIRST),--observed-first "$(OBSERVED_FIRST)",) \
		$(if $(OBSERVED_SECOND),--observed-second "$(OBSERVED_SECOND)",)
