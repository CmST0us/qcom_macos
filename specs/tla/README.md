# TLA+ 形式化规约说明

本目录保存 `qcom_macos` 的 3 份 TLC 可执行形式化规约，用来固化真机踩坑后的关键安全与活性不变量。

| 规约 | 核心建模对象 | 关键 Safety / Liveness 判据 |
| --- | --- | --- |
| [UfsPartitionSafety.tla](./UfsPartitionSafety.tla) | LUN 0 4K 扇区布局、备份、`losetup --sector-size 512` 与运行期写边界 | `NoOverlapRegions`、`UbuntuRootfsImmutable`、`EarlyLoggerBounded`、`RootImageImmutableAtRuntime`、`EspMountSectorSize512`、`LoopDetachedOnPowerCycle`、`BackupBeforeMutate` |
| [UfsOwnershipHandoff.tla](./UfsOwnershipHandoff.tla) | UFSHC `0x01d84000` 权属交接、`apps_smmu` 1 MiB `CB[0]` 旁路、`BootLog` 与 panic 导出时序 | `MutualExclusionOwner`、`QuiesceBeforeRebind`、`SmmuBypassPreserved`、`PanicFlushOrder`、`NoCrashdumpWarmReset`、`EventuallyPersistsOnPanic` |
| [BootPipelineLifecycle.tla](./BootPipelineLifecycle.tla) | 易失性 `BootNext 000A`、一次性 `BOOT_XNU.FLAG`、ADT↔sidecar 校验、SC8280XP GICv3 IPI 与恢复活性 | `BootOrderPreserved`、`AdtSidecarConsistency`、`GicSgiValidForSc8280xp`、`OneShotConsumedInMac`、`AlwaysRecoverableToUbuntu` |

## 执行方式

从仓库根执行（同时运行 TLC 全状态空间检验与源码/脚本静态一致性核验）：

```sh
./scripts/q8b.sh verify-tla
```

`tla2tools.jar` 默认按以下顺序探测：`$TLA2TOOLS_JAR` → `~/.local/share/tla/tla2tools.jar` → `/opt/homebrew/share/tla/tla2tools.jar` → `./tools/tla2tools.jar` → `PATH` 中的 `tlc`。
