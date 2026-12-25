# TLA+ 形式化规约说明

本目录保存 `qcom_macos` 的 3 份 TLC 可执行形式化规约，同时覆盖 **`StandaloneEDL`（独立一键刷机包，零 Ubuntu）** 与 **`DualBootDev`（双系统开发模式）** 两种布局。

| 规约 | 核心建模对象 | 关键 Safety / Liveness 判据 |
| --- | --- | --- |
| [UfsPartitionSafety.tla](./UfsPartitionSafety.tla) | LUN 0 4K 扇区布局（`StandaloneEDL` 512 MiB ESP + `userdata 131328..31246079` 与 `DualBootDev`）、`SPI-NOR/XBL/UEFI` 只读、备份与 `bps=512` 挂载 | `SpiNorBootloaderImmutable`、`DualBootUbuntuImmutable`、`EarlyLoggerBounded`、`RootImageImmutableAtRuntime`、`EspMountSectorSize512`、`LoopDetachedOnPowerCycle`、`BackupBeforeMutate` |
| [UfsOwnershipHandoff.tla](./UfsOwnershipHandoff.tla) | UFSHC `0x01d84000` 权属交接、`apps_smmu` 1 MiB `CB[0]` 旁路、`BootLog` 与 panic 导出时序 | `MutualExclusionOwner`、`QuiesceBeforeRebind`、`SmmuBypassPreserved`、`PanicFlushOrder`、`NoCrashdumpWarmReset`、`EventuallyPersistsOnPanic` |
| [BootPipelineLifecycle.tla](./BootPipelineLifecycle.tla) | Docker/Host 构建、EDL 包发布、常驻 `AUTO_BOOT.FLAG` vs 易失性 `BootNext 000A` + `BOOT_XNU.FLAG`、ADT↔sidecar 校验、GICv3 原生 SGI 与恢复活性 | `DualBootOrderPreserved`、`AdtSidecarConsistency`、`GicSgiValidForSc8280xp`、`StandaloneAutoBootPersistent`、`DualBootOneShotConsumed`、`AlwaysRecoverable` |

## 执行方式

```sh
# 宿主机
make Q8B_BACKEND=host verify-tla

# 或在 Docker 容器内
make Q8B_BACKEND=docker verify-tla
```

`tla2tools.jar` 默认按 `$TLA2TOOLS_JAR` → `~/.local/share/tla/tla2tools.jar` → `/opt/homebrew/share/tla/tla2tools.jar` → `/opt/tla/tla2tools.jar` → `./tools/tla2tools.jar` 顺序探测。
