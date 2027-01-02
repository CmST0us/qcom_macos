# QcomMacos 安装通道与磁盘布局

## 当前实现

`./unixnu build release` 生成一份与盘容量无关的发行包。UFS LUN 0 与 J3 NVMe 共用 System、正式 EFI、分片表和板端 APFS 制卷环境。主机和 USB 介质的文件清单见 [README](../README.md#安装与更新)。系统与用户文件分区独立，完整首装重建目标盘，日常维护只写 EFI。

| 通道 | 首装 | 同版更新与修复 | 获取盘容量 |
| --- | --- | --- | --- |
| `cable` | EDL 准备引导，再经 USB Fastboot 写 System | 同一根线通过 EDL 写 EFI | Firehose |
| `edl` | 按分片比对并写入，支持同版 System 原位复用 | 核对双 GPT、制卷状态、System 和 Data 首块后写 EFI | Firehose |
| `tcp` | UEFI TCP4 接收 System，写入带首装入口的 EFI 和双 GPT | 板端核对相同范围并恢复正式 EFI | UEFI Block I/O |
| 离线 USB 盘 | 菜单 `3` 安装，制卷后选 `8` | 菜单 `4` 修复同版 EFI | UEFI Block I/O |

## USB-C 线刷

使用 `./unixnu install --storage ufs --transport cable` 或 `./unixnu install --storage nvme --transport cable` 预演。在安装包目录可直接运行 `python3 -I -B QcomMacos-Installer.zip install --storage ufs --transport cable`。安装电脑需提供 Android platform-tools 的 `fastboot`。**添加 `--yes` 会重建所选盘的分区和 Data**。

主机自动选择唯一的 9008 设备。`--location` 可指定 Mac 的 USB locationID 或 Linux 的 USB 端口。主机传输结束后继续供电，等待板端收尾和自动启动。[128 GB UFS 实测](./milestones.md#ufs-正式-usb-c-线刷) 使用原始 System 线刷。通用安装包在主机上直接按需解码 XZ，再交给同一套 Fastboot 写入服务。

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

[独立 ZIP](../scripts/lib/storage_kit.py) 与 [unixnu](../scripts/lib/build_cli.py) 共用参数解析。默认预演。显式选择 `--transport tcp` 或提供 `--tcp BOARD_IP` 后使用网络，USB 口可由 `--location` 指定。安装通道由发布包 `transports` 和板端实际设备能力共同决定。

| 用途 | 示例 |
| --- | --- |
| 本地布局预览 | `./unixnu layout --storage ufs --disk 4096:67108864` |
| UEFI Shell 识盘 | `QcomMacos-Installer.efi ufs` 或 `QcomMacos-Installer.efi nvme` |
| 有线首装预演 | `./unixnu install --storage ufs --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT` |
| EFI 更新预演 | `./unixnu update --storage nvme --transport edl` |
| EFI 修复预演 | `./unixnu repair --storage ufs --transport cable` |

[双介质 TCP4 操作步骤](./recovery.md#有线安装与更新)包括 Shell 与菜单两种入口。每次执行从本次探测结果生成计划，介质、几何、指纹和模式都参与计算。首装在 System 就绪后交由独立 Recovery 执行 `newfs_apfs`、恢复初始模板和首次建账准备。保留 EFI 与 System 仅清空 Data 时，从选中盘自己的 ESP 运行[单文件重置程序](./recovery.md#单文件重置-data)。

### 恢复出厂设置

`./unixnu reset --storage ufs` 和 `./unixnu reset --storage nvme` 使用 V2 模式 4。加 `--yes` 后，主机通过 EDL 或独立 TCP4 接收器核对现有单槽布局、空事务页、同版 System 和 APFS 容器头，只向 ESP 写入本版引导和 `CABLE.RDY`。目标盘重启后由 Recovery 快速格式化 Data，清除账户和个人文件并自动收尾。旧 J3 V1 与菜单 6 均拒绝此模式。保留原 EFI 时可用 `./unixnu installer export reset` 后在本机 ESP 运行工具。

## 改造前的审查基线

以下为旧版固定容量包与 J3 V1 协议的历史结论，当前操作以本文前半部分和随包清单为准。

下列通道、固定容量与对照数据记录 2027-01-01 提交 `5731555` 的行为，供追溯原约束。

| 目标 | UEFI TCP4 有线安装 | EDL |
| --- | --- | --- |
| UFS LUN 0 | `prepare`、`install` 和 `update` 拒绝该组合。固件安装器只识别 J3 | 已在原板容量完成首装和更新 |
| J3 NVMe | SN530 512 GB 已完成首装和保留 Data 的更新 | 主机已有实现，目标 Firehose 的 NVMe 能力待实板确认 |

在 `5731555` 上，`./unixnu install --storage ufs --transport tcp --commands` 和对应的 `update` 曾返回 2。旧版两种操作、两种介质和两种通道共 8 种命令组合，6 种能展开。现行版本的[选项解析](../scripts/lib/install_options.py)允许两种介质使用 TCP4，主机根据板端探测值生成[通用安装计划](../scripts/lib/storage_plan.py)。

### 有线安装器为何只接了 NVMe

- [TCP4 收发](../firmware/installer/nvme_tcp.c)只管理网卡、地址、超时和字节流。[块读写](../firmware/installer/nvme_install.c)使用 UEFI Block I/O。两种接口可分别复用。UEFI 规范分别定义了 [TCP4](https://uefi.org/specs/UEFI/2.11/28_Network_Protocols_TCP_IP_and_Configuration.html) 和 [Block I/O](https://uefi.org/specs/UEFI/2.11/13_Protocols_Media_Access.html)。
- 固件 `run()` 在解析操作前就调用 `identify()`，只接受唯一的 J3 NVMe 命名空间。[控制器探测](../firmware/installer/nvme_probe.h)及指纹依赖 NVMe 设备路径、NSID 和控制器身份。[主机](../scripts/lib/storage_tcp.py)读取板端指纹后直接构造 `NvmeLayout`。
- [主机清单](../scripts/lib/storage_plan.py)和[板端校验](../firmware/installer/nvme_plan.h)使用 `Q8BNVI01`。清单头有几何和指纹，缺少显式介质类型、布局版本。8 MiB 分片、8192 条上限和固件暂存的 64 段 EFI 加两份 GPT 属于这一版协议的约定。
- 有线安装端口为 `54572`。[TCP Fastboot](../firmware/fastboot/fb_tcp.c) 使用 `5554` 和另一套握手。[救援入口](../firmware/loader/qcom_macos_start.c)只允许 UFS 转入 TCP Fastboot，NVMe 走 USB。即使共用网络代码，两套命令的目标验证和写入权限仍须各自核对。

### 固定容量如何影响 UFS

基线 UFS 独占布局只接受 **31,246,336 个 4096 字节块**，共 127,984,992,256 字节。相同标称容量的另一颗 UFS 也可能有不同的 LUN 0 块数。

| 环节 | 固定值或假设 | 修改时要同时覆盖 |
| --- | --- | --- |
| 发布和制卷 | [FULL](../scripts/lib/ufs_layout.py) 绑定整盘块数。[板型适配](../scripts/lib/board_config.py)在 UFS 打包时注入该几何 | [生成器](../scripts/lib/mk_edl_bundle.py)、[安装 ZIP](../scripts/30-storage/build-install-kit.py)、[安装器](../scripts/40-deploy/install-ufs.py)和[发布校验](../scripts/50-verify/verify-resident-release.py)一起绑定 GPT、XML、清单、稀疏 Data |
| EDL | [Firehose](../scripts/lib/qcom_macos_edl.py)已读取 `total_blocks`，随后强制等于独立常量 `TOTAL`。越界检查也使用该值 | 以本次只读探测的身份、LUN 和实际几何约束每次 I/O，发现变化立即停止 |
| UEFI | [父盘校验](../firmware/loader/boot_log_reader.h)先核对固定整盘容量，再计算分区边界。[探针](../firmware/probe/radxa_q8b_ufs_probe.c)也用固定末 LBA 识别目标 | 原厂私有路径可能缺少标准 UFS 节点。空盘还没有 GPT，需从板级控制器路径和 LUN 身份独立证明目标 |
| XNU | [RootLayout](../board/drivers/ShengUfs/RootLayout.h)固定备表位置、Data 长度、日志首块。[驱动](../board/drivers/ShengUfs/NativeUfs.cpp)用 [READ CAPACITY](../board/drivers/ShengUfs/QcomMacosSnapshotWindow.h)比对固定值 | 先读取容量，再复算主备表边界。原生 APFS 的 NXSB 块数必须等于 Data 实际长度。旧双系统快照继续使用专属物理窗口 |
| 回执和救援 | [QcomMacosStart](../firmware/loader/qcom_macos_start.c)接受 UFS 原生回执时比较固定日志首块 `31237888`。[TCP Fastboot](../firmware/fastboot/fb_storage.c)按旧几何授权，[USB 救援](../firmware/fastboot/usb/esp.c)固定查找 `sda1` 并核对分区身份 | 以本轮已验证的整盘、ESP 和日志窗口为准，错盘及旧位置的回执均拒绝。文件系统候选有歧义时停止写入 |
| 模型和测试 | [UfsPartitionSafety](../specs/tla/UfsPartitionSafety.tla)、[NativeApfsIO](../specs/tla/NativeApfsIO.tla)、[源码一致性检查](../scripts/lib/verify_tla_conformance.py)含当前实盘数字 | 保留原盘作为已知答案，增加不同容量、尾部对齐及故障模型，校验公式和事务顺序 |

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

## 动态分区与安装顺序

[目标几何](../scripts/lib/storage_geometry.py) 根据实盘推导起止位置，按 4 KiB 计算分区，再转换为设备的原生 LBA。UFS 的 LUN 0 使用 4096 B 逻辑块，J3 支持 512 B 或 4096 B。末尾向下对齐 MiB，保留 1 MiB 尾区及 32 MiB 日志。备 GPT 表头紧贴物理末扇区。Data 从 System 末尾的隔离带后延伸到日志起点。

[主机计划](../scripts/lib/storage_plan.py) 统一描述 EDL 与 TCP4 的部署意图。首装从同一份 `SYSTEM.IDX` 得到 2,099 个 System 记录，然后准备一页 4 KiB 的交接区，最后提交 64 个 EFI 记录和备、主 GPT。更新与修复先校验两份 GPT 和 2,099 个 System 记录，写区只有 EFI。两种操作都按原生 LBA 对照回读结果。EDL 可以在盘上系统逐片一致时使用单独的 ZIP 重装。

[EDL 执行器](../scripts/lib/storage_edl.py) 根据 [Firehose 识别结果](../scripts/lib/storage_firehose.py) 选择目标，合并连续的同类记录以减少 USB 调用。[UEFI TCP4](../scripts/lib/storage_tcp.py) 在端口 54572 上使用 `Q8BINS02`，由板端按需请求差异分片。收到最终授权后，固件即使发现网络断开也可完成已缓冲的 EFI 和 GPT 写回。旧 `Q8BNVI01` 的 J3 预制卷语义保留在兼容入口。

[首装交接](../scripts/lib/install_boot.py) 在构建时提取与干净 ESP 的 FAT 扇区差异，供独立安装器在临时目录按操作组合。各通道共用同一份正式内核、驱动和板端制卷程序。System 源使用 64 MiB 独立 XZ 帧，实际使用的每个 8 MiB 分片（末片 4 MiB）均按固定索引校验。

## 验收范围

- 版本与发布物按 [release 构建图](./architecture.md#从目标到交付件) 生成。Installer 包含 EFI、板端制卷环境和制盘程序，按需组合三类 USB 镜像。归档 XML 只用于已有固定版物料。详见[本轮交付和验证记录](./milestones.md#qcommacos-installer-统一交付)。
- [QEMU 有线安装](../scripts/50-verify/verify-qemu-nvme-installer.py) 在 4 KiB 虚拟块设备上模拟 UFS，在 512 B 虚拟盘上模拟 NVMe，检查首装、更新、修复、重置交接、身份错配和落盘范围。真实 UFS 控制器的识别、刷新和断电冷启动需单独取证。
- 硬件进度见[安装与恢复路线图](./storage-roadmap.html)。原 UFS 的 USB 线刷与桥接 SN530 的旧版 TCP4 安装均有历史真机记录。新容量 UFS、V2 有线实盘、J3 直连 Firehose 和实体双盘交叉启动列入待验。
