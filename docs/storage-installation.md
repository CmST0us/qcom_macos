# QcomMacos 安装通道与磁盘布局

## 当前实现

在安装电脑上进入 `QcomMacos-Installer.pyz` 所在目录，运行 `python3 -I -B QcomMacos-Installer.pyz` 打开中文向导，选择在线获取或使用本地系统。UFS LUN 0 与 J3 NVMe 共用 System、正式 EFI、分片表和板端 APFS 制卷环境。完整首装重建目标盘，日常更新和修复只写 EFI。

默认[发布目录](../README.md#发布目录与系统内容)只有安装器、`release.json` 和 `SHA256SUMS`。安装器内置板端启动与恢复组件和 `SYSTEM.IDX`。原始 `userdata-root.img` 由 OS、SystemOS、App 三份镜像及其校验表组成，写入 `macos-system`。个人 APFS Data 在独立的 `macos-data` 分区创建。

`install` 和[制作完整盘](./recovery.md#制作和启动维护盘)都可复用同版缓存。`--source` 或 `--media` 指定系统来源，`--transport` 选择主机向目标盘写入的通道。

| 来源参数 | 适用范围 |
| --- | --- |
| `--source apple` | 从 Apple `26C5035r` IPSW 按 Range 读取三个系统成员，约 13.92 GB |
| `--source URL` | 仅接受同版 Apple 官方 IPSW 的 HTTPS 地址 |
| `--media LOCAL` | 本地 IPSW、三份已展开的 DMG 所在目录或同版原始 `.img` |
| `--source installed` | EDL 首装（`install --transport edl`）专用，复用目标盘上完整匹配的同版 System，仍会重建分区并清空 Data |

可用 `download` [提前准备系统](../README.md#获取和复用系统)。本版 IPSW 的两份 `.dmg.aea` 由安装器内置的 `ipsw` 展开，处理本地文件时也可能联网。完全离线时使用已展开的 DMG 目录或准备好的原始镜像。同版更新、重置、修复、导出工具及制作修复盘或联网盘均无需重新下载系统。

当 `install` 使用安装器管理的镜像时，主机传输成功后会显示镜像路径和大小。板端可以在此时继续制卷和重启。交互终端会单独询问是否清理，输入 `y` 删除当前缓存文件，按回车保留。非交互运行会打印路径并保留缓存。传输失败或取消时，保留原文件供重试。

| 通道 | 首装 | 同版更新与修复 | 获取盘容量 |
| --- | --- | --- | --- |
| `cable` | EDL 准备引导，再经 USB Fastboot 写 System | 同一根线通过 EDL 写 EFI | Firehose |
| `edl` | 按分片比对并写入，支持同版 System 原位复用 | 核对双 GPT、制卷状态、System 和 Data 首块后写 EFI | Firehose |
| `tcp` | UEFI TCP4 接收 System，写入带首装入口的 EFI 和双 GPT | 板端核对相同范围并恢复正式 EFI | UEFI Block I/O |
| 离线 USB 盘 | 菜单 `3` 安装，制卷后选 `8` | 菜单 `4` 修复同版 EFI | UEFI Block I/O |

## USB-C 线刷

在主机应用所在目录运行 `python3 -I -B QcomMacos-Installer.pyz install --storage ufs --transport cable` 预演。J3 改用 `--storage nvme`。在源码目录可用 `./unixnu install --storage ufs --transport cable` 预演。Apple Silicon Mac 和 Linux 主机会从 `.pyz` 取出对应架构的 `edl-ng` 和 `fastboot`。传输中断后，安装器复用同一个 `fastboot`，按照板端确认的分片位置续传。**添加 `--yes` 会重建所选盘的分区和 Data**。

新板首装时，中文向导先在主机准备并校验系统，完成后再提示连接下载口并进入 EDL/9008。使用命令行可提前执行 `download`。主机自动选择唯一的 9008 设备。`--location` 可指定 Mac 的 USB locationID 或 Linux 的 USB 端口。主机传输结束后继续供电，等待板端收尾和自动启动。[128 GB UFS 实测](./milestones.md#ufs-正式-usb-c-线刷)使用原始 System 线刷。安装器从选定的系统来源读取分片，交给同一套 Fastboot 写入服务。

### 厂商内存引导

Qualcomm 的 [qdl ks](https://github.com/qualcomm/qdl/blob/master/docs/kickstart.md) 根据设备发起的 Sahara 请求发送相应映像。USB 模式要求 qdl 2.9 或以上。独立 [Fastboot EFI](https://github.com/qualcomm/fastboot.efi) 使用 UEFI Boot Services，需要固件完成 DDR 初始化和应用交接。[Q8B 公开固件](https://dl.radxa.com/dragon/q8b/images/)提供常规 Firehose，尚未找到适配 Q8B 的 USB flashless 启动包。

取得厂商物料后，在包旁按[主机映射格式](../scripts/lib/ram_boot.py)生成本地 JSON。顶层字段为 `board=Q8B`、`soc=SC8280XP`、`boot=flashless`、厂商版本 `bsp` 和数组 `images`。每项填写由厂商定义的数字 `id`、相对路径 `path`、`sha256` 和 `role`。前级用 `firmware`。交付载荷二选一，由前级请求 `efi`（路径固定为 `RadxaQ8BRamFastboot.efi`），或使用含该应用的厂商成品 `package`，额外填写打包回执里的 `application_sha256`。主机按指定的映像校验摘要，板级启动策略由原厂固件执行。

每次 `qdl ks` 对应一个 `stage`。同一次连接内请求多个映像时均使用默认值 1。厂商要求引导前级传输完成后重新枚举时，下一次调用的映像填 `stage=2`，此后依次递增。主机逐阶段检查板端请求和接收结果，等待同端口出现新的 9008 实例。最终以独立的 Fastboot 握手为准。若发行版的 qdl 在 macOS 上因重复 LC_RPATH 无法启动，可在 [qdl v2.9.1 源码](https://github.com/qualcomm/qdl/tree/v2.9.1)目录执行 `meson setup build -Dzip-container=disabled -Dtests=disabled -Dnbdkit=disabled` 和 `ninja -C build qdl`，用 `QDL_BIN` 指向该程序。

只需引导和读盘时，构建应用后按起点选择一条 `ram-boot` 命令。厂商包配合 `--ram-manifest` 使用。已用 UEFI 运行独立应用的设备使用 `--attach`。可省略 `--storage` 只检查握手。需要指定 EDL 口时将 `--location` 与清单一起使用。

```sh
./unixnu build ram-fastboot --backend host
./unixnu ram-boot --ram-manifest vendor/ram.json --storage nvme --yes
./unixnu ram-boot --attach --storage nvme --yes
```

### USB 交接与写入顺序

1. 主机在 ESP 副本加入 `CABLE.EFI`、`CABLE.IDX` 和本次会话标识 `CABLE.ID`。常驻 Fastboot 位于该镜像内。正式 `cable` 通道由 Firehose 识别目标盘，按实盘几何处理事务页、ESP 和主备 GPT。
2. 可选的 `ram-fastboot` 通道另外包含 `RAMFB.EFI`，由[独立应用](../firmware/fastboot/ram_install.c)处理引导写入。主机识别 `18d1:d00d` 和 `Q8B-mode=ram`，发送选盘命令、含目标指纹的 `q8b-plan` 和 64 个 8 MiB EFI 分片。板端先暂存首片，写入其余分片后再提交首片和双 GPT。
3. 重启后 QcomMacosStart 看到 IDX 就启动常驻 USB Fastboot，枚举为 `18d1:4ee0`。主机核对 `Q8B-mode=cable`、会话标识和存储类型，发送 2099 块，末块 4 MiB。板端逐块核对序号、长度和摘要，只向同盘 System 写入。最后同步后将 IDX 改名为 RDY。传输中 USB 路径改变时，主机重新识别设备，核对 EFI 阶段的盘指纹或 System 阶段的会话标识，从板端报告的 `Q8B-next` 继续。进度只在本次运行中有效。重新发起完整首装需要重新指定目标并确认覆盖。
4. QcomMacosStart 看到 RDY 后从同盘启动 Recovery。板端快速创建 Data，重启后自动核对 READY 并完成 Finish。已消费的标志只允许收尾，清除后进入常驻系统。若在 PREPARED 时断电，自动流程停止，重新首装需再次明确清盘。
5. 主机命令成功表示已发送 System 并请求重启。正式流程使用 USB-C、HDMI 和实体键鼠。串口仅供可选的被动观察。系统在板端启动设置助理，用户自行建账和登录。

**救援和中断恢复。** 按 F 进入常驻 USB 文件救援。若安装中断并需要重新首装，进入原厂 EDL 并重新执行对应的首装命令。只有显式选择独立 EFI 的开发镜像才提供 R 和 `EFI/Q8B/RAMFB.EFI` 重装入口。

**识盘失败**。若主机收到 `50331650`，说明已连上 Firehose，但它无法打开目标 NVMe。实测 SN530 经过 ASM1182 时，UEFI 可以读盘，Firehose 无法读取首扇区。瑞莎的 [NVMe 线刷说明](https://docs.radxa.com/dragon/q8b/getting-started/install-system/usb-system/usb-nvme)指定靠近 microSD 的 M.2 插槽。直连 J3 的结果待实测。保留交换桥时可使用已运行的 RAM Fastboot 或已有的 UEFI TCP4 安装路径。见[桥接实测](./milestones.md#桥接-nvme-的-edl-探测)。

## 通用首装与同版维护

[主机安装器](../scripts/lib/storage_kit.py)与源码目录的 [unixnu](../scripts/lib/build_cli.py) 共用安装参数。命令行默认在本地预演，不联网、不写盘。加 `--yes` 执行时，`--transport tcp` 或 `--tcp BOARD_IP` 选择有线网络通道，`--location` 指定 USB 口。安装通道由发布包 `transports` 和板端实际设备能力共同决定。

| 用途 | 示例 |
| --- | --- |
| 在源码目录预览布局 | `./unixnu layout --storage ufs --disk 4096:67108864` |
| 从本地 DMG 目录线刷预演 | `python3 -I -B QcomMacos-Installer.pyz install --storage ufs --transport cable --media ./DMG` |
| EDL 首装预演，复用盘内同版系统 | `python3 -I -B QcomMacos-Installer.pyz install --storage ufs --transport edl --source installed` |
| UEFI Shell 识盘 | `QcomMacos-Installer.efi ufs` 或 `QcomMacos-Installer.efi nvme` |
| 有线首装预演 | `python3 -I -B QcomMacos-Installer.pyz install --storage ufs --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT` |
| EFI 更新预演 | `python3 -I -B QcomMacos-Installer.pyz update --storage nvme --transport edl` |
| EFI 修复预演 | `python3 -I -B QcomMacos-Installer.pyz repair --storage ufs --transport cable` |

[双介质 TCP4 操作步骤](./recovery.md#有线安装与更新)包括 Shell 与菜单两种入口。每次执行从本次探测结果生成计划，介质、几何、指纹和模式都参与计算。首装在 System 就绪后交由独立 Recovery 执行 `newfs_apfs`、恢复初始模板和首次建账准备。保留 EFI 与 System 仅清空 Data 时，从选中盘自己的 ESP 运行[单文件重置程序](./recovery.md#单文件重置-data)。

### 恢复出厂设置

用 `python3 -I -B QcomMacos-Installer.pyz reset --storage ufs` 预演重置（V2 模式 4），J3 改用 `--storage nvme`。加 `--yes` 后，主机通过 EDL 或独立 TCP4 接收器核对现有单槽布局、空事务页、同版 System 和 APFS 容器头，只向 ESP 写入本版引导和 `CABLE.RDY`。目标盘重启后由 Recovery 快速格式化 Data，清除账户和个人文件并自动收尾。TCP4 重置从 UEFI Shell 运行接收器命令 `reset`，维护菜单 `6` 用于更新和修复。保留原 EFI 时，用 `python3 -I -B QcomMacos-Installer.pyz export reset` 导出工具，在目标盘自己的 ESP 上运行。

## 动态分区与安装顺序

[目标几何](../scripts/lib/storage_geometry.py) 根据实盘推导起止位置，按 4 KiB 计算分区，再转换为设备的原生 LBA。UFS 的 LUN 0 使用 4096 B 逻辑块，J3 支持 512 B 或 4096 B。末尾向下对齐 MiB，保留 1 MiB 尾区及 32 MiB 日志。备 GPT 表头紧贴物理末扇区。Data 从 System 末尾的隔离带后延伸到日志起点。

[主机计划](../scripts/lib/storage_plan.py) 统一描述 EDL 与 TCP4 的部署意图。首装从同一份 `SYSTEM.IDX` 得到 2,099 个 System 记录，然后准备一页 4 KiB 的交接区，最后提交 64 个 EFI 记录和备、主 GPT。更新与修复先校验两份 GPT 和 2,099 个 System 记录，写区只有 EFI。两种操作都按原生 LBA 对照回读结果。EDL 选择 `--source installed` 时，全部系统分片须与索引一致。

[EDL 执行器](../scripts/lib/storage_edl.py) 根据 [Firehose 识别结果](../scripts/lib/storage_firehose.py) 选择目标，合并连续的同类记录以减少 USB 调用。[UEFI TCP4](../scripts/lib/storage_tcp.py) 在端口 54572 上使用 `Q8BINS02`，由板端按需请求差异分片。收到最终授权后，固件即使发现网络断开也可完成已缓冲的 EFI 和 GPT 写回。[TCP Fastboot](../firmware/fastboot/fb_tcp.c) 使用独立的 `5554` 端口和握手协议。

[首装交接](../scripts/lib/install_boot.py) 在构建时提取与干净 ESP 的 FAT 扇区差异，供独立安装器在临时目录按操作组合。各通道共用同一份正式内核、驱动和板端制卷程序。无论系统来源如何，每个 8 MiB 分片（末片 4 MiB）均按固定索引校验。

## 验收范围

- 版本与发布物按 [release 构建图](./architecture.md#从目标到交付件) 生成。Installer 包含 EFI、板端制卷环境和制盘程序，按需组合三类 USB 镜像。详见[历史交付和验证记录](./milestones.md#qcommacos-installer-统一交付)。
- [QEMU 有线安装](../scripts/50-verify/verify-qemu-nvme-installer.py) 在 4 KiB 虚拟块设备上模拟 UFS，在 512 B 虚拟盘上模拟 NVMe，检查首装、更新、修复、重置交接、身份错配和落盘范围。真实 UFS 控制器的识别、刷新和断电冷启动需单独取证。
- 硬件进度见[安装与恢复路线图](./storage-roadmap.html)。历史真机记录覆盖原 UFS 的 USB 线刷与桥接 SN530 的 TCP4 安装。新容量 UFS、V2 有线实盘、J3 直连 Firehose 和实体双盘交叉启动列入待验。

## 历史实测

以下结果来自 2027-01-01 的提交 `5731555`，用于对照动态分区改造前后的行为。当时 UFS LUN 0 为 31,246,336 个 4096 字节块，共 127,984,992,256 字节。原容量 UFS 经 EDL 完成首装和更新，J3 的 SN530 512 GB 经 UEFI TCP4 完成首装和保留 Data 的更新。

当时两种操作、两种介质和两种通道共 8 种命令组合，6 种能展开。UFS 经 TCP4 的 `install` 和 `update` 都返回 2。当前两种介质的通道与写入范围见[当前实现](#当前实现)。

### 容量对照结果

在宿主上用 Python 的 `Layout` 与 `NvmeLayout` 分别生成主备 GPT。每组使用相同的 4096 字节逻辑扇区及分区范围，保留各自的整盘 GUID 和设备路径。把两份表送入[引导器模拟设备](../firmware/loader/test_boot_log_reader.c)的 `read_boot_log()`，另用开启 ASan 和 UBSan 的 [XNU 布局解析器](../board/drivers/ShengUfs/RootLayout.h)核对 UFS 的 `matches()` 和 NVMe 的 `readNvmeGpt()`。EDL 一列是模拟 Firehose 的 `storage_info` 送入 `_storage()` 的结果。

| 合成容量 | UFS EDL | UFS 自动引导 | UFS 内核布局 | 同容量 NVMe 引导与内核布局 |
| --- | --- | --- | --- | --- |
| 64 GiB | 拒绝 | 拒绝 | 拒绝 | 通过 |
| 原盘减 1 MiB | 拒绝 | 拒绝 | 拒绝 | 通过 |
| 原盘 31,246,336 块 | 通过 | 通过 | 通过 | 通过 |
| 原盘加 1 MiB | 拒绝 | 拒绝 | 拒绝 | 通过 |
| 256 GiB | 拒绝 | 拒绝 | 拒绝 | 通过 |
| 512 GiB | 拒绝 | 拒绝 | 拒绝 | 通过 |

五组 UFS 拒绝都停在 `stage=geometry`，两份 GPT 的读取次数为零。原盘 Data 为 109,804,781,568 字节。减、加 1 MiB 时，Data 分别为 109,803,732,992 和 109,805,830,144 字节。仅增减 1 个 4096 字节块还会触发主机 `Layout` 的整 MiB 对齐检查。

NVMe 另测了 4Kn 的 16 TiB 与 16 TiB 加 1 MiB 两个边界。两者均通过主机 TCP 目标解析和 GPT 自校验，XNU 只接受前者。该对照验证几何检查，实际可安装容量还受制卷工具、驱动和传输通道限制。
