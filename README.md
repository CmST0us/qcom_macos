<div align="center">

# Qcom macOS

**在高通骁龙设备上原生运行 macOS**

Qcom macOS 提供启动程序、硬件驱动和中文安装器。<br>
安装完成后，设备直接从自己的系统盘启动，接上显示器和键鼠就能登录桌面。

`macOS 27.3（26C5035r）`　`内核 XNU 12377.121.6`　`架构 arm64e`

[亮点](#亮点) · [界面](#界面) · [支持设备](#支持设备) · [安装](#安装与更新) · [常见问题](#常见问题) · [工作原理](#工作原理) · [构建](#构建) · [真机记录](./docs/milestones.md)

<a href="./docs/images/qcom-macos.webp"><img src="./docs/images/qcom-macos.webp" width="100%" alt="Qcom macOS 项目插画，玻璃质感的 Q 字母悬在芯片与海岸晨光之间"></a>

</div>

## 亮点

- **本地账户和文件**　在 Apple 设置助理中创建管理员账户。关机后再开机，用原密码登录，Finder 中的个人文件和访问权限都能保留。[登录与文件测试](./docs/milestones.md#gpt-v3-真机首装与冷启动登录)
- **桌面图形加速**　macOS 通过 Metal 图形接口调用骁龙的 Adreno 图形处理器。两轮 1080p 全屏动画测试各持续 24 秒，均达到每秒 60 帧。[显示测试](./docs/adreno-metal-display.md#1080p60-动画试验)
- **硬件视频编解码**　应用通过 macOS 的 VideoToolbox 接口调用高通 Iris 视频处理器。对 H.264、HEVC 和 HEVC Main10 HDR10 三种 4K 视频样本，编码和解码速度均超过每秒 60 帧。[视频测试](./docs/iris-video-codec.md#真机验收)
- **安装与修复**　用同一个向导安装 macOS、制作恢复 U 盘，或更新内核和驱动。系统启动文件和个人数据分开存放，更新内核或修复引导时可以保留账户和文件。[恢复手册](./docs/recovery.md)
- **按设备构建**　用仓库里的 `unixnu` 工具选择设备型号。它会按设备配置编译内核、打包驱动，再生成安装器。再次构建时，它会校验并复用已有文件。[构建流程](./docs/architecture.md#从目标到交付件)

## 界面

| Finder | Safari |
| :---: | :---: |
| <a href="./docs/images/finder.webp"><img src="./docs/images/finder.webp" width="420" alt="Finder 以图标视图浏览照片的 AI 示意图"></a> | <a href="./docs/images/safari.webp"><img src="./docs/images/safari.webp" width="420" alt="Safari 播放海洋视频的 AI 示意图"></a> |
| [开机登录后在 Finder 中核对文件](./docs/milestones.md#gpt-v3-真机首装与冷启动登录) | [在 Safari 中播放和暂停网页视频](./docs/milestones.md#safari-与-hdmi-同机播放) |

<sub>配图均为 AI 生成的示意图。点击图片可放大，图下链接指向对应的真机测试记录。</sub>

## 支持设备

请按**设备型号**选择安装指南。即使两台设备使用同一款骁龙芯片，它们的启动固件、显示接口和存储接线也可能不同，需要各自的配置和驱动。

| 设备与平台 | 设备指南 |
| --- | --- |
| [**Radxa Dragon Q8B**](./docs/radxa-q8b.md)<br>骁龙 8cx Gen 3（SC8280XP） | [技术规格](./docs/radxa-q8b.md#技术规格) · [支持状态](./docs/radxa-q8b.md#支持状态)<br><a name="独占-ufs" href="./docs/radxa-q8b.md#独占-ufs">安装到 UFS 模块</a> · <a name="j3-nvme-系统盘" href="./docs/radxa-q8b.md#j3-nvme-系统盘">安装到 NVMe 固态硬盘</a> |

上面的性能数据来自这款设备的实测。安装前请查看「支持状态」，确认常用外设和显示模式的兼容情况。[硬件适配路线图](./docs/roadmap.html)

## 安装与更新

> **首次安装和整盘重装会清空所选磁盘。** 请先备份数据。想保留已有的账户和文件，请选择[更新或修复](#更新修复与重置)。

### 准备

在**安装电脑**上运行向导，把 macOS 写入另一台骁龙设备。向导里的「目标盘」指这台骁龙设备上用来安装 macOS 的那块盘。

1. **取得安装器。** 已有设备对应的安装包时，取出 `QcomMacos-Installer.pyz`。从源码开始时，按[构建说明](#构建)生成安装器，再从 `./out/install/` 取得这个文件。
2. **准备安装电脑。** 安装 Python 3.9 或更高版本。首次安装可以从 Apple 在线获取 macOS，也可以使用[本地系统镜像](#获取和复用系统)。
3. **准备目标设备。** 接好显示器和 USB 键鼠，按设备指南准备电源、USB 数据线或网线。

| 安装电脑 | 可用方式 |
| --- | --- |
| Apple Silicon Mac | 可用 USB-C 数据线、网线或恢复 U 盘。内置的 `ipsw` 解包工具要求 macOS 27.2 或更高版本 |
| Linux（arm64、x86_64） | 可用 USB-C 数据线、网线或恢复 U 盘 |
| Windows（arm64、x86_64） | 可通过网线安装，也可生成恢复 U 盘镜像。直接写入实体 U 盘仍待实测 |

在安装电脑上打开终端，进入安装器所在目录，运行以下命令。Windows 上使用 Python 启动器时，把 `python3` 换成 `py -3`。

```sh
python3 -I -B QcomMacos-Installer.pyz
```

向导首行会显示设备代号和系统构建号。确认与设备指南一致后，输入操作对应的序号并按回车。要先校验安装包，可选「检查安装文件」，检查通过后重新运行上面的命令。

### 更新、修复与重置

启动分区（EFI）存放引导程序、内核和驱动，系统分区（System）存放 macOS，数据卷（Data）存放账户和个人文件。

| 你的目的 | 在向导中选择 | 确认后会发生什么 |
| --- | --- | --- |
| 第一次安装或整盘重装 | 安装 macOS | 重建分区，**清空整块目标盘** |
| 换用新版内核和驱动 | 更新内核与驱动 | 替换启动分区，保留 macOS 版本、账户和文件 |
| 修复损坏的启动文件 | 修复同版启动分区 | 用同版安装包恢复启动分区，保留系统、账户和文件 |
| 保留系统，重新创建账户 | 恢复出厂设置 | 下次启动时**清空账户和个人文件**，重新进入设置助理。适用于只有一套启动文件的单槽系统 |

更新、修复和重置都要求盘上的 macOS 与安装器指定的版本一致。系统能启动时，点开苹果菜单 →「关于本机」，点按 macOS 版本号，核对构建号是否为 `26C5035r`。写入前安装器还会校验盘上的系统内容。若你在 EFI 分区里另外存过文件，请先备份。

### 选择存储介质

在向导里选好操作后，指定目标盘和传输方式。系统要装到闪存模块就选 `UFS`，装到 NVMe 固态硬盘就选 `NVMe`。两者都在设备上时，每次只选一块盘。

| 向导中的传输方式 | 何时选择 |
| --- | --- |
| USB-C 线刷（9008 + Fastboot） | 用数据线首次安装。设备先进入高通紧急下载模式（EDL，也称 9008），再自动切换到 Fastboot 接收系统 |
| USB-C 直写（9008） | 通过 EDL 直接安装、更新、修复或重置。重装时还可复用盘上匹配的系统，**个人文件仍会清空** |
| 有线网络（UEFI TCP4） | 通过网线安装或维护。先在设备的启动固件（UEFI）中运行接收程序，再把设备地址和磁盘信息填入电脑上的向导 |

向导会根据电脑平台、安装包和所选操作列出可用方式。选择「安装 macOS」后，按以下步骤完成安装。

1. **准备系统。** 选「从 Apple 在线获取所需组件」或「指定本地 IPSW、原始 DMG 目录或 System IMG」，等待向导校验系统文件。
2. **连接设备。** 按设备指南操作，让目标设备开始接收数据。[USB-C 线刷步骤](./docs/radxa-q8b.md#独占-ufs) · [有线网络安装步骤](./docs/recovery.md#有线安装与更新)
3. **确认写入。** 在安装电脑上核对设备型号、目标盘和操作。看到「继续吗？」时，输入 `y` 确认，直接按回车取消。网线安装还需要在目标设备上执行电脑显示的接收命令。
4. **完成首次设置。** 电脑显示「传输完成」后，继续给目标设备供电。它还要用 Apple 的 APFS 文件系统创建数据卷，然后自动重启。在目标设备的设置助理中创建管理员账户，登录后即可使用 Finder。

当前安装器已通过电脑端的安装预演。使用本版安装器从头下载 macOS、写入空盘并首次登录的全过程仍待真机复测。[安装器验证记录](./docs/milestones.md#installer-内置主机工具)

<details>
<summary>用命令行预演安装、更新、修复和重置</summary>

在安装器所在目录按需选一条命令。下面以 UFS 模块为例，`cable` 表示通过 USB-C 线刷，`edl` 表示通过高通紧急下载模式直接写入。

```sh
python3 -I -B QcomMacos-Installer.pyz install --storage ufs --transport cable
python3 -I -B QcomMacos-Installer.pyz update --storage ufs --transport edl
python3 -I -B QcomMacos-Installer.pyz repair --storage ufs --transport edl
python3 -I -B QcomMacos-Installer.pyz reset --storage ufs --transport edl
```

这四条命令默认只在安装电脑上预演。USB 连接和实盘容量会在执行写入时检查。预演通过后，还要按[设备指南](#支持设备)连接目标设备。确认选对操作和磁盘后，在对应命令末尾加 `--yes` 才会写入。通过网线安装时需要另行填写设备地址和磁盘信息。[有线安装命令](./docs/recovery.md#有线安装与更新)

</details>

### 获取和复用系统

安装器负责准备和写入系统镜像。首次在线安装时，向导从 Apple 的系统恢复包（IPSW）中读取约 13.92 GB 的组件。在安装电脑上组装时，解包后的文件和最终镜像合计约 35 GB，还要预留临时空间。组装完成后，安装器会保留约 17.60 GB 的系统镜像，供下次安装使用。

想提前下载，可以在安装器所在目录运行以下命令。看到 `[System]` 后面的文件路径，就可以在下次安装时选择「复用本机已准备的系统」。

```sh
python3 -I -B QcomMacos-Installer.pyz download
```

使用缓存安装后，电脑会显示镜像路径和大小，询问是否删除。**按回车保留，输入 `y` 删除这份缓存。** `--yes` 只确认设备写入。非交互运行会保留缓存。自行提供的 IPSW、DMG 和 IMG 文件由你管理。

<details>
<summary>使用本地文件、离线安装或更改缓存目录</summary>

在向导里选择「指定本地 IPSW、原始 DMG 目录或 System IMG」。本地 IPSW 中有两个加密的磁盘镜像，解包时仍可能需要联网。完全离线时，选择含[三份已解包 DMG 文件](./docs/radxa-q8b.md#构建输入)的目录，或已组装好的同版 `.img` 文件。

使用命令行时，把 `URL` 换成同版 Apple 官方 IPSW 的 HTTPS 地址，把 `PATH` 换成本地文件或目录的路径。

| 来源 | 提前准备 | 追加到首装或制盘命令的参数 |
| --- | --- | --- |
| Apple 同版 IPSW 的 HTTPS 地址 | `download --source URL` | `--source URL` |
| 本地 IPSW、三份已展开的 DMG 所在目录或原始 IMG | `download --source PATH` | `--media PATH` |

用环境变量 `QCOM_MACOS_CACHE_DIR` 设置默认缓存目录，或用 `download --output DIR` 将本次镜像保存到指定目录。另存后可用 `--media` 加上镜像路径来安装。

| 平台 | 默认缓存目录 |
| --- | --- |
| macOS | `~/Library/Caches/QcomMacos` |
| Linux | `$XDG_CACHE_HOME/QcomMacos`，未设置 `XDG_CACHE_HOME` 时用 `~/.cache/QcomMacos` |
| Windows | `%LOCALAPPDATA%/QcomMacos` |

</details>

## 常见问题

**安装完成后还要连接安装电脑吗？**

设备完成首次安装后，可以断开与安装电脑的连接，直接从自己的系统盘开机。创建本地账户和用密码登录都可以离线完成。

**能用 U 盘离线安装吗？**

可以。准备一只 32 GB 或更大、逻辑扇区为 512 字节的 U 盘。安装电脑还需要约 18.34 GB 空间来生成安装盘镜像。Mac 和 Linux 用户先卸载 U 盘上的所有分区，Windows 用户使用未分区的空白 U 盘。

在向导中选「制作恢复 U 盘或生成镜像」→「完整离线安装盘」→「生成并写入 U 盘」。**写入会清空这只 U 盘。**

从完整安装盘启动目标设备，选好目标盘后在操作菜单中选 `3` 安装。设备重启后再次从同一只 U 盘启动，选回原目标盘。看到 `Data ready` 后选 `8`，显示 `Complete` 后拔掉 U 盘，从目标盘启动。该流程已通过虚拟机测试，实体 U 盘冷启动仍待验证。[制盘要求与离线安装步骤](./docs/recovery.md#制作和启动维护盘)

**传输中断或无法开机，如何保留文件？**

先记下设备屏幕上的错误信息和最后完成的步骤。用完整安装盘或启动修复盘开机，在操作菜单选 `2` 做只读检查。如果只有启动分区损坏，选 `4` 恢复同版引导。若屏幕提示安装尚未完成，按[中断恢复说明](./docs/recovery.md#中断后如何恢复)继续原操作。

**支持 4K 视频，桌面也能输出 4K 吗？**

桌面输出实测为 1920 × 1080、60 Hz，4K 和 HDR 显示仍待验证。视频测试使用 3840 × 2160 的样本，每种格式先编码 600 帧，再解码并核对画面。[视频测试方法](./docs/iris-video-codec.md)

## 工作原理

Qcom macOS 基于 UniXNU，把 macOS 内核（XNU）移植到骁龙平台。每款设备的配置文件描述处理器、存储和外设。驱动在启动时识别实际接入的硬件。[设备配置示例](./board/board.toml) · [驱动分工](./RULES.md)

上电后，设备的 UEFI 固件从启动分区加载 `QcomMacosStart`。这个程序确定系统盘，再由 `DarwinBoot` 加载 XNU。内核从同一块盘读取 macOS 系统和个人数据，系统服务管理程序 `launchd` 随后启动桌面。[启动流程](./docs/architecture.md#同一个-esp-如何选盘)

| 目录 | 内容 |
| --- | --- |
| [configs](./configs/) | 构建目标、启动方式和板级功能配置 |
| [board](./board/) | 芯片和设备描述、XNU 补丁、存储、图形、视频和网络驱动 |
| [firmware](./firmware/) | UEFI 启动器、Fastboot、安装接收器和 Recovery |
| [scripts](./scripts/) | [unixnu](./unixnu) 构建工具、安装向导、制盘和验证脚本 |
| [specs/tla](./specs/tla/README.md) | 启动、分区、恢复与设备交接的 TLA+ 模型，用于逐项检查异常情况下的系统行为 |

## 构建

要从源码生成安装器，请在 Apple Silicon Mac 上完成以下步骤。Mac 负责编译内核、签名和准备系统文件，Docker 负责构建启动程序、恢复环境和安装包。[构建与发布架构](./docs/architecture.md)

1. **安装构建工具。** 准备 Xcode 27 和 iPhoneOS SDK、Git、curl、Make、flex、LLVM、LLD、Ninja、rustup、dtc、mtools 和 Docker。Python 3.13 用于构建脚本，Python 3.12 用于 NativeMetal 图形组件。
2. **准备设备固件和系统原件。** 在仓库根目录运行 `./unixnu target list` 查看可选配置。下面以 `radxa-q8b-macos` 为例，按[设备文件清单](./docs/radxa-q8b.md#构建输入)准备固件和三份原始 DMG。命令中的 `../firmware` 和 `../system` 分别指这两个目录，使用时替换成实际路径。
3. **生成并校验安装器。** 启动 Docker，在仓库根目录依次运行以下命令。首次准备需要联网，创建恢复环境时可能需要 Mac 管理员权限。

```sh
./unixnu target select radxa-q8b-macos
./unixnu prepare --firmware-dir ../firmware --system-dir ../system
./unixnu docker build
./unixnu build release --backend docker
./unixnu build verify-release --backend host
```

### 发布目录与系统内容

校验通过后，在 `./out/install/` 中可以找到三个文件。

| 文件 | 用途 |
| --- | --- |
| `QcomMacos-Installer.pyz` | 复制到安装电脑直接运行。内含启动程序、恢复环境、[主机工具](./scripts/lib/installer_tool_sources.py)和校验系统镜像所需的信息 |
| `release.json` | 查看设备代号、系统构建号和可用的传输方式 |
| `SHA256SUMS` | 校验安装器和发布清单的文件内容 |

在构建用的 Mac 上可以直接运行 `./unixnu installer` 打开刚生成的向导。实际安装时再从 Apple 或本地文件[准备系统镜像](#获取和复用系统)。修改安装器后，运行 `./unixnu build os-package` 重新打包。

<details>
<summary>选择组件、检查依赖和排查重建</summary>

| 目的 | 在仓库根目录运行 |
| --- | --- |
| 列出板型与构建目标 | `./unixnu target list`、`./unixnu components` |
| 保存设备型号和默认系统盘 | `./unixnu target select radxa-q8b-macos --storage nvme` |
| 查看当前配置 | `./unixnu target show` |
| 查看依赖和执行环境 | `./unixnu plan release --backend docker --json` |
| 检查固件重建原因 | `./unixnu why firmware --backend docker` |
| 预览完整命令 | `./unixnu build release --backend docker --dry-run` |
| 仅构建通用启动镜像 | `./unixnu build boot-image` |
| 验证源码和模型 | `./unixnu verify-repo --backend host`、`./unixnu verify-tla` |

构建时可以用 `--target` 和 `--storage` 临时指定设备型号和系统盘。排查重复编译时，让 `why` 使用与上次构建相同的执行环境和输出目录。构建日志中的 `[reuse]` 表示该组件通过校验，构建工具直接复用了已有文件。更多命令见 `./unixnu --help` 和 `make help`。[工程分层规则](./RULES.md)

</details>

## 启动与发布

发布前可以用 QEMU 虚拟机检查两种系统盘。运行 `./unixnu build qemu-storage-installer` 测试有线安装与维护。运行 `./unixnu build qemu-boot-health --storage both` 检查每次启动的成功标记，以及连续失败后能否进入救援模式。[启动测试记录](./docs/milestones.md#启动与发布) · [安装与恢复路线图](./docs/storage-roadmap.html)

<details>
<summary>Radxa Dragon Q8B 开发与调试</summary>

| 任务 | 设备指南 |
| --- | --- |
| 启动与救援 | <a name="qcommacos-usb-fastboot" href="./docs/radxa-q8b.md#qcommacos-usb-fastboot">USB Fastboot</a> · <a name="从-usb-临时启动-xnu" href="./docs/radxa-q8b.md#从-usb-临时启动-xnu">临时启动 XNU</a> · <a name="常驻系统的启动确认与救援" href="./docs/radxa-q8b.md#常驻系统的启动确认与救援">启动确认与救援</a> |
| 存储与验证 | <a name="独占-ufs-的-gpt-v3" href="./docs/radxa-q8b.md#独占-ufs-的-gpt-v3">UFS 分区表</a> · <a name="独占盘装机取证" href="./docs/radxa-q8b.md#独占盘装机取证">采集和核对启动日志</a> · <a name="nvme-持续读写回归" href="./docs/radxa-q8b.md#nvme-持续读写回归">NVMe 持续读写</a> |

</details>

## 致谢

感谢 UniXNU、UniXNU-sheng、QcomIris、QcaBluetooth 和 WTLWireless 等项目的贡献者。依赖版本见[上游清单](./third_party/pins.json)。相关许可见 [UniXNU](./board/UNIXNU-LICENSE)、[ShengUfs](./board/drivers/ShengUfs/LICENSE)、[NvmeHost](./board/package/LICENSE.NvmeHost) 和 [Fastboot](./scripts/30-storage/fastboot-NOTICE.txt)。
