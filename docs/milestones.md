# 里程碑与真机验收记录

## 已完成里程碑

| 里程碑 | 状态 | 核心验收结论 |
| --- | --- | --- |
| M1：硬件基线与引导器 | 真机通过 | 完成 ESP/GPT 备份、`Q8BProbe.efi` / `Q8BUfsProbe.efi` 探测与 `Q8BStart.efi` + `DarwinBoot.efi` 交接 |
| M2：XNU 内核与早期设施 | 真机通过 | 编通 `16 KiB` `arm64e` XNU `12377.121.6` + 80 kext，打通轮询 UFSHCI 日志（`LBA 16..255`）与 `q8b_isa_emu.c` |
| M3a：存储栈 + SMP（单核/8 核） | 真机通过 | Run 5a R2（单核）与 Run 5b R2（8 核原生 `ICC_SGI1R_EL1`）均完整挂载 `Macintosh HD` / `SystemOS` / `App`，`SHLOG001` v5 `rounds=2 write_errors=0`，停在预期门禁 `offline scratch Data mount failed: 2` |
| M3b 持久化 Data 与 PID 1 | 真机通过 | 8 核续启，原版 `/sbin/launchd` 完成握手，挂载任务正常退出，末轮连续 60 次观测到 PID 1 为 launchd。 |
| M4 图形合成与显示 | 真机通过 | 1920×1080 GOP 回读、串口键鼠、设置助理地区选择、迁移、语言与辅助功能交互均有真机记录。 |
| M4 桌面会话 | 独立 RAM 卷真机通过 | 第 35 轮原生密码登录后，Finder 与 Dock 连续运行 666 秒。实测打开窗口、切换目录、后退、关闭和重开，GOP 全屏抓帧通过。 |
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
| `m3b-9d40675a` | 180 秒联合采样。语言选择器和注册查询栈同槽匹配 49 次。板钟生效，14 次 SIGTRAP。9 次串口请求全部成功。1920×1080 第 1,792 帧通过显示验收，画面仍为语言选择器，桌面验收失败。 |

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

26C5035r 原版 `mobileactivationd` 通用文件的 SHA-256 为 `f845d60931c126f739881b2f1eb854b8b2478a6a03d0aa8c1a345e5aebb4bc15`。实际运行的 arm64e 切片 UUID 为 `828906FF-D325-3BC9-9F28-0B3A8FD7AF5B`。按 UniXNU 的原版用户态符号化方法，28 个 32 字节的现场窗口在 arm64e 映射中均唯一命中 `_main.cold.8`。该函数调用 `_os_crash`。它在 `_main` 有两个调用点，14 个不同加载基址的首个返回地址均对应其中同一处。其错误构造引用 `dealwith_activation` 和 `Failed to validate OIC.`。诊断器按这些版本特征识别调用点，具体错误文本须另查本轮报告。

`msgbuf.txt` 第 155、279 行分别记录 `USESEP=NO` 和 `isSEPAvailable = NO`。实际预链接清单与同版 profile 一致，软件密钥包提供本地密钥包操作，当前配置缺少 Apple SEP 后端。同版 SM8550 上游记录的 `SEP communication` 为排查线索。Q8B 消息环缺少这条原文，RAM 盘中的原生报告已在重启时释放。

第 86–180 秒的 48 份快照中，语言选择器 329 的工作线程指向 `mdmclient` 188。此轮 `STKT` 采样对象为 loginwindow 110。第 21 轮的语言选择器与注册查询对端同槽匹配 99 次，另有 249 份设置助理主线程等待。两次采集按各自启动标签计数。第 22 轮 WindowServer 106 与 loginwindow 110 持续运行，抓帧后 9 次采样覆盖 16 秒，1920×1080 像素校验为 `7af7af01`，Finder 和 Dock 均无有效 PID。

### 第 23 轮联合采样（2026-12-27，上海时间）

`m3b-9d40675a` 使用提交 `0234f42`，试验包 55,476,432 字节，CRC32 为 `8734e30b`。静态参数 989 字节，固件加入 RTC 后实际交权 1,016 字节。主机与 Ubuntu 在 217.5 秒后恢复 ADB 通信。启动顺序与 BootCurrent 前后一致，BootNext 已消费。ESP 仅更新 Q8BStart 和预引导日志。10 GiB SHNGDATA 全区摘要一致，代次为 1，RAM 盘完成 16,403 次写入，失败为 0。

- **时间与服务**　固件读取 M41T11 所在平台的 EFI 时钟，UTC 秒为 1798301800。XNU 采用板钟回调值 1798301801，超过平台下限 1798207323。91 个日历样本按 19.2 MHz 物理计数器对齐后最大偏差 1 秒。90 次连续采到 PID 1 为 launchd。板钟生效后，14 个激活服务 PID 仍全部因 SIGTRAP 退出。
- **原版异常**　先前取了 `dwarfdump --uuid` 第一行的 x86_64 UUID `9D5DFFA2-6446-39B8-BF6A-532F032816A2`，导致首次回放报告 0 个 OIC 调用点。用 `otool -arch arm64e -l` 的 LC_UUID 重新核对，28 条异常的镜像均匹配 arm64e。按 PID 配对类型 6 和类型 10、退出信号、ESR 与首个返回地址，14 次均命中第 22 轮的 OIC 校验失败调用点。回归用例独立保存三个架构的 UUID。
- **系统报告**　`decoded/m3b-9d40675a-f0465ae/msgbuf.txt` 第 1717 行记录首次退出。第 21.06 秒首次扫描为空，第 33.12 秒匹配到 PID 244 和 186 的报告。15 次扫描累计读取 77 次，包含重复读取，错误为 0。两条保留记录均为类别 1。分类器没有在同条消息中匹配到 OIC 和 SEP 通信原因。Hardware 映射返回 0，ACM 报告 SEP 不可用，en0 离线。
- **图形与等待**　WindowServer 104、loginwindow 107、语言选择器 328。第 84–180 秒的 49 份快照中，后台线程均指向 `mdmclient` 183，同槽服务端各有三个工作线程命中同步注册查询。其下游接收者 PID 未解析。同期主线程有 33 份在 MPSImage 编码时查询管线属性，13 份在 RenderBox 等待命令缓冲完成，内核记录为条件变量等待。第 86–142 秒 GOP 帧号仍从 675 增至 1660。
- **验收**　串口确认欢迎页后发出一次回车，第 1,752 帧可见语言列表。GOP 完整回读第 1,792 帧，Adler-32 为 `9867d40e`，最终提交 1,933 帧。此次观察止于语言选择器。设置助理、Finder 与 Dock 均未出现，桌面验收失败。进入网络页前的主线程等待由第 21 轮长测证实。

### 第 23 轮之后的离线验证

Q8B 桥接库现在随管线创建回复返回工作组上限与执行宽度。在 M1 Max 上按相同调用顺序读取 64 对属性，旧客户端和旧服务需 128 次额外回复，新版两端配合时为 0，两种交叉组合各为 128。四种组合均读到上限 1024、宽度 32。1080p MPS 模糊测试的两帧输出在关闭、首次写入和复用缓存三种模式下逐字节一致。以上为主机验证，板端时延需要下一轮比较。

### 第 24 轮图形内存回归与原生日志（2026-12-27，上海时间）

`m3b-ef0ba252` 的 [720 秒联合采样](./m4.md)使用 55,369,721 字节试验包，CRC32 为 `183919cb`。本轮保留原版激活服务。串口第 758 帧显示欢迎页，第 1,075 帧显示语言列表。确认语言后，主线程长时间等待渲染，随后发生内存压力。RAM 启动通过，显示和桌面均未通过。

- **原生服务**　16 次激活服务 SIGTRAP 均与 OIC 失败调用点配对。第 63.21 秒读到本轮汇总，系统日志查询成功，共 138 条事件。PID 189、244、314、378 均有明确 OIC 失败消息。按当时的 `Failed to validate OIC` 匹配规则，同一条消息明示 SEP 通信原因的数量为 0。采集进程可以访问 Hardware 与 MobileActivation 目录，FactoryData 返回 ENOENT。IPS 扫描 12 次，累计读取 79 次，错误为 0。
- **渲染队列**　语言选择器 328 配对渲染进程 347。第 88–230 秒，72 个快照均记录了后台向 `mdmclient` 185 发起的注册查询及同槽服务端调用栈。其中第 96–230 秒的 68 个快照中，主线程处于 RenderBox 的 `render_updates` 同步队列等待。第 154、158、232 秒，进程 347 的内存占用分别为 3,753、6,765、9,783 MiB。该值来自 XNU 的 `phys_footprint`，包括压缩内存计费。
- **异常顺序**　快照的第 230–232 秒之间，内核消息时钟第 245.15–245.32 秒，XNU 因 `vm-compressor-space-shortage` 终止 194 个进程，含渲染管理进程 249 和 `mdmclient` 185。随后 WindowServer 对应的渲染进程 252 收到 SIGTERM，WindowServer 105 收到 SIGSEGV，重启为 628。第 248–720 秒的 237 个快照帧号均为 2,433，最终 1920×1080 抓帧仅有黑底和指针，Adler-32 为 `3d20beba`。设置助理、Finder、Dock 均无有效 PID。
- **恢复**　361 槽全部提交，360 次连续采到 launchd，RAM 盘写入 23,074 次，失败为 0。ADB 在 758.3 秒后恢复。ESP 仅更新预引导日志，BootCurrent、BootOrder、10 GiB SHNGDATA 摘要一致。

原始回放目录为 `out/hardware-captures/m3b-ef0ba252/decoded/m3b-ef0ba252-f192eba/`。核对 `msgbuf.txt` 第 2436、2692–2696、3967、4037、4207、4396、4399 行和 `slots.txt` 第 14811 行。主线程同步等待和渲染内存增长的因果关系通过队列限流做对照。

### 第 25 轮恢复设置助理（2026-12-27，上海时间）

`m3b-b369d6ac`，720 秒，55,357,755 字节，CRC32 为 `432e877f`。Metal 桥按队列限制在途命令缓冲，保留管线属性复用与当轮着色器缓存。连续提交 24 帧的三组宿主测试均收到全部完成回调，在途峰值为 3，末帧所有像素通过核对。

- **真机绘制**　语言选择器 329 对应的渲染进程 351 峰值 1,246 MiB。全轮单进程峰值 2,018 MiB，压缩池峰值 649 MiB，压缩空间不足导致的进程终止为 0。WindowServer 104 与 loginwindow 113 全程稳定。语言选择器的 55 份注册查询快照中，RenderBox 同步排队由上轮 68 份降为 0，命令完成等待仍有 8 份。第 142 秒首次采到设置助理 688。
- **注册查询**　39 次串口请求全部成功。经英语、美国地区、设置为新设备、书写与口述语言，点击辅助功能的 Not Now。第 354–720 秒连续 184 份快照的设置助理主线程都在等待 `mdmclient` 187，184 份同槽服务栈均命中 `getUCRTDEPEnrollmentState`。第 4,553 帧完整回读 1920×1080 辅助功能页，Adler-32 为 `8f60ad87`，共 4,747 帧。显示通过，桌面未通过。
- **原生诊断**　16 次激活异常全部命中 OIC 失败调用点。统一日志首次查询共 172 个事件，5 个 PID 均为 `category=2 detail=9`。每个进程分别出现 OIC 校验失败与 SEP 通信消息，未出现两者同条的直接原因。Hardware、MobileActivation 存在，FactoryData 返回 ENOENT。见 `decoded/m3b-b369d6ac-f05d735/msgbuf.txt` 第 2476、2678–2683 行和 `slots.txt` 第 23335 行。
- **恢复**　361 槽，360 次连续 launchd，51,441 次 RAM 写入，失败为 0。Ubuntu 在 758.7 秒后恢复，启动顺序、当前启动项、SHNGDATA 全区摘要一致，ESP 仅更新预引导日志。

### 第 26 轮首次到达创建账户页（2026-12-27，上海时间）

`m3b-87cba020` 使用 720 秒内存试验，55,564,445 字节，CRC32 为 `bdf43799`。[串口网络](./m4.md#串口网络与初装复现)启用后，板端 en0 先挂接并报告链路有效。主机与 Q8B 交换 DHCP DISCOVER、OFFER、REQUEST、ACK，随后出现双向 DNS 和 TCP 流量。网络和调试输入共用串口。首段控制台在连续收包时拒绝键盘请求，修正输入调度后在同一启动中重连一次。两段分别记录 26、208 个主机待发队列丢包。

- **画面**　WindowServer 106、loginwindow 109、设置助理 747。串口第 2,773 帧为辅助功能，点击 Not Now 后第 2,798 帧为数据与隐私说明，第 2,900 帧显示 Create a Mac Account。BootLog 导出第 2,907 帧完整的 1920×1080 空白账户表单，Adler-32 为 `1e2c2cb3`。第 720 秒仍运行设置助理。Finder 和 Dock 尚未启动，显示通过，桌面验收失败。
- **前台与后台**　234 份有效主线程快照中，进入网络页前等待 `mdmclient` 的计数为 0。另有 228 份快照采到设置助理工作线程与同槽 `mdmclient` 192 的注册查询栈，语言选择器后台有 113 份。初装前台可以推进，服务端仍在等待。
- **原生异常**　16 次原版激活服务 SIGTRAP 仍命中 OIC 失败调用点。采集器在第 120 秒查询统一日志，351 个事件覆盖 10 个 PID。每个 PID 的 OIC 失败前 250 ms 内都出现过独立 SEP 通信消息，后置计数 0。同条直接原因计数为 0。Hardware、MobileActivation 检查成功，FactoryData 返回 ENOENT。
- **稳定性**　压缩池峰值 1,036 MiB，因压缩空间不足终止的进程为 0。内核另记一次 IntelligencePlatformComputeService 的单进程限额终止。关机阶段有一条串口网络请求返回 ERR。361 槽均提交，连续采到 launchd 360 次，RAM 写入 48,808 次，失败为 0。ADB 在 757.9 秒后恢复，启动顺序、当前启动项与 SHNGDATA 全区摘要一致，ESP 仅更新预引导日志。

回放 `out/hardware-captures/m3b-87cba020/decoded/m3b-87cba020-efc1c69/` 下 `msgbuf.txt` 第 1730–1731、3182–3192、9307 行及 `slots.txt` 第 34213、34223、34247 行。两段主机观测记录在 `build/m3b/trial/m3b-87cba020/boot.log`，第二段从第 908 行开始，网络计数重新起算。

### 第 27 轮连续复现创建账户页（2026-12-27，上海时间）

`m3b-b84e3612` 使用与第 26 轮相同的内核和运行组件，观察时长 600 秒，试验包 55,564,445 字节，CRC32 为 `ab29a663`。主机从启动起运行 `make m4-console M4_NET=1`，单次连接覆盖全部交互。主机待发队列满时暂停从适配器取帧，键盘或指针请求可等候正在发送的网络帧，等候上限 1 秒。

| 判据 | 实测 |
| --- | --- |
| 串口与网络 | 2,557 条连续请求全部 ACK OK。末次 LIVE 记录板端发送 2,185 帧、接收 2,412 帧、网络错误 0。DHCP 收到 OFFER 和 ACK，DNS 与 TCP 有双向数据。主机适配器退出时统计丢弃 106 帧。 |
| 原生页面 | 语言选择 862 帧、地区 997 帧、迁移 1,015 帧、书写与口述语言 1,033 帧、辅助功能 1,041 帧、数据与隐私 1,165 帧、创建 Mac 账户 1,225 帧。 |
| 注册查询 | 222 份设置助理有效主线程快照中网络页等待为 0。第 168–600 秒，217 份工作线程快照与同槽 `mdmclient` 184 的注册查询栈匹配。 |
| 激活异常 | 16 次 SIGTRAP 均命中 OIC 失败调用点。第 123.14 秒采到 350 条统一日志，10 个 PID 全为 `category=2 detail=25`。每个 PID 的 OIC 校验失败前 250 ms 内都出现独立 SEP 通信消息。 |
| 会话 | WindowServer 106、loginwindow 109、设置助理 699。单进程峰值 1,992 MiB，压缩池峰值 998 MiB。无压缩空间不足导致的进程终止。另有一次 IntelligencePlatformComputeService 的单进程限额终止。 |
| 画面与验收 | 1920×1080 原始 GOP 抓帧为第 1,266 帧，Adler-32 为 `568a1b80`，画面为本地账户空白表单。RAM 和显示通过。Finder 与 Dock 均未出现，桌面未通过。 |
| 恢复 | 301 槽全部提交，连续 300 次 launchd，54,318 次 RAM 写入，失败为 0。637.0 秒后恢复 Ubuntu，BootNext 已消费，BootOrder、BootCurrent 和 10 GiB SHNGDATA 全区摘要一致，ESP 仅更新预引导日志。 |

核对 `out/hardware-captures/m3b-b84e3612/display.png`、`decoded/m3b-b84e3612-efd8059/msgbuf.txt` 第 1705、3215–3225、5205 行及 `build/m3b/trial/m3b-b84e3612/boot.log`。连续两次联网启动均进入创建账户页。与第 25 轮离线基线相比，内核和运行组件也有更新，实测结论限于当前整套配置。后续仍需确认账户创建、注册回复、桌面会话与冷启动持久化。

### 第 28 轮首次提交本地账户（2026-12-27，上海时间）

`m3b-983a8b8f` 沿用第 27 轮内核和运行组件，观察 840 秒。设置助理 PID 720 在第 414–416 秒有 2 份快照等待建账，第 418–720 秒有 152 份快照等待快速用户切换。两段同步 XPC 都发向 `mbsystemadministration` PID 327。后台 `mdmclient` 查询匹配 316 份快照，前台网络页等待为 0。

| 观察点 | 同轮证据 |
| --- | --- |
| 调用区分 | 对齐 26C5035r 的 Setup Assistant arm64e 镜像后，`+0x58560` 对应 `createUserWithInfo:completionBlock:`，`+0x58b94` 对应 `performFastUserSwitchToLocallyCreatedUserWithUID:…`。上层均为 `commitUserAccount`，两次返回位置分别为 `+0x7bd1c` 和 `+0x7beec`。 |
| 卷与用户目录 | OpenDirectory 两次查询卷所有者之间，APFS 添加解锁记录返回 `ENXIO`。两次 `ditto` 和两次 `chmod` 成功，`touch`、`find` 和 `DirectoryTools` 退出码均为 1。见本轮 `decoded/m3b-983a8b8f-f073bd0/msgbuf.txt` 第 9279–9305 行。 |
| 会话切换 | 原 loginwindow 108 在场时出现 1262。等待约 5 分钟后，设置助理提示登录以完成建账。选择 Log In 后，设置助理正常退出。第 5906 帧显示金门大桥壁纸。快速注销结束了 1262，WindowServer 106 正常退出，1859 接替。第 822 秒出现新的设置助理 1943。 |
| 验收 | 新 WindowServer 打开显示接口后 `copy` 停在 5917，最终抓帧为黑底指针。Finder、Dock 全程为 0。RAM 通过，显示和桌面均未通过。 |
| 恢复 | 421 槽、420 次连续 launchd，58,468 次 RAM 写入、失败 0。串口 3,707 个 ACK 全部连续成功，主机网络丢弃 0 帧。877.1 秒后 Ubuntu 恢复，BootOrder 和 Data 全区摘要一致，ESP 仅预引导日志变化。 |

原种子的 `Library/User Template` 下有 415 个指向只读系统模板的文件链接。宿主用同版 Non_localized 和 English.lproj 依次复制，合并后 23 个链接更新时间均返回 `EROFS`，`find -exec touch` 退出码为 1。普通文件对照退出码为 0。这个实验解释了目录初始化可能的失败路径，会话切换仍需服务端证据。

### 第 29 轮首次到达许可页（2026-12-27，上海时间）

`m3b-6ff739e3` 使用登录专项内核和板钟，观察 1,440 秒。试验包 55,094,397 字节，CRC32 为 `3966c8fb`。这是加入管理员身份核验和用户目录模板修复前的对照。

- **第 430–434 秒**，两份快照等待建账，目标服务为 PID 325。APFS 添加解锁记录返回 `ENXIO`，`touch` 与 `DirectoryTools` 均返回 1。
- **第 438–738 秒**，76 份快照中，设置助理 711 的工作线程等待快速用户切换。服务端 325 的工作线程在 `_logInUser:withPassword:switchingToUser:` 中休眠，返回地址为主镜像偏移 `0x138b0` 和 `0xbbac`。新 loginwindow 1240 的工作线程调用 `AuthorizationCopyRights`，等待 `authd` 118。此处定位到等待边界，仍需确认授权服务的处理结果。
- **第 758–866 秒**，选择 Log In 后第 5,264 帧显示金门大桥壁纸。第 770 秒 WindowServer 1761 和 loginwindow 1760 出现，第 786 秒新设置助理 1850 出现。第 5,301 帧已能辨认许可条款。
- **第 1,440 秒**，完整抓帧为第 5,311 帧，Adler-32 为 `3798cdcc`。许可页等待选择，415 槽均无 Finder 与 Dock。RAM、显示验收通过，桌面验收失败。

本轮共 414 个连续 launchd 样本，RAM 写入 70,078 次，失败 0 次。6,271 条串口请求连续成功，主机适配器丢弃 77 帧，板端网络错误 0 次。板钟最大偏差 1 秒。1,477.4 秒后 Ubuntu 恢复，启动顺序和持久化 Data 全区摘要一致。复核 `out/hardware-captures/m3b-6ff739e3/display.png` 和 `decoded/m3b-6ff739e3-f1929d0/slots.txt`。

### 第 30 轮验证首个管理员和主目录（2026-12-27，上海时间）

`m3b-471714e0` 保留第 29 轮内核、固件和原始种子。登录试验的第二阶段挂载程序将用户模板中的系统链接还原为普通文件，增加只读账户检查作业。观察 1,080 秒，试验包 55,100,478 字节，CRC32 为 `104c0a36`。

| 观测 | 第 29 轮 | 第 30 轮 |
| --- | --- | --- |
| 建账阶段的 touch、find、DirectoryTools 退出码 | 1、1、1 | 0、0、0 |
| 账户检查 | 未启用 | PID 250 在空基线后观察到首个用户、主目录属主匹配、属于管理员组，退出码 0 |
| 快速用户切换 | 438–738 秒，76 槽 | 454–754 秒，76 槽 |
| 同槽匹配设置助理、服务端休眠、登录窗口授权请求 | 76 槽 | 75 槽 |
| 最终画面 | 软件许可页 | 软件许可页，第 5,191 帧，Adler-32 为 `a53ccd15` |

APFS 添加解锁记录仍返回 `ENXIO`。主目录初始化已通过，自动切换仍等待约 300 秒。账户核验和登录会话分开计数。选择 Log In 后，设置助理 707 正常退出，窗口服务与登录窗口重建，设置助理 1908 再次启动。许可页留待设备所有者选择。

325 槽写入错误为 0，324 次连续 launchd，71,369 次 RAM 写入均成功。第 1,080 秒的快照仍显示 WindowServer 1815、loginwindow 1813 和设置助理 1908，末次串口采样才出现关机时的窗口服务状态 6。5,060 次连续 ACK 成功，主机丢弃 16 帧。RAM 和显示通过，Finder 和 Dock 验收未通过。恢复后仅预引导日志变化。核对本轮 `decoded/m3b-471714e0-f0939fb/msgbuf.txt` 第 2110、8904、8926–8939 和 9111 行。

### 第 31 轮复核账户记录与许可页（2026-12-27，上海时间）

`m3b-9bbd7a80` 保持第 30 轮的 1,080 秒观察窗口。试验包 55,100,552 字节，CRC32 为 `491c158f`。本轮直接用同一条 OpenDirectory 用户记录核对主目录属主和唯一的本地管理员组，重复 UID 会终止核验。主机只接受同一 PID 的一次完整启动和退出记录。

- **本地管理员**　`q8b-account` PID 246 退出码为 0，确认首个普通用户从无到有、主目录属主一致且属于管理员组。`touch`、`find` 和 `DirectoryTools` 连续两轮正常退出。APFS 解锁记录仍返回 `ENXIO`。见 `out/hardware-captures/m3b-9bbd7a80/decoded/m3b-9bbd7a80-f187b80/msgbuf.txt` 第 2088、8806、8832–8842、9120 行。
- **首次交接**　470–474 秒建账，478–778 秒等待切换。78 份快照匹配账户服务，其中 75 份在同一时刻匹配设置助理、服务端休眠和登录窗口的授权等待。选择 Log In 后，旧会话正常注销，新 WindowServer 1820、loginwindow 1819 与设置助理 1910 进入软件许可页。
- **验收**　1920×1080 回读第 5,389 帧，Adler-32 为 `136d8b44`。325 个快照槽均未观察到 Finder 和 Dock。324 次连续 launchd、67,449 次 RAM 写入、写入失败 0 次。RAM 和显示通过，桌面验收失败。串口 4,717 次连续 ACK，网络错误 0，主机丢弃 57 帧。
- **恢复**　1,117.7 秒后 Ubuntu 恢复，单次启动项已消费。ESP 仅预引导日志变化，BootCurrent、BootOrder 和 10 GiB SHNGDATA 摘要均与启动前一致。临时账户随 RAM 盘释放。

离线复核使用 `make m3b-verify M3B_TAG=m3b-9bbd7a80`、`make m4-display-verify M3B_TAG=m3b-9bbd7a80` 和 `make m4-verify M3B_TAG=m3b-9bbd7a80`。原始采集由台架本地保管。常驻镜像另经 Docker 重新暂存和构建，512 MiB ESP 回读 13 个文件逐字节一致。QEMU 自动启动、EDL 与 Fastboot 预演、独立包 10 个文件的 SHA-256 校验均通过。

### 第 32 轮许可确认与首次原生登录页（2026-12-27，上海时间）

`m3b-80dfbce0` 复用第 31 轮内核、挂载程序和登录组件。观察 1,440 秒，试验包 55,100,552 字节，CRC32 为 `148e6909`。本轮将全屏抓帧的首次尝试提前到定时重启前 30 秒。

- **建账与切换**　账户观察进程 250 正常退出。第 454 秒观察到建账等待，第 458–758 秒观察到 76 槽快速用户切换等待，其中 75 槽匹配完整的三方调用链。切换末次命中后同一 loginwindow 1242 继续等待 authd，共 9 槽，直至第 794 秒。APFS 添加卷解锁记录仍返回 `ENXIO`。
- **许可及引导完成页**　选择 Log In 后，第 810 秒观察到 WindowServer 1815 和 loginwindow 1814。设置助理 1905 在第 826 秒出现。按设备所有者选择确认许可和二次弹窗，随后第 6,515 帧显示金门大桥及 Get Started。点击后第 1,050 秒观察到设置助理退出，WindowServer 2416、loginwindow 2410 接替。
- **普通登录**　第 1,066–1,440 秒，103 槽命中 loginwindow 的授权调用，目标 authd 124。内核消息时钟 1,073.98 秒观察到 SecurityAgent 2433，1,156.25 秒观察到 authorizationhost 2468。输入前已能观察到授权调用。提交登录后仍显示登录页，等待样本数不能推算认证尝试次数或返回状态。
- **验收与恢复**　第 1,412 秒首次发布 1,920×1,080 抓帧，帧号 7,967，Adler-32 为 `eab91762`。415 槽、414 次连续 launchd、70,535 次 RAM 写入，写入错误为 0。5,094 条 ACK 连续成功，110 次 HID 报告零错误，主机网络丢弃 57 帧。RAM 和显示通过，Finder 与 Dock 均为零，桌面验收失败。1,476.9 秒后恢复 Ubuntu，启动顺序和持久化 Data 全区摘要一致，ESP 仅预引导日志变化。

复核本轮 `out/hardware-captures/m3b-80dfbce0/decoded/m3b-80dfbce0-efef196/msgbuf.txt` 第 9021、9188、17360、17529、17765、17891、18157 行，以及 `slots.txt` 第 40169 行。主机用 `make m4-display-verify M3B_TAG=m3b-80dfbce0` 和 `make m4-verify M3B_TAG=m3b-80dfbce0` 分别回放。

### 第 33 轮认证目录与账户策略（2026-12-27，上海时间）

`m3b-f9ea3683` 首次运行 `M4_TRACE=auth`，观察 1,440 秒。试验包 55,318,001 字节，CRC32 为 `62c9927c`。

- **目录**　账户观察进程 248 返回 0。两个目录节点均能唯一匹配首个普通 UID，用户 GUID 相同，主目录属主与管理员组检查通过，账户策略在查询时允许认证。APFS 添加卷解锁记录依然返回 `ENXIO`。
- **会话**　第 418 秒命中建账等待。第 422–722 秒切换等待共 76 槽，其中 75 槽匹配三方调用链。此后又有 8 槽持续等待同一 authd，末次为第 754 秒。许可和完成页确认后，第 974 秒 loginwindow 2326 已启动，WindowServer 1803 仍在。第 978 秒 WindowServer 2332 接替。第 990–1,440 秒共 122 槽匹配授权等待。
- **取证边界**　系统时钟第 1,399 秒生成的登录摘要返回 `status=3`。本版把扫描条数或分组数量超限统一报告为 3，并清空部分结果。后续版本以静态日志格式提前过滤，单独报告分组超限。见 `out/hardware-captures/m3b-f9ea3683/decoded/m3b-f9ea3683-f06cb21/msgbuf.txt` 第 9153、17005、17236、17387、17759、18396、18407 行。
- **验收与恢复**　第 1,412 秒首次发布第 8,988 帧，Adler-32 为 `46e78ced`。仍为原生登录页。415 槽、414 次连续 launchd、67,115 次 RAM 写入，写入错误为 0。5,961 个连续 ACK 成功，106 次 HID 报告零错误，主机网络丢弃 207 帧。RAM 和显示通过，桌面未通过。1,476.9 秒后 Ubuntu 恢复，持久化 Data 摘要和引导顺序一致，ESP 仅预引导日志变化。

### 第 34 轮快速切换与普通登录的 PAM 认证失败（2026-12-27，上海时间）

`m3b-d88749b8` 沿用 [`M4_TRACE=auth`](./m4.md#普通登录取证)，观察 1,320 秒。试验包 55,164,328 字节，CRC32 为 `7a28b116`。按静态日志格式预筛后，系统启动第 1,278 秒的登录摘要返回 `status=0`，扫描 46 条记录，匹配 5 组事件。

- **建账与目录**　BootLog 第 466 秒命中建账等待，同槽 `[timebase]` 对应系统启动后 479.42 秒。内核消息时钟 479.643 秒，APFS 添加卷解锁记录返回 `ENXIO`。OpenDirectory（OD）在系统启动第 479 秒记录一次密码更改错误 `5103`。摘要只保留整秒时间，无法确定两者的先后和因果关系。OD 在第 480–1,060 秒记录 34 条拒绝更改密码的日志，另在第 828–848 秒报告 4 次卷解锁记录缺失。
- **认证结果**　`q8b-account` PID 251 退出码为 0，首个本地管理员、主目录属主和认证节点身份核验通过，目录策略在查询时允许认证。系统启动后第 486 秒（快速用户切换）和第 1,130 秒（普通登录），authorizationhost 1352 和 2486 各记录一次 PAM 认证失败，`pam_authenticate` 均返回 9。
- **会话**　BootLog 第 470–770 秒有 76 槽等待快速切换，其中 75 槽匹配三方调用链。此后连续 9 槽观察到 loginwindow 仍在等待同一 authd，直至第 806 秒。第 1,022 秒设置助理已退出，WindowServer 2433 和 loginwindow 2427 接替。第 1,034–1,320 秒有 81 槽等待 authd 121。
- **验收与恢复**　BootLog 第 1,292 秒首次发布 1,920×1,080 的第 7,598 帧，Adler-32 为 `52b3554c`，画面仍为原生登录页。385 槽均未观察到 Finder 和 Dock。384 次连续 launchd、56,529 次 RAM 写入，写入错误为 0。RAM 和显示通过，桌面未通过。106 次 HID 报告零错误，UART 累计 2 次超时。串口前 5,636 个 ACK 连续成功，末两条返回 `ERR`。Ubuntu 恢复后，持久化 Data 全区摘要和引导顺序一致，ESP 仅预引导日志变化。

复核 `./out/hardware-captures/m3b-d88749b8/decoded/m3b-d88749b8-f1b5aa2/msgbuf.txt` 第 9768、9890、9930、18876、19195–19200 行，同目录 `slots.txt` 第 19560、38957–38966、46575–46577、48157–48181 行，以及 `./build/m3b/trial/m3b-d88749b8/boot.log` 第 6475–6481 行。

### 第 35 轮原生密码登录与 Finder 桌面交互（2026-12-27，上海时间）

`m3b-efc4bda1` 在 16 GiB Q8B 上以 12,256 MiB 窗口、8 核、串口键鼠和网络、`M4_TRACE=auth` 观察 840 秒。试验包 55,399,594 字节，CRC32 为 `3410c59d`，内核 SHA-256 为 `9c5370ea1f7df0246e8c8b84399a0cd1f5a6fa35ceb60143e0bd6631219722b6`。本轮同时采用预置测试账户和提前声明的 RAM 介质属性，两项改动对初装建账的影响需另做对照。

- **账户与登录**　使用同一 APFS 卷 UUID 的独立种子，手动在原生登录窗口提交一次密码。系统运行时间第 60.607 秒，账户观察进程 280 返回等待状态 `0x1100`，即预置管理员检查退出码 17。第 158.876 秒启动 authorizationhost 488。第 186.325–186.382 秒依次启动 Dock 753、SystemUIServer 754、Finder 755。第 798 秒的统一日志查询完成，过滤后匹配 0 条。登录结果由随后同一会话的进程、画面和操作共同确认。
- **桌面交互**　BootLog 第 174–840 秒的 334 个连续快照中，WindowServer 106、loginwindow 109、Finder 755、Dock 753 持续运行，设置助理和语言选择器 PID 均为 0。第 802 帧可见 Dock。第 1,180 帧前台为 Finder 的“最近使用”，第 1,311 帧切到“应用程序”。第 1,430 帧后退，第 1,438 帧关闭 Finder，第 1,445 帧回到桌面，第 1,450 帧从 Dock 重开窗口，第 1,466 帧再次进入“应用程序”并显示应用图标。
- **抓帧与验收**　第 812 秒首次发布 1920×1080 的第 1,467 帧，Adler-32 为 `fb39080e`，覆盖发布起的 15 槽、28 秒。导出 PNG 的 SHA-256 为 `ee1e17154fa0322db924875199a3e93d9f82366fa97d2e069062a931afcdbe30`。连续 3,603 条 ACK 成功，59 次 HID 报告零错误。第 814 秒 UART 底层记录一次发送超时，见 `slots.txt` 第 44746 行。主机网络适配器丢弃 255 帧，错误 0 次。原版 mobileactivationd 有 17 次退出，最后一次状态为 5。
- **存储与恢复**　421 槽回读的 RAM 种子身份前缀均为 `c2ca813d342c`，持久化种子身份前缀为 `812899f90855`。420 次连续 launchd，145,101 次 RAM 写入、4,187 次同步，写入失败、无效请求和离线请求均为 0。冷启动后 878.9 秒恢复 Ubuntu，GPT、SHNGROOT、引导顺序和持久化 Data 全区摘要核对通过，ESP 仅预引导日志变化。RAM、显示、桌面三项均通过。

本地证据位于 `./out/hardware-captures/m3b-efc4bda1/`。核对 `display.png`、`decoded/m3b-efc4bda1-f07a208/msgbuf.txt` 第 357、2770、3371、4936–4943、12449 行及同目录 `slots.txt` 第 9629–9634、44632–44634、46134–46160 行。串口交互对应 `./build/m3b/trial/m3b-efc4bda1/boot.log` 第 3102–3741 行。用以下命令回放。

```sh
make m3b-verify M3B_TAG=m3b-efc4bda1
make m4-display-verify M3B_TAG=m3b-efc4bda1
make m4-verify M3B_TAG=m3b-efc4bda1
```

独立包 `q8b-macos27-edl-m4-usb-efc4bda1` 使用同版内核、原始空白种子、常驻组件和 `AUTO_BOOT.FLAG`。10 份文件摘要通过，21 项 XML 操作均限定 LUN 0 和 4,096 字节扇区。QEMU 自动启动时交接的 816 字节参数与暂存清单一致。已完成 EDL 和 Fastboot 刷写预演。真机桌面证据来自双系统单次启动。

### 第 36 轮同内核空白卷初装对照（2026-12-27，上海时间）

`m3b-8c5a14e3` 换回原始种子 A，使用第 35 轮的内核、图形组件、认证观察器、APFS UUID、策略和差量基线。启动参数的差异限于测试卷标记、标签和观察时长相关参数。观察 1,440 秒，试验包 55,408,142 字节，CRC32 为 `8e857aa1`。

- **首次建账**　RamBlock 在注册服务前已声明 `Virtual Interface / RAM`。系统运行时间第 486.322809 秒，APFS 添加卷解锁记录范围返回 `ENXIO`，21 微秒后卷密钥包初始化返回相同错误。opendirectoryd 同秒报告密码更改错误 5103。账户观察进程 251 返回 0，确认管理员记录、主目录、认证节点和策略。第 494 秒首次切换收到 PAM 9。
- **切换与许可**　BootLog 第 478–778 秒有 76 槽会话切换等待，其中 75 槽匹配三方调用链。随后 loginwindow 1316 继续等待同一 authd 至第 842 秒。选择 Log In 后，设置助理 1997 在第 874 秒出现。按设备所有者授权确认软件许可和二次弹窗，点击 Get Started。第 1,110 秒，WindowServer 2549 和 loginwindow 2544 接替。
- **普通登录**　手动提交一次密码。系统运行时间第 1,208 秒，authorizationhost 2600 报 PAM 9。第 1,396 秒查询到 45 条相关日志，汇总 5 组。第 1,412 秒发布第 7,157 帧，Adler-32 为 `98876df0`。画面停在登录页，415 槽均无 Finder 和 Dock。RAM、显示通过，桌面验收失败。
- **存储与恢复**　415 槽的种子身份均为 A，414 次连续 launchd，56,589 次 RAM 写入、1,175 次同步，失败、无效和离线计数均为 0。5,908 个 ACK 连续成功，89 次 HID 报告零错误，UART 零超时。主机丢弃 20 帧，错误 0 次。冷启动 1,476.6 秒后恢复 Ubuntu，两轮持久化 Data 的前后全区摘要均为 `c0ae926abdf0a7c0f46d28bf3e89291e82d7d4aa0623acbbce7aeb5c12be6937`。引导顺序一致，ESP 仅预引导日志变化。

第 34、36 轮都在初装设置密码时观察到 APFS 卷解锁记录和 OD 错误。提前声明 RAM 介质属性仍会复现该问题。第 35 轮预置账户使用独立的本地登录配置。两条路径的对照支持继续定位首次写入卷解锁记录的失败点。系统事件按整秒聚合，APFS 和 OD 的错误转换关系仍待确认。

复核 `./out/hardware-captures/m3b-8c5a14e3/decoded/m3b-8c5a14e3-f09397e/msgbuf.txt` 第 357、9604–9605、9837、19734、20073–20078 行，同目录 `slots.txt` 第 20379、31444、33712、42799、51007–51009、52487–52513 行。串口画面序号见 `./build/m3b/trial/m3b-8c5a14e3/boot.log` 第 4947、5074、5447、6184、6355 行。运行 `python3.13 -B -m unittest discover -s scripts/50-verify -p test_m4_setup_trace.py -k test_round_3` 回放两轮正反例。

## 后续适配顺序

| 阶段 | 工作内容 | 真机验收 |
| --- | --- | --- |
| M4 首次建账 | 用同版内核分别验证空白种子和独立测试种子。追踪原版设置助理写入凭据及卷解锁记录的结果。 | 从空白卷新建用户后完成原生登录并复现第 35 轮的桌面交互。 |
| M4 日常启动 | 处理首次设置、用户持久化、冷启动、板载显示输出和实体键鼠。固件 framebuffer、原生外接显示与物理 USB 在各自链路上取证。 | 冷启动复用原有用户和卷，显示器看到相同画面，实体键鼠可操作。独立 EDL/Fastboot 包在专用安装目标上复测。 |
| M5 原生驱动 | 先完成 SC8280XP 的时钟、电源、DMA 和中断交接，再依次接入 MDSS、Adreno 690、联网和音频设备。 | 显示模式与热插拔、GPU 输出和 CPU 基准逐帧核对、网卡真实双向通信、音频回放与休眠恢复分别实测。 |

串口与 UFS 诊断通道保留到原生驱动能独立排障。硬件加速用同一组 Core Animation 场景同软件输出比对。TLA+ 用于设计期复核所有权、错误恢复和发布顺序。
