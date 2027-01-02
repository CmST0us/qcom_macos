# One invocation owns the shared worktrees from the first prerequisite through
# final publication. Trial and hardware utilities keep their explicit recipes.
QCOM_MACOS_PYTHON ?= $(if $(shell command -v python3.13),python3.13,python3)
UNIXNU_CLI := python3 -B "$(QCOM_MACOS_TOP)/unixnu"
export QCOM_MACOS_CONFIG_EXPLICIT := $(if $(filter command%,$(origin QCOM_MACOS_CONFIG)),1,0)
export QCOM_MACOS_STORAGE_EXPLICIT := $(if $(filter command%,$(origin QCOM_MACOS_STORAGE)),1,0)
ENV_PYTHON := $(if $(filter docker,$(QCOM_MACOS_BACKEND)),python3,$(QCOM_MACOS_PYTHON))
BUILD_COMPONENTS := plan why defconfig clean-build firmware build-uefi build-darwinboot usb-fastboot \
    kernel base-kernel data-kernel adreno-kernel radio-kernel video-kernel commissioning-kernel \
    xnu-headers mount-runtime test-ramblock-store policies userdata apfs-data \
    lavapipe-driver turnip-driver adreno-metal-bundle cpu-metal-runtime adreno-runtime \
    radio-runtime video-runtime test-cpu-metal-render stage esp-image edl-bundle fastboot-bundle \
    release os-release verify-release os-package commissioning-esp rehearse-install rehearse-esp-upgrade \
    boot-image ufs-release ufs-esp ufs-commissioning-esp qemu-ufs verify-ufs-release verify-nvme-release \
    install update repair reset ufs-install ufs-update ufs-repair ufs-reset storage-installer qemu-storage-installer \
    nvme-release nvme-esp nvme-commissioning-esp nvme-audio-esp adsp-firmware nvme-installer qemu-nvme qemu-nvme-installer \
    nvme-probe nvme-install nvme-update nvme-repair nvme-reset nvme-capture ram-fastboot qemu-ram-fastboot cable-release \
    recovery recovery-kernel recovery-runtime recovery-writer recovery-minimal recovery-kit \
    recovery-media recovery-rescue recovery-lab recovery-reset slot-manager boot-slots boot-update \
    qemu-recovery qemu-reset qemu-slots qemu-slot-update \
    qemu-smoke qemu-fastboot qemu-usb-boot qemu-boot-health os-install os-update os-repair os-reset \
    flash-edl flash-fastboot flash-adb-dev usb-smoke usb-boot-smoke

BUILD_REQUEST := $(filter $(BUILD_COMPONENTS),$(MAKECMDGOALS))
ifneq ($(filter docker-image,$(MAKECMDGOALS)),)
ifeq ($(QCOM_MACOS_BACKEND),docker)
fetch doctor: docker-image
endif
endif
ifneq ($(filter fetch,$(MAKECMDGOALS)),)
doctor: fetch
endif
ifneq ($(BUILD_REQUEST),)
OTHER_GOALS := $(filter-out $(BUILD_COMPONENTS),$(MAKECMDGOALS))
ifneq ($(filter-out doctor fetch docker-image verify-repo verify-tla,$(OTHER_GOALS)),)
$(error Separate build and trial commands (DPU_MODE, VIDEO_CODEC, RADIO_TRIAL): $(OTHER_GOALS))
endif
ifneq ($(filter plan why clean-build defconfig,$(BUILD_REQUEST)),)
ifneq ($(OTHER_GOALS),)
$(error Inspection and configuration commands must run separately from $(OTHER_GOALS))
endif
endif
.PHONY: $(BUILD_REQUEST) build-request
$(BUILD_REQUEST): build-request
	@:
build-request: $(filter doctor fetch docker-image,$(OTHER_GOALS))
$(filter verify-repo verify-tla,$(OTHER_GOALS)): build-request

# GNU make 3.81 may print "-n" after "--no-print-directory". Never run the
# mutating recipe with a '+' prefix. The dry-run path only expands arguments.
BUILD_CLI := python3 -B "$(QCOM_MACOS_TOP)/scripts/00-env/build.py"
ifneq ($(findstring n,$(filter-out --%,$(MFLAGS))),)
build-request:
	+@$(BUILD_CLI) --commands $(BUILD_REQUEST)
else
build-request:
	@$(BUILD_CLI) $(BUILD_REQUEST)
endif
endif
