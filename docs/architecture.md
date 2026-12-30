# Buildroot / Docker 分层构建与刷机架构

`qcom_macos` 采用类似 Buildroot / Yocto 的声明式构建拓扑：`source ./envsetup.sh` 选择配置与后端，`Makefile` 编排 `mk/*.mk` 分层目标，既可在 Docker 容器内密封复现，也能直接输出可由 EDL / Fastboot 一键刷入 Q8B 的完整 LUN 0 刷机包。

```text
envsetup.sh + configs/*_defconfig
        │
        ▼
   Makefile + mk/*.mk ──(Q8B_BACKEND=docker)──▶ docker/Dockerfile (sdk-lite / full-xnu)
        │
        ├─ L0 00-env     doctor / fetch (third_party/pins.json)
        ├─ L1 10-fw      firmware/{probe,loader} -> Q8BStart.efi (AUTO_BOOT + ONE_SHOT) + DarwinBoot.efi
        ├─ L2 20-kernel  test-isa-emu / UniXNU XNU 12377.121.6 (16 KiB arm64e)
        ├─ L3 30-storage policies / userdata-root.img (SHNGROOT v2) / stage_payload.py (ADT parity)
        ├─ L4 40-image   mk_esp_image.py (512 MiB FAT32 bps=512) + mk_edl_bundle.py (GPT + rawprogram0.xml + patch0.xml)
        ├─ L5 50-flash   out/release/<target>/flash-{edl,fastboot}.sh (及可选 flash-adb-dev)
        └─ L6 60-verify  qemu-smoke.sh (直接启动独立 esp.img) + verify_tla_conformance.py (18 个模型 + 静态核对)
```

## 桌面图形与差量引导

宿主工具链使用选定系统的 ABI 数据构建板级图形与输入驱动，并签署本地渲染服务。Docker 负责载荷、差量压缩、启动器和刷机包。独立 ESP 直接携带完整内核。双系统开发 ESP 余量有限，QFD3 以 256 KiB 为单位从只读基线选择对应块，适应链接时的代码移位。偏移表只描述内核，其他段保留原文。加载器也支持按首尾对齐的旧 QFD2。还原后按完整 QFB2 内容核对 CRC32。目标、诊断和回读格式见 [桌面图形会话与快照构建诊断](./desktop-graphics-session.md)。

## 原生 GPU 与 DPU 直扫显示

`GPU_MODE=4` 选择 Adreno 690。WindowServer 合成的线性 BGRA 面交给 Q8B 显示驱动，经 Apps SMMU 的 CB4 映射到 VIG2。同步模式 `DPU_MODE=2` 在提交线程等候换面。异步模式 `DPU_MODE=3` 保留一笔在途请求，INTF6 的硬件中断唤醒 IOMFB 工作循环。驱动复核锁存、归还旧面后完成请求。两种模式的构建目录和发布目录各有独立后缀。

限时 RAM 桌面可加 `AQUA_MOTION=1`，运行签名的 Aqua 动画并回读硬件记录。常驻包使用初装卷和生产组件。见[板级时序和实测方法](./adreno-metal-display.md#硬件-vblank-与异步翻页)与[形式化规约](../specs/tla/README.md#dpu-硬件-vblank-与异步翻页)。

## 独立刷机包结构（`out/release/<target>/`）

- `gpt_main0.bin`（24 KiB，6×4K 扇区）与 `gpt_backup0.bin`（20 KiB，5×4K 扇区）：严格通过 IEEE CRC32 与 `RootLayout.h` 边界校验。
- `esp.img`（512 MiB，FAT32 `bps=512`）：内置 `\EFI\BOOT\BOOTAA64.EFI`（`Q8BStart.efi`）、`DarwinBoot.efi`、`kernel.macho`、`.adt`、`.trustcache`、`.vroot`、`BOOT_ARGS.TXT` 与常驻 `AUTO_BOOT.FLAG`。
- `userdata-root.img`（`SHNGROOT` v2）：默认使用跨宿主/容器有效的相对软链避免重复占用 16.4 GiB 磁盘（设置 `Q8B_COPY_USERDATA=1` 可生成全独立副本）。
- `zero_4k.bin`：刷机时清零 `LBA 16`（早期日志头）与 `BootLog` 首块（`NUM_DISK_SECTORS-8448`）。
- `rawprogram0.xml` 与 `patch0.xml`：仅作用于 `physical_partition_number="0"`（`SECTOR_SIZE_IN_BYTES="4096"`），动态适配实际 UFS LUN 0 扇区数并重算 GPT CRC32。
- `flash-edl.sh`（自动探测 `edl-ng` / `qdl` 与 `prog_firehose_ufs.elf`）、`flash-fastboot.sh`、`build-info.json`、`SHA256SUMS`。
