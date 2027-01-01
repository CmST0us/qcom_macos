# Q8B 安装通道与磁盘布局审查

## USB-C 线刷

`./unixnu build cable-release --storage both` 生成独立 ARM64 EFI、通用 ESP、原始 System 和内嵌分片索引的 Recovery。Mac 或 Linux 主机需要 mtools 和 Android platform-tools。首装只选择一块盘，`--storage nvme` 对应 J3，`--storage ufs` 对应 LUN 0。安装命令默认预演，**加 `--yes` 会覆盖所选盘的分区和全部用户数据**。正式的无串口、空盘实机全程仍待验收。

| 当前起点 | 使用的命令 | 必要条件 |
| --- | --- | --- |
| 原厂 EDL 9008，内存引导 | `./unixnu install --storage nvme --transport ram-fastboot --ram-manifest vendor/ram.json` | 厂商前级和镜像映射，目前缺失。路径为示意 |
| 已运行 Q8BRamFastboot.efi | `./unixnu install --storage nvme --transport ram-fastboot` | 原厂 UEFI 已执行独立应用，或从线刷版 ESP 按 R 进入 |
| 原厂 EDL 9008，先写 ESP | `./unixnu install --storage nvme --transport cable` | Firehose 可以打开目标存储。桥接 SN530 不满足 |

当前[真机记录](./milestones.md#原生-usb-ram-fastboot)覆盖从已有 ESP 启动独立 EFI、USB 识盘及在内存接收首片。对已有文件的设备，可在原厂 UEFI 的 Boot From File 选择 `EFI/Q8B/RAMFB.EFI`。全新空盘需要表中的 EDL 启动条件之一，或用外部介质启动独立 EFI。

### 厂商内存引导

Qualcomm 的 [qdl ks](https://github.com/qualcomm/qdl/blob/master/docs/kickstart.md) 根据设备发起的 Sahara 请求发送相应映像。USB 模式要求 qdl 2.9 或以上。独立 [Fastboot EFI](https://github.com/qualcomm/fastboot.efi) 使用 UEFI Boot Services，需要固件完成 DDR 初始化和应用交接。[Q8B 公开固件](https://dl.radxa.com/dragon/q8b/images/)提供常规 Firehose，尚未找到适配 Q8B 的 USB flashless 启动包。

取得厂商物料后，在包旁按[主机映射格式](../scripts/lib/ram_boot.py)生成本地 JSON。顶层字段为 `board=Q8B`、`soc=SC8280XP`、`boot=flashless`、厂商版本 `bsp` 和数组 `images`。每项填写由厂商定义的数字 `id`、相对路径 `path`、`sha256` 和 `role`。前级用 `firmware`。交付载荷二选一，由前级请求 `efi`（路径固定为 `Q8BRamFastboot.efi`），或使用含该应用的厂商成品 `package`，额外填写打包回执里的 `application_sha256`。主机按指定的映像校验摘要，板级启动策略由原厂固件执行。

每次 `qdl ks` 对应一个 `stage`。同一次连接内请求多个映像时均使用默认值 1。厂商要求引导前级传输完成后重新枚举时，下一次调用的映像填 `stage=2`，此后依次递增。主机逐阶段检查板端请求和接收结果，等待同端口出现新的 9008 实例。最终以独立的 Fastboot 握手为准。若发行版的 qdl 在 macOS 上因重复 LC_RPATH 无法启动，可在 [qdl v2.9.1 源码](https://github.com/qualcomm/qdl/tree/v2.9.1)目录执行 `meson setup build -Dzip-container=disabled -Dtests=disabled -Dnbdkit=disabled` 和 `ninja -C build qdl`，用 `QDL_BIN` 指向该程序。

只需引导和读盘时，构建应用后按起点选择一条 `ram-boot` 命令。厂商包配合 `--ram-manifest` 使用。已用 UEFI 运行独立应用的设备使用 `--attach`。可省略 `--storage` 只检查握手。需要指定 EDL 口时将 `--location` 与清单一起使用。

```sh
./unixnu build ram-fastboot --backend host
./unixnu ram-boot --ram-manifest vendor/ram.json --storage nvme --yes
./unixnu ram-boot --attach --storage nvme --yes
```

### USB 交接与写入顺序

1. 主机在 ESP 副本加入 `CABLE.EFI`、`CABLE.IDX`、本次会话标识 `CABLE.ID` 和重装应用 `RAMFB.EFI`。RAM 模式使用高通 USB Device 协议，枚举为 `18d1:d00d`。主机确认 `Q8B-mode=ram`，发送 `oem select nvme` 或 `oem select ufs`，读取实际盘型和容量。手动列盘用 `fastboot oem storage-list`，等待时按 Q 退出。
2. [板端应用](../firmware/fastboot/ram_install.c)复用 Recovery 的物理盘识别和 GPT v3 生成器。主机发送的 `q8b-plan` 含 `Q8BRAM01`、32 字节目标指纹和 64 个 EFI 分片摘要。每块 8 MiB，目标名从 `q8b-esp-00` 至 `q8b-esp-63`。首块暂存在 RAM。其余块写入并回读后，清理 System 保护区内的一页旧事务，写入首块、备 GPT、主 GPT。Firehose 模式由主机完成引导分区和双 GPT 发布。
3. 重启后 Q8BStart 看到 IDX 就启动常驻 USB Fastboot，枚举为 `18d1:4ee0`。主机核对 `Q8B-mode=cable`、会话标识和存储类型，发送 2099 块，末块 4 MiB。板端逐块核对序号、长度和摘要，只向同盘 System 写入。最后同步后将 IDX 改名为 RDY。传输中 USB 路径改变时，主机重新识别设备，核对 EFI 阶段的盘指纹或 System 阶段的会话标识，从板端报告的 `Q8B-next` 继续。进度只在本次运行中有效。重新发起完整首装需要重新指定目标并确认覆盖。
4. Q8BStart 看到 RDY 后从同盘启动 Recovery。板端快速创建 Data，重启后自动核对 READY 并完成 Finish。已消费的标志只允许收尾，清除后进入常驻系统。若在 PREPARED 时断电，自动流程停止，重新首装需再次明确清盘。
5. 主机命令成功表示已发送 System 并请求重启。正式验收从断电状态开始，物理拔掉调试串口，全程通过 USB-C 线刷、HDMI 和实体键鼠操作。主机记录 9008、引导方式、Fastboot 重连和分片完成。板端自动制卷和重启，进入 Apple 设置助理，建账并登录桌面。

安装后，按 F 进入常驻文件救援，按 R 进入 USB 重装服务。也可在原厂 Boot From File 中选择 EFI 分区的 `EFI/Q8B/RAMFB.EFI`。独立应用与日常救援分别报告 `ram`、`rescue`，选择重装入口本身只等待主机操作。

**安装中断**。如果主机退出后板端仍在等待 System，重新安装时可从原厂 UEFI 的 Boot From File 选择 `EFI/Q8B/RAMFB.EFI`，再用 `--transport ram-fastboot` 明确发起一次新安装。此时原盘须已完成 EFI 和双 GPT 的发布。尚未完成该步骤时，使用最初的引导入口。

**识盘失败**。若主机收到 `50331650`，说明已连上 Firehose，但它无法打开目标 NVMe。实测 SN530 经过 ASM1182 时，UEFI 可以读盘，Firehose 无法读取首扇区。瑞莎的 [NVMe 线刷说明](https://docs.radxa.com/dragon/q8b/getting-started/install-system/usb-system/usb-nvme)指定靠近 microSD 的 M.2 插槽。直连 J3 的结果待实测。保留交换桥时可使用已运行的 RAM Fastboot 或已有的 UEFI TCP4 安装路径。见[桥接实测](./milestones.md#桥接-nvme-的-edl-探测)。

## 当前实现

用 `./unixnu build recovery-media recovery-rescue --storage both --backend host` 构建一套通用单槽离线盘。开机从外部介质进入 [Recovery](./recovery.md)，在板端选择 J3 NVMe 或 UFS LUN 0。两者共用 System、正式 ESP 和板端 APFS 工具。实际支持范围见介质清单的 `installation_target`。

- [UEFI](../firmware/recovery/layout.h)、[Q8BStart](../firmware/loader/boot_log_reader.h)、[ShengUfs](../board/drivers/ShengUfs/RootLayout.h) 和 [Fastboot](../firmware/fastboot/fb_storage.c) 按盘容量处理 GPT v3。仅将分区末端向下对齐到 MiB，备 GPT 表头使用物理末 LBA。UFS 使用 4 KiB 扇区，末 LBA 上限为 `0xffffffff`。
- 新卷由独立 XNU 执行快速格式化。J3 已通过[实盘重建和 FINISH](./milestones.md#j3-的-apfs-快速格式化)。外部 USB 首装、双盘交互和不同容量的 UFS 仍待实机验收。
- 有线 TCP4 安装器和双槽维护当前面向 J3。原 UFS EDL 发布包仍绑定 31,246,336 个块。通用离线盘直接读写目标的 UEFI Block I/O。

## 改造前的审查基线

下列通道、固定容量与对照数据记录 2027-01-01 提交 `5731555` 的行为，供追溯原约束。

| 目标 | UEFI TCP4 有线安装 | EDL |
| --- | --- | --- |
| UFS LUN 0 | `prepare`、`install` 和 `update` 拒绝该组合。固件安装器只识别 J3 | 已在原板容量完成首装和更新 |
| J3 NVMe | SN530 512 GB 已完成首装和保留 Data 的更新 | 主机已有实现，目标 Firehose 的 NVMe 能力待实板确认 |

用 `./unixnu install --storage ufs --transport tcp --commands` 可复现拒绝，`update` 同样返回 2。两种操作、两种介质和两种通道共 8 种命令组合，6 种能展开。展开命令只验证路由。NVMe 两种通道在缺少端点的预演中都只验本地文件，带 TCP 地址和磁盘指纹的更新预演才会生成对应的传输计划。见[选项解析](../scripts/lib/install_options.py)、[准备命令](../scripts/lib/build_cli.py)和[安装入口](../scripts/40-deploy/install-nvme.py)。

### 有线安装器为何只接了 NVMe

- [TCP4 收发](../firmware/installer/nvme_tcp.c)只管理网卡、地址、超时和字节流。[块读写](../firmware/installer/nvme_install.c)使用 UEFI Block I/O。两种接口可分别复用。UEFI 规范分别定义了 [TCP4](https://uefi.org/specs/UEFI/2.11/28_Network_Protocols_TCP_IP_and_Configuration.html) 和 [Block I/O](https://uefi.org/specs/UEFI/2.11/13_Protocols_Media_Access.html)。
- 固件 `run()` 在解析操作前就调用 `identify()`，只接受唯一的 J3 NVMe 命名空间。[控制器探测](../firmware/installer/nvme_probe.h)及指纹依赖 NVMe 设备路径、NSID 和控制器身份。[主机](../scripts/lib/nvme_tcp.py)读取板端指纹后直接构造 `NvmeLayout`。
- [主机清单](../scripts/lib/nvme_stream.py)和[板端校验](../firmware/installer/nvme_plan.h)使用 `Q8BNVI01`。清单头有几何和指纹，缺少显式介质类型、布局版本。8 MiB 分片、8192 条上限和固件暂存的 64 段 EFI 加两份 GPT 属于这一版协议的约定。
- 有线安装端口为 `54572`。[TCP Fastboot](../firmware/fastboot/fb_tcp.c) 使用 `5554` 和另一套握手。[救援入口](../firmware/loader/q8b_start.c)只允许 UFS 转入 TCP Fastboot，NVMe 走 USB。即使共用网络代码，两套命令的目标验证和写入权限仍须各自核对。

### 固定容量如何影响 UFS

基线 UFS 独占布局只接受 **31,246,336 个 4096 字节块**，共 127,984,992,256 字节。相同标称容量的另一颗 UFS 也可能有不同的 LUN 0 块数。

| 环节 | 固定值或假设 | 修改时要同时覆盖 |
| --- | --- | --- |
| 发布和制卷 | [FULL](../scripts/lib/ufs_layout.py) 绑定整盘块数。[板型适配](../scripts/lib/board_config.py)在 UFS 打包时注入该几何 | [生成器](../scripts/lib/mk_edl_bundle.py)、[安装 ZIP](../scripts/30-storage/build-install-kit.py)、[安装器](../scripts/40-deploy/install-ufs.py)和[发布校验](../scripts/50-verify/verify-resident-release.py)一起绑定 GPT、XML、清单、稀疏 Data |
| EDL | [Firehose](../scripts/lib/q8b_edl.py)已读取 `total_blocks`，随后强制等于独立常量 `TOTAL`。越界检查也使用该值 | 以本次只读探测的身份、LUN 和实际几何约束每次 I/O，发现变化立即停止 |
| UEFI | [父盘校验](../firmware/loader/boot_log_reader.h)先核对固定整盘容量，再计算分区边界。[探针](../firmware/probe/q8b_ufs_probe.c)也用固定末 LBA 识别目标 | 原厂私有路径可能缺少标准 UFS 节点。空盘还没有 GPT，需从板级控制器路径和 LUN 身份独立证明目标 |
| XNU | [RootLayout](../board/drivers/ShengUfs/RootLayout.h)固定备表位置、Data 长度、日志首块。[驱动](../board/drivers/ShengUfs/NativeUfs.cpp)用 [READ CAPACITY](../board/drivers/ShengUfs/Q8BSnapshotWindow.h)比对固定值 | 先读取容量，再复算主备表边界。原生 APFS 的 NXSB 块数必须等于 Data 实际长度。旧双系统快照继续使用专属物理窗口 |
| 回执和救援 | [Q8BStart](../firmware/loader/q8b_start.c)接受 UFS 原生回执时比较固定日志首块 `31237888`。[TCP Fastboot](../firmware/fastboot/fb_storage.c)按旧几何授权，[USB 救援](../firmware/fastboot/usb/esp.c)固定查找 `sda1` 并核对分区身份 | 以本轮已验证的整盘、ESP 和日志窗口为准，错盘及旧位置的回执均拒绝。文件系统候选有歧义时停止写入 |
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

### 交付与设备维护中的其他耦合

| 现象 | 影响与处理 |
| --- | --- |
| `os-package`、`rehearse-install`、`rehearse-esp-upgrade` 三个[通用名称](../scripts/lib/build_plan.py)显式传入 `--storage nvme` 均返回 2 | 现有实现均归入 UFS，通用命令应按能力展开。旧的 `os-install`、`os-update` 已是兼容别名，`ufs-esp` 和 `nvme-esp` 也已共用配方 |
| 板型能力依赖配置文件名，正式版固定 USB Host、USB 救援、GPU 4、DPU 3 与 VPU 的组合 | 板型描述硬件能力，产品预设声明已验证的组合。独立磁盘探测应只读取必要的硬件和通道信息 |
| `esp.json` 用 `storage.transport=auto` 表达[启动时选盘](../scripts/lib/mk_esp_image.py)，CLI 用 `--transport` 表达安装通道 | 下版清单分别描述启动盘选择、目标介质和交付通道，兼容读取旧清单 |
| 正式 ESP 根目录只有 `EFI`。[装机版](../scripts/30-storage/build-commissioning-esp.py)仅在启用 NVMe 和无线诊断且本地存在安装器时额外复制有线安装程序 | 当前可从另一份 FAT 介质运行安装器。发布清单应包含独立安装程序和摘要，纳入完整交付核验。决定是否随盘常驻时，一并验证连续两次更新 |
| [正式版更新回归](./milestones.md#通用-esp-在-j3-nvme-上的真机回归)中，刷写当前 FAT 卷后按文件名复读异常，按扇区回读一致 | 验收时分别核对块内容和重新挂载后的文件。下一轮对照独立 FAT 启动与同卷启动，确定旧文件句柄或缓存是否影响结果 |
| [UFS 压缩资源](../scripts/lib/ufs_sparse.py)以 1 GiB 为段，TCP 计划需要原始系统镜像的 8 MiB 片段 | 发布时生成可定位的子段摘要，主机按需解压并验证所需范围。保留同版更新只带小包的能力 |
| [Data 容量补丁](../board/patches/xnu-12377/q8b-nvme-data-capacity.patch)只为有精确容量证明的原生 NVMe 放开 1 TiB 限制 | 将容量证明绑定到已验证的原生 APFS 设备。扩大 UFS 容量范围前覆盖边界两侧和错误设备 |

## 建议的工程边界

把“装到哪里”“传输方式”“写哪些字节”分别交给目标探测、执行器和安装计划。以更新为例，最终授权的写入区间在两种通道上都只有目标盘的 EFI 分区。

```mermaid
flowchart LR
    board[板型与可用通道] --> probe[只读探测目标盘]
    probe --> disk[介质身份与实际几何]
    disk --> layout[计算分区边界]
    release[系统版本与交付清单] --> layout
    layout --> plan[首装或更新计划]
    release --> plan
    plan --> edl[EDL 主机执行]
    plan --> tcp[TCP4 板端执行]
    edl --> check[回读与启动验收]
    tcp --> check
```

1. **板型和系统版本描述固定契约。** 板型声明 UFS 控制器、允许的 LUN 0、J3 直连和交换桥拓扑、可用驱动与通道。系统版本声明 SHNGROOT 长度和摘要、ESP 大小、保护区、日志格式与 GPT 角色。保留 ESP 内 FAT 的 512 B 扇区要求，区分底层设备原生扇区与 4 KiB 数据块。将 [多处版本路径及产品组合](../scripts/lib/build_plan.py)收敛到板型和版本清单。音频、无线和登录诊断按实际依赖选用，见[当前诊断参数约束](../scripts/30-storage/build-commissioning-esp.py)。
2. **只读探测确定写入目标。** 统一返回介质类型、控制器路径、LUN 或 NSID、原生扇区长度和数量、设备身份及当前两份 GPT 摘要。启动可自动跟随已加载的 ESP，安装则绑定明确选择的介质和唯一目标。对空白 UFS 先验证 LUN 0 归属。多候选、同容量换盘、无法证明归属或布局冲突时保持只读。
3. **从几何和版本推导布局。** 复用 [PartitionLayout](../scripts/lib/ufs_layout.py) 与 [NvmeLayout](../scripts/lib/nvme_layout.py) 的计算。让 Python、固件、XNU、救援工具和模型共享布局规范及测试向量。每一端独立核验本地设备和计划。按 GPT v3，只有 Data 长度和盘尾区域随容量变化。更新已有盘时保留原分区边界，迁移另行处理。

   ```text
   aligned_end_4k = floor(sector_count × sector_bytes / 1 MiB) × 256
   data_first_4k  = 256 + 131072 + 4297728 + 1024 = 4430080
   log_first_4k   = aligned_end_4k - 256 - 8192
   data_blocks_4k = log_first_4k - data_first_4k
   backup_header_native_lba = sector_count - 1
   ```

   分区区间按 MiB 向下取整，[备 GPT 表头](https://uefi.org/specs/UEFI/2.11/05_GUID_Partition_Table_Format.html)落在真实末扇区。先检查乘法溢出、最小容量和各层寻址上限。当前 [EDL 执行器](../scripts/lib/nvme_edl.py)最多寻址 2³² 个原生扇区，512 B 对应 2 TiB。XNU 按 4 KiB 计的对齐块数上限为 2³²。[稀疏格式](../scripts/lib/apfs_partition.py)限制的是 Data 块数。安装前应取各层能力交集。

4. **同一安装计划交给两个执行器。** 共用首装、保留 Data 更新、分片比对、提交顺序和回读判据。EDL 由主机直接读写，TCP4 由板端按清单请求片段。新版协议把介质、布局版本和目标指纹纳入双方校验，旧版仅用于 NVMe。首装在写完系统与 Data 后发布 EFI、备 GPT、主 GPT。更新先验双 GPT、系统和 NXSB，只允许 EFI 差异写入，并再次比对原 NXSB。
5. **按内容交付，按目标准备 Data。** UFS 现有 ZIP 加 XZ 可在 Linux 使用。NVMe 的 `--release-dir` 仍依赖源码树内的系统镜像及独立构建的安装 EFI。建议用相对路径清单绑定 ESP、系统段索引、安装程序和摘要，给原始镜像与压缩介质提供同一分段读取接口。首装可在 macOS 按实际容量[制卷](../scripts/30-storage/build-apfs-data.py)，也可按系统版本、布局版本和 Data 字节数选用已校验的稀疏卷。Linux 主机可使用预制卷。更新无需制卷。

## 改造顺序与验收

完整排期见[安装与恢复路线图](./storage-roadmap.html)。[独立 Recovery](./recovery.md) 已提供完整离线盘、同版修复盘、最小联网盘与可独立运行的有线套件。下表列出后续按交付目标安排的存储与传输组合。

| 顺序 | 最小交付 | 验收 |
| --- | --- | --- |
| 先统一探测和布局 | 按操作查询能力，统一容量上限与布局测试向量，保留已有命令 | 原 UFS 分区与 XML 逐字节相同，SN530 及 4Kn 回归通过，超限、重复设备和错误介质均在写前拒绝 |
| 再放开 UFS 容量 | EDL、UEFI、XNU、回执与救援同时接入动态几何 | 两种以上容量的首装和保留 Data 更新，每盘连续至少四次冷启动，验证回执接受及旧日志拒绝。非零 LUN 零写入 |
| 再接通 UFS 有线安装 | 共用 TCP4 接收器，增加 UFS 身份探测和版本化清单。先验证已有盘更新，再验证空盘首装 | 实机核验原厂 UEFI 的 UFS 整盘写入与 Flush。双盘同容量、互换顺序、传输中断及混版清单下，非目标盘逐字节一致 |
| 完成交付解耦 | 发布目录可搬离源码树，主机按能力选介质和通道 | 干净主机使用同一交付目录完成预演，删除必需安装器或换错 Data 镜像时明确失败。诊断组件与介质可单独选择 |

当前开发板只接了 NVMe。以上 UFS 容量对照来自离线调用。新容量和 UFS 有线写盘的真机验收需要接回 UFS。
