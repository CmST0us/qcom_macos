# qcom_macos

Radxa Dragon Q8B（Qualcomm `SC8280XP` / Snapdragon 8cx Gen 3）裸机 **macOS 27.3（`26C5035r`）** 的容器化构建与独立刷机包工程。用 [unixnu](./unixnu) 从源码构建、验证和打包。

**Q8B 独占安装使用 GPT v3，APFS 直接管理整个 Data 分区。** 通用离线盘按所选 UFS LUN 0 或 [J3 NVMe](#j3-nvme-系统盘) 的实际容量分配 Data，交给板端 APFS 快速格式化。原 UFS 的 Data 为 109.80 GB，SN530 的 Data 为 493.93 GB。首个管理员在板端 Apple 设置助理创建。详见[分区与升级边界](#独占-ufs-的-gpt-v3)、[启动与发布](#启动与发布)和[主力机路线图](./docs/roadmap.html)。

## 安装与更新

### 独立 Recovery

ARM64 UEFI 从外部 FAT32 盘的默认入口进入维护菜单。完整盘携带 macOS 27.3、正式启动文件、独立 XNU 和制卷工具。单槽通用盘支持在屏幕上选择目标。SN530 已通过[实盘快速制卷、设置助理建账与密码登录](./docs/milestones.md#sn530-新卷建账与登录)。外置 U 盘空盘首装和动态 UFS 仍待实机验收。

```sh
./unixnu build recovery-media recovery-rescue --storage both --backend host
./unixnu build recovery-reset --recovery-source out/recovery/install/SYSTEM.IDX --backend host
```

完整盘和同版本 EFI 修复盘位于 `out/recovery/install/` 和 `out/recovery/rescue/`。构建 `recovery-minimal` 可生成 J3 有线安装用的联网启动盘。`recovery-reset` 生成已装单槽 J3 的 Data 重置工具。**首次安装会清空选中的目标盘**。制盘、选盘、制卷和故障恢复见[独立维护手册](./docs/recovery.md)。

[安装与恢复路线图](./docs/storage-roadmap.html) 可直接在浏览器离线打开。选择交付目标查看前置任务，点击节点查看实测依据和验收条件，在「本轮计划」安排工作。当前可用的安装入口见下文。

### 选择存储介质

**USB-C 线刷到 UFS。** 将 Q8B 接入主机并进入原厂 EDL 9008。主机准备 mtools、Android platform-tools 和下文列出的构建输入。最后一条命令会重建 UFS LUN 0 的分区和 Data。

```sh
./unixnu build cable-release --storage ufs
./unixnu install --storage ufs --transport cable --yes
```

主机自动选择唯一的 9008 设备。Firehose 写入常驻 EFI 和 GPT，重启后同一任务的 USB Fastboot 接收 System。传输完成后继续供电，Recovery 会在板端快速格式化 APFS、恢复模板、自动完成安装并引导 macOS。看到设置助理后，用 HDMI 和实体键鼠建账。串口可留作只读日志。[UFS 实测](./docs/milestones.md#ufs-正式-usb-c-线刷) · [线刷流程与其他入口](./docs/storage-installation.md#usb-c-线刷)

UFS 和 J3 NVMe 共用 [Adreno 板型](./configs/radxa-q8b-macos_defconfig)、XNU、SHNGROOT 和同一份常驻 `esp.img`。`--storage` 选择构建与安装所用的介质，`--transport` 选择写盘通道。每次开机，Q8BStart 沿 UEFI 实际加载 ESP 的设备路径核验父盘，绑定本次启动的系统卷、Data 和日志。

| 用途 | 在仓库根执行 |
| --- | --- |
| 保存 NVMe 偏好 | `./unixnu target select radxa-q8b-macos --storage nvme` |
| 单独改为 UFS 并查看结果 | `./unixnu target select --storage ufs`，再运行 `./unixnu target show` |
| 使用保存的偏好 | `./unixnu build --backend docker` |
| 本次指定一种介质 | `./unixnu build --storage ufs --backend docker` 或 `./unixnu build --storage nvme --backend docker` |
| 一次交付两种介质 | `./unixnu build --storage both --backend docker` |
| 仅生成通用启动镜像 | `./unixnu build boot-image --backend docker` |
| 核验两套发布物 | `./unixnu build verify-release --storage both --backend host` |
| 查看依赖、介质及路径 | `./unixnu plan --storage both --json` |

`--storage` 临时覆盖 `Q8B_STORAGE` 和保存的偏好。新检出和旧版单行选板文件默认使用 UFS。`ufs-release` 与 `nvme-release` 固定介质，`os-release` 跟随选择。双介质构建只生成一次通用 ESP，路径为 `./out/release/radxa-q8b-macos/esp.img`，相邻的 `esp.json` 记录 `storage.transport=auto`。UFS 包复制这份镜像，NVMe 安装器直接读取它。

`install` 和 `update` 每次只操作一种介质，默认做本地预演。`--yes` 允许写盘，**首装会重建目标盘上的分区及 Data，保留账户和文件请使用更新**。UFS 支持 EDL，NVMe 支持 UEFI TCP4 和待实板确认的 EDL。用 `--tcp` 传板端地址时自动选择 TCP，用 `--location` 指定 EDL 物理口。以下命令均可加 `--commands` 只展开调用。

```sh
./unixnu install --storage ufs --transport edl --dry-run
./unixnu install --storage nvme --dry-run
./unixnu update --storage nvme --transport tcp --board-ip "$Q8B_IP" --disk "$Q8B_DISK" --dry-run
```

### 独占 UFS

从同一份交付目录 `./out/install/q8b-macos27/` 取得下列文件。`Q8B-Install.zip` 在 macOS 或 Linux 上用 Python 3.9+ 直接运行，零 macOS APFS 宿主工具依赖。安装目标是包含 31,246,336 个 4096 字节块的 Q8B LUN 0。

| 目标板状态 | 需要下载 | 实测或验证范围 |
| --- | --- | --- |
| 空盘或系统镜像有差异 | ZIP 和 XZ，合计约 12.52 GB | 核对 17 段系统内容，按需写入差异段。初始化 APFS、日志、EFI 和主备 GPT |
| 系统镜像相同，重新安装 | ZIP，约 107 MB | 复用系统段，重建 Data，重写日志头、EFI 和主备 GPT。原账户和文件将丢失 |
| GPT v3 和系统镜像均匹配，更新驱动 | ZIP，约 107 MB | 核对双份 GPT、系统和现有 APFS 容器，写入 512 MiB EFI |

| 文件 | 用途 |
| --- | --- |
| `Q8B-Install.zip` | 包含 GPT、EFI 系统分区、内核、原生 APFS 首装镜像 `macos-data.simg`、USB 救援、EDL 工具、匹配的 DDR Firehose 和系统分段摘要。 |
| `macos-system-<SHA256>.simg.xz` | 空盘或系统内容有差异时与 ZIP 放在同一目录。只要 SHNGROOT 摘要一致，各版安装器可共用这一份。 |
| `SHA256SUMS` | 两个交付文件的摘要。 |

1. 将唯一目标板的下载口接到宿主。在 UEFI 倒计时按 F2，选择“重启到 EDL/9008 模式”。确认 USB 枚举为 `05c6:9008`。
2. 在交付目录运行预演。确认可以清空目标盘账户及文件后，执行 `--install --yes`。安装器先验证系统内容，再写入空白 APFS、EFI 与主备 GPT。
3. 等待 `[UFS] PASS`，再将板卡断电并重新上电。首次开机在板端 Apple 设置助理离线创建管理员并设密进桌面，后续冷启动在 macOS 原生登录窗口输入密码。

```sh
python3 -I -B Q8B-Install.zip --install --dry-run
python3 -I -B Q8B-Install.zip --install --yes
```

**保留账户和文件时使用 `python3 -I -B Q8B-Install.zip --update --yes`。** 安装器核验 GPT v3、系统镜像和现有 APFS 容器的首块超级块（NXSB），只写 EFI，最后逐字节复核主备 GPT 和 NXSB。GPT v2 使用差分格式，直接更新会在写入前被拒绝。切换到 v3 需要重新首装，会清空原有 Data。

安装器逐段读取板上的系统分区。每段最大 1 GiB，匹配的段原位复用。首次安装时，差异段从[压缩稀疏镜像](./scripts/lib/ufs_sparse.py)按 64 MiB 帧解码，每个写入范围都要求最终 ACK 和回读一致。安装器将所有读回段按顺序汇入同一个 SHA-256，确认整个系统镜像匹配后才继续。仅有小包且系统内容不匹配时，补齐对应的 XZ 文件。也可以通过 `--media` 指定已有文件。更新时系统不匹配则停止，改用匹配当前板的 ZIP。

**GPT v3 已在 Q8B 上完成清空 Data 后的首次安装。** 装机诊断版通过板端设置助理离线建账、首次设密和冷启动密码登录。两轮均确认 Secure Token 已启用，测试文件的内容、权限与属主跨冷启动一致。见 [GPT v3 真机首装与冷启动登录](./docs/milestones.md#gpt-v3-真机首装与冷启动登录)。此前的[系统设置改密记录](./docs/milestones.md#板端原生设置助理首次建账secure-token-与改密2026-12-30上海时间)来自 GPT v2。

### J3 NVMe 系统盘

**Q8B 已在拔除 UFS 后从 WD PC SN530 512 GB 独立启动 macOS。** 在靠近 microSD 的 J3 M.2 M Key 插槽使用 PCIe NVMe。原厂 SPI UEFI 从 SSD 的 EFI 分区启动。Q8BStart 根据启动路径取得命名空间，XNU 在同一盘读取系统、挂载 Data 并写入启动回执。实测 APFS 管理 493.93 GB。装机版连续 10 次断电上电均进入登录窗口，第 1 次和第 10 次手动密码登录 Finder 并校验文件。经有线网络更新到正式版后，冷启动健康回执通过。参见[板上实测拓扑](./docs/hardware-inventory.md#j3-nvme)和[真机记录](./docs/milestones.md#j3-nvme-独立启动)。

```sh
./unixnu build --storage nvme --backend docker
./unixnu build qemu-nvme --backend docker
./unixnu build qemu-nvme-installer --backend host
./unixnu install --storage nvme --dry-run
```

`nvme-release` 生成通用 ESP、同版 SHNGROOT 原始系统镜像以及 `build/firmware/Q8BNvmeInstall.efi`。QEMU 引导和有线安装回归使用 512 B 和 4096 B 原生扇区的临时虚拟盘。主备 GPT 使用原生 LBA，系统和 Data 使用 4096 B 单位。实际 Data 容量由[布局计算](./scripts/lib/nvme_layout.py)得出。

**有线首装与更新。** 本板实测通过 UEFI TCP4 部署。准备一个 UEFI 能读取的 FAT 卷，可用另一块启动介质引导空 SSD 的安装。把安装器放在卷根目录，在 UEFI Shell 进入对应 `FSn:`。依次执行 `connect -r`、`ifconfig -l`，选择有链路的网口。需要 DHCP 时按实际网口执行 `ifconfig -s eth1 dhcp`，再用 `ifconfig -l eth1` 核对地址。主机和板卡应在同一可信网络，允许主机连接板端 TCP 54572。

1. 在板上运行 `Q8BNvmeInstall.efi`。无参数时只读探测 J3，显示 NSID、可用的 SMART 温度及 `--disk` 值。在构建主机将板端 IPv4 和完整的 `扇区字节数:扇区数:指纹` 分别赋给 `Q8B_IP` 和 `Q8B_DISK`。
2. **首装重建整盘 GPT 和 Data，会清空 SSD 上的原有账户和文件。** 新装在 Mac 上按容量即时生成空白 APFS，需要复用同容量空白卷时用 `--data-image` 指定已校验的稀疏镜像。保留用户的日常升级选用 `nvme-update`。下面两条写入命令按目的选一条。
3. 主机检查发布物并打印包含操作类型、双方地址和计划摘要的命令。在板端 Shell 执行该命令。看到 `Q8B listening 54572` 后，在主机交互终端按回车建立连接。自动化调用使用非交互标准输入时，主机直接等候接收端。等待板端 `Q8B result 0` 和主机完整回读确认，随后冷启动。首装在 Apple 设置助理建账。分区状态变化后，下一次操作重新读取 `--disk`。

| 操作 | 主机命令 |
| --- | --- |
| 首装预演 | `./unixnu install --storage nvme --tcp "$Q8B_IP" --disk "$Q8B_DISK" --dry-run` |
| 首装并初始化 Data | `./unixnu install --storage nvme --tcp "$Q8B_IP" --disk "$Q8B_DISK" --yes` |
| 保留账户和文件，更新 EFI | `./unixnu update --storage nvme --tcp "$Q8B_IP" --disk "$Q8B_DISK" --yes` |

若局域网使用源地址转换，主机命令追加 `--peer-ip "$Q8B_PEER_IP"`，值为板端收到的源 IPv4 地址。主机仍按本地路由选址，板端核对转换后的地址。出现断线或校验失败时，先查看板端结果，再从只读探测开始重试原操作。板端收到最终提交确认后会独立完成 EFI 写入与回读。见[有线安装的提交顺序](./docs/architecture.md#j3-nvme-有线安装与引导)。

**EDL 路径。** 当前桥接的 SN530 已通过 UEFI TCP4 首装，直连 J3 的 EDL 线刷待实板验收。将 `Q8B_USB_LOCATION` 设置为连接唯一目标板的下载口位置。先在 9008 模式只读探测，核对盘容量、扇区大小和身份，再按需首装。

```sh
./unixnu nvme-probe --location "$Q8B_USB_LOCATION"
./unixnu install --storage nvme --transport edl --yes --location "$Q8B_USB_LOCATION"
```

日常更新执行 `./unixnu update --storage nvme --transport edl --yes --location "$Q8B_USB_LOCATION"`。安装器先核对双 GPT、APFS 首块和全部系统段，再写入 EFI。装机诊断镜像用 `./unixnu build commissioning-esp --storage nvme --backend docker` 单独生成到 `./build/commissioning/nvme-esp.img`。用 `./unixnu nvme-capture --location "$Q8B_USB_LOCATION" --output build/commissioning/nvme-first` 回读启动证据。

联调板载 HDMI 声音和网络视频时，执行 `./unixnu build nvme-audio-esp --backend host`，在 `./build/commissioning/nvme-audio-esp.img` 取得带 CoreAudio、ADSP、DP2 和联网诊断的 EFI。系统在 DP2 开启且 DSP 确认收到探测数据后发布 `Q8B HDMI`。[真机回执与播放验证](./docs/milestones.md#nvme-装机版的-dp2-与-hdmi-音频)记录了设备名、非零样本与传输完成计数的判读方法。

### NVMe 持续读写回归

实测 WD PC SN530 512 GB 通过 72 GiB 写入与逐字节回读，完整过程 83 分 40 秒。直接重启和断电冷启后均登录并复验末轮文件。峰值约 80 °C，仍需关注 J3 散热。详见[温控及实盘边界](./docs/milestones.md#nvme-持续读写与温控)。

用 `nvme-audio-esp` 启动装机版，在主机从启动前开始记录串口，每轮使用独立输出目录。板端用普通账户登录，在终端手动运行 [q8b-io](./board/runtime/q8b_nvme_load.c)。程序在主目录建独立目录，每轮最多保留 16 MiB 样本，完成后输出六位测试 ID。第一个数是累计写入 MiB，第二个数是目标 MiB/s，填 0 可去掉程序的主动等待。速度包含同步和全量回读时间。

```sh
# 主机
python3.13 -IB scripts/40-deploy/resident-uart-console.py --port "$Q8B_UART" --output out/reports/nvme-run

# 板端
cd /Library/PrivilegedHelperTools
caffeinate -di ./q8b-io run 12288 30
```

确认板端输出 `PASS run` 并保留六位测试 ID。趁桌面仍在，主机按相同目标复核串口证据。保留完整日志快照，以便注销后重放。

```sh
cp out/reports/nvme-run/boot.log out/reports/nvme-run/desktop.log
python3.13 -IB scripts/50-verify/verify-nvme-load.py out/reports/nvme-run/desktop.log --mib 12288
```

验收检查同一次启动的桌面进程、SMART、控制器读写和 Data 增量，要求至少一个 180 秒内增写 3 GiB 的窗口。取样时间和已完成的 4 KiB 页数来自同一条 LIVE。旧日志可回看总量和温度，缺失同源时间时无法判定写入窗口。文件校验以终端结果为准。冷启动后进入相同目录，将 `id` 设为测试 ID，用 `./q8b-io check "$id"` 复核完成标记和末轮文件，再用 `./q8b-io clean "$id"` 清理本轮样本。

## 构建

工程分层约定见 [RULES.md](./RULES.md)。在仓库根运行 `./unixnu --help`。入口使用 Python 3.9+ 标准库。完整构建在 Apple Silicon Mac 上执行，准备 Xcode 27 和 iPhoneOS SDK、Python 3.13、Python 3.12（NativeMetal）、LLVM、LLD、Ninja、rustup、dtc、mtools 和 Docker。首次准备需要联网。第一次构建 APFS 镜像时，制卷工具通过 sudo 保留系统目录属主和权限。

从干净检出开始，UFS 交付和 NVMe EDL 需要下表的十二份原件。NVMe 有线安装只需其中十一份，可省去 DDR Firehose。命令示例中 `../firmware` 和 `../system` 是两个原件目录，可替换为实际位置。

| 参数 | 目录内的相对路径 |
| --- | --- |
| `--firmware-dir` | [GPU](./docs/adreno-metal-display.md) 的 `q8b-adreno/a660_gmu.bin`、`q8b-adreno/a660_sqe.fw`、`q8b-adreno/qcdxkmsuc8280.mbn` |
| | [Wi-Fi](./docs/ethernet-wifi-bluetooth.md) 的 `q8b-ax210/iwlwifi-ty-a0-gf-a0-72.ucode`、`q8b-ax210/iwlwifi-ty-a0-gf-a0.pnvm` |
| | [蓝牙](./docs/ethernet-wifi-bluetooth.md#正式系统的蓝牙) 的 `q8b-ax210/ibt-0041-0041.sfi`、`q8b-ax210/ibt-0041-0041.ddc` |
| | [视频](./docs/iris-video-codec.md) 的 `q8b-video/vpu20_p4_gen2_s6.mbn` |
| | [USB 救援](#q8b-usb-fastboot)的 `q8b-usb/usb.efi`、`q8b-usb/usb.dtb` 和 EDL 的 `q8b-261015/prog_firehose_ddr.elf` |
| `--system-dir` | `26C5035r` 的 OS、SystemOS 和 App 原盘 `141-22233-021.dmg`、`141-22145-021.dmg`、`141-22106-021.dmg` |

```sh
./unixnu prepare --firmware-dir ../firmware --system-dir ../system
./unixnu docker build
./unixnu build --backend docker
./unixnu build verify-release --backend host
./unixnu install --dry-run
```

`prepare` 与构建共用存储偏好。`--storage nvme` 默认准备有线安装，`--transport edl` 额外核对 DDR Firehose 和 edl-ng。`--storage ufs` 和 `--storage both` 会准备 EDL 工具。脚本获取锁定的源码和 IPSW 小组件，核对 SHA-256，导入缺失的原件并编译 DarwinBoot。已有原件按缓存内容校验。缺失时从指定目录导入，摘要不符时停止并报告文件。可以先加 `--dry-run` 查看路径。缓存齐全后可以直接执行 `./unixnu prepare`。仅准备顶层源码可用 `./unixnu fetch`。

`./unixnu build apfs-data` 直接使用锁定的 OS 镜像生成 `./build/images/macos-data.simg`，可供后续首装复用。该镜像适用于固定容量 UFS。NVMe 在安装时按 SSD 实测容量制卷。升级时可使用独立构建的新包，目标盘须满足上面的布局与系统条件。

`build` 默认展开 `os-release`，按[存储选择](#选择存储介质)交付。该预设选定 Adreno、实体 USB、USB 救援、DPU 模式 3、VPU 和独立系统副本。macOS 宿主负责编译 XNU、签名图形组件、制作全分区 APFS 和系统镜像。选择 Docker 后，容器负责 UEFI 应用、救援环境、载荷、ESP、底层发布目录和安装介质。

`install` 和 `update` 共用存储偏好，可临时传入 `--storage`。自动化脚本可以用 `ufs-install`、`ufs-update`、`nvme-install` 和 `nvme-update` 固定介质。`os-install`、`os-update` 是通用命令的兼容别名。UFS 交付件位于 `./out/install/q8b-macos27/`，可用 `--media` 指定配套的 XZ。

### 选择组件与排查重建

| 需求 | 在仓库根运行 |
| --- | --- |
| 列出板级配置和构建目标 | `./unixnu target list`、`./unixnu components` |
| 保存选板结果，查看当前配置 | `./unixnu target select radxa-q8b-macos --storage nvme`、`./unixnu target show` |
| 用当前配置构建固件和 ESP | `./unixnu build firmware esp-image` |
| 临时选择配置查看开发包计划 | `./unixnu plan release --target q8b_macos27_edl_cpu_metal` |
| 查看正式版依赖、执行环境和文件 | `./unixnu plan --backend docker --json` |
| 查看固件为何重建 | `./unixnu why firmware --backend docker` |
| 展开命令并核对执行顺序 | `./unixnu build --backend docker --dry-run` |
| 写入单独的输出目录 | `./unixnu build --backend docker --out-dir out/qa` |
| 从已有正式包生成交付件 | `./unixnu build os-package --release-dir 发布目录 --install-dir 交付目录` |
| 验证源码与 TLA+ 模型 | `./unixnu verify-repo --backend host`、`./unixnu verify-tla` |

`target select` 将板名和可选的单盘偏好一起写入 `./.q8b-config`。板名可省略 `_defconfig`。`--target` 仅覆盖当前调用。旧版 Adreno 选板记录自动映射到 `radxa-q8b-macos`，已保存的存储偏好继续生效。`build release` 在正式板型下等价于 `build os-release`，开发配置保留对应的低层发布流程。`--backend` 优先于 `Q8B_BACKEND`，两者都省略时使用 `host`。自定义目录按工具所在的仓库根解析，支持含空格的路径。

`plan` 和 `why` 默认查看 `os-release`，也接受多个组件。检查缓存时沿用构建时的后端和输出目录。`why` 会读取大镜像核对内容，遇到上游待构建时标记 `recheck after`。实际构建在上游完成后按产物摘要决定是否复用下游。修复报错后重跑原命令，`[reuse]` 表示已复核通过的组件。`./unixnu clean-build` 仅清除组件成功记录，可先加 `--dry-run` 查看范围。详见[构建与发布架构](./docs/architecture.md)。

Bash 或 Zsh 中可选 `source ./envsetup.sh`，在任意目录使用 `unixnu` 及 `q8b_*`。原有 `make Q8B_BACKEND=docker Q8B_STORAGE=both os-release`、`make why firmware BUILD_FORMAT=json` 等命令共享 Python 构建图和成功记录。`make help` 列出专项台架工具。

`./unixnu build userdata` 可单独运行 `os-release` 使用的 SHNGROOT v2 重建步骤。它复用已验证的镜像，缺少镜像时从 OS、SystemOS、App 及三份匹配的卷校验表生成。使用 `make policies` 可以单独重建校验表。整镜像与固定版本的 SHA-256 一致才进入打包。

[制卷工具](./scripts/30-storage/build-apfs-data.py)在 Mac 上用 `newfs_apfs` 一次创建最终容量的单卷容器。它从只读 OS 盘生成文件清单，用 `mkbom` 和 `ditto` 直接填充新卷，再把 Android Sparse v1 镜像重新展开，执行 `fsck_apfs -n` 和只读挂载检查。发布包保留有效区和完整的检查点描述区。安装器在 macOS 或 Linux 上直接校验、写入和回读这些区间。

## 持久化 Data 与 launchd 真机启动

Q8B 已在 8 核模式挂载持久化 APFS Data，运行原版 `/sbin/launchd` 并启动 `notifyd`、`logd`、`opendirectoryd`、`securityd` 和 `WindowServer`。三轮完整续启观察分别持续 100、100、120 秒。见 [持久化 Data 构建、双系统试启动与验收](./docs/persistent-data-boot.md)和[真机记录](./docs/milestones.md)。

## 桌面图形会话与快照启动

日常排查先用 `make capture-replay` 回放上次原始采集。已完成台架准备的双系统开发板可用 `make Q8B_BACKEND=docker bench-preflight TRIAL_GOAL=setup` 并行核验差量包与板卡。已核实 C2 供电的台架用 [`bench-trial` 单轮回归](./docs/desktop-graphics-session.md#单轮回归与离线回放)完成打包、预检、引导、回收、验收和分段计时。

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

将 USB 环境纳入独立发布包可执行 `make Q8B_BACKEND=docker Q8B_USB_FASTBOOT=1 release`，正式 UFS 包位于 `out/release/radxa-q8b-macos-ufs/`。默认使用工程内的相对软链引用 `userdata-root.img`，携带到别处时加 `Q8B_COPY_USERDATA=1`。独立布局启动时按 F、设置 `ENTER_FASTBOOT.FLAG` 或达到失败计数阈值，会优先尝试 USB，加载失败时回退到 TCP4。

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
./unixnu build os-release qemu-smoke qemu-usb-boot qemu-fastboot --storage both --backend docker
./unixnu build rehearse-install --backend host
./unixnu build qemu-boot-health --storage both --backend docker
```

两项 UFS 安装演练均先核验发布目录 `./out/release/radxa-q8b-macos-ufs/`。可单跑 `./unixnu build verify-release --storage ufs --backend host` 核对 19 项摘要、实际 ESP 内容、救援组件、SHNGROOT 六项清单与 VerifiedRoot 策略、双份 GPT、EDL 写入范围及脚本。12,256 MiB 常驻镜像必须带齐[固定内存窗口的压缩器预算](./scripts/lib/display_log_decoder.py)。旧镜像缺少这些参数会在 XNU 早期分配内核虚拟地址时触发 panic。记录本次构建的 ESP、内核与根镜像三个摘要。

| 入口 | 实际操作 | 验收依据 |
| --- | --- | --- |
| [rehearse-install](./scripts/50-verify/rehearse-ufs-install.py) | 新建等容量稀疏文件，执行 7 条固定 LBA program，在稀疏盘内保存 ESP，翻转默认加载器首字节的一位并恢复 | 主备 GPT、两处日志头、APFS 有效区与 NXSB、ESP 和 SHNGROOT 回读通过。准备至少 18 GiB 临时空间。 |
| [qemu-ufs](./scripts/50-verify/verify-qemu-boot-health.py) | 同一份虚拟盘运行 16 个独立 QEMU 进程，使用包内真实 EFI 和模拟 XNU 回执 | 三次无回执后第 4 次进救援，恢复 ESP 后消费 10 份匹配回执，最后一次拒绝残留回执。 |
| [qemu-nvme](./scripts/50-verify/verify-qemu-nvme.py) | 三种容量与两种扇区大小，每组冷启动三次 | 校验命名空间和交权参数，第二轮接受回执，第三轮拒绝重放。 |
| [rehearse-esp-upgrade](./scripts/50-verify/rehearse-ufs-install.py) | 用两个完整发布包在稀疏盘安装 A，中断一次 ESP 写入、恢复 A，再完成 A → B → A | 每次完整切换回读 GPT、ESP、SHNGROOT，逐步复核含合成标记的整个 Data 窗口。 |

用 `UPGRADE_BASELINE=旧版目录 ./unixnu build rehearse-esp-upgrade --backend host` 复现同布局的两版切换。将 `UPGRADE_BASELINE` 指向本机保留且通过当前核验的旧包 A，`RESIDENT_RELEASE` 指向候选包 B。此路径限定为 ESP 更新，两版的 GPT v3 几何和根镜像必须一致，已安装的 Data 保留原有容器身份。实际文件权限、用户设置和登录需要在专用盘逐版验收。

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

正式内核在整块 QBH1 同步成功后经串口单向发送一次回执。上电前启动 [串口工具](./scripts/40-deploy/resident-uart-console.py)，收到健康回执后自动退出。需要装机交互时，`commissioning-esp` 用已验证发布包生成独立的 `./build/commissioning/bench-esp.img`，复用正式 ADT、根卷策略、签名组件及救援文件。专用内核和 `q8b-commission=1` 同时生效时，串口按本轮代号接收 `small`、`frame`、`key tab`、`click 960 540` 和 `restart` 等命令。预览图在会话结束时清理。重启时等待 GPU 交接和实际 UEFI 倒计时，随后按 F2 进入设置，选择重启到 EDL/9008。只在完成 I/O 且已回到固件或下载环境后冷断电。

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
read_ufs 4430080 1 store.bin
read_ufs 31237888 8192 logwin.bin
make verify-resident-capture READBACK_CAPTURE="$capture" CAPTURE_EXPECT=resume
```

GPT v3 首装完成时已有可挂载的 APFS，首启和后续冷启均为 `CAPTURE_EXPECT=resume`。第二次冷启后用新目录重做四段回读，运行 `make verify-resident-capture READBACK_CAPTURE=build/commissioning/readback-2 PREVIOUS_CAPTURE=build/commissioning/readback-1 CAPTURE_EXPECT=resume`。[回放工具](./scripts/50-verify/verify-resident-capture.py) 核对 EFI 计数、预引导参数、QBH1 代号、NXSB 校验和、容量、容器 UUID 及首块事务号。更换整份 ESP 后首轮单独核验。实体键鼠、登录及实际文件改写分别取证。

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
| `./specs/tla/` | [20 份 TLA+ 规约](./specs/tla/README.md)，覆盖分区、UFS 权属、NVMe 引导盘、Fastboot、临时启动、Data 续启、图形传输、内存试验、串口、DPU 直扫、异步翻页、无线与有线联网、VPU 编解码 | 是 |
| `./scripts/` | `mk_esp_image.py`、`mk_edl_bundle.py`、`stage_payload.py`、`verify_tla_conformance.py` 与 `q8b.sh` | 是 |
| `./docs/` | [硬件清单](./docs/hardware-inventory.md)、[架构说明](./docs/architecture.md)、[里程碑](./docs/milestones.md) | 是 |
| `./third_party/pins.json` | 锁定 `UniXNU`、`UniXNU-sheng` 和 LZ4 精确 commit | 是 |
| `./dl/` · `./build/` · `./out/` · `./backups/` | 外部输入缓存、构建中间产物、发布包与原始备份 | 忽略 |

## 容器边界说明

- **Docker 内完全自包含（`sdk-lite`）**：UEFI 探针/启动器编译、`DarwinBoot` 校验、ADT 生成、TrustCache 打包、`udif.py` 读取 DMG 生成 `userdata-root.img`、FAT32 `bps=512` `esp.img`、LUN 0 GPT + `rawprogram0.xml`/`patch0.xml`、QEMU AAVMF 启动烟雾测试、Java/TLC 模型检验、`edl-ng`。
- **Docker 内完全自包含（`full-xnu`）**：额外集成 `UniXNU/scripts/linux/setup-toolchain.py` 开源 Mach-O 交叉工具链（带 `__builtin_xnu_type_*` 的 clang、`ld64-956.6`、`mig`、`iig`、`lzfse`）用于从源码编译 XNU。
- **macOS 宿主机**负责准备 IPSW 磁盘镜像、保留属主的 APFS 制卷、板级 XNU 内核编译和挂载程序签名。Q8B 的板级构建脚本使用 Xcode SDK、`xcrun` 和 Homebrew LLVM。已验证的 Docker 链路从这些输入生成 ADT、QFB2、UEFI 与发布包。
- **USB 刷写**：macOS 下 Docker Desktop/OrbStack 不直通 USB，因此 `flash-edl` / `flash-fastboot` 在宿主机直接调用 `edl-ng` / `qdl` / `fastboot`（Linux 宿主机也可在容器内透传 USB）。

## 独占 UFS 的 GPT v3

下表为 LUN 0 的 4096 字节块，起止均包含。分区依据见[容量算法](./scripts/lib/ufs_layout.py)、[内核 GPT 校验](./board/drivers/ShengUfs/RootLayout.h)与[完整性模型](./specs/tla/UfsPartitionSafety.tla)。

| 区域 | LBA 范围 | 说明 |
| --- | --- | --- |
| 前端 1 MiB | 0–255 | 保护 MBR 和主 GPT 占 0–5，早期启动日志占 16–255 |
| `efi` | 256–131327 | 512 MiB，FAT32，逻辑扇区 512 B，UEFI 自动启动和 USB 救援 |
| `macos-system` | 131328–4430079 | 4,297,728 块 SHNGROOT 和末端 4 MiB 隔离带 |
| `macos-data` | 4430080–31237887 | 原生 Apple APFS。全长 26,807,808 个块，容器首块 NXSB 位于 4430080 |
| `q8b-log` | 31237888–31246079 | 32 MiB SHLOG001 与 QBH1。旧调试导出和快照区域已归 Data |
| 尾端 1 MiB | 31246080–31246335 | 备 GPT 位于最后 5 块 |

`macos-data` 使用标准 Apple APFS 类型 GUID `7C3457EF-0000-11AA-AA11-00306543ECAC`。分区和容器同为 109,804,781,568 字节。原有 820 个差分元数据块已归入 APFS。文件系统元数据和系统初始目录会占用部分容量。运行时由 [NativeUfsData](./board/drivers/ShengUfs/NativeUfsData.h) 将逻辑块直接映射至分区内的 4 KiB 块，写入采用 FUA，同步请求先排空在途 I/O，再刷新 UFS 缓存。

`./out/release/` 提供底层材料。首装计划 `rawprogram-install.xml` 包含稀疏 Data，`rawprogram0.xml` 省略 Data，`patch0.xml` 为空。请用 ZIP 或包内 `flash-edl.sh --install` 运行[安装器](./scripts/40-deploy/install-ufs.py)。它先使旧首块失效，逐段写入并回读 RAW，最后提交 NXSB，随后发布 EFI、备 GPT 和主 GPT。中断后可重新运行首装，复用已校验的系统段。

整盘首装走 EDL。板上 USB Fastboot 支持单个 EFI 文件救援。UEFI TCP4 的 `flash-fastboot.sh` 使用匹配版本的 512 MiB ESP 做分区救援，要求目标通过产品、GPT、LUN 0 与下载上限检查，且报告 `partition-type:macos-data: apfs`。常规更新使用上面的 ZIP 入口核对系统内容及 Data 身份。
