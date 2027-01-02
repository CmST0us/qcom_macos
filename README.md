<div align="center">

# Qcom macOS

**在高通骁龙平台上原生运行 macOS**

从 UFS 或 NVMe 开机，登录自己的桌面，用 Finder 管理文件，在 Safari 里看视频。<br>
XNU 内核直接驱动硬件，Adreno 渲染桌面，Iris 处理视频。

`macOS 27.3`　`XNU 12377.121.6`　`arm64e`

[亮点](#亮点) · [界面](#界面) · [支持设备](#支持设备) · [安装](#安装与更新) · [常见问题](#常见问题) · [工作原理](#工作原理) · [构建](#构建) · [真机记录](./docs/milestones.md)

<a href="./docs/images/qcom-macos.webp"><img src="./docs/images/qcom-macos.webp" width="100%" alt="Qcom macOS 项目插画，玻璃质感的 Q 字母悬在芯片与海岸晨光之间"></a>

</div>

## 亮点

- **原生桌面**　通过 HDMI 连接显示器，用 USB 键鼠在设置助理里创建本地账户。重启后用密码登录，APFS 数据卷保留个人文件和权限。[登录与文件验证](./docs/milestones.md#gpt-v3-真机首装与冷启动登录)
- **Metal 图形加速**　Adreno 合成桌面，显示控制器直接读取合成画面。两轮 1080p 全屏动画测试各持续 24 秒，均达到每秒 60 帧。[显示测试](./docs/adreno-metal-display.md#1080p60-动画试验)
- **4K 视频编解码**　通过 VideoToolbox 调用 Iris 硬件。H.264、HEVC 和 HEVC Main10 HDR10 的 4K 编码、解码实测都超过 60 帧/秒。[编解码测试](./docs/iris-video-codec.md#真机验收)
- **安装与维护**　一个中文向导就能准备系统、安装到目标盘或制作恢复 U 盘。同版更新只写启动分区，账户和文件可以继续使用。[恢复手册](./docs/recovery.md)
- **按设备构建**　用 `unixnu` 选择目标设备，按配置组装内核、设备树、驱动和固件。修改一个组件后，构建工具会校验并复用已有产物。[构建流程](./docs/architecture.md#从目标到交付件)

## 界面

| Finder | Safari |
| :---: | :---: |
| <a href="./docs/images/finder.webp"><img src="./docs/images/finder.webp" width="420" alt="Finder 以图标视图浏览照片的 AI 示意图"></a> | <a href="./docs/images/safari.webp"><img src="./docs/images/safari.webp" width="420" alt="Safari 播放海洋视频的 AI 示意图"></a> |
| [冷启动后用密码登录，核对个人文件](./docs/milestones.md#gpt-v3-真机首装与冷启动登录) | [在 Safari 播放、暂停和继续播放网页视频](./docs/milestones.md#safari-与-hdmi-同机播放) |

<sub>项目插画与界面图均由 AI 生成。点击图片放大，图下链接可查看对应的真机记录。</sub>

## 支持设备

| 设备与平台 | 设备指南 |
| --- | --- |
| [**Radxa Dragon Q8B**](./docs/radxa-q8b.md)<br>骁龙 8cx Gen 3（SC8280XP） | [技术规格](./docs/radxa-q8b.md#技术规格) · [支持状态](./docs/radxa-q8b.md#支持状态)<br><a name="独占-ufs" href="./docs/radxa-q8b.md#独占-ufs">UFS 线刷</a> · <a name="j3-nvme-系统盘" href="./docs/radxa-q8b.md#j3-nvme-系统盘">J3 NVMe 安装</a> |

安装前请按型号查看设备指南，核对已验证的系统盘、显示模式和外设。[硬件适配路线图](./docs/roadmap.html)

## 安装与更新

> **首装和整盘重装会清空所选磁盘。** 请先备份数据。已有同版系统，想保留账户和文件，请选「更新内核与驱动」或「修复同版启动分区」。

### 准备

- 按[支持设备](#支持设备)核对型号，准备对应的 `QcomMacos-Installer.pyz`。从源码开始时，先按[构建说明](#构建)生成安装器。
- 安装电脑需要 Python 3.9 或更高版本。Apple Silicon Mac 和 Linux（arm64、x86_64）支持 USB-C 线刷、有线网络安装和制作维护盘。随包的 Mac 版 `ipsw` 要求 macOS 27.2 或更高版本。
- Windows（arm64、x86_64）可准备系统、使用 UEFI TCP4 有线安装或制作维护盘。Windows 实体 U 盘写入仍待实测。

### 选择存储介质

在安装器所在目录打开终端，启动中文向导。

```sh
python3 -I -B QcomMacos-Installer.pyz
```

1. 选择「安装 macOS」，指定目标盘（`UFS` 或 `NVMe`），再选择传输方式。每次安装只写一块盘。
2. 选择从 Apple 获取系统，或导入本地文件。电脑会先准备并校验系统。
3. 按设备指南连接目标设备，核对向导显示的型号、磁盘和操作后确认写入。[USB-C 线刷](./docs/radxa-q8b.md#独占-ufs) · [有线网络安装](./docs/recovery.md#有线安装与更新)
4. 传输结束后保持供电。设备会自动创建 APFS 数据卷并重启。看到 Apple 设置助理后，创建首个管理员账户。

当前版本锁定 macOS 27.3（`26C5035r`）。单文件安装器已通过主机预演，从空缓存下载到新盘首次登录的完整流程仍待真机复测。[验证记录](./docs/milestones.md#installer-内置主机工具)

### 更新、修复与重置

以下以 UFS 为例。把子命令追加到 `python3 -I -B QcomMacos-Installer.pyz` 后即可预演。核对目标和数据影响后，在命令末尾加 `--yes` 执行写入。

| 操作 | 子命令 | 数据影响 |
| --- | --- | --- |
| 首装或重装 | `install --storage ufs --transport cable` | **重建目标盘分区，清空数据** |
| 同版更新内核和驱动 | `update --storage ufs --transport edl` | 只更新 EFI，保留系统、账户和文件 |
| 修复同版引导 | `repair --storage ufs --transport edl` | 只修复 EFI，保留系统、账户和文件 |
| 恢复出厂设置 | `reset --storage ufs --transport edl` | 保留单槽同版系统，下次启动时**清空账户和文件** |

### 获取和复用系统

安装器会复用同版缓存。首次在线安装从 Apple 的 `26C5035r` IPSW 读取约 13.92 GB。也可以在连接设备前单独准备系统。

```sh
python3 -I -B QcomMacos-Installer.pyz download
```

**安装后清理缓存**。使用本机缓存首装时，主机传输成功后会显示本次系统镜像的完整路径和大小（本版约 17.60 GB）。按回车保留，方便下次直接复用。输入 `y` 只删除这一份缓存。`--yes` 仅确认设备写入。非交互运行时自动保留缓存。手动指定的原始 IMG、IPSW 和 DMG 均由用户管理。

<details>
<summary>本地镜像、离线安装与缓存目录</summary>

| 来源 | 提前准备 | 首装或制作完整安装盘 |
| --- | --- | --- |
| Apple 同版 IPSW 的 HTTPS 地址 | `download --source URL` | `--source URL` |
| 本地 IPSW、三份已展开的 DMG 所在目录或原始 IMG | `download --source PATH` | `--media PATH` |

处理本地 IPSW 时，内置的 `ipsw` 可能需要联网展开两份 `.dmg.aea`。完全离线时使用已展开的[三份 DMG](./docs/radxa-q8b.md#构建输入)或同版原始镜像。制作完整 U 盘镜像另需约 18.34 GB 空间。

用 `QCOM_MACOS_CACHE_DIR` 指定缓存目录，或用 `download --output DIR` 单独指定本次保存位置。另存的 `macos-system-<完整SHA256>.img` 可通过 `--media` 复用。

| 平台 | 默认缓存目录 |
| --- | --- |
| macOS | `~/Library/Caches/QcomMacos` |
| Linux | `$XDG_CACHE_HOME/QcomMacos`，未设置 `XDG_CACHE_HOME` 时用 `~/.cache/QcomMacos` |
| Windows | `%LOCALAPPDATA%/QcomMacos` |

</details>

## 常见问题

**我的设备也用骁龙芯片，可以直接安装吗？**

先核对[支持设备](#支持设备)。即使采用同一款芯片，不同设备的固件、供电、显示接口和存储接线也可能不同。每款设备都需要匹配的板级配置和驱动。

**安装完还需要连接另一台电脑吗？**

设备从自己的系统盘启动。可以离线创建本地账户，之后用密码登录桌面。

**桌面能以 4K 分辨率输出吗？**

桌面显示实测为 1920 × 1080、60 Hz，4K 和 HDR 输出待验证。4K60 编解码测试使用 3840 × 2160 的视频，每种格式先编码 600 帧，再解码并核对画面。[测试方法](./docs/iris-video-codec.md)

**能用 U 盘离线安装吗？**

可以在向导中选择「制作恢复 U 盘或生成镜像」→「完整离线安装盘」。准备一只 32 GB 或更大的 U 盘，写入时会清空这只 U 盘。板端从维护盘启动，选 `3` 安装，制卷重启后再从同一 U 盘选 `8` 完成安装。这条路径已通过虚拟机测试，实体 U 盘冷启动待验证。[维护盘说明](./docs/recovery.md#制作和启动维护盘)

**写入中断或启动失败，怎么恢复？**

先查看板端提示和最后完成的步骤。维护盘菜单 `2` 可只读检查，`4` 可修复同版 EFI。常驻系统连续三次启动失败后，第四次开机会进入 Fastboot 救援。[中断恢复对照表](./docs/recovery.md#中断后如何恢复) · [启动救援](./docs/radxa-q8b.md#常驻系统的启动确认与救援)

## 工作原理

Qcom macOS 基于 UniXNU，为骁龙设备提供 XNU 内核补丁、驱动和安装工具。板级配置描述各款设备的硬件，驱动在启动时识别实际接入的外设。[设备配置](./board/board.toml) · [驱动分工](./RULES.md)

上电后，原厂 UEFI 加载 QcomMacosStart。它识别启动盘，再通过 DarwinBoot 启动 XNU。系统从同一块盘读取 macOS、挂载 APFS 数据卷，最后由 `launchd` 启动桌面服务。[启动流程](./docs/architecture.md#同一个-esp-如何选盘)

| 目录 | 内容 |
| --- | --- |
| [configs](./configs/) | 构建目标、启动方式和板级功能配置 |
| [board](./board/) | 芯片和设备描述、XNU 补丁、存储、图形、视频和网络驱动 |
| [firmware](./firmware/) | UEFI 启动器、Fastboot、安装接收器和 Recovery |
| [scripts](./scripts/) | [unixnu](./unixnu) 构建工具、安装向导、制盘和验证脚本 |
| [specs/tla](./specs/tla/README.md) | 启动、分区、恢复与设备交接的 TLA+ 模型 |

## 构建

在 **Apple Silicon Mac** 上准备 Xcode 27 和 iPhoneOS SDK、Python 3.13、Python 3.12（NativeMetal）、LLVM、LLD、Ninja、rustup、dtc、mtools 和 Docker。Mac 负责编译板级内核、签名和准备系统，Docker 负责编译 UEFI、构建救援环境和打包。[构建与发布架构](./docs/architecture.md)

在仓库根目录用 `./unixnu target list` 查看目标。以下以 `radxa-q8b-macos` 为例，先按[设备清单](./docs/radxa-q8b.md#构建输入)准备固件和三份系统原件。把命令中的 `../firmware` 和 `../system` 换成实际目录。

```sh
./unixnu target select radxa-q8b-macos
./unixnu prepare --firmware-dir ../firmware --system-dir ../system
./unixnu docker build
./unixnu build release --backend docker
./unixnu build verify-release --backend host
```

### 发布目录与系统内容

`./out/install/` 下有安装器 `QcomMacos-Installer.pyz`、发布清单 `release.json` 和校验和 `SHA256SUMS`。在源码目录运行 `./unixnu installer` 就能打开刚构建的向导。

安装器包含 EFI、Recovery、系统分片索引和[主机工具](./scripts/lib/installer_tool_sources.py)。安装电脑按需从 Apple 或本地原件组装 macOS。使用 `./unixnu build os-package` 可单独重新打包。[系统来源与缓存](#获取和复用系统)

<details>
<summary>选择组件、检查依赖和排查重建</summary>

| 目的 | 在仓库根目录运行 |
| --- | --- |
| 列出板型与构建目标 | `./unixnu target list`、`./unixnu components` |
| 保存板型与单盘偏好 | `./unixnu target select radxa-q8b-macos --storage nvme` |
| 查看当前配置 | `./unixnu target show` |
| 查看依赖和执行环境 | `./unixnu plan release --backend docker --json` |
| 检查固件重建原因 | `./unixnu why firmware --backend docker` |
| 预览完整命令 | `./unixnu build release --backend docker --dry-run` |
| 仅构建通用启动镜像 | `./unixnu build boot-image` |
| 验证源码和模型 | `./unixnu verify-repo --backend host`、`./unixnu verify-tla` |

`--target` 和 `--storage` 临时覆盖保存的设置。`why` 要沿用构建时的后端和输出目录。上游依赖发生变化时，重新执行构建命令，`[reuse]` 表示该组件已通过内容校验。更多命令见 `./unixnu --help` 和 `make help`。[工程分层规则](./RULES.md)

</details>

## 启动与发布

用 `./unixnu build qemu-storage-installer` 验证有线安装与维护，用 `./unixnu build qemu-boot-health --storage both` 验证两种系统盘的启动回执。[启动与发布记录](./docs/milestones.md#启动与发布) · [安装与恢复路线图](./docs/storage-roadmap.html)

<details>
<summary>Radxa Dragon Q8B 开发与调试</summary>

| 任务 | 设备指南 |
| --- | --- |
| 启动与救援 | <a name="qcommacos-usb-fastboot" href="./docs/radxa-q8b.md#qcommacos-usb-fastboot">USB Fastboot</a> · <a name="从-usb-临时启动-xnu" href="./docs/radxa-q8b.md#从-usb-临时启动-xnu">临时启动 XNU</a> · <a name="常驻系统的启动确认与救援" href="./docs/radxa-q8b.md#常驻系统的启动确认与救援">启动确认与救援</a> |
| 存储与验证 | <a name="独占-ufs-的-gpt-v3" href="./docs/radxa-q8b.md#独占-ufs-的-gpt-v3">UFS 分区表</a> · <a name="独占盘装机取证" href="./docs/radxa-q8b.md#独占盘装机取证">独占盘装机取证</a> · <a name="nvme-持续读写回归" href="./docs/radxa-q8b.md#nvme-持续读写回归">NVMe 持续读写</a> |

</details>

## 致谢

感谢 UniXNU、UniXNU-sheng、QcomIris、QcaBluetooth 和 WTLWireless 等项目的贡献者。依赖版本见[上游清单](./third_party/pins.json)。相关许可见 [UniXNU](./board/UNIXNU-LICENSE)、[ShengUfs](./board/drivers/ShengUfs/LICENSE)、[NvmeHost](./board/package/LICENSE.NvmeHost) 和 [Fastboot](./scripts/30-storage/fastboot-NOTICE.txt)。

README 版式参考 [yzddmr6/oneplus13-macos](https://github.com/yzddmr6/oneplus13-macos)。
