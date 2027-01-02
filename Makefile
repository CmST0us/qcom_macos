.DEFAULT_GOAL := help

# Existing invocations may still supply Q8B_* on the make command line.
# The canonical variables also work when invoked through envsetup or CI.
legacy_board_keys := UART POWER_PORT ADB_SERIAL ADRENO_FIRMWARE VIDEO_FIRMWARE
legacy_keys := $(patsubst Q8B_%,%,$(filter Q8B_%,$(.VARIABLES)))
$(foreach key,$(legacy_keys),$(eval export $(if $(filter $(legacy_board_keys),$(key)),RADXA_Q8B_,QCOM_MACOS_)$(key) ?= $$(Q8B_$(key))))

# Includes and wildcard arguments need escaped spaces. Shell arguments use the original path.
QCOM_MACOS_TOP := $(if $(filter Makefile,$(lastword $(MAKEFILE_LIST))),$(CURDIR),$(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST))))))
space := $(empty) $(empty)
QCOM_MACOS_MAKE_TOP := $(subst $(space),\ ,$(QCOM_MACOS_TOP))
QCOM_MACOS_CONFIG ?= $(shell python3 -B "$(QCOM_MACOS_TOP)/scripts/lib/board_config.py" --selected)
QCOM_MACOS_BACKEND ?= host
QCOM_MACOS_DOCKER_IMAGE ?= qcom-macos-builder:sdk-lite
QCOM_MACOS_DOCKER_FULL_IMAGE ?= qcom-macos-builder:full-xnu
QCOM_MACOS_DL_DIR ?= $(QCOM_MACOS_TOP)/dl
QCOM_MACOS_OUT_DIR ?= $(QCOM_MACOS_TOP)/out
FLASH_ARGS ?=

include $(QCOM_MACOS_MAKE_TOP)/mk/build.mk
ifeq ($(BUILD_REQUEST),)
include $(QCOM_MACOS_MAKE_TOP)/mk/config.mk
endif
include $(QCOM_MACOS_MAKE_TOP)/mk/docker.mk
include $(QCOM_MACOS_MAKE_TOP)/mk/00-env.mk
include $(QCOM_MACOS_MAKE_TOP)/mk/10-firmware.mk
include $(QCOM_MACOS_MAKE_TOP)/mk/20-kernel.mk
include $(QCOM_MACOS_MAKE_TOP)/mk/30-storage.mk
include $(QCOM_MACOS_MAKE_TOP)/mk/40-image.mk
include $(QCOM_MACOS_MAKE_TOP)/mk/50-flash.mk
include $(QCOM_MACOS_MAKE_TOP)/mk/60-verify.mk

.PHONY: help list-configs

help:
	@echo "QcomMacos · ./unixnu --help  (QCOM_MACOS_CONFIG=$(QCOM_MACOS_CONFIG), QCOM_MACOS_BACKEND=$(QCOM_MACOS_BACKEND))"
	@echo "  ./unixnu target list  ·  ./unixnu plan  ·  ./unixnu build --backend docker"
	@echo "  Make 兼容目标与台架工具"
	@echo ""
	@echo "配置与环境:"
	@echo "  list-configs       列出 configs/*_defconfig"
	@echo "  defconfig          保存板型 QCOM_MACOS_CONFIG 和存储偏好 QCOM_MACOS_STORAGE=ufs|nvme"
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
	@echo "  layout             预览原生 LBA 和 APFS 容量，QCOM_MACOS_STORAGE=ufs|nvme QCOM_MACOS_DISK=SIZE:COUNT"
	@echo "  apfs-data          为归档 XML 包生成预制 APFS 卷"
	@echo "  plan [目标]         显示依赖、输入、产物和执行环境，默认 os-release"
	@echo "  why [目标]          核验内容并解释重建原因，BUILD_FORMAT=json 输出机器可读结果"
	@echo "  os-release         生成 QcomMacos Installer 和清单，系统由用户在线获取或指定"
	@echo "  ./unixnu installer 设备识别、安装、更新、修复、重置与制作 U 盘"
	@echo "  boot-image         构建按实际启动盘选择 UFS 或 J3 NVMe 的通用 ESP"
	@echo "  ufs-release        兼容的通用发行入口"
	@echo "  os-package         生成 QcomMacos-Installer.pyz，内置 Recovery、制盘工具和板端 EFI"
	@echo "  install / update / repair  首装、更新或修复，QCOM_MACOS_STORAGE 选盘，FLASH_ARGS 传通道和写入参数"
	@echo "  ufs-install        UFS LUN 0 首装，支持 EDL、USB 线刷和 TCP4"
	@echo "  nvme-release       兼容的通用发行入口"
	@echo "  storage-installer  构建可在 UEFI Shell 选盘的 QcomMacos-Installer.efi"
	@echo "  ram-fastboot       构建空盘安装用 RadxaQ8BRamFastboot.efi"
	@echo "  cable-release      生成带 EDL 线刷工具的安装器 .pyz 和清单"
	@echo "  qemu-ram-fastboot  在虚拟 NVMe 上验收 Fastboot 首装引导阶段"
	@echo "  qemu-storage-installer  在虚拟机验证双介质有线部署"
	@echo "  nvme-commissioning-esp  从正式 NVMe ESP 生成装机诊断镜像 build/commissioning/nvme-esp.img"
	@echo "  nvme-audio-esp      生成带 CoreAudio、DP2、ADSP 和有线网络的 NVMe 装机诊断镜像"
	@echo "  nvme-probe         通过 EDL 只读识别 J3 上的 NVMe"
	@echo "  nvme-install       选择 J3 NVMe，写入需 --yes"
	@echo "  nvme-update        核验同版系统并仅更新 NVMe EFI"
	@echo "  nvme-capture       只读核验 NVMe 的 GPT、Data、启动计数和健康回执"
	@echo "  qemu-nvme          验证虚拟 NVMe 引导及同盘健康回执"
	@echo "  os-install / os-update  与 install / update 共用存储选择"
	@echo "  data-seed          制作或复用 Recovery 与开发用 RAM 工作卷"
	@echo "  data-kernel        为双系统和 RAM 试验编译内核及挂载工具"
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
	@echo "  userdata           构建 macos-system 分区的原始镜像 userdata-root.img (SHNGROOT v2)"
	@echo "  stage              暂存载荷并校验 ADT <-> sidecar 一致性"
	@echo "  esp-image          构建独立 FAT32 bps=512 esp.img"
	@echo "  edl-bundle         构建归档 XML 刷机包"
	@echo "  release            正式板型一次发布双介质通用包，开发板型沿用原有配方"
	@echo "  verify-release     离线检查安装器 .pyz 和系统来源清单"
	@echo "  rehearse-install      在等容量稀疏文件演练整盘安装、引导损坏和 ESP 恢复"
	@echo "  verify-dualboot-backup       用 DUALBOOT_BACKUP 指定原盘备份目录，离线检查全盘恢复所需的内容"
	@echo "  commissioning-esp          单独构建本地装机诊断 ESP，启用串口预览、键鼠和有序重启"
	@echo "  resident-console        用 RADXA_Q8B_UART 和 CONSOLE_OUTPUT 指定装机串口及新建的采集目录"
	@echo "  verify-resident-capture        用 READBACK_CAPTURE 指定离线回读目录，可用 PREVIOUS_CAPTURE 核对上一轮"
	@echo "  qemu-boot-health           按存储偏好用真实加载器和模拟健康回执检验连续自启"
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
	@echo "  clean-build        清除组件成功记录，下一次按依赖图重新执行配方"

list-configs:
	@$(UNIXNU_CLI) target list
