.PHONY: docker-image docker-image-full docker-shell

ifneq ($(QCOM_MACOS_OUT_DIR),$(QCOM_MACOS_TOP)/out)
ifeq ($(QCOM_MACOS_BACKEND),docker)
QCOM_MACOS_OUTPUT_MOUNT := $(if $(filter /%,$(QCOM_MACOS_OUT_DIR)),,$(CURDIR)/)$(QCOM_MACOS_OUT_DIR)
endif
endif

ifeq ($(QCOM_MACOS_BACKEND),docker)
define RUN_IN_ENV
docker run --rm \
	-v "$(QCOM_MACOS_TOP):/workspace" \
	-v "$(QCOM_MACOS_DL_DIR):/workspace/dl" \
	$(if $(QCOM_MACOS_OUTPUT_MOUNT),-v "$(QCOM_MACOS_OUTPUT_MOUNT):/workspace/out",) \
	-w /workspace \
	-e QCOM_MACOS_BACKEND=host \
	-e QCOM_MACOS_CONFIG="$(QCOM_MACOS_CONFIG)" \
	-e QCOM_MACOS_DL_DIR=/workspace/dl \
	-e QCOM_MACOS_OUT_DIR=/workspace/out \
	-e TLA2TOOLS_JAR=/opt/tla/tla2tools.jar \
	"$(QCOM_MACOS_DOCKER_IMAGE)" \
	bash -lc '$(subst ','\'',$(1))'
endef
else
define RUN_IN_ENV
$(1)
endef
endif

docker-image:
	@$(UNIXNU_CLI) docker build

docker-image-full:
	@$(UNIXNU_CLI) docker build full-xnu

docker-shell:
	@$(UNIXNU_CLI) docker shell
