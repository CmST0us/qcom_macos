# qcom_macos

Radxa Dragon Q8B（Qualcomm `SC8280XP` / Snapdragon 8cx Gen 3）裸机 **macOS 27.3（`26C5035r`）** 的容器化构建与独立刷机包工程。用 [unixnu](./unixnu) 从源码构建、验证和打包。

**Q8B 独占安装使用 GPT v2 和 109.80 GB 的可写 APFS Data。** 设备从 UEFI 直接启动。首次安装统一采用跨平台空白 Data 首装（`--install --yes` 写入 `Q8BINIT2` 标记，无需 Mac 宿主制卷或预建账户），首次开机直接在板端 Apple 设置助理离线创建管理员、设定密码并生成 APFS 解锁记录与 Secure Token。见[启动与发布](#启动与发布)、[真机记录](./docs/milestones.md#板端原生设置助理首次建账secure-token-与改密2026-12-30上海时间)和[主力机路线图](./docs/roadmap.html)。

## 安装与更新

从同一份交付目录 `./out/install/q8b-macos27/` 取得下列文件。`Q8B-Install.zip` 在 macOS 或 Linux 上用 Python 3.9+ 直接运行，零 macOS APFS 宿主工具依赖。安装目标是包含 31,246,336 个 4096 字节块的 Q8B LUN 0。

| 目标板状态 | 需要下载 | 实测或验证范围 |
| --- | --- | --- |
| 空盘或系统镜像有差异 | ZIP 和 XZ，合计约 12.53 GB | [真机空盘首装](./docs/milestones.md#空盘首次安装)已核验全部 17 段解码、写入与回读；当前统一首装写入系统分区、空白 `Q8BINIT2` 表头、EFI 和主备 GPT，已有部分系统内容时只重写差异段 |
| 系统镜像相同，重新安装 | ZIP，约 107 MB | 复用板上全部 17 段，重置日志与空白 `Q8BINIT2` Data 表头、重写 EFI 和主备 GPT，写入约 537 MB |
| 同系统、同种子的常驻版更新 | ZIP，约 107 MB | 先核对现有分区、系统和用户卷，再写入 512 MiB EFI |

| 文件 | 用途 |
| --- | --- |
| `Q8B-Install.zip` | 小安装包（约 106.83 MB）。含 GPT、EFI 系统分区、内核、空白 Data 种子与 `Q8BINIT2` 首装头、USB 救援、EDL 工具、匹配的 DDR Firehose 和系统分段摘要。 |
| `macos-system-<SHA256>.simg.xz` | 空盘或系统内容有差异时与 ZIP 放在同一目录。只要 SHNGROOT 摘要一致，各版安装器可共用这一份。 |
| `SHA256SUMS` | 两个交付文件的摘要。 |

1. 将唯一目标板的下载口接到宿主。在 UEFI 倒计时按 F2，选择“重启到 EDL/9008 模式”。确认 USB 枚举为 `05c6:9008`。
2. 在交付目录先运行预演，核对通过后执行 `--install --yes` 写入空白 `Q8BINIT2` Data 分区、EFI 与主备 GPT。
3. 等待 `[UFS] PASS`，再将板卡断电并重新上电。首次开机在板端 Apple 设置助理离线创建管理员并设密进桌面，后续冷启动在 macOS 原生登录窗口输入密码。

```sh
python3 -I -B Q8B-Install.zip --install --dry-run
python3 -I -B Q8B-Install.zip --install --yes
```

**同一系统的后续升级**使用 `python3 -I -B Q8B-Install.zip --update --yes`。安装器校验主备 GPT、系统镜像、Data 种子与提交头，只写入 EFI 分区，最后逐字节比较 Data 头和整个位图。旧版 10 GiB 布局切换到新布局需首次安装。所有实际操作均要求明确模式和 `--yes`，预演优先。

安装器逐段读取板上的系统分区。每段最大 1 GiB，匹配的段原位复用。首次安装时，差异段从[压缩稀疏镜像](./scripts/lib/ufs_sparse.py)按 64 MiB 帧解码，每个写入范围都要求最终 ACK 和回读一致。安装器将所有读回段按顺序汇入同一个 SHA-256，确认整个系统镜像匹配后才继续。仅有小包且系统内容不匹配时，补齐对应的 XZ 文件。也可以通过 `--media` 指定已有文件。更新时系统不匹配则停止，改用匹配当前板的 ZIP。

板端原生首次建账与设密通过 `/defaults/no-effaceable-storage`、`AKSFileVaultServices` 13 槽位 PAC 服务表、`AppleKeyStore` FileVault / SIDP 接口、启动阶段 `prepare_template` 用户模板就地填充与 `unixnu-absentd` 离线激活替身闭环：连续三轮真机冷启动（`0f81ac9f` → `0f81aca0` → `0f81aca1`）已验证空白 Data 离线建账设密进 Finder 桌面、生成 APFS 加密解锁记录与 `;SecureToken;`、冷启动登录并在系统设置原生改密、再次冷启动拒绝旧密码并以新密码登录。构建与安装链路已彻底移除宿主端预建账与用户模板打包逻辑，仅保留板端建账单一路径。钥匙串与 FileVault 全盘加密进展另见[账户状态](./docs/roadmap.html)。

## 构建

在仓库根运行 `./unixnu --help`。入口使用 Python 3.9+ 标准库。完整构建在 Apple Silicon Mac 上执行，准备 Xcode 27 和 iPhoneOS SDK、Python 3.13、Python 3.12（NativeMetal）、LLVM、LLD、Ninja、rustup、dtc、mtools 和 Docker。首次准备需要联网，并通过 sudo 保留空白 APFS 模板中的文件属主。

从干净检出开始，提供下表中的十份原件。命令示例中 `../firmware` 和 `../system` 是两个原件目录，可替换为实际位置。

| 参数 | 目录内的相对路径 |
| --- | --- |
| `--firmware-dir` | [GPU](./docs/adreno-metal-display.md) 的 `q8b-adreno/a660_gmu.bin`、`q8b-adreno/a660_sqe.fw`、`q8b-adreno/qcdxkmsuc8280.mbn` |
| | [视频](./docs/iris-video-codec.md) 的 `q8b-video/vpu20_p4_gen2_s6.mbn` |
| | [USB 救援](#q8b-usb-fastboot)的 `q8b-usb/usb.efi`、`q8b-usb/usb.dtb` 和 EDL 的 `q8b-261015/prog_firehose_ddr.elf` |
| `--system-dir` | `26C5035r` 的 OS、SystemOS 和 App 原盘 `141-22233-021.dmg`、`141-22145-021.dmg`、`141-22106-021.dmg` |

```sh
./unixnu prepare --firmware-dir ../firmware --system-dir ../system
./unixnu docker build
./unixnu build --backend docker
./unixnu build verify-release --backend host
./unixnu os-install --dry-run
```

`prepare` 获取锁定的源码、IPSW 小组件和 edl-ng，核对 SHA-256，导入缺失的原件并编译 DarwinBoot。已有原件按缓存内容校验。缺失时从指定目录导入，摘要不符时停止并报告文件。可以先加 `--dry-run` 查看路径。缓存齐全后可以直接执行 `./unixnu prepare`。仅准备顶层源码可用 `./unixnu fetch`。

保管 [10 GiB 空白模板](./docs/persistent-data-boot.md#共用输入) `./dl/q8b-data-seed/data.dbr`、扩容种子 `./dl/q8b-install/data.dbr` 及其 `.json` 回执。`prepare` 会保留已有模板。重新制卷会改变种子身份，保留用户数据的 EFI 更新要求使用与板上匹配的种子。

`build` 默认构建 `os-release`，生成 `./out/install/q8b-macos27/` 下的 ZIP、XZ 和校验清单。该预设选定 Adreno、实体 USB、USB 救援、DPU 模式 3、VPU 和独立系统副本。macOS 宿主负责编译 XNU、签名图形组件、扩容 APFS 种子和制作系统镜像。选择 Docker 后，容器负责 UEFI 应用、救援环境、载荷、ESP、底层发布目录和安装介质。

`./unixnu os-install` 和 `./unixnu os-update` 默认运行交付目录里的 ZIP 做本地预演。确认目标设备后，`./unixnu os-install --yes` 执行首装并初始化 Data，首次开机在板端建账。`./unixnu os-update --yes` 对兼容系统执行 EFI 更新。可用 `--location` 指定物理端口，`--media` 指定系统介质。

### 选择组件与排查重建

| 需求 | 在仓库根运行 |
| --- | --- |
| 列出板级配置和构建目标 | `./unixnu target list`、`./unixnu components` |
| 保存选板结果，查看当前配置 | `./unixnu target select q8b_macos27_edl_adreno`、`./unixnu target show` |
| 用当前配置构建固件和 ESP | `./unixnu build firmware esp-image` |
| 临时选择配置查看开发包计划 | `./unixnu plan release --target q8b_macos27_edl_cpu_metal` |
| 查看正式版依赖、执行环境和文件 | `./unixnu plan --backend docker --json` |
| 查看固件为何重建 | `./unixnu why firmware --backend docker` |
| 展开命令并核对执行顺序 | `./unixnu build --backend docker --dry-run` |
| 写入单独的输出目录 | `./unixnu build --backend docker --out-dir out/qa` |
| 从已有正式包生成交付件 | `./unixnu build os-package --release-dir 发布目录 --install-dir 交付目录` |
| 验证源码与 TLA+ 模型 | `./unixnu verify-repo --backend host`、`./unixnu verify-tla` |

`target select` 将通过校验的名称写入 `./.q8b-config`，`--target` 仅覆盖当前调用。名称可省略 `_defconfig`。`build release` 使用选定配置，`build os-release` 使用正式预设。`--backend` 优先于 `Q8B_BACKEND`，两者都省略时使用 `host`。自定义目录按工具所在的仓库根解析，支持含空格的路径。

`plan` 和 `why` 默认查看 `os-release`，也接受多个组件。检查缓存时沿用构建时的后端和输出目录。`why` 会读取大镜像核对内容，遇到上游待构建时标记 `recheck after`。实际构建在上游完成后按产物摘要决定是否复用下游。修复报错后重跑原命令，`[reuse]` 表示已复核通过的组件。`./unixnu clean-build` 仅清除组件成功记录，可先加 `--dry-run` 查看范围。详见[构建与发布架构](./docs/architecture.md)。

Bash 或 Zsh 中可选 `source ./envsetup.sh`，在任意目录使用 `unixnu` 及 `q8b_*`。原有 `make Q8B_BACKEND=docker os-release`、`make why firmware BUILD_FORMAT=json` 等命令共享 Python 构建图和成功记录。`make help` 列出专项台架工具。

`./unixnu build userdata` 可单独运行 `os-release` 使用的 SHNGROOT v2 重建步骤。它复用已验证的镜像，缺少镜像时从 OS、SystemOS、App 及三份匹配的卷校验表生成。使用 `make policies` 可以单独重建校验表。整镜像与固定版本的 SHA-256 一致才进入打包。

`./unixnu build install-seed` 将原始模板扩展到精确的物理可用页数，并将非零页、逻辑长度、页号打包为 DBRDISK1。新目标文件与身份回执为 `./dl/q8b-install/data.dbr`、`data.dbr.json`。保留同一份输入供后续构建复用，避免更换已安装卷的基础身份。首次制卷在临时稀疏文件上完成，解包后再用 `fsck_apfs -n` 检查。系统挂载时直接按最终大小使用 UFS，上电后无需再调整 APFS 容量。

## 持久化 Data 与 launchd 真机启动

Q8B 已在 8 核模式挂载持久化 APFS Data，运行原版 `/sbin/launchd` 并启动 `notifyd`、`logd`、`opendirectoryd`、`securityd` 和 `WindowServer`。三轮完整续启观察分别持续 100、100、120 秒。见 [持久化 Data 构建、双系统试启动与验收](./docs/persistent-data-boot.md)和[真机记录](./docs/milestones.md)。

## 桌面图形会话与快照启动

日常排查先用 `make capture-replay` 回放上次原始采集。已完成台架准备的双系统开发板可用 `make Q8B_BACKEND=docker bench-preflight TRIAL_GOAL=setup` 并行核验差量包与板卡。已核实 C2 供电的台架用 [`bench-trial` 单轮回归](./docs/desktop-graphics-session.md#单轮回归与离线回放)完成打包、预检、引导、回收、验收和分段计时。

**Q8B 已在真机通过原生 macOS 桌面、Finder 交互以及连续两轮跨冷启动持久化手动密码登录验收。** 第 35 轮首次在独立 RAM 卷完成单轮原生密码登录与 Finder 交互；第 75–76 轮（`m3b-5aaca4db` → `m3b-9eaf741c`）进一步通过[独立 RAM Data 跨冷启动快照](./docs/desktop-graphics-session.md#独立-ram-data-跨冷启动快照)（`/dev/sda3` 3 段全零区 LZ4 压缩、全量回读校验与 FUA 提交，零改动既有 `SHNGDATA`）完成连续两轮冷启动手动密码登录、Finder 窗口状态自动恢复与有序关机，官方双轮验收 `make ram-snapshot-verify` 通过。板载 CPU 执行软件 Metal 合成，GOP 回读 1920×1080 画面，串口提供键鼠输入，`make trial-console UART_NET=1` 为 en0 提供 IPv4。

按 [独立 RAM 卷复现桌面](./docs/desktop-graphics-session.md#独立-ram-卷复现桌面)生成个人测试卷。独立刷机包默认使用空白初装种子。早期第 37、38 轮及第 60–66 轮曾定位空白卷设置助理首次写入 APFS 卷解锁记录时的 `ENXIO (6)`、OD 5103、PAM 9 平台安全存储缺口；现已在独占 GPT v2 上完整解决并通过三轮冷启动建账、设密、改密与 Secure Token 真机验收，详见 [真机记录](./docs/milestones.md#板端原生设置助理首次建账secure-token-与改密2026-12-30上海时间)。

`TRIAL_TRACE=login` 可同时观察设置助理、账户服务、登录窗口和 WindowServer。`TRIAL_TRACE=auth` 额外收集普通登录过程的数字事件摘要。原版激活服务仍有 OIC 校验失败记录。用 `make display-verify` 验收显示，用 `make desktop-verify` 核对 Finder 和 Dock 的持续运行情况。详见 [桌面图形会话构建、取证与诊断](./docs/desktop-graphics-session.md)与[逐轮实测结果](./docs/milestones.md)。

在一次性 RAM 试验或 `cpu-metal` 独立包中加 `USB_HOST=1` 启用 USB-A 主机。第 80 轮用实体无线键鼠登录预置管理员桌面，原生 HID 队列收到键盘与指针事件，串口键鼠报告为零。命令和验收方法见 [USB-A 主机和实体键鼠](./docs/desktop-graphics-session.md#usb-a-主机和实体键鼠)。

## Adreno 690 原生 Metal 与直扫显示

Q8B 已用 `NativeAdrenoMetal` 在真机上运行 WindowServer、Finder 和计算器。应用通过系统 Metal API 编译着色器，经 IOKit 提交到 Adreno 690。自测覆盖 Blit、MPS、现场编译的计算核及绘图管线。

**`GPU_MODE=4 DPU_MODE=3` 已在 Q8B 真机跑通 1920×1080 硬件 VBlank 和异步零拷贝翻页。** 第 132、133 轮用发布内核连续两次冷启动，运行全屏 Core Animation 测试。两轮预先固定的 24 秒内，每次刷新都对应新的 WindowServer 合成面和 INTF6 像素签名，均为 1,440/1,440，60.000 FPS。含起步的 26 秒动画均为 1,558/1,559，59.962 FPS。CPU 复制、GPU 中转和 GOP 回退均为零。同条件同步模式 `DPU_MODE=2` 约每秒锁存 20 个新面。详见[测试口径和复现命令](./docs/adreno-metal-display.md#1080p60-动画试验)及[逐轮实测](./docs/milestones.md#dpu-硬件-vblank-和异步翻页)。

构建入口为 `make adreno-firmware ADB_SERIAL="$ADB_SERIAL"`、`make adreno-kernel` 和 `make GPU_MODE=4 adreno-runtime`。双系统开发板选择独立 RAM 试验。专用安装目标选择 `q8b_macos27_edl_adreno_defconfig`。见 [Adreno Metal 构建、实机验证和适用范围](./docs/adreno-metal-display.md)。

## 有线以太网、Wi-Fi 与蓝牙

第 174 轮在同一次 macOS 启动中通过 TC9563 端口 1 的千兆全双工联网、MT7925 的 5 GHz WPA2 联网和 BLE 双向读写。有线与 Wi-Fi 分别绑定本口完成 DHCP、DNS、HTTP 200 及正文校验。两口 DMA 有序排空，Metal 和 60 Hz 直扫通过。

使用 `RADIO_TRIAL=1 GPU_MODE=4 DPU_MODE=3 USB_HOST=1` 启动一次性 RAM 试验。加 `LAN_PORT=1 WLAN_PROBE=1 BLE_PEER=1 WIFI_JOIN=prompt` 要求接线端口和无线联合通过。Wi-Fi 由宿主输入授权网络，系统管理进程可主动扫描。蓝牙由板端 USB HCI 助手连接宿主 CoreBluetooth 外设。系统蓝牙接管和 CoreWLAN 观测进展见 [有线与无线网络构建验收](./docs/ethernet-wifi-bluetooth.md)与[真机记录](./docs/milestones.md#有线与无线同机运行)。

## Iris 视频硬件编解码

Q8B 真机已通过 VideoToolbox 的 H.264、HEVC 8 位和 HEVC Main10 HDR10 4K60 硬件编解码。每种格式先编码 600 帧动态色条，再解码本次压缩样本并逐帧核对图像。应用和 Iris 固件分别计时，两个方向均超过 60 FPS。HDR10 还核对 P010 像素有效位、BT.2020、PQ 和两项静态元数据。

用 `video-firmware`、`video-kernel` 和 `video-runtime` 构建。`VIDEO_CODEC=1` 在原生 Metal 常驻包中启用驱动，在 RAM 试验中默认运行 1080p 短测。追加 `VIDEO_4K60=1` 运行 8 位双格式试验，追加 `VIDEO_4K60=1 VIDEO_HDR10=1` 运行 10 位 HEVC 试验。参见[构建、验证与实测范围](./docs/iris-video-codec.md)。

## Q8B USB Fastboot

`Q8BStart.efi` 从 ESP 加载 Linux EFI stub、板级 DTB 和包含静态 PID 1 的 initramfs。Linux DWC3 驱动接管 USB1，FunctionFS 通过 Bulk 端点收发 Fastboot。USB 和 UEFI TCP4 共享 [Fastboot 解析器](./firmware/fastboot/fb_proto.c)。USB 服务只挂载 ESP，Ubuntu 与 macOS 根分区都可以离线。

首次构建使用 ARM64 Linux 的 `sdk-lite` 容器。将 `ADB_SERIAL` 设为 `adb devices` 所列的 Q8B 序列号。已有 [固定版本](./scripts/10-firmware/usb-fastboot.py) 的 `./dl/q8b-usb/usb.efi` 与 `usb.dtb` 时可跳过导入。

```sh
./unixnu fetch
make usb-inputs ADB_SERIAL="$ADB_SERIAL"
./unixnu build build-uefi usb-fastboot --backend docker
make usb-arm ADB_SERIAL="$ADB_SERIAL" FLASH_ARGS=--dry-run
make usb-arm ADB_SERIAL="$ADB_SERIAL"
```

双系统的 `usb-arm` 检查设备、备份完整 ESP 到 `./backups/usb-fastboot/`、校验四个文件，在 ESP 写入 `USB_FASTBOOT.FLAG` 并设置 `BootNext=000A`。同步并正常关机后冷启动。启动器先删除标志并复查，再加载 USB 环境。默认 GRUB 负责下一次 Ubuntu 启动。

```sh
fastboot devices -l
fastboot -s Q8B-MACOS-01 getvar all
fastboot -s Q8B-MACOS-01 oem status
make usb-smoke
fastboot -s Q8B-MACOS-01 reboot
```

`usb-smoke` 默认将当前配置的 `kernel.macho` 传到 RAM，复核长度和 CRC32。可用 `USB_TEST_FILE=./build/usb-fastboot/usb.cpio.gz` 指定小文件。命令 `reboot bootloader` 重新枚举 USB 并清空下载，`reboot` 或空闲 180 秒后恢复正常启动。

USB 模式提供 [ESP 文件目标](./firmware/fastboot/fb_proto.c)，例如 `fastboot -s Q8B-MACOS-01 flash bootargs ./build/stage/smp/BOOT_ARGS.TXT`。同目录临时文件完整写入、同步后才改名，更新前需留出足以容纳一份新文件的空间。整盘 EDL 包及原有 `flash-fastboot.sh` 面向独立分区布局。**双系统下不要用整盘包覆盖现有分区。**

将 USB 环境纳入独立发布包可执行 `make Q8B_BACKEND=docker Q8B_USB_FASTBOOT=1 release`，输出目录带 `-usb` 后缀。默认使用工程内的相对软链引用 `userdata-root.img`，携带到别处时加 `Q8B_COPY_USERDATA=1`。独立布局启动时按 F、设置 `ENTER_FASTBOOT.FLAG` 或达到失败计数阈值，会优先尝试 USB，加载失败时回退到 TCP4。

### 从 USB 临时启动 XNU

进入 USB Fastboot 后，在主机运行下列命令。双系统的 `oem status` 应显示 `boot=BootNext-000A`，独立布局显示 `boot=standalone`。

```sh
fastboot -s Q8B-MACOS-01 oem status
fastboot -s Q8B-MACOS-01 boot ./build/stage/smp/kernel.macho
```

标准客户端自动封装 Android boot 镜像。[解析器](./firmware/fastboot/boot_image.c) 接受裸 ARM64 XNU 和 Android boot v0 至 v4 的单内核镜像。DarwinBoot 的内核上限为 256 MiB。设备使用 ESP 内已有的 `BOOT_ARGS.TXT`、ADT、TrustCache、VerifiedRoot 策略和可选的 `scratch-data.img`。请选用与这些文件匹配的内核。

USB 服务会临时写入 ESP 并冷重启一次。它将内核压成一个 LZ4 块，在 `EFI/Q8B` 写入 `FBBOOT.TMP`、同步并回读比对。需预留压缩长度加 20 字节头和 64 KiB 余量。双系统此时校验引导项并独占设置、回读 `BootNext=000A`。独立布局通过常驻 `AUTO_BOOT.FLAG` 返回启动器。发布为 `FBBOOT.LZ4` 后服务应答 `OKAY`。若此时主机断线，已发布的请求仍会执行。

Q8BStart 读取请求，删除并复查文件消失后验证解压长度、CRC32 和 Mach-O。DarwinBoot 通过[临时内存卷](./firmware/loader/kernel_volume.c)读取下载副本，常驻的 `kernel.macho` 保留。可按请求 ID 和 CRC32 对照 `USB_FB.LOG` 和 `XNU_PREBOOT.LOG`。XNU 是否执行以新一轮早期日志为准。独立布局下若临时内核校验失败或 DarwinBoot 在交权前返回，启动器会尝试常驻内核并沿用启动失败计数。

- `make Q8B_BACKEND=docker qemu-usb-boot` 使用已暂存的内核、配套文件和 DarwinBoot，检查双系统和独立布局的发布流程，在仅含临时内核的 QEMU 测试盘上验证交接，再用损坏的 CRC32 验证常驻内核回退。
- `make usb-boot-smoke ADB_SERIAL="$ADB_SERIAL"` 从已枚举的双系统 USB Fastboot 启动项目测试内核。它在副本里等长替换 Q8B 首条日志，等待该板自动回 Ubuntu，通过 ADB 只读采集 ESP 和 LBA 16 至 255，核对请求 ID、内核 CRC32、DarwinBoot 读取和 XNU 标记。适用于当前运行到 Data 卷挂载错误后自动重启的 SMP 版本，日志存放于 `./out/hardware-captures/usb-boot-<标记>/`。

UEFI TCP4 模式直接将内存中的下载交给 DarwinBoot。执行 `make qemu-fastboot` 时，若已暂存 `kernel.macho`、配套文件及 `DarwinBoot.efi`，会在原有的分区和文件测试后，通过 TCP 发送内核并检查交权记录。详见[真机和 QEMU 验收记录](./docs/milestones.md)。

## 启动与发布

[主力机路线图](./docs/roadmap.html) 的专盘常驻发布包使用含 USB 主机、USB 救援、DPU 模式 3 和 VPU 的独立包。下列命令在仓库根执行，用 [Adreno 690 原生图形输入](./docs/adreno-metal-display.md) 和 [视频固件](./docs/iris-video-codec.md) 生成候选版本。可用 `RESIDENT_RELEASE=发布包相对目录` 指定待核验的版本。

```sh
./unixnu build os-release qemu-smoke qemu-usb-boot qemu-fastboot --backend docker
./unixnu build rehearse-install --backend host
./unixnu build qemu-boot-health --backend docker
```

两项演练均先执行 `verify-release`，默认读取 `./out/release/q8b-macos27-edl-adreno-host-usb-dpu3-vpu/`。可单跑 `./unixnu build verify-release --backend host` 核对 18 项摘要、实际 ESP 内容、救援组件、SHNGROOT 六项清单与 VerifiedRoot 策略、双份 GPT、EDL 写入范围及脚本。12,256 MiB 常驻镜像必须带齐[固定内存窗口的压缩器预算](./scripts/lib/display_log_decoder.py)。旧镜像缺少这些参数会在 XNU 早期分配内核虚拟地址时触发 panic。记录本次构建的 ESP、内核与根镜像三个摘要。

| 入口 | 实际操作 | 验收依据 |
| --- | --- | --- |
| [rehearse-install](./scripts/50-verify/rehearse-ufs-install.py) | 新建等容量稀疏文件，执行 7 条固定 LBA program，在稀疏盘内保存 ESP，翻转默认加载器首字节的一位并恢复 | 主备 GPT、两处日志头、Data 初始头、ESP 和 SHNGROOT 回读通过。准备至少 18 GiB 临时空间。 |
| [qemu-boot-health](./scripts/50-verify/verify-qemu-boot-health.py) | 同一份虚拟盘运行 16 个独立 QEMU 进程，使用包内真实 EFI 和模拟 XNU 回执 | 三次无回执后第 4 次进救援，恢复 ESP 后消费 10 份匹配回执，最后一次拒绝残留回执。 |
| [rehearse-esp-upgrade](./scripts/50-verify/rehearse-ufs-install.py) | 用两个完整发布包在稀疏盘安装 A，中断一次 ESP 写入、恢复 A，再完成 A → B → A | 每次完整切换回读 GPT、ESP、SHNGROOT，逐步复核含合成标记的整个 Data 窗口。 |

用 `UPGRADE_BASELINE=旧版目录 ./unixnu build rehearse-esp-upgrade --backend host` 复现同布局的两版切换。将 `UPGRADE_BASELINE` 指向本机保留且通过当前核验的旧包 A，`RESIDENT_RELEASE` 指向候选包 B。此路径限定为 ESP 更新，两版的分区、根镜像、卷标识、种子和持久窗口必须一致。实际文件权限、用户设置和登录需要在专用盘逐版验收。

### 常驻系统的启动确认与救援

1. [Q8BStart](./firmware/loader/q8b_start.c) 从同盘 `q8b-log` 的 SHLOG001 日志窗口只读前 4096 字节。上次回执与 `BOOT_FAIL.CNT` 的代号和健康条件匹配时，先把有效失败次数清零，再检查阈值。新尝试写入计数、代号和 CRC，刷新并回读后才加载 DarwinBoot。预引导日志显示的 0 和盘上新尝试的 1 属于相邻两步。
2. [XNU 日志线程](./board/package/BootLog.c) 在既有 v5 头块偏移 256 写入 [QBH1 回执](./board/package/Q8BBootHealth.h)。桌面配置要求 PID 1 就绪、正确的持久 Data 已挂载、窗口服务与初装或登录进程稳定、已确认出帧。启用 USB 时还要求控制器正常。连续 3 个已同步采样满足条件后，在下一次头写入公布结果。实体键鼠操作和密码登录另外验收。
3. 连续三次没有有效回执，第 4 次开机进入 Fastboot。读写计数文件失败也进入救援。保留 `USB_BOOT.LOG` 和 `XNU_PREBOOT.LOG`。核对 `fastboot -s Q8B-MACOS-01 oem status`，在独立盘上修复故障并核验版本后执行 `fastboot -s Q8B-MACOS-01 oem clear-bootfail`，再执行 `fastboot -s Q8B-MACOS-01 reboot`。临时内核、空闲超时和单独重启均保留失败计数。

整盘安装会重分 LUN 0。安装前核对目标 UFS 的容量、块长和盘身份。独占部署从 UEFI 引导，无需 Ubuntu、ADB 或一次性 BootNext。双系统开发板继续用 [双系统图形试验入口](./docs/desktop-graphics-session.md)，该入口依赖原有 Ubuntu 分区。

本次实测的文件级救援适用于 `DarwinBoot.efi` 缺失且板载 USB Fastboot 已启动的情形。先确认 `oem status` 显示 `transport=usb`、`esp=ok` 和 `boot=standalone`，从匹配发布包的 ESP 提取 `EFI/UniXNU/Drivers/DarwinBoot.efi` 并核验摘要。执行 `fastboot -s Q8B-MACOS-01 flash darwinboot "$DRIVER"`，成功后按上文清除计数并重启。若默认 EFI 本身无法启动，走 UEFI 设置中的 EDL/9008 入口恢复已核验的同版 ESP。

### 独占盘装机取证

```sh
./unixnu build commissioning-esp --backend host
make Q8B_BACKEND=host resident-console Q8B_UART="$Q8B_UART" CONSOLE_OUTPUT=build/commissioning/boot-1
```

正式内核在整块 QBH1 同步成功后经串口单向发送一次回执。上电前启动 [串口工具](./scripts/40-deploy/resident-uart-console.py)，收到健康回执后自动退出。需要装机交互时，`commissioning-esp` 用已验证发布包生成独立的 `./build/commissioning/bench-esp.img`，复用正式 Data 种子、ADT、根卷策略、签名组件及救援文件。专用内核和 `q8b-commission=1` 同时生效时，串口按本轮代号接收 `small`、`frame`、`key tab`、`click 960 540` 和 `restart` 等命令。预览图在会话结束时清理。重启时等待 GPU 交接和实际 UEFI 倒计时，随后按 F2 进入设置，选择重启到 EDL/9008。只在完成 I/O 且已回到固件或下载环境后冷断电。

在仅连接目标板的宿主执行下列只读采集。每次使用单独目录，`Q8B_EDL_LOADER` 指向匹配的 DDR 加载程序。下列偏移限定为 31,246,336 个 4096 字节块的本机独占布局。

```sh
umask 077
capture=build/commissioning/readback-1
mkdir "$capture"
read_ufs() {
  "$EDL_NG_BIN" --loader "$Q8B_EDL_LOADER" --memory UFS read-sector "$1" "$2" "$capture/$3" --lun 0
}
read_ufs 16 240 early.bin
read_ufs 256 131072 esp.img
read_ufs 4430080 820 store.bin
read_ufs 31237888 8192 logwin.bin
make verify-resident-capture READBACK_CAPTURE="$capture" CAPTURE_EXPECT=resume
```

上述命令对应已初始化卷续启。空白 `Q8BINIT2` 首装后的首启为 `CAPTURE_EXPECT=fresh`。第二次冷启后用新目录重做四段回读，运行 `make verify-resident-capture READBACK_CAPTURE=build/commissioning/readback-2 PREVIOUS_CAPTURE=build/commissioning/readback-1 CAPTURE_EXPECT=resume`。[回放工具](./scripts/50-verify/verify-resident-capture.py) 核对 EFI 计数、预引导参数、QBH1 代号、Data 代次和已提交页。更换整份 ESP 会重建 EFI 计数，恢复后的首轮单独核验。实体键鼠、登录及实际文件改写分别取证。

## 目录与分层

| 路径 | 职责 | Git 跟踪 |
| --- | --- | --- |
| [unixnu](./unixnu) · [命令实现](./scripts/lib/build_cli.py) | Python 构建入口、配置选择、预览、构建与安装 | 是 |
| `./envsetup.sh` · `./Makefile` · `./mk/*.mk` | Shell 集成、Make 兼容入口与专项台架工具 | 是 |
| `./scripts/00-env/build.py` · `./scripts/lib/build_*.py` | Make 参数转换、构建计划、组件内容核验、宿主与 Docker 执行、失败恢复 | 是 |
| `./configs/*_defconfig` | 声明式目标配置（独立 EDL / 单核 / 持久 Data / CPU Metal / Adreno 原生图形 / 双系统开发） | 是 |
| `./docker/` | 多阶段 `Dockerfile`（`sdk-lite` / `full-xnu`）、`entrypoint.sh`、`docker-compose.yml` | 是 |
| `./board/` | `SC8280XP` SoC 描述、XNU 补丁、`ShengUfs` 移植、`q8b_ufs_log.c`、`q8b_isa_emu.c`、签名策略头 | 是 |
| `./firmware/` | AArch64 UEFI 探针、Q8BStart、Fastboot 和临时内核交接 | 是 |
| `./specs/tla/` | [18 份 TLA+ 规约](./specs/tla/README.md)，覆盖分区、UFS 权属、引导、Fastboot、临时启动、Data 续启、图形传输、内存试验、串口、DPU 直扫、异步翻页、无线与有线联网、VPU 编解码 | 是 |
| `./scripts/` | `mk_esp_image.py`、`mk_edl_bundle.py`、`stage_payload.py`、`verify_tla_conformance.py` 与 `q8b.sh` | 是 |
| `./docs/` | [硬件清单](./docs/hardware-inventory.md)、[架构说明](./docs/architecture.md)、[里程碑](./docs/milestones.md) | 是 |
| `./third_party/pins.json` | 锁定 `UniXNU`、`UniXNU-sheng` 和 LZ4 精确 commit | 是 |
| `./dl/` · `./build/` · `./out/` · `./backups/` | 外部输入缓存、构建中间产物、发布包与原始备份 | 忽略 |

## 容器边界说明

- **Docker 内完全自包含（`sdk-lite`）**：UEFI 探针/启动器编译、`DarwinBoot` 校验、ADT 生成、TrustCache 打包、`udif.py` 读取 DMG 生成 `userdata-root.img`、FAT32 `bps=512` `esp.img`、LUN 0 GPT + `rawprogram0.xml`/`patch0.xml`、QEMU AAVMF 启动烟雾测试、Java/TLC 模型检验、`edl-ng`。
- **Docker 内完全自包含（`full-xnu`）**：额外集成 `UniXNU/scripts/linux/setup-toolchain.py` 开源 Mach-O 交叉工具链（带 `__builtin_xnu_type_*` 的 clang、`ld64-956.6`、`mig`、`iig`、`lzfse`）用于从源码编译 XNU。
- **macOS 宿主机**负责准备 IPSW 磁盘镜像、保留属主的 APFS 制种、板级 XNU 内核编译和挂载程序签名。Q8B 的板级构建脚本使用 Xcode SDK、`xcrun` 和 Homebrew LLVM。已验证的 Docker 链路从这些输入生成 ADT、QFB2、UEFI 与发布包。
- **USB 刷写**：macOS 下 Docker Desktop/OrbStack 不直通 USB，因此 `flash-edl` / `flash-fastboot` 在宿主机直接调用 `edl-ng` / `qdl` / `fastboot`（Linux 宿主机也可在容器内透传 USB）。

## 独占 UFS 的 GPT v2

下表为 LUN 0 的 4096 字节块，起止均包含。分区依据见[容量算法](./scripts/lib/ufs_layout.py)、[内核 GPT 校验](./board/drivers/ShengUfs/RootLayout.h)与[完整性模型](./specs/tla/UfsPartitionSafety.tla)。

| 区域 | LBA 范围 | 说明 |
| --- | --- | --- |
| 前端 1 MiB | 0–255 | 保护 MBR 和主 GPT 占 0–5，早期启动日志占 16–255 |
| `efi` | 256–131327 | 512 MiB，FAT32，逻辑扇区 512 B，UEFI 自动启动和 USB 救援 |
| `macos-system` | 131328–4430079 | 4,297,728 块 SHNGROOT 和末端 4 MiB 隔离带 |
| `macos-data` | 4430080–31237887 | 1 块提交头、819 块位图、26,806,988 个 APFS 数据页。首个数据页在 4430900 |
| `q8b-log` | 31237888–31246079 | 32 MiB SHLOG001 与 QBH1。旧调试导出和快照区域已归 Data |
| 尾端 1 MiB | 31246080–31246335 | 备 GPT 位于最后 5 块 |

给定 Data 分区块数 `D`，逻辑页数取 `floor((D - 1) × 32768 / 32769)`，位图块数取 `ceil(页数 / 32768)`。本板的提交头、位图与页区恰好占满分区，再加一页即越界。APFS 容器为 109,801,422,848 B，文件可用空间还要扣除文件系统元数据和实际文件。Data 的磁盘格式为 SHNGDATA，驱动合并原始种子与持久页后向 macOS 提供 APFS 设备。

`./out/release/` 保留适合工程核验和 QEMU 的底层材料。GPT v2 固定目标容量，`patch0.xml` 为空。正式首装（`Q8B-Install.zip --install` 与 `rawprogram-install.xml`）统一将一次性 `Q8BINIT2` 请求写至 Data 表头，首次开机在板端创建空卷并由设置助理完成建账设密。常驻驱动只在收到完整 `Q8BINIT2` 请求时创建空卷；全零头、损坏头和空提交位图都会停止挂载，`--update` 会拒绝损坏的卷。

整盘首装走 EDL。板上 USB Fastboot 支持单个 EFI 文件救援。UEFI TCP4 的 `flash-fastboot.sh` 使用匹配版本的 512 MiB ESP 做分区救援，要求目标通过产品、GPT、LUN 0 与下载上限检查。常规更新使用上面的 ZIP 入口核对系统内容及 Data 身份。
