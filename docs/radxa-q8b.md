[Qcom macOS](../README.md) › [支持设备](../README.md#支持设备)

# Radxa Dragon Q8B

Qcom macOS 在这款主板上的设备代号是 `RadxaQ8B`。可以把 macOS 安装到 UFS 闪存模块，也可以安装到 J3 插槽上的 NVMe 固态硬盘。两种盘都能独立启动。

[技术规格](#技术规格) · [支持状态](#支持状态) · [UFS 线刷](#独占-ufs) · [NVMe 安装](#j3-nvme-系统盘) · [构建输入](#构建输入) · [启动与救援](#启动与救援) · [存储测试](#存储测试)

<a href="./images/dragon-q8b.webp"><img src="./images/dragon-q8b.webp" width="100%" alt="Radxa Dragon Q8B 主板与显示 macOS 桌面的外接显示器"></a>

<sub><a href="https://docs.radxa.com/dragon/q8b">瑞莎官方规格与接口图</a></sub>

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

这些测试分别使用了正式系统和带诊断工具的测试系统。下表列出实际测过的功能。关于单文件安装器本身的测试，见[安装电脑上的验证记录](./milestones.md#installer-内置主机工具)。

| 功能 | 实测范围 |
| --- | --- |
| ✅ [本地账户](./milestones.md#gpt-v3-真机首装与冷启动登录) | 在设置助理中创建管理员账户。断电再开机后能用密码登录，文件内容、权限和所有者均保留。 |
| ✅ 系统盘 | [UFS 经 USB-C 线刷启动](./milestones.md#ufs-正式-usb-c-线刷)，[J3 NVMe 经有线网络更新后独立启动](./milestones.md#通用-esp-在-j3-nvme-上的真机回归)。 |
| ✅ [USB 键鼠](./desktop-graphics-session.md#usb-a-主机和实体键鼠) | 通过 USB-A 连接实体键鼠，完成登录和桌面操作。 |
| ✅ [桌面图形](./adreno-metal-display.md#图形管线) | 桌面窗口、Finder 和计算器可以使用 Metal 图形加速。第三方应用直接访问 GPU 仍受限。 |
| ✅ [视频编解码](./iris-video-codec.md#真机验收) | 骁龙的 Iris 视频处理器已通过 H.264、HEVC 和 HEVC Main10 HDR10 的 4K60 编解码测试。 |
| ✅ [有线网络](./milestones.md#nvme-常驻系统登录前有线联网) | TC9563 端口 1 在登录前自动获取 IP 地址，网口连接速率为 1 Gb/s。 |
| 🟡 [Wi-Fi](./ethernet-wifi-bluetooth.md#nvme-装机版原生-wi-fi) | AX210 可在控制中心加入 WPA2 网络并自动重连。MT7925 已联网，通过控制中心选网仍待复测。 |
| 🟡 [蓝牙](./milestones.md#ax210-在-ufs-常驻系统上的蓝牙接管与-ble-读写) | AX210 能通过低功耗蓝牙与测试设备互传数据。键鼠配对、自动重连和耳机播放待验证。 |
| 🟡 [HDMI 音频](./milestones.md#safari-与-hdmi-同机播放) | 从 NVMe 启动的测试系统已发送 48 kHz 双声道音频。显示器是否出声、音画是否同步仍待确认。 |
| ⚪ [双 USB-C](./desktop-graphics-session.md#双-usb-c-的连接与显示) | 已构建 J15 和 J8 的主机与设备角色、DP 1080p60 镜像和双声道音频。设备角色需要构建时指定 USB 标识。实物插拔、速率、PD 和音视频待验证。 |
| ⚪ [显示与电源](./roadmap.html) | 4K 和 HDR 输出、多屏、运行中插拔显示器、整机睡眠与唤醒待验证。 |

## 安装与更新

> **首次安装和整盘重装会清空所选磁盘。** 如果要保留已有账户和文件，请按[同版维护](#同版维护)更新内核与驱动，或修复启动分区。

准备一台[安装电脑](../README.md#准备)，安装 Python 3.9 或更高版本。把 `QcomMacos-Installer.pyz` 放到电脑上。如果只有源码，先备齐[构建输入](#构建输入)，再按[构建说明](../README.md#构建)生成安装器。

给 Q8B 接上 HDMI 显示器和 USB 键鼠。主板有三个 USB-C 接口，其中一个用来连接 20 V 电源适配器，另外两个支持刷机。连接安装电脑前，先看[瑞莎的 USB 接口图](https://docs.radxa.com/dragon/q8b/hardware-use/usb)。

在安装电脑的终端进入安装器所在目录，运行以下命令。核对向导首行的设备代号 `RadxaQ8B` 和系统构建号 `26C5035r`。

```sh
python3 -I -B QcomMacos-Installer.pyz
```

### 选择存储介质

| 系统装在哪里 | 向导中的目标盘 | 已有真机记录的安装方式 |
| --- | --- | --- |
| UFS 闪存模块 | `UFS` | [USB-C 线刷](#独占-ufs) |
| J3 插槽中的 NVMe 固态硬盘（靠近 microSD 卡槽） | `NVMe` | [通过网线安装](#j3-nvme-系统盘) |

每次安装只选一块盘。安装器会按目标盘的实际容量分区，把系统和启动文件以外的可用空间分配给个人数据。[分区布局与容量限制](./storage-installation.md)

### 独占 UFS

按这条路径安装后，整块 UFS 用作 macOS 系统盘。准备一根能传输数据的 USB-C 线。

1. **安装电脑**　依次选「安装 macOS」→「UFS」→「USB-C 线刷（9008 + Fastboot）」。选「从 Apple 在线获取所需组件」，或指定[本地系统文件](../README.md#获取和复用系统)。
2. **Q8B**　等向导提示连接设备，将数据线接到刷机口。开机时在固件（UEFI）倒计时按 **F2**，选「重启到 EDL/9008 模式」。这是高通设备通过 USB 接收刷写数据的紧急下载模式。[通过按键进入 EDL](https://docs.radxa.com/dragon/q8b/low-level-dev/edl-mode)
3. **安装电脑**　确认向导只识别到一台 9008 设备。核对目标盘为 `UFS` 后输入 `y`。安装器先写入启动文件，Q8B 随后会自动重启到 Fastboot 模式接收系统。传输期间保持数据线连接。
4. **Q8B**　电脑显示「传输完成」后保持供电。Q8B 会启动恢复环境（Recovery），创建存放账户和文件的 APFS 数据卷，再自动重启。看到 Apple 设置助理后创建本地管理员账户，登录后即可使用 Finder。

### J3 NVMe 系统盘

实测的 WD PC SN530 通过 ASM1182 扩展芯片连接到 Q8B。在这个配置下，EDL 读盘会报错 `50331650`，主板的 UEFI 固件可以读盘。因此下面用网线把系统传给在 UEFI 中运行的接收程序。直连 J3 的 USB-C 线刷仍待实测。[硬件连接](./hardware-inventory.md#j3-nvme) · [识盘测试](./milestones.md#桥接-nvme-的-edl-探测)

1. **安装电脑**　选「导出板端 EFI 工具」→「有线安装接收器」，按回车保存到当前目录。也可运行 `python3 -I -B QcomMacos-Installer.pyz export receiver`。将导出的 `QcomMacos-Installer.efi` 复制到 FAT 格式的 U 盘根目录。
2. **Q8B**　插入 U 盘，接上网线，进入固件的命令行界面（UEFI Shell）。运行 `connect -r` 连接设备，再运行 `ifconfig -l` 查看网口和 IPv4 地址。给接线的网口配置可由安装电脑访问的 IPv4 地址，接收程序使用 TCP 端口 `54572`。
3. **Q8B**　用 `map -r` 刷新盘符，切换到 U 盘所在的卷。比如 U 盘是 `FS0:`，就输入 `FS0:`，再用 `ls` 确认能看到接收程序。运行 `QcomMacos-Installer.efi nvme` 只读识盘。记下 `--disk` 后的完整值，包含扇区大小、扇区总数和磁盘指纹。
4. **安装电脑**　重新打开向导，选「安装 macOS」→「NVMe」→「有线网络（UEFI TCP4）」，再选系统来源。按提示填写 Q8B 的 IPv4 地址和本次探测得到的 `--disk` 值。询问电脑地址时通常可回车自动选择。核对目标和操作后输入 `y`。
5. **Q8B**　在刚才的 UEFI Shell 中执行电脑打印的完整命令。等到屏幕上出现 `Q8B listening 54572`，再回到安装电脑按回车开始传输。
6. **Q8B**　屏幕显示 `Q8B result 0` 表示传输和回读校验完成。从刚安装的固态硬盘启动，保持供电，等待系统创建数据卷并重启。在设置助理中创建账户。[有线安装与更新](./recovery.md#有线安装与更新)

拔掉 UFS 后，这块 SN530 连续 10 次断电再开机都进入了登录窗口。第 1 次和第 10 次还用密码登录了 Finder，并核对了个人文件。[冷启动记录](./milestones.md#j3-nvme-独立启动)

### 同版维护

「同版」指盘上的 macOS 与安装器指定的系统一致。本版构建号为 `26C5035r`。在安装电脑的向导中先选操作，再选已有系统所在的盘。

- **保留账户和文件**　选「更新内核与驱动」或「修复同版启动分区」。这两项都会覆盖存放启动文件的 EFI 分区。若你在里面另存过文件，请先备份。
- **清空账户和文件**　选「恢复出厂设置」。Q8B 下次启动时会重新格式化个人数据卷，保留 macOS 系统，随后回到设置助理。

使用 USB-C 数据线时选择「USB-C 直写（9008）」，按提示进入 EDL。使用网线时选择「有线网络（UEFI TCP4）」，运行对应目标盘的接收程序。通过网络重置时，在 UEFI Shell 执行电脑打印的 `reset` 命令。[命令行预演](../README.md#更新修复与重置) · [网络维护步骤](./recovery.md#有线安装与更新)

**整盘重装时能省去下载吗？** 可以。选择「安装 macOS」→目标盘→「USB-C 直写（9008）」→「复用目标盘上已有的同版系统」。安装器会校验盘上的系统文件。**即使复用了系统文件，重装仍会清空个人数据。** 以下命令在安装电脑上预演 UFS 重装。

```sh
python3 -I -B QcomMacos-Installer.pyz install --storage ufs --transport edl --source installed
```

## 构建输入

已经有安装器时，可以直接按[安装步骤](#安装与更新)操作。下文供从源码构建 Q8B 安装器的开发者使用。电脑上的构建、调试和测试命令均从仓库根目录运行。

[构建命令](../README.md#构建)用 `--firmware-dir` 指定设备固件目录，用 `--system-dir` 指定系统镜像目录。下表中的文件名相对于各自的目录。

| 参数 | 目录内的相对路径 |
| --- | --- |
| `--firmware-dir` | [GPU](./adreno-metal-display.md) 固件 `q8b-adreno/a660_gmu.bin`、`q8b-adreno/a660_sqe.fw`、`q8b-adreno/qcdxkmsuc8280.mbn` |
| | [Wi-Fi](./ethernet-wifi-bluetooth.md) 的 `q8b-ax210/iwlwifi-ty-a0-gf-a0-72.ucode`、`q8b-ax210/iwlwifi-ty-a0-gf-a0.pnvm` |
| | [蓝牙](./ethernet-wifi-bluetooth.md#正式系统的蓝牙) 的 `q8b-ax210/ibt-0041-0041.sfi`、`q8b-ax210/ibt-0041-0041.ddc` |
| | [视频](./iris-video-codec.md) 的 `q8b-video/vpu20_p4_gen2_s6.mbn` |
| | USB-C 与显示音频共用 `q8b-audio/qcadsp8280.mbn`。本地缺少时，[构建脚本](../scripts/20-kernel/adsp_firmware.py)从瑞莎固件仓库下载锁定的版本并核对摘要。 |
| | [USB 救援](#qcommacos-usb-fastboot)使用 `q8b-usb/usb.efi`、`q8b-usb/usb.dtb` ，EDL 刷写程序为 `q8b-261015/prog_firehose_ddr.elf` |
| `--system-dir` | `26C5035r` 的 OS、SystemOS 和 App 原始镜像分别为 `141-22233-021.dmg`、`141-22145-021.dmg`、`141-22106-021.dmg` |

**设备固件。** 有运行匹配版 Ubuntu 的 Q8B 时，可以用 Android 调试桥（ADB）从板上读取图形、视频和 USB 救援固件。先运行 `./unixnu fetch` 获取项目锁定的依赖。用 `adb devices` 找到 Q8B 的序列号，将 `ADB_SERIAL` 设为这个值，再运行以下命令。

```sh
make adreno-firmware ADB_SERIAL="$ADB_SERIAL"
make video-firmware ADB_SERIAL="$ADB_SERIAL"
make usb-inputs ADB_SERIAL="$ADB_SERIAL"
```

这些命令把文件存入 `./dl/`。`prepare` 会先校验缓存，再从固件目录补齐缺少的文件。另行准备表中 AX210 的四份固件。通过 USB-C 安装还需要表中的 `prog_firehose_ddr.elf`。如果只通过网线安装，可在 `prepare` 命令末尾加 `--transport tcp` 省去这份文件。USB 救援仍需要 `usb.efi` 和 `usb.dtb`。[准备脚本](../scripts/00-env/prepare_release.py)

**系统原件。** 源码构建需要三份独立的 DMG 文件。安装器的 `download` 命令生成的是供安装和制盘使用的单个 `.img` 文件。准备构建输入时，先运行 `./unixnu fetch`，再从 `./third_party/UniXNU/profiles/os/macos-27.3-26C5035r/profile.toml` 的 `ipsw.url` 取得 Apple 系统恢复包地址。

从该版本的 IPSW 中取出 OS、SystemOS 和 App。使用 `ipsw` 工具展开两份 `.dmg.aea`，把得到的两份 DMG 和 App 的 DMG 按上表文件名放在同一目录。`prepare` 会逐一校验文件内容。[系统镜像与文件名的对应关系](../scripts/lib/extract_raw_windows.py)

首次构建还会从系统原件生成恢复环境使用的内存盘，可能需要 Mac 管理员权限。已有匹配的内存盘时，可以将它放在固件目录下的 `q8b-data-seed/data.dbr`。

## 启动与救援

### QcomMacos USB Fastboot

Fastboot 是 Q8B 通过 USB 接收临时内核和修复启动文件的模式。下列命令需要在电脑上能直接运行 `fastboot`。对于整盘安装 macOS 的 Q8B，在开机倒计时按 **F** 进入救援模式。连接 USB 数据线后，在电脑上运行 `fastboot -s Q8B-MACOS-01 oem status`，确认显示 `transport=usb`。

<details>
<summary>保留 Ubuntu 的双系统开发板如何进入 Fastboot</summary>

将 `ADB_SERIAL` 设为 `adb devices` 列出的 Q8B 序列号。若已经准备好 USB 救援固件，可跳过 `make usb-inputs`。先运行到预演步骤，检查命令输出中的设备信息。

```sh
./unixnu fetch
make usb-inputs ADB_SERIAL="$ADB_SERIAL"
./unixnu build build-uefi usb-fastboot --backend docker
make usb-arm ADB_SERIAL="$ADB_SERIAL" FLASH_ARGS=--dry-run
```

确认目标后，执行 `make usb-arm ADB_SERIAL="$ADB_SERIAL"`。它会备份 EFI 启动分区并设置一次性启动项。关机后重新上电，运行 `fastboot devices -l` 核对 USB 连接，再用 `make usb-smoke` 测试文件传输。看到 `[usb] PASS` 后，运行 `fastboot -s Q8B-MACOS-01 reboot` 重启。[USB Fastboot 实测](./milestones.md#usb-fastboot-真机验收2026-12-26)

</details>

### 从 USB 临时启动 XNU

这项操作用于试运行一份新的 macOS 内核（XNU）。先按上一节检查状态。双系统开发板应显示 `boot=BootNext-000A`，整盘安装 macOS 的设备应显示 `boot=standalone`。

确认内核与启动分区中的设备树、可信程序清单（TrustCache）及启动参数相匹配，且文件大小在 256 MiB 以内。将命令中的路径换成待测内核的实际路径。

```sh
fastboot -s Q8B-MACOS-01 boot ./build/stage/smp/kernel.macho
```

Q8B 会把临时内核写到 EFI 启动分区（ESP），重启后校验并尝试启动一次。下次正常开机仍使用原来的内核。通过请求编号和 CRC32 校验值对照 `USB_FB.LOG`、`XNU_PREBOOT.LOG`，再检查本轮 XNU 启动日志，确认实际执行的是待测内核。[内核加载过程](../firmware/loader/kernel_volume.c)

### 常驻系统的启动确认与救援

从系统盘开机后，[XNU](../board/package/BootLog.c) 会检查系统服务是否就绪、个人数据卷是否挂载、桌面是否开始显示。连续三次通过检查后，内核把本轮启动成功的标记（[QBH1](../board/package/QcomMacosBootHealth.h)）写到磁盘。下次开机时，[启动器](../firmware/loader/qcom_macos_start.c) 会核对标记与启动编号，匹配后清零失败次数。连续三次缺少有效标记，第四次开机会进入救援模式。

下面的修复命令适用于 **macOS 独占系统盘、USB Fastboot 仍可用、仅缺失 `DarwinBoot.efi`** 的情况。

1. 保留 `USB_BOOT.LOG` 和 `XNU_PREBOOT.LOG`，运行 `fastboot -s Q8B-MACOS-01 oem status`，确认输出包含 `transport=usb`、`esp=ok` 和 `boot=standalone`。
2. 从同版启动分区镜像中提取 `EFI/UniXNU/Drivers/DarwinBoot.efi`，核对文件摘要，将变量 `DRIVER` 设为提取文件的路径。
3. 在电脑上逐条执行下列命令。确认写入成功后再清除失败计数，最后重启。

```sh
fastboot -s Q8B-MACOS-01 flash darwinboot "$DRIVER"
fastboot -s Q8B-MACOS-01 oem clear-bootfail
fastboot -s Q8B-MACOS-01 reboot
```

如果连启动器也无法加载，从同版[启动修复盘](./recovery.md#检查与修复)开机，或通过 EDL 修复启动分区。[救援实测](./milestones.md#独占盘真机冷启和-usb-救援)

## 存储测试

### 独占 UFS 的 GPT v3

GPT 是磁盘分区表，v3 是本项目的第三版分区布局。下表以实测的 128 GB UFS 为例，每个逻辑块为 4 KiB，共 31,246,336 块。LBA 是从 0 开始的逻辑块编号，范围包括两端。不同容量的盘会改变数据分区终点和日志起点。

在仓库根目录运行 `./unixnu layout --storage ufs --disk 4096:31246336` 可查看本例的分区和容量。`--disk` 的两个数字分别为每个扇区的字节数和扇区总数。[容量计算](../scripts/lib/storage_geometry.py) · [安装模型](../specs/tla/StorageInstall.tla)

| 区域 | LBA 范围 | 说明 |
| --- | --- | --- |
| 前端 1 MiB | 0–255 | 保护 MBR 和主 GPT 占 0–5，早期启动日志占 16–255 |
| `efi` | 256–131327 | 512 MiB，FAT32，逻辑扇区 512 B，UEFI 自动启动和 USB 救援 |
| `macos-system` | 131328–4430079 | 存放 macOS 系统镜像（SHNGROOT），末端预留 4 MiB 隔离带 |
| `macos-data` | 4430080–31237887 | 存放账户和文件的 APFS 数据卷，容器首块（NXSB）位于 4430080 |
| `q8b-log` | 31237888–31246079 | 32 MiB，存放启动日志（SHLOG001）和启动成功标记（QBH1） |
| 尾端 1 MiB | 31246080–31246335 | 备 GPT 位于最后 5 块 |

### 独占盘装机取证

这项测试需要读取两次 UFS 启动记录，用来确认启动器识别了上一次的成功标记，系统也沿用了原来的数据卷。

**记录串口日志。** 把 `RADXA_Q8B_UART` 设为安装电脑上 Q8B 的调试串口路径。使用正式系统时，在 Q8B 上电前运行以下命令，收到启动成功标记后[串口工具](../scripts/40-deploy/resident-uart-console.py)会自动退出。每轮使用新的输出目录。

```sh
make QCOM_MACOS_BACKEND=host resident-console RADXA_Q8B_UART="$RADXA_Q8B_UART" CONSOLE_OUTPUT=build/commissioning/boot-1
```

需要通过串口交互时，用 `./unixnu build commissioning-esp --storage ufs --backend host` 生成诊断镜像 `./build/commissioning/bench-esp.img`。

**回读 UFS。** 重启 Q8B，在 UEFI 倒计时按 F2 选择「重启到 EDL/9008 模式」。安装电脑只连接这一台目标板。将 `EDL_NG_BIN` 设为 `edl-ng` 的路径，`QCOM_MACOS_EDL_LOADER` 设为匹配的 `prog_firehose_ddr.elf` 的路径。按上一节用实盘扇区参数运行 `./unixnu layout`，把 `q8b-log` 分区的 `first_lba` 填入变量 `QCOM_MACOS_LOG_FIRST`。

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

**核对两次启动。** GPT v3 在首次进入 macOS 之前已创建数据卷，因此第一次和后续开机均使用 `CAPTURE_EXPECT=resume`。再次冷启动后，把 `capture` 改为 `build/commissioning/readback-2`，重复上面的回读步骤。然后运行以下命令比较两次结果。

```sh
make verify-resident-capture READBACK_CAPTURE=build/commissioning/readback-2 PREVIOUS_CAPTURE=build/commissioning/readback-1 CAPTURE_EXPECT=resume
```

[核验工具](../scripts/50-verify/verify-resident-capture.py) 输出 `[Resident] PASS` 和 `paired=1` 时，表示两次启动编号和成功标记可以对应，数据卷也通过了连续性检查。更换整份启动分区镜像后，重新采集第一轮。最后用实体键鼠登录，检查个人文件能否正常读写。

### NVMe 持续读写回归

测试用的 WD PC SN530 在 83 分 40 秒内写入并逐字节核对了 72 GiB 数据。重启和断电再开机后，最后一轮文件都通过校验。测试中峰值约 80 °C，长时间写入时请留意 J3 散热。[温度和读写记录](./milestones.md#nvme-持续读写与温控)

以下示例写入 **12 GiB**。先运行 `./unixnu build nvme-audio-esp --backend host`，生成包含[读写工具](../board/runtime/qcom_macos_nvme_load.c)的诊断镜像 `./build/commissioning/nvme-audio-esp.img`。

**安装电脑**　使用该镜像启动 Q8B 前，设置好调试串口路径 `RADXA_Q8B_UART`，运行以下命令记录串口。每轮使用新目录。

```sh
python3.13 -IB scripts/40-deploy/resident-uart-console.py --port "$RADXA_Q8B_UART" --output out/reports/nvme-run
```

**Q8B**　用普通账户登录，在启动卷的 `Library/PrivilegedHelperTools` 目录打开终端。第一项参数是累计写入量（MiB），第二项是目标速度（MiB/s），耗时包含同步和回读。

```sh
caffeinate -di ./QcomMacosIO run 12288 30
```

**安装电脑**　等 Q8B 输出 `PASS run`，记下 `id=` 后的六位测试编号。在 Q8B 注销前，另开一个电脑终端，保存并核对日志。

```sh
cp out/reports/nvme-run/boot.log out/reports/nvme-run/desktop.log
python3.13 -IB scripts/50-verify/verify-nvme-load.py out/reports/nvme-run/desktop.log --mib 12288
```

核验脚本检查桌面进程、固态硬盘的健康信息（SMART）和数据卷写入量。至少要有一段连续 180 秒的记录显示写入量增加了 3 GiB。

**Q8B**　关机后重新上电，进入同一工具目录。把 `test_id` 设为刚才的测试编号，运行 `./QcomMacosIO check "$test_id"` 核对完成标记和最后一轮样本。检查通过后，用 `./QcomMacosIO clean "$test_id"` 删除该轮测试文件。
