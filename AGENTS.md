# qcom_macos 工程契约

本仓库维护 **Radxa Dragon Q8B（Qualcomm `SC8280XP` / Snapdragon 8cx Gen 3）** 的 Buildroot/Yocto 风格容器化构建系统、独立 EDL/Fastboot 刷机包生成器、XNU `12377.121.6`（`16 KiB` `arm64e`）板级移植与 TLA+ 形式化规约。

## 硬件与构建红线

1. **禁止 `git clean`**：本仓与 `third_party/` 忽略大体积缓存、发布包与原始备份，严禁执行任何形式的 `git clean`。
2. **保护 SPI-NOR / XBL / UEFI 固件**：`rawprogram0.xml` 与 `patch0.xml` 仅允许操作 `physical_partition_number="0"`（LUN 0，`SECTOR_SIZE_IN_BYTES="4096"`），绝不触碰非 0 LUN 或 SPI-NOR。
3. **禁止 `EfiResetWarm`**：SC8280XP 热复位会进入 Crashdump（`05c6:900e`）；一律使用 PSCI `SYSTEM_RESET` 或冷断电重启。
4. **FAT32 `bps=512` 约束**：`esp.img` 必须使用 `bps=512`（Qualcomm UEFI 要求）且总字节数按 `4096` 对齐；双系统开发模式挂载 `/dev/sda1` 必须使用 `losetup --sector-size 512` 并及时卸载。
5. **引导模式与双系统保护**：
   - `standalone` 配置将 `Q8BStart.efi` 写入 `\EFI\BOOT\BOOTAA64.EFI` 并保留只读 `AUTO_BOOT.FLAG`（零 Ubuntu 依赖）。
   - `dualboot` 开发配置仅使用易失性 `efibootmgr -n 000A` 与一次性 `BOOT_XNU.FLAG`，绝不修改 `BootOrder` 或裸写 `/dev/sda2`。
6. **SC8280XP 实机参数铁律**：
   - `apps_smmu@0x15000000` 空间为 `0x100000`（`IDR1=0x6000006e`，`0xEE000`），保持 `native-ufs-coherent=0`。
   - GICv3 仅实现 `960` 个 SPI（`GICD_TYPER=0x7b041e`，`ITLines=30`，`max_intid=992`），禁止传入 `armcpu-spi-ipi=1`，保持原生 `ICC_SGI1R_EL1`。
7. **路径与凭据卫生**：脚本、Makefile 与文档禁止硬编码 `/Users/<user>/` 或 `/home/`，禁止写入密钥或 Token。

## 变更验证门禁

提交前执行：

```sh
make Q8B_BACKEND=host verify-repo
```

涉及分区布局、EDL XML、UEFI 引导标志、UFSHC 交接或 panic 刷盘顺序的改动，必须同步更新 `specs/tla/*.tla` 并确保 `verify-tla` 全绿（0 错误、0 违例、0 死锁）。
