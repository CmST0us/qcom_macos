# QcomMacos Installer 独立安装与恢复

本指南适用于 Radxa Dragon Q8B、macOS 27.3（`26C5035r`）和 GPT v3。单槽通用安装盘和修复盘可选择 J3 NVMe（512 B 或 4096 B 扇区）或板载 UFS LUN 0（4096 B 扇区）。维护盘支持的目标见制盘目录 `release.json` 的 `installation_target`。通用 TCP4 入口支持这两种介质。J3 可单独构建同版双槽启动介质。

**2027-01-02 进度**　安装器按所选盘的实际容量生成 GPT。UFS 与 NVMe 的 V2 有线首装、更新和修复已通过虚拟盘验收。真机已有两条独立记录，分别是 [128 GB UFS 经 USB-C 线刷启动](./milestones.md#ufs-正式-usb-c-线刷)和 [SN530 板端制卷、建账与登录](./milestones.md#sn530-新卷建账与登录)。V2 TCP4、实体安装盘冷启和双槽试启动故障恢复仍待真机验收。详见[通用包验证记录](./milestones.md#双介质通用安装包与动态分区)和[安装与恢复路线图](./storage-roadmap.html)。

## 选择交付件

在安装电脑上用 Python 3.9 或更高版本直接运行主机应用，无需手工解压。进入 `QcomMacos-Installer.pyz` 所在目录，执行以下命令打开中文向导。

```sh
python3 -I -B QcomMacos-Installer.pyz
```

空盘首装和制作完整盘时，在向导中选择从 Apple 在线获取或指定本地系统。新板经 USB-C 或 EDL 首装时，主机先准备系统，再提示进入 9008。安装器内置板端启动和恢复组件。同版更新、重置、修复、导出 EFI 工具及制作修复盘或联网盘均无需重新下载系统。使用命令行时，在上述命令后追加表中的主机操作。

| 目的 | 主机操作 | 板端操作 |
| --- | --- | --- |
| 空盘首装或整盘重装 | `usb install --interactive`，建议用 32 GB 或更大的 U 盘 | `3` 重建所选盘，制卷重启后选 `8` |
| 检查系统、修复损坏的 EFI | `usb repair --interactive` 或使用完整盘 | `2` 只读检查，`4` 重建同版 ESP |
| 通过有线网络安装或维护 | `usb network --interactive` 或 `export receiver` | 维护菜单选 `5` 首装或 `6` 更新与修复，Shell 可直接运行接收器 |
| 清除全部账户和文件并保留 System | `reset --storage ufs` 或 `reset --storage nvme`，确认后加 `--yes` | 写入同版 EFI，从目标盘启动并等待制卷和自动重启 |
| 保留当前 EFI 和 System，仅重建 Data | `export reset`，将程序放在目标盘自己的 ESP 上 | 运行重置工具，选 `9`，重启后重开同一程序选 `8` |
| 通过 EDL 首装并复用目标盘同版系统 | `install --storage ufs --transport edl --source installed`，J3 用 `--storage nvme`，确认后加 `--yes` | 进入 9008，匹配全部 System 分片后重建分区、清空 Data |

## 制作和启动维护盘

在向导中选择「制作恢复 U 盘或生成镜像」。完整盘携带系统，制好后可在 Q8B 上离线首装。可提前运行 `python3 -I -B QcomMacos-Installer.pyz download`，默认从 Apple `26C5035r` IPSW 按 Range 读取三个系统成员，约 13.92 GB。安装器校验并缓存 `macos-system-<完整SHA256>.img`，后续制盘可直接复用。自选来源和保存目录用 `download --source PATH_OR_URL --output DIR`。见[获取和复用系统](../README.md#获取和复用系统)。

`usb install --image-only` 和 `usb install --interactive` 与 `install` 使用相同的来源参数。用 `--source apple` 选择默认来源，或用 `--source URL` 提供同版 Apple 官方 IPSW 的 HTTPS 地址。`--media LOCAL` 接受本地 IPSW、三份已展开 DMG 所在目录或同版原始 IMG。本版 IPSW 中的两份 `.dmg.aea` 需要 `PATH` 中的 `ipsw` 命令，处理本地 IPSW 时也可能联网。**完全离线制盘时，使用已展开的 DMG 目录或准备好的原始系统镜像。**

选择已卸载的移动盘并确认一次即可写入。**写入会清空该 U 盘。** 主机需要具备独占读写权限。介质使用 512 字节逻辑扇区。macOS 和 Linux 需卸载该盘所有分区，Windows 使用空白 RAW 移动盘。

| 用途 | 子命令 | 默认镜像路径，相对 `.pyz` 所在目录 |
| --- | --- | --- |
| 完整盘 | `usb install` | `recovery/install/QcomMacos-RadxaQ8B-RecoveryInstall.img` |
| 修复盘 | `usb repair` | `recovery/rescue/QcomMacos-RadxaQ8B-RecoveryRepair.img` |
| 联网盘 | `usb network` | `recovery/minimal/QcomMacos-RecoveryNetwork.img` |

用 `--image-only` 只生成 IMG、`release.json` 和 `SHA256SUMS`，用 `--output DIR` 指定制盘输出目录。已有配套镜像时，用 `--release DIR` 复用。下面用已展开的 `./DMG/` 目录生成完整盘镜像，再预演和写入。预演不联网、不写盘。

```sh
python3 -I -B QcomMacos-Installer.pyz usb install --image-only --media ./DMG
python3 -I -B QcomMacos-Installer.pyz usb install --dry-run
python3 -I -B QcomMacos-Installer.pyz usb install --write --target NAME --confirm-id ID --confirm-bytes BYTES
```

`NAME`、`ID`、`BYTES` 取自预览结果，`BYTES` 是整只 U 盘的实测容量。写盘时安装器重算备 GPT 的位置并回读。完成后安全弹出，接到板端 USB 主机端口。在原厂 UEFI 启动菜单选择外部盘的 ARM64 默认入口 `EFI/BOOT/BOOTAA64.EFI`。

[维护菜单](../firmware/recovery/menu.c)识别到两块盘时先显示选盘页。按 `1` 选 J3、`2` 选 UFS，再按回车，也可用指针点选目标和 Next。识别到单盘时直接进入操作菜单。核对型号、LUN 或 NSID、扇区大小与总数、Disk ID、Data 容量和 LBA 范围。**下文离线操作的目标确认词在 J3 上是 `J3`，在 UFS 上是 `UFS0`**。每个确认词后按回车。确认中按 Esc 取消，主菜单按 `0` 或 Esc 退出，`1` 重新探测。

UFS 通过[设备路径及卡信息](../firmware/recovery/ufs_target.h)识别。固件需要提供可归属到目标的 UFS Device Config 或 Qualcomm CardInfo 协议。按实际盘尾向下对齐 1 MiB，保留 1 MiB 盘尾与 32 MiB 日志，备 GPT 表头位于最后一个原生扇区。UFS 和 NVMe 的事务分别绑定 LUN 0 和实际 NSID。

图形菜单优先使用固件提供的指针协议。遇到只有 USB 键盘能操作的固件，菜单还会寻找未被驱动占用、支持 HID 启动协议的 USB 鼠标。接好鼠标后重新打开维护程序，用左键点选操作和屏幕键盘。绝对定位设备需要固件提供 Absolute Pointer。见[虚拟 USB 键鼠实测](./milestones.md#虚拟-usb-启动与键鼠回归)。

## 离线首装

完整安装盘提供系统和恢复环境。确认制盘清单的 `data_mode` 为 `on-board`，由板端按目标盘容量创建 Data。

1. 从完整盘启动，确认目标、容量和可清空范围。选 `3`，输入目标确认词 → `ERASE` → `Y`。固件先核对启动镜像、恢复环境、分片摘要表和 17 个 System 文件的长度。
2. 保持供电和 U 盘连接。固件使目标盘原有 ESP 失效，然后按 8 MiB 分片比对目标盘。已匹配的分片直接跳过。其余分片从 U 盘按需读取，摘要匹配后写入、刷新并回读。介质中途读错时修好来源再从步骤 1 重试，已写成功的片段可复用。全部就绪后清理日志头，在 System 保护区末页提交 `PREPARED`，仅使 Data 的第一个 4 KiB 卷头失效。
3. 独立 XNU 用 RAM Data 运行，将目标 Data 单独交给[制卷程序](../board/runtime/qcom_macos_recovery_data.c)。核对设备身份和容量后直接执行 `newfs_apfs`，从只读 System 恢复目录模板，卸载后检查 APFS 检查点并运行 `fsck_apfs -n`，再只读重挂核对内容、属主和权限。卸载并关闭写入后，内核把新容器首块摘要写进 `READY` 记录并请求重启。
4. **再次从同一完整盘启动并选择原目标。** 看到 `Data ready` 时，`8` 是唯一写入选项。选 `8`，输入目标确认词 → `FINISH`。[固件](../firmware/recovery/media.c)复核事务、盘身份、System 索引和首尾分片、启动镜像及 APFS 容器首块（NXSB），依次发布 EFI、备 GPT、主 GPT，回读通过后清除事务记录。需要重新比对全部 System 分片时先选 `2`。
5. 结果页显示 `Complete` 后，拔下维护盘，从刚安装的盘启动。在 Apple 设置助理创建首个账户并进入 Finder。若显示 `Failed`，按画面上的错误码与提示处理。按回车、Esc 或点 Exit now 可返回固件。

## 检查与修复

- **`2` 只读检查。** 外部盘核验来源启动文件、目标双 GPT、完整 System 和 NXSB。普通单槽逐片比对目标 ESP 与发布镜像，运行时新增的文件也可能引起差异。已绑定双槽时，比对槽和状态页之外的公共区域，核验状态页、稳定槽及另一已登记的启动槽。发布前的 `Data ready` 状态会单独复核来源、System、事务和新卷首块。个人文件需登录后核对。
- **`4` 重建 ESP。** 仅在已识别安装且同版 System、双 GPT、NXSB 均通过时，选 `4`，输入目标确认词 → `EFI`。固件用介质中的整个 `Q8B/BOOT.IMG` 恢复启动区，保留分区表、System 和 Data。核对单槽或双槽格式再确认，原 ESP 上的自定义文件、双槽状态和启动载荷都会被替换。有线 `6` 同样覆盖整个 ESP。
- **`7` RAM 制卷实验。** 在已有安装上用 `on-board` 完整盘选 `7`，输入 `J3` → `LAB`。也可从原 J3 ESP 手动执行单文件 `QcomMacosApfsLab.efi`。两种入口均只读 J3，制卷对象均为 RAM 中的两个文件。

### J3 同版双槽启动

双槽共用同一份 System 和 Data。首次从双槽 ESP 启动时，`QcomMacosSlotStart` 将 A 槽设为稳定版，初始化两份状态页并绑定板卡、磁盘、APFS 容器和本次安装。双槽安装及重建需要可识别的板卡和控制器身份。若出现 `A/B board identity unavailable`，先核对板卡身份，普通单槽可独立使用。

1. 从带另一启动版本的完整盘或修复盘进入 Recovery，选 `U`。核对 `Boot version` 显示的当前值和目标值，输入 `J3` → `UPDATE`。固件校验同版 System、版本号和载荷摘要，写入并回读非活动槽后才登记候选。此操作会覆盖该槽原先保留的版本。看到 `inactive slot verified` 后移除维护盘，冷启 J3。
2. 在 `QcomMacosSlotStart` 按回车或等待自动选择，观察 `trial` 或 `stable`。候选最多试启动三次，每次启动前扣减一次。下一次启动时，只有同一次启动的健康回执 `QBH1` 和就绪回执 `QBR1` 同时匹配本次安装、候选槽、版本和尝试代号，候选才转为稳定版。三次均未确认时，下次自动回到原稳定版。试用期间可按 `S` 放弃候选。按 `F` 从 ESP 的公共区域启动独立 USB Fastboot 救援，两份状态页均损坏时仍可使用这条入口。

同版双槽协议中的 `U` 和 `R` 都要求双槽绑定有效、状态页正常且没有待决候选。`U` 校验介质上的候选启动组件，`R` 校验盘内另一槽的启动组件。见[菜单探测](../firmware/recovery/slot_media.c)和[试启动判定](../firmware/loader/boot_slots.c)。

## 单文件重置 Data

适用于已安装的单槽 UFS 或 J3，要求双 GPT 完好、同版 System 和有效的原 NXSB。程序只处理同一父盘，写入范围限于 Data 与前一页的 4 KiB 事务记录。双槽绑定已有 APFS 身份，需用匹配的双槽介质进行维护。

1. 在电脑执行 `python3 -I -B QcomMacos-Installer.pyz export reset`，将导出的 `QcomMacos-RadxaQ8B-ResetData.efi` 放在目标盘的第一个分区（ESP）。从这个卷运行该程序。选择 `2` 可核验完整 System、GPT 和 Data 首块。
2. **确认清除全部账户和文件后**，选 `9`，输入目标标识（UFS 为 `UFS0`，NVMe 为 `J3`）、`RESET` 和 `Y`。程序写入 PREPARED，交给恢复内核快速格式化并恢复模板。空闲区可留有旧数据。
3. 等待 READY 和重启，在同一 ESP 上重新执行该程序。看到 `Data ready` 后选 `8`，输入相同目标标识和 `FINISH`。程序对照原目标及 GPT，核对新卷并清理记录。成功后从该盘开机并重新建账。

## 中断后如何恢复

先记录最后的阶段、错误码、目标盘参数和所用发布版本。重新进入原维护入口，选 `1` 重探。外部首装绑定启动镜像索引，单文件重置绑定内嵌内容摘要，两种入口各自核对[跨重启记录](../firmware/recovery/transaction.h)。

| 现场 | 操作 |
| --- | --- |
| 首装在制卷前或制卷时中断 | `PREPARED` 只表示已准备制卷。核对原完整盘和目标，确认尚未生成 `READY` 且可以再次擦除所选盘后才可重选 `3`。 |
| 重置显示 `Interrupted reset` | 控制器、命名空间、容量、双 GPT、System 和记录校验均匹配时，可用同版系统的新重置工具重新选 `9`，确认后发起一次新的快速格式化。已封卷的 `READY` 仍需使用封卷时的工具完成。 |
| 引导器提示 `Recovery pending`，或首装在发布 EFI、GPT 时中断 | 回到原入口，看到 `Data ready` 后选 `8` 完成 `FINISH`。首装允许原双表、仅备表已发布或两表均已发布的状态。重置要求两表都与原记录一致。 |
| 看到 `Unfinished job` | 找回上次发起事务的恢复程序和配套物料。更新和整区修复会停止，防止覆盖恢复现场。完整板端制卷盘上的 `3` 会清除整盘重新安装。 |
| 看到 `Invalid Recovery files` | 校验原始三文件目录，重新制作介质。双槽版的 `Q8BMED02` 将 `SLOTS.IDX` 摘要绑定到介质头，缺失或混用索引都会停止。 |
| 看到 `A/B preflight failed` | 检查固件能否报告板卡身份、SSD 控制器身份和匹配的索引。需要单槽首装时选择省略 `--boot-version` 的完整盘。 |
| 预期有 `8` 却未出现，或显示 `Reset unavailable`、校验失败 | 停止写入，核对介质、同一份 EFI、控制器、NSID、容量、GPT 和 NXSB。保留现场，禁止手工清除事务页或用擦盘代替续接。 |
| 已完成安装，只有 ESP 损坏 | 从同版外部盘核对后用 `4`。System、分区表或 Data 首块损坏时先保全数据，EFI 修复只覆盖启动区。 |

## 有线安装与更新

使用可达板端 TCP 54572 的电脑。接收器可从最小联网盘、完整安装盘、同版修复盘或 UEFI Shell 独立运行。当前指令使用 V2 通用计划。首装时，主机从缓存、在线源或本地物料准备 System，再通过 TCP4 发送给板端。使用 UEFI Shell 时，先在电脑上运行 `python3 -I -B QcomMacos-Installer.pyz export receiver`，将导出的 `QcomMacos-Installer.efi` 放到 UEFI 可读的 FAT 卷。

1. 连接有线网络，核对板端 IPv4。如果使用 UEFI Shell，运行 `connect -r` 和 `ifconfig -l`，按实际连接的网口设置地址。运行 `QcomMacos-Installer.efi ufs` 或 `QcomMacos-Installer.efi nvme` 只读探测。使用菜单时选择目标盘，记录显示的介质和完整 `--disk` 字段。
2. 下表示例选 UFS，J3 改为 `--storage nvme` 并使用对应盘的实际指纹。把 `BOARD_IP` 和 `SIZE:COUNT:FINGERPRINT` 换成板端本次报告的值。存在地址转换时加 `--peer-ip HOST_IP`，填写板端看到的主机 IPv4。按目的执行一条命令。

   | 目的 | 主机命令 | 菜单操作 |
   | --- | --- | --- |
   | 重建分区并首装 | `python3 -I -B QcomMacos-Installer.pyz install --storage ufs --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT --yes` | `5`，目标标识 → `ERASE` → `Y` |
   | 保留 Data 更新 EFI | `python3 -I -B QcomMacos-Installer.pyz update --storage ufs --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT --yes` | `6`，目标标识 → `EFI` |
   | 恢复同版 EFI | `python3 -I -B QcomMacos-Installer.pyz repair --storage ufs --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT --yes` | `6`，目标标识 → `EFI` |
   | 重置单槽 Data | `python3 -I -B QcomMacos-Installer.pyz reset --storage ufs --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT --yes` | 在 UEFI Shell 运行接收器命令 `reset`，将清空账户和文件 |

3. 在 UEFI Shell 执行主机打印的完整命令。使用图形菜单时按提示输入板端地址、主机地址、64 位十六进制计划摘要与确认词，UFS 的目标标识为 `UFS0`，J3 为 `J3`。看到 `Q8B listening 54572` 后，在主机终端按回车。
4. 板端确认回读并显示 `Q8B result 0` 后，从目标盘开机。首装会自动进入 Recovery、快速格式化 Data 并完成收尾。主机传输完成时，板端可能仍在制卷。遇到断线，先查看板端结果，再重新探测和生成计划。

## 开发者构建与交付核验

命令相对工程根。`./unixnu build release` 和 `./unixnu build os-package` 默认仅在 `./out/install/` 发布 `QcomMacos-Installer.pyz`、`release.json` 和 `SHA256SUMS`。构建机仍需[同版原件与工具](../README.md#构建)制作内核、启动与恢复环境和系统分片索引。可用 `./unixnu installer export receiver`、`export reset` 和 `export recovery` 导出相应程序。

单独构建维护盘时，按启动布局选择下列一条命令，分别在 `./out/recovery/install/` 和 `./out/recovery/rescue/` 生成完整盘与修复盘。保留多套交付件时用 `--out-dir` 指定不同输出根。

```sh
# 通用单槽。完整盘同时导出修复和重置工具所需的 SYSTEM.IDX
./unixnu build recovery-media recovery-rescue --storage both --backend host

# 同一 System 的 J3 双槽完整盘和修复盘
./unixnu build recovery-media recovery-rescue --backend host --boot-version 2027010101
```

- [构建计划](../scripts/lib/build_plan.py)按需生成镜像，正式安装器可通过 `usb install --release out/recovery/install --interactive` 直接制盘。
- 默认单槽清单省略 `boot_version`。显式传入 `--boot-version N` 时用非零无符号 64 位整数标识启动组件。完整盘和修复盘均内置双槽 `Q8B/BOOT.IMG`、`Q8B/SLOTS.IDX` 和 192 MiB 的 `Q8B/UPDATE.BIN`。发下一版时用新版本号构建 `recovery-rescue` 即可供 `U` 使用。
- `--release-dir` 可复用含 `esp.img`、`esp.json` 的启动镜像目录。
- `--recovery-source` 接受同版原始 `.img` 或系统分段目录。仅构建 `recovery-rescue` 和 `recovery-reset` 时还可直接指定 `SYSTEM.IDX`。制作完整安装盘需要系统内容。
- `--storage both` 或 `--storage ufs` 要求具备动态 UFS 支持的单槽物料。通用单槽盘头为 `Q8BMED03`，在板端选择目标盘。J3 双槽介质使用 `Q8BMED02`。
- `install/SYSTEM.IDX` 是从完整盘同步导出的 67,168 字节分片摘要表。一起构建时，修复盘和重置工具自动复用这份索引。单独迭代时用下面的命令直接指定索引。制作 U 盘只需要镜像和两份回执。

最小盘输出到 `./out/recovery/minimal/`。三种镜像都将 `./build/firmware/QcomMacos-Recovery.efi` 放到 `EFI/BOOT/BOOTAA64.EFI`。RAM 实验和重置程序分别输出到 `./build/firmware/QcomMacosApfsLab.efi` 和 `./build/firmware/QcomMacos-RadxaQ8B-ResetData.efi`。单独生成的 `./out/recovery/slots/esp.img` 和 `./out/recovery/slots/UPDATE.BIN` 供开发者核对。

```sh
./unixnu build recovery-minimal --backend host
./unixnu build recovery-rescue recovery-reset --backend host --recovery-source out/recovery/install/SYSTEM.IDX
./unixnu build recovery-lab --backend host
./unixnu build boot-slots boot-update --backend host --boot-version 2027010101
```

### 验证范围

| 检查 | 可以确认的内容 |
| --- | --- |
| [Installer 制盘模块](../scripts/lib/recovery_usb.py) 的 `usb install --verify-only` | 离线核验清单、镜像 SHA-256、双 GPT、FAT、ARM64 入口和对应模式的载荷。双槽另查索引、组件摘要及更新文件与槽 A 的一致性。[通用单槽完整盘](./milestones.md#通用单槽恢复盘)为 18,344,837,120 字节，修复盘为 541,065,216 字节。最小盘为 538,968,064 字节。实际交付以随包清单为准。 |
| [主机安装器](../scripts/lib/storage_kit.py) | `python3 -I -B QcomMacos-Installer.pyz verify` 离线核对内置载荷和 Apple 系统来源清单。加 `--media FILE` 可核对同版原始 IMG 的摘要。带板端指纹的 TCP4 首装预演显示 Data 容量和备 GPT 位置。 |
| `./unixnu build qemu-recovery qemu-reset qemu-slots qemu-slot-update --backend host` | 用虚拟盘和模拟回执检查菜单、[跨重启发布](../scripts/50-verify/verify-qemu-provision.py)、[重置与重试](../scripts/50-verify/verify-qemu-reset.py)、[候选试启动](../scripts/50-verify/verify-qemu-slots.py)和[同版双槽更新](../scripts/50-verify/verify-qemu-slot-update.py)。 |
| Q8B 实机 | 分别记录外部介质冷启、板端真实制卷与 `FINISH`、拔盘后登录、跨冷启文件与权限、修复和双槽试启动结果。启动回执与实际登录分别验收。 |
