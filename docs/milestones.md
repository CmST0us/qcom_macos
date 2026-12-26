# 里程碑与真机验收记录

## 已完成里程碑

| 里程碑 | 状态 | 核心验收结论 |
| --- | --- | --- |
| M1：硬件基线与引导器 | 真机通过 | 完成 ESP/GPT 备份、`Q8BProbe.efi` / `Q8BUfsProbe.efi` 探测与 `Q8BStart.efi` + `DarwinBoot.efi` 交接 |
| M2：XNU 内核与早期设施 | 真机通过 | 编通 `16 KiB` `arm64e` XNU `12377.121.6` + 80 kext，打通轮询 UFSHCI 日志（`LBA 16..255`）与 `q8b_isa_emu.c` |
| M3a：存储栈 + SMP（单核/8 核） | 真机通过 | Run 5a R2（单核）与 Run 5b R2（8 核原生 `ICC_SGI1R_EL1`）均完整挂载 `Macintosh HD` / `SystemOS` / `App`，`SHLOG001` v5 `rounds=2 write_errors=0`，停在预期门禁 `offline scratch Data mount failed: 2` |
| M3b 持久化 Data 与 PID 1 | 真机通过 | 8 核续启，原版 `/sbin/launchd` 完成握手，挂载任务正常退出，末轮连续 60 次观测到 PID 1 为 launchd。 |
| 工程化重构（Buildroot/Docker + 独立 EDL 包） | 本地 + Docker 通过 | `envsetup.sh`、`Makefile` + `mk/*.mk`、`docker/Dockerfile`、`AUTO_BOOT.FLAG` 独立 512 MiB `esp.img`、LUN 0 `rawprogram0.xml`/`patch0.xml` 与 7 份 TLA+ 规约 |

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

## M3b 真机验收（2026-12-26）

Q8B 的 256 MiB 开发 ESP 保留 GRUB、常驻 XNU 与 USB 救援文件。Q8BStart 使用一次性 QFB2 接收 M3b 载荷。每次经 `BootNext=000A` 冷启动，在 Ubuntu 恢复后比对主备 GPT、SHNGROOT 头、ESP 文件、BootOrder 和 Data 表头。各轮原始采集位于本地 `./out/hardware-captures/<标签>/`。步骤见 [M3b 构建与验收](./m3b.md)。

| 标签 | 启动结果 | 关机后有效页数 |
| --- | --- | ---: |
| `m3b-52cc4a2a` | 从已备份空白头部首次初始化。PID 1 完成握手，fsck 正常退出。原版挂载工具等待 xART 后 SIGABRT，引发启动任务 panic。 | 31,096 |
| `m3b-b9676411` | 8 核续启。板级挂载工具投入使用，PID 1 握手、服务执行和 76 秒日志均在。128 KiB 环覆盖了最早的 exec 行。 | 131,173 |
| `m3b-3a1857de` | 512 KiB 消息环、独立检查点、50 份连续 PID 1 快照，100 秒验收通过。 | 133,744 |
| `m3b-20874735` | 加入 EL0 DIT 读取支持，50 份连续 PID 1 快照，100 秒验收通过。 | 139,780 |
| `m3b-587c5636` | Docker 编译的 Q8BStart 与续启包走 `make m3b-run`。60 份连续 PID 1 快照，120 秒验收通过。 | 146,349 |

末轮请求 CRC32 为 `739831c0`。Data 挂载检查点序号 10，返回 0。第 14.009 秒开始执行 `/sbin/launchd`，第 14.412 秒 PID 1 写入 `kern.initproc_spawned=1`（序号 30）。PID 4 和 7 的两次挂载检查均返回 0。可见 `notifyd`、`opendirectoryd`、`logd`、`securityd`、`WindowServer` 等进程执行。第 2 到第 120 秒的快照持续记录 `[initproc] pid=1 name=launchd`。

末轮 SHLOG001 记录 `state=2 rounds=61 write_errors=0 gpt=0/0`。Data 记录 `st=2 hdr=0 wr=13584 cm=4921 er=0`。关机后表头 CRC 和种子身份匹配，五轮代次均为 1。ADB 在自动上电确认后的 156.2 秒恢复，`BootCurrent=0001`、`BootNext` 已消费。原版 GRUB、常驻内核、启动参数及配套文件比对通过。新版空白初始化逻辑通过宿主机和 Docker 的 RamBlock 测试，真机保留首轮创建的 Data。

最后两轮内核 SHA-256 为 `cff5347ff7324fe46a0a9f2463eb9818c8dc2615d21078303bed0b1578b975f4`。最终发布包包含独立根镜像，EDL 和整分区 Fastboot 入口完成预演，QEMU 通过独立交权、USB QFB1、TCP4 内存启动和双系统 QFB2 正反例。

## M4–M5 路线图

- 图形登录的当前阻塞是 `loginwindow` 读取 DIT 后执行 `MSR DIT, #1`（`0xd503415f`）触发 SIGILL。SC8280XP 真机的 Linux CPU 特性列表未报告 DIT。板级支持只读取保存的 PSTATE.DIT，写入仍由硬件处理。
- **M4**：GOP `0xc6200000`（`1920×1080` BGRA）macOS 桌面与 `QcomDwc3` USB。
- **M5**：原生 MDSS DPU 与 Adreno 690 GPU 加速。
