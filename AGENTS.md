# qcom_macos 工程契约

本仓库维护 **Radxa Dragon Q8B（Qualcomm `SC8280XP` / Snapdragon 8cx Gen 3）** 裸机引导与运行 **macOS 27.3（`26C5035r`）** 的板级源码、独立 UEFI 应用、分层构建/刷写脚本与 TLA+ 形式化规约。

## 硬件与安全红线

1. **禁止 `git clean`**：本仓与 `third_party/` 子仓均忽略大体积 IPSW/构建缓存与原始备份，严禁执行任何形式的 `git clean`。
2. **禁止 `EfiResetWarm`**：SC8280XP 上热复位会进入 Qualcomm Crashdump（`05c6:900e`）；一律使用 PSCI `SYSTEM_RESET` 或 `Port C2` 冷断电重启。
3. **保护 UEFI `BootOrder` 与 Ubuntu 系统盘**：仅使用易失性 `efibootmgr -n 000A`（`BootNext`）配合一次性 `BOOT_XNU.FLAG`，禁止修改 `BootOrder`；禁止向 `/dev/sda2`（`rootfs`）执行裸写。
4. **FAT32 ESP 扇区挂载约束**：`/dev/sda1` 在 4K UFS 上使用 `bps=512`，Ubuntu 端挂载必须通过 `losetup --sector-size 512`，且断电/重启前务必卸载并 `losetup -d`。
5. **SC8280XP 实机参数铁律**：
   - `apps_smmu@0x15000000` 空间为 `0x100000`（`IDR1=0x6000006e`，`pages=128`，`banks=110`，`(pages+banks)*4096=0xEE000`），保持 `native-ufs-coherent=0` 以保留固件 `CB[0]`（`SID 0xe0`，`VA64=1, M=0`）只读旁路。
   - GICv3 仅实现 `960` 个 SPI（`GICD_TYPER=0x7b041e`，`ITLines=30`，`max_intid=992`），禁止传入 `armcpu-spi-ipi=1`（其 `INTID 1004..1011` 不存在），保持原生 `ICC_SGI1R_EL1` SGI IPI。
6. **路径与凭据卫生**：脚本与文档仅使用相对仓库根的路径或运行时环境变量/用户目录探测，禁止硬编码本机 `/Users/<user>/` 或 `/home/`，禁止写入密钥或 Token。

## 变更验证门禁

修改板级驱动、补丁、分区配置或部署脚本后，先跑通：

```sh
./scripts/q8b.sh verify-repo
```

涉及引导顺序、UFSHC 权属交接、panic 刷盘或 UFS 分区边界的改动，必须同步更新 `specs/tla/*.tla` 并确保 `./scripts/q8b.sh verify-tla` 全绿（0 错误、0 违例、0 死锁）。
