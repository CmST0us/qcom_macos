# QcomMacos 构建与发布架构

[unixnu](../unixnu) 是 QcomMacos 的 Python 构建入口，借鉴 flange 的选板、组件图、内容核验和暂存发布方式。每次调用确定一份目标配置，展开一张有向无环图。`./unixnu plan`、`./unixnu why`、`./unixnu build --dry-run` 和实际构建共用同一份配方。用 `./unixnu plan --backend docker --json` 查看正式产品的命令、依赖、输入和输出。

## 从目标到交付件

`./unixnu build release` 和 `./unixnu build os-package` 默认只在 `./out/install/` 发布 `QcomMacos-Installer.pyz`、`release.json` 和 `SHA256SUMS`。构建机用同版物料制作内核、板端启动与恢复环境及系统分片索引。安装主机在空盘首装或制作完整安装盘时按需获取 macOS 系统本体。[启动与恢复](./recovery.md)介绍三种维护盘的用途。

[跨重启事务](../board/package/QcomMacosRecoveryTransaction.h)占用 System 保护区最后一页。固件先确认来源与目标分离，检查完整介质和目标指纹后执行准备。独立内核验证安装代号、控制器、命名空间、双 GPT 原状和边界。制卷工具完成只读复核且设备封闭后，内核发布绑定新容器头的回执。重启后由 [Recovery](../firmware/recovery/media.c) 验证回执并发布 EFI 和分区表。普通内核不编译制卷授权入口。

- [命令行](../scripts/lib/build_cli.py) 基于脚本位置定位仓库。`target select [NAME] [--storage ufs|nvme]` 通过[配置校验](../scripts/lib/board_config.py)后原子保存板型和单盘偏好。选板和存储可各自修改，`--target` 与 `--storage` 临时覆盖选择。`target show --json` 提供 `config`、`settings` 和 `storage`。
- [Make 入口](../mk/build.mk) 把整组目标交给[参数适配器](../scripts/00-env/build.py)，将 `QCOM_MACOS_STORAGE`、`BUILD_TARGETS`、`BUILD_FORMAT`、`FLASH_ARGS` 和 `make -n` 转换成相同的 Python 调用。[安装参数](../scripts/lib/install_options.py)校验通道和目标组合。`unixnu install` 和 `unixnu update` 只从本次命令行接收写入许可和设备参数，默认本地预演。
- [组件计划](../scripts/lib/build_plan.py) 为 `release` 和 `os-package` 展开 [radxa-q8b-macos](../configs/radxa-q8b-macos_defconfig) 的正式构建图。设备操作选择一种介质。板型声明的外设能力随同一份 EFI 交付。
- [执行器](../scripts/lib/build_runner.py) 按组件选择宿主或本地 Docker 镜像。Mac 负责需要 Xcode、签名与 APFS 的步骤。Docker 使用本次解析到的镜像 ID。缺少 Linux ARM64 交叉编译器的 Mac 也会在容器内构建 USB 救援程序。
- [任务图](../scripts/lib/build_graph.py) 展开依赖、去重并核验每项产物。共享工作树的构建请求按项目锁串行执行，组件内部可并行编译。Make 同时指定发布与设备操作时，设备操作排在本次构建和验证之后。

仓库根的 `unixnu` 负责整套 QcomMacos 工程。[内核配方](../scripts/20-kernel/kernel-workspace.sh) 在专用 Python 环境中按路径调用 `./third_party/UniXNU/unixnu`。两个入口各自定位模块，加载 [Shell 集成](../envsetup.sh) 后仍使用固定的上游工具。

首次检出按[构建说明](../README.md#构建)执行 [prepare](../scripts/00-env/prepare_release.py)。准备命令核对原件、获取依赖、编译 DarwinBoot，创建供 Recovery 在 RAM 中运行的工作卷。准备和构建共用工作区写锁。

```mermaid
flowchart TD
    subgraph build["开发电脑 · 源码仓库"]
    C["./unixnu build release"] --> A
    C --> S
    A[RadxaQ8B 板型和驱动] --> B[通用 esp.img]
    S["构建机 userdata-root.img<br/>三份镜像及卷校验表"] -->|分片摘要| I[SYSTEM.IDX]
    I --> F[含恢复内核和制卷工具的重置 EFI]
    B --> H[首装 FAT 差异与重置工具区段表]
    F --> H
    H --> K["主机应用 QcomMacos-Installer.pyz"]
    B --> K
    I --> K
    T[UEFI TCP4 接收器和 Recovery 菜单] --> K
    K --> L["发布清单 release.json 与 SHA256SUMS"]
    end
    subgraph host["安装电脑 · 同一个 Installer"]
    W["./unixnu installer"] -->|转发参数| E
    CLI["./unixnu install"] -->|补全目标和通道| E
    PY["python3 -I -B QcomMacos-Installer.pyz"] --> E
    E["运行 .pyz 中的 storage_kit.main()"]
    E -->|准备系统| X
    O[Apple 官方 IPSW 或本地 IPSW、DMG 目录、原始 IMG] --> X[安装主机准备并校验 System]
    E --> P[主机安装与维护]
    E --> U[USB 介质生成和写入]
    X -->|空盘首装| P
    X -->|仅完整安装盘| U
    end
    K -->|交付独立应用| PY
    subgraph device["Radxa Q8B"]
    P --> D[UFS 或 NVMe]
    U --> D
    D -->|首装| R[板端 Recovery]
    R -->|在 macos-data 上创建| V[个人 APFS Data]
    V --> A1[设置助理创建首个账户]
    end
```

开发者修改安装器源码后用 `./unixnu build os-package` 重新打包。`./unixnu installer` 把后续参数原样传给已构建的应用。`./unixnu install` 根据目标配置解析存储介质和传输方式，再调用应用的 `install` 子命令。独立运行的应用从内置清单读取系统来源，并按安装电脑的系统和 CPU 架构选择主机工具。

[打包器](../scripts/30-storage/build-storage-kit.py)将通用 ESP、首装差异、板端恢复组件、制盘程序和 `SYSTEM.IDX` 封装到单文件 Python 应用。内置清单绑定板型、传输通道、启动组件、系统版本和摘要。在应用所在目录运行 `python3 -I -B QcomMacos-Installer.pyz` 打开[中文向导](../scripts/lib/installer_ui.py)，选择在线或本地来源。向导和命令行共用[主机入口](../scripts/lib/storage_kit.py)。

**主机工具。** [构建输入](../scripts/lib/installer_tool_sources.py)锁定 `blacktop/ipsw` 和 `meator/android-tools-static` 的发行件与 SHA-256。`installer-tools` 把下载原件缓存在 `docker/vendor/installer-tools/`。打包器提取各平台需要的程序和许可，发布清单记录工具版本和文件摘要。`.pyz`、清单和校验和合计上限为 500,000,000 字节。

[安装器](../scripts/lib/installer_tools.py)在操作首次需要时将对应主机程序解到本次临时目录，核对摘要后按绝对路径启动，任务退出时清理。`ipsw` 随包提供 Apple Silicon Mac 版和 Linux、Windows 的 arm64 与 x86_64 版。含 USB-C 线刷的发行物随附 macOS 通用和 Linux 双架构 `fastboot`。首次写入前确认客户端能启动，重连继续使用同一文件。使用缓存、DMG 目录或原始 IMG 时直接处理系统镜像。

**系统身份。** 构建目标 `userdata` 将 OS、SystemOS、App 三份镜像及对应的卷校验表[组装为 SHNGROOT v2](../scripts/lib/shngroot.py)。原始 `userdata-root.img` 对应 `macos-system`。整镜像 SHA-256 标识系统版本，`SYSTEM.IDX` 记录 2,099 个分片的摘要。板端 Recovery 在独立的 `macos-data` 分区创建个人 APFS Data，RAM 工作区和用户分区分别由 NativeRamBlock 和 NativeUfsData 管理。

**系统来源。** `download` 默认从锁定的 UniXNU profile 取得 Apple `26C5035r` IPSW 地址，通过 [HTTP Range](../scripts/lib/installer_ipsw.py) 读取三个系统成员，合计约 13.92 GB。在线和本地 IPSW 都通过内置 `ipsw` 展开两份 `.dmg.aea`，此步可能联网。完全离线可直接提供三份已展开 DMG 所在目录或原始镜像。`--source apple` 选择锁定的恢复包。`--source URL`、构建参数 `--system-url URL` 和运行时环境变量 `QCOM_MACOS_SYSTEM_URL` 只接受同版 Apple 官方 IPSW 的 HTTPS 地址。

[主机安装器](../scripts/lib/installer_system.py)将组装好的系统校验后缓存为 `macos-system-<完整SHA256>.img`。首装和制盘可用 `--media LOCAL` 指定本地 IPSW、三份已展开 DMG 所在目录或同版原始 IMG。用 `QCOM_MACOS_CACHE_DIR` 选择缓存位置，或为 `download` 单次指定 `--output DIR`。各平台默认路径和参数见[获取和复用系统](../README.md#获取和复用系统)。命令行预演不联网、不写盘。新板通过 USB-C 或 EDL 首装时，向导在主机准备好系统后才提示进入 9008。EDL 首装也可选 `--source installed`，只复用目标盘上完全匹配的 System。

板端重置 EFI 已存在于首装 FAT 差异中。[区段表](../scripts/lib/install_boot.py)描述其 FAT 链的逻辑顺序，按需从正式 ESP 与差异层恢复文件并校验摘要。[制盘模块](../scripts/lib/installer_media.py)直接读取其中的恢复内核和工作卷，复用开发构建的[镜像生成器](../scripts/lib/recovery_media.py)。完整盘携带 System 和 RAM 恢复环境，修复盘携带分片索引和正式启动文件，联网盘提供维护菜单和接收器。制作后两种盘、导出 EFI 工具及同版更新、修复、重置均无需下载系统。

通用产品命名为 `QcomMacos`，板型命名为 `RadxaQ8B`。源码按语言约定使用 `qcom_macos`、`QCOM_MACOS` 和 `radxa_q8b`、`RADXA_Q8B`。选板使用 `radxa-q8b-macos`。发行物名称由 [release_names.py](../scripts/lib/release_names.py) 定义。板端协议使用 `EFI/Q8B` 路径、Fastboot 命令、内核启动参数和磁盘魔数。

## 同一个 ESP 如何选盘

1. [制镜像](../scripts/lib/mk_esp_image.py)在通用 FAT 副本的 `BOOT_ARGS.TXT` 写入唯一的 `q8b-disk=auto`，同时核验两种驱动、加载器能力和救援文件。`esp.json` 的 `storage` 记录自动选择、原生 APFS 和内核摘要。
2. [QcomMacosStart](../firmware/loader/qcom_macos_start.c) 从加载当前 ESP 的 UEFI 设备句柄出发。[父盘校验](../firmware/loader/boot_log_reader.h)检查完整路径、唯一父盘、主备 GPT 和同盘日志。路径冲突、错误的命名空间和损坏的布局进入救援。
3. UFS 交权前移除自动选择器，NVMe 原位替换成 `q8b-nvme=1`。[普通启动器](../firmware/loader/qcom_macos_start.c)和[双槽启动器](../firmware/loader/slot_payload.c)为两种介质传递可用的 UEFI 时钟样本，NVMe 再附带命名空间编号，最后追加启动代号。[内核时钟](../board/package/BootLog.c)在初始化日历前用物理计数器补偿交接耗时。固件时间不可用时沿用平台时间下限，联网后由系统校时。[存储入口](../board/drivers/ShengUfs/NativeUfs.cpp)独立接管启动盘。
4. `./unixnu build qemu-boot-health --storage both --backend docker` 在固定布局虚拟盘和六种 NVMe 几何上使用同一份 ESP，复核静态文件、动态交权与回执。双盘用例同时挂载相同分区 GUID 和 ESP 的两块盘，交换 UEFI 启动优先级，逐次核对另一块盘的 ESP 和日志头摘要。

两种介质共用同一份 EFI。QcomMacosStart 从实际父盘获取启动所需的身份与分区边界。USB Fastboot 负责文件救援和线刷阶段的 System 写入，UEFI TCP4 安装使用 `54572`。TCP Fastboot 服务使用 `5554`。

## 原生 APFS Data

UFS 和 NVMe 共用 GPT v3，`macos-data` 使用标准 APFS 类型。实际盘大小、扇区大小来自[设备探测](../scripts/lib/storage_geometry.py)。分区边界按 MiB 向下取整，备 GPT 表头使用物理末扇区。分区第一个块就是 APFS 容器首块。

1. [首装交接](../scripts/lib/install_boot.py)在构建机用 mtools 生成 FAT 差异。主机安装器将差异应用到 EFI 临时副本。直接安装包含 `CABLE.RDY`，线刷包含 `CABLE.IDX` 和本次会话标识。
2. [Recovery](../firmware/recovery/media.c) 从目标 ESP 启动，绑定控制器、几何和系统版本。事务页位于 System 隔离带的最后 4 KiB。板端恢复内核运行 `newfs_apfs` 和模板恢复，复核新卷并提交 READY。
3. 线刷、EDL 与 TCP4 重启后从同盘自动完成 Finish。外置离线安装盘重新进入维护菜单选 `8`。已消费的标记只允许完成清理。
4. 正式系统传递 `q8b-apfs=1`。[存储入口](../board/package/SourceStorage.cpp) 按当前启动盘路径挂载 [Data](../board/drivers/ShengUfs/NativeUfsData.h)。设置助理在板端创建账户。RAM 试验和双系统开发的逻辑卷另见 [Data 工具](./persistent-data-boot.md)。

## UFS 与 NVMe 有线安装

J3 和 UFS LUN 0 由同一份 `QcomMacos-Installer.efi` 接收。

1. [固件](../firmware/installer/nvme_install.c) 按 `ufs` 或 `nvme` 选择整盘。目标身份绑定介质、设备路径、盘标识、原生扇区及 GPT 现状。Shell 和图形入口展示 `--disk SIZE:COUNT:FINGERPRINT`。
2. [安装计划](../scripts/lib/storage_plan.py) 使用 `Q8BINS02`。72 字节头记录操作、记录数、提交边界、实际扇区大小和数量、介质、布局版本与指纹。每条 48 字节记录包含原生 LBA、长度、操作及 SHA-256。
3. [TCP4](../scripts/lib/storage_tcp.py) 传递计划与按需请求的 8 MiB 分片。[固件校验器](../firmware/installer/nvme_plan.h) 复算布局，验证身份和范围。主机最终确认后，接收器独立完成 EFI 写回，并按首装计划发布备 GPT 和主 GPT。
4. [EDL 执行器](../scripts/lib/storage_edl.py) 使用同一计划，按连续原生 LBA 合并 Firehose 传输。更新和修复核对 GPT、制卷状态、完整 System 和 Data 首块，唯一写区为 EFI。线刷由 EDL 准备引导文件和 GPT，再由同盘 USB Fastboot 写入 System。

固件接口依据 [UEFI 2.11 Block I/O](https://uefi.org/specs/UEFI/2.11/13_Protocols_Media_Access.html) 和 [TCP4](https://uefi.org/specs/UEFI/2.11/28_Network_Protocols_TCP_IP_and_Configuration.html)。[模型与故障路径](../specs/tla/README.md#统一安装更新与同版修复)覆盖发布前中断、设备变化和写入失败。

## 缓存与恢复

每个组件在 `./build/receipts/` 保存成功记录。输入包含配方参数、相关源码与补丁、工具环境和上游实际产物。文件树摘要覆盖相对名称、节点类型、权限、链接指向及内容。跨次构建重新读取文件计算摘要。预先下载的源码版本由 [pins.json](../third_party/pins.json) 固定。`doctor` 只读核对检出与子模块，`fetch` 在锁内准备缺失输入。XNU 所需补充头和索引存放在 `./dl/q8b-xnu-headers/`，可从这些输入创建全新内核工作树。

组件输入和必需产物都匹配时显示 `[reuse]`。输入、产物或成功记录发生变化时，重新执行对应配方。上游重建生成相同字节和权限时，下游可以继续复用。构建结束再检查输入和依赖，发生并发修改时停止发布成功记录。预览重建原因时 `recheck after` 表示需要等待上游结果。

核对两次独立构建时，比较 `userdata-root.img` 和内置 `SYSTEM.IDX` 各自的摘要。DarwinBoot 的调试信息包含构建目录，重新制卷会改变首装镜像的 UUID，UniXNU 在生成 ADT 时为 `chosen/random-seed` 读取 256 字节新随机数。ESP 和 `.pyz` 的 SHA-256 会随之变化。用本次发布的清单和 `./unixnu build verify-release` 核对对应组件。需要分发完全相同的包时，复用同一份已核验的交付目录。

[发布工具](../scripts/lib/artifact_publish.py) 在目标文件系统内准备候选文件。独占目录支持原子交换时整组切换。共享目录、挂载点和缺少交换支持的文件系统按文件切换，最后提交清单，异常时逆序恢复。恢复受阻时保留恢复目录并打印路径。

`QCOM_MACOS_OUT_DIR` 指定交付根目录，`OS_INSTALL_DIR` 指定安装器目录。各输出根目录共享编译工作树。图形、无线和视频内核共用一份 Adreno 工作树，一次构建选择其中一种内核。独立 RAM 试验、台架调度和串口工具沿用各自的专用入口。

## 桌面图形与差量引导

宿主工具链使用选定系统的 ABI 数据构建板级图形与输入驱动，并签署本地渲染服务。Docker 负责载荷、差量压缩、启动器和刷机包。独立 ESP 直接携带完整内核。双系统开发 ESP 余量有限，QFD3 以 256 KiB 为单位从只读基线选择对应块，适应链接时的代码移位。偏移表只描述内核，其他段保留原文。还原后按完整 QFB2 内容核对 CRC32。目标、诊断和回读格式见 [桌面图形会话与快照构建诊断](./desktop-graphics-session.md)。

## 原生 GPU 与 DPU 直扫显示

`GPU_MODE=4` 选择 Adreno 690。WindowServer 合成的线性 BGRA 面交给 Q8B 显示驱动，经 Apps SMMU 的 CB4 映射到 VIG2。同步模式 `DPU_MODE=2` 在提交线程等候换面。异步模式 `DPU_MODE=3` 保留一笔在途请求，INTF6 的硬件中断唤醒 IOMFB 工作循环。驱动复核锁存、归还旧面后完成请求。两种模式的构建目录和发布目录各有独立后缀。

限时 RAM 桌面可加 `AQUA_MOTION=1`，运行签名的 Aqua 动画并回读硬件记录。常驻包使用初装卷和生产组件。见[板级时序和实测方法](./adreno-metal-display.md#硬件-vblank-与异步翻页)与[形式化规约](../specs/tla/README.md#dpu-硬件-vblank-与异步翻页)。
