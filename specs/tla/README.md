# TLA+ 完备性校验规约说明

TLA+ 用于**设计期完备性校验**。TLC 穷举有限模型的可达状态，检查不变量、动作顺序、死锁和给定假设下的活性。新增 USB 路径的验证判据都在规约与 TLC 配置中。实际枚举、传输、重启及恢复效果需要真机证据。原有 UEFI `Q8BFastboot.efi` 直接解析磁盘 GPT，执行块对齐与容量校验。

| 规约 | 核心建模对象 | 关键 Safety / Liveness 完备性判据 |
| --- | --- | --- |
| [UfsPartitionSafety.tla](./UfsPartitionSafety.tla) | LUN 0 4K 扇区布局（`StandaloneEDL` 512 MiB ESP + `userdata 131328..31246079` 与 `DualBootDev`）、`SPI-NOR/XBL/UEFI` 只读、备份与 `bps=512` 挂载 | `SpiNorBootloaderImmutable`、`DualBootUbuntuImmutable`、`EarlyLoggerBounded`、`RootImageImmutableAtRuntime`、`EspMountSectorSize512`、`LoopDetachedOnPowerCycle`、`BackupBeforeMutate` |
| [UfsOwnershipHandoff.tla](./UfsOwnershipHandoff.tla) | UFSHC `0x01d84000` 权属交接、`apps_smmu` 1 MiB `CB[0]` 旁路、`BootLog` 与 panic 导出时序 | `MutualExclusionOwner`、`QuiesceBeforeRebind`、`SmmuBypassPreserved`、`PanicFlushOrder`、`NoCrashdumpWarmReset`、`EventuallyPersistsOnPanic` |
| [BootPipelineLifecycle.tla](./BootPipelineLifecycle.tla) | Docker/Host 构建、EDL 包发布、常驻 `AUTO_BOOT.FLAG` 与双系统 `BootNext 000A`、`BOOT_FAIL.CNT >= 3` 回退到 Fastboot、`Crashdump900E` 故障注入与外部恢复假设 | `DualBootOrderPreserved`、`AdtSidecarConsistency`、`GicSgiValidForSc8280xp`、`StandaloneAutoBootPersistent`、`DualBootOneShotConsumed`、`FastbootFailsafeBounded`、`AlwaysRecoverable`、`FailsafeReachesFastboot` |
| [FastbootProtocol.tla](./FastbootProtocol.tla) | UEFI Fastboot 传输与状态机（`Idle`→`HandshakeOK`→`Downloading`→`ReadyToFlash`→`Flashing`→`ActionPending`）、任意断连恢复、`boot` 不覆写 `kernel.macho`、仅用 `ColdReset` | `NoPartialFlashCommit`、`NoStaleDownloadAfterDisconnect`、`KernelGoodPreservedOnRamBoot`、`ColdResetOnly`、`AlwaysReturnsToIdleOrAction` |
| [UsbFastbootLifecycle.tla](./UsbFastbootLifecycle.tla) · [TLC 配置](./UsbFastbootLifecycle.cfg) | Q8B 一次性 Linux EFI stub、FunctionFS 断开与重连、ESP 单文件替换、超时及重启 | `BootSelection`、`EntryOrder`、`OneShot`、`NoStaleDownload`、`CompleteFilesOnly`、`OnlyRenamePublishes` 及下表五项活性 |
| [FastbootBootLifecycle.tla](./FastbootBootLifecycle.tla) · [TLC 配置](./FastbootBootLifecycle.cfg) | 独立 Linux initramfs 中的 USB `fastboot boot`、一次性发布、Q8BStart 消费、DarwinBoot 读取和运行失败恢复 | `DefaultsPreserved`、`CompleteDownload`、`OneShot`、`PublishOrder`、`LoaderOrder`、`VerifiedHandoff`、`FaultDisposition` 及下表五项活性 |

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
| 入口优先级 | 固件选择 Q8BStart 时消费 `BootNext`。另有 `USB_FASTBOOT.FLAG` 时优先进入 USB 救援，保留已发布文件。假设这次救援空闲退出，双系统按原顺序回 Ubuntu，独立布局下次选择 Q8BStart 才处理待执行文件。 |
| 一次性消费 | Q8BStart 读取后删除并复查。删除报错、文件仍在或回读异常均阻断交接。只有删除成功且复查为 `EFI_NOT_FOUND` 才解压，依次校验载荷头、解压结果、长度、CRC 和 XNU。 |
| 交接与恢复 | 内存卷仅用下载内容提供 `kernel.macho`，配套文件来自原 ESP。`attempts` 计入失败调用，`received` 仅在 DarwinBoot 读完整个内核后记录其身份。读取中断、读完后返回错误和跳转后 panic 分别检查。每个请求最多调用一次，所有状态均保持 ESP 原内核、配套文件、`BootOrder` 和 `AUTO_BOOT.FLAG`。 |

模型假设单写者、同目录改名原子可见，已同步的发布与经确认的删除在正常冷重启后有效。格式、压缩和校验按成功或错误结果抽象。字节级解析、FAT 断电持久性及实际硬件交接需单独验证。双系统下若删除失败或 USB 救援优先，Ubuntu 默认引导会绕过残留的 `FBBOOT.LZ4`。后续人工重选 Q8BStart 仍可能遇到该文件，超出本次普通重启的检查范围。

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
| USB boot · `RuntimeFaultReached`、`FailureReturns` | 运行故障用例必须先到达 `Panic`。另假设 panic 后的 `Restart` 弱公平，拒绝后会话最终超时或重启，固件能继续选择默认入口。独立布局的临时内核校验失败或 DarwinBoot 返回时直接尝试默认引导，假设常驻内核与配套文件可用。若删除失败且文件仍在，后续重启依赖外部恢复动作 `Cleanup` 弱公平，即再次选择 Q8BStart 前存储恢复并清除残留。 |
| USB boot · `RestartReturns` | 成功运行和正常引导均可无限驻留。交接后若发生后续重启，固件最终回到原布局的默认入口。 |
| BootPipelineLifecycle · `AlwaysRecoverable`、`FailsafeReachesFastboot` | 假设 `Recover`、`EnterFastboot`、`LaunchMac`、`EdlOrMenuRecover` 弱公平。连续失败达到阈值后的回退依赖 `EnterFastboot` 推进。 |
| FastbootProtocol · `AlwaysReturnsToIdleOrAction` | 原 UEFI 模型假设 `FinishFlashCommit`、`CompleteAction`、`ClientDisconnect` 弱公平，持续等待数据时允许依靠外部断开退出。 |
| UfsOwnershipHandoff · `EventuallyPersistsOnPanic` | 假设 `FlushBootLogOnPanic`、`QuiesceForPanicDump`、`DumpPanicToEarlyLog`、`PsciResetAfterPanic` 弱公平，检查 panic 后至少完成刷日志或转储。 |

旧模型中的 `bootNextSticky` 是模拟重复进入 `05c6:900e` 的故障假设，与模型中的 `bootNext` 值独立。仅凭 `900e` 现象无法确定 NVRAM 中的 `BootNext` 粘滞。移除 `EdlOrMenuRecover` 的弱公平假设后，模型允许一直停在 `Crashdump900E`。`AlwaysRecoverable` 依赖外部 EDL 或启动菜单干预最终奏效，真机恢复能力仍需单独实测。

## 执行方式

```sh
# 相对项目根目录，使用本地 TLC
python3.13 ./scripts/lib/verify_tla_conformance.py

# 宿主机 Make 入口
make Q8B_BACKEND=host verify-tla

# 或在 Docker 容器内
make Q8B_BACKEND=docker verify-tla
```

每次检查在独立临时目录中运行模型和配置副本，状态与反例随该次运行回收。入口启用 TLC 默认死锁检查，并保留既有静态一致性检查。

`tla2tools.jar` 默认按 `$TLA2TOOLS_JAR` → `~/.local/share/tla/tla2tools.jar` → `/opt/homebrew/share/tla/tla2tools.jar` → `/opt/tla/tla2tools.jar` → `./tools/tla2tools.jar` 顺序探测。
