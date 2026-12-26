# qcom_macos

Radxa Dragon Q8B（Qualcomm `SC8280XP` / Snapdragon 8cx Gen 3）裸机 **macOS 27.3（`26C5035r`）** 的 **Buildroot / Yocto 风格容器化构建脚手架与独立刷机包工程**。

构建产出为**零 Ubuntu/Linux 依赖的完整 LUN 0 刷机包**（`gpt_main0.bin`、`gpt_backup0.bin`、512 MiB FAT32 `esp.img`、`userdata-root.img`、`rawprogram0.xml`、`patch0.xml`、`flash-edl.sh`、`flash-fastboot.sh`、`build-info.json`、`SHA256SUMS`），支持通过 Qualcomm EDL（`edl-ng` / `qdl`）或 `fastboot` 一键刷入 Q8B 复现。

## 快速开始（Buildroot / Yocto 工作流）

```sh
# 1. 加载环境（同时兼容 bash 与 zsh）
source ./envsetup.sh

# 2. 选择构建目标（默认：q8b_macos27_edl_standalone_defconfig）
q8b_configs
q8b_lunch q8b_macos27_edl_standalone_defconfig

# 3. 构建 Docker 镜像（sdk-lite 轻量快速；full-xnu 含开源 Linux XNU 交叉编译器）
q8b_docker_build sdk-lite

# 4. 在容器内一键生成独立 EDL / Fastboot 刷机包
q8b_make release

# 5. 验证 TLA+ 规约，并在 QEMU AAVMF 中启动独立 512 MiB esp.img
q8b_tla
q8b_qemu

# 6. 一键刷入（默认 DRY-RUN，加 --yes 执行真机写入）
q8b_flash edl
q8b_flash edl --yes --loader /path/to/prog_firehose_ufs.elf
# 或 Fastboot：
q8b_flash fastboot --yes
```

## Q8B USB Fastboot

`Q8BStart.efi` 从 ESP 加载 Linux EFI stub、板级 DTB 和包含静态 PID 1 的 initramfs。Linux DWC3 驱动接管 USB1，FunctionFS 通过 Bulk 端点收发 Fastboot。USB 和 UEFI TCP4 共享 [Fastboot 解析器](./firmware/fastboot/fb_proto.c)。USB 服务只挂载 ESP，Ubuntu 与 macOS 根分区都可以离线。

首次构建使用 ARM64 Linux 的 `sdk-lite` 容器。将 `ADB_SERIAL` 设为 `adb devices` 所列的 Q8B 序列号。已有 [固定版本](./scripts/10-firmware/usb-fastboot.py) 的 `./dl/q8b-usb/usb.efi` 与 `usb.dtb` 时可跳过导入。

```sh
make usb-inputs ADB_SERIAL="$ADB_SERIAL"
make Q8B_BACKEND=docker build-uefi usb-fastboot
make usb-arm ADB_SERIAL="$ADB_SERIAL" FLASH_ARGS=--dry-run
make usb-arm ADB_SERIAL="$ADB_SERIAL"
```

双系统的 `usb-arm` 检查设备、备份完整 ESP 到 `./backups/usb-fastboot/`、校验四个文件，在 ESP 写入 `USB_FASTBOOT.FLAG` 并设置 `BootNext=000A`。同步并正常关机后冷启动。启动器先删除标志并复查，再加载 USB 环境。默认 GRUB 负责下一次 Ubuntu 启动。

```sh
fastboot devices -l
fastboot -s Q8B-MACOS-01 getvar all
fastboot -s Q8B-MACOS-01 oem status
make usb-smoke
fastboot -s Q8B-MACOS-01 reboot
```

`usb-smoke` 默认将当前配置的 `kernel.macho` 传到 RAM，复核长度和 CRC32。可用 `USB_TEST_FILE=./build/usb-fastboot/usb.cpio.gz` 指定小文件。命令 `reboot bootloader` 重新枚举 USB 并清空下载，`reboot` 或空闲 180 秒后恢复正常启动。

USB 模式提供 [ESP 文件目标](./firmware/fastboot/fb_proto.c)，例如 `fastboot -s Q8B-MACOS-01 flash bootargs ./build/stage/smp/BOOT_ARGS.TXT`。同目录临时文件完整写入、同步后才改名，更新前需留出足以容纳一份新文件的空间。整盘 EDL 包及原有 `flash-fastboot.sh` 面向独立分区布局。**双系统下不要用整盘包覆盖现有分区。**

将 USB 环境纳入独立发布包可执行 `make Q8B_BACKEND=docker Q8B_USB_FASTBOOT=1 release`，输出目录带 `-usb` 后缀。默认使用工程内的相对软链引用 `userdata-root.img`，携带到别处时加 `Q8B_COPY_USERDATA=1`。独立布局启动时按 F、设置 `ENTER_FASTBOOT.FLAG` 或达到失败计数阈值，会优先尝试 USB，加载失败时回退到 TCP4。

## 目录与分层

| 路径 | 职责 | Git 跟踪 |
| --- | --- | --- |
| `./envsetup.sh` · `./Makefile` · `./mk/*.mk` | Buildroot/Yocto 入口、分层规则与 Docker/Host 调度 | 是 |
| `./configs/*_defconfig` | 声明式目标配置（独立 EDL / 单核 / M3b / 双系统开发） | 是 |
| `./docker/` | 多阶段 `Dockerfile`（`sdk-lite` / `full-xnu`）、`entrypoint.sh`、`docker-compose.yml` | 是 |
| `./board/` | `SC8280XP` SoC 描述、XNU 补丁、`ShengUfs` 移植、`q8b_ufs_log.c`、`q8b_isa_emu.c`、签名策略头 | 是 |
| `./firmware/` | 零依赖 freestanding AArch64 UEFI 探针与支持 `AUTO_BOOT.FLAG` 的 `Q8BStart.efi` | 是 |
| `./specs/tla/` | [5 份 TLA+ 规约](./specs/tla/README.md)，覆盖分区、UFS 权属、引导、Fastboot 协议和 USB 生命周期 | 是 |
| `./scripts/` | `mk_esp_image.py`、`mk_edl_bundle.py`、`stage_payload.py`、`verify_tla_conformance.py` 与 `q8b.sh` | 是 |
| `./docs/` | [硬件清单](./docs/hardware-inventory.md)、[架构说明](./docs/architecture.md)、[里程碑](./docs/milestones.md) | 是 |
| `./third_party/pins.json` | 锁定 `UniXNU` 与 `UniXNU-sheng` 精确 commit | 是 |
| `./dl/` · `./build/` · `./out/` · `./backups/` | 外部输入缓存、构建中间产物、发布包与原始备份 | 忽略 |

## 容器边界说明

- **Docker 内完全自包含（`sdk-lite`）**：UEFI 探针/启动器编译、`DarwinBoot` 校验、ADT 生成、TrustCache 打包、`udif.py` 读取 DMG 生成 `userdata-root.img`、FAT32 `bps=512` `esp.img`、LUN 0 GPT + `rawprogram0.xml`/`patch0.xml`、QEMU AAVMF 启动烟雾测试、Java/TLC 模型检验、`edl-ng`。
- **Docker 内完全自包含（`full-xnu`）**：额外集成 `UniXNU/scripts/linux/setup-toolchain.py` 开源 Mach-O 交叉工具链（带 `__builtin_xnu_type_*` 的 clang、`ld64-956.6`、`mig`、`iig`、`lzfse`）用于从源码编译 XNU。
- **macOS 宿主机前置边界**：Apple AEA 加密 DMG 解密与需要保留 APFS 系统文件属主的 `make-macos-data-seed.py`（`root` + `hdiutil`）仍在 macOS 宿主机预生成至 `./dl/` 后挂载进容器。
- **USB 刷写**：macOS 下 Docker Desktop/OrbStack 不直通 USB，因此 `flash-edl` / `flash-fastboot` 在宿主机直接调用 `edl-ng` / `qdl` / `fastboot`（Linux 宿主机也可在容器内透传 USB）。

## 独立 EDL LUN 0 分区布局（默认）

| 分区 / 区域 | 4K LBA 范围 | 大小 | 说明 |
| --- | --- | --- | --- |
| Primary GPT | `0..5` | 24 KiB | `gpt_main0.bin`（`patch0.xml` 按实际盘容量重算 CRC） |
| Early UFSHCI Log | `16..255` | 960 KiB | `q8b_ufs_log.c` 硬保护，启动前清零 LBA 16 |
| `efi` | `256..131327` | 512 MiB | `esp.img`（FAT32 `bps=512`，含 `\EFI\BOOT\BOOTAA64.EFI` 与常驻 `AUTO_BOOT.FLAG`） |
| `userdata` | `131328..31246079` | 118.69 GiB | `userdata-root.img`（`SHNGROOT` v2）+ 4 MiB 隔离带 + 256 MiB 导出区 + 32 MiB `SHLOG001` v5 `BootLog`（`31237888..31246079`） |
| Backup GPT | `31246331..31246335` | 20 KiB | `gpt_backup0.bin`（`physical_partition_number="0"`，**永不触碰 SPI-NOR / XBL / UEFI**） |
