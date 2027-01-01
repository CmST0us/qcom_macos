# Q8B 构建与发布架构

[unixnu](../unixnu) 是 Q8B 的 Python 构建入口，借鉴 flange 的选板、组件图、内容核验和暂存发布方式。每次调用确定一份目标配置，展开一张有向无环图。`./unixnu plan`、`./unixnu why`、`./unixnu build --dry-run` 和实际构建共用同一份配方。用 `./unixnu plan --backend docker --json` 查看正式产品的命令、依赖、输入和输出。

## 从目标到交付件

**独立维护链路。** [启动与恢复](./recovery.md)用 [构建图](../scripts/lib/build_plan.py)组合相互独立的 UEFI 维护入口、系统内容读取器和板端制卷环境。离线发布先完全展开系统并生成同版摘要索引。最小联网介质仅含接收端。修复盘携带索引与启动镜像。完整安装盘增加 System 和临时 RAM 运行环境，按选中命名空间的实际几何创建个人卷。RAM 工作区与用户分区分别由 NativeRamBlock 和 NativeUfsData 管理。

[跨重启事务](../board/package/Q8BRecoveryTransaction.h)占用 System 保护区最后一页。固件先确认来源与目标分离，检查完整介质和目标指纹后执行准备。独立内核验证安装代号、控制器、命名空间、双 GPT 原状和边界。制卷工具完成只读复核且设备封闭后，内核发布绑定新容器头的回执。重启后由 [Recovery](../firmware/recovery/media.c) 验证回执并发布 EFI 和分区表。普通内核不编译制卷授权入口。

- [命令行](../scripts/lib/build_cli.py) 基于脚本位置定位仓库。`target select [NAME] [--storage ufs|nvme]` 通过[配置校验](../scripts/lib/board_config.py)后原子保存板型和单盘偏好。原有单行记录默认使用 UFS。选板和存储可各自修改，`--target` 与 `--storage` 临时覆盖选择。`target show --json` 提供 `config`、`settings` 和 `storage`。
- [Make 入口](../mk/build.mk) 把整组目标交给[参数适配器](../scripts/00-env/build.py)，将 `Q8B_STORAGE`、`BUILD_TARGETS`、`BUILD_FORMAT`、`FLASH_ARGS` 和 `make -n` 转换成相同的 Python 调用。[安装参数](../scripts/lib/install_options.py)校验通道和目标组合。`unixnu install` 和 `unixnu update` 只从本次命令行接收写入许可和设备参数，默认本地预演。
- [组件计划](../scripts/lib/build_plan.py) 将 `os-release`、`verify-release`、`commissioning-esp` 和 `qemu-boot-health` 展开到所选介质，`both` 合并两条依赖链。设备操作只允许一种介质。正式板型统一为 [q8b_macos27_adreno](../configs/q8b_macos27_adreno_defconfig)，UFS 打包时由 `ufs_config` 补入固定 LUN 0 几何，J3 安装时由 SSD 实际容量和逻辑扇区得出布局。
- [执行器](../scripts/lib/build_runner.py) 按组件选择宿主或本地 Docker 镜像。Mac 负责需要 Xcode、签名与 APFS 的步骤。Docker 使用本次解析到的镜像 ID。缺少 Linux ARM64 交叉编译器的 Mac 也会在容器内构建 USB 救援程序。
- [任务图](../scripts/lib/build_graph.py) 展开依赖、去重并核验每项产物。共享工作树的构建请求按项目锁串行执行，组件内部可并行编译。Make 同时指定发布与设备操作时，设备操作排在本次构建和验证之后。

仓库根的 `unixnu` 负责整套 Q8B 工程。[内核配方](../scripts/20-kernel/kernel-workspace.sh) 在专用 Python 环境中按路径调用 `./third_party/UniXNU/unixnu`。两个入口各自定位模块，加载 [Shell 集成](../envsetup.sh) 后仍使用固定的上游工具。

首次检出按 [构建说明](../README.md#构建)执行 [prepare](../scripts/00-env/prepare_release.py)。准备和构建共用工作区写锁。准备命令按源码清单和 [板级锁](../board/unixnu.lock) 获取依赖，核对原件与工具包，使用锁定的 Mu BaseTools 编译 DarwinBoot。进入构建图时，原件与依赖均可计算摘要。独立的 `apfs-data` 组件负责制作首装卷。

系统 Python 可能向子进程导出宿主的 `SDKROOT`。[板级内核编译器](../board/scripts/q8b_kernel_abi.py) 编译 `arm64e-apple-ios` 的 C 和 C++ 对象时显式选用 iPhoneOS SDK。内核构建记录同时纳入 macOS 与 iPhoneOS 的 SDK 构建版本，任一版本变化都会触发重新核验。

```text
xnu-headers ─────────── video-kernel ──┐
mount-runtime ───────┐                 ├── stage ────┐
adreno-metal-bundle ─┴─ adreno-runtime ┘             │
build-uefi ──────────────────────────────────────────┤
build-darwinboot ────────────────────────────────────┼── esp-image
usb-fastboot ────────────────────────────────────────┘

esp-image + userdata + apfs-data ── edl-bundle ── os-package  (ufs-release)
esp-image + userdata + nvme-installer ──────────────────────  (nvme-release)
```

`./unixnu build --storage both` 只运行一次 `mount-runtime`、内核编译、`stage`、`esp-image` 和 `userdata`。UFS 发布目录在通用目录名后追加 `-ufs`，其中的 `esp.img` 复制自通用目录并核对摘要。NVMe 直接复用通用目录和 SHNGROOT，另建独立的有线安装器。`plan --json` 的 `esp`、`releases` 和 `installers` 列出实际路径。显式 `--release-dir` 可指定单介质的已有发布目录。

## 同一个 ESP 如何选盘

1. [制镜像](../scripts/lib/mk_esp_image.py)在通用 FAT 副本的 `BOOT_ARGS.TXT` 写入唯一的 `q8b-disk=auto`，同时核验两种驱动、加载器能力和救援文件。`esp.json` 的 `storage` 记录自动选择、原生 APFS 和内核摘要。UFS 安装包的 `build-info.json` 另存完整分区几何和系统摘要。
2. [Q8BStart](../firmware/loader/q8b_start.c) 从加载当前 ESP 的 UEFI 设备句柄出发。[父盘校验](../firmware/loader/boot_log_reader.h)检查完整路径、唯一父盘、主备 GPT 和同盘日志。路径冲突、错误的命名空间和损坏的布局进入救援。
3. UFS 交权前移除自动选择器。NVMe 原位替换成 `q8b-nvme=1`，传递经核验的 NSID、时钟采样与启动代号。两条路径只改内存中的参数。[XNU 存储入口](../board/drivers/ShengUfs/NativeUfs.cpp)据此接管启动盘。
4. `./unixnu build qemu-boot-health --storage both --backend docker` 在固定布局虚拟盘和六种 NVMe 几何上使用同一份 ESP，复核静态文件、动态交权与回执。双盘用例同时挂载相同分区 GUID 和 ESP 的两块盘，交换 UEFI 启动优先级，逐次核对另一块盘的 ESP 和日志头摘要。旧版静态 UFS 和显式 NVMe 交付件仍可分别核验。

NVMe 的 Fastboot 救援使用 USB 并传递 NVMe 选择器。USB 救援返回时交还 UEFI，UFS 可继续使用 TCP Fastboot。J3 有线首装和更新使用独立的 `Q8BNvmeInstall.efi`。核验归档 UFS 整包还要求包内安装脚本与对应源码版本逐字节匹配。

[SN530 真机回归](./milestones.md#通用-esp-在-j3-nvme-上的真机回归)验证了自动选盘、相邻回执及正式版断电冷启。当前 UFS 仍限定原盘容量，有线安装器仍限定 J3。各层的固定值、六组容量对照和重构顺序见[安装通道与磁盘布局审查](./storage-installation.md)。

## 原生 APFS Data

UFS 和 NVMe 均选用 GPT v3，`macos-data` 使用标准 APFS 类型。分区第一个块就是容器的第一个块。容量由 [LUN 0 布局](../scripts/lib/ufs_layout.py)或 [J3 布局](../scripts/lib/nvme_layout.py)确定，系统镜像使用 SHNGROOT v2。

1. [制卷工具](../scripts/30-storage/build-apfs-data.py)从锁定的 OS 卷读取初始目录。用 `mkbom` 列出可写文件、目录和原有链接，`ditto` 按清单直接填充按最终容量格式化的 APFS 容器。只读资源指向系统盘，签名包在目录边界建立链接。编码成 Android Sparse v1 后重新展开，校验文件树、执行 `fsck_apfs -n` 并只读挂载。
2. [介质校验器](../scripts/lib/apfs_partition.py)检查块边界、CRC32、NXSB、检查点、对象映射和初始文件树。安装镜像完整覆盖检查点描述区，包括空槽，防止旧事务残留。稀疏空洞只用于可跳过的区域。
3. [安装器](../scripts/40-deploy/install-ufs.py)按 4 KiB 块读写 LUN 0。首装令旧 NXSB 失效，写入并核对有效区，最后提交 NXSB。更新核对已安装的两份 GPT、系统摘要和现有 NXSB，只写 EFI。GPT v2 盘切换至 v3 需要首装。
4. UEFI 传递 `q8b-apfs=1`。设备树的载荷只包含 `GpuAddon`、`RootPolicies` 和 `TrustCache`。[存储入口](../board/package/SourceStorage.cpp)启动 [NativeUfsData](../board/drivers/ShengUfs/NativeUfsData.h)，以 UFS 设备归属定位唯一可写的 APFS 卷。XNU 按实际 BSD 设备号挂载，设置助理在板端创建账户。
5. [启动接口](../board/package/BootPayload/NativeRamBlock.cpp)沿用锁定版 UniXNU 规定的文件名和 C 函数签名，向内核交付设备路径和容量。正式内核与 EFI 均可独立于首装卷构建。旧版 RAM 试验和双系统开发使用各自的 [Data 工具](./persistent-data-boot.md)。[板级配置](../board/board.toml)中的 `data_gib` 和 `packed_data_ramdisk` 只用于这些开发入口。

## J3 NVMe 有线安装与引导

`nvme-release` 将 `nvme-esp`、`userdata`、`nvme-installer` 合成一个构建目标。常驻 EFI、启动器和内核位于 SSD 的 ESP，独立安装器从 UEFI Shell 运行。[Q8BStart](../firmware/loader/q8b_start.c) 复核父盘、命名空间及双 GPT，把 NSID、启动代号与 EFI UTC 采样传给 XNU。[PCIe 接管](../board/package/Q8BNvmePcie.cpp)先停用固件队列，在交换桥上按拓扑恢复总线主控位，再由[原生 NVMe 驱动](../board/package/Q8BNvmeHostController.h)建立管理和 I/O 队列。系统只读窗口、APFS 和启动回执使用同一命名空间。

1. [固件端](../firmware/installer/nvme_install.c)选中唯一的 J3 整盘，结合 NVMe 路径、控制器身份、逻辑扇区几何和 GPT 区域摘要生成指纹。无参数运行时只读探测，允许从独立 FAT 介质安装无分区 SSD。
2. [主机端](../scripts/40-deploy/install-nvme.py)复核发布回执、ESP 内容、系统完整 SHA-256 和首装卷。[计划](../scripts/lib/nvme_stream.py)按原生 LBA 编码，系统与 EFI 每片至多 8 MiB。板端 Shell 接收由主机生成的模式、板端与主机地址及 SHA-256。TCP4 连接核对双方约定的指纹和摘要，明文传输仅用于可信局域网。
3. [固件校验器](../firmware/installer/nvme_plan.h)逐项检查窗口、操作、长度和顺序。只允许比对、按摘要请求片段或写零。命中片段原位复用，差异片段按 256 KiB 拆分，执行 Flush 后回读。首装先完成系统和日志初始化，使旧 Data 首块失效，再写稀疏有效区，最后提交新的 NXSB。更新先核对两份 GPT、现有 NXSB 和完整系统。
4. [传输会话](../scripts/lib/nvme_tcp.py)由板端按序请求数据，主机检查源文件版本。EFI 和待发布的 GPT 差异留在 RAM，待主机最终复核并确认摘要。收到确认后，板端独立写 EFI，首装再写备表和主表，回读双表与 APFS 首块后发送最终写入字节数。断线重试从只读探测开始，重新核对已落盘的片段。EFI 写入期间掉电可从独立 FAT 介质重新执行同一操作。

固件接口依据 [UEFI 2.11 Block I/O](https://uefi.org/specs/UEFI/2.11/13_Protocols_Media_Access.html) 和 [TCP4](https://uefi.org/specs/UEFI/2.11/28_Network_Protocols_TCP_IP_and_Configuration.html)。[模型与故障路径](../specs/tla/README.md#独立-nvme-启动与持久化)覆盖发布前中断、设备变化和写入失败。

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

## 独占 UFS 刷机包结构（`out/release/<target>-ufs/`）

- `gpt_main0.bin`（24 KiB，6×4K 扇区）与 `gpt_backup0.bin`（20 KiB，5×4K 扇区）：严格通过 IEEE CRC32 与 `RootLayout.h` 边界校验。
- `esp.img`（512 MiB，FAT32 `bps=512`）：内置 `\EFI\BOOT\BOOTAA64.EFI`（`Q8BStart.efi`）、`DarwinBoot.efi`、`kernel.macho`、`.adt`、`.trustcache`、`.vroot`、`BOOT_ARGS.TXT` 与常驻 `AUTO_BOOT.FLAG`。
- `userdata-root.img`（`SHNGROOT` v2）：正式安装包使用独立文件。工程变体默认用相对软链，可设 `Q8B_COPY_USERDATA=1` 携带完整副本。
- `macos-data.simg` 只用于首装。它位于 EDL 发布目录与安装 ZIP 中。
- `zero_4k.bin`：刷机时清零 `LBA 16`（早期日志头）与 `BootLog` 首块（`NUM_DISK_SECTORS-8448`）。
- `rawprogram-install.xml` 包含 Data，`rawprogram0.xml` 省略 Data。两份计划与 `patch0.xml`：仅作用于 `physical_partition_number="0"`（`SECTOR_SIZE_IN_BYTES="4096"`），正式版严格匹配 31,246,336 个逻辑扇区以及主备 GPT。
- `flash-edl.sh` 通过 Python 安装器使用包内 edl-ng 和 DDR Firehose。`flash-fastboot.sh` 校验 APFS 类型并救援 EFI。发布清单与摘要见 `build-info.json` 和 `SHA256SUMS`。
