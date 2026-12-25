# 六层可复现架构

`qcom_macos` 将裸机 macOS 27.3 工程拆分为六个清晰职责层，各层通过 `./scripts/q8b.sh` 调度，并由 `./specs/tla/` 的 3 份 TLA+ 规约约束跨层安全不变量。

```text
L5 验证与门禁    scripts/50-verify/ + specs/tla/
L4 仿真与部署    scripts/40-deploy/ + scripts/lib/power.py
L3 存储与载荷    scripts/30-storage/ + board/scripts/policies/
L2 内核与驱动    scripts/20-kernel/ + board/{configs,dts,patches,drivers,package,scripts}
L1 独立固件      scripts/10-firmware/ + firmware/{probe,loader}
L0 环境与依赖    scripts/00-env/ + third_party/pins.json
```

## 层间边界与关键设计

- **L0（环境与依赖）**：`doctor.sh` 校验工具链与 TLC；`fetch-deps.sh` 按 `third_party/pins.json` 固定 commit 检出 `UniXNU`（含子模块）与 `UniXNU-sheng`。所有大型缓存留在被忽略的 `third_party/` 内。
- **L1（独立固件）**：`firmware/probe/` 与 `firmware/loader/` 以 freestanding AArch64 PE/COFF 独立编译为 `Q8BProbe.efi`、`Q8BUfsProbe.efi`、`Q8BRamTest.efi` 与 `Q8BStart.efi`；`Q8BStart.efi` 通过 `UNIXNU_LOADER_PROTOCOL` v2 调用 `DarwinBoot.efi`，支持一次性 `BOOT_XNU.FLAG` 与可选 `scratch-data.img`。
- **L2（内核与驱动）**：板级配置位于 `board/`，覆盖 `SC8280XP` `16 KiB` `arm64e` 补丁系列、1 MiB SMMU 修正版 `ShengUfs`、`q8b_ufs_log.c`（早期轮询日志 + panic `msgbuf` 导出）、`q8b_isa_emu.c`（ARMv8.2+ 指令陷阱模拟）、`BootReset.c`（纯 PSCI + 先 `BootLog` 后 `q8b_ufs_log_panic_dump`）。
- **L3（存储与载荷）**：`stage_payload.py` 复用 `UniXNU` 的 `bundle-ipsw-trust.py` 与 `devicetree.py`，强制回读 ADT `memory-map` 并断言与暂存 sidecar 文件严格 1:1 一致（对应 `BootPipelineLifecycle.tla` 中的 `AdtSidecarConsistency`）。
- **L4（仿真与部署）**：`qemu-smoke.sh` 先在 QEMU AAVMF 验证 `DarwinBoot` 校验与交接；`flash-userdata.sh`、`flash-esp.sh`、`boot-once.sh` 与 `harvest-logs.sh` 分别负责分区校验刷写、512B 扇区环回挂载推送、易失性 `BootNext 000A` 启动与日志回收解码，均默认提供预演或安全守卫。
- **L5（形式化验证与卫生门禁）**：`verify_tla_conformance.py` 一方面用 TLC 穷举检验 3 份 TLA+ 模型，另一方面做代码/脚本静态合规检查（分区常量、SMMU 上限、panic 刷盘顺序、禁止 `armcpu-spi-ipi=1`、禁止 `EfiResetWarm`、禁止修改 `BootOrder`、强制 `losetup --sector-size 512`）。

## 统一脚本入口

所有操作均可从仓库根经 `./scripts/q8b.sh <cmd>` 调用，脚本基于自身所在目录推导 `REPO_ROOT`，不依赖当前工作目录或本机绝对路径。
