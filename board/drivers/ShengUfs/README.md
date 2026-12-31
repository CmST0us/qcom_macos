# ShengUfs

Qualcomm SM8550 UFS transport and persistent APFS/root storage driver for UniXNU.

- Supports 16 KiB CPU + 4 KiB SMMU hybrid operation, Stage-1 WB-IS coherent DMA, Auto-Hibern8, pipelined multi-slot `readv`, runtime-only UFS WriteBooster flag enablement, non-quarantining QSEE RPMB pass-through (`native_ufs_rpmb_transfer`), 96 MiB coherent WCN7850 Wi-Fi DMA, and 16x64 MiB DPU SMMU slots with per-range `TLBIVA`.

Build and interface details: [documentation](https://unixnu.com/drivers/sheng-ufs). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).

## Q8B 原生 APFS Data

布局 v3 使用 `q8b-apfs=1 data-persist=2 log-reserve=32`。`NativeUfsData` 在 LUN 0 容量、主备 GPT 和首块 NXSB 校验通过后，将 `macos-data` 的 26,807,808 个 4096 字节块发布为独立可写设备。相对块 0 对应 LBA 4430080，最后一块对应 LBA 31237887。`data-fua=1` 使每次写入都带 FUA。同步请求等待在途传输完成并刷新 UFS 缓存。

`NativeUfs.cpp` 统一注册 UFS 类。设备发布后 `native_q8b_apfs_active()` 返回 1。挂载时调用 `native_q8b_apfs_volume(device, path, size, bytes)`，主父链通向该设备的可写 `AppleAPFSVolume` 唯一且 BSD 节点就绪时，函数返回 1 并给出设备号、设备路径与分区字节数。失败返回 0。

在本目录运行 `python3 -I -B ./tests/check_q8b_layout.py`，用内存 LUN 验证设备发布、卷选择、数据与日志边界以及旧版开发布局。

## Q8B J3 NVMe 启动

独立 NVMe 镜像通过 `q8b-nvme=1` 选择 [PCIe2a](../../package/Q8BNvmePcie.cpp) 和 [NVMe 控制器](../../package/Q8BNvmeHost.cpp)。J3 可直连，或通过 ASM1182 的 `01:00.0 → 02:03.0 → 03:00.0` 路径接入。固件完成链路训练和资源分配。内核接管时核对桥窗口、BAR、活动命名空间和 EFI 传入的 `q8b-nsid`，按 512 B 或 4096 B 读取两份 GPT，再向 VerifiedRoot、APFS 和启动日志提供 4096 B 块。日志位置和 Data 容量取决于实盘末尾，写入范围由各自窗口限定。

启动时，[BootLog](../../package/BootLog.c) 从已验证的日志窗口复制上一轮记录，供 `kern.unixnu_prev_log` 读取。若控制器已完成命令、队列标识正确且仍就绪，旧日志中的不可恢复读错误和未写入块只会使本次副本失效。控制器超时、致命状态或异常完成项会停止该控制器上的后续 I/O。

运行期间，NVMe 写入、主备 GPT 复核和 Data 停用时的最终刷新共用同一把锁。复核失败后，驱动在本次启动期间拒绝 Data 和日志写入，读请求仍可提交给就绪的控制器。复核时已在等待的写请求也须重新检查窗口。

在项目根运行 `python3 -I -B ./board/scripts/test_q8b_nvme_host.py` 验证命令队列和异常处理。用 `python3 -I -B ./board/drivers/ShengUfs/tests/check_q8b_layout.py` 验证历史日志回读和并发关机。安装与回读见[项目说明](../../../README.md)。
