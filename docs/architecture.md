# Q8B 构建与发布架构

[unixnu](../unixnu) 是 Q8B 的 Python 构建入口，借鉴 flange 的选板、组件图、内容核验和暂存发布方式。每次调用确定一份目标配置，展开一张有向无环图。`./unixnu plan`、`./unixnu why`、`./unixnu build --dry-run` 和实际构建共用同一份配方。用 `./unixnu plan --backend docker --json` 查看正式产品的命令、依赖、输入和输出。

## 从目标到交付件

**独立维护链路。** [启动与恢复](./recovery.md)用 [构建图](../scripts/lib/build_plan.py)组合相互独立的 UEFI 维护入口、系统内容读取器和板端制卷环境。离线发布先完全展开系统并生成同版摘要索引。最小联网介质仅含接收端。修复盘携带索引与启动镜像。完整安装盘增加 System 和临时 RAM 运行环境，按选中命名空间的实际几何创建个人卷。RAM 工作区与用户分区分别由 NativeRamBlock 和 NativeUfsData 管理。

[跨重启事务](../board/package/Q8BRecoveryTransaction.h)占用 System 保护区最后一页。固件先确认来源与目标分离，检查完整介质和目标指纹后执行准备。独立内核验证安装代号、控制器、命名空间、双 GPT 原状和边界。制卷工具完成只读复核且设备封闭后，内核发布绑定新容器头的回执。重启后由 [Recovery](../firmware/recovery/media.c) 验证回执并发布 EFI 和分区表。普通内核不编译制卷授权入口。

- [命令行](../scripts/lib/build_cli.py) 基于脚本位置定位仓库。`target select [NAME] [--storage ufs|nvme]` 通过[配置校验](../scripts/lib/board_config.py)后原子保存板型和单盘偏好。原有单行记录默认使用 UFS。选板和存储可各自修改，`--target` 与 `--storage` 临时覆盖选择。`target show --json` 提供 `config`、`settings` 和 `storage`。
- [Make 入口](../mk/build.mk) 把整组目标交给[参数适配器](../scripts/00-env/build.py)，将 `Q8B_STORAGE`、`BUILD_TARGETS`、`BUILD_FORMAT`、`FLASH_ARGS` 和 `make -n` 转换成相同的 Python 调用。[安装参数](../scripts/lib/install_options.py)校验通道和目标组合。`unixnu install` 和 `unixnu update` 只从本次命令行接收写入许可和设备参数，默认本地预演。
- [组件计划](../scripts/lib/build_plan.py) 让 `release`、`os-release`、`ufs-release` 和 `nvme-release` 共用 [radxa-q8b-macos](../configs/radxa-q8b-macos_defconfig) 的正式构建图。设备操作选择一种介质。板型声明的外设能力随同一份 EFI 交付。
- [执行器](../scripts/lib/build_runner.py) 按组件选择宿主或本地 Docker 镜像。Mac 负责需要 Xcode、签名与 APFS 的步骤。Docker 使用本次解析到的镜像 ID。缺少 Linux ARM64 交叉编译器的 Mac 也会在容器内构建 USB 救援程序。
- [任务图](../scripts/lib/build_graph.py) 展开依赖、去重并核验每项产物。共享工作树的构建请求按项目锁串行执行，组件内部可并行编译。Make 同时指定发布与设备操作时，设备操作排在本次构建和验证之后。

仓库根的 `unixnu` 负责整套 Q8B 工程。[内核配方](../scripts/20-kernel/kernel-workspace.sh) 在专用 Python 环境中按路径调用 `./third_party/UniXNU/unixnu`。两个入口各自定位模块，加载 [Shell 集成](../envsetup.sh) 后仍使用固定的上游工具。

首次检出按[构建说明](../README.md#构建)执行 [prepare](../scripts/00-env/prepare_release.py)。准备命令核对原件、获取依赖、编译 DarwinBoot，创建供 Recovery 在 RAM 中运行的工作卷。准备和构建共用工作区写锁。

```mermaid
flowchart TD
    A[板级资源与硬件驱动] --> B[通用 esp.img]
    S[SHNGROOT] --> U[完整安装盘与 SYSTEM.IDX]
    B --> U
    R[恢复内核和 APFS 工具] --> U
    R --> F[qcom_macos-reset_data.efi]
    U --> F
    B --> D[同版 EFI 修复盘]
    U --> D
    T[UEFI TCP4 接收器] --> N[最小联网盘]
    T --> K[通用安装包]
    S --> X[可复用的 XZ]
    X --> K
    B --> K
    F --> K
    N --> K
    D --> K
```

完整发布时，[打包器](../scripts/30-storage/build-storage-kit.py)核对 System、EFI、板型及版本信息，将制盘工具和[三种 USB 镜像](./recovery.md#制作和启动维护盘)的文件名、大小及摘要写入安装包的 `release.json`。`qcom_macos-radxa_q8b-installer.zip` 内含正式 EFI、首装差异、2,099 项摘要和分帧索引。完整系统单独交付，更新或修复只需要 ZIP。只交付主机安装器时，`os-package` 可直接从原始 System 生成制卷入口。

## 同一个 ESP 如何选盘

1. [制镜像](../scripts/lib/mk_esp_image.py)在通用 FAT 副本的 `BOOT_ARGS.TXT` 写入唯一的 `q8b-disk=auto`，同时核验两种驱动、加载器能力和救援文件。`esp.json` 的 `storage` 记录自动选择、原生 APFS 和内核摘要。
2. [Q8BStart](../firmware/loader/q8b_start.c) 从加载当前 ESP 的 UEFI 设备句柄出发。[父盘校验](../firmware/loader/boot_log_reader.h)检查完整路径、唯一父盘、主备 GPT 和同盘日志。路径冲突、错误的命名空间和损坏的布局进入救援。
3. UFS 交权前移除自动选择器。NVMe 原位替换成 `q8b-nvme=1`，传递经核验的 NSID、时钟采样与启动代号。两条路径只改内存中的参数。[XNU 存储入口](../board/drivers/ShengUfs/NativeUfs.cpp)据此接管启动盘。
4. `./unixnu build qemu-boot-health --storage both --backend docker` 在固定布局虚拟盘和六种 NVMe 几何上使用同一份 ESP，复核静态文件、动态交权与回执。双盘用例同时挂载相同分区 GUID 和 ESP 的两块盘，交换 UEFI 启动优先级，逐次核对另一块盘的 ESP 和日志头摘要。旧版静态 UFS 和显式 NVMe 交付件仍可分别核验。

两种介质共用同一份 EFI。Q8BStart 从实际父盘获取启动所需的身份与分区边界。USB Fastboot 负责文件救援和线刷阶段的 System 写入，UEFI TCP4 安装使用 `54572`。旧 TCP Fastboot 服务使用 `5554`。

## 原生 APFS Data

UFS 和 NVMe 共用 GPT v3，`macos-data` 使用标准 APFS 类型。实际盘大小、扇区大小来自[设备探测](../scripts/lib/storage_geometry.py)。分区边界按 MiB 向下取整，备 GPT 表头使用物理末扇区。分区第一个块就是 APFS 容器首块。

1. [首装交接](../scripts/lib/install_boot.py)在构建机用 mtools 生成 FAT 差异。用户运行 ZIP 时用 Python 将差异应用到 EFI 临时副本。直接安装包含 `CABLE.RDY`，线刷包含 `CABLE.IDX` 和本次会话标识。
2. [Recovery](../firmware/recovery/media.c) 从目标 ESP 启动，绑定控制器、几何和系统版本。事务页位于 System 隔离带的最后 4 KiB。板端恢复内核运行 `newfs_apfs` 和模板恢复，复核新卷并提交 READY。
3. 线刷、EDL 与 TCP4 重启后从同盘自动完成 Finish。外置离线安装盘重新进入维护菜单选 `8`。已消费的标记只允许完成清理。
4. 正式系统传递 `q8b-apfs=1`。[存储入口](../board/package/SourceStorage.cpp) 按当前启动盘路径挂载 [Data](../board/drivers/ShengUfs/NativeUfsData.h)。设置助理在板端创建账户。旧 RAM 试验和双系统开发的逻辑卷另见 [Data 工具](./persistent-data-boot.md)。

## UFS 与 NVMe 有线安装

J3 和 UFS LUN 0 由同一份 `qcom_macos-installer.efi` 接收。旧 `Q8BNvmeInstall.efi` 的 V1 命令限定于历史 J3 套件。

1. [固件](../firmware/installer/nvme_install.c) 按 `ufs` 或 `nvme` 选择整盘。目标身份绑定介质、设备路径、盘标识、原生扇区及 GPT 现状。Shell 和图形入口展示 `--disk SIZE:COUNT:FINGERPRINT`。
2. [安装计划](../scripts/lib/storage_plan.py) 使用 `Q8BINS02`。72 字节头记录操作、记录数、提交边界、实际扇区大小和数量、介质、布局版本与指纹。每条 48 字节记录包含原生 LBA、长度、操作及 SHA-256。
3. [TCP4](../scripts/lib/storage_tcp.py) 传递计划与按需请求的 8 MiB 分片。[固件校验器](../firmware/installer/nvme_plan.h) 复算布局，验证身份和范围。主机最终确认后，接收器独立完成 EFI 写回，并按首装计划发布备 GPT 和主 GPT。
4. [EDL 执行器](../scripts/lib/storage_edl.py) 使用同一计划，按连续原生 LBA 合并 Firehose 传输。更新和修复核对 GPT、制卷状态、完整 System 和 Data 首块，唯一写区为 EFI。线刷由 EDL 准备引导文件和 GPT，再由同盘 USB Fastboot 写入 System。

固件接口依据 [UEFI 2.11 Block I/O](https://uefi.org/specs/UEFI/2.11/13_Protocols_Media_Access.html) 和 [TCP4](https://uefi.org/specs/UEFI/2.11/28_Network_Protocols_TCP_IP_and_Configuration.html)。[模型与故障路径](../specs/tla/README.md#统一安装更新与同版修复)覆盖发布前中断、设备变化和写入失败。

## 缓存与恢复

每个组件在 `./build/receipts/` 保存成功记录。输入包含配方参数、相关源码与补丁、工具环境和上游实际产物。文件树摘要覆盖相对名称、节点类型、权限、链接指向及内容。跨次构建重新读取文件计算摘要。预先下载的源码版本由 [pins.json](../third_party/pins.json) 固定。`doctor` 只读核对检出与子模块，`fetch` 在锁内准备缺失输入。XNU 所需补充头和索引存放在 `./dl/q8b-xnu-headers/`，可从这些输入创建全新内核工作树。

组件输入和必需产物都匹配时显示 `[reuse]`。输入、产物或成功记录发生变化时，重新执行对应配方。上游重建生成相同字节和权限时，下游可以继续复用。构建结束再检查输入和依赖，发生并发修改时停止发布成功记录。预览重建原因时 `recheck after` 表示需要等待上游结果。

核对两次独立构建时，先比较 SHNGROOT 全镜像与 XZ 的 SHA-256。DarwinBoot 的调试信息包含构建目录，重新制卷会改变首装镜像的 UUID，UniXNU 在生成 ADT 时为 `chosen/random-seed` 读取 256 字节新随机数。ESP 和 ZIP 摘要会随之变化。用本次发布的清单和 `./unixnu build verify-release` 核对对应组件。需要分发完全相同的包时，复用同一份已核验的交付目录。

[发布工具](../scripts/lib/artifact_publish.py) 在目标文件系统内准备候选文件。独占目录支持原子交换时整组切换。共享目录、挂载点和缺少交换支持的文件系统按文件切换，最后提交清单，异常时逆序恢复。回滚受阻时保留恢复目录并打印路径。安装包与按根镜像摘要命名的 XZ 分开管理，重复打包会复核并复用匹配的介质。

`Q8B_OUT_DIR` 指定交付根目录，`OS_INSTALL_DIR` 指定安装器目录。各输出根目录共享编译工作树。图形、无线和视频内核共用一份 Adreno 工作树，一次构建选择其中一种内核。独立 RAM 试验、台架调度和串口工具沿用各自的专用入口。

## 桌面图形与差量引导

宿主工具链使用选定系统的 ABI 数据构建板级图形与输入驱动，并签署本地渲染服务。Docker 负责载荷、差量压缩、启动器和刷机包。独立 ESP 直接携带完整内核。双系统开发 ESP 余量有限，QFD3 以 256 KiB 为单位从只读基线选择对应块，适应链接时的代码移位。偏移表只描述内核，其他段保留原文。加载器也支持按首尾对齐的旧 QFD2。还原后按完整 QFB2 内容核对 CRC32。目标、诊断和回读格式见 [桌面图形会话与快照构建诊断](./desktop-graphics-session.md)。

## 原生 GPU 与 DPU 直扫显示

`GPU_MODE=4` 选择 Adreno 690。WindowServer 合成的线性 BGRA 面交给 Q8B 显示驱动，经 Apps SMMU 的 CB4 映射到 VIG2。同步模式 `DPU_MODE=2` 在提交线程等候换面。异步模式 `DPU_MODE=3` 保留一笔在途请求，INTF6 的硬件中断唤醒 IOMFB 工作循环。驱动复核锁存、归还旧面后完成请求。两种模式的构建目录和发布目录各有独立后缀。

限时 RAM 桌面可加 `AQUA_MOTION=1`，运行签名的 Aqua 动画并回读硬件记录。常驻包使用初装卷和生产组件。见[板级时序和实测方法](./adreno-metal-display.md#硬件-vblank-与异步翻页)与[形式化规约](../specs/tla/README.md#dpu-硬件-vblank-与异步翻页)。

## 归档 UFS 刷机包

`edl-bundle` 保留旧版 XML 工具链，容量取自[旧版布局样本](../scripts/lib/legacy_ufs.py)。曾交付的 V1 ZIP 使用其包内的固定分区表、预制卷和独立脚本。正式 `release` 通过 [storage_kit](../scripts/lib/storage_kit.py) 在部署时获取设备几何。
