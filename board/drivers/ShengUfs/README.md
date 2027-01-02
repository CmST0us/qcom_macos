# ShengUfs

Qualcomm SM8550 UFS transport and persistent APFS/root storage driver for UniXNU.

- Supports 16 KiB CPU + 4 KiB SMMU hybrid operation, Stage-1 WB-IS coherent DMA, Auto-Hibern8, pipelined multi-slot `readv`, runtime-only UFS WriteBooster flag enablement, non-quarantining QSEE RPMB pass-through (`native_ufs_rpmb_transfer`), 96 MiB coherent WCN7850 Wi-Fi DMA, and 16x64 MiB DPU SMMU slots with per-range `TLBIVA`.

Build and interface details: [documentation](https://unixnu.com/drivers/sheng-ufs). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).

## Q8B 原生 APFS Data

布局 v3 使用 `q8b-apfs=1 data-persist=2 log-reserve=32`。驱动使用 READ CAPACITY(10)，返回饱和值时改用 READ CAPACITY(16)。按 4096 字节块计，Data 始于 LBA 4430080，结束于 `floor(LUN0 块数 / 256) × 256 − 256 − 8192`（不含）。备 GPT 表头放在物理末 LBA。原板容量为 31,246,336 块，对应 Data 26,807,808 块。

`NativeUfsData` 在主备 GPT、恢复事务页和首块 NXSB 校验通过后，将 `macos-data` 发布为独立可写设备。`data-fua=1` 使每次写入都带 FUA。同步请求等待在途传输完成并刷新 UFS 缓存。

`NativeUfs.cpp` 统一注册 UFS 类。设备发布后 `native_qcom_macos_apfs_active()` 返回 1。挂载时调用 `native_qcom_macos_apfs_volume(device, path, size, bytes)`，主父链通向该设备的可写 `AppleAPFSVolume` 唯一且 BSD 节点就绪时，函数返回 1 并给出设备号、设备路径与分区字节数。失败返回 0。

在本目录运行 `python3 -I -B ./tests/check_qcom_macos_layout.py`，用内存 LUN 验证设备发布、卷选择、数据与日志边界以及旧版开发布局。

## Q8B 恢复与 J3 NVMe 启动

启动器和常驻内核分别在读取启动回执和开放原生 Data 前核对 System 保护区末页。读失败或发现 `Q8BREC01` 时保留现场，重新运行发起事务的恢复程序。完整核对新卷并执行 `FINISH` 清页后才允许正常挂载。

独立 [Recovery](../../../docs/recovery.md) 通过专用构建选择 [QcomMacosRecoveryStorage](./QcomMacosRecoveryStorage.h)。UFS 使用 `q8b-nvme=0 q8b-ufs-lun=0`，事务中的 NSID 为 0。J3 使用 `q8b-nvme=1` 及实际 `q8b-nsid`。RAM Data 只供恢复系统启动。第一次写入前核对 PREPARED、控制器序列号摘要、容量与分区边界。制卷工具按窗口容量运行 `newfs_apfs`。辅助卷卸载后驱动排空 I/O，关闭 Data 写入，验证 NXSB，单独提交并回读一页 READY。普通启动在 FINISH 清除事务后恢复。

独立 NVMe 镜像通过 `q8b-nvme=1` 选择 [PCIe2a](../../package/RadxaQ8BNvmePcie.cpp) 和 [NVMe 控制器](../../package/QcomMacosNvmeHost.cpp)。J3 可直连，或通过 ASM1182 的 `01:00.0 → 02:03.0 → 03:00.0` 路径接入。固件完成链路训练和资源分配。内核接管时核对桥窗口、BAR、活动命名空间和 EFI 传入的 `q8b-nsid`，按 512 B 或 4096 B 读取两份 GPT，再向 VerifiedRoot、APFS 和启动日志提供 4096 B 块。日志位置和 Data 容量取决于实盘末尾，写入范围由各自窗口限定。

启动时，[BootLog](../../package/BootLog.c) 从已验证的日志窗口复制上一轮记录，供 `kern.unixnu_prev_log` 读取。若控制器已完成命令、队列标识正确且仍就绪，旧日志中的不可恢复读错误和未写入块只会使本次副本失效。控制器超时、致命状态或异常完成项会停止该控制器上的后续 I/O。

运行期间，NVMe 写入、主备 GPT 复核和 Data 停用时的最终刷新共用同一把锁。复核失败后，驱动在本次启动期间拒绝 Data 和日志写入，读请求仍可提交给就绪的控制器。复核时已在等待的写请求也须重新检查窗口。

**SN530 持续负载。** [控制器](../../package/QcomMacosNvmeHostController.h)按 Identify 的厂商、型号、功耗状态描述符、进入与退出延迟和温控范围选择策略。仅对匹配的 WD SN530 写入易失特性并回读。PS2 用于有 I/O 的时段，APST 在空闲 50 ms 后允许进入 PS3。若已有空闲表，保留原表。两级温控取 338/343 K 与现有有效阈值中的更低值。

已核实空闲表的 SN530 在常规数据命令之间采样 SMART。控制器和 Data 使用同一块 DMA 中转区，管理读只在上一条命令完成后发起。达到温控区间时，按已完成的读写字节数和自然空闲时间安排短暂休息。旧日志回读与同步请求直接使用各自的路径。所有写命令带 FUA。设备返回可选功能不支持时，主机须核实完成项标识、消费该完成项并确认控制器就绪，才能继续常规 I/O。传输失联、超时和完成项错配触发本次启动内的停机，保留在途 DMA 内存。

**关机与回放。** XNU 正常卸载并排空缓冲后，由[原生卷回调](../../package/BootPayload/NativeRamBlock.cpp)同步 Data。[平台复位入口](../../package/BootReset.c)在正常关机或重启的 PSCI 调用前关闭请求入口，排空单个在途请求，刷新控制器、删除 I/O 队列并等待关机完成。装机版通过串口保留 [SMART 和首错现场](../../../docs/milestones.md#nvme-持续读写与温控)。串口用缓存副本，存储失联时仍能输出证据。

在项目根运行 `python3 -I -B ./board/scripts/test_qcom_macos_nvme_host.py` 验证命令队列和异常处理。用 `python3 -I -B ./board/drivers/ShengUfs/tests/check_qcom_macos_layout.py` 验证历史日志回读和并发关机。安装与回读见[项目说明](../../../README.md)。
