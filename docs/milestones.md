# 里程碑与真机验收记录

## 已完成里程碑

| 里程碑 | 状态 | 核心验收结论 |
| --- | --- | --- |
| M1：硬件基线与引导器 | 真机通过 | 完成 ESP/GPT 备份、`Q8BProbe.efi` / `Q8BUfsProbe.efi` 探测与 `Q8BStart.efi` + `DarwinBoot.efi` 交接 |
| M2：XNU 内核与早期设施 | 真机通过 | 编通 `16 KiB` `arm64e` XNU `12377.121.6` + 80 kext，打通轮询 UFSHCI 日志（`LBA 16..255`）与 `q8b_isa_emu.c` |
| M3a：存储栈 + SMP（单核/8 核） | 真机通过 | Run 5a R2（单核）与 Run 5b R2（8 核原生 `ICC_SGI1R_EL1`）均完整挂载 `Macintosh HD` / `SystemOS` / `App`，`SHLOG001` v5 `rounds=2 write_errors=0`，停在预期门禁 `offline scratch Data mount failed: 2` |
| M3b 持久化 Data 与 PID 1 | 真机通过 | 8 核续启，原版 `/sbin/launchd` 完成握手，挂载任务正常退出，末轮连续 60 次观测到 PID 1 为 launchd。 |
| M4 图形合成与显示 | 真机通过 | 1920×1080 GOP 回读、串口键鼠、设置助理地区选择、迁移、语言与辅助功能交互均有真机记录。 |
| M4 桌面会话 | 进行中 | 设置助理等待 `mdmclient` 的设备注册查询。原版 `mobileactivationd` 在 OIC 校验失败路径触发 SIGTRAP，具体错误原因待原生报告核实。Finder 和 Dock 尚未启动。 |
| 工程化重构（Buildroot/Docker + 独立 EDL 包） | 本地 + Docker 通过 | `envsetup.sh`、`Makefile` + `mk/*.mk`、`docker/Dockerfile`、`AUTO_BOOT.FLAG` 独立 512 MiB `esp.img`、LUN 0 `rawprogram0.xml`/`patch0.xml` 与 10 份 TLA+ 规约 |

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

## M4 真机图形启动（2026-12-26）

[重现命令和图形链路](./m4.md)使用与 M3b 相同的启动分区和 Data 身份。双系统试验使用 QFD2 或 QFD3 压缩包，UEFI 从常驻内核还原本轮内核，整包 CRC32 一致后交给 DarwinBoot。

| 标签 | 真机结果 |
| --- | --- |
| `m3b-edd84187` | GOP、IOSurfaceRoot 和离线 en0 已注册。WindowServer 缺少 Metal 设备，loginwindow 在请求启用 DIT 时收到 SIGILL。 |
| `m3b-32db98f0` | 兼容可选 DIT 与 SB 后 loginwindow 持续运行。WindowServer 的沙盒限制进程内 JIT。 |
| `m3b-70e8f728` | IOKit 共享环就绪。dyld 拒绝渲染服务依赖路径中的 `@rpath`。 |
| `m3b-61f5ba27` | 固定依赖路径后管理进程配对成功。Mesa 的 JIT 能力检查失败。 |
| `m3b-6c56d20d` | 自有服务使用 `allow-jit` 后创建 llvmpipe 设备。LLVM 默认代码页执行失败。 |
| `m3b-c059d5a1` | MCJIT 使用 `MAP_JIT`，已开始显示交换。串口交接重复写只读变量，约 42 秒时 panic。 |
| `m3b-581a625d` | 串口交接幂等化。180 秒时 WindowServer 147、loginwindow 150，完成 2,172 帧，第 1,941 帧为配对引导，Adler-32 为 `54b2c4cf`。 |
| `m3b-b51c83de` | 两个 IOHID 设备均打开。第 30.193 秒执行 Language Chooser，指针到达 (720, 540)。186 秒内完成 2,709 帧，截图为第 2,385 帧，Adler-32 为 `5e3d4036`。 |
| `m3b-c1da1c5b` | 10 GiB 大容量 RamBlock 只支持持久化直写，首次内存试验的数据写入失败，未能显示。 |
| `m3b-45284f11` | 内存试验显式使用可写稀疏页，1 个回车进入语言选择页，146 秒内 14,739 次内存盘写入无错误。 |
| `m3b-d8b7b6d9` | UEFI 交权后串口回传图形进程、GOP 预览，键鼠报告 9 份。220 秒内 UART 发送 149,593 字节，接收 476 字节，错误和超时均为零。 |
| `m3b-f7d34d99` | 串口选中简体中文。内存盘创建 swapfile0 后驻留量迅速增长，4 KiB 分配区耗尽，发生 panic。原有 SHNGDATA 全区摘要一致。 |
| `m3b-712f109e` | 压缩器模式 2，分块分配内存盘。202 秒时启动 Setup Assistant，348 秒时 WindowServer 与 loginwindow 更换 PID，376 秒时内存盘首次报满。600 秒时完成 8,586 帧，内存盘写入失败 57,189 次，本轮验收失败。恢复后持久化 Data 全区摘要一致。 |
| `m3b-d3ac5d9f` | DarwinBoot 交付 12,256 MiB 固定窗口，XNU 初始化 769,094 个页条目。压缩器沿用默认预算，`kmem_range_init` 在分配 `kmem_data_shared_range` 时 panic。冷启动回 Ubuntu 后从早期日志当前扇区收回 panic，持久化 Data 摘要一致，拒绝了上轮显示日志。 |
| `m3b-4552632b` | 压缩池 2.5 GiB，XNU 可用内存 13,371 MiB。351.7 秒时渲染管理进程因压缩空间不足退出，多名渲染进程随后收到 SIGTERM。430.9 秒时 WindowServer 以 `Metal failed to load fragment function` 退出。复启后回读到简体中文语言选择页，第 6,047 帧。1 MiB 消息环丢失了早期启动证据。 |
| `m3b-3e1179dc` | 压缩池 4.5 GiB，4 MiB 日志环。WindowServer 106、loginwindow 107 和设置助理 713 保持到 530 秒。语言选择进程结束时，退出的渲染进程 340 释放约 4 GiB。405 秒时实验盘分配 0x3f010 字节失败，累计 2,205 次错误。GPU 日志分组关闭时系统内存行也被过滤。本轮验收失败。 |
| `m3b-9cfb52e4` | 稀疏实验盘启用 LZ4。600 秒内 25,237 次写入无错误，300 次连续采样观察到 launchd。启用 Mesa 快速编译试验选项后，渲染进程 372 和语言选择器 322 均收到 SIGSEGV。第 8 帧只有指针，图形会话失败。后续恢复默认优化。 |
| `m3b-c2392b7c` | QFD3 首轮，546 个分块，54,758,383 字节。840 秒运行期内观察到 420 次连续 launchd 采样，压缩实验盘完成 38,825 次写入，失败为零，驻留 1,344 MiB。WindowServer 106、loginwindow 107 和设置助理 667 一直保持到结束。最后回读第 4,245 帧，只有深色背景和指针。RAM 验收通过，桌面验收失败，恢复后 SHNGDATA 全区摘要一致。 |
| `m3b-1d085297` | 540 秒内 270 次连续 launchd 采样，实验盘 38,862 次写入、零错误。第 336 至 540 秒，设置助理 PID 705 连续 103 份完整主线程栈命中 `MacBuddyAppDelegate.showSecurityRepairAlert` 和 `NSAlert.runModal`。原版镜像中的文案键为 `NO_OWNERS_ALERT_TITLE`。最后第 4,944 帧只有深色背景和指针。上板参数缺少同版上游的 `aks-keybag=1`，主机用同一驱动复现了两项初装状态查询均返回不支持。 |
| `m3b-fb7c0550` | 启用软件密钥包，空槽加载成功。设置助理 PID 747 查询所有者得到 NotFound，状态查询成功。244 份有效样本中恢复弹窗完整命中和截断均为零。英语初装经美国地区、新设备、书写与口述语言进入辅助功能。第 620 至 840 秒，主线程连续 111 次等待 `mdmclient` PID 189。第 6,219 帧通过显示验收，桌面验收失败。420 次连续 launchd 采样，实验盘 42,449 次写入、零错误，恢复后 SHNGDATA 全区摘要一致。 |
| `m3b-d4c5ced0` | 恢复原版激活服务执行，按同步等待的 PID 定向采集 `mdmclient`。416 槽完整保留，415 次连续 launchd 采样，实验盘共 73,105 次写入、零失败。第 12,510 帧通过显示验收，设置助理仍在辅助功能页，桌面验收失败。恢复 Ubuntu 后 SHNGDATA 全区摘要、BootOrder 和 BootCurrent 与试验前一致。 |
| `m3b-4bb9319e` | 180 秒原生服务异常专项。91 槽中 90 次连续观察到 launchd，RAM Data 写入 16,461 次，零失败。6 次串口请求全部成功，欢迎页进入语言选择器。第 1,729 帧通过显示验收，桌面验收失败。 |

`m3b-fb7c0550` 的串口 51 个请求都收到成功响应，包含 33 份预览和 18 次输入。WindowServer 106 与渲染进程 248 配对，设置助理 747 与渲染进程 819 配对。五个额外渲染进程以状态 `0x100` 退出，其中两个记录到启动时无待配对客户。两个已配对的核心渲染进程一直存活，6,275 帧全部完成复制和回收。

### 第 21 轮的注册查询

早期持久化试验的统一日志中，launchd 尝试启动原版 `mobileactivationd` 时记录了 141 次 `posix_spawn` 权限错误。上游内核默认执行限制包含该服务。Q8B 板级补丁从两个默认值中移除了这一项。`m3b-d4c5ced0` 使用原 Data 种子的 RAM 副本，原版系统、Metal 组件和引导器与前一轮一致。串口 34 份预览与 19 次输入全部收到成功响应。

在本轮的 `slots.txt` 中，376 份 `STKT` 均为 PID 191，另一同名进程 779 正常退出。按工作线程组的 `xN` 统计同一注册查询调用栈。

| BootLog 时段 | 快照数 | 等待查询的工作线程 | 同期界面 |
| --- | ---: | ---: | --- |
| 78–290 秒 | 80 | 3 | 语言选择器已有后台请求 |
| 294–478 秒 | 47 | 4 | 设置助理后台加入 |
| 482–1,440 秒 | 249 | 5 | 点击辅助功能页的 Not Now 后，设置助理主线程同步等待 PID 191 |

249 份快照中，设置助理 734 的 `HowDoYouConnectController.willBecomeVisible` 调用链均与 PID 191 的工作线程栈匹配。按 26C5035r 符号表还原，减去共享缓存偏移后依次命中同步 XPC 的 `0x184bbd594`、`-[MobileActivationMacOS getUCRTDEPEnrollmentState:]` 的 `0x207e8f8d4` 和 `getUCRTDEPEnrollmentStateMacOS` 的 `0x207e9207c`。再用服务自身镜像基址还原 `mdmclient+0x105170`，对应调用 `MAEGetUCRTDEPEnrollmentStateMacOSWithError` 后的返回点。

本轮 `msgbuf.txt` 按 PID 配对的 18 次 `mobileactivation` 执行和退出均为 `status 0x5 reason 2:5`。首次存活约 289 ms，其余为 50–75 ms。Hardware 卷映射成功。等待栈的下游端口显示 `p-1()`，无法将每个请求关联到一次具体的进程退出。同版上游曾记录 OIC 校验时的 SEP 通信错误，本轮缺少异常地址和对应断言，具体触发原因待核实。板级 `en0` 仍为离线接口。

在 1,424–1,440 秒的 9 份连续快照中，抓帧标识均为 `1/12510/dd13345a`，WindowServer 106 和 loginwindow 110 持续运行。1,442 秒的额外一槽含有序关机标记，launchd 已确认关机。整轮 Finder 与 Dock 有效 PID 数均为零。复核方法见 [M4 诊断](./m4.md)。

### 第 22 轮的原生服务异常

`m3b-4bb9319e` 沿用第 21 轮内核、原版系统、Data 种子和 Metal 组件。试验包 54,696,482 字节，CRC32 为 `c47954a3`。Q8B 在 216.9 秒后恢复 Ubuntu。10 GiB SHNGDATA 全区 SHA-256、BootOrder、BootCurrent 前后一致，ESP 文件内容差异只有 `XNU_PREBOOT.LOG`。

在本轮解码目录 `decoded/m3b-4bb9319e-f19bafa/` 中，`msgbuf.txt` 第 1524 行是首条类型 6 异常，第 1559 行是同 PID 的退出。334 行重复的 `[exc]` 记录按异常序号还原为 14 条原始异常和 14 条类型 10 退出通知。14 个独立 PID 均从 `exec` 到 `status 0x5 reason 2:5 flags 0` 完整配对。ESR 全部为 `0xf2000001`，对应 AArch64 软件断点。只使用已提交的槽 0–90，后面的槽保留了上一轮的数据。

同版 26C5035r 的原版 `mobileactivationd` 镜像 UUID 为 `9D5DFFA2-6446-39B8-BF6A-532F032816A2`，文件 SHA-256 为 `f845d60931c126f739881b2f1eb854b8b2478a6a03d0aa8c1a345e5aebb4bc15`。按 UniXNU 的原版用户态符号化方法，28 个 32 字节的现场窗口在 arm64e 映射中均唯一命中 `_main.cold.8`。该函数调用 `_os_crash`。它在 `_main` 有两个调用点，14 个不同加载基址的首个返回地址均对应其中同一处。其错误构造引用 `dealwith_activation` 和 `Failed to validate OIC.`。诊断器按这些版本特征识别调用点，具体错误文本须另查本轮报告。

`msgbuf.txt` 第 155、279 行分别记录 `USESEP=NO` 和 `isSEPAvailable = NO`。实际预链接清单与同版 profile 一致，软件密钥包提供本地密钥包操作，当前配置缺少 Apple SEP 后端。同版 SM8550 上游记录的 `SEP communication` 为排查线索。Q8B 消息环缺少这条原文，RAM 盘中的原生报告已在重启时释放。

第 86–180 秒的 48 份快照中，语言选择器 329 的工作线程指向 `mdmclient` 188。此轮 `STKT` 采样对象为 loginwindow 110。第 21 轮的语言选择器与注册查询对端同槽匹配 99 次，另有 249 份设置助理主线程等待。两次采集按各自启动标签计数。第 22 轮 WindowServer 106 与 loginwindow 110 持续运行，抓帧后 9 次采样覆盖 16 秒，1920×1080 像素校验为 `7af7af01`，Finder 和 Dock 均无有效 PID。

**后续试验准备**　Q8B 的 M41T11 与主机 UTC 同秒。三轮 ESP 备份中的 FAT 日志时间按 UTC 解释，主机取回镜像的时间与其相差试验时长加 41.0–41.6 秒。此前 XNU 缺少板钟回调，ArmDTPlatform 回退至内核编译日期减一天。新[联合采样流程](./m4.md)已通过主机、Docker、QEMU 和真机发布预演。预演标签 `m3b-9d40675a`，试验包 55,476,432 字节，CRC32 为 `8734e30b`。静态参数 989 字节，QEMU 实际交权 1,016 字节。真机的固件取时、原生报告类别及其与注册查询的关系待实测。

## 后续适配顺序

| 阶段 | 工作内容 | 真机验收 |
| --- | --- | --- |
| M4 用户会话 | 保留系统 WindowServer、loginwindow、Finder 和 Dock。用 CPU Metal 完成渲染，用串口观察可重复的输入和绘制。 | 一轮启动内对齐 PID、抓帧和回读校验。观察 Finder、Dock 持续运行与可辨认的桌面，实测切换窗口。 |
| M4 日常启动 | 处理首次设置、用户持久化、冷启动、板载显示输出和实体键鼠。固件 framebuffer、原生外接显示与物理 USB 在各自链路上取证。 | 冷启动复用原有用户和卷，显示器看到相同画面，实体键鼠可操作。独立 EDL/Fastboot 包在专用安装目标上复测。 |
| M5 原生驱动 | 先完成 SC8280XP 的时钟、电源、DMA 和中断交接，再依次接入 MDSS、Adreno 690、联网和音频设备。 | 显示模式与热插拔、GPU 输出和 CPU 基准逐帧核对、网卡真实双向通信、音频回放与休眠恢复分别实测。 |

串口与 UFS 诊断通道保留到原生驱动能独立排障。硬件加速用同一组 Core Animation 场景同软件输出比对。TLA+ 用于设计期复核所有权、错误恢复和发布顺序。
