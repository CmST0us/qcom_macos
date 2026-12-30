.PHONY: docker-image docker-image-full docker-shell

ifneq ($(Q8B_OUT_DIR),$(Q8B_TOP)/out)
ifeq ($(Q8B_BACKEND),docker)
Q8B_OUTPUT_MOUNT := $(if $(filter /%,$(Q8B_OUT_DIR)),,$(CURDIR)/)$(Q8B_OUT_DIR)
endif
endif

ifeq ($(Q8B_BACKEND),docker)
define RUN_IN_ENV
docker run --rm \
	-v "$(Q8B_TOP):/workspace" \
	-v "$(Q8B_DL_DIR):/workspace/dl" \
	$(if $(Q8B_OUTPUT_MOUNT),-v "$(Q8B_OUTPUT_MOUNT):/workspace/out",) \
	-w /workspace \
	-e Q8B_BACKEND=host \
	-e Q8B_CONFIG="$(Q8B_CONFIG)" \
	-e Q8B_DL_DIR=/workspace/dl \
	-e Q8B_OUT_DIR=/workspace/out \
	-e TLA2TOOLS_JAR=/opt/tla/tla2tools.jar \
	"$(Q8B_DOCKER_IMAGE)" \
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
