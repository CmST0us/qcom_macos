# QcomMacos

Radxa Dragon Q8B（Qualcomm `SC8280XP` / Snapdragon 8cx Gen 3）裸机 **macOS 27.3（`26C5035r`）** 的容器化构建与独立安装器工程。用 [unixnu](./unixnu) 从源码构建、验证和打包。

**Q8B 独占安装使用 GPT v3，APFS 直接管理整个 Data 分区。** 通用离线盘按所选 UFS LUN 0 或 [J3 NVMe](#j3-nvme-系统盘) 的实际容量分配 Data，交给板端 APFS 快速格式化。原 UFS 的 Data 为 109.80 GB，SN530 的 Data 为 493.93 GB。首个管理员在板端 Apple 设置助理创建。详见[分区布局](#独占-ufs-的-gpt-v3)、[启动与发布](#启动与发布)和[主力机路线图](./docs/roadmap.html)。

## 安装与更新

在安装电脑上准备 Python 3.9 或更高版本。进入 `QcomMacos-Installer.pyz` 所在目录，直接运行 **QcomMacos Installer**，无需手工解压或检出源码。

```sh
python3 -I -B QcomMacos-Installer.pyz
```

在中文向导中选择操作、目标盘和安装方式。新板通过 USB-C 或 EDL 首装时，向导先在主机准备系统，完成后再提示将 Q8B 切到 9008 模式。使用命令行时，在上面的命令后追加子命令。

| 目标 | Installer 子命令 | 除安装器外还需要 |
| --- | --- | --- |
| 查看 9008 下载口与候选 U 盘 | `devices` | — |
| 提前准备系统（可选） | `download` | 默认从 Apple 获取，也可指定来源 |
| 空盘首装、整盘重装 | `install --storage ufs --transport cable` | 同版缓存、在线源或本地系统 |
| 更新内核、驱动或修复引导 | `update`、`repair` 加 `--storage ufs` 或 `--storage nvme` | 盘内同版系统 |
| 恢复出厂设置 | `reset --storage ufs` 或 `reset --storage nvme` | 盘内同版单槽系统 |
| 制作完整安装盘 | `usb install --interactive` | 同版缓存、在线源或本地系统 |
| 制作修复盘或联网盘 | `usb repair --interactive`、`usb network --interactive` | — |
| 导出 UEFI 接收器、单槽重置程序或维护菜单 | `export receiver`、`export reset`、`export recovery` | — |

**数据影响**　`install` 会重建所选盘的分区。`reset` 会写入同版 EFI，并在目标盘下一次启动时快速格式化 Data，清除账户和个人文件。`update` 和 `repair` 只更新 EFI，保留 Data。命令行下这四项操作默认预演，不联网、不写盘。显式加 `--yes` 才执行写入。向导会在写入前显示目标和操作。

**安装器内置 `ipsw`、`fastboot` 和 `edl-ng`。** Apple Silicon Mac 和 Linux（arm64、x86_64）主机可通过 USB-C 连接板端下载口。Windows 的 arm64、x86_64 主机也可用内置 `ipsw` 准备系统，选择制作 U 盘或通过 UEFI TCP4 安装。已有 U 盘时参见[制作和启动维护盘](./docs/recovery.md#制作和启动维护盘)。

### 获取和复用系统

首装和制作完整盘时，安装器优先复用同版缓存。要提前准备系统，运行 `download`。默认地址来自锁定的 UniXNU profile，安装器通过 HTTP Range 从 Apple `26C5035r` IPSW 读取 OS、SystemOS、App 三个成员，合计约 13.92 GB。

```sh
python3 -I -B QcomMacos-Installer.pyz download
```

| 系统来源 | 提前准备 | `install`、`usb install --image-only` 或 `usb install --interactive` 的参数 |
| --- | --- | --- |
| Apple 默认恢复包 | `download` 或 `download --source apple` | `--source apple` |
| 同版 Apple 官方 IPSW 的 HTTPS 地址 | `download --source URL` | `--source URL` |
| 本地 IPSW、含三份已展开 DMG 的目录或同版原始 IMG（如 `userdata-root.img`） | `download --source PATH` | `--media LOCAL` |

**完全离线时，选已展开的 [三份 DMG](#构建) 所在目录或已组装的原始 `.img`。** 本版 IPSW 的两份 `.dmg.aea` 由内置 `ipsw` 展开，处理本地 IPSW 时也可能联网。随包的 Mac 版 `ipsw` 标注最低系统为 macOS 27.2。

`download --source PATH_OR_URL` 可加 `--output DIR` 指定本次保存目录。用环境变量 `QCOM_MACOS_CACHE_DIR` 设置默认缓存目录。未设置时按平台选择。

| 平台 | 默认缓存目录 |
| --- | --- |
| macOS | `~/Library/Caches/QcomMacos` |
| Linux | `$XDG_CACHE_HOME/QcomMacos`，未设置 `XDG_CACHE_HOME` 时用 `~/.cache/QcomMacos` |
| Windows | `%LOCALAPPDATA%/QcomMacos` |

`download` 只需处理一次，校验通过后生成 `macos-system-<完整SHA256>.img`。另存到其他目录的镜像可通过 `--media` 指定。生成完整 U 盘镜像还需约 18.34 GB 可用空间。同版更新、重置、修复、导出 EFI 工具以及制作修复盘或联网盘都无需重新下载系统。

**安装后清理缓存**。使用本机缓存首装时，主机传输成功后会显示本次系统镜像的完整路径和大小（本版约 17.60 GB）。按回车保留，方便下次直接复用。输入 `y` 只删除这一份缓存。`--yes` 仅确认设备写入。非交互运行时自动保留缓存。手动指定的原始 IMG、IPSW 和 DMG 均由用户管理。

### 发布目录与系统内容

在源码目录运行 `./unixnu build release` 或 `./unixnu build os-package`，默认只发布以下三个文件。运行 `./unixnu installer` 可从源码目录打开同一个向导。

```text
./out/install/
├── QcomMacos-Installer.pyz   主机应用，内置主机工具、启动和恢复组件、系统分片索引及制盘程序
├── release.json              发布清单
└── SHA256SUMS                安装器和发布清单的摘要
```

`./unixnu prepare` 会按[固定版本和摘要](./scripts/lib/installer_tool_sources.py)缓存主机工具原件。直接构建 `release` 时，`installer-tools` 自动补齐缺失原件。完整发行物包含 `.pyz`、发布清单和校验和，合计上限为 500 MB。系统镜像由安装电脑单独获取。

构建机仍需[同版原件](#构建)来制作内核、启动与恢复环境和系统分片索引。构建时用 `--system-url URL` 指定默认下载地址，运行时可用 `QCOM_MACOS_SYSTEM_URL` 覆盖。两者只接受匹配本版的 Apple 官方 IPSW HTTPS 地址。

`userdata-root.img` 是 `macos-system` 分区的原始 SHNGROOT v2 镜像，由 OS、SystemOS、App 三份镜像及各自的卷校验表组成。**个人 Data 独立存放。** 首装时，板端 Recovery 在所选盘的 `macos-data` 分区创建 APFS，设置助理随后创建首个账户。

### 选择存储介质

| 入口 | 作用 |
| --- | --- |
| `./unixnu target select radxa-q8b-macos --storage nvme` | 保存板型与单盘偏好 |
| `./unixnu target select --storage ufs` | 单独修改偏好 |
| `./unixnu layout --storage ufs --disk 4096:31246336` | 以原 UFS 为例显示原生 LBA 和 Data 字节数 |
| `./unixnu layout --storage nvme --disk 512:1000215216` | 以 SN530 为例显示 GPT |
| `./unixnu build boot-image` | 仅生成通用 ESP |
| `./unixnu build os-package` | 发布独立安装器、发布清单和校验和文件 |
| `./unixnu build verify-release` | 核对发布清单、安装器内置组件和系统索引 |

`--storage` 临时覆盖保存的偏好。新检出默认选择 UFS。每次写入选择一块盘，`ufs` 为 UFS LUN 0，`nvme` 为靠近 microSD 的 J3。安装程序默认预演，添加 `--yes` 执行写入。**`install` 会重建所选盘的分区并清空账户及文件。保留个人数据时使用 `update` 或 `repair`。**

### 独占 UFS

1. 新板首装先在主机准备系统。向导可在线获取或导入本地系统，命令行可先运行 `download`。通过 EDL 复用目标盘同版系统时，选择 `--source installed`，无需下载。
2. 系统就绪后，按向导提示连接下载口，在 Q8B 的 UEFI 倒计时按 F2，选择“重启到 EDL/9008 模式”。主机自动选择唯一的 `05c6:9008`，可用 `--location` 指定 USB 物理口。使用命令行时，在安装器所在目录执行下表对应命令。
3. 线刷首装经 Firehose 写入启动文件和分区表，再由常驻 USB Fastboot 接收 System。保持供电，等待板端 Recovery 快速制卷和自动收尾。进入 Apple 设置助理后用实体键鼠建账。

| 操作 | 安装主机命令 |
| --- | --- |
| USB-C 首装 | `python3 -I -B QcomMacos-Installer.pyz install --storage ufs --transport cable --yes` |
| 通过 EDL 首装 | `python3 -I -B QcomMacos-Installer.pyz install --storage ufs --transport edl --yes` |
| EDL 首装，复用目标盘同版系统 | `python3 -I -B QcomMacos-Installer.pyz install --storage ufs --transport edl --source installed --yes` |
| 更新启动组件 | `python3 -I -B QcomMacos-Installer.pyz update --storage ufs --transport edl --yes` |
| 同版 EFI 修复 | `python3 -I -B QcomMacos-Installer.pyz repair --storage ufs --transport edl --yes` |

EDL 首装选择 `--source installed` 时，目标盘上 System 的 2,099 个分片必须全部匹配。**复用 System 仍会重建分区并清空 Data。** 更新与修复核对双 GPT、完整 System 和原生 APFS 容器首块，只写 EFI。支持的命令和已验证的硬件范围见[安装通道](./docs/storage-installation.md)和[历史线刷记录](./docs/milestones.md#ufs-正式-usb-c-线刷)。

**GPT v3 已在 Q8B 上完成清空 Data 后的首次安装。** 装机诊断版通过板端设置助理离线建账、首次设密和冷启动密码登录。两轮均确认 Secure Token 已启用，测试文件的内容、权限与属主跨冷启动一致。见 [GPT v3 真机首装与冷启动登录](./docs/milestones.md#gpt-v3-真机首装与冷启动登录)。GPT v2 的[系统设置改密历史实测](./docs/milestones.md#板端原生设置助理首次建账secure-token-与改密2026-12-30上海时间)单独记录。

### J3 NVMe 系统盘

**Q8B 已在拔除 UFS 后从 WD PC SN530 512 GB 独立启动 macOS。** 在靠近 microSD 的 J3 M.2 M Key 插槽使用 PCIe NVMe。原厂 SPI UEFI 从 SSD 的 EFI 分区启动。QcomMacosStart 根据启动路径取得命名空间，XNU 在同一盘读取系统、挂载 Data 并写入启动回执。实测 APFS 管理 493.93 GB。装机版连续 10 次断电上电均进入登录窗口，第 1 次和第 10 次手动密码登录 Finder 并校验文件。经有线网络更新到正式版后，冷启动健康回执通过。参见[板上实测拓扑](./docs/hardware-inventory.md#j3-nvme)和[真机记录](./docs/milestones.md#j3-nvme-独立启动)。

J3 的 `install`、`update`、`repair` 和 `reset` 与 UFS 使用同一份 `QcomMacos-Installer.pyz`，选择 `--storage nvme`。桥接 SN530 曾在 EDL 下报告 `50331650`，使用 UEFI TCP4 可经原厂固件访问。直连 SSD 的 USB-C 路径仍待实测。安装前可用 `./unixnu nvme-probe` 查询 Firehose 能否打开命名空间。

### UEFI TCP4 有线安装

1. 用 `python3 -I -B QcomMacos-Installer.pyz export receiver` 导出接收器，放到 UEFI 可读的 FAT 卷。从 UEFI Shell 运行 `QcomMacos-Installer.efi ufs` 或 `QcomMacos-Installer.efi nvme`。也可从外部 Recovery 启动后选目标盘。核对屏幕给出的盘类型、扇区大小和数量，记录整段 `--disk`。在 UEFI 配置有线 IPv4，主机需可访问板端 TCP 54572。
2. 将板端地址和本次探测输出分别赋给 `QCOM_MACOS_IP` 与 `QCOM_MACOS_DISK`。在主机执行下列示例中的一条，按目标替换 `--storage`。有源地址转换时加 `--peer-ip` 指定板端看到的主机地址。
3. 主机打印板端命令。使用 Shell 时执行该命令，使用 Recovery 菜单时选择 `5` 首装或 `6` 更新与修复，按提示输入地址和计划摘要。出现 `Q8B listening 54572` 后在主机按回车。完成后从目标盘启动。首装交由板端制卷并完成首次设置。

```sh
python3 -I -B QcomMacos-Installer.pyz install --storage ufs --transport tcp --tcp "$QCOM_MACOS_IP" --disk "$QCOM_MACOS_DISK" --yes
python3 -I -B QcomMacos-Installer.pyz update --storage nvme --transport tcp --tcp "$QCOM_MACOS_IP" --disk "$QCOM_MACOS_DISK" --yes
python3 -I -B QcomMacos-Installer.pyz repair --storage ufs --transport tcp --tcp "$QCOM_MACOS_IP" --disk "$QCOM_MACOS_DISK" --yes
```

### 独立 Recovery

完整盘携带系统、通用 EFI 和板端制卷环境。离线首装在菜单选 `3`，制卷重启后再次进入同一维护盘选 `8` 完成发布。菜单 `4` 可恢复同版启动分区。最小联网盘只携带 UEFI 接收器。制盘、选盘和异常恢复步骤见[独立维护手册](./docs/recovery.md)，各条路径的验收记录见[安装与恢复路线图](./docs/storage-roadmap.html)。

联调板载 HDMI 声音和网络视频时，执行 `./unixnu build nvme-audio-esp --backend host`，在 `./build/commissioning/nvme-audio-esp.img` 取得带 CoreAudio、ADSP、DP2 和联网诊断的 EFI。系统在 DP2 开启且 DSP 确认收到探测数据后发布 `Q8B HDMI`。[真机回执与播放验证](./docs/milestones.md#nvme-装机版的-dp2-与-hdmi-音频)记录了设备名、非零样本与传输完成计数的判读方法。

### NVMe 持续读写回归

实测 WD PC SN530 512 GB 通过 72 GiB 写入与逐字节回读，完整过程 83 分 40 秒。直接重启和断电冷启后均登录并复验末轮文件。峰值约 80 °C，仍需关注 J3 散热。详见[温控及实盘边界](./docs/milestones.md#nvme-持续读写与温控)。

用 `nvme-audio-esp` 启动装机版，在主机从启动前开始记录串口，每轮使用独立输出目录。板端用普通账户登录，在终端手动运行 [QcomMacosIO](./board/runtime/qcom_macos_nvme_load.c)。程序在主目录建独立目录，每轮最多保留 16 MiB 样本，完成后输出六位测试 ID。第一个数是累计写入 MiB，第二个数是目标 MiB/s，填 0 可去掉程序的主动等待。速度包含同步和全量回读时间。

```sh
# 主机
python3.13 -IB scripts/40-deploy/resident-uart-console.py --port "$RADXA_Q8B_UART" --output out/reports/nvme-run

# 板端
cd /Library/PrivilegedHelperTools
caffeinate -di ./QcomMacosIO run 12288 30
```

确认板端输出 `PASS run` 并保留六位测试 ID。趁桌面仍在，主机按相同目标复核串口证据。保留完整日志快照，以便注销后重放。

```sh
cp out/reports/nvme-run/boot.log out/reports/nvme-run/desktop.log
python3.13 -IB scripts/50-verify/verify-nvme-load.py out/reports/nvme-run/desktop.log --mib 12288
```

验收检查同一次启动的桌面进程、SMART、控制器读写和 Data 增量，要求至少一个 180 秒内增写 3 GiB 的窗口。取样时间和已完成的 4 KiB 页数来自同一条 LIVE。日志缺少同源时间时，只能核对总量和温度。文件校验以终端结果为准。冷启动后进入相同目录，将 `id` 设为测试 ID，用 `./QcomMacosIO check "$id"` 复核完成标记和末轮文件，再用 `./QcomMacosIO clean "$id"` 清理本轮样本。

## 构建

工程分层约定见 [RULES.md](./RULES.md)。在仓库根运行 `./unixnu --help`。入口使用 Python 3.9+ 标准库。完整构建在 Apple Silicon Mac 上执行，准备 Xcode 27 和 iPhoneOS SDK、Python 3.13、Python 3.12（NativeMetal）、LLVM、LLD、Ninja、rustup、dtc、mtools 和 Docker。首次准备需联网。

从干净检出开始，完整交付需要下表的原件。仅需有线安装时，`prepare --transport tcp` 允许省略 DDR Firehose。命令示例中 `../firmware` 和 `../system` 是两个原件目录，可替换为实际位置。

| 参数 | 目录内的相对路径 |
| --- | --- |
| `--firmware-dir` | [GPU](./docs/adreno-metal-display.md) 的 `q8b-adreno/a660_gmu.bin`、`q8b-adreno/a660_sqe.fw`、`q8b-adreno/qcdxkmsuc8280.mbn` |
| | [Wi-Fi](./docs/ethernet-wifi-bluetooth.md) 的 `q8b-ax210/iwlwifi-ty-a0-gf-a0-72.ucode`、`q8b-ax210/iwlwifi-ty-a0-gf-a0.pnvm` |
| | [蓝牙](./docs/ethernet-wifi-bluetooth.md#正式系统的蓝牙) 的 `q8b-ax210/ibt-0041-0041.sfi`、`q8b-ax210/ibt-0041-0041.ddc` |
| | [视频](./docs/iris-video-codec.md) 的 `q8b-video/vpu20_p4_gen2_s6.mbn` |
| | [USB 救援](#qcommacos-usb-fastboot)的 `q8b-usb/usb.efi`、`q8b-usb/usb.dtb` 和 EDL 的 `q8b-261015/prog_firehose_ddr.elf` |
| `--system-dir` | `26C5035r` 的 OS、SystemOS 和 App 原盘 `141-22233-021.dmg`、`141-22145-021.dmg`、`141-22106-021.dmg` |

```sh
./unixnu prepare --firmware-dir ../firmware --system-dir ../system
./unixnu docker build
./unixnu build --backend docker
./unixnu build verify-release --backend host
./unixnu install --dry-run
```

`prepare` 核对并导入缺少的原件、获取锁定依赖并编译 DarwinBoot。完整准备会导入 Firehose 和 edl-ng。仅准备 TCP4 时，若本地缺少 Firehose，发行清单的 `transports` 只列出 `tcp`。Recovery 使用的压缩 RAM 工作卷可放在 `q8b-data-seed/data.dbr`，缺失时从系统原件生成，首次生成需要 macOS 管理员权限。安装目标的 APFS 容量由板端根据实际 GPT 确定。

正式板型的 `./unixnu build` 和 `./unixnu build release` 共用构建图。Mac 编译板级内核、签名运行组件并准备系统。Docker 可构建 UEFI、救援环境、载荷、ESP 与安装包。三种 USB 镜像由安装器按需生成。开发者可通过 `./unixnu build recovery-media recovery-rescue recovery-minimal` 单独构建它们。

`./unixnu install`、`update`、`repair`、`reset` 可用 `--install-dir` 指定安装包目录。首装来源见[获取和复用系统](#获取和复用系统)。

### 选择组件与排查重建

| 需求 | 在仓库根运行 |
| --- | --- |
| 列出板级配置和构建目标 | `./unixnu target list`、`./unixnu components` |
| 保存选板结果，查看当前配置 | `./unixnu target select radxa-q8b-macos --storage nvme`、`./unixnu target show` |
| 用当前配置构建固件和 ESP | `./unixnu build firmware esp-image` |
| 临时选择配置查看开发包计划 | `./unixnu plan release --target radxa_q8b_macos27_edl_cpu_metal` |
| 查看正式版依赖、执行环境和文件 | `./unixnu plan --backend docker --json` |
| 查看固件为何重建 | `./unixnu why firmware --backend docker` |
| 展开命令并核对执行顺序 | `./unixnu build --backend docker --dry-run` |
| 写入单独的输出目录 | `./unixnu build --backend docker --out-dir out/qa` |
| 指定安装包输出目录 | `./unixnu build os-package --install-dir 交付目录` |
| 验证源码与 TLA+ 模型 | `./unixnu verify-repo --backend host`、`./unixnu verify-tla` |

`target select` 将板名和可选的单盘偏好一起写入 `./.qcom-macos-config`。板名可省略 `_defconfig`。`--target` 仅覆盖当前调用。`--backend` 优先于 `QCOM_MACOS_BACKEND`，两者都省略时使用 `host`。自定义目录按工具所在的仓库根解析，支持含空格的路径。

`plan` 和 `why` 默认查看 `os-release`，也接受多个组件。检查缓存时沿用构建时的后端和输出目录。`why` 会读取大镜像核对内容，遇到上游待构建时标记 `recheck after`。实际构建在上游完成后按产物摘要决定是否复用下游。修复报错后重跑原命令，`[reuse]` 表示已复核通过的组件。`./unixnu clean-build` 仅清除组件成功记录，可先加 `--dry-run` 查看范围。详见[构建与发布架构](./docs/architecture.md)。

Bash 或 Zsh 中可选 `source ./envsetup.sh`，在任意目录使用 `unixnu` 及 `qcom_macos_*`。Make 与 `unixnu` 共享 Python 构建图和成功记录。`make help` 列出专项台架工具。

`./unixnu build userdata` 可单独构建或复用 SHNGROOT v2 系统镜像 `userdata-root.img`。使用 `make policies` 可以单独重建卷校验表。构建机核对整镜像的 SHA-256 后，按分片计算摘要，生成安装器内置的系统索引。

[Recovery 制卷程序](./board/runtime/qcom_macos_recovery_data.c)在目标板上快速格式化原生 APFS，按系统模板恢复文件和权限。

## 持久化 Data 与 launchd 真机启动

Q8B 已在 8 核模式挂载持久化 APFS Data，运行原版 `/sbin/launchd` 并启动 `notifyd`、`logd`、`opendirectoryd`、`securityd` 和 `WindowServer`。三轮完整续启观察分别持续 100、100、120 秒。见 [持久化 Data 构建、双系统试启动与验收](./docs/persistent-data-boot.md)和[真机记录](./docs/milestones.md)。

## 桌面图形会话与快照启动

日常排查先用 `make capture-replay` 回放上次原始采集。已完成台架准备的双系统开发板可用 `make QCOM_MACOS_BACKEND=docker bench-preflight TRIAL_GOAL=setup` 并行核验差量包与板卡。已核实 C2 供电的台架用 [`bench-trial` 单轮回归](./docs/desktop-graphics-session.md#单轮回归与离线回放)完成打包、预检、引导、回收、验收和分段计时。

**Q8B 已在真机通过原生 macOS 桌面、Finder 交互以及连续两轮跨冷启动持久化手动密码登录验收。** 第 35 轮首次在独立 RAM 卷完成单轮原生密码登录与 Finder 交互；第 75–76 轮（`m3b-5aaca4db` → `m3b-9eaf741c`）进一步通过[独立 RAM Data 跨冷启动快照](./docs/desktop-graphics-session.md#独立-ram-data-跨冷启动快照)（`/dev/sda3` 3 段全零区 LZ4 压缩、全量回读校验与 FUA 提交，零改动既有 `SHNGDATA`）完成连续两轮冷启动手动密码登录、Finder 窗口状态自动恢复与有序关机，官方双轮验收 `make ram-snapshot-verify` 通过。板载 CPU 执行软件 Metal 合成，GOP 回读 1920×1080 画面，串口提供键鼠输入，`make trial-console UART_NET=1` 为 en0 提供 IPv4。

按 [独立 RAM 卷复现桌面](./docs/desktop-graphics-session.md#独立-ram-卷复现桌面)生成个人测试卷。早期第 37、38 轮及第 60–66 轮曾定位空白卷设置助理首次写入 APFS 卷解锁记录时的 `ENXIO (6)`、OD 5103、PAM 9 平台安全存储缺口；现已在独占 GPT v2 上完整解决并通过三轮冷启动建账、设密、改密与 Secure Token 真机验收，详见 [真机记录](./docs/milestones.md#板端原生设置助理首次建账secure-token-与改密2026-12-30上海时间)。

`TRIAL_TRACE=login` 可同时观察设置助理、账户服务、登录窗口和 WindowServer。`TRIAL_TRACE=auth` 额外收集普通登录过程的数字事件摘要。原版激活服务仍有 OIC 校验失败记录。用 `make display-verify` 验收显示，用 `make desktop-verify` 核对 Finder 和 Dock 的持续运行情况。详见 [桌面图形会话构建、取证与诊断](./docs/desktop-graphics-session.md)与[逐轮实测结果](./docs/milestones.md)。

在一次性 RAM 试验或 `cpu-metal` 独立包中加 `USB_HOST=1` 启用 USB-A 主机。第 80 轮用实体无线键鼠登录预置管理员桌面，原生 HID 队列收到键盘与指针事件，串口键鼠报告为零。命令和验收方法见 [USB-A 主机和实体键鼠](./docs/desktop-graphics-session.md#usb-a-主机和实体键鼠)。

## Adreno 690 原生 Metal 与直扫显示

Q8B 已用 `NativeAdrenoMetal` 在真机上运行 WindowServer、Finder 和计算器。应用通过系统 Metal API 编译着色器，经 IOKit 提交到 Adreno 690。自测覆盖 Blit、MPS、现场编译的计算核及绘图管线。

**`GPU_MODE=4 DPU_MODE=3` 已在 Q8B 真机跑通 1920×1080 硬件 VBlank 和异步零拷贝翻页。** 第 132、133 轮用发布内核连续两次冷启动，运行全屏 Core Animation 测试。两轮预先固定的 24 秒内，每次刷新都对应新的 WindowServer 合成面和 INTF6 像素签名，均为 1,440/1,440，60.000 FPS。含起步的 26 秒动画均为 1,558/1,559，59.962 FPS。CPU 复制、GPU 中转和 GOP 回退均为零。同条件同步模式 `DPU_MODE=2` 约每秒锁存 20 个新面。详见[测试口径和复现命令](./docs/adreno-metal-display.md#1080p60-动画试验)及[逐轮实测](./docs/milestones.md#dpu-硬件-vblank-和异步翻页)。

构建入口为 `make adreno-firmware ADB_SERIAL="$ADB_SERIAL"`、`make adreno-kernel` 和 `make GPU_MODE=4 adreno-runtime`。双系统开发板选择独立 RAM 试验。专用安装目标选择 `radxa-q8b-macos_defconfig`。见 [Adreno Metal 构建、实机验证和适用范围](./docs/adreno-metal-display.md)。

## 有线以太网、Wi-Fi 与蓝牙

[正式板型](./configs/radxa-q8b-macos_defconfig) 分别声明网络和蓝牙能力。UFS 和 NVMe 共用同一份 EFI。Wi-Fi 按 PCIe4 枚举结果加载 Intel AX210 或 MediaTek MT7925，PCIe3a 上的 TC9563 独立注册双口。蓝牙通过 USB 识别实际控制器，加载对应固件后交给 macOS 的 `bluetoothd`。更换这两款网卡时可复用同一镜像。[网络接入与蓝牙验收](./docs/ethernet-wifi-bluetooth.md#正式系统的蓝牙)

NVMe 装机版在 Intel AX210 上已通过控制中心列出热点、手动加入 WPA2 个人网络、CoreWLAN 主动扫描和冷启动自动重连。有线保持默认出口时，绑定无线接口的 DHCP、网关、HTTPS 和双向传输均有真机记录。使用 `./unixnu build nvme-audio-esp --backend host` 构建，见[原生 Wi-Fi 验收](./docs/ethernet-wifi-bluetooth.md#nvme-装机版原生-wi-fi)和[实测结果](./docs/milestones.md#ax210-原生扫描与自动加入)。

第 174 轮在同一次 macOS 启动中通过 TC9563 端口 1 的千兆全双工联网、MT7925 的 5 GHz WPA2 联网和 BLE 双向读写。有线与 Wi-Fi 分别绑定本口完成 DHCP、DNS、HTTP 200 及正文校验。两口 DMA 有序排空，Metal 和 60 Hz 直扫通过。

使用 `RADIO_TRIAL=1 GPU_MODE=4 DPU_MODE=3 USB_HOST=1` 启动一次性 RAM 试验。加 `LAN_PORT=1 WLAN_PROBE=1 BLE_PEER=1 WIFI_JOIN=prompt` 要求接线端口和无线联合通过。Wi-Fi 由宿主输入授权网络，系统管理进程可主动扫描。蓝牙由板端 USB HCI 助手连接宿主 CoreBluetooth 外设。系统蓝牙接管和 CoreWLAN 观测进展见 [有线与无线网络构建验收](./docs/ethernet-wifi-bluetooth.md)与[真机记录](./docs/milestones.md#有线与无线同机运行)。

## Iris 视频硬件编解码

Q8B 真机已通过 VideoToolbox 的 H.264、HEVC 8 位和 HEVC Main10 HDR10 4K60 硬件编解码。每种格式先编码 600 帧动态色条，再解码本次压缩样本并逐帧核对图像。应用和 Iris 固件分别计时，两个方向均超过 60 FPS。HDR10 还核对 P010 像素有效位、BT.2020、PQ 和两项静态元数据。

用 `video-firmware`、`video-kernel` 和 `video-runtime` 构建。`VIDEO_CODEC=1` 在原生 Metal 常驻包中启用驱动，在 RAM 试验中默认运行 1080p 短测。追加 `VIDEO_4K60=1` 运行 8 位双格式试验，追加 `VIDEO_4K60=1 VIDEO_HDR10=1` 运行 10 位 HEVC 试验。参见[构建、验证与实测范围](./docs/iris-video-codec.md)。

## QcomMacos USB Fastboot

启动器 `QcomMacosStart.efi` 在 ESP 上沿用原厂启动项指定的文件名，从 ESP 加载 Linux EFI stub、板级 DTB 和包含静态 PID 1 的 initramfs。Linux DWC3 驱动接管 USB1，FunctionFS 通过 Bulk 端点收发 Fastboot。USB 和 UEFI TCP4 共享 [Fastboot 解析器](./firmware/fastboot/fb_proto.c)。USB 服务只挂载 ESP，Ubuntu 与 macOS 根分区都可以离线。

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

USB 模式提供 [ESP 文件目标](./firmware/fastboot/fb_proto.c)，例如 `fastboot -s Q8B-MACOS-01 flash bootargs ./build/stage/smp/BOOT_ARGS.TXT`。同目录临时文件完整写入、同步后才改名，更新前需留出足以容纳一份新文件的空间。**双系统开发板请使用文件级救援，避免整盘安装覆盖现有分区。**

正式包默认包含 USB 救援环境。独立布局启动时按 F、设置 `ENTER_FASTBOOT.FLAG` 或达到失败计数阈值，会优先尝试 USB，加载失败时启动 TCP4 救援。

### 从 USB 临时启动 XNU

进入 USB Fastboot 后，在主机运行下列命令。双系统的 `oem status` 应显示 `boot=BootNext-000A`，独立布局显示 `boot=standalone`。

```sh
fastboot -s Q8B-MACOS-01 oem status
fastboot -s Q8B-MACOS-01 boot ./build/stage/smp/kernel.macho
```

标准客户端自动封装 Android boot 镜像。[解析器](./firmware/fastboot/boot_image.c) 接受裸 ARM64 XNU 和 Android boot v0 至 v4 的单内核镜像。DarwinBoot 的内核上限为 256 MiB。设备使用 ESP 内已有的 `BOOT_ARGS.TXT`、ADT、TrustCache、VerifiedRoot 策略和可选的 `scratch-data.img`。请选用与这些文件匹配的内核。

USB 服务会临时写入 ESP 并冷重启一次。它将内核压成一个 LZ4 块，在 `EFI/Q8B` 写入 `FBBOOT.TMP`、同步并回读比对。需预留压缩长度加 20 字节头和 64 KiB 余量。双系统此时校验引导项并独占设置、回读 `BootNext=000A`。独立布局通过常驻 `AUTO_BOOT.FLAG` 返回启动器。发布为 `FBBOOT.LZ4` 后服务应答 `OKAY`。若此时主机断线，已发布的请求仍会执行。

QcomMacosStart 读取请求，删除并复查文件消失后验证解压长度、CRC32 和 Mach-O。DarwinBoot 通过[临时内存卷](./firmware/loader/kernel_volume.c)读取下载副本，常驻的 `kernel.macho` 保留。可按请求 ID 和 CRC32 对照 `USB_FB.LOG` 和 `XNU_PREBOOT.LOG`。XNU 是否执行以新一轮早期日志为准。独立布局下若临时内核校验失败或 DarwinBoot 在交权前返回，启动器会尝试常驻内核并沿用启动失败计数。

- `make QCOM_MACOS_BACKEND=docker qemu-usb-boot` 使用已暂存的内核、配套文件和 DarwinBoot，检查双系统和独立布局的发布流程，在仅含临时内核的 QEMU 测试盘上验证交接，再用损坏的 CRC32 验证启动器能重新选择常驻内核。
- `make usb-boot-smoke ADB_SERIAL="$ADB_SERIAL"` 从已枚举的双系统 USB Fastboot 启动项目测试内核。它在副本里等长替换 Q8B 首条日志，等待该板自动回 Ubuntu，通过 ADB 只读采集 ESP 和 LBA 16 至 255，核对请求 ID、内核 CRC32、DarwinBoot 读取和 XNU 标记。适用于当前运行到 Data 卷挂载错误后自动重启的 SMP 版本，日志存放于 `./out/hardware-captures/usb-boot-<标记>/`。

UEFI TCP4 模式直接将内存中的下载交给 DarwinBoot。执行 `make qemu-fastboot` 时，若已暂存 `kernel.macho`、配套文件及 `DarwinBoot.efi`，会在原有的分区和文件测试后，通过 TCP 发送内核并检查交权记录。详见[真机和 QEMU 验收记录](./docs/milestones.md)。

## 启动与发布

`./unixnu build release` 将通用 ESP 打入 `QcomMacos-Installer.pyz`，安装器按需生成维护介质。发布清单核对各份启动镜像及 System 索引的摘要。可用 `./unixnu build qemu-storage-installer` 验证 TCP4 首装与保留 Data 的维护操作，`./unixnu build qemu-boot-health --storage both` 检查引导回执。

| 入口 | 实际操作 | 验收依据 |
| --- | --- | --- |
| [qemu-ufs](./scripts/50-verify/verify-qemu-boot-health.py) | 同一份虚拟盘运行 16 个独立 QEMU 进程，使用包内真实 EFI 和模拟 XNU 回执 | 三次无回执后第 4 次进救援，恢复 ESP 后消费 10 份匹配回执，最后一次拒绝残留回执。 |
| [qemu-nvme](./scripts/50-verify/verify-qemu-nvme.py) | 三种容量与两种扇区大小，每组冷启动三次 | 校验命名空间和交权参数，第二轮接受回执，第三轮拒绝重放。 |

**历史演练**　固定布局的稀疏盘方案包含 7 条固定 LBA 写入命令，校验范围包括主备 GPT、两处日志头、APFS 有效区与 NXSB、ESP 和 SHNGROOT。默认加载器单比特损坏后的恢复及同一根镜像上的 ESP 写入中断实测见[启动与发布记录](./docs/milestones.md#启动与发布)。

### 常驻系统的启动确认与救援

1. [QcomMacosStart](./firmware/loader/qcom_macos_start.c) 从同盘 `q8b-log` 的 SHLOG001 日志窗口只读前 4096 字节。上次回执与 `BOOT_FAIL.CNT` 的代号和健康条件匹配时，先把有效失败次数清零，再检查阈值。新尝试写入计数、代号和 CRC，刷新并回读后才加载 DarwinBoot。预引导日志显示的 0 和盘上新尝试的 1 属于相邻两步。
2. [XNU 日志线程](./board/package/BootLog.c) 在既有 v5 头块偏移 256 写入 [QBH1 回执](./board/package/QcomMacosBootHealth.h)。桌面配置要求 PID 1 就绪、正确的持久 Data 已挂载、窗口服务与初装或登录进程稳定、已确认出帧。启用 USB 时还要求控制器正常。连续 3 个已同步采样满足条件后，在下一次头写入公布结果。实体键鼠操作和密码登录另外验收。
3. 连续三次没有有效回执，第 4 次开机进入 Fastboot。读写计数文件失败也进入救援。保留 `USB_BOOT.LOG` 和 `XNU_PREBOOT.LOG`。核对 `fastboot -s Q8B-MACOS-01 oem status`，在独立盘上修复故障并核验版本后执行 `fastboot -s Q8B-MACOS-01 oem clear-bootfail`，再执行 `fastboot -s Q8B-MACOS-01 reboot`。临时内核、空闲超时和单独重启均保留失败计数。

首装重建所选盘的分区表。安装前核对目标介质、容量和盘身份。独占部署从 UEFI 引导，无需 Ubuntu、ADB 或一次性 BootNext。双系统开发板继续用 [双系统图形试验入口](./docs/desktop-graphics-session.md)，该入口依赖原有 Ubuntu 分区。

本次实测的文件级救援适用于 `DarwinBoot.efi` 缺失且板载 USB Fastboot 已启动的情形。先确认 `oem status` 显示 `transport=usb`、`esp=ok` 和 `boot=standalone`，从匹配发布包的 ESP 提取 `EFI/UniXNU/Drivers/DarwinBoot.efi` 并核验摘要。执行 `fastboot -s Q8B-MACOS-01 flash darwinboot "$DRIVER"`，成功后按上文清除计数并重启。若默认 EFI 本身无法启动，走 UEFI 设置中的 EDL/9008 入口恢复已核验的同版 ESP。

### 独占盘装机取证

```sh
./unixnu build commissioning-esp --backend host
make QCOM_MACOS_BACKEND=host resident-console RADXA_Q8B_UART="$RADXA_Q8B_UART" CONSOLE_OUTPUT=build/commissioning/boot-1
```

正式内核在整块 QBH1 同步成功后经串口单向发送一次回执。上电前启动 [串口工具](./scripts/40-deploy/resident-uart-console.py)，收到健康回执后自动退出。需要装机交互时，`commissioning-esp` 用已验证发布包生成独立的 `./build/commissioning/bench-esp.img`，复用正式 ADT、根卷策略、签名组件及救援文件。专用内核和 `q8b-commission=1` 同时生效时，串口按本轮代号接收 `small`、`frame`、`key tab`、`click 960 540` 和 `restart` 等命令。预览图在会话结束时清理。重启时等待 GPU 交接和实际 UEFI 倒计时，随后按 F2 进入设置，选择重启到 EDL/9008。只在完成 I/O 且已回到固件或下载环境后冷断电。

在仅连接目标板的宿主执行下列只读采集。每次使用单独目录，`QCOM_MACOS_EDL_LOADER` 指向匹配的 DDR 加载程序。先用 `./unixnu layout --storage ufs --disk SIZE:COUNT` 代入实测几何，将 `q8b-log` 的 `first_lba` 赋给 `QCOM_MACOS_LOG_FIRST`。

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

GPT v3 首装完成时已有可挂载的 APFS，首启和后续冷启均为 `CAPTURE_EXPECT=resume`。第二次冷启后用新目录重做四段回读，运行 `make verify-resident-capture READBACK_CAPTURE=build/commissioning/readback-2 PREVIOUS_CAPTURE=build/commissioning/readback-1 CAPTURE_EXPECT=resume`。[回放工具](./scripts/50-verify/verify-resident-capture.py) 核对 EFI 计数、预引导参数、QBH1 代号、NXSB 校验和、容量、容器 UUID 及首块事务号。更换整份 ESP 后首轮单独核验。实体键鼠、登录及实际文件改写分别取证。

## 目录与分层

| 路径 | 职责 | Git 跟踪 |
| --- | --- | --- |
| [unixnu](./unixnu) · [命令实现](./scripts/lib/build_cli.py) | Python 构建入口、配置选择、预览、构建与安装 | 是 |
| `./envsetup.sh` · `./Makefile` · `./mk/*.mk` | Shell 集成、Make 入口与专项台架工具 | 是 |
| `./scripts/00-env/build.py` · `./scripts/lib/build_*.py` | Make 参数转换、构建计划、组件内容核验、宿主与 Docker 执行、失败恢复 | 是 |
| `./configs/*_defconfig` | 声明式目标配置（独立 EDL / 单核 / 持久 Data / CPU Metal / Adreno 原生图形 / 双系统开发） | 是 |
| `./docker/` | 多阶段 `Dockerfile`（`sdk-lite` / `full-xnu`）、`entrypoint.sh`、`docker-compose.yml` | 是 |
| `./board/` | `SC8280XP` SoC 描述、XNU 补丁、`ShengUfs` 移植、`radxa_q8b_ufs_log.c`、`qcom_macos_isa_emu.c`、签名策略头 | 是 |
| `./firmware/` | AArch64 UEFI 探针、QcomMacosStart、Fastboot 和临时内核交接 | 是 |
| `./specs/tla/` | [25 份 TLA+ 规约](./specs/tla/README.md)，覆盖动态分区、双介质安装和恢复、启动槽、UFS 权属、NVMe 引导盘、Fastboot、Data 续启、图形传输、串口、DPU 直扫、异步翻页、无线与有线联网、VPU 编解码 | 是 |
| `./scripts/` | `mk_esp_image.py`、`mk_edl_bundle.py`、`stage_payload.py`、`verify_tla_conformance.py` 与 `qcom-macos.sh` | 是 |
| `./docs/` | [硬件清单](./docs/hardware-inventory.md)、[架构说明](./docs/architecture.md)、[里程碑](./docs/milestones.md) | 是 |
| `./third_party/pins.json` | 锁定 `UniXNU`、`UniXNU-sheng` 和 LZ4 精确 commit | 是 |
| `./dl/` · `./build/` · `./out/` · `./backups/` | 外部输入缓存、构建中间产物、发布包与原始备份 | 忽略 |

## 容器边界说明

- **Docker 内完全自包含（`sdk-lite`）**：UEFI 探针/启动器编译、`DarwinBoot` 校验、ADT 生成、TrustCache 打包、`udif.py` 读取 DMG 生成 `userdata-root.img`、FAT32 `bps=512` `esp.img`、`QcomMacos-Installer.pyz` 与发布清单、QEMU AAVMF 启动烟雾测试、Java/TLC 模型检验、`edl-ng`。
- **Docker 内完全自包含（`full-xnu`）**：额外集成 `UniXNU/scripts/linux/setup-toolchain.py` 开源 Mach-O 交叉工具链（带 `__builtin_xnu_type_*` 的 clang、`ld64-956.6`、`mig`、`iig`、`lzfse`）用于从源码编译 XNU。
- **macOS 宿主机**负责准备 IPSW 磁盘镜像、制作 Recovery 工作卷、板级 XNU 内核编译和挂载程序签名。Q8B 的板级构建脚本使用 Xcode SDK、`xcrun` 和 Homebrew LLVM。已验证的 Docker 链路从这些输入生成 ADT、QFB2、UEFI 与发布包。
- **USB 刷写**：macOS 下 Docker Desktop/OrbStack 不直通 USB，因此 `flash-edl` / `flash-fastboot` 在宿主机直接调用 `edl-ng` / `qdl` / `fastboot`（Linux 宿主机也可在容器内透传 USB）。

## 独占 UFS 的 GPT v3

下表是 31,246,336 个 4096 字节块的 UFS **实例**。起止均包含。每块盘按实际扇区数推导 Data 末端和日志起点，备 GPT 表头位于物理末扇区。见[容量算法](./scripts/lib/storage_geometry.py)、[内核 GPT 校验](./board/drivers/ShengUfs/RootLayout.h)与[安装事务模型](./specs/tla/StorageInstall.tla)。

| 区域 | LBA 范围 | 说明 |
| --- | --- | --- |
| 前端 1 MiB | 0–255 | 保护 MBR 和主 GPT 占 0–5，早期启动日志占 16–255 |
| `efi` | 256–131327 | 512 MiB，FAT32，逻辑扇区 512 B，UEFI 自动启动和 USB 救援 |
| `macos-system` | 131328–4430079 | 4,297,728 块 SHNGROOT 和末端 4 MiB 隔离带 |
| `macos-data` | 4430080–31237887 | 原生 Apple APFS。全长 26,807,808 个块，容器首块 NXSB 位于 4430080 |
| `q8b-log` | 31237888–31246079 | 32 MiB，存放 SHLOG001 与 QBH1 |
| 尾端 1 MiB | 31246080–31246335 | 备 GPT 位于最后 5 块 |

`macos-data` 使用标准 Apple APFS 类型 GUID `7C3457EF-0000-11AA-AA11-00306543ECAC`。分区和容器同为 109,804,781,568 字节。原有 820 个差分元数据块已归入 APFS。文件系统元数据和系统初始目录会占用部分容量。运行时由 [NativeUfsData](./board/drivers/ShengUfs/NativeUfsData.h) 将逻辑块直接映射至分区内的 4 KiB 块，写入采用 FUA，同步请求先排空在途 I/O，再刷新 UFS 缓存。

正式安装器从 [V2 写入计划](./scripts/lib/storage_plan.py) 获取原生 LBA，按目标容量生成主备 GPT。EDL 和 TCP4 直接安装会先发布 System、制卷交接页与 EFI，再写备表、主表。USB-C 线刷先由 EDL 准备 EFI 和 GPT，随后由同盘 Fastboot 接收 System。三条路径共用板端 APFS 快速格式化及自动收尾。设备端 USB Fastboot 单文件救援与上述安装服务的区别见[安装通道](./docs/storage-installation.md)。
