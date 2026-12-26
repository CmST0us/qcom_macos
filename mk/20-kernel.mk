.PHONY: test-isa kernel

.PHONY: m3b-kernel m3b-runtime test-m3b-store
m3b-runtime:
	@bash ./scripts/30-storage/build-m3b-runtime.sh

test-m3b-store:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/prepare-m3b-ramblock.sh)

m3b-kernel: m3b-runtime test-m3b-store
	@Q8B_DL_DIR="$(Q8B_DL_DIR)" Q8B_DATA_RAMDISK="$(Q8B_DATA_RAMDISK)" bash ./scripts/20-kernel/build-m3b.sh

test-isa:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/test-isa-emu.sh)

ifeq ($(Q8B_WANT_DATA_RAMDISK),1)
kernel: m3b-kernel
else
kernel:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/build-kernel.sh)
endif
