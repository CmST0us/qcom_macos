.DEFAULT_GOAL := help

# Includes and wildcard arguments need escaped spaces. Shell arguments use the original path.
Q8B_TOP := $(if $(filter Makefile,$(lastword $(MAKEFILE_LIST))),$(CURDIR),$(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST))))))
space := $(empty) $(empty)
Q8B_MAKE_TOP := $(subst $(space),\ ,$(Q8B_TOP))
Q8B_CONFIG ?= $(if $(wildcard $(Q8B_MAKE_TOP)/.q8b-config),$(strip $(shell cat "$(Q8B_TOP)/.q8b-config")),q8b_macos27_edl_standalone_defconfig)
Q8B_BACKEND ?= host
Q8B_DOCKER_IMAGE ?= qcom-macos-builder:sdk-lite
Q8B_DOCKER_FULL_IMAGE ?= qcom-macos-builder:full-xnu
Q8B_DL_DIR ?= $(Q8B_TOP)/dl
Q8B_OUT_DIR ?= $(Q8B_TOP)/out
FLASH_ARGS ?=

include $(Q8B_MAKE_TOP)/mk/config.mk
include $(Q8B_MAKE_TOP)/mk/docker.mk
include $(Q8B_MAKE_TOP)/mk/00-env.mk
include $(Q8B_MAKE_TOP)/mk/10-firmware.mk
include $(Q8B_MAKE_TOP)/mk/20-kernel.mk
include $(Q8B_MAKE_TOP)/mk/30-storage.mk
include $(Q8B_MAKE_TOP)/mk/40-image.mk
include $(Q8B_MAKE_TOP)/mk/50-flash.mk
include $(Q8B_MAKE_TOP)/mk/60-verify.mk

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
	@echo "  ufs-layout         显示量产 GPT、Data 容量和元数据位置"
	@echo "  install-seed       按独占盘实际容量扩展 APFS，复用同一份空白安装种子"
	@echo "  os-release         构建独占 UFS 常驻包和可复用的压缩安装介质"
	@echo "  os-package         从已核验的常驻包生成小安装包与 XZ 稀疏系统介质"
	@echo "  os-install         预演首装，FLASH_ARGS=--yes 写入系统与空白 Data（开机在板端建账）"
	@echo "  os-update          预演同版本更新，FLASH_ARGS=--yes 仅写入匹配的 EFI"
	@echo "  data-seed           在 macOS 生成或复用 10 GiB APFS Data 种子"
	@echo "  data-kernel         用种子绑定的 UUID 编译内核和挂载工具"
	@echo "  oneshot-pack           生成双系统 QFB2，DATA_BOOT_PROFILE=data-init 或 data-resume（默认）"
	@echo "  qemu-oneshot           验证 QFB2 正常交权、CRC 损坏和请求截断"
	@echo "  delta-baseline        从双系统板卡的已校验 ESP 备份提取差量参照内核"
	@echo "  lavapipe-driver        编译 arm64e LLVM 及 Q8B MCJIT 着色器内存管理器"
	@echo "  test-cpu-metal-render      对照宿主 GPU 校验 1080p 跨进程 CPU 合成"
	@echo "  cpu-metal-runtime         在 macOS 验证并组装 arm64e 软件 Metal 和挂载工具"
	@echo "  adreno-firmware        从 Q8B 导入并校验 A690 固件，需 ADB_SERIAL"
	@echo "  adreno-kernel          在独立目录构建含 A690 的 XNU 和配套 root-policies"
	@echo "  adreno-runtime         在 macOS 构建并签名 GPU_MODE=4 原生 Metal 或 GPU_MODE=3 Turnip 组件"
	@echo "  test-adreno-resident-policy 检查原生包和 GPU 试验的组件及启动参数，见 docs/adreno-metal-display.md"
	@echo "  lab-data-seed        在 macOS 上生成独立的测试账户卷，输出至 RAM_DATA_SEED"
	@echo "  trial-pack            生成 QFD3 图形试验包，setup 使用 RAM，signin 续启已有 UFS，详见 docs/desktop-graphics-session.md"
	@echo "  apfs-role-seed       从原始 DBR 生成带 APFS Data 角色的独立初装试验卷，指定 RAM_DATA_SEED"
	@echo "  apfs-container-seed  用 macOS 磁盘工具在独立镜像上初始化 APFS 容器，保留原始卷角色"
	@echo "  apfs-sibling-seed    在独立 RAM 初装镜像内保留一个空的锁定辅助卷"
	@echo "  apfs-group-seed      在独立 RAM 初装镜像内给 Data 配对一个空 System 卷"
	@echo "  capture-replay          离线回放上次试验或 REPLAY_TAGS 指定的多轮原始采集，可设 REPLAY_FORMAT=json"
	@echo "  bench-preflight       按 TRIAL_GOAL 打包，并行执行 QEMU 和板卡预检"
	@echo "  bench-trial           预检后启动串口、一次性冷启动、自动回收与验收，默认 display 短测"
	@echo "                     TRIAL_GOAL=display|setup|account|desktop|signin|full，空白 RAM 可选 SETUP_GUIDE=chooser|form"
	@echo "                     USB_HOST=1 启用实体键鼠，支持 cpu-metal 独立包和 display / desktop 串口 RAM 试验"
	@echo "                     GPU_MODE=1/2/3/4 验证 SMMU、命令环、Turnip 或原生 Metal，使用独立 RAM 试验"
	@echo "                     GPU_MODE=4 配 DPU_MODE=1 只读观察，2 同步直扫，3 硬件 VBlank 异步直扫"
	@echo "                     AQUA_MOTION=1 在预置 RAM 桌面运行 1080p 动画，模式 3 逐帧核对输出签名"
	@echo "  radio-kernel radio-runtime  构建 MT7925 Wi-Fi、USB 蓝牙和 TC9563 双口有线 RAM 试验组件"
	@echo "  video-firmware         校验 Q8B VPU 固件与 Iris Gen2 源文件"
	@echo "  video-kernel video-runtime  构建 SC8280XP VPU 和 VideoToolbox 硬件编解码试验组件"
	@echo "                     VIDEO_CODEC=1 启用 RAM 回环自测或 adreno-metal 常驻 VPU，见 docs/iris-video-codec.md"
	@echo "                     VIDEO_4K60=1 仅用于 VIDEO_CODEC=1 的 RAM 试验，默认 1080p"
	@echo "                     VIDEO_HDR10=1 在 VIDEO_CODEC=1 VIDEO_4K60=1 的 RAM 试验中选择 HEVC Main10 HDR10"
	@echo "  video-verify          以 CAPTURE_TAG 回放 VideoToolbox 硬件编解码及像素检查"
	@echo "  ble-host-peer            编译宿主 BLE 测试外设，详见 docs/ethernet-wifi-bluetooth.md"
	@echo "                     RADIO_TRIAL=1 GPU_MODE=4 USB_HOST=1 选择无线试验并独占网络接口"
	@echo "                     BLE_PEER=1 自动验证蓝牙往返，WIFI_JOIN=prompt 交互输入 WPA2 网络"
	@echo "  radio-verify          无线回放 RADIO_GOAL=scan|peer|online|full|manager|corewlan|system|system-online"
	@echo "  lan-verify      TC9563 有线联网回放 LAN_PORT=0|1（默认 1）"
	@echo "                     bench-trial 自动检查两口，显式 LAN_PORT 指定必过端口，LAN_PROBE=0 关闭有线"
	@echo "  gop-trial-pack        生成只启用 GOP 和 en0 的 QFB2 排障包"
	@echo "  qemu-delta            测试 QFD2 / QFD3 交权、坏基线、截断和损坏的 CRC"
	@echo "  data-diagnose        只读还原当前 Data，导出图形进程的调用栈和统一日志"
	@echo "  display-verify  校验 WindowServer 送帧和 GOP 像素，导出原始画面"
	@echo "  trial-console         预览 GOP 并发送键鼠报告，UART_NET=1 为 setup 或 signin 接入 IPv4"
	@echo "  data-volume-state    按 CAPTURE_TAG 只读回读当前 UFS 账户主目录与初装标记"
	@echo "  signin-pair-verify   核对连续两轮首次建账与冷启动密码登录，指定 SIGNIN_FIRST 和 SIGNIN_SECOND"
	@echo "  desktop-verify          核对画面和连续的 Finder、Dock 桌面会话快照"
	@echo "  usb-input-verify      回放 CAPTURE_TAG 的实体 USB 键鼠直接登录，要求串口键鼠报告为零"
	@echo "  dualboot-backup         备份双系统 ESP、GPT、根镜像头和首次覆盖的 Data 区"
	@echo "  dualboot-check          只读检查板上布局与文件，预演发布"
	@echo "  dualboot-arm            发布请求并设置 BootNext=000A，保留当前供电"
	@echo "  dualboot-run            在 macOS 台架发布请求，正常关机、冷启动、采集并验收"
	@echo "  dualboot-capture        Ubuntu 恢复后读取本轮日志，核对 GPT 和 ESP"
	@echo "  boot-log-verify         离线验收已采集的 PID 1 和 Data 记录，可指定 CAPTURE_TAG"
	@echo "  policies           提取 IPSW raw windows 并生成签名 VerifiedRoot 策略"
	@echo "  userdata           构建 userdata-root.img (SHNGROOT v2)"
	@echo "  stage              暂存载荷并校验 ADT <-> sidecar 一致性"
	@echo "  esp-image          构建独立 FAT32 bps=512 esp.img"
	@echo "  edl-bundle         生成完整 EDL + Fastboot 一键刷机包 (out/release/$(Q8B_TARGET_NAME)/)"
	@echo "  release            一键流水线: firmware -> stage -> esp-image -> edl-bundle"
	@echo "  verify-release         只读校验常驻发布包与恢复组件，可用 RESIDENT_RELEASE 指定目录"
	@echo "  rehearse-install      在等容量稀疏文件演练整盘安装、引导损坏和 ESP 恢复"
	@echo "  verify-dualboot-backup       用 DUALBOOT_BACKUP 指定原盘备份目录，离线检查全盘恢复所需的内容"
	@echo "  commissioning-esp          单独构建本地装机诊断 ESP，启用串口预览、键鼠和有序重启"
	@echo "  resident-console        用 Q8B_UART 和 CONSOLE_OUTPUT 指定装机串口及新建的采集目录"
	@echo "  verify-resident-capture        用 READBACK_CAPTURE 指定离线回读目录，可用 PREVIOUS_CAPTURE 核对上一轮"
	@echo "  qemu-boot-health           用真实加载器和模拟健康回执检验连续自启及救援"
	@echo "  rehearse-esp-upgrade      指定 UPGRADE_BASELINE，在虚拟盘验证 ESP 升级中断、回退与 Data 完整性"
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

ifneq ($(filter release,$(MAKECMDGOALS)),)
esp-image: firmware stage
edl-bundle: esp-image
endif

.PHONY: os-release
OS_RELEASE_FLAGS := Q8B_CONFIG=q8b_macos27_edl_adreno_defconfig USB_HOST=1 Q8B_USB_FASTBOOT=1 DPU_MODE=3 VIDEO_CODEC=1 Q8B_COPY_USERDATA=1
os-release:
	@$(MAKE) -C "$(Q8B_TOP)" -j1 Q8B_BACKEND=host $(OS_RELEASE_FLAGS) userdata video-kernel adreno-runtime
	@$(MAKE) -C "$(Q8B_TOP)" -j1 $(OS_RELEASE_FLAGS) release verify-release os-package

release: firmware stage esp-image edl-bundle
	@echo "[make] release bundle ready: $(Q8B_RELEASE_DIR)"

clean-build:
	@rm -rf "$(Q8B_TOP)/build" "$(Q8B_OUT_DIR)/release"
	@echo "[make] cleaned build/ and out/release/ (preserved dl/, backups/, third_party/)"
