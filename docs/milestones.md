# 里程碑与真机验收记录

## 已完成里程碑

| 里程碑 | 状态 | 核心验收结论 |
| --- | --- | --- |
| M1：硬件基线与引导器 | 真机通过 | 完成 ESP/GPT 备份、`Q8BProbe.efi` / `Q8BUfsProbe.efi` 探测与 `Q8BStart.efi` + `DarwinBoot.efi` 交接 |
| M2：XNU 内核与早期设施 | 真机通过 | 编通 `16 KiB` `arm64e` XNU `12377.121.6` + 80 kext，打通轮询 UFSHCI 日志（`LBA 16..255`）与 `q8b_isa_emu.c` |
| M3a：存储栈 + SMP（单核/8 核） | 真机通过 | Run 5a R2（单核）与 Run 5b R2（8 核原生 `ICC_SGI1R_EL1`）均完整挂载 `Macintosh HD` / `SystemOS` / `App`，`SHLOG001` v5 `rounds=2 write_errors=0`，停在预期门禁 `offline scratch Data mount failed: 2` |
| 工程化重构（Buildroot/Docker + 独立 EDL 包） | 本地 + Docker 通过 | 新增 `envsetup.sh`、`Makefile` + `mk/*.mk`、`docker/Dockerfile`（`sdk-lite`/`full-xnu`）、`AUTO_BOOT.FLAG` 独立 512 MiB `esp.img`、LUN 0 `rawprogram0.xml`/`patch0.xml` 与升级版 3 份 TLA+ 规约 |

## USB Fastboot 真机验收（2026-12-26）

双系统 Q8B 的 `BootNext=000A` 由 Q8BStart 处理。两次从 Port C2 断电再上电，分别在 16.04 秒、16.06 秒枚举出 `18d1:4ee0`。Mac 上的 `fastboot 33.0.2` 通过 USB 识别 `Q8B-MACOS-01`，设备报告 `is-userspace=yes`、`udc=a600000.usb`、`root=initramfs`、`esp=ok`。

- `fastboot stage` 两次传输 142,950,400 B 的 XNU 内核，用时 8.18 秒与 7.99 秒。板端和主机端 CRC32 均为 `ddcdb739`。
- `fastboot flash bootargs` 用原有 326 B 参数文件完成 ESP 写入。重启后读取全部 ESP，文件 SHA-256 为 `c48239a4e3b87c247fffe8337a74a226fb4a62efd5a6687fd3fcdd79c40244ea`，与备份一致。
- `fastboot reboot bootloader` 完成 USB 重新枚举和传输状态清理。`fastboot reboot` 后 24.07 秒 ADB 重新上线，Ubuntu 从 `sda2` 启动，`BootNext` 已消费，`sgdisk --verify` 通过。
- 第二轮 `make usb-smoke` 结束后停止发包。180.73 秒时 USB Fastboot 断开，203.30 秒时 ADB 恢复。再次核对 ESP，启动标志已消费，原始 GRUB、XNU 内核及其配套文件与部署前备份一致。
- 当前双系统 ESP 共 256 MiB，部署后可用约 60.54 MiB。大内核验收使用 RAM，单文件写入验收使用启动参数。通过同目录临时文件替换 136.33 MiB 的内核需要至少同等大小的可用空间。独立 512 MiB 版本完成打包和 QEMU 默认启动验证。macOS USB 驱动另见 M4。

## M3b–M5 路线图

- **M3b（`/sbin/launchd` + 持久化 Data 卷）**：在 macOS 宿主机运行 `make make-data-seed` 输出的 `sudo` 命令生成 `data.dbr`，执行 `unixnu build runtime` 绑定真实 Data UUID 并重编内核，再切 `q8b_lunch q8b_macos27_edl_m3b_defconfig` 构建刷机包。
- **M4**：GOP `0xc6200000`（`1920×1080` BGRA）macOS 桌面与 `QcomDwc3` USB。
- **M5**：原生 MDSS DPU 与 Adreno 690 GPU 加速。
