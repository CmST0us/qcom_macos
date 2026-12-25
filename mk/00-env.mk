.PHONY: doctor fetch

doctor:
	@$(call RUN_IN_ENV,bash ./scripts/00-env/doctor.sh)

fetch:
	@$(call RUN_IN_ENV,bash ./scripts/00-env/fetch-deps.sh)
