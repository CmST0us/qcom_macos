.PHONY: test-resident-policy test-adreno-resident-policy

test-resident-policy:
	@$(call RUN_IN_ENV,"$(ENV_PYTHON)" -B ./scripts/50-verify/test_resident_package_policy.py)

test-adreno-resident-policy:
	@$(call RUN_IN_ENV,"$(ENV_PYTHON)" -B ./scripts/50-verify/test_resident_package_policy.py -k adreno -k gpu)
