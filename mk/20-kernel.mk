.PHONY: test-isa kernel

test-isa:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/test-isa-emu.sh)

kernel:
	@$(call RUN_IN_ENV,bash ./scripts/20-kernel/build-kernel.sh)
