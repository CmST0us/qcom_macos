# TLA+ 完备性校验规约说明

TLA+ 用于**设计期完备性校验**。TLC 穷举下列有限模型的可达状态，检查不变量、动作顺序、死锁和给定假设下的活性。实际枚举、传输、重启、恢复及桌面交互需要真机证据。原有 UEFI `Q8BFastboot.efi` 直接解析磁盘 GPT，执行块对齐与容量校验。

| 规约 | 核心建模对象 | 关键 Safety / Liveness 完备性判据 |
| --- | --- | --- |
| [StorageInstall.tla](./StorageInstall.tla) · [TLC 配置](./StorageInstall.cfg) | UFS LUN 0 与 J3 的 V2 首装、更新、同版 EFI 修复，覆盖 TCP4 和 EDL | `Geometry`、`TargetBinding`、`WriteBoundary`、`ExistingData`、`Publication`、`Acceptance`、`TransferOrder`、`Resolves` |
| [CableInstall.tla](./CableInstall.tla) · [TLC 配置](./CableInstall.cfg) | USB 线刷、V2 直接交接、板端制卷和自动 Finish | `Safe`、`WriteBoundary`、`Publication`、`Handoff`、`FinishOnce`、`WriteOrder`、`Resolves` |
| [RecoveryInstall.tla](./RecoveryInstall.tla) · [TLC 配置](./RecoveryInstall.cfg) | 外部离线恢复、逐片核对、写入与重试 | `Geometry`、`TargetIsolation`、`ExistingData`、`WindowSafety`、`SegmentSafety`、`ControlWrites`、`Publication`、`Acceptance`、`Resolves` |
| [UfsPartitionSafety.tla](./UfsPartitionSafety.tla) · [TLC 配置](./UfsPartitionSafety.cfg) | LUN 0 动态边界、归档包稀疏首装与重试、仅更新 ESP、旧版独立和双系统写保护 | `PartitionSafety`、`MaximalData`、`LegacySafety`、`SpiNorBootloaderImmutable`、`DualBootUbuntuImmutable`、`EarlyLoggerBounded`、`RootImageImmutableAtRuntime`、`EspMountSectorSize512`、`LoopDetachedOnPowerCycle`、`BackupBeforeMutate`、`LogIsolation`、`AccessCoverage`、`DeploymentSafety`、`SparseSafety`、`UpdateIdentity`、`PublicationOrder` 及下表两项活性 |
| [UfsOwnershipHandoff.tla](./UfsOwnershipHandoff.tla) | UFSHC `0x01d84000` 权属交接、`apps_smmu` 1 MiB `CB[0]` 旁路、`BootLog` 与 panic 导出时序 | `MutualExclusionOwner`、`QuiesceBeforeRebind`、`SmmuBypassPreserved`、`PanicFlushOrder`、`NoCrashdumpWarmReset`、`EventuallyPersistsOnPanic` |
| [NvmeBootStorage.tla](./NvmeBootStorage.tla) · [TLC 配置](./NvmeBootStorage.cfg) | 独立 NVMe 首装、UEFI 与 XNU 同盘交接、可选管理命令、首错停机、APFS 持久化、正常关机通知及冷启健康回执 | `Geometry`、`Publication`、`ControllerSafety`、`BootDiskBinding`、`ShutdownSafety`、`FirstError`、`WriteIsolation`、`Persistence`、`RaceCoverage`、`AccessOrder`、`Resolves` |
| [RecoveryDataReset.tla](./RecoveryDataReset.tla) · [TLC 配置](./RecoveryDataReset.cfg) | 单槽 UFS LUN 0 和 J3 的 Data 重建、断电重试、普通启动拦截和独立确认完成 | `TypeOK`、`WriteBoundary`、`ExplicitConsent`、`MediaBinding`、`MarkerRouting`、`PreparedFirst`、`ReadyOnly`、`BootGuard`、`WriteOrder`、`Resolves` |
| [BootSlotUpdate.tla](./BootSlotUpdate.tla) · [TLC 配置](./BootSlotUpdate.cfg) | A/B 启动载荷更新、限次试启动、用户空间回执和回退 | `TypeOK`、`TrialBudget`、`CommitIsolation`、`UserspaceReady`、`RollbackSafety`、`CommitOrder`、`Resolves` |
| [BootPipelineLifecycle.tla](./BootPipelineLifecycle.tla) · [TLC 配置](./BootPipelineLifecycle.cfg) | Docker/Host 构建、通用 ESP 按父盘交权、常驻健康回执与连续失败救援、双系统单次请求、USB 临启回退、`Crashdump900E` 外部恢复 | `DualBootOrderPreserved`、`FixedWindowBudget`、`NativeBootPolicy`、`BootDiskBinding`、`AdtSidecarConsistency`、`GicSgiValidForSc8280xp`、`StandaloneAutoBootPersistent`、`DualBootOneShotConsumed`、`FastbootFailsafeBounded`、`AttemptBinding`、`RetryCoverage`、`CounterWriteOrder`、`StaleReceiptIgnored`、`HealthyBootRearms`、`AlwaysRecoverable`、`FailsafeReachesFastboot` |
| [FastbootProtocol.tla](./FastbootProtocol.tla) | UEFI Fastboot 传输与状态机（`Idle`→`HandshakeOK`→`Downloading`→`ReadyToFlash`→`Flashing`→`ActionPending`）、任意断连恢复、`boot` 不覆写 `kernel.macho`、仅用 `ColdReset` | `NoPartialFlashCommit`、`NoStaleDownloadAfterDisconnect`、`KernelGoodPreservedOnRamBoot`、`ColdResetOnly`、`AlwaysReturnsToIdleOrAction` |
| [UsbFastbootLifecycle.tla](./UsbFastbootLifecycle.tla) · [TLC 配置](./UsbFastbootLifecycle.cfg) | Q8B 一次性 Linux EFI stub、FunctionFS 断开与重连、ESP 单文件替换、超时及重启 | `BootSelection`、`EntryOrder`、`OneShot`、`NoStaleDownload`、`CompleteFilesOnly`、`OnlyRenamePublishes` 及下表五项活性 |
| [FastbootBootLifecycle.tla](./FastbootBootLifecycle.tla) · [TLC 配置](./FastbootBootLifecycle.cfg) | 独立 Linux initramfs 中的 USB `fastboot boot`、一次性发布、QcomMacosStart 消费、DarwinBoot 读取和运行失败恢复 | `DefaultsPreserved`、`CompleteDownload`、`OneShot`、`PublishOrder`、`LoaderOrder`、`VerifiedHandoff`、`FaultDisposition` 及下表五项活性 |
| [PersistentDataBoot.tla](./PersistentDataBoot.tla) · [TLC 配置](./PersistentDataBoot.cfg) | 原生 APFS 挂载、板端建账与续启、旧版开发启动及 launchd 激活 | `WindowSafety`、`OneShot`、`DeltaSafety`、`DataSafety`、`NativeSafety`、`WriteOrder`、`Checkpoints` 及下表五项活性 |
| [NativeApfsIO.tla](./NativeApfsIO.tla) · [TLC 配置](./NativeApfsIO.cfg) | LUN 0 分区相对地址、分段传输、持久化与有界重试 | `DirectRange`、`Completion`、`FlushGate`、`RetryOrder`、`Resolves` |
| [RenderChannelLifecycle.tla](./RenderChannelLifecycle.tla) · [TLC 配置](./RenderChannelLifecycle.cfg) | 两组图形客户端、渲染进程、命令和帧回读 | 单次配对、先读后发布、断开和映射回收 |
| [RamDataTrial.tla](./RamDataTrial.tla) · [TLC 配置](./RamDataTrial.cfg) | 双系统 10 GiB RAM 试验、独立预配置卷、UFS 续启与两轮登录 | `Exclusive`、`RuntimeIsolation`、`SigninSafety`、`SigninContinuity`、`FreshManifest`、`SeedBinding`、`Isolation`、`WriteEvidence`、`Acceptance`、`Resolves` |
| [UartDebugConsole.tla](./UartDebugConsole.tla) · [TLC 配置](./UartDebugConsole.cfg) | 试验串口交互、装机诊断、ACK 与有序重启 | `ConsoleGate`、`CommissionGate`、`ConsoleProgress`、`SequenceOrder`、`AckOrder`、`NetworkGate`、`NetworkProgress`、`FrameOrder`、`Resolved`、`LinkExpires` |
| [BenchTrialCycle.tla](./BenchTrialCycle.tla) · [TLC 配置](./BenchTrialCycle.cfg) | 台架并行预检、串口关机、UEFI 自启与供电决策、同轮回收 | `Publication`、`Supply`、`Acceptance`、`Choices`、`Round47`、`Resolves`、`Success` |
| [RamDataSnapshot.tla](./RamDataSnapshot.tla) · [TLC 配置](./RamDataSnapshot.cfg) | 独立 RAM 卷保存、提交与冷启动恢复 | `WindowSafety`、`SaveOnly`、`Isolation`、`NoFallback`、`Acceptance`、`WriteOrder`、`Resolves` |
| [AdrenoGpuLifecycle.tla](./AdrenoGpuLifecycle.tla) · [TLC 配置](./AdrenoGpuLifecycle.cfg) | GPU 上电、认证、按任务切换页表、完成回读和关机排空 | `Authentication`、`Isolation`、`Lifetime`、`HardwareProof`、`DrainBeforeSleep`、`PowerSequence`、`Recover` |
| [DpuDirectScanout.tla](./DpuDirectScanout.tla) · [TLC 配置](./DpuDirectScanout.cfg) | WindowServer 写完成、CB4 映射、重复呈现、翻页与停机归还 | `ProbeSafety`、`ProducerSafety`、`ScanLifetime`、`SwapOwnership`、`Confirmation`、`Admission`、`RaceCoverage`、`RepeatHold`、`ReturnOrder`、`CB4Order`、`FaultRetention`、`Resolves` |
| [DpuAsyncVBlank.tla](./DpuAsyncVBlank.tla) · [TLC 配置](./DpuAsyncVBlank.cfg) | INTF6 中断采样、单笔异步翻页、IOMFB 队首完成与停机竞态 | `ScanLifetime`、`Confirmation`、`QueueOwnership`、`RetirementOrder`、`WorkerCoverage`、`RaceCoverage`、`RecoveryCoverage`、`Resolves` |
| [TypeCConnector.tla](./TypeCConnector.tla) · [TLC 配置](./TypeCConnector.cfg) | J15 与 J8 独立插拔、同口 USB/DP 复用、音频先停、撤销数据角色后切换方向和通道、关机排空。 |
| [WirelessRadioHandoff.tla](./WirelessRadioHandoff.tla) · [TLC 配置](./WirelessRadioHandoff.cfg) | MT7925 固件、DMA 所有权、关联与网络验收、USB 接管和 H4 双向传输 | `Ownership`、`H4Safety`、`FailClosed`、`Acceptance`、`USBOrder`、`H4Order`、`Cleanup` |
| [DualPortEthernet.tla](./DualPortEthernet.tla) · [TLC 配置](./DualPortEthernet.cfg) | TC9563 共享地址转换、双口独立运行与有线验收 | `DMAOwnership`、`Retention`、`Acceptance`、`DMAOrder`、`EvidenceOrder`、`Resolves` |
| [IrisVideoCodec.tla](./IrisVideoCodec.tla) · [TLC 配置](./IrisVideoCodec.cfg) | Iris 乱序回调、HDR10 码流检查、逐帧验收、异常停机与 DMA 持有 | `Ownership`、`Order`、`HDR`、`Acceptance`、`Resolves` |

## 常驻 ESP 选盘与启动计数

原生 GPU 常驻自动启动的 12,256 MiB 窗口要求 `window-auto=0`，并与同容量试启动共用 [FIXED_WINDOW_ARGS](../../scripts/lib/display_log_decoder.py) 中的四项预算。每个键仅出现一次且值正确才算匹配。`RetryCoverage` 枚举 16 种内存预算组合和 32 种存储参数组合，再逐项注入不兼容的输入。`FixedWindowBudget` 要求内存和存储条件全部满足才能自动交权。小窗口与双系统沿用各自的打包规则。见[常驻参数校验](../../scripts/lib/resident_package_policy.py)和 [ESP 打包校验](../../scripts/lib/mk_esp_image.py)。

[正式板配置](../../configs/radxa-q8b-macos_defconfig) 指向 `radxa-q8b-macos`。[统一打包器](../../scripts/30-storage/build-storage-kit.py) 在 `os-package` 中发布通用 ESP、同版 `SYSTEM.IDX`、首装交接文件和接收程序。安装器记录 Apple 恢复包的来源和组件摘要，由安装电脑获取或导入原始系统并组装镜像。[ESP 打包器](../../scripts/lib/mk_esp_image.py) 核对加载器的 ASCII 标识 `[Q8BStart] storage=auto`，将共享暂存区的参数复制到 FAT 镜像时加入唯一的 `q8b-disk=auto`。`esp.json` 的 `storage` 只含 `transport="auto"`、`data_mode="native-apfs"` 和 `kernel_sha256`。

`BootDiskBinding` 在常驻直启和 USB 临启失败回退时都从加载 ESP 的父设备路径匹配唯一句柄。正常场景让另一种盘先枚举。TLC 分别注入父盘缺失、同路径重复句柄、同布局异盘、异种盘、NSID 失配、布局错误、换盘、重复选择器、混入旧版 `q8b-nvme` 和预填 `q8b-nsid`。每次拒绝都进入 Fastboot，保留原计数和尝试 ID。

选中 J3 NVMe 时，加载器用 `q8b-nvme=1` 原位替换自动选择器。选中 UFS LUN 0 时移除选择器。模型保留选择器两侧的参数，用 NSID 7 代表 NVMe 命名空间。`RetryCoverage` 要求两种盘在直启和 USB 回退时都能走到 RTC 可用和不可用的交权状态。`BootDiskBinding` 检查采样成功时先追加 `q8b-rtc`，仅 NVMe 追加 `q8b-nsid`，最后写入 `q8b-boot`。采样失败只省略 `q8b-rtc`。重启和异常退出清空本轮交权参数。

[QcomMacosStart](../../firmware/loader/qcom_macos_start.c) 和 [A/B 槽加载器](../../firmware/loader/slot_payload.c) 都以 `0x` 加 16 个十六进制数字传递 UEFI 样本，如 `q8b-rtc=0x6b359b000000000e`。高 32 位是 UTC 秒，低 32 位是采样时的物理计数器秒数。[BootLog](../../board/package/BootLog.c) 以非零 `q8b-boot` 识别已安装系统，读到非零样本时在早期启动阶段注册板级时钟。

模型用 `Remaining` 表示选盘后扣除必需后缀、尚未扣除结尾 NUL 的剩余容量。`ArgsTooLong` 表示必需后缀和 NUL 已经放不下。`NoRtcRoom` 表示必需后缀能放下，追加 RTC 后会挤掉 NUL。自动模式始终预留 `RTC_ARG_LENGTH`（含前导空格共 27 个字符），两种空间不足情形都在写入计数前进入 Fastboot，即使 RTC 不可用也一样。旧版固定选盘镜像在 `NoRtcRoom` 时省略样本，保留必需后缀。模型以 `OtherWindow` 的固定 UFS 路径代表这种降级，字符级边界见[加载器夹具](../../firmware/loader/test_boot_attempt.c)。

`BootPipelineLifecycle` 用三个非零代号区分当前尝试、残留回执和新尝试。代号 0 表示临时启动或缺少有效绑定。健康条件由 [QBH1](../../board/package/QcomMacosBootHealth.h) 收敛为匹配、过期和无效等结果。向持久盘写入新尝试后才能加载已安装内核。临启交权前失败的回退路径也执行这一步。

第 3 次尝试的匹配回执优先于阈值判断。缺失、异盘或失配时保留原计数，连续三次失败后进入救援。计数文件读写失败直接进入救援。手动清除后可再次启动。TLC 覆盖状态转换和可达性，[固件夹具](../../firmware/loader/test_boot_attempt.c) 验证字节布局与写入故障，[QEMU](../../scripts/50-verify/verify-qemu-boot-health.py) 用真实 EFI 消费模拟回执。专盘实测另需核对 UFS 写回、物理上电和实际登录。

## Q8B 一次性 USB Fastboot

- 每条执行路径最多有一次 `EFI/Q8B/USB_FASTBOOT.FLAG` 请求，允许后续多次启动。`OneShot` 只针对这次请求。热键、`ENTER_FASTBOOT.FLAG` 和启动失败计数可独立触发 Fastboot。
- 双系统先写 ESP 标志，再设置 `BootNext=000A`。模型假设固件选择 `Q8BStart.efi` 时消费 `BootNext`，始终保留原 `BootOrder`。设置失败可能留下标志，双系统按默认顺序回到 Ubuntu。独立布局按 `AUTO_BOOT.FLAG` 走正常引导。
- `Q8BStart.efi` 删除标志后重新打开检查，只有明确返回 `EFI_NOT_FOUND` 才尝试独立 Linux EFI stub。删除失败、标志仍在、回读异常、资源缺失或镜像启动失败均回退。若标志残留，独立布局下次启动可重试删除。启动尝试计数包含失败，验证同一请求最多尝试一次。Linux 初始化或 FunctionFS 绑定失败进入重启路径。
- FunctionFS 复用 [fb_proto.c](../../firmware/fastboot/fb_proto.c)。两个数据块区分零进度、部分接收和收齐。USB 禁用、解绑和端点丢失清空下载，重连后需要重新下载。不可恢复的传输错误、空闲超时和命令边界上的 `reboot` 经过同一个固件选择流程返回默认引导。
- 两种载荷可反复替换一个 ESP 文件。临时文件与目标同目录，写满、`fsync` 和关闭成功后才允许 `rename`。短写、同步或改名失败、提交前中止均保留上次发布的完整版本。按服务处理断开的时点建模，若 `rename` 先完成，主机即使丢失应答也可能看到新版本。这里假设单写者及同目录 `rename` 的原子可见性，范围限于单文件，跨文件一致性和 FAT 断电持久性需另行验证。

## USB fastboot boot

`FastbootBootLifecycle` 从独立 Linux initramfs 的 FunctionFS 会话开始。初始 USB 请求已消费，ESP 中没有待执行的 `FBBOOT.LZ4`，`BootNext` 为空。每条路径处理一个 `boot` 请求，随后允许任意多次正常启动。TLC 组合两种布局、两种输入格式、两个区别于原内核的载荷 A/B 和一个适用场景。发布前失败时，临时文件清理和 `BootNext` 回滚可分别成功或失败。发布后独立枚举应答送达和丢失。

| 阶段 | 检查的结果 |
| --- | --- |
| 接收与解析 | 两块数据表示完整下载。空、部分接收和收齐后断连均丢弃。AOSP Android boot 只接受单个 ARM64 Mach-O，原始 XNU 直接校验 Mach-O。头部错误、附加载荷和无效内核均拒绝。 |
| 发布前 | LZ4 压缩后在 `EFI/Q8B` 写满 `FBBOOT.TMP`，同步、关闭并回读。双系统只写一次 `BootNext=000A` 并复核，独立布局使用常驻 `AUTO_BOOT.FLAG`。短写、校验失败、提交前中止或改名失败均丢弃请求。即便临时文件和 `000A` 同时残留，固件消费 `BootNext` 后也只能回到默认引导。 |
| 发布与冷重启 | 同目录 `rename` 发布 `FBBOOT.LZ4` 后才发送 `boot` 的 `OKAY`。主机丢失应答时仍执行 Linux 冷重启。正常用例要求两种应答结果都运行下载内核。 |
| 入口优先级 | 固件选择 QcomMacosStart 时消费 `BootNext`。另有 `USB_FASTBOOT.FLAG` 时优先进入 USB 救援，保留已发布文件。假设这次救援空闲退出，双系统按原顺序回 Ubuntu，独立布局下次选择 QcomMacosStart 才处理待执行文件。 |
| 一次性消费 | QcomMacosStart 读取后删除并复查。删除报错、文件仍在或回读异常均阻断交接。只有删除成功且复查为 `EFI_NOT_FOUND` 才解压，依次校验载荷头、解压结果、长度、CRC 和 XNU。 |
| 交接与恢复 | 内存卷仅用下载内容提供 `kernel.macho`，配套文件来自原 ESP。`attempts` 计入失败调用，`received` 仅在 DarwinBoot 读完整个内核后记录其身份。读取中断、读完后返回错误和跳转后 panic 分别检查。每个请求最多调用一次，所有状态均保持 ESP 原内核、配套文件、`BootOrder` 和 `AUTO_BOOT.FLAG`。 |

模型假设单写者、同目录改名原子可见，已同步的发布与经确认的删除在正常冷重启后有效。格式、压缩和校验按成功或错误结果抽象。字节级解析、FAT 断电持久性及实际硬件交接需单独验证。双系统下若删除失败或 USB 救援优先，Ubuntu 默认引导会绕过残留的 `FBBOOT.LZ4`。后续人工重选 QcomMacosStart 仍可能遇到该文件，超出本次普通重启的检查范围。

## 统一安装、更新与同版修复

[安装器](../../scripts/lib/storage_kit.py) 按 `--storage ufs|nvme` 选择介质。UFS 用 4096 B 的 LUN 0，J3 用命名空间报告的 512 B 或 4096 B。令 `scale = 4096 / sector_size`，Data 的结束位置为 `(sector_count // (256 × scale) - 1) × 256 - LogPages`，单位为 4 KiB 块，区间右端开。按整 MiB 划分分区，保留 32 MiB 日志和至少 1 MiB 尾部空间。备 GPT 头仍在原生扇区 `sector_count - 1`。模型取最小可用 Data 和带余数的盘尾，[一致性校验](../../scripts/lib/verify_recovery_install.py) 另覆盖超过 32 位的 NVMe 原生 LBA。

[V2 计划](../../scripts/lib/storage_plan.py) 的 72 B 小端头使用 `<8sIIIIQII32s>`，绑定 `Q8BINS02`、操作、记录数、提交下标、原生扇区大小与数量、介质、布局版本 3 和 32 B 指纹。每条 `<QII32s>` 记录为 48 B，包含原生 LBA、字节数、操作和摘要。System 的 2098 个完整分片各 8 MiB，末片 4 MiB。模型合并同类连续片，保留首片、正文、尾片和所有跨区边界。静态检查逐条解码真实计划。

| 操作 | 提交前 | 提交后 |
| --- | --- | --- |
| `install` | 2099 个 System 分片按 `WRITE/ZERO` 比对或写入，再将 Data 前一页 4 KiB 事务记录置零。提交下标 2100 | 64 个首装 EFI 分片，随后备 GPT、主 GPT。总计 2166 条。首次启动后由板端创建 Data |
| `update`、`repair` | `CHECK` 主 GPT、备 GPT 和 2099 个 System 分片。提交下标 2101 | 64 个正式 EFI 分片。总计 2165 条。复核双 GPT 及操作前保存的完整 NXSB |

[TCP4](../../scripts/lib/storage_tcp.py) 通过 54572 端口使用 `H/1` 核对指纹和计划摘要。已匹配的范围返回 `S`。接收端只为差异 `WRITE` 请求负载。`R` 后主机复核输入并确认摘要，接收端再次核对设备，才可发布缓冲的 EFI 和首装 GPT。刷盘与回读成功后，`F` 携带的实际写入字节数必须等于应答累计值。收尾回执丢失或计数错误进入 `Unacknowledged`。模型用 512 B 单位避免完整 System 字节数超出 TLC 整数范围。原版 `Q8BNVI01` 的预制 Data 只用于 J3 兼容安装。

[EDL](../../scripts/lib/storage_edl.py) 在独占 Firehose 会话里执行本地计划。指定 `--source installed` 后，安装器先只读核对全部 System 分片，任一不符即停止。TCP4 首装拒绝这种只读前缀。两种路径的 V2 首装均只写 System、单个事务页、EFI 和双 GPT，更新与修复的写入范围仅为 EFI。两条维护路径读到 `Q8BREC01` 时均在写入前停止，保留续装入口。

### 首装交接与自动 Finish

`StorageInstall.Published` 交接给 `CableInstall` 的 V2 入口。主机已把板端制卷程序作为 `CABLE.EFI` 写入首装 EFI，并直接放入 `CABLE.RDY`。USB 路径从 Firehose 或 RAM Fastboot 发布带 `CABLE.IDX` 的 EFI。RAM Fastboot 最后发布缓存的 EFI 首片。重启后主机核对介质和会话，System 末片写完并同步成功才将索引改名为 `CABLE.RDY`。见[交接文件](../../scripts/lib/install_boot.py)和 [USB 写入服务](../../firmware/fastboot/usb/cable.c)。

加载器依据同盘标记启动制卷工具。空事务页配合原始 `CABLE.RDY` 才能开始，先写 `PREPARED`，再使旧 NXSB 失效并在 Data 窗口制卷。中断后仍为 `PREPARED` 时停止自动处理。板端封卷并回读 `READY` 后，恢复工具先写入、同步并复核索引消费标记，再自动 Finish、清事务页并删除标记。已消费状态遇到断电只继续完成或删除。模型用区域表示文件操作和制卷的授权范围，具体写入量由设备回读确认。

## 归档 UFS 分区与安装

[UfsPartitionSafety](./UfsPartitionSafety.tla) 的原版 XML 包使用[归档几何](../../scripts/lib/legacy_ufs.py)。布局版本为 3，SHNGROOT 镜像格式为 2。该包首装独占 LUN 0，重建 GPT 并写入预制的空白 APFS 容器。运行期的 `Use` 另检查动态容量下的分区和日志边界。

### LUN 0 写入边界

`PartitionSafety` 和 [PersistentDataBoot](./PersistentDataBoot.tla) 的 `WindowSafety` 按 4096 B 块计算。下表为历史样本，LBA 含首尾。该盘共 31,246,336 块，首尾各留 1 MiB。保护 MBR 和主 GPT 占 0..5，早期日志占 16..255，备 GPT 占 31246331..31246335。

| GPT v3 分区 | LBA | 内容 |
| --- | --- | --- |
| `efi` | 256..131327 | 512 MiB ESP，FAT32 逻辑扇区 512 B |
| `macos-system` | 131328..4430079 | 4,297,728 块 SHNGROOT v2，末尾留 1,024 块隔离带 |
| `macos-data` | 4430080..31237887 | Apple APFS，首块为 NXSB，26,807,808 块共 109,804,781,568 B |
| `q8b-log` | 31237888..31246079 | `log-reserve=32`，8,192 块（32 MiB）供 BootLog 和启动健康回执使用 |

`MaximalData` 检查 `4430080 + 26807808 = 31237888`。APFS 的相对块 0 映射到分区首块，额外的前置元数据占 0 块。静态检查独立核对四个槽位的边界、类型、唯一 GUID 和主备表校验值。`macos-data` 的类型为 `7C3457EF-0000-11AA-AA11-00306543ECAC`。`LogIsolation` 将画面导出限制在旧布局。见[分区定义](../../scripts/lib/ufs_layout.py)和[内核 GPT 校验](../../board/drivers/ShengUfs/RootLayout.h)。

`LegacySafety` 保留两套 `userdata` 布局。旧版独立 `StandaloneEDL` 沿用 512 MiB ESP，`userdata` 占 131328..31246079。双系统 `DualBootDev` 的 ESP 占 256..65791，Ubuntu 占 65792..23658751，`userdata` 占 23658752..31246079。两者都在 SHNGROOT 后留至少 1,024 块，按 `log-reserve=1024` 在末端预留 262,144 块。10 GiB Data 的表头位于 28362415，位图占 80 块，2,621,440 页占 28362496..30983935。export 占 31172352..31237887，BootLog 占 31237888..31246079。

### 首装与更新顺序

- `Install` 通过 [apfs-data 构建脚本](../../scripts/30-storage/build-apfs-data.py)生成独立的 `macos-data.simg`。打包器复制并[验证完整介质](../../scripts/lib/apfs_partition.py)，安装器在写入前核对文件身份、稀疏格式、覆盖范围、CRC、NXSB、空白模板和文件摘要。仅 `rawprogram-install.xml` 含 Data，属性为 `sparse="true"`。两份 rawprogram 均限定 LUN 0 和 4096 B，`patch0.xml` 为空。
- [安装器](../../scripts/40-deploy/install-ufs.py)以 1 GiB 为单位核对 SHNGROOT 的 SHA-256，尾段按实际长度核对。首装复用匹配段，从原始系统镜像读取差异段并写入、回读。缺少所需镜像或回读失败时停止。
- 系统校验通过后清理两处日志头，再将 Data 首块清零并回读。模型取 `RAW [0,2)`、中间 `DONT_CARE` 和末块 `RAW` 三段。首装介质把完整的检查点描述区放入 RAW，包括空槽，重装时覆盖上次的检查点。其余空洞跳过。逐段比较首块之外的 RAW，写入变更块并回读。全部成功后写入并回读 NXSB，依次发布 ESP、备 GPT、主 GPT，再复核双表和首块。中断后显式重试从预检开始，重新比较盘上内容。首块无效时启动和更新均拒绝使用 Data。
- `Update` 从盘上读取主备 GPT v3 和完整的 4096 B NXSB，校验容器头、块大小与容量。系统全部匹配后只写 ESP，最后复核双表并逐字节比对操作前读到的 NXSB。允许已安装卷拥有自己的容器身份和事务号，同次操作中的任一变化均使更新验收失败。更新路径无需打开首装 Data 镜像。

`Use` 覆盖三种布局的主机与运行时访问。双系统开发路径要求操作前备份，按 `bps=512` 挂载 ESP，进入运行阶段前卸载并解除 loop 绑定。双系统保护 Ubuntu 和主备 GPT，三种布局都保护 SPI-NOR、XBL 和 UEFI。

## 跨重启安装与恢复

[RecoveryInstall](./RecoveryInstall.tla) 与 [TLC 配置](./RecoveryInstall.cfg) 覆盖介质选择、授权、内容核验、Data 初始化、EFI 和双 GPT 发布、故障停止与重试。[实现对照](../../scripts/lib/verify_recovery_install.py) 检查 EFI、制卷工具和分区脚本使用的一致边界。故意削弱写入或发布顺序的反例见[回归测试](../../scripts/50-verify/test_recovery_install_tla.py)。独立 EFI 启动与真实写入量另用 [QEMU](../../scripts/50-verify/verify-qemu-provision.py) 检查。

UFS 覆盖原盘和增加 269 个 4 KiB 块的 LUN 0。后一种布局给 Data 增加 256 块，盘尾多出 13 块，备 GPT 随物理末扇区移动。J3 覆盖 512 B 和 4Kn。外部离线首装会先使旧 EFI 首块失效，核验或写入 System，清早期日志和启动日志各一页。写入事务页和 Data 首块后，板端创建并核验卷。重新进入恢复环境后复核索引、System 首尾和同盘事务，发布 EFI 与双 GPT，最后清事务页。`ControlWrites` 分别约束这些单页写入。

### 单槽 UFS 和 J3 的 Data 重建

`RecoveryDataReset` 按配置容量推导 UFS LUN 0 和两种原生扇区 J3 的写入窗口。内盘工具从加载它的 ESP 锁定唯一父盘。`CABLE.RDY` 存在时交接自动恢复，明确缺失时进入手动菜单，读取异常时停止。重建仅写 Data 和紧邻其前的 4 KiB 事务页。两类调用各自校验范围，4Kn 下 Data 起点前移一个扇区即使落在事务页也必须拒绝。A/B 槽绑定 APFS 容器 UUID，内置重置工具发现任一状态文件、槽文件或探测错误即停。见[重置入口](../../firmware/recovery/media.c)和[绑定校验](../../firmware/loader/slot_manager.c)。

| 事务页 | 重置工具允许的操作 | 普通 UFS 或 NVMe 启动 |
| --- | --- | --- |
| 全零 | 已安装且核验通过时可只读检查，或确认目标 `UFS0` 或 `J3` 后依次确认 `RESET`、`Y` | 允许继续读日志 |
| `PREPARED` | 盘、双 GPT、System 和事务校验均匹配后，可重新确认并以当前内置包发起快速格式化 | `EFI_NOT_READY` |
| `READY` | 可只读检查，或另次确认目标 `UFS0` 或 `J3` 及 `FINISH`，复核 NXSB 后清除事务页，再检查双 GPT 和 NXSB | 清页前返回 `EFI_NOT_READY` |
| 魔数完整、正文撕裂 | 拒绝 | `EFI_NOT_READY` |
| 旧盘其他非零字节，魔数不匹配 | 拒绝 | 允许继续读日志 |
| 事务页读取失败 | 拒绝 | 传播读取错误，停止启动 |

`BootGuard` 覆盖单独发起的普通启动、重建中断、写入 `READY` 和完成 `FINISH` 后的启动探测。`boot_log_read_disk` 校验主备 GPT 后，用同一物理句柄在 `QCOM_MACOS_RECOVERY_TXN_BLOCK × (4096 / sector)` 读取 4096 字节。前 8 字节匹配 `Q8BREC01` 就置 `recovery_pending`。读取失败与命中魔数都在读日志和写启动计数之前返回。`LogAllowed` 只表示可继续读取日志。见[事务页格式](../../board/package/QcomMacosRecoveryTransaction.h)、[读盘顺序](../../firmware/loader/boot_log_reader.h)和[普通启动入口](../../firmware/loader/qcom_macos_start.c)。

回读 `PREPARED` 后，`Header` 仅使 Data 起点处的 4 KiB 旧卷头失效。`Format` 表示在授权范围内调用 newfs_apfs、恢复模板、只读核验和卸载。驱动排空 I/O 并关闭写窗口后才可写入、同步和回读 `READY`。模型记录最后一次核验成功的状态，同步或回读失败时本轮停止，实际落盘内容待重新探测。见[制卷流程](../../board/runtime/qcom_macos_recovery_data.c)、[写窗口](../../board/drivers/ShengUfs/NativeUfsData.h)和[事务确认](../../board/drivers/ShengUfs/NativeUfs.cpp)。

### A/B 启动槽更新

`BootSlotUpdate` 分别从 A、B 稳定槽开始，模拟一次离线更新。菜单仅在系统已安装、恢复事务已结束且相应版本可用时开放更新或回退。确认 `J3`、`UPDATE` 后，重新核对盘、状态页摘要、`SLOTS.IDX` 和 `UPDATE.BIN` 的版本及摘要。只写非活动槽，刷盘并比对后才登记候选。每次提交都写另一张状态页，刷盘、回读双页并复核绑定后才交权。见[菜单](../../firmware/recovery/menu.c)、[更新源核验](../../firmware/recovery/slot_media.c)、[载荷写入](../../firmware/recovery/slot_update.c)和[槽选择](../../firmware/loader/boot_slots.c)。

候选最多试启动三次。先提交尝试 ID 并扣减次数，交权前断电也消耗一次。模型在指定的一次试启动注入回执或故障，其余尝试缺回执。完整 `QBH1` 就绪后，同一登录界面或桌面进程组合须连续通过三轮同步采样，后续日志轮次才能发布 `QBR1`。两份回执的尝试 ID、启动身份以及槽、介质和载荷绑定必须匹配，Data 状态须为 2。见[采样与编码](../../board/package/QcomMacosSlotHealth.h)和[日志提交](../../board/package/BootLog.c)。

第三次试启动的有效回执仍可使候选转正。次数耗尽且回执无效、强制回退、状态页降级或候选损坏时，加载器选回原稳定槽。降级回退时，模型将 `generation` 递增 3，覆盖遗失状态页时可能已使用的尝试 ID。手动恢复保留版本需另行确认 `J3`、`REVERT`，再核验状态和旧载荷。模型以校验结果表示状态页内容，文件读写和中断后的双页选择由[固件夹具](../../firmware/loader/test_boot_slots.c)模拟。

[专项检查](../../scripts/lib/verify_storage_recovery.py)核对两套配置、源码条件和调用顺序。[反例测试](../../scripts/50-verify/test_storage_recovery_tla.py)在内存中改写源码或配置，并对模型临时副本放宽单项约束，要求 TLC 报出预期不变量和状态轨迹。

## 独立 NVMe 启动与持久化

[NvmeBootStorage](./NvmeBootStorage.tla) 从空盘首装走到两轮启动。每种 512 B、4Kn 逻辑扇区分别枚举 256 GiB、256 GiB 加一个原生扇区、实测 SN530 的 512,110,190,592 B、4,000,787,030,016 B。模型用整 MiB 数和余下的原生扇区数表示 LBA，保留物理末扇区，也让 4 TB 样本的地址运算落在 [TLC 整数范围](https://github.com/tlaplus/tlaplus/blob/master/tlatools/org.lamport.tlatools/src/tlc2/module/Naturals.java)内。所有区间左闭右开。

| 阶段 | 检查内容 |
| --- | --- |
| 选盘 | 以 J3、NSID 1 为样例，绑定控制器路径、命名空间、介质身份、块长和容量。允许另一条路径上存在同布局 SSD 或 UFS。按句柄计数，同一路径的重复句柄、多个活动命名空间、缺盘和换盘均停止操作。所有写命令都须指向原 NVMe，禁止写入 UFS 和 SPI。见 [ESP 父盘定位](../../firmware/loader/boot_log_reader.h)。 |
| 布局 | Data 从 17,305 MiB 延伸至整盘向下对齐 MiB 后减 33 MiB，随后是 32 MiB 的日志。512 B 与 4Kn 的主表含保护 MBR，分别占 34、6 个扇区，备表占 33、5 个扇区，表头位于物理末 LBA。写前拒绝尾部截断、越过隔离带、RAW 越界、容量不符和 32 位后端无法寻址的计划。见 [NVMe 布局](../../scripts/lib/nvme_layout.py)与 [UEFI 2.11 §5.3](https://uefi.org/specs/UEFI/2.11/05_GUID_Partition_Table_Format.html)。 |
| 首装 | 验证系统、早期日志头和启动日志头后使 Data 首块失效，校验其余 RAW 区段后提交 NXSB，依次写入 ESP、备 GPT、主 GPT。每步须同步并回读。逐步注入回读失败，另在备表完成后断电，此时 UEFI 拒绝从单表启动。 |
| 原版 J3 有线提交与更新 | [主机](../../scripts/lib/storage_tcp.py)与[板端](../../firmware/installer/nvme_install.c)核对目标指纹和计划。更新只读检查两份 GPT、NXSB 与完整系统后才可写 ESP。模型覆盖计划失配、旧数据异常、提交前断线、输入更换和 ESP 回读失败，约束更新中的安装写入范围仅为 ESP。 |
| 交接 | UEFI 在选中盘的 ESP 记录启动尝试。退出启动服务后先停用旧队列。使用 ASM1182 时，依次恢复并回读上行口和下行口的总线主控位，任一跳失败均终止接管。根桥与端点确认后再建立 XNU 队列。Identify、双份 GPT、根卷父盘、NXSB 容量和唯一可写卷均须匹配。见 [UEFI 2.11 §7.4.6](https://uefi.org/specs/UEFI/2.11/07_Services_Boot_Services.html)、[控制器](../../board/package/QcomMacosNvmeHostController.h)、[上游队列交接设计与许可](https://github.com/Ken-u/UniXNU-orangepi5/blob/729ba25f4d67225ff3853ba1e435b95af97e59e3/package/Rk3588Nvme/NvmeHost.h)与 [XNU 分区校验](../../board/drivers/ShengUfs/RootLayout.h)。 |
| 可选管理命令 | 以 IDENTIFY 和建队后的 HCTM 温控命令、[请求持锁期间](../../board/package/QcomMacosNvmeHost.cpp)的台架 SMART 采样各代表一次管理队列操作。完成项的相位、CID、SQID、SQHD 须匹配。成功可继续，状态码为 `0x1`、`0x2`、`0x109` 或 `0x10e` 时还须满足 `RDY=1` 且 `CFS=0`。传输错误、完成项错配、超时或控制器失联均触发[首错停机](../../board/package/QcomMacosNvmeHostController.h)。 |
| 首错停机 | `FirstError` 检查 Data 提交门铃次数。门铃前失联（`LostBefore`）为零次，门铃后等待完成时失联（`LostWait`）为一次。控制器进入 `Retired` 后拒绝后续请求，`AccessOrder` 冻结最后的写命令、门铃计数、持久化确认和回执。门铃后失联时，介质实际写入结果未知。 |
| 运行期 GPT 复核 | 分别在 Data、日志正文和健康回执写入前注入复核失败。`AccessOrder` 要求此后命令、持久化结果和回执保持原值。`Resolves` 检查每个故障都到达对应写入点并终止。主机回归让日志写入排在备表读取之后，验证失败后队列中的请求也被拒绝。 |
| 运行与冷启 | 以 APFS 首块或末块代表一次 FUA 写，排空并 Flush 后记录持久化结果。日志正文试写日志末块，[QBH1](../../board/package/QcomMacosBootHealth.h) 限于日志首个 4 KiB 块。越界、超时或同步失败阻止本轮发布。冷启忽略异盘、过期和旧 UFS 偏移的回执，重新接管并挂载后核对 Data 写入标记。 |
| 正常重启 | 模型在写入 QBH1 后触发重启。[XNU](../../board/patches/xnu-12377/qcom-macos-snapshot.patch)确认 `nbusy=0` 后调用[常驻驱动](../../board/package/BootPayload/NativeRamBlock.cpp)，活动 APFS 卷同步成功才授予一次性许可。[主机](../../board/package/QcomMacosNvmeHost.cpp)消费许可、关闭请求入口、排空在途请求。[控制器](../../board/package/QcomMacosNvmeHostController.h)执行最终 Flush，依次删除 I/O SQ、CQ，检查 CC、CSTS 和剩余预算后写 `CC.SHN=01b`，进入 `WaitSHST`。仅观察到有效的 `CSTS.SHST=10b` 才进入 `ShutdownComplete`。 |
| 跳过与失败 | `ShutdownSafety` 和 `AccessOrder` 检查阶段顺序和首次失败的退出点。每步最多执行一次，已关闭的入口保持关闭至复位，保留已确认的 FUA 写入记录。同步失败、不可睡眠或 panic（含已获许可）均跳过通知。发出 SHN 后若失联、出现致命错误或超时，关机结果为未确认。[平台重启](../../board/package/BootReset.c)仍请求 PSCI 复位。[RAM 快照回调](../../board/patches/ramblock/snapshot.patch)只处理试验盘快照。 |

`RaceCoverage` 在预检通过后的各操作之间检查一次拓扑变化是否可发生。模型假设发命令时能可靠复核介质身份，并把同步、回读和 GPT 校验抽象为结果。真实设备的换盘检测、在途 DMA、断电持久性和跨冷启文件内容仍需分别取证。

## 持久化 Data 与 launchd

### 正式启动与直接读写

- `NativeBootPolicy` 在固定窗口预算之外要求 `q8b-apfs=1 data-persist=2 log-reserve=32 data-fua=1` 各出现一次。正式 EFI 排除 `scratch-data.img`、首装介质、ADT 的 `RAMDisk` 和 `PackedRAMDisk`、旧初始化与快照选择器、`seed_identity`、`data_uuid`、`data_volume_uuid` 和 `data_sha256`。内核须包含 `Q8B UFS layout v3` 与 `Q8B native APFS Data`。见[常驻参数校验](../../scripts/lib/resident_package_policy.py)与 [EFI 打包](../../scripts/lib/mk_esp_image.py)。
- `NativeSafety` 检查 GPT 与参数匹配、LUN 0 容量、SHNGROOT v2、隔离带与日志预留。[驱动](../../board/drivers/ShengUfs/NativeUfs.cpp)在读取 NXSB 前后复核 GPT，检查超级块的对象类型、校验和及几何，再开放写窗口。全零、旧标记、差分层表头或校验错误均终止该次挂载。[设备发布与卷查找](../../board/drivers/ShengUfs/NativeUfsData.h)按物理设备筛选唯一的可写 APFS 卷。卷缺失、候选冲突或设备切换时拒绝挂载。
- `Blank` 表示已格式化、待建账的 APFS 卷。`Preserved` 表示更新保留的已有账户卷。达到同轮挂载和 launchd 判据后，空卷由板端 Apple 设置助理创建账户。模型分别在账户提交前后中断，前者重新进入设置助理，后者续用已建账户。第三轮循环代表后续常驻启动。
- [NativeApfsIO](./NativeApfsIO.tla) 分别检查读、FUA 写和缓存写后显式同步。用首块、末块、正好一个 32 块缓冲区和跨缓冲区的短尾请求检查映射。先验证整个请求，零长度、越界、方向或缓冲区错误均在发命令前拒绝。仅成功完成的块段推进完成长度。FUA 成功或缓存同步成功才计入持久化保证，失败时只报告已完成前缀。
- `FlushGate` 以另一个请求占用独立缓冲区模拟并发。刷盘请求开始等待后暂停接收新请求，已借出的缓冲区全部归还后才能同步。失败或超时会保留错误状态。
- [UFS 命令层](../../board/drivers/ShengUfs/RootCommands.h)仅对 `kIOReturnNotReady` 且 SCSI 状态为 BUSY 或 TASK SET FULL 的命令重试，最多 50 次。重试保持地址、长度与进度。模型分别覆盖一次重试成功、次数用尽、传输失败、短复制、panic 和同步失败。

### 旧版独立与双系统开发启动

双系统正常路径从空表头检查和备份开始。第一次请求初始化 Data，回到 Ubuntu 后用新请求、同一种子续启，再回到 Ubuntu。每条路径选择一个场景，部分故障再枚举多种落盘结果。启动证据只在下一轮开始时清空。

- 双系统先发布并回读 `EFI/Q8B/BOOT_XNU.FLAG`，再设置 `BootNext=000A`。模型假设单写者、同目录改名、固件消费 BootNext、成功删除跨重启生效，且 USB 入口空闲。发布中断时可能留下已提交的请求。重试只复用哈希相符的同一份文件。见[发布顺序](../../scripts/40-deploy/publish-oneshot-flag.sh)。
- QcomMacosStart 完整读取、删除并确认 `EFI_NOT_FOUND` 后解包。内核、ADT、DBRDISK1、参数、TrustCache 及挂载工具必须属于同一请求。四段基础长度表前的扩展区携带本轮信任模块和挂载工具。VerifiedRoot 仍从 ESP 读取。模型按结果抽象 LZ4、CRC32 和各段校验。见 [QFB2 格式](../../firmware/fastboot/boot_payload.h)和[固件入口](../../firmware/loader/qcom_macos_start.c)。
- `ticket` 表示本轮可初始化的条件。双系统在主机核对专用窗口、备份长度和 SHA-256 后发布一次性初始化请求。模型假设从核对到使用期间独占存储。独立布局使用预先划定的专用窗口。见[设备脚本](../../scripts/40-deploy/dualboot-trial-device.py)。
- `load.reset=1` 表示本轮获得初始化许可。`StandaloneEDL` 与 `DualBootDev` 沿用 [RamBlock 初始化补丁](../../board/patches/ramblock/init-empty.patch)的全零表头判据。初始化先清位图并同步，再写 `SHNGDATA` 表头并同步。`Synced` 表示已同步的空位图，`Live` 表示已有持久页。`AfterCommit` 覆盖表头提交后、首个持久页写入前的中断。
- 续启核对 APFS Data UUID、页数、表头校验和逻辑种子 SHA-256，位图可读且末页以外的位均为零。旧版 10 GiB 的 `SHNGSEED2` 摘要输入包含逻辑大小、非零页索引及内容。

### QFD2 和 QFD3 差量启动

双系统图形续启使用 `QFD3`。固件保留旧 `QFD2` 的首尾对齐解码。主机读取校验过的 ESP 快照，核对 `kernel.macho` 文件大小和摘要。加载器先消费一次性请求，验证 LZ4 和段表，在内存中按基线重建内核，再对完整内容做 CRC32 和 Mach-O 验证。只有内核段参与差量，其他内容沿用 QFB2。`DeltaSafety` 覆盖基线缺失、读错误、尺寸错误和内容不匹配。QFD3 在 LZ4 流前按小端存放一个 32 位数量和对应的 32 位基线偏移。首块固定为零，后续每 256 KiB 选择一次偏移。固件在读取基线前核对实际内核长度、块数和每个范围，包括末块的实际长度。`BadMap` 覆盖错误数量、越界和尾块错误。`BaseSeek` 模拟重定位失败。主机夹具和 QEMU 另行验证还原、错基线、损坏请求与截断。

### 同一轮的验收证据

| 观察 | 模型判据 |
| --- | --- |
| Data 挂载 | `Mounted` 要求可写持久化路径和预期 APFS 设备挂载成功。对应 `Data mount returned result=0`，正式路径先打开原生 APFS 窗口。旧版初始化与续启分别核对 `Fresh` 和 `Resumed`。 |
| launchd 执行 | `Exec` 记录 `exec: pid 1 launchd`。exec 失败时只保留挂载证据。 |
| launchd 激活 | `PID1` 要求 PID 1 成功写入非零 `kern.initproc_spawned`。读取、其他 PID、写入报错或写零均无法满足。 |
| 服务派生 | `Service` 单独记录 launchd 之后 PID 大于 1 的服务 exec。模型同时覆盖握手成功但无服务、出现服务但缺少成功握手。 |
| 持续运行 | `Observe` 区分启动任务失败、PID 1 退出和正常运行。验收脚本核对两阶段挂载、定时观察窗口、连续快照和末态。 |
| 双系统恢复 | `Ubuntu` 单独记录按原 BootOrder 恢复。成功和失败都能回到 Ubuntu，`Complete` 还要求挂载阶段通过和 PID 1 持续运行。 |

## 渲染通道配对与帧发布

模型把受锁保护的连接操作视为原子步骤。两名前端、两名渲染端分别最多打开一次，队列长度上限为 2。每个流最多提交 3 个有序记录，环可同时容纳 2 个记录。客户端可在排队、配对、提交或回读后断开。`QueueDiscipline` 检查待配对项和重复入队，`Exclusive` 检查双方归属，`MappingLifetime` 检查最后一个映射的释放，`Bounded` 和 `Published` 检查消费进度和已发布画面。模型只描述记录顺序。真实字节流跨越 4 MiB 环边界的行为由 `make test-cpu-metal-render` 覆盖。

## 开发模式的独立 RAM 与持久化 Data 试验

`RamDataTrial` 独立枚举 `TRIAL_SESSION`（`setup`、`persistent`、`signin`）、种子来源、6144 或 12256 MiB 窗口、`q8b-ram` 开关和 `data-persist` 的 0、1、2 三个值。模式冲突直接检查拒绝路径。合法组合分别检查正常运行和每个适用的单一故障。QFD2 / QFD3 还原、持久化表头提交和 PID 1 的详细流程见上方 `PersistentDataBoot`。

`FreshManifest` 从一对匹配的旧 `BOOT_XNU.FLAG` 和 `trial.json` 开始。[打包入口](../../mk/30-storage.mk)在准备阶段前、[独立打包函数](../../scripts/lib/oneshot_bundle.py)在校验前先移除旧清单。最终参数含可选的 ` lab=1`，模型取 990 字节可打包、991 字节超限。准备、参数检查或打包失败时保留旧载荷，载荷替换后清单提交失败时留下新载荷。两种情况下都要经过 `Select`，清单必须缺失，发布端无法选中任何一对文件。只有本轮载荷和清单依次就绪才允许进入 `Open`。模型假设单写者、旧清单可移除、单文件替换原子可见。已启动试验的回收使用独立的 `armed.json`。

`RuntimeIsolation` 在打开存储前按程序核对诊断组件，并用独立的模式表检查是否恰好允许下列组合。每个程序都须带有自己的 launchd plist，信任模块中该程序的 CDHash 须恰好出现一次。

| 模型枚举 | 诊断程序与 plist | 额外 CDHash | 允许的路径 |
| --- | --- | --- | --- |
| `None` | 无 | 无 | RAM、普通持久化续启 |
| `Activation` | 仅 `bootlog` | `bootlog` | RAM |
| `Login` | 仅 `account` | `account` | RAM |
| `Auth`（`TRIAL_TRACE=auth`） | `account` 和独立的登录汇总程序 `loginlog` | `account`、`loginlog` 各一条 | RAM、UFS 登录 |

TLC 对三种会话各选一条无故障请求，分别穷举 4 种诊断模式、6 个文件的 64 个子集和 54 种 CDHash 组合，共 41,472 种。三个程序各自的计数为 0、1 或至少 2，另用布尔值表示是否混入其他摘要。缺件、混装、漏配、重复或多余的摘要都会导致拒绝。其他存储场景使用各模式的完整配置。字节级核对见[打包实现](../../scripts/lib/oneshot_bundle.py)和[组件回归测试](../../scripts/50-verify/test_resident_package_policy.py)。

| 路径 | 启动条件和写入边界 |
| --- | --- |
| 普通持久化续启 | `persistent` 选用 6144 MiB 窗口、原种子和 `data-persist=2`，省略 `q8b-ram`。仅允许写入与原种子匹配的 UFS Data 窗口。打开失败即拒绝。 |
| UFS 登录 | `signin` 要求已初始化的原始 UFS 卷、12256 MiB、`data-resume`、QFD3、显示和 UART、100 至 1440 秒、`auth` 双观察器、`q8b-login-trace=2`、`data-persist=2`、`data-fua=1` 和 `vm_compressor=2`。 |
| RAM 试验 | `setup` 要求 `data-resume`、差量包、显示开启、观察时间至少 100 秒，唯一的 `q8b-ram=1`、`data-persist=0` 和 `vm_compressor=2`。驱动再次核对 2,621,440 个 4 KiB 逻辑页和原生存储模式 0，页表分配成功后仅写入稀疏内存副本。 |
| 预配置卷 | `RAM_DATA_SEED` 选择配置卷 B（`Configured`），仅用于一次性 QFD3 RAM 试验。原卷 A（`Original`）与 B 的 APFS UUID 均须匹配内核。两卷的逻辑身份须不同，文件摘要也须不同。清单的 `seed_identity` 和试验前后 UFS 表头均绑定 A，`ram_seed_identity` 绑定 B。发布前还要回读原卷文件摘要。 |
| 独立初装卷 | `RAM_FIRST_INSTALL=1` 选择 `FirstInstall`。它复用 B 的双卷绑定，只允许使用 `Login` 或 `Auth` 观察器，省略 `lab`，要求先观察到空用户记录。 |

`SeedBinding` 分别核对打包声明和实际加载来源。仅配置卷 B 的 `Login`、`Auth` 带一个 `lab=1`，其余组合省略。预置、重复、误加或漏加均拒绝。四种模式都按所选卷的逻辑身份验收。B 必须具备种子回报能力，A 的 RAM 路径覆盖带 `ram_seed_report` 的内核。旧版单种子日志的兼容读取在模型范围外。见[种子约束](../../scripts/lib/ram_trial_binding.py)和[回归测试](../../scripts/50-verify/test_ram_trial_binding.py)。

RAM 驱动首次写入前的 `bootSeed` 独立于清单，重启后通过 BootLog 核对。要求本轮连续至少两份 PID 1 为 launchd 的快照，每份恰有一行 `[q8b-seed] identity=` 且与所选种子相符。模型用两槽覆盖最小通过条件，用三槽区分首槽、末槽和中途异常。A/B 装反、首尾单槽错配、中途变更后恢复、中间缺行或重复、仅一槽及观测中断都必须到达 RAM 写入后再被拒绝。身份只用 A/B 枚举。TLC 在四种模式、两种 RAM 来源和两个内存窗口上逐项注入这些故障，组件沿用完整配置。

`Isolation` 在每一步检查原种子和测试卷源文件，RAM 试验还保护整个 SHNGDATA 窗口（表头、位图、数据页，LBA 28362415..30983935）。重启释放 RAM 副本。主机在试验前后只读完整窗口，任一次短读或摘要不符均失败。该范围之外的一次性 ESP 请求、BootLog 和画面导出有各自的写入路径。见[打包参数](../../scripts/lib/oneshot_bundle.py)、[设备侧核对](../../scripts/40-deploy/dualboot-trial-device.py)和 [RamBlock 补丁](../../board/patches/ramblock/ram-trial.patch)。

`WriteEvidence` 用两次各需一页的写请求覆盖 2 GiB 和 3 GiB 常驻页分配上限、零字节复制、先完整后短写及先短写后完整，还单独枚举零次写入。大窗口额外检查容量不足、缺失 EFI 排除表和压缩器预留过大。对压缩实验盘，用整页作为保守分配上界，分别模拟解码失败和替换页扩容失败，确认旧页保留且失败次数累加。驱动的 `wr` 统计尝试次数，`fail` 累计失败。验收要求本轮最后已提交快照的 `[q8b-ram]` 行满足 `bytes>0`、`wr>0`、`fail=0`，其中 `bytes` 是常驻字节数。`NativeIdle` 将 `[data]` 的 `st/lba/pres/ld/wr/cm/er/pages` 均存在且全零抽象为一个条件。`Acceptance` 同时检查正常请求必须通过和各类故障必须拒绝。模型按结果抽象摘要、日志和页复制，实际计数依赖[快照采集](../../board/package/BootLog.c)和[日志验收](../../scripts/50-verify/verify-boot-logs.py)。

定时 RAM 试验还可能在 IOPlatformExpert 就绪前触发内核重启。若平台重启请求已失败，且早期日志仍持有 UFS 队列，`UfsOwnershipHandoff.DumpBeforePlatform` 描述原队列就地刷出 panic 后再经 PSCI 复位的路径。

### 同一 UFS 卷的两轮登录

三种会话都拒绝重置、初始化及重复参数。`SigninSafety` 要求两轮都匹配原始种子、有效表头、正代次和非空位图。替换种子、`lab`、任何 `q8b-ram` 参数或混入 RAM 清单字段都会阻止打开 UFS。每轮独立检查打包、清单发布、存储选择、写入提交和恢复后的证据。见[登录参数](../../scripts/lib/persistent_signin_check.py)和[设备侧检查](../../scripts/40-deploy/dualboot-trial-device.py)。

`SigninContinuity` 在第一轮通过后保留原卷和采集记录，第二轮重新打包并清零写入计数。两轮都要求持久化写入成功、图形会话使用 UFS、登录汇总完整且无失败事件。首轮先看到设置助理再进入桌面，账户观察器退出码为 0。次轮从登录页直接进入桌面，退出码为 18。模型用匿名标记表示观察者按标签确认建账、冷启动后同一账户手动密码登录及两轮 Finder 交互。真机验收需结合两份采集和现场确认。见[双轮验收](../../scripts/50-verify/verify-two-boot-signin.py)和[离线用例](../../scripts/50-verify/test_two_boot_signin_verify.py)。

`SessionEvidence` 单独模拟内核卷记录错误、末段桌面晚于采集窗口、授权事件错配登录进程和授权事件过晚。时序用代表性整秒表示。实际核验按每轮的 `autoreset` 推出最早查询时刻，使用原始时钟核对连续桌面的首槽。续启时若有明确的会话认证成功事件，还须核对 PID 和授权时间。

两轮的 `seed_identity`、`data_uuid`、`store_generation` 和引导顺序须相同。首轮 `store_after` 等于次轮 `store_before`，首次写入前、两轮之间、第二次写入后的 Data 全区摘要须两两不同。Ubuntu 启动标识也按三段衔接，两轮试验标签和 SHLOG001 启动标识分别去重。TLC 在任一轮注入单轮故障，另检查 11 种单轮证据各自成立、跨轮比对失败的情形。整个 `RamDataTrial` 共生成 176,260 个状态，其中 133,213 个不同。

## 调试与装机串口交互

[控制台](../../board/package/QcomMacosConsole.cpp)先检查 `q8b-hid=1`。缺少 `q8b-boot` 的试验沿用[打包入口](../../mk/30-storage.mk)和[打包脚本](../../scripts/lib/oneshot_bundle.py)的 `TRIAL_UART=1` 路径，要求 `q8b-uart=1` 和有效的 `q8b-`（兼容历史回放 `m3b-`）标签。串口网络覆盖 RAM 试验及通过 [qcom_macos_persistent_login](../../board/package/QcomMacosSignIn.h) 校验的 UFS 登录试验。两种试验都拒绝装机重启命令。

标准常驻允许单向发送已同步的 QBH1 回执，默认关闭命令 RX。`CommissionGate` 检查装机诊断收发须同时满足[编译开关](../../board/scripts/build-radxa-q8b-display.py) `QCOM_MACOS_BOOT_BENCH=1`、`q8b-commission=1`、非零 `q8b-boot`、`data-persist=2 q8b-apfs=1 data-fua=1` 和 `q8b-usb=1 log-display=1`。模型交叉枚举开关、启动代号、HID、RAM 和持久化模式，逐项注入其余配置错误，覆盖 `data-init-empty`、`autoreset`、`data-reset`、`q8b-login-trace`、`q8b-radio`、`q8b-uart`、`build-tag` 冲突。即使带齐试验串口参数，零代号也会拒绝。装机期间无线和串口网络请求均返回 `ERR`。

每个 28 字节请求都检查 `Q8I1`、标签、CRC32 和递增序号。装机标签取启动代号低 32 位的八位十六进制文本，模型假定 A、B 两轮后缀不同。序号 0 至 3 覆盖初始零、跳号、重复和回退。分发前即消费新序号，返回 `ERR` 或 ACK 写失败后重放也会被忽略。

`AckOrder` 检查装机键盘、指针、预览和重启的应答顺序。[主机](../../scripts/40-deploy/resident-uart-console.py)只确认同标签、同序号的 ACK。板端仅在收到精确的 `06 01 00 00 00 00 00 00` 且完整写出 `ACK … OK` 后尝试[调度有序重启](../../board/package/BootLog.c)。主机漏收不影响调度。调度失败后板端允许新序号，成功后本轮停止分发。`ConsoleProgress` 检查成功、拒绝、漏收及调度失败分支可达。串口 MMIO、字节流同步、CRC 算法、[预览解码](../../scripts/50-verify/test_resident_uart_console.py)和实际重启结果另行验证。

串口网络同样使用 `Q8I1` 请求。模型在握手与数据帧之间区分就绪、半包、完成、超时和校验失败。`NetworkGate` 检查试验范围，`NetworkProgress` 检查有效握手与帧分支可达，`FrameOrder` 检查完整接收后才确认帧。`LinkExpires` 验证失联后的断开路径。实际 FIFO 容量、IPv4 交换和输入调度由[串口测试](../../scripts/50-verify/test_uart_ipv4_peer.py)及[真机试验](../../docs/desktop-graphics-session.md#串口网络与初装复现)核对。

## 台架单轮试验调度

[BenchTrialCycle](./BenchTrialCycle.tla) 对应 [run-bench-trial.py](../../scripts/40-deploy/run-bench-trial.py) 持锁执行的一轮试验。QEMU 与板端检查并行，Data 摘要预读依赖板端检查。仅预检时两项汇合即结束。正式运行还要复核标签、载荷摘要、Ubuntu 启动标识、ESP 和 Data 表头及位图绑定。旧标签、绑定变化、摘要无效或缺少本轮串口 `BENCH READY` 均阻止发布。

[设备脚本](../../scripts/40-deploy/dualboot-trial-device.py) 发布后按同一标签提交临时 `systemd-run` 定时器。主机观察到 USB 消失与串口终态的先后次序任意。`BenchShutdown` 先等[串口解析器](../../scripts/40-deploy/trial-uart-console.py)报告本轮 `BENCH USB STOPPED` 或 `BENCH USB FAILED`，再接受完整的内核 `reboot: Power down` 行。过早的终态行会被忽略，证据不足时保留供电。

第 47 轮在串口报告关机约 2 秒后进入 UEFI。`Round47` 检查首次离线复查后、稳定等待期间收到 `UEFI` 的路径，要求直接进入 `Recover`，复查次数为 1，供电循环次数为 0。模型还允许在首次复查前或第二次复查后、最终决定前发现自启。只有始终未观察到自启且两次复查都确认 ADB 清单有效、目标缺席、原 USB 位置为空，才能执行一次供电循环。两条路径都要验证 Ubuntu 新启动、本轮采集、同标签 LIVE 和目标结果。

每条路径最多注入一个故障，`Choices` 检查并发顺序和稳定期两种选择都可达。时间只用于说明现场顺序，模型按事件推进。最终判断和发出供电命令合并为一步，两者之间的硬件竞态及实际延迟需真机核对。离线用例见[单轮编排](../../scripts/50-verify/test_bench_trial_cycle.py)和[关机决策](../../scripts/50-verify/test_bench_shutdown_policy.py)。

## 活性假设

`WF_vars(A)` 假设动作 `A` 持续可执行时最终发生一次有效推进。成功和失败均可构成推进。USB 模型允许主机始终缺席、断开后永不重连或持续发送命令。

| 模型与性质 | 进展条件与结论 |
| --- | --- |
| USB · `BootResolves` | `BootStep` 弱公平，固件和 init 的操作最终成功或报错。若初始化失败，另需重启请求最终到达固件。启动最终进入服务或默认引导。 |
| USB · `ExitReturnsToDefault` | `BootStep` 弱公平，且仅对已请求的重启假设 `Restart` 弱公平。假设返回 UEFI BDS 后固件能继续选择默认入口。回退、初始化或传输失败、超时、`reboot` 最终到达该入口。 |
| USB · `DownloadResolves` | `TimerStep` 弱公平。接收时每个有效数据块推进进度，停传则空闲计时推进，下载最终收齐或丢弃。 |
| USB · `FlashResolves` | `FileStep` 弱公平，挂起的本地 I/O 最终返回。成功、失败或断开后回到命令或等待连接状态。 |
| USB · `SilentHostRecovery` | 若连接、断开和报文活动最终停止，在上述四项弱公平条件下回到默认引导。两个时钟步代表空闲期限，持续活动可以推迟超时。 |
| USB boot · `SuccessRuns`、`PriorityRescue` | `LinuxStep`、`BootStep` 和已请求冷重启的 `Restart` 弱公平。传输和本地操作最终返回，冷重启到达固件，优先救援最终结束。无故障请求必须进入 `Running`，竞争标志必须先到 `USBRescue`。 |
| USB boot · `RuntimeFaultReached`、`FailureReturns` | 运行故障用例必须先到达 `Panic`。另假设 panic 后的 `Restart` 弱公平，拒绝后会话最终超时或重启，固件能继续选择默认入口。独立布局的临时内核校验失败或 DarwinBoot 返回时直接尝试默认引导，假设常驻内核与配套文件可用。若删除失败且文件仍在，后续重启依赖外部恢复动作 `Cleanup` 弱公平，即再次选择 QcomMacosStart 前存储恢复并清除残留。 |
| USB boot · `RestartReturns` | 成功运行和正常引导均可无限驻留。交接后若发生后续重启，固件最终回到原布局的默认入口。 |
| UfsPartitionSafety · `DeploymentResolves`、`InterruptionCoverage` | `Next` 弱公平。安装和更新最终到达各场景指定的结果。GPT 写入中断后重新探测，撕裂或主备不一致时拒绝。重装时只写完备表就断电，或写完主表后断电，若双表已匹配则到达 `Recognized`。只有最终回读通过才到达 `Done`。主备 GPT 写入中断场景须实际到达对应写入阶段。 |
| RecoveryDataReset · `Resolves` | `Next` 弱公平，假定 I/O 返回、场景指定的重启与再次选择发生。最多注入一次中断。中断必须经过 `PREPARED` 拦截，成功重建必须经过 `READY` 拦截和单独的完成确认。各路径到达预定的完成、只读检查、取消、拒绝或允许读日志状态。 |
| BootSlotUpdate · `Resolves` | `Next` 弱公平，假定下一次选槽和指定采样最终发生。有效回执在指定轮次转正，失配或缺失回执耗尽预算后回退。换盘、提交失败或稳定槽损坏须停止，用户取消须到达 `Cancelled`。 |
| NvmeBootStorage · `Resolves` | `Next` 弱公平，假定各次 I/O 与控制器等待最终返回。正常路径和允许继续的管理命令须到达 `Resumed`，身份失配和运行期首错须到达 `Rejected`。安装回读、可选管理命令与首错场景须实际到达相应步骤，冷启丢失 Data 的场景须在接受健康回执后到达 `ReadData`。重启场景须到达 `ResetFrom` 指定的最后一步。假定 PSCI 复位和下一轮引导成功，`Resumed` 只表示冷启回读通过。共享的 5 秒预算以阶段失败表示。 |
| PersistentDataBoot · `BootResolves`、`FreshAndResume`、`AutoReboots` | 对进行中的验收步骤施加弱公平。假设 I/O 最终返回，冷重启或固件回退能够完成，安排的下一轮确实发起。各轮到达默认入口，正常首启和续启都取得完整证据，故障续启保留 Data。独立布局在常驻文件可用、单次故障消失且满足续启条件时最终恢复。最后一次返回 Ubuntu 后可无限驻留。 |
| PersistentDataBoot · `NativeBoot`、`NativeRefusal` | 假设设置助理在无故障时完成建账，单次读盘故障或建账中断后发起下一轮。正常首装与更新后启动均可进入登录，持久性参数或介质错误阻止挂载。 |
| NativeApfsIO · `Resolves` | 假设每次 I/O 最终返回。所有请求到达预定的完成、错误或拒绝状态，重试场景必须经过指定的重试次数。 |
| RamDataTrial · `Resolves` | 假设有限的准备、写入、重启与核对步骤最终推进，所有路径到达通过或拒绝的终态。 |
| UartDebugConsole · `Resolved`、`LinkExpires` | 对待处理请求和失联链路施加弱公平。每个请求最终被忽略或得到分发结果，装机请求还会完成 ACK 处理及适用的重启调度尝试。失联链路最终断开。允许串口一直空闲。 |
| BenchTrialCycle · `Round47`、`Resolves`、`Success` | `Next` 弱公平，等待最终得到结果或超时。稳定期自启直接回收。每轮最终结束，正常运行通过，仅预检停在 `Checked`，恢复或验收异常到达 `Failed`。 |
| DpuAsyncVBlank · `Resolves` | `Next` 弱公平，每笔请求只注入有限次异常采样。三条正常路径都要依次完成三个队首并归还 GOP。竞态允许看门狗、取消或关机先到，最终完成恢复或在恢复证据不足时保留租约。 |
| BootPipelineLifecycle · `AlwaysRecoverable`、`FailsafeReachesFastboot`、`HealthyBootRearms` | 假设 `Recover`、`SelectAutoBoot`、`BeginAutoBoot`、`EnterFastboot`、`LaunchMac`、`EdlOrMenuRecover` 弱公平。连续失败达到阈值后的回退依赖 `EnterFastboot` 推进。 |
| FastbootProtocol · `AlwaysReturnsToIdleOrAction` | 原 UEFI 模型假设 `FinishFlashCommit`、`CompleteAction`、`ClientDisconnect` 弱公平，持续等待数据时允许依靠外部断开退出。 |
| UfsOwnershipHandoff · `EventuallyPersistsOnPanic` | 假设 `FlushBootLogOnPanic`、`QuiesceForPanicDump`、`DumpPanicToEarlyLog`、`PsciResetAfterPanic` 弱公平，检查 panic 后至少完成刷日志或转储。 |

旧模型中的 `bootNextSticky` 是模拟重复进入 `05c6:900e` 的故障假设，与模型中的 `bootNext` 值独立。仅凭 `900e` 现象无法确定 NVRAM 中的 `BootNext` 粘滞。移除 `EdlOrMenuRecover` 的弱公平假设后，模型允许一直停在 `Crashdump900E`。`AlwaysRecoverable` 依赖外部 EDL 或启动菜单干预最终奏效，真机恢复能力仍需单独实测。

`RenderChannelLifecycle.Recovery` 假设有限工作量最终结束且存在可调度的下一步。它检验所有已打开连接最终关闭，映射得以回收。显示成功另由真机客户端、交换计数与像素快照验证。

## 执行方式

```sh
# 相对项目根目录，使用本地 TLC
python3.13 ./scripts/lib/verify_tla_conformance.py

# 分别运行统一部署、线刷交接、离线恢复与独立 NVMe 模型
python3 -B ./scripts/lib/verify_tla_conformance.py --model StorageInstall
python3 -B ./scripts/lib/verify_tla_conformance.py --model CableInstall
python3 -B ./scripts/lib/verify_tla_conformance.py --model RecoveryInstall
python3 -B ./scripts/lib/verify_tla_conformance.py --model NvmeBootStorage

# 分别运行 Data 重建和启动槽更新，再验证源码变体与模型反例
python3 -B ./scripts/lib/verify_tla_conformance.py --model RecoveryDataReset
python3 -B ./scripts/lib/verify_tla_conformance.py --model BootSlotUpdate
python3 -B ./scripts/50-verify/test_storage_recovery_tla.py -v

# 宿主机入口
./unixnu verify-tla --backend host

# 或在 Docker 容器内
make QCOM_MACOS_BACKEND=docker verify-tla
```

每次检查在独立临时目录中运行模型和配置副本，状态与反例随该次运行回收。入口启用 TLC 默认死锁检查，并保留既有静态一致性检查。

下表保留早期宿主按 `--model` 单独运行的历史计数和[静态检查](../../scripts/lib/verify_tla_conformance.py)范围。动态容量、扩展写入范围和新增模型的计数以本次统一验收输出为准。

| 模型 | generated | distinct | 静态检查 |
| --- | ---: | ---: | --- |
| `UfsPartitionSafety` | 3790 | 1875 | `check_ufs_plan` 核对归档 XML 配置、主备 GPT 与 CRC、两份 rawprogram、空补丁、Data 独立打包、SHNGROOT v2、LUN 0 与板端建账。 |
| `NvmeBootStorage` | 32533 | 28790 | `check_nvme_plan` 核对两种原生扇区、四组容量、物理末 LBA、APFS 几何、首装发布顺序、有线更新提交、XNU 命名空间绑定、历史日志读取和 GPT 复核失败后的写入保护。关机顺序由 TLC 检查，源码顺序人工核对。 |
| `RecoveryDataReset` | 3694 | 3322 | `check_recovery_data_reset` 核对同盘 ESP、System 首片与完整检查的选择、事务页和 Data 范围、板端制卷和封卷顺序，以及普通启动的事务页检查。 |
| `BootSlotUpdate` | 5588 | 5368 | `check_boot_slot_update` 核对离线维护条件、载荷和版本绑定、双页提交、试启动预算、双回执及回退。 |
| `BootPipelineLifecycle` | 4111002 | 111296 | `check_apfs_payload` 和 `check_boot_pipeline_conformance` 核对通用 ESP 的参数与回执、父盘与主备 GPT 校验、UFS 与 NVMe 的 RTC 预留和交权顺序、内核时钟注册及回退重试。 |
| `PersistentDataBoot` | 6131 | 5859 | `check_data_boot` 核对原生挂载与旧版初始化的准入条件。三块 RAW 夹具使用真实稀疏解析和读回逻辑，模拟系统与 ESP 传输及模板目录检查，覆盖写入中断、重试和更新前后身份变化。 |
| `NativeApfsIO` | 2356 | 2097 | `check_native_io` 比对驱动 GPT 表、分块边界、LUN、重试、FUA 和同步顺序。 |

`tla2tools.jar` 默认按 `$TLA2TOOLS_JAR` → `~/.local/share/tla/tla2tools.jar` → `/opt/homebrew/share/tla/tla2tools.jar` → `/opt/tla/tla2tools.jar` → `./tools/tla2tools.jar` 顺序探测。

## 独立 RAM Data 关机快照

[验证脚本](../../scripts/lib/verify_tla_conformance.py)调用 [RamDataSnapshot](./RamDataSnapshot.tla) 检查两次独立启动之间的 RAM 卷复用。开发模式的 UFS `signin` 继续按 [RamDataTrial](./RamDataTrial.tla) 的建账、持久化变更和续启条件验收。空卷首次设密另需[初装证据](../../docs/desktop-graphics-session.md#apfs-错误的调用进程和原始容器)。

试验固定 `TRIAL_SESSION=setup`、`TRIAL_TRACE=auth`、12,256 MiB 和 `q8b-ram=1 data-persist=0 vm_compressor=2 q8b-login-trace=1 log-reserve=1024`。首轮 `RAM_SNAPSHOT=save` 对应 `trial.json` 的 `snapshot="save"` 和唯一的 `q8s=1`，次轮 `restore` 对应 `snapshot="restore"` 和 `q8s=2`。默认省略该字段和选择器，模型在 `Off` 结束。缺一项、重复选择器、两者冲突或固定参数偏离时拒绝快照请求。

### 三段写入范围与提交顺序

`WindowSafety` 按 LUN 0 的 4 KiB 绝对 LBA 检查左闭右开区间。双系统 sda3 占 `[23658752,31246080)`，SHNGROOT 占开头 4,297,728 块，后留至少 1,024 块。每次传输须完整落在下表同一段，跳过段间空隙、原 SHNGDATA `[28362415,30983936)` 与画面导出和日志 `[31172352,31246080)`。

| 物理区间 | 块数 | 用途 |
| --- | ---: | --- |
| `[27957504,28123392)` | 165,888 | 首块提交头，随后 165,887 块存内容 |
| `[28133632,28362240)` | 228,608 | 压缩内容续写 |
| `[30999040,31031552)` | 32,512 | 压缩内容末段 |

`SaveOnly` 和 `WriteOrder` 要求主机预检与内核启动检查均确认三段全零。正常关机依次完成 `sync`、卸载、缓冲清理、压缩计长和三段空白复查。总计 427,008 块，零记录或内容超过 427,007 块时保留空白。只有 `save` 可依次写内容。同步成功后读回载荷，摘要与压缩计长时的结果一致，才以单块 FUA 提交头。每段末尾都可注入中断，另覆盖非正常关机、同步或回读失败、提交前断电、撕裂头和 FUA 失败。完整快照及中断留下的内容均阻止再次保存。

### 恢复与双轮验收

冷启动清空 RAM。`NoFallback` 要求先匹配独立的首轮回执、来源标签和逻辑种子，再校验载荷长度、摘要和解码结果，全部通过才允许挂载。失败时终止恢复，确保原始种子和 SHNGDATA 均无法替代失败的快照。`Isolation` 与 `WriteOrder` 检查原卷和两份种子始终完整，恢复轮的快照头与内容全程只读，挂载后的第二次修改仅进入 RAM。

`Acceptance` 要求两轮启动标识和标签分别不同，两轮显示通过，原始 Data 四次全区摘要一致。首轮在 RAM 卷创建并读回带本轮标签的 `.q8b-snapshot-v1`，次轮从恢复卷读回同一来源标签，缺失或陈旧的标记均无法通过。

## Adreno 690 GPU 生命周期

[AdrenoGpuLifecycle](./AdrenoGpuLifecycle.tla) 从时钟、故障中断、SMMU、HFI、GX、PAS 和两次 CP 回读推进到服务发布。自测和 WindowServer 共用一个命令环，当前提交必须在原地址空间内完成，之后才能切换页表。`HardwareProof` 要求两个客户端各有一次完成记录。

关机先停止接纳新作业，允许在途作业完成，收到 GMU 休眠应答后再确认 GX 下电。初始化或排空中途失败时，硬件已引用的页表和缓冲保留到平台复位。`DrainBeforeSleep`、`PowerSequence` 和 `Lifetime` 检查这些时序，`Recover` 检查有限试验最终到达复位。模型覆盖单次冷启动，硬件读回及进程归属由[真机验收](../../scripts/lib/adreno_gpu_log.py)核实。

- `display` 使用原始空卷的 RAM 副本，取 `seed_identity`，省略 `lab`。通过时终态为 `DisplayPassed`。
- `desktop` 使用 `lab=1` 的预置卷，取 `ram_seed_identity`。两轮均须有桌面证据，观察者按各自标签确认同一预置账户的原生手动密码登录和 Finder 交互，才到达 `DesktopPassed`。

模型将同一段内的连续传输合并，枚举单块、两个段尾、跨各段尾一块、恰好写满和超容一块。摘要用内容相等关系表示，登录和文件读回用观察结果表示。`Resolves` 在 `Next` 弱公平假设下要求每个场景到达指定终态。实际 UFS 持久性、压缩格式和两轮登录由宿主测试与实机采集核对。

## DPU 直接扫描输出

[DpuDirectScanout](./DpuDirectScanout.tla) 的直扫范围限于 `q8b-gpu=4 q8b-dpu=2`，沿用已核验的 VIG2、CTL2、LM2 和 INTF6，输入为全屏 1920×1080 线性 BGRA，行跨度 7,680 字节。只读探测、管线未知或显示流与 UFS、USB 共享时，`ProbeSafety` 要求保留固件状态。模型让三个不同的最终 IOSurface 轮用两个 IOVA 槽，第三帧重用第一帧的地址并绑定新页，每次最多一笔翻页在途。

| 阶段 | 模型判据与实现 |
| --- | --- |
| 接管与新帧 | `PublishTable` 对应 `prepare()` 安装仅映射 GOP 的 CB4 页表。`Pin` 固定新描述符，`Reserve` 核对当前 WindowServer 的整帧写记录、有序物理页和新 fence，取得写入保护租约。`ProducerDone` 要求同一票据的硬件进度达到目标并完成作业回收。此后 `Map` 才能发布 IOSurface 叶项，`VerifyMap` 回读通过后才提交。见 [reserveLocked](../../board/package/RadxaQ8BAdrenoClient.cpp) 和 [flip](../../board/package/RadxaQ8BDpu.cpp)。 |
| 重复呈现 | `Admission` 穷举四项检查的 16 种组合。仅当 IOSurface 和 IOMemoryDescriptor 分别与前台帧持有的对象相同、当前 IOVA 与管线复核通过、映射逐页复核通过，才走 `Repeat`。`RepeatHold` 要求仅记录此次重复，保留原租约和映射，禁止新增 fence、pin 或 flip。正常路径每帧重复一次，竞态路径可跳过重复。 |
| 普通翻页 | `Confirm` 要求本次提交自己的锁存和旧读排空证据。即使地址重用，旧回执和单独的 flush 清除都不足以归还旧页。`UnmapOld` 包含旧槽撤映射和 TLB 同步，随后 `ReturnOld` 归还描述符与租约。见 [RadxaQ8BDpuPipe](../../board/package/RadxaQ8BDpuPipe.h)。 |
| 直扫后停机 | `Close` 停止接纳新帧，已通过生产者检查的在途翻页可完成。切回 GOP 并确认排空后，`DisableCB4` 恢复固件控制位，`SyncCB4` 完成失效与同步，`RestoreCB4` 恢复并核对固件寄存器、故障状态和路由独占。`ReleaseTable` 释放页表后，`ReturnOld` 才归还最后一帧。`Stopped` 要求固件 CB4 已确认，页表、直扫映射、pin 和租约全部释放。见 [restoreLocked](../../board/package/RadxaQ8BDpuSmmu.h)。 |

模型用一个页标识表示 2,025 个有序的 4 KiB 页逐项相等。驱动用指纹筛选写入记录，逐页比对 GPU 导入与 IOSurface，建立映射后再回读 CB4 叶项并核对指纹。模型按帧重新编号递增的生产者 fence，合并同一票据的轮询。`Race` 包含生产者、页序、fence 或回收证据不符，以及停机与翻页交错。恢复结果未确认时，`FaultRetention` 冻结软件持有状态，允许硬件迟到锁存。错误后的成功回滚、复制回退均在直扫成功判据之外。

`Drain` 假定 `waitLatch()` 核对本次地址和帧边界、再跨一帧复核后旧 DMA 已排空。TLC 检查该假设下的所有权顺序。寄存器写入与失效时序由[管线测试](../../board/scripts/test_radxa_q8b_dpu_pipe.cpp)和 [SMMU 测试](../../board/scripts/test_radxa_q8b_dpu_smmu.cpp)模拟，实际取数、硬件帧进度、零复制和关机结果仍需[同轮实机验收](../../scripts/lib/dpu_scanout_log.py)。

## DPU 硬件 VBlank 与异步翻页

[DpuAsyncVBlank](./DpuAsyncVBlank.tla) 覆盖 `q8b-gpu=4 q8b-dpu=3` 的新帧提交。沿用 [DpuDirectScanout](./DpuDirectScanout.tla) 的生产者、映射与租约前提，假定每次提交前已完成校验。IOMFB 的请求编号依次为 1、2、5，三个不同的页集轮用两个 IOVA。任一时刻最多一笔翻页在途，第三笔复用第一笔地址。

| 阶段 | 模型检查 |
| --- | --- |
| 提交与中断 | `Submit` 写入 VIG2、触发 CTL2 并记录 INTF6 帧号。`Arm` 记录 IRQ 序号基线。模型额外允许两步间的提前中断，实机由同一中断锁保护这两步，物理帧仍可前进。中断只发布采样并唤醒工作循环。见[中断源](../../board/package/RadxaQ8BDpuIrq.h)和[显示驱动](../../board/package/RadxaQ8BDpu.cpp)。 |
| 工作循环确认 | `CheckIRQ` 每次只消费一份新的 INTF6 快照。采样首尾帧号相同、相对提交基线向前、CTL2 的 VIG2 刷新位已清、VIG2 地址匹配，工作循环再从同一帧复核这些读数。先前的忙样本在刷新位随后清除时仍然失效。见[管线确认](../../board/package/RadxaQ8BDpuPipe.h)。 |
| 呈现时间 | `Capture` 按请求代次保存首个帧号稳定、地址匹配且刷新位已清的 INTF6 边沿。工作循环仅因回读跨帧而重试时可保留首戳。丢 IRQ、中断采样跨帧、首戳之后的忙或地址矛盾、工作循环回读矛盾都会使本代转为 `Discarded`，随后用最终确认边沿作为呈现时间。 |
| 归还与完成 | `ReturnOld` 在确认后撤去旧映射、同步 TLB、归还旧租约。`Finish` 只完成仍匹配的队首。IOMFB 的 `pendingSwapTime` 使用 `shown`，`relbuf` 的 `pendingSwapAbsTime` 使用 `reported' = consumed`。归还和完成计数均依赖最终确认。后到的 IRQ 无法改写这两个时间。见 [IOMFB 补丁](../../board/patches/gpu/radxa-q8b-dpu-display.patch)。 |
| 取消、超时、停机 | 完成、取消或进入关闭流程时清空本代时间戳。取消移除原队首，迟到的工作不能完成后继请求。超时保留原队首供恢复后重试。关闭期间停止提交和完成，屏蔽并同步中断，等待刷新位清除。确认 GOP 排空与 CB4 恢复后才归还全部租约。若无法确认恢复成功，进入 `Retained`，即使硬件迟到锁存也保留可能在用的页。 |

按 Linux v6.12 `dpu_encoder_phys_vid_vblank_irq` 处理视频模式刷新的思路，模型假定合格的 VBlank 边界已经结束旧面取数，普通翻页可在该次工作循环归还旧面。TLC 以独立的 `scan` 和 `irq.owner` 记录硬件取数与本次有效锁存，工作循环只读取驱动可见的字段。实际 DMA 排空时序与 1080p 每秒新帧数由真机验收。

### 模型测试

[`DpuAsyncVBlank.cfg`](./DpuAsyncVBlank.cfg) 随 `verify-tla` 执行。模型把无符号帧计数器缩为 3 位，从 7 开始跨零，差值 1–3 表示向前。IRQ 序号代表时间先后。`Confirmation` 与 `RetirementOrder` 中的 `PresentationOrder` 检查请求代次及 `上次 reported ≤ armed.serial < shown ≤ consumed`。上次释放序号是上次呈现序号的上界，因此只需保存一笔在途时间戳就能检查呈现严格递增。

`Fast` 每笔前进一帧，`Skipped` 每笔前进两帧但只收到一次中断，两者的呈现与释放序号均为 1、2、3。`Coalesced` 每笔在同一次唤醒前依次处理两个干净边沿，呈现序号须为 1、3、5，释放序号须为 2、4、6。三条路径都必须完成三笔翻页。模型检查事件顺序，实际中断时钟、硬件刷新率与独立新帧率需分别实测。

`Race` 允许中断、工作循环、看门狗、取消与停机交错。`WorkerCoverage` 检查确认与队首完成的允许条件，并注入工作循环回读跨帧、刷新位仍忙和地址不符三种情况。`RaceCoverage` 要求提交期间的提前中断、同帧或逆序计数、跨帧采样、地址不符、欠载、其他中断源、丢失中断、地址复用时重放旧 IRQ 和迟到唤醒均可执行。`RecoveryCoverage` 检查恢复成功、保留租约及故障后硬件继续取数的路径。三组测试用 `ENABLED` 检查可达动作，移除必要分支会触发违例。

## 有线以太网与无线蓝牙交接

[WirelessRadioHandoff](./WirelessRadioHandoff.tla) 检查 Wi-Fi 启动、蓝牙固件装载与所有者交接。USB 和 H4 共用同一控制器，交接依赖旧所有者完成清理。H4 重开需要同一物理接口，并在向系统发布之前收到硬件初始化应答。应用的联网与 BLE 双端确认分别取证。

[DualPortEthernet](./DualPortEthernet.tla) 检查 TC9563 的两个物理功能。主机先核验 DMA 页和地址转换，再允许就绪端口成为总线主控。只有全部就绪端口均排空、主控已关闭，驱动才回收缓冲区。断链、停止失败、部分端口初始化失败和并发退出均纳入状态空间。

两次有线联网探测必须绑定同一个端口，分别取得该口发送和接收的物理增量。拔线、采样中断或联网失败会清空连续成功记录。模型将寄存器应答和有限等待抽象为事件，假设试验最终请求退出。实际协商、网络应答和日志时序按 [有线与无线回放](../../docs/ethernet-wifi-bluetooth.md#回放)核实。

## Iris 视频硬件编解码

[IrisVideoCodec](./IrisVideoCodec.tla) 用每种格式两个帧号模拟 8 位双格式和 HDR10 单格式回环。协商像素布局、配置帧率后才能启动队列。固件可以按任意顺序归还 RAW 输入和输出压缩样本，两者齐备后才能交付这一帧。HDR10 路径在编码排空、输入归还且确认 Main10 PQ、MDCV 和 CLLI 后才进入解码。失败退出时仍有在途帧就保留 DMA 映射。全部帧完成编解码、像素核对和映射回收后才能通过。电源恢复、固件响应和实际吞吐见[视频验收](../../docs/iris-video-codec.md#真机验收)。
