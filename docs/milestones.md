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

## USB `fastboot boot` 真机验收（2026-12-26）

在同一台双系统 Q8B 上三次执行标准客户端的 `boot`。前两轮以 `./build/stage/smp/kernel.macho` 为源，在各自的副本中等长替换 [Q8B 早期日志](../board/scripts/q8b_ufs_log.c)的首行。第三轮直接启动原版构建产物。客户端自动封装为 142,952,448 字节的 Android boot 镜像，板端解出的 Mach-O 为 142,950,400 字节。

| XNU 日志标记 | 启动请求 ID | 内核 CRC32 | LZ4 块字节数 | 客户端耗时 | 有效早期日志字节数 |
| --- | --- | --- | ---: | ---: | ---: |
| `4b32626f` | `1350519f` | `cba467bb` | 53,067,333 | 8.460 秒 | 61,291 |
| `b1321c7e` | `b3166a1f` | `c612ffb5` | 53,067,335 | 8.809 秒 | 61,151 |
| 原版日志 | `917fbdec` | `ddcdb739` | 53,067,322 | 8.061 秒 | 61,151 |

- 首轮先把 ADT 当作内核发送，设备返回 `expected arm64 Mach-O`，原连接继续接受有效镜像。第二轮先用 `make usb-smoke` 传输常驻版本，再执行 [`make usb-boot-smoke`](../scripts/50-verify/usb-smoke.py)。从第二轮测试命令开始至 Ubuntu 恢复并完成日志和 ESP 回读共 58.11 秒。
- 第三轮使用带独立布局失败回退的启动器，执行 `fastboot -s Q8B-MACOS-01 boot ./build/stage/smp/kernel.macho`。客户端完成后 37.6 秒 ADB 恢复。早期日志首行恢复为原版 `[Q8B] UFS polled logger initialized (post arm_vm_init)`。
- 三轮主机输出、`USB_FB.LOG` 和 `XNU_PREBOOT.LOG` 均能用请求 ID 和 CRC32 对应。UEFI 删除并复查 `FBBOOT.LZ4` 后完成解压和内核校验，DarwinBoot 从内存卷完整读取下载副本。LBA 16 的 `Q8BLOG01` 均记录 `errs=0`。按 `total_bytes` 读取 LBA 17 起的数据，首行分别命中当轮标记，CPU 1 至 7 全部上线，`disk5s1` 完成 `Macintosh HD` 挂载。
- 三次均到达 `offline scratch Data mount failed: 2 @kern_exec.c:10947` 后 panic，自动恢复至 Ubuntu `/dev/sda2`。启动后 `BootCurrent=0001`，`BootNext` 已消费，`BootOrder=0000,0005,0002,0003,0004,0006`。三次 `sgdisk --verify /dev/sda` 均通过。与各自完整 ESP 备份逐文件比较，GRUB、常驻内核、ADT、TrustCache、VerifiedRoot 策略和启动参数的 SHA-256 均一致。第二轮仅两份日志内容变化。
- [复现步骤](../README.md#从-usb-临时启动-xnu)区分直接启动自己的内核和双系统自动验收。独立布局的默认启动与临时内核交接由 QEMU 验证。正向仿真测试盘仅放临时请求及配套文件，验证 DarwinBoot 实际读取和一次性文件清理。在 512 MiB 发布版 ESP 的副本中注入错误 CRC32 后，Q8BStart 删除该请求、拒绝交接并走 `STANDALONE_AUTO` 启动常驻内核。设计期故障模型及其假设见 [FastbootBootLifecycle](../specs/tla/README.md)。

- `make qemu-fastboot` 还验证了 UEFI TCP4 路径。64 MiB 虚拟 ESP 保存 DarwinBoot 和配套文件。客户端先尝试无效输入并收到 `expected arm64 Mach-O`，随后通过 TCP 传入同一份 142,950,400 字节的 XNU，客户端耗时 46.823 秒。串口输出 `DARWINBOOT: hand-off to the kernel`，分区与参数文件回读一致。

## M3b–M5 路线图

- **M3b（`/sbin/launchd` + 持久化 Data 卷）**：在 macOS 宿主机运行 `make make-data-seed` 输出的 `sudo` 命令生成 `data.dbr`，执行 `unixnu build runtime` 绑定真实 Data UUID 并重编内核，再切 `q8b_lunch q8b_macos27_edl_m3b_defconfig` 构建刷机包。
- **M4**：GOP `0xc6200000`（`1920×1080` BGRA）macOS 桌面与 `QcomDwc3` USB。
- **M5**：原生 MDSS DPU 与 Adreno 690 GPU 加速。
