.DEFAULT_GOAL := help

Q8B_TOP := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
Q8B_CONFIG ?= $(if $(wildcard $(Q8B_TOP)/.q8b-config),$(strip $(shell cat $(Q8B_TOP)/.q8b-config)),q8b_macos27_edl_standalone_defconfig)
Q8B_BACKEND ?= host
Q8B_DOCKER_IMAGE ?= qcom-macos-builder:sdk-lite
Q8B_DOCKER_FULL_IMAGE ?= qcom-macos-builder:full-xnu
Q8B_DL_DIR ?= $(Q8B_TOP)/dl
Q8B_OUT_DIR ?= $(Q8B_TOP)/out
FLASH_ARGS ?=

include $(Q8B_TOP)/mk/config.mk
include $(Q8B_TOP)/mk/docker.mk
include $(Q8B_TOP)/mk/00-env.mk
include $(Q8B_TOP)/mk/10-firmware.mk
include $(Q8B_TOP)/mk/20-kernel.mk
include $(Q8B_TOP)/mk/30-storage.mk
include $(Q8B_TOP)/mk/40-image.mk
include $(Q8B_TOP)/mk/50-flash.mk
include $(Q8B_TOP)/mk/60-verify.mk

.PHONY: help list-configs defconfig release clean-build

help:
	@echo "qcom_macos Buildroot-style 构建入口 (Q8B_CONFIG=$(Q8B_CONFIG), Q8B_BACKEND=$(Q8B_BACKEND))"
	@echo ""
	@echo "配置与环境:"
	@echo "  list-configs       列出 configs/*_defconfig"
	@echo "  defconfig          写入当前 Q8B_CONFIG 至 .q8b-config"
	@echo "  doctor             环境与依赖检查"
	@echo "  fetch              按 third_party/pins.json 拉取或核验上游仓"
	@echo "  docker-image       构建 sdk-lite Docker 构建镜像"
	@echo "  docker-image-full  构建 full-xnu Docker 构建镜像（含 Linux XNU 交叉工具链）"
	@echo "  docker-shell       进入 Docker 构建容器交互 Shell"
	@echo ""
	@echo "构建与打包:"
	@echo "  firmware           编译独立 UEFI 探针/启动器并同步 DarwinBoot.efi"
	@echo "  usb-inputs         ADB_SERIAL=... 从板上导入已锁定版本的内核和设备树"
	@echo "  usb-fastboot       在 ARM64 Linux Docker 中构建独立 USB Fastboot 救援环境"
	@echo "  usb-arm            ADB_SERIAL=... 备份双系统 ESP 并设置下次冷启动进入 USB Fastboot"
	@echo "  usb-smoke          真机 USB 枚举、查询及内存传输校验（可覆盖 USB_TEST_FILE）"
	@echo "  usb-boot-smoke     双系统真机启动带标记的 XNU 副本，回 Ubuntu 后核对日志（ADB_SERIAL=...）"
	@echo "  kernel             构建 XNU 内核与预链接镜像"
	@echo "  policies           提取 IPSW raw windows 并生成签名 VerifiedRoot 策略"
	@echo "  userdata           构建 userdata-root.img (SHNGROOT v2)"
	@echo "  stage              暂存载荷并校验 ADT <-> sidecar 一致性"
	@echo "  esp-image          构建独立 FAT32 bps=512 esp.img"
	@echo "  edl-bundle         生成完整 EDL + Fastboot 一键刷机包 (out/release/$(Q8B_TARGET_NAME)/)"
	@echo "  release            一键流水线: firmware -> stage -> esp-image -> edl-bundle"
	@echo ""
	@echo "验证与刷写:"
	@echo "  qemu-smoke         在 QEMU AAVMF 中直接启动验证独立 esp.img"
	@echo "  qemu-fastboot      在 QEMU AAVMF + TCP4 中测试客户端刷写与已暂存的 XNU 内存启动"
	@echo "  qemu-usb-boot      在 Docker 中验证 USB 临时内核交接及 DarwinBoot 内存读取"
	@echo "  verify-tla         执行 TLA+ 模型 TLC 检验与源码静态一致性检查"
	@echo "  verify-repo        执行语法、路径卫生、ISA 单测、UEFI 编译与 TLA+ 全量验证"
	@echo "  flash-edl          调用 edl-ng / qdl 刷写 release 包（支持 FLASH_ARGS=--yes）"
	@echo "  flash-fastboot     调用 fastboot 刷写 release 包（支持 FLASH_ARGS=--yes）"
	@echo "  flash-adb-dev      兼容双系统开发模式推送至设备 ESP"
	@echo "  clean-build        清理 build/ 与 out/release/（保留 dl/、backups/、third_party/）"

list-configs:
	@for f in $(Q8B_TOP)/configs/*_defconfig; do [ -f "$$f" ] && basename "$$f"; done

defconfig:
	@test -f "$(Q8B_TOP)/configs/$(Q8B_CONFIG)" || { echo "ERROR: configs/$(Q8B_CONFIG) not found" >&2; exit 1; }
	@printf '%s\n' "$(Q8B_CONFIG)" > "$(Q8B_TOP)/.q8b-config"
	@echo "[make] wrote .q8b-config -> $(Q8B_CONFIG)"

release: firmware stage esp-image edl-bundle
	@echo "[make] release bundle ready: $(Q8B_RELEASE_DIR)"

clean-build:
	@rm -rf "$(Q8B_TOP)/build" "$(Q8B_OUT_DIR)/release"
	@echo "[make] cleaned build/ and out/release/ (preserved dl/, backups/, third_party/)"
