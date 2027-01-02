# QcomMacos 桌面图形会话与快照构建诊断

硬件为 Radxa Dragon Q8B，SC8280XP，16 KiB 页，8 核。目标系统为 macOS 27.3 26C5035r，XNU 12377.121.6。图形启动沿用 [持久化 Data 的真机布局、APFS 种子和恢复步骤](./persistent-data-boot.md)。

第 35 轮已通过原生密码登录、Finder 目录切换和窗口重开验证；第 75–76 轮（`m3b-5aaca4db` → `m3b-9eaf741c`）进一步通过[独立 RAM Data 跨冷启动快照](#独立-ram-data-跨冷启动快照)在真机完成连续两轮冷启动手动密码登录与 Finder 窗口持久化验收（`make ram-snapshot-verify` `PASS`）。复现时先完成下方主机准备，再按需选择单轮桌面或双轮快照流程。[真机里程碑](./milestones.md)记录了原始种子上的初装结果、独立卷桌面与双轮快照结果。

## Apple 账户登录

在 Q8B 上用本地账户进入桌面，连接网络，打开「系统设置」，在侧栏顶部选择「登录」。已有本地账户可以直接使用这个入口。请在系统窗口中输入 Apple 账户、密码和所需的验证码。登录后以侧栏显示本人姓名为准，冷启动后再次核对。[Apple 登录说明](https://support.apple.com/zh-cn/guide/mac-help/mchla99dc8da/mac)

也可以在 **Q8B 的终端** 直接打开原生账户面板。

```sh
open -b com.apple.systempreferences 'x-apple.systempreferences:com.apple.systempreferences.AppleIDSettings'
```

在访达中按 ⌘⇧G，进入 `/Library/Scripts`，双击 [QcomMacosAppleAccount.command](../board/runtime/desktop/QcomMacosAppleAccount.command) 打开账户面板。登录失败时，在板上运行以下命令，检查当前系统时间、设置扩展、用户会话的账户服务和 Apple 账户网络连通性。更新前也可以从仓库复制这一个文件到板端，执行 `sh QcomMacosAppleAccount.command --check`。

```sh
/Library/Scripts/QcomMacosAppleAccount.command --check
```

- 核对本机 UTC 和 HTTPS 响应的参考时差。若日期异常，在「系统设置 → 通用 → 日期与时间」检查自动校时。单槽与双槽启动都会向内核传递有效的 UEFI 时钟样本，UFS 和 NVMe 使用相同规则。
- 核对用户与系统两个域的 `akd`、账户服务、推送、设备激活、证书信任与校时服务。按需启动的服务在空闲时可能没有 PID。出现「平台占位进程」表示该任务由移植层代接，客户端无法从该进程获得原生服务。APNs 行仅显示生产环境的连接状态。
- 检查还会报告用户库标准目录的可写性和已启用的系统代理选项。curl 与 macOS URLSession 各向 Apple 公布的四个账户域名发送匿名 HTTPS HEAD 请求。根路径返回 3xx 或 4xx 可用于判断网络连通性。登录结果以系统设置为准。[Apple 网络要求](https://support.apple.com/zh-cn/101555)
- [UFS 登录前检查](./milestones.md#apple-账户登录入口与双介质授时)列出了四个域名的响应和系统服务。[原生认证实测](./milestones.md#apple-账户原生认证实测)记录了提交后出现的错误。遇到同样的「验证失败」提示，记录提交时间、错误域和数字错误码即可，避免重复提交或导出原始账户日志。
- 若系统提示无法验证设备，记录错误代码和出现阶段即可。历史上 [Q8B 原生激活服务出现过异常](./milestones.md#第-22-轮的原生服务异常)，本机账户设密和联网成功仍需与 Apple 账户认证分别验收。输入个人信息前请结束串口画面采集。

登录失败后，在同一用户的终端运行以下命令。默认查询最近两分钟，指定 UTC 时刻时查询前后各 60 秒。输出只含 UTC 时间戳、已知服务名、预先列出的错误域和整数错误码。同一行保留同一条系统记录中的错误，时间相邻的两行仍可能属于不同请求。系统日志轮转后，已知事件可能查不到。

```sh
/Library/Scripts/QcomMacosAppleAccount.command --errors
/Library/Scripts/QcomMacosAppleAccount.command --errors 2027-01-02T08:33:57Z
```

如需单独确认账户网页能否打开，运行 `/Library/Scripts/QcomMacosAppleAccount.command --web`，由 Safari 打开 Apple 账户官网。网页会话和系统 iCloud 登录分别验收。

[真机复查](./milestones.md#apple-账户服务与网络复查)发现，查询进程时 `ps -o comm=` 仍可能显示原启动路径。用同一 PID 的 `ps -o ucomm=` 核对内核报告的短名称。当前板上的 `mobileactivationd` 实际由 `unixnu-absentd` 代接，`--check` 会提示「平台占位进程」并返回 1。现阶段没有证据证明重输密码能改变这一平台状态。

## 重现实机试启动

第一次准备主机时执行以下命令。要求 Apple Silicon、Xcode、Homebrew LLVM、Python 3.13、CMake、Ninja、glslangValidator、pkg-config、mtools、ADB 和 Docker。XNU 源、IPSW 输入与持久化 Data 构建一致。板卡须已完成持久化 Data 初始化，现有磁盘的 Data 种子与头部身份必须一致。

```sh
source ./envsetup.sh
make fetch
make QCOM_MACOS_BACKEND=host data-kernel
make QCOM_MACOS_BACKEND=docker firmware
make test-cpu-metal-render
make cpu-metal-runtime
make delta-baseline ADB_SERIAL="$ADB_SERIAL"
```

主机保留已验证 ESP 快照，从中提取 142,950,400 B 的开发内核作为差量基线。QFD3 以 256 KiB 分块，基于邻近的相同字节选择偏移，压缩前反向还原逐字节校验。加载器验证偏移表和每次读取长度，最后核对完整 QFB2 内容的 CRC32。每次试验重新打包获得唯一标签。`TRIAL_SECONDS` 为 BootLog 开始写入后的观察窗口，实际等待还包括原系统正常关机、冷启动、UEFI 和 Ubuntu 恢复时间。供电端口 3 对应本台架的 C2。

```sh
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SECONDS=180
make QCOM_MACOS_BACKEND=docker qemu-delta
make dualboot-check ADB_SERIAL="$ADB_SERIAL"
make dualboot-run ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3
make display-verify
make desktop-verify
```

`dualboot-run` 检查 GPT、Data、原始 ESP、恢复后的启动顺序和 PID 1。单次发布只更新 QcomMacosStart 和一次性 `BOOT_XNU.FLAG`，选择 `BootNext=000A`。手动供电的台架沿用 `dualboot-arm` 和 `dualboot-capture`。只有 GOP 和 en0 的排障包使用 `make QCOM_MACOS_BACKEND=docker gop-trial-pack` 与 `make QCOM_MACOS_BACKEND=docker qemu-oneshot`。

## 单轮回归与离线回放

先在项目根目录用本地采集复查结论。回放读取 `out/hardware-captures/<标签>/trial.json` 与 `logwin.bin`。默认标签来自 `build/data-boot/trial/armed.json`，指定单轮用 `CAPTURE_TAG`，多轮用逗号分隔的 `REPLAY_TAGS`。每个标签只处理一次。缺失或损坏的采集会标为失败，命令处理完其余标签后返回 2。

```sh
make capture-replay
make capture-replay REPLAY_TAGS=m3b-efc4bda1,m3b-ada15515,m3b-eb49e8af,m3b-a8e438df
make capture-replay CAPTURE_TAG=m3b-af7312bc REPLAY_FORMAT=json
```

时间线使用板端系统启动秒。设置稳定时间取同一设置助理 PID 连续出现三槽的第三槽。事件时间缺失用 `null`，APFS 错误次数和账户退出码独立保留。四个桌面进程同槽出现是定位线索，持续桌面和跨冷启动的验收分别使用 `desktop-verify` 与 `signin-pair-verify`。

完成上文主机准备及持久化 Data 备份后，在 16 GiB 双系统台架上设置 `ADB_SERIAL` 和 `RADXA_Q8B_UART`。只做打包和预演时执行 `bench-preflight`。要跑真机，直接执行 `bench-trial`，它包含本次新标签的预检。以下两条命令各自独立。

```sh
make QCOM_MACOS_BACKEND=docker bench-preflight TRIAL_GOAL=setup ADB_SERIAL="$ADB_SERIAL"
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=setup SETUP_GUIDE=form \
    ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3
```

| TRIAL_GOAL | 默认观察秒数 | Data 来源和单轮判据 |
| --- | ---: | --- |
| `display` | 150 | 默认目标。原始种子的 RAM 副本，检查本轮 LIVE、GOP 帧与恢复 |
| `setup` | 300，使用 `form` 时为 360 | 空白 RAM，核验设置助理连续三槽，启用激活服务观测 |
| `account` | 720 | 空白 RAM，检查新增管理员的目录记录、卷记录和认证错误。设密成功需实际登录确认 |
| `desktop` | 300 | 必须指定独立的已配置 `RAM_DATA_SEED`，核对预置管理员和持续桌面 |
| `signin` | 300 | 直接使用已初始化的 UFS 卷，核对已有管理员和持续桌面，用户活动会写入该卷 |
| `full` | 1440 | 空白 RAM，从首次设置、建账到持续桌面 |

`TRIAL_SECONDS` 可覆盖观察窗口，最短 100 秒，`setup` 最长 840 秒，其余最长 1,440 秒。`display`、`account` 和 `full` 可指定项目内的独立初装种子 `RAM_DATA_SEED`。UFS 初装与双轮证据配对按下一节执行。

已在台架完成第 54 轮快速故障复现。需要有人在建账页接手，尽早完成表单。使用原始种子的 RAM 副本，免去另行制卷。

```sh
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=account SETUP_GUIDE=form TRIAL_SECONDS=480 \
    ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3
make capture-replay REPLAY_FORMAT=json
```

本机的登录日志采集器在观察窗口结束约 50 秒前开始查询。第 52、53 轮因页面等待和手动接管，提交后只取得部分诊断记录。第 54 轮自动到达建账页后立即手动提交，在 480 秒内同时取得 APFS 6、OD 5103 和 PAM 9，命令以失败结束。手动准备耗时不定时保留 720 秒默认值。回放成功表示原始数据可解析，`host.passed` 才是该轮调度的验收结果。

`SETUP_GUIDE` 默认 `off`。当前只在 26C5035r、1920×1080、空白 RAM 的 `setup`、`account`、`full` 场景启用。选择 `chooser` 时确认欢迎页和英语，设置助理启动后交还手动控制。选择 `form` 时再选择美国地区、设置为新设备，经过书写与口述语言、辅助功能和数据与隐私，遇到账户表单即停止。只有识别到目标阶段才算引导成功。

引导按本轮进程和已校验的 320×180 串口画面匹配静态区域。每个请求核对序号与 ACK，预览有效期 6 秒，帧号须达到请求时 LIVE 记录的下界。自动预览仅保存在内存中。地区列表同时确认可见行、选中行和焦点框，检索后丢失焦点时仅在已知页面恢复一次。迁移页直接确认选项圆点的填色。遇到不匹配的画面暂停输入，超出重试次数、进程更换或收到手动控制命令时退出引导。终端在串口会话内关闭输入回显，退出时恢复。手动输入前确认焦点，输入期间暂停截图。

调度程序独占同一把台架试验锁。四个 QEMU 用例各用独立的磁盘、NVRAM 和日志，`TRIAL_JOBS` 取 1–4，默认 4。板端预演与 QEMU 并发，真机模式在板端预演通过后开始读取整个 Data 区，按顺序计算 SHA-256。发布前再次核对载荷、Ubuntu 启动标识、ESP、Data 头与位图。

自动供电仅用于已绑定的 Q8B 与 C2 端口 3。发布前先从 Ubuntu 向 `ttyMSM0` 发送本轮标签，主机确认串口对应。一次性 systemd 任务在常规服务仍可用时有序停止 `usbmoded.service`，报告结果，再请求正常关机。此任务只用于本次启动。独立 `dualboot-run` 仍适用于原有手动串口流程。

主机同时等待 USB 离线和服务结果之后的内核 `reboot: Power down`。如果串口报告 UEFI 自启，直接跟踪新启动。否则在 5 秒稳定期前后复查 ADB 列表和 USB 位置，确认仍离线才执行供电循环。关机证据缺失或离线检查异常时保留供电。若板卡自行返回 Ubuntu，先用 `make dualboot-capture ADB_SERIAL="$ADB_SERIAL"` 按原标签补回收，再执行相应图形验收。

Ubuntu 返回后先取原始日志窗口做初判，再并行回读 ESP 和 Data，最后核对启动顺序、卷身份、显示和目标。时间记录位于 `out/hardware-captures/<标签>/timing.json`，`elapsed_s` 表示从宿主启动本轮命令算起的单调时钟秒数。用 `usb_gone - poweroff` 查看关机等待，用 `saved - adb` 查看回收，用 `finished` 查看总时间。

回放附带的 `host` 字段列出宿主耗时与原调度结果。串口 LIVE 的 `createerr` 表示创建卷解锁记录时的错误，`geterr` 表示读取卷密钥包时的错误。`acctdone` 只表示账户观察器退出。回放分别统计两类内核错误，并列出 OD 写入失败、改密成功、PAM 账户检查、会话认证标志等可见事件的首次时间。多卷实验结合[调用进程和原始容器](#apfs-错误的调用进程和原始容器)、OD 和实际登录结果判断。旧采集没有宿主计时也能回放。进入串口后若在采集前退出，诊断计时保存在 `build/data-boot/trial/<标签>/timing.json`。

### APFS 错误的调用进程和原始容器

用下列命令复查双卷读取和单卷初装。JSON 中的 `apfs_get_err6_s` 和 `apfs_create_err6_s` 取自原始消息的独立时间戳。错误或账户退出记录接在别的日志后面时，保留次数或退出码，时间记为 `null`。同轮 `apfs_events[].at_s` 单独记录内核写完这条消息时的系统秒。

```sh
make capture-replay REPLAY_TAGS=m3b-b36ff708,m3b-4b9a300f,m3b-fea5fe64,m3b-697dc50e,m3b-7e2905bf,m3b-33bb9d7f,m3b-2a96d49e REPLAY_FORMAT=json
```

- 第 60 轮起，登录诊断仅匹配 26C5035r 的两条固定错误模板。回放按事件编号关联 `apfs-event` 与 `apfs-scope`。第 60 轮记录完成消息的线程和调用，第 61 轮起要求同一线程在一次调用内输出完整错误。原始消息中出现的相邻进程名、PID 和前一条消息的时间戳都可能属于其他调用。
- 第 61 轮起，`apfs_containers` 记录建立跨容器关联前 SystemOS 与 Data 的原始父节点编号。回放将同次启动的 IOKit 直接提供者编号与它们比较。编号只在本次启动有效。容器调用可识别 Data 或 SystemOS 所在容器，容器内有多个卷时仍需独立证据确定目标卷。`bsd` 仅保留标准磁盘名，未知值记为 `null`。来源最多保留 64 条，最后 8 个位置预留给创建错误，超出部分见 `apfs_dropped`。原始错误总数独立统计。
- 第 63 轮起，`storage_services` 在 BootLog 开始约 4 秒后、随后每隔 60 秒及新增错误后的采样轮查询服务。字段 `container`、`volume`、`bsd` 分别对应 AppleAPFSContainer、AppleAPFSVolume、AppleAPFSVolumeBSDClient，`acm`、`aks`、`fde`、`sep` 对应 AppleCredentialManager、AppleKeyStore、AppleFDEKeyStore、AppleSEPManager。1 表示当时有匹配，0 表示没有取到匹配，−1 表示无法创建匹配字典。采样仅反映服务注册状态。用 JSON 查看每次采样，普通输出只列状态或事件数有变化的行。
- 第 65 轮起，`returned_s` 和 `call_succeeded` 记录包含该错误的存储调用返回时刻和成功位。外层接口可在内部错误后正常返回，实际认证结果另查 OD 和 PAM。`nearby_sample` 表示在错误后 5 秒内有涵盖该事件的注册状态采样。旧内核缺失的字段按未知处理。

## UFS 首次建账与下一次冷启动

在已初始化的 16 GiB 双系统开发板上使用 `TRIAL_SESSION=signin`。它固定使用 `data-resume`、原始 10 GiB 种子和板上已提交的 SHNGDATA 页。建账、模板还原、系统服务和用户文件都会写到持久化 Data。初装起点要求没有普通用户。查看此前采集和完整备份，已有账户时从续启阶段开始。

完成上方主机准备后，用当前源码编译内核、固件和运行组件。在同一个终端设置板卡序列号和调试串口，执行以下命令。首次试验前的 `dualboot-backup` 会将现卷保存为 `backups/dualboot-trial/resume-<全区摘要>.img.gz`，校验解压长度、SHA-256 和已有同名副本。请将备份作为本机私有数据保管。

```sh
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=signin TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_TRACE=auth TRIAL_SECONDS=1440
make QCOM_MACOS_BACKEND=docker qemu-delta
make dualboot-backup ADB_SERIAL="$ADB_SERIAL"
make dualboot-check ADB_SERIAL="$ADB_SERIAL"
make trial-console UART_NET=1 RADXA_Q8B_UART="$RADXA_Q8B_UART"
```

在第二个终端用 `make dualboot-run ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3` 发起一次冷启动。只在已核实 C2 供电的本台架使用端口 3。通过设置助理创建本地账户，按设备所有者的选择完成初装。确认登录框焦点后手动提交密码，录入时关闭回显并暂停预览。记录 Finder、Dock 和实际窗口交互。恢复 Ubuntu 后退出串口控制台，从本轮清单读取标签。下次启动前执行回读。

```sh
make boot-log-verify CAPTURE_TAG="$SIGNIN_FIRST"
make display-verify CAPTURE_TAG="$SIGNIN_FIRST"
make desktop-verify CAPTURE_TAG="$SIGNIN_FIRST"
make data-volume-state ADB_SERIAL="$ADB_SERIAL" CAPTURE_TAG="$SIGNIN_FIRST"
```

第二次仍用 `signin` 打包，按上述顺序预演、启动和回读，使用新标签 `SIGNIN_SECOND`。在原生登录页直接输入同一账户的密码并操作 Finder。两份采集齐全后执行以下命令。最后两项代表操作人员对相应轮次的实际观察，只有完成相应操作时才填写。

```sh
make signin-pair-verify SIGNIN_FIRST="$SIGNIN_FIRST" SIGNIN_SECOND="$SIGNIN_SECOND" \
    OBSERVED_SETUP="$SIGNIN_FIRST" OBSERVED_LOGIN="$SIGNIN_SECOND"
```

- 每次启用 `q8b-login-trace=2 data-persist=2 data-fua=1`，计时 100–1440 秒。程序拒绝初始化、重置及独立 RAM 种子。EFI 板钟、UART、用户模板、账户检查、数字日志和延长采样均按本轮清单选择。联网需要控制台显式启动 `UART_NET=1`。
- 首轮账户观察器先查到空记录、再核对唯一管理员，正常退出码为 0。续启时第一次查询就应通过主目录属主、管理员组、认证节点 GUID 和策略核验，退出码为 18。两轮均需桌面验收通过，且第二轮有直接登录证据。目录记录存在只证明账户建立进度。
- 设备回读比较种子、卷 UUID、代次、启动顺序、Ubuntu 引导标识和两轮全区摘要。首轮结束与次轮开始的摘要必须完全一致。只读卷核验将 `volume-state.json` 放在该轮采集目录，记录主目录 UID、GID、权限、APFS 文件标识、初装标记、模板和服务文件状态。它需要当前板端与对应采集一致。双轮验收还校验主目录文件标识和已提交页位图，防止把重建的主目录当作原目录复用。

## 双 USB-C 的连接与显示

`radxa-q8b-macos` 在板型配置中分别声明 `QCOM_MACOS_TYPEC=1` 和 `QCOM_MACOS_DISPLAY_AUDIO=1`。安装到 UFS 或 NVMe 都会构建同一套 USB-C 驱动、ADSP 固件和 CoreAudio 插件。供电口位置与 GPIO 对照见[硬件清单](./hardware-inventory.md#双-usb-c-数据口)。

- **USB 外设**　J15 对应 C0，J8 对应 C1。两个口通过 CC_DIR 或方向通知选择正反插通道，按 UCSI 报告的数据角色接管 USB 设备。带电扩展坞的供电方向和主机角色独立判断。USB-A 的 `q8b-usb` 开关只控制固定主机，两个 USB-C 由板级能力启用。主板使用单独的 20 V 供电口。
- **视频**　两个口各自读取 DPCD 和 EDID，训练单流 DP 链路。当前输出镜像已有的 1920 × 1080、60 Hz、RGB 8 位桌面。DP 分配两条高速通道时保留 USB 3，分配四条时 USB 数据走 USB 2。HPD 暂时下降只撤销该路视频和音频。独立扩展桌面、MST 和 4K 输出还有待实现。
- **音频**　HDMI 与两路 USB-C 共用一个 48 kHz、双声道、16 位 CoreAudio 设备。输出源 `Automatic` 按 USB-C 0、USB-C 1、HDMI 的顺序选一个可用输出。也可通过 CoreAudio 的输出源属性选定具体端口。拔掉所选显示器后恢复自动选择。USB-C 显示器的 EDID 需要声明支持相应 LPCM 格式。USB 音箱和耳麦使用各自的类驱动。
- **连接电脑**　系统的 USB 设备角色由 AppleUSBXDCI 接管。构建时可用 `QCOM_MACOS_USB_DEVICE_ID=VVVV:PPPP` 传入项目获配的 16 位十六进制 VID 和 PID。未提供这组编号时，系统只提供主机、显示和音频路径。编号写入设备树，USB 配置由系统提供。J15 的 EDL 和 UEFI Fastboot 由固件单独提供。

使用 SSH 登录后可直接查看两个口的状态，免接调试串口。

```sh
ioreg -p IOService -r -n IOResources -d 1 -l | grep 'RadxaQ8B-USB-C'
ioreg -p IOUSB -w 0
system_profiler SPAudioDataType
```

`glink=1 known=1` 表示已取得本口策略状态。`cc=1/2` 是正反插，`role=0/1/2` 分别代表空闲、主机和设备模式。`source` 是供电方向，`power=3` 表示 PD 模式，`rdo` 为协商请求对象。确认对端 PDO 后才能计算请求功率。支持 UCSI 2.1 的端口固件在测量就绪时会额外报告 `vbus_mv`（毫伏）、`avg_ma` 和 `peak_ma`（平均和峰值电流，毫安）。缺少这三项表示当前没有有效采样。

根端口的 `hs=3` 代表 High Speed，`ss=4/5` 代表 SuperSpeed / SuperSpeedPlus 速率编号。Hub 下游插拔可以只改变设备树。此时查看 `dev`（USB 设备）、`hubs`（集线器）、`ifs`（接口）、`ms`（存储接口）、`media`（非空 IOMedia 节点）五个计数。一个物理盘可以发布多个介质节点。

`lanes` 表示分配给 DP 的通道数，`hpd=1` 表示显示器在线，`video=1` 表示训练和画面启动成功。系统熄屏时各路切到 GOP 黑帧，唤醒后继续从 GPU 提交的画面取帧。装机版的 `[q8b-audio]` 以 `port=0/1/2` 标识当前显示音频统计对应的 J15、J8 或 HDMI。`played` 按同一顺序分别累计收到 DSP 成功回执的非静音包，每包为 480 帧。实测速率、屏幕图像和扬声器出声需分别核对。

实物验收时先记录 USB-A 键鼠与蓝牙，两个口分别正反插同一个 USB 3 存储设备，核对读写与安全弹出。再接支持 DP Alt Mode 的显示器和带 USB 3 的扩展坞，同时读盘、播放音视频。拔插任一端后检查另一端和 USB-A 的连续性。用功率表确认实际电压电流。连接电脑时从对端检查设备描述符和可用配置。

## USB-A 主机和实体键鼠

完成主机准备，连接调试串口和 USB-A 键鼠。双系统台架以 `USB_HOST=1` 在一次性 RAM 试验中启用原生 xHCI。默认值为 0。可选目标为 `display` 和 `desktop`，使用串口，关闭 `RAM_SNAPSHOT`。后者先按[独立 RAM 卷复现桌面](#独立-ram-卷复现桌面)创建本地试验种子。每条命令独立执行。

```sh
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=display USB_HOST=1 TRIAL_JOBS=2 TRIAL_SECONDS=180 \
    ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3 RADXA_Q8B_UART="$RADXA_Q8B_UART"
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=desktop USB_HOST=1 TRIAL_JOBS=2 TRIAL_SECONDS=390 \
    RAM_DATA_SEED="$trial_seed" ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3 RADXA_Q8B_UART="$RADXA_Q8B_UART"
```

USB-A 接在 `0x0a400000` 的固定 Host。主控沿用固件开启的电源与 PHY，通过 INTID 165 处理主中断，在工作循环分派另外两个事件环的待处理中断。SID `0x800` 使用独立上下文，页表覆盖 XNU 接管的 RAM。USB-C 的两个 SID 分别按连接状态接管。对应地址见[硬件清单](./hardware-inventory.md)。

1. 串口出现 `USB point=1..15` 记录控制器复位、元类注册、DMA、设备发布和电源请求。等 `LIVE` 的 `usb=10 uerr=0`，核对 `udev`、`ukbd`、`umouse`、`uopen`。台架的 `1915:1025` 复合接收器应有 `urx=1`、两类键鼠各 1 个、打开接口 2 个。
2. 在界面可见时用实体鼠标移动、点击，按方向键切换选项，或登录后在 Finder 按 ⌘N。通过控制台 `small` 或 `frame` 对比操作前后画面。登录密码输入期间暂停预览。实体输入窗口内只发预览命令。核对 `uke`、`upe` 增量和 `[q8b-hid]` 的串口报告计数。事件取自该主控下的 HID 服务客户端队列，随客户端退出而重置，记录入队计数扣除丢弃数后的值。日志仅保留统计信息。
3. 回收后以 `make display-verify CAPTURE_TAG="$tag"` 或 `make desktop-verify CAPTURE_TAG="$tag"` 回放。启用 USB 的试验同时核对主控运行、中断、DMA 及最后连续三次键鼠绑定。读原始窗口以本轮标签、已提交的槽数和消息长度为准。
4. 用 `make usb-input-verify CAPTURE_TAG="$tag"` 单独验收实体键鼠直接登录。它要求预置管理员核验通过、同一会话从授权页进入完整桌面、桌面出现前键盘有增量、同轮指针有增量、串口键鼠报告和队列丢弃均为零。第 80 轮 `m3b-f44846f6` 满足条件。第 81 轮 `m3b-25f033a1` 使用串口登录，适合作为反例。自动回收结果见同轮 `timing.json`。

限时试验结束时，先请求 IOKit 移除主控，屏蔽 SPI、等待 xHCI Halted。独立 DMA 上下文与页表保留到 PSCI 复位。关机时串口可能正在传输网络帧，判定以本轮内核消息、板端恢复和数据回读为准。

## 独立 RAM 卷复现桌面

适用于已完成持久化 Data 初始化的 16 GiB 开发板。先核对开发板的供电端口和串口，设置 `ADB_SERIAL`、`RADXA_Q8B_UART`。在已完成许可确认的测试环境中，保留原始 Data 种子 A，为本次登录生成独立种子 B。下面的路径相对项目根，输出文件须为新文件。

```sh
trial_seed=build/cpu-metal/first-signin.dbr
make lab-data-seed RAM_DATA_SEED="$trial_seed"
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=setup TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_TRACE=auth TRIAL_SECONDS=840 RAM_DATA_SEED="$trial_seed"
make QCOM_MACOS_BACKEND=docker qemu-delta
make dualboot-check ADB_SERIAL="$ADB_SERIAL"
make trial-console UART_NET=1 RADXA_Q8B_UART="$RADXA_Q8B_UART"
```

`lab-data-seed` 在 macOS 宿主使用 sudo 保留系统模板的属主。默认由 UniXNU 制卷工具通过终端询问临时管理员名称和密码，设置了 `QCOM_MACOS_LAB_USER` 时沿用标准输入模式。交互制卷采用 `--skip-setup` 和 `--interactive-user`，设置初装完成标记，仍需在原生登录框手动提交密码。第 35 轮实机采用这条路径。保管好本地测试卷和一次性包，两者权限为 `0600`。

第 35 轮验证的是 UniXNU 预置本地账户的登录与图形会话。该制卷工具为软件密钥库配置的账户不具备 Secure Token。第 36 轮同内核空白卷通过原生设置助理建账，写入卷解锁记录时仍返回 `ENXIO`。验证卷所有权、FileVault 和跨冷启动登录需要单独的证据。

在第二个终端启动。以下供电参数对应本台架 C2。

```sh
make dualboot-run ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3
```

1. 在控制台用 `small` 查看实时画面，必要时用 `frame` 核对焦点。出现本地账户和输入框后，通过串口键盘逐键提交登录，录入期间关闭终端回显并暂停预览。
2. 等 Finder、Dock 和菜单栏完成绘制。键盘设置助理出现时可选 Quit。点击 Dock 的 Finder，打开“应用程序”，后退、关闭并重开窗口。将可辨认的窗口保留到定时抓帧。第 35 轮在第 174 秒看到四个进程，首次绘制应用图标还需等待。
3. 板卡自动恢复 Ubuntu 后在控制台输入 `quit`。用 `make boot-log-verify`、`make display-verify`、`make desktop-verify` 核对同一标签，查看 `out/hardware-captures/<标签>/display.png`。复测历史采集时添加 `CAPTURE_TAG=m3b-efc4bda1`。核对无后续复用需求后回收本地测试种子和一次性包。

### 独立 RAM Data 跨冷启动快照

在保持既有 10 GiB `SHNGDATA` 全区只读不变的前提下，可在 `/dev/sda3` 内 3 段已核验全零区（绝对 4 KiB LBA `[27957504,28123392)`、`[28133632,28362240)`、`[30999040,31031552)`，合计 427,008 块 / 1,668 MiB）保存和恢复独立 RAM Data 的已提交页。

- **提交与恢复机制**：`RAM_SNAPSHOT=save`（内核参数 `q8s=1`）要求预检阶段快照区全零，挂载 Data 时由 `apfs_boot_util` 写入 `.q8b-snapshot-v1` 标记，有序关机阶段由 `QcomMacosSnapshot` 按独立暂存与压缩缓冲区逐组执行 LZ4 压缩写入 3 个物理区间，写完后执行全量回读并重算 SHA-256，校验与表头完全一致后才以 FUA 写入块 0 提交头 `Q8BSNAP1`。`RAM_SNAPSHOT=restore`（`q8s=2`）在预检阶段核对前序 `save` 采集、逻辑种子与 `SHNGDATA` 摘要一致，冷启动时在内核直接按 3 区间回放全部页并由 `apfs_boot_util` 回读校验跨启动标记。
- **渲染守护有序关机**：`board/runtime/qcom_macos_renderd.c` 中 worker 忽略 `SIGTERM` 并在 Metal 客户端通道 EOF 时正常退出 `0`，主监督进程收到 `SIGTERM` 后停止新派发并等待活跃 worker 排空退出，避免 `WindowServer` 在关机收尾阶段失去渲染后端而触发 `SIGSEGV`。
- **双轮复现与验收**：先按上文用 `make lab-data-seed` 生成预置管理员的独立测试卷（权限 `0600`），在同一 Ubuntu 启动周期内连续执行保存轮与恢复轮，两轮均在原生登录页通过串口键盘手动键入密码并操作 Finder，最后执行官方双轮验收（收工后按需清零快照区并删除一次性测试种子）：

```sh
trial_seed=build/cpu-metal/snapshot-lab.dbr
make lab-data-seed RAM_DATA_SEED="$trial_seed"
TRIAL_GOAL=desktop RAM_SNAPSHOT=save TRIAL_JOBS=2 RAM_DATA_SEED="$trial_seed" TRIAL_SECONDS=400 \
    ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3 RADXA_Q8B_UART="$RADXA_Q8B_UART" make bench-trial
TRIAL_GOAL=desktop RAM_SNAPSHOT=restore TRIAL_JOBS=2 RAM_DATA_SEED="$trial_seed" TRIAL_SECONDS=400 \
    ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3 RADXA_Q8B_UART="$RADXA_Q8B_UART" make bench-trial
make ram-snapshot-verify SIGNIN_FIRST="$SIGNIN_FIRST" SIGNIN_SECOND="$SIGNIN_SECOND" \
    OBSERVED_FIRST="$SIGNIN_FIRST" OBSERVED_SECOND="$SIGNIN_SECOND"
```

使用本地采集复核第 75–76 轮真机证据时，将 `SIGNIN_FIRST` 与 `SIGNIN_SECOND` 分别设为 `m3b-5aaca4db` 与 `m3b-9eaf741c`。设计期状态机见 [RamDataSnapshot.tla](../specs/tla/RamDataSnapshot.tla)。

### 两份 Data 的核对方法

- 两份种子均为 10 GiB，使用内核绑定的同一 APFS Data UUID。逻辑内容身份和文件 SHA-256 必须分别不同。主机将 A 保留在暂存区，以 A 校验 SHNGDATA 和非空位图。只将 B 装入 `data-resume` 一次性 QFD3 的 RAM 载荷，使用 `data-persist=0 q8b-ram=1 vm_compressor=2`。每轮前后比较 UFS Data 全区摘要。
- `TRIAL_TRACE=login` 和 `auth` 的 B 卷试验加入唯一的 `lab=1`。账户观察器在首次查询时核对管理员组、主目录属主、本地与认证节点 GUID 和策略。仅退出码 17 支持“预置管理员核验通过”的结论。常规初装路径使用下文的“先空后有”判据。
- RamBlock 在注册服务前为 RAM 盘声明 `Virtual Interface` 和 `RAM`。内核保留首次写入前的逻辑种子身份。主机按清单逐槽核对 `[q8b-seed]`、`[q8b-ram-io]` 与本轮标签，包含 PID 1 启动前已有 RAM 数据的槽。旧内核无报告时沿用旧采集判据。
- `oneshot-pack`、`gop-trial-pack`、`trial-pack` 与设备发布共用宿主锁。打包开始时清除上轮待发布文件，成功后先发布载荷，最后替换 `trial.json`。恢复和取证读取独立的 `armed.json`。QEMU 在进程结束时清理一次性载荷及包含它的 FAT 和 GPT 副本。

### 原生 APFS Data 角色对照

在 Apple Silicon 宿主机用 `diskutil` 调整原始初装种子的独立副本。工具只接受 `dl/q8b-data-seed/data.dbr` 中的单卷、无角色输入。它以免挂载方式附加临时镜像，将镜像路径、物理存储、容器和卷 UUID 逐层核对后设置 Data 角色，再逐层回读。输出需用新文件名。

```sh
trial_seed=build/cpu-metal/role-data.dbr
make apfs-role-seed RAM_DATA_SEED="$trial_seed"
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=setup TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_TRACE=auth \
    RAM_DATA_SEED="$trial_seed" RAM_FIRST_INSTALL=1 TRIAL_SECONDS=1440
```

按上文执行 QEMU、板端预检、串口联网与 `dualboot-run`。独立初装卷要求同一 UUID、两份不同的种子身份和试验前后相同的 UFS 全区摘要。设置 `RAM_FIRST_INSTALL=1` 时，账户观察器必须先观察到空记录。仅适用于 `setup` 的 `login` 或 `auth` 配置。

### APFS 卷组元数据对照

在独立 RAM 初装镜像中用 `diskutil apfs addVolume` 的 `-role S -groupWith` 选项为 Data 配对空的 `QcomMacosSystem` 卷。该卷仅作为卷组成员，实际系统继续从板上的只读镜像引导。要与原始单卷比较，复用相同内核、加载器和窗口，另跑一次省略 `RAM_DATA_SEED` 和 `TRIAL_EXPECT_LAYOUT` 的命令。

```sh
trial_seed=build/cpu-metal/group-trial.dbr
make apfs-group-seed RAM_DATA_SEED="$trial_seed"
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=account SETUP_GUIDE=form TRIAL_SECONDS=505 \
    RAM_DATA_SEED="$trial_seed" TRIAL_EXPECT_LAYOUT=group \
    ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3
```

制卷时核对临时磁盘归属、两个设备的角色和卷 UUID、原始容器编号及唯一卷组。打包后只读回挂、复查成员，运行 `fsck_apfs -n`。生成和试启动均沿当前检查点读取两个有效卷超级块，核对 Data 的原始 UUID、组 UUID、角色、事务编号和卷组特性位。Data 超级块只允许上述元数据和相应校验值变化。镜像仅用于 `data-persist=0` 的一次性初装。

指定独立初装镜像后，新清单中的 `ram_layout` 按有效卷映射标为 `single`、`role`、`sibling` 或 `group`。在 `bench-trial` 或 `bench-preflight` 上用 `TRIAL_EXPECT_LAYOUT` 核对类型，用 `TRIAL_EXPECT_SEED_SHA256` 核对制卷报告中的 `ram_seed_sha256`。两项均可单独使用，发现差异时在设备预检前退出。每次重新配对会产生新的 System 卷 UUID，比较同一镜像时复用原文件及其摘要。

### APFS 容器初始化对照

使用未设角色的空白 Data，单独考察容器初始化。以下命令在 macOS 宿主的临时副本上用 `diskutil` 创建一个空的加密辅助卷，核对卷身份后移除它，保留系统设置的 `NX_CRYPTO_SW`。本次随机口令仅经标准输入传递。临时副本与原始种子共享 Data 卷 UUID 和卷超级块，容器事务号、已分配块及历史检查点会变化。

```sh
trial_seed=build/cpu-metal/container-trial.dbr
make apfs-container-seed RAM_DATA_SEED="$trial_seed"
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=setup TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_TRACE=auth \
    RAM_DATA_SEED="$trial_seed" RAM_FIRST_INSTALL=1 TRIAL_SECONDS=1200
```

制卷后将实际 DBR 解包到另一份稀疏镜像，附加为只读设备，使用 `diskutil` 核对唯一 Data，再执行 `fsck_apfs -n`。历史检查点可能留有已移除卷的超级块。独立 RAM 初装打包遇到多个历史 UUID 时，[布局校验器](../scripts/lib/apfs_seed_layout.py)要求干净的 10 GiB 容器、4 KiB 块、连续检查点区以及只有一条有效记录的单叶对象映射。它沿现行映射核对原始 Data 超级块。通过后按上文预演并试启动。

### 保留锁定辅助卷的初装对照

第 42 轮移除辅助卷后，`NX_CRYPTO_SW` 仍为 1，`nx_keylocker` 的块数回到 0。要单独比较保留分配的情形，在独立镜像中用 `diskutil` 新建一个空的加密辅助卷，保持锁定。每次生成独立随机口令，仅经标准输入送入磁盘工具。按上文配置台架，使用新的输出文件名。

```sh
trial_seed=build/cpu-metal/sibling-trial.dbr
make apfs-sibling-seed RAM_DATA_SEED="$trial_seed"
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=account SETUP_GUIDE=form TRIAL_SECONDS=720 \
    RAM_DATA_SEED="$trial_seed" ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3
```

制卷和首次安装打包均检查当前映射。两个卷须有独立 UUID，首卷的有效超级块与原始 Data 逐字节相同，第二卷为指定名称格式的无角色辅助卷。制卷还核对只读回挂前后的辅助卷身份和锁定状态，用 `fsck_apfs -n` 完整检查 Data，以 `fsck_apfs -n -M` 验证容器元数据。后者按预期跳过锁定辅助卷的加密文件树。此镜像限 RAM 初装对照，正式持久卷仍使用单卷种子。

若只复核启动早期的读取错误，用同一份试验卷运行短测。显示验收检查 GOP 及恢复，读取错误见串口和回放。对照时把种子换为上一节的 `container-trial.dbr`。

```sh
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=display TRIAL_SECONDS=120 \
    RAM_DATA_SEED="$trial_seed" ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3
make capture-replay REPLAY_FORMAT=json
```

## 调试串口

在已接好 Q8B 调试 UART 的主机上按以下顺序执行。内存试验从现有初装种子启动。内核只为实际写入的页分配内存，压缩器模式 2 将压缩页留在内存中。主机在启动前和恢复后分别读取整个 10 GiB SHNGDATA 页区、位图和表头，并核对 SHA-256。试验结束后从日志与截图取证。

```sh
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=setup TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_SECONDS=840
make QCOM_MACOS_BACKEND=docker qemu-delta
make dualboot-check ADB_SERIAL="$ADB_SERIAL"
make trial-console
```

在第二个终端执行 `make dualboot-run ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3`。控制台自动选择唯一的 `cu.usbserial-*`，多个设备时用 `RADXA_Q8B_UART` 指定端口。等本次标签的 `LIVE` 行出现，且 `frame` 大于零时请求画面。按 `quit` 释放串口。

上述命令适用于 16 GiB 开发板的大内存串口试验，观察上限为 840 秒。默认 `TRIAL_MEMORY_MIB=6144`，内存盘驻留上限 2 GiB，观察上限为 600 秒。选择 `TRIAL_MEMORY_MIB=12256` 时要求 `TRIAL_SESSION=setup`。此时从实测的 `0x101000000` 开始，窗口结束于 `0x3ff000000`，保留顶端 16 MiB 空间。DarwinBoot 按最终 EFI 内存图填充排除表。内核根据实际窗口分配内存盘预算，窗口达到 11 GiB 才允许 3 GiB 驻留。大窗口试验将压缩池限定为 294,912 个 16 KiB 页，输入页数按 3 倍系数计算，冻结进程的交换文件地址空间预算为一个文件。主机核对板卡容量、QEMU 交权窗口和真机 XNU 可用内存。

内存盘按 4 KiB 页覆盖原始种子。清零的页只存标记，其余页由 XNU LZ4 压缩，压缩收益不足 256 字节时保留原文。按 256 字节分档复用空间。驻留读数包括原始种子非零页和已分配的数据块，页索引及工作区另计。空间不足时保留写入失败页的旧内容，已写部分按实际字节数返回。

串口 `LIVE` 中 `free`、`wire`、`ram` 依次表示空闲内存、内核锁定内存、Data 驻留量，单位均为 MiB。`fail` 是内存盘累计失败次数。`wsstatus`、`loginstatus` 和 `setupstatus` 分别记录最近一次对应进程的原始退出状态，结合 PID 变化判断退出时刻。

排查设置助理停滞时，给串口内存试验的打包命令添加 `TRIAL_TRACE=1`，在本轮 BootLog 的 `[stacks]` 查看设置助理、WindowServer、loginwindow、语言选择器的线程等待状态和消息接收端。`[Q8B] Metal pair` 记录图形客户端和渲染进程的 PID 配对。

软件 Metal 试验包和独立包通过 `aks-keybag=1` 启用 UniXNU 的软件密钥包。Data 挂载和设备核验通过后，AppleKeyStoreState 读取双槽文件。首次安装时文件尚未创建，驱动从空槽开始，后续由系统设置流程登记所有者。持久化包沿用 `data-fua=1`，内存试验的写入仅驻留本轮 RAM 盘。

使用 `TRIAL_TRACE=1` 时，先从 `[Q8B] AKS Data` 确认初装读取结果 `read=2`（文件尚不存在）或 `read=0`（已读取文件），以及 `load=0x0`。再按设置助理 PID 筛选 `[Q8B] AKS query`。空种子上 selector 84 的所有者查询（操作 17）应返回 `0xe00002f0`，状态查询（操作 26）应返回成功。两者都返回 `0xe00002c7` 时，检查内核与本次实际引导参数是否启用了软件密钥包。

在 26C5035r 上，`display-verify` 和 `desktop-verify` 按每份快照的镜像基址与共享缓存偏移识别 `showSecurityRepairAlert` 调用栈。只看到指针时，先看 `NO_OWNERS_ALERT` 计数和对应进程，再判断显示驱动是否存在故障。该对话框提供恢复和关机选项，应停下核对会话状态，避免盲发回车。

如果设置助理停在辅助功能页，先看验收输出中网络设置等待 `mdmclient` 的样本数。诊断同时核对主线程同步 XPC、网络设置的设备注册查询调用栈和本次采样的对端 PID。要同时观察服务端，在上面的串口流程中使用以下打包命令。

```sh
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=setup TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_TRACE=network TRIAL_SECONDS=1440
```

该配置使用内核内置的两页栈参数，实测命令行占 989 字节。支持扩展采样的内核把此配置的上限延长到 1,440 秒。超过 840 秒的试验在前 180 秒和最后 35 秒每 2 秒写一次快照，中段每 4 秒写一次，复用原有 447 个快照槽。定时抓帧安排在重启前 18 秒。统计持续时间时读取每个槽的 `t` 字段。

`TRIAL_TRACE=network` 先采集设置助理和语言选择器，再根据同轮同步等待的对端选择 `STKT`。依次优先检查设置助理主线程、语言选择器主线程、设置助理工作线程和语言选择器工作线程。同级有多个候选时该轮留空。回放时对齐 `STKB` 的 peer 和同槽 `STKT` 的 PID，再查 `STKT#序号` 和紧随其后的 `STKT#序号+` 工作线程栈。验收脚本仅对 26C5035r 识别查询栈，在同一工作线程中核对同步 XPC、`getUCRTDEPEnrollmentState:`、`getUCRTDEPEnrollmentStateMacOS` 和 `mdmclient` 调用返回点。多个线程命中同一快照时只计一次。

Q8B 允许系统原版 `mobileactivationd` 按需启动。串口 `LIVE` 和快照 `[q8b-ui]` 中的 `actruns`、`actexits`、`actstatus` 分别是累计启动次数、累计退出次数和最近一次原始退出状态。按 PID 在 `msgbuf.txt` 中配对 `exec` 和 `exit`，兼容截断名称 `mobileactivation`。原始状态 `0x5` 表示 SIGTRAP，`0x500` 才是正常退出码 5。注册查询结果另需调用栈、系统日志或后续页面佐证。

### 原生激活服务与注册查询

`TRIAL_TRACE=activation` 同时采集原版服务异常、注册查询和统一日志摘要。观察语言选择器的后台查询可设为 180 秒。第 21 轮设置助理主线程在第 482 秒才进入网络页前的等待，复核这条链路建议预留 720 秒，最长支持 840 秒。首次更新采集器时，按上面的串口流程构建内核与固件，重新生成运行组件。

```sh
make test-cpu-metal-render
make cpu-metal-runtime
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=setup TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_TRACE=activation TRIAL_SECONDS=720
make QCOM_MACOS_BACKEND=docker qemu-delta
make dualboot-check ADB_SERIAL="$ADB_SERIAL"
```

回收后用 `make boot-log-verify` 查看服务异常和系统日历，用 `make display-verify` 查看注册查询和完整画面。可加 `CAPTURE_TAG=m3b-9d40675a` 回放第 23 轮，或用 `CAPTURE_TAG=m3b-4bb9319e` 核对旧版异常窗口。用 `make desktop-verify` 单独判定桌面会话。

- **调用端**　`STKU` 对齐同槽语言选择器 PID，工作线程的 `mdmclient` 对端唯一时计一次。`STKT` 采用网络模式的定向采样，核对相同 PID 的服务栈和同步查询。第 22 轮旧采样器的 `STKT` 记录 loginwindow，只能从 `STKU` 看到服务名和 PID。
- **异常现场**　同一 PID 的 `exec`、类型 6、类型 10、`exit` 按顺序配对。四槽异常环按序号去重，核对两条异常的 PC、ESR 和首个返回地址。类型 10 是退出通知。同一进程只计一次崩溃。新版记录可执行镜像 UUID，旧版回放在内存中核对 PC 附近 32 字节的摘要。26C5035r 的调用点还需同时匹配 16 KiB 对齐的镜像基址和首个返回地址。
- **原生报告**　仅在串口 RAM 专项启用。已有低优先级线程在观察到服务退出后，轮转读取系统 DiagnosticReports 顶层的 `mobileactivationd-*.ips`。每次最多 2 页目录、8 个候选和 512 KiB 内容，单文件上限 256 KiB。全程最多扫描 16 次，记录至多 4 个不同 PID。仅含信号的报告最多占前两个名额，最后一个名额留给同时写明 OIC 失败和 SEP 通信原因的报告。核对报告类型、启动 UUID、进程名、PID、异常类型和信号。BootLog 只记录扫描计数、PID 和类别。类别 1 表示匹配 SIGTRAP，2 表示报告明确写出 OIC 校验失败，3 要求同一条诊断还包含 `SEP communication`。报告可能在重启前尚未生成，或省略了错误说明。查看 `activation-scan` 的读取和错误计数。整个采集过程使用消息环，GOP 继续独占抓帧导出区。
- **日历时钟**　专项包的静态命令行仍受 990 字节限制。QcomMacosStart 校验 QFB2 后只读 EFI `GetTime`，接受 2025–2099 年的有效日期，时区为 UTC 或未指定时按本台架板钟的 UTC 约定解释，排除生效中的夏令时。读数有效时，交权参数追加 `q8b-rtc`。高 32 位是 POSIX UTC 秒，低 32 位是当时的物理计数器整秒。XNU 在 `EARLY_BOOT` 注册 ArmDTPlatform 只读回调，随后在 `IOKitInitializeTime` 初始化日历时读取板钟，按 `CNTPCT_EL0 / CNTFRQ_EL0` 补偿交接耗时。读取失败沿用平台时间下限。验收从预引导日志重建参数并逐字比对，再用 `[q8b-clock]` 的回调读数 `read`、平台下限 `floor`、实际日历 `utc` 和 `[timebase]` 的物理计数器核对时钟来源及偏差。

### 试验包的统一日志与渲染等待

`make cpu-metal-runtime` 在 `./build/cpu-metal/runtime/` 生成普通组件，在 `activation/` 和 `login/` 分别生成激活摘要与首次登录试验组件。打包时核对模式、程序执行权限、launchd 启动任务与运行身份，检查辅助程序的 CodeDirectory 摘要在对应信任模块中唯一匹配。常驻镜像按写入 ESP 的实际字节再次核对。

[一次性采集器](../board/runtime/qcom_macos_bootlog.m)等系统启动满 120 秒后检查 Hardware、MobileActivation 和 FactoryData 三个目录，随后通过系统 `log show --last boot` 查询原版进程。按本次启动 UUID、进程路径、arm64e 镜像 UUID 和 PID 校验。限时 12 秒，输入最多 4 MiB、2,048 条事件和 16 个 PID。RAM 盘只发布数字摘要。第 24 轮使用 196 字节的首版格式，第二版为 260 字节，增加逐个 PID 的校验文案与隐私占位符标记。内核独立轮询摘要与崩溃报告，查询失败时仍可获得目录状态。

| 主机输出 | 解释 |
| --- | --- |
| `[Activation OSLog] status` | 0 为本次查询完成。1 为工具失败，2 为超限，3 为格式或身份不符，4 为超时。成功且无匹配事件只说明本次查询的结果。 |
| `Hardware`、`MobileActivation`、`FactoryData` | 采集进程的目录检查结果。0 表示目录存在，其他值为 errno，原生服务自身的访问权限需要单独确认。 |
| `同 PID 有日志` | 该 PID 已在摘要发布前完成异常配对、信号退出和 OIC 调用点核验。第二版分别识别 `Failed to validate OIC` 和 `Unexpected OIC/UCRT verification failure:`。只有同一事件还明示 `SEP communication` 才计入直接原因。单独出现的 SEP 消息和 `<private>`、`<redacted>` 占位符只记出现次数，每个 PID 各计一次。第 26 轮起还用同一进程的 `machTimestamp` 比较独立 SEP 消息相对校验失败的先后，排除时间戳缺失、相等或相差超过 250 ms 的记录。 |
| `[Language Chooser]` | 在同一快照核对后台注册查询与主线程绘制调用链。分别统计 MPSImage 属性查询、RenderBox 命令完成和 RenderBox 同步队列等待。 |

渲染服务把每条计算管线的工作组上限与执行宽度随创建回复一起交给客户端。旧版回复只含成功标志时，客户端继续逐项查询。专项内存试验由 `_windowserver` 在 RAM 盘创建私有目录，供同轮渲染进程复用 Mesa 与 metal2vulkan 的着色器缓存，配置容量分别为 64 MiB 和 32 MiB。目录创建失败时沿用进程内缓存。`make test-cpu-metal-render` 在主机上对比关闭缓存、冷缓存和热缓存的 1080p MPS 输出，并核对连续读取 64 对属性的额外回复数。

[Metal 客户端](../board/runtime/qcom_macos_render_queue.h)按队列序号跟踪已提交的命令缓冲。常规绘制达到三个在途缓冲时，创建或提交下一缓冲的线程释放发送锁并等待完成通知。没有完成回调时，复用原有状态查询推进回收。含显式事件等待的队列允许信号生产者继续提交。宿主测试连续提交 24 帧，核对完成回调、在途峰值和末帧全部像素。

### 串口观测和输入

独立线程每两秒采样一次进程内存。查看 `pass` 判断样本是否更新，`top` 和 `topmb` 给出最大占用的 PID 和 MiB 数。`wsmb`、`setupmb`、`langmb`、`rendermb` 分别是窗口服务、设置助理、语言选择和全部渲染进程的内存占用。`pool` 是压缩池实占，`compressed` 和 `limit` 是压缩前的页总量和上限，均以 MiB 表示。

| 命令 | 用途 |
| --- | --- |
| `small` / `frame` | 回读 320×180 / 640×360 RGB565 预览，校验 CRC32 后解压为 PNG |
| `detail 640 720` | 从原屏坐标 (640, 720) 读取 640×360 原像素区域，便于查看登录提示。左上角范围为 x=0…1280、y=0…720 |
| `move 720 540` / `click 960 963` / `right-click 716 476` | 按原始 1920×1080 坐标移动、左击或右击。例如在播放器画面内右击，选择“视频统计信息”核对实际分辨率和丢帧。 |
| `key enter` / `key down` / `shift tab` | 发送单次键盘按下和释放 |

[常驻装机串口](../scripts/40-deploy/resident-uart-console.py)每次发一键，收到对应序号的 `ACK OK` 后再发下一键。连续输入上限为 64 键，含在途按键。预览、鼠标操作、错误、超时、启动切换和首次观察到账户锁定均会中止待发按键。录入密码前确认输入源和焦点，录入期间暂停预览，清空输入框后再保留截图。

### NVMe 登录诊断

使用[有线装机版](./ethernet-wifi-bluetooth.md#nvme-常驻系统的有线网络)的发布输入，单独生成 `build/commissioning/nvme-login-esp.img`。

```sh
./unixnu build commissioning-kernel radio-runtime --backend host
python3.13 -B scripts/30-storage/build-commissioning-esp.py \
    --release out/release/radxa-q8b-macos --nvme --radio --login-log
```

`login-log=1` 只在 NVMe 无线装机版启用。[观察器](../board/runtime/qcom_macos_loginlog.m)在启动后第 30 至 600 秒内定期查询本轮统一日志的固定格式，按启动 UUID 原子发布数字摘要。串口行 `[q8b-login]` 的 `up` 是采样秒数，`status=0` 表示查询成功，`scanned` 为命中过滤条件的条数。`kinds` 是十六进制累计位图，每个[事件编号](../board/package/QcomMacosLoginLog.h)对应 `1ULL << kind`。`od`、`pam`、`account` 分别给出最近的目录验证、PAM 认证和账户检查公开错误码。零值可能表示系统未提供公开整数。桌面验收还需核对 Finder、Dock 及实际交互。

排查重复锁定时，先在登录窗口等到第一组策略快照。按启动标签核对以下三类记录。

| 记录 | 读法 |
| --- | --- |
| `[q8b-policy]` | `local` 为本地 UID 501 的目录策略，`auth` 为按同一账户名查找并核对 GUID 的认证节点策略。0 表示允许，−1 至 −4 依次表示未知、缺失、歧义、身份不符。`failed` 是本地目录的失败计数。`wait` 和 `denied` 取两节点已知的最大等待秒数和未满足策略条数。`aks` 与 `delay` 为内核另行采样的设备密钥袋失败计数和剩余等待秒数。−1 表示缺少可用读数。 |
| `[q8b-aks]` | [驱动](../board/package/QcomMacosKeyStoreEvents.cpp)在同一把锁下记录操作前后计数。`op=1` 表示载入持久状态，`after` 是这一轮的起点。只把后续请求中 `after > before` 的差值计入本轮增量。按 `seq` 去重，出现缺号要标记观测不完整。 |
| `[q8b-login]` | `account=1024` 表示临时锁定，`1025` 表示账户检查报告锁定。新版 `account_at` 为最近一次账户检查失败的启动相对秒数。累计日志的同一条事件可以连续出现在多个快照里。对照实际输入、操作序列和登录窗口提示确认触发时点。 |

操作码 2 至 10 依次为标量解锁、认证上下文解锁、结构体解锁、打包验证、附带上下文的验证、内核验证、设置、移除、空请求。`scope` 的 0 至 4 依次表示设备、系统钥匙串、显式用户、当前会话、其他句柄。`result` 的 0 至 7 依次表示成功、不匹配、等待、拒绝、不支持、参数错误、其他、目标缺失。新版记录的 `caller` 将有效 UID 分为 root、低于 501 的非 root、其余三类。`role` 的 0 至 5 依次表示未分类、securityd、loginwindow、opendirectoryd、coreauthd、authorizationhost。角色仅供归因。内核保留最近 32 条操作，串口每次心跳最多传 6 条。对齐不同来源时以事件序号、同源时钟和宿主收包顺序为准。

回归时先检查加载值，再记录首次建账交接、密码登录、锁屏解锁和注销重登的计数变化。确认登录窗口已唤醒、输入框为空且取得焦点。每次只提交一次，核对策略快照与实际画面。锁屏前后应保留同一桌面进程，注销后应出现新进程。冷启动后对照上一次结束值和本轮加载值。参见[同卷与新卷实测](./milestones.md#nvme-账户锁定与密钥袋归属)。

如果桌面退出且磁盘日志停止，继续读取同一启动标签的 `LIVE`。[存储心跳](../board/package/BootLog.c)从内存读取 `logstate`、日志轮次 `rounds`、日志错误 `logerr`、根卷读失败 `rooterr`、Data 错误 `dataerr` 及 Data 累计写入量 `wrmib`（MiB）。正常写盘时 `logstate=2` 且 `rounds` 递增。状态 3 表示打开失败或连续写入失败，状态 4 表示 GPT 复核异常。按同一标签对照最后一条已落盘记录与后续心跳。

[装机控制台](../board/package/QcomMacosConsole.cpp)接管串口后，在内存保留首条 NVMe 命令失败记录并随心跳重发。`[q8b-nvme]` 行给出失败类别、队列号、命令号、操作码、命名空间、命令字及完成与控制器状态。按启动标签去重，首次出现时间是串口观测时间。预览传输期间，心跳可能延后。

GENI 控制器复用固件的 `0x00884000`、115200 8N1 配置。独立线程收发每条 28 字节的输入请求及有界预览。请求绑定本次标签、单调序号与 CRC32。控制台在 `build/data-boot/trial/<标签>/` 保存引导摘要和预览，`preview-<请求序号>-<帧号>-<尺寸>.png` 区分同帧的不同请求，`frame-<帧号>.png` 指向该帧最后一次成功接收的内容。完整画面由 BootLog 另行采集。默认的持久化试启动使用 `TRIAL_SESSION=persistent`。使用 `TRIAL_SESSION=setup` 且未启用串口时，诊断程序只在看到 Language Chooser 后发送一次回车。

### 串口网络与初装复现

第 26、27 轮均已通过串口联网进入“创建 Mac 账户”页。主机需要安装 libslirp 4.9 或更高版本及 pkg-config。先按上面的流程生成内核和图形运行组件。以下命令从项目根执行，串口归第一个终端独占。

```sh
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=setup TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_TRACE=activation TRIAL_SECONDS=600
make QCOM_MACOS_BACKEND=docker qemu-delta
make dualboot-check ADB_SERIAL="$ADB_SERIAL"
make trial-console UART_NET=1
```

在第二个终端运行 `make dualboot-run ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3`。首个终端收到本轮 LIVE 后发起握手。控制台输入 `net` 查看数字统计。观察 `rx_dhcp_offer`、`rx_dhcp_ack`，再核对 `tx_dns`、`rx_dns` 和双向 TCP 计数。板端 `net` 表示主机握手有效，`ntx`、`nrx`、`nerr` 表示串口网络发帧、收帧与错误数。网络可在 UART 的 `setup` 和 `signin` 试验中按需启用。默认运行 `make trial-console` 使用离线模式。

[网络适配器](../scripts/40-deploy/qcom-macos-slirp.c)通过本地数据报套接字连接[控制台](../scripts/40-deploy/trial-uart-console.py)。主机向板卡提供 10.0.2.0/24 IPv4 网络和出站转发，禁用主机环回访问。板端使用[现有 Ethernet 接口](../board/package/QcomMacosEthernet.cpp)的 MAC 地址。网络帧保留在内存中，`boot.log` 记录序号与计数。握手后 30 秒内若没有续期或成功收帧，板端撤销链路。断开时丢弃排队帧。

调试串口为 115200 8N1，网络与截屏共用带宽。主机等对应序号的 READY 后每 5 ms 至多发送 32 个十六进制字符。板端核对 14–1514 字节的长度和 CRC32。网络收发繁忙时优先处理一条输入，1 秒后丢弃未发出的按键或点击。先确认预览与 ACK，再执行下一步。

复现时依次确认欢迎页、英语、美国地区、设置为新设备、书写与口述语言、辅助功能的 Not Now 和数据与隐私说明。账户设置由设备所有者决定。RAM 试验结束后重启回到 Ubuntu，本轮初装进度随 RAM 盘释放。用 `make display-verify` 确认完整画面，用 `make desktop-verify` 单独校验桌面进程。

本地保留采集时，可用 `make display-verify CAPTURE_TAG=m3b-b84e3612` 重放第 27 轮，或用 `CAPTURE_TAG=m3b-b369d6ac` 对照第 25 轮。查看 `[Setup]` 的工作线程配对与主线程等待两个计数。后台仍在查询时，设置助理也可能切换页面。串口网络错误和主机适配器的丢包分别计数，主机端以 `qcom-macos-slirp` 退出统计为准。

### 首次登录诊断

从空白初装种子启动，沿用上文的主机工具、串口和供电配置。更新内核、加载器和挂载工具后依次执行以下命令。

```sh
make QCOM_MACOS_BACKEND=host data-kernel
make QCOM_MACOS_BACKEND=docker firmware
make cpu-metal-runtime
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=setup TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_TRACE=login TRIAL_SECONDS=1440
make QCOM_MACOS_BACKEND=docker qemu-delta
make dualboot-check ADB_SERIAL="$ADB_SERIAL"
make trial-console UART_NET=1
```

在第二个终端执行 `make dualboot-run ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3`。此模式沿用只读 EFI 板钟和扩展采样周期。第 28 轮的会话切换在约 5 分钟后才出现登录提示，需为新会话另留启动时间。根据实际页面操作，录入密码前核对焦点并关闭终端回显，录入期间暂停预览。许可条款由设备所有者决定。

登录试验在重启前 30 秒开始尝试全屏抓帧。采集器每槽分配一次缓存，在 120 ms 内最多尝试三次。GOP 正在写入或帧号变化时丢弃该次数据，间隔 11 ms 再试。达到上限后留待下一槽。`shotstat` 依次记录尝试总数、写入冲突、帧号变化、分配失败、导出成功、本槽成功时的尝试序号及超时次数。核对首次发布成功的 `shot` 和后续样本，按采样时间计算稳定时长。

登录试验使用四个栈角色。`STKB` 跟踪设置助理，`STKS` 跟踪 WindowServer，`STKT` 跟踪本轮最近一次启动且仍在运行的 loginwindow，`STKU` 跟踪 mbsystemadministration。两个 loginwindow 同时存活时，采样器在一次遍历开始前固定目标 PID。核对每份快照中 `STKT` 与 `[q8b-ui] login` 的 PID，再判断是否发生交接。

从第 30 轮起，挂载程序在 `mount -P 2` 时检查 Data 的用户模板。仅将精确指向只读系统模板相同相对位置的软链接替换为普通文件。复制保留元数据，先在同目录写完临时文件，复查原链接再重命名。该步骤和账户检查均要求有效的定时重启参数。RAM 登录试验使用 `q8b-login-trace=1 q8b-ram=1 data-persist=0`。持久化登录试验使用 `q8b-login-trace=2 data-persist=2 data-fua=1`。原始种子和 UFS Data 的身份由试验前后摘要独立核对。

登录试验专用的 `QcomMacosUser` 作业以 `nobody` 身份查询本地目录。默认种子的首个普通 UID 为 501。作业从开机第 60 秒开始，每次查询后间隔 12 秒，单次调用限时 10 秒。初装要求先观测到空记录，随后查到唯一账户、主目录属主一致且系统确认属于管理员组。主机按进程名和 PID 配对启动、退出日志。检查结果见 `make boot-log-verify` 的 `[Account]` 行。`setup` 的进度随 RAM 盘释放，`signin` 写入已初始化的 UFS Data。

新构建的账户作业还会核对认证节点的同 UID 记录与本地用户 GUID，并用 `ODRecordAuthenticationAllowed` 查询当时的账户策略。清单含 `account_policy=true` 时，退出码 0 表示上述检查均通过，10–16 表示已核实管理员身份后遇到的目录或策略问题。旧包的退出码 0 只证明本地账户三项检查成功。

有本地采集时，用 `make display-verify CAPTURE_TAG=m3b-6ff739e3` 回放第 29 轮。诊断器针对 26C5035r，区分创建用户和快速用户切换的同步 XPC，按同槽服务 PID 统计匹配。核对服务端的登录等待和 loginwindow 发向 authd 的授权请求时，使用同槽的两个进程镜像基址及各自的共享缓存偏移。

三方调用链最后一次匹配后，主机继续检查同一 WindowServer、loginwindow 和 authd 的连续采样，直到等待栈消失、PID 变化或采样间隔超过 5 秒。第 29–31 轮分别多观察到 5、5、11 槽，延续 20、20、44 秒。此计数反映 loginwindow 仍处在授权调用中。授权服务处理结果需另行取证。

桌面验收要求本次导出的帧号严格大于四个进程首次齐全时的 GOP 复制计数，且位于导出前后两槽的计数范围内。日志先读 GOP 再读进程，因此还需在首次齐全后看到新的绘制。每个在运行的会话进程须有独立 PID。从切换前最后一槽起，观测间隔最多 5 秒。首次发布与上一槽之间以及此后最多 3 秒，给整秒时间戳留出 1 秒余量。需结合实际画面和窗口交互确认登录。

### 普通登录取证

在完成上面的内核和运行组件构建后，将打包命令改为下列命令，后续 QEMU、板端预检、串口和试启动步骤相同。

```sh
make QCOM_MACOS_BACKEND=docker trial-pack TRIAL_SESSION=setup TRIAL_UART=1 TRIAL_MEMORY_MIB=12256 TRIAL_TRACE=auth TRIAL_SECONDS=1440
```

`TRIAL_TRACE=auth` 在 RAM 初装和 UFS 登录试验中都加入独立的 [q8b-loginlog](../board/runtime/qcom_macos_loginlog.m)。该作业以系统 LaunchDaemon 默认身份在开机时间达到 `autoreset - 50` 秒后查询一次本次启动的 OSLogStore。仅匹配 26C5035r 上四个系统进程的静态日志格式，对明确的单整数错误模板读取数字错误码。摘要包含各进程条数、PID、事件类别、次数及首末时间。查询失败、超限和无匹配分别报告。作业原子发布摘要，内核校验文件属性、启动 UUID 和记录范围后输出数字行。错误事件的 `code=0` 表示缺少可用错误码。`kind=29` 只表示命中改密限制相关模板，判断实际结果还需对照 OD 与 PAM 的返回事件。

登录内核逐槽输出 `[q8b-volume]`。其中 `ioctl` 计数已分派的 vnode 控制调用，`bio` 计数块 I/O 完成，`mapping` 计数 IOMedia 与 IOBlockStorageDriver 经 IOService 的状态转换。从第 56 轮起，`open` 计数块设备和字符设备的 vnode 打开，`fsync`、`blockmap` 分别计数 vnode 同步和块映射。第 58 轮新增 `diskopen`，只统计块设备及经 `chrtoblk` 能映射到块设备的原始字符设备。它是 `open` 的子集。各自记录总调用、`ENXIO` 命中、最近错误的启动相对微秒和映射状态码。计数覆盖全系统。对比错误前后相邻快照，先核对调用数增长，再解读错误数。

按 `make boot-log-verify` 中的 `[Login 诊断]` 和 `[Login 事件]` 核对具体结果。事件使用系统启动时间，`[Login]` 的进程记录使用内核消息时钟。BootLog 的槽时间从日志窗口开始写入时起算，对齐时用同槽 `[timebase]` 的 `absolute / second`。登录页等待用户输入时也会出现 `AuthorizationCopyRights`，判断认证结果需要相应阶段的系统事件。

## 独立 EDL 和 Fastboot 包

使用上面生成的内核、首次设置种子和运行环境，并按 [持久化 Data 独立包](./persistent-data-boot.md)准备 SHNGROOT 与 USB 救援输入。从项目根目录构建。

```sh
export QCOM_MACOS_CONFIG=radxa_q8b_macos27_edl_cpu_metal_defconfig
export USB_HOST=1
export QCOM_MACOS_USB_FASTBOOT=1
make -j1 QCOM_MACOS_BACKEND=docker test-resident-policy stage esp-image
make QCOM_MACOS_BACKEND=host QCOM_MACOS_COPY_USERDATA=1 edl-bundle
make QCOM_MACOS_BACKEND=docker qemu-smoke
cd out/release/radxa-q8b-macos27-edl-cpu-metal-host-usb
shasum -a 256 -c SHA256SUMS
./flash-edl.sh --dry-run
./flash-fastboot.sh --dry-run
```

`USB_HOST=1` 将 `q8b-usb=1` 写入常驻引导参数，使用 `build/stage/cpu-metal-host` 和带 `-host` 的发布目录。`QCOM_MACOS_USB_FASTBOOT=1` 在 ESP 中加入独立的 USB-C 救援环境，追加目录后缀 `-usb`。两个开关分别生效。保持各构建阶段的选择一致。常驻包使用首次设置种子，实体键鼠登录试验另用独立预置卷。

Docker 也支持 `QCOM_MACOS_COPY_USERDATA=1 edl-bundle`，需要为完整根镜像预留空间。macOS 主机在同一 APFS 卷上使用写时复制，发布目录内的根镜像是独立文件。常驻包使用 512 MiB ESP、完整内核和 `AUTO_BOOT.FLAG`。整包面向独占 LUN 0 的安装目标，会重新分区。保留 Ubuntu 的双系统板使用上方一次性试启动流程。

## 图形链路

1. DarwinBoot 传递 UEFI GOP。`RadxaQ8BDisplay.cpp` 从 `PE_current_console` 读取起始地址 `0xc6200000`、1920×1080、每行 7680 字节。仅映射实际的 8,294,400 字节 BGRX 表面。XNU 已在启动阶段选择串口，控制台交接时重复选择直接返回。
2. `IOMobileGraphicsFamily` 加载后初始化 `NativeLegacyDisplay`。等 `IOKitBSDInit` 发布 IOBSD，`IOSurfaceRoot` 匹配后把显示服务挂到 `/arm-io/gop-display`。CPU 拷贝或转换半浮点 IOSurface，使用 60 Hz 软件定时。`QcomMacosEthernet` 注册 en0，TimeSync 可读取本地管理的单播地址。串口内存试验通过握手后接通主机网络，默认链路为断开状态。
3. `QcomMacosSoftwareMetal` 在 `IOGraphicsFamily` 下注册 `IOAccelerator`。`XnuCpuMetal` 负责 Metal API，`QcomMacosRender` 负责 metal2vulkan、Lavapipe 和 LLVM MCJIT。每个图形进程与独立渲染进程共享一对 4 MiB 环，内核维护配对和映射生命周期。`launchd` 以 `_windowserver` 启动管理进程。每个渲染进程核验签名、安装路径和运行身份。
4. [版本锁](../third_party/pins.json)固定 xnulinux 源码。`build-graphics-runtime.py` 核验其 `v2026.12.7` 发布包、提取 arm64e、构建本地通信层和渲染服务，校验最终签名并加入板级开发信任模块。`build-lavapipe.sh` 锁定 Mesa 26.3.1 与 LLVM 22.1.8，复用上游四个 Mesa 补丁。着色器代码页由 `QcomMacosShaderMapper` 申请，使用 `MAP_JIT`，重定位期间可写，完成后交由 LLVM 设置只读执行和指令缓存同步。`QcomMacosRender` 使用 `com.apple.security.cs.allow-jit`。
5. SC8280XP 缺少硬件 DIT 和 SB。EL0 遇到可选时序操作时采用 `DSB SY` 和 `ISB`，读取 DIT 返回实际保存状态。该兼容路径提供指令屏障，处理器仍缺少硬件数据无关时序保证。
6. `QcomMacosInput` 在 IOHIDFamily 加载后通过 IOHIDResource 注册虚拟键盘与绝对指针。输入报告分别为 8 字节和 6 字节。`q8b-hid=1` 只注册。`q8b-hid=2` 发送一次中性键盘报告和绝对坐标 (12288, 16384)，对应 1920×1080 屏幕的 (720, 540)。实体 USB 键鼠由 `RadxaQ8BUsbXhci` 下的原生 USB Host 和 HID 驱动处理。

## 证据与故障诊断

本地证据位于 `out/hardware-captures/<标签>/`。通过 `CAPTURE_TAG=q8b-xxxxxxxx`（或历史归档 `m3b-xxxxxxxx`）复核采集记录。

XNU 早期日志按换行写当前扇区，按阶段更新表头。若内核在更新表头前 panic，`early.log` 只包含已提交的前缀。采集脚本将同一扇区剩余部分中的 panic 单独保存为 `early-tail.log` 供排障。正式验收以本轮标记的 SHLOG001 为准。

- `[q8b-ui]` 记录进程激活和退出。`xpcproxy` 在 exec 后可能沿用同一个 PID 退出，计数同时核对名称和 PID。
- `[q8b-gop]` 记录服务注册、客户端、有效交换、黑帧、CPU 拷贝、退休回调和导出。`stage=10` 代表显示注册完成。`ws` 记录打开客户端的 WindowServer。`surface`、`cpu` 和 `retire` 是图形流量证据。

到达 `q8b-shot` 后，日志线程从 GOP 回读已提交画面，检测拷贝是否并发，使用 SHLOG001 关联的 Export 区。首次使用对应区域前备份候选半区首部。主机核对标签、内核记录的帧号、几何参数、Adler-32 和纯色检测，把 BGRX 逐像素解码为 `display.png`。桌面验收还检查抓帧前后 WindowServer、loginwindow、Finder 和 Dock 的连续 PID，要求设置助理和语言选择器都已退出，抓帧后至少有 6 次连续观测并持续 10 秒。从第 46 行起每三行采样一行，忽略 BGRX 的保留字节。显示验收至少要求 0.1% 的采样点与主色不同，桌面验收要求至少 1%，以排除只有指针或进度轮的空屏。最后查看同轮实际画面。

定时重启可能多写关机阶段快照。验收保留达到 `autoreset` 的快照。其后仅在 `[reset]` 含有序重启记录、launchd 已确认关机、消失的进程在关机后正常退出或收到终止信号、抓帧标识一致且传输错误为零时排除关机阶段。抓帧前后仍须满足上述稳定性要求。

持久化试验可在下一次启动前执行 `make data-diagnose ADB_SERIAL="$ADB_SERIAL"`。主机校验启动标识和原始种子，按 SHNGDATA 已提交页重组稀疏 APFS 镜像，只读挂载，提取图形进程崩溃栈和统一日志，输出 `graphics-diagnostics.json`。Data 会保留旧轮次记录，按 `boot` UUID 核对当次事件。完成后卸载并回收本轮临时 APFS 镜像。内存试验重启时释放临时 Data，保留的证据为串口、SHLOG001 和对应的 GOP 导出。

[设计期模型](../specs/tla/README.md)覆盖差量基线错误、一次性消费、图形通道断开和快照顺序。
