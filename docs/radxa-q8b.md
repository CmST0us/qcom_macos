[Qcom macOS](../README.md) › [支持设备](../README.md#支持设备)

# Radxa Dragon Q8B

这块 10 × 7.5 厘米的骁龙主板可以从 UFS 模块或 J3 插槽的 NVMe SSD 独立启动 macOS。接上 HDMI 显示器和 USB 键鼠，即可在板上创建本地账户并登录 Finder。

[技术规格](#技术规格) · [支持状态](#支持状态) · [UFS 线刷](#独占-ufs) · [NVMe 安装](#j3-nvme-系统盘) · [构建输入](#构建输入) · [启动与救援](#启动与救援) · [存储测试](#存储测试)

<a href="./images/dragon-q8b.webp"><img src="./images/dragon-q8b.webp" width="100%" alt="Radxa Dragon Q8B 主板与显示 macOS 桌面的外接显示器，AI 生成示意图"></a>

<sub>主板与桌面为 AI 生成示意图 · <a href="https://docs.radxa.com/dragon/q8b">瑞莎官方规格与接口图</a></sub>

## 技术规格

| 项目 | 测试配置 |
| --- | --- |
| 主板 | [Radxa Dragon Q8B](./hardware-inventory.md)，16 GiB 内存 |
| 系统 | macOS 27.3（`26C5035r`），XNU `12377.121.6`，arm64e，16 KiB 页 |
| 处理器 | Qualcomm Snapdragon 8cx Gen 3（SC8280XP），4 × Cortex-X1C + 4 × Cortex-A78C |
| 图形与显示 | Adreno 690，HDMI 单屏 1920 × 1080，60 Hz |
| 系统盘 | 128 GB UFS 模块或 J3 插槽的 512 GB NVMe SSD，APFS 数据卷分别为 109.80 GB 和 493.93 GB |
| 网络 | 板载 TC9563 双网口，M.2 E Key 无线网卡实测 Intel AX210 和 MediaTek MT7925 |

## 支持状态

✅ 真机通过　🟡 部分通过　⚪ 待实测

以下结果来自不同版本和装机诊断镜像。当前单文件安装器的验证范围见[主机测试记录](./milestones.md#installer-内置主机工具)。

| 功能 | 实测范围 |
| --- | --- |
| ✅ [本地账户](./milestones.md#gpt-v3-真机首装与冷启动登录) | 设置助理创建首位管理员，冷启动后可用密码登录，文件内容、权限和属主保留。 |
| ✅ 系统盘 | [UFS 经 USB-C 线刷启动](./milestones.md#ufs-正式-usb-c-线刷)，[J3 NVMe 经有线网络更新后独立启动](./milestones.md#通用-esp-在-j3-nvme-上的真机回归)。 |
| ✅ [USB 键鼠](./desktop-graphics-session.md#usb-a-主机和实体键鼠) | 通过 USB-A 连接实体键鼠，完成登录和桌面操作。 |
| ✅ [桌面图形](./adreno-metal-display.md#图形管线) | WindowServer、Finder 和计算器使用原生 Metal。第三方应用直接访问 GPU 仍受限。 |
| ✅ [视频编解码](./iris-video-codec.md#真机验收) | Iris 已通过 H.264、HEVC 和 HEVC Main10 HDR10 的 4K60 编解码测试。 |
| ✅ [有线网络](./milestones.md#nvme-常驻系统登录前有线联网) | TC9563 端口 1 在登录前自动获取地址，协商速率为 1 Gb/s。 |
| 🟡 [Wi-Fi](./ethernet-wifi-bluetooth.md#nvme-装机版原生-wi-fi) | AX210 可在控制中心加入 WPA2 网络并自动重连。MT7925 已联网，菜单选网待复测。 |
| 🟡 [蓝牙](./milestones.md#ax210-在-ufs-常驻系统上的蓝牙接管与-ble-读写) | AX210 已通过 CoreBluetooth 低功耗蓝牙双向读写。键鼠配对、自动重连和耳机播放待验证。 |
| 🟡 [HDMI 音频](./milestones.md#safari-与-hdmi-同机播放) | NVMe 装机版已向显示链路发送 48 kHz 双声道音频，显示器端出声和音画同步待确认。 |
| ⚪ [显示与电源](./roadmap.html) | 4K 和 HDR 显示、多屏、热插拔、整机睡眠与唤醒待验证。 |

## 安装与更新

> **首装会重建所选盘的分区并清空数据。** 请先备份。更新内核、驱动或修复同版引导时，选择「更新」或「修复」保留个人文件。

准备 Python 3.9 或更高版本和适用于 `RadxaQ8B` 的 `QcomMacos-Installer.pyz`。在安装器所在目录运行 `python3 -I -B QcomMacos-Installer.pyz`。从源码准备安装器时，先看[构建输入](#构建输入)。[安装电脑要求](../README.md#准备) · [系统来源与缓存](../README.md#获取和复用系统)

### 选择存储介质

每次选一块系统盘。使用 UFS 模块选 `UFS`，使用靠近 microSD 卡槽的 J3 固态硬盘选 `NVMe`。向导会根据安装包和电脑平台列出可用通道。[磁盘与通道说明](./storage-installation.md)

### 独占 UFS

1. 给 Q8B 接上 HDMI 显示器和 USB 键鼠。准备好独立电源和一根 USB-C 数据线。[接口位置](https://docs.radxa.com/dragon/q8b/hardware-use/usb)
2. 在电脑上依次选择「安装 macOS」→「UFS」→「USB-C 线刷（9008 + Fastboot）」，从 Apple 在线获取系统或选用本地文件。
3. 等向导提示连接设备，再用数据线连接 Q8B 的刷机口。开机时在 UEFI 倒计时按 **F2**，选择「重启到 EDL/9008 模式」。电脑应只识别到一台 `05c6:9008` 设备。
4. 核对目标盘和操作，确认写入。电脑传输完成后继续给 Q8B 供电，等待 Recovery 创建 APFS 数据卷并自动重启。在 Apple 设置助理中创建自己的管理员账户。

### J3 NVMe 系统盘

拔掉 UFS 后，WD PC SN530 连续 10 次断电再开机都进入了登录窗口。首尾两轮用密码登录 Finder 并核对文件。[冷启动记录](./milestones.md#j3-nvme-独立启动)

实测的 SN530 经过 ASM1182 桥接，原厂 UEFI 能读盘，EDL 则返回 `50331650`。这套配置用**有线网络（UEFI TCP4）**安装。直连 J3 的 USB-C 线刷仍待实测。[硬件拓扑](./hardware-inventory.md#j3-nvme) · [识盘记录](./milestones.md#桥接-nvme-的-edl-探测)

1. 在向导中选「导出板端 EFI 工具」→「有线安装接收器」，或运行 `python3 -I -B QcomMacos-Installer.pyz export receiver`。把导出的 `QcomMacos-Installer.efi` 放到 UEFI 可读的 FAT 卷。
2. 给 Q8B 接网线，在 UEFI Shell 配置 IPv4，运行 `QcomMacos-Installer.efi nvme`，记下完整的 `--disk` 值。
3. 打开电脑上的向导，选「安装 macOS」→「NVMe」→「有线网络（UEFI TCP4）」。按提示填入板端地址和本次的 `--disk` 值，核对后确认。
4. 在 UEFI Shell 执行电脑打印的命令。看到 `Q8B listening 54572` 后，在电脑上按回车。板端显示 `Q8B result 0` 后从 SSD 启动，等待设置助理出现。[有线安装与更新](./recovery.md#有线安装与更新)

### 同版维护

更新、修复或重置时，在向导中选好操作和目标盘，再选「USB-C 直写（9008）」或「有线网络（UEFI TCP4）」。更新和修复只改 EFI，恢复出厂设置会在下次启动时清空账户和文件。[命令行预演](../README.md#更新修复与重置) · [维护盘与异常恢复](./recovery.md)

**EDL 重装能直接用盘里的系统吗？**

选「USB-C 直写（9008）」和「复用目标盘上已有的同版系统」。命令行参数是 `install --storage ufs --transport edl --source installed`（以 UFS 为例）。安装器会校验全部系统分片。**复用 System 仍会清空 Data**。要保留个人文件，请用 `update` 或 `repair`。

## 构建输入

按 [Qcom macOS 构建说明](../README.md#构建)准备工具。从仓库根目录执行构建命令时，使用 `../firmware/` 和 `../system/`，或把命令中的两个目录换成自己的路径。下表的文件名相对各自的输入目录。

| 参数 | 目录内的相对路径 |
| --- | --- |
| `--firmware-dir` | [GPU](./adreno-metal-display.md) 的 `q8b-adreno/a660_gmu.bin`、`q8b-adreno/a660_sqe.fw`、`q8b-adreno/qcdxkmsuc8280.mbn` |
| | [Wi-Fi](./ethernet-wifi-bluetooth.md) 的 `q8b-ax210/iwlwifi-ty-a0-gf-a0-72.ucode`、`q8b-ax210/iwlwifi-ty-a0-gf-a0.pnvm` |
| | [蓝牙](./ethernet-wifi-bluetooth.md#正式系统的蓝牙) 的 `q8b-ax210/ibt-0041-0041.sfi`、`q8b-ax210/ibt-0041-0041.ddc` |
| | [视频](./iris-video-codec.md) 的 `q8b-video/vpu20_p4_gen2_s6.mbn` |
| | [USB 救援](#qcommacos-usb-fastboot)的 `q8b-usb/usb.efi`、`q8b-usb/usb.dtb` 和 EDL 的 `q8b-261015/prog_firehose_ddr.elf` |
| `--system-dir` | `26C5035r` 的 OS、SystemOS 和 App 原盘 `141-22233-021.dmg`、`141-22145-021.dmg`、`141-22106-021.dmg` |

仅需 UEFI TCP4 时，在 `prepare` 命令中加 `--transport tcp` 可省去 DDR Firehose。首次准备需要联网。Recovery 的 RAM 工作卷可放在 `q8b-data-seed/data.dbr`，缺少时由 Mac 从原件生成，首次生成需要管理员权限。[准备脚本](../scripts/00-env/prepare_release.py)

## 启动与救援

### QcomMacos USB Fastboot

独占盘启动时按 **F** 进入 USB Fastboot。启动器加载 ESP 上的 Linux EFI stub、设备树和救援环境，USB 和 TCP4 共用 [Fastboot 解析器](../firmware/fastboot/fb_proto.c)。在电脑上运行 `fastboot -s Q8B-MACOS-01 oem status` 核对状态。

在保留 Ubuntu 的双系统开发板上，先将 `ADB_SERIAL` 设为目标板的序列号。已有匹配的 `usb.efi` 和 `usb.dtb` 时可跳过 `usb-inputs`。先预演，核对设备后再运行最后一条命令。

```sh
./unixnu fetch
make usb-inputs ADB_SERIAL="$ADB_SERIAL"
./unixnu build build-uefi usb-fastboot --backend docker
make usb-arm ADB_SERIAL="$ADB_SERIAL" FLASH_ARGS=--dry-run
make usb-arm ADB_SERIAL="$ADB_SERIAL"
```

`usb-arm` 会备份 ESP 并设置一次性启动项。关机后冷启动，在主机运行 `fastboot devices -l` 和 `make usb-smoke`。验证结束后用 `fastboot -s Q8B-MACOS-01 reboot` 重启。[USB Fastboot 实测](./milestones.md#usb-fastboot-真机验收2026-12-26)

### 从 USB 临时启动 XNU

先运行 `oem status`。双系统开发板应显示 `boot=BootNext-000A`，独占盘应显示 `boot=standalone`。确认后再执行 `boot`。

```sh
fastboot -s Q8B-MACOS-01 oem status
fastboot -s Q8B-MACOS-01 boot ./build/stage/smp/kernel.macho
```

选用与 ESP 上的设备树、TrustCache 和启动参数匹配的内核，大小上限为 256 MiB。USB 服务临时写入 ESP，重启后启动器校验并消费这次请求，保留常驻内核。按请求 ID 和 CRC32 对照 `USB_FB.LOG`、`XNU_PREBOOT.LOG` 和 XNU 新一轮早期日志。[内核交接](../firmware/loader/kernel_volume.c)

### 常驻系统的启动确认与救援

[XNU](../board/package/BootLog.c) 在系统服务、Data 挂载、桌面出帧等条件连续三次满足后写入 [QBH1 回执](../board/package/QcomMacosBootHealth.h)。下次开机时，[启动器](../firmware/loader/qcom_macos_start.c) 核对回执和启动代号，匹配后清零失败计数。连续三次缺少有效回执，第四次开机进入救援。

保留 `USB_BOOT.LOG` 和 `XNU_PREBOOT.LOG`，用 `oem status` 检查引导状态。对于缺失 `DarwinBoot.efi` 的独占盘，确认 `transport=usb`、`esp=ok` 和 `boot=standalone` 后，将 `DRIVER` 指向从同版 ESP 提取并核验过的 `EFI/UniXNU/Drivers/DarwinBoot.efi`。

```sh
fastboot -s Q8B-MACOS-01 flash darwinboot "$DRIVER"
fastboot -s Q8B-MACOS-01 oem clear-bootfail
fastboot -s Q8B-MACOS-01 reboot
```

默认 EFI 已经无法启动时，使用同版维护盘或原厂 EDL 入口修复引导。[救援实测](./milestones.md#独占盘真机冷启和-usb-救援)

## 存储测试

### 独占 UFS 的 GPT v3

下表以 128 GB UFS 为例，共 31,246,336 个 4 KiB 块。每块盘按实际容量计算 Data 末端和日志起点。可运行 `./unixnu layout --storage ufs --disk 4096:31246336` 复现。[容量算法](../scripts/lib/storage_geometry.py) · [安装模型](../specs/tla/StorageInstall.tla)

| 区域 | LBA 范围 | 说明 |
| --- | --- | --- |
| 前端 1 MiB | 0–255 | 保护 MBR 和主 GPT 占 0–5，早期启动日志占 16–255 |
| `efi` | 256–131327 | 512 MiB，FAT32，逻辑扇区 512 B，UEFI 自动启动和 USB 救援 |
| `macos-system` | 131328–4430079 | 4,297,728 块 SHNGROOT 和末端 4 MiB 隔离带 |
| `macos-data` | 4430080–31237887 | 原生 Apple APFS。全长 26,807,808 个块，容器首块 NXSB 位于 4430080 |
| `q8b-log` | 31237888–31246079 | 32 MiB，存放 SHLOG001 与 QBH1 |
| 尾端 1 MiB | 31246080–31246335 | 备 GPT 位于最后 5 块 |

### 独占盘装机取证

```sh
./unixnu build commissioning-esp --storage ufs --backend host
make QCOM_MACOS_BACKEND=host resident-console RADXA_Q8B_UART="$RADXA_Q8B_UART" CONSOLE_OUTPUT=build/commissioning/boot-1
```

在上电前启动[串口工具](../scripts/40-deploy/resident-uart-console.py)，收到健康回执后自动退出。交互诊断使用 `./build/commissioning/bench-esp.img`。重启时在 UEFI 倒计时按 F2 进入 EDL/9008。

采集时只连接目标板，每次使用单独目录。将 `EDL_NG_BIN` 指向 `edl-ng`，将 `QCOM_MACOS_EDL_LOADER` 指向匹配的 DDR 加载程序。先用 `./unixnu layout --storage ufs --disk SIZE:COUNT` 代入实测几何，将 `q8b-log` 的 `first_lba` 赋给 `QCOM_MACOS_LOG_FIRST`。

```sh
umask 077
capture=build/commissioning/readback-1
mkdir "$capture"
read_ufs() {
  "$EDL_NG_BIN" --loader "$QCOM_MACOS_EDL_LOADER" --memory UFS read-sector "$1" "$2" "$capture/$3" --lun 0
}
read_ufs 16 240 early.bin
read_ufs 256 131072 esp.img
read_ufs 4430080 1 store.bin
read_ufs "$QCOM_MACOS_LOG_FIRST" 8192 logwin.bin
make verify-resident-capture READBACK_CAPTURE="$capture" CAPTURE_EXPECT=resume
```

GPT v3 首装完成时已有可挂载的 APFS，首启和后续冷启均为 `CAPTURE_EXPECT=resume`。第二次冷启后用新目录重做四段回读，运行 `make verify-resident-capture READBACK_CAPTURE=build/commissioning/readback-2 PREVIOUS_CAPTURE=build/commissioning/readback-1 CAPTURE_EXPECT=resume`。[回放工具](../scripts/50-verify/verify-resident-capture.py) 核对 EFI 计数、预引导参数、QBH1 代号、NXSB 校验和、容量、容器 UUID 及首块事务号。更换整份 ESP 后首轮单独核验。实体键鼠、登录及实际文件改写分别取证。

### NVMe 持续读写回归

WD PC SN530 在 83 分 40 秒内完成 72 GiB 写入和逐字节回读。重启和断电再开机后，末轮文件都通过校验。测试中峰值约 80 °C，长时间写入时请留意 J3 散热。[温度和读写记录](./milestones.md#nvme-持续读写与温控)

用 `./unixnu build nvme-audio-esp --backend host` 构建装机镜像 `./build/commissioning/nvme-audio-esp.img`。用该镜像启动 Q8B 前，先在主机上记录串口。每轮指定新的采集目录。

```sh
python3.13 -IB scripts/40-deploy/resident-uart-console.py --port "$RADXA_Q8B_UART" --output out/reports/nvme-run
```

在板端用普通账户登录，进入启动卷的 `Library/PrivilegedHelperTools` 目录，运行 `caffeinate -di ./QcomMacosIO run 12288 30`。本例累计写入 12 GiB，目标速度 30 MiB/s，包含同步和回读时间。[读写工具](../board/runtime/qcom_macos_nvme_load.c)

记录 `PASS run` 给出的六位测试 ID，在注销前回到主机保存并核对本次日志。

```sh
cp out/reports/nvme-run/boot.log out/reports/nvme-run/desktop.log
python3.13 -IB scripts/50-verify/verify-nvme-load.py out/reports/nvme-run/desktop.log --mib 12288
```

核对同一次启动的桌面进程、SMART 和 Data 写入量，其中至少一个 180 秒窗口应写入 3 GiB。板端冷启动后再次进入工具目录，将 `test_id` 设为测试 ID，用 `./QcomMacosIO check "$test_id"` 复核完成标记和末轮文件，再用 `./QcomMacosIO clean "$test_id"` 清理本轮样本。
