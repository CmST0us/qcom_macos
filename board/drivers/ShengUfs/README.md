# ShengUfs

Qualcomm SM8550 UFS transport and persistent APFS/root storage driver for UniXNU.

- Supports 16 KiB CPU + 4 KiB SMMU hybrid operation, Stage-1 WB-IS coherent DMA, Auto-Hibern8, pipelined multi-slot `readv`, runtime-only UFS WriteBooster flag enablement, non-quarantining QSEE RPMB pass-through (`native_ufs_rpmb_transfer`), 96 MiB coherent WCN7850 Wi-Fi DMA, and 16x64 MiB DPU SMMU slots with per-range `TLBIVA`.

Build and interface details: [documentation](https://unixnu.com/drivers/sheng-ufs). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).

## Q8B 原生 APFS Data

布局 v3 使用 `q8b-apfs=1 data-persist=2 log-reserve=32`。`NativeUfsData` 在 LUN 0 容量、主备 GPT 和首块 NXSB 校验通过后，将 `macos-data` 的 26,807,808 个 4096 字节块发布为独立可写设备。相对块 0 对应 LBA 4430080，最后一块对应 LBA 31237887。`data-fua=1` 使每次写入都带 FUA。同步请求等待在途传输完成并刷新 UFS 缓存。

`NativeUfs.cpp` 统一注册 UFS 类。设备发布后 `native_q8b_apfs_active()` 返回 1。挂载时调用 `native_q8b_apfs_volume(device, path, size, bytes)`，主父链通向该设备的可写 `AppleAPFSVolume` 唯一且 BSD 节点就绪时，函数返回 1 并给出设备号、设备路径与分区字节数。失败返回 0。

在本目录运行 `python3 -I -B ./tests/check_q8b_layout.py`，用内存 LUN 验证设备发布、卷选择、数据与日志边界以及旧版开发布局。
