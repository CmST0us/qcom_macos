# Q8B 独立安装与恢复

本指南适用于 Radxa Dragon Q8B、macOS 27.3（`26C5035r`）和 GPT v3。单槽通用安装盘和修复盘可选择 J3 NVMe（512 B 或 4096 B 扇区）或板载 UFS LUN 0（4096 B 扇区）。支持范围见 `release.json` 的 `installation_target`。通用 TCP4 入口支持这两种介质。双槽与旧版预制 Data 套件适用于 J3。

**2027-01-02 进度**　新发行包按所选盘的实际容量生成 GPT。UFS 与 NVMe 的 V2 有线首装、更新和修复已通过虚拟盘验收。真机已有两条独立记录，分别是 [128 GB UFS 经 USB-C 线刷启动](./milestones.md#ufs-正式-usb-c-线刷)和 [SN530 板端制卷、建账与登录](./milestones.md#sn530-新卷建账与登录)。新版 TCP4、实体安装盘冷启和双槽回退仍待真机验收。详见[通用包验证记录](./milestones.md#双介质通用安装包与动态分区)和[安装与恢复路线图](./storage-roadmap.html)。

## 选择交付件

| 目的 | 领取的文件或目录 | 板端操作 |
| --- | --- | --- |
| 空盘首装或整盘重装 | `install/` 完整盘，建议用 32 GB 以上 U 盘 | `3` 重建所选盘。板端制卷后重启，再选 `8` |
| 检查已有安装、恢复损坏的 EFI 系统分区（ESP） | 同版 `rescue/` 或 `install/` | `2` 只读检查，`4` 重建整个 ESP |
| 同一 System 下更新或切回启动组件 | 已初始化双槽的 J3 和同版 `rescue/` 或 `install/` | `U` 需要介质携带另一 `boot_version`，`R` 使用盘内保留版 |
| 保留单槽启动环境，清除全部账户与文件 | 同版 `qcom_macos-reset_data.efi`，放在目标盘的 ESP 上 | `9` 重置 Data，重启后重开同一文件选 `8` |
| 通过网络首装、更新或修复 | 板端 `minimal/`、`install/` 或 `rescue/`，主机 `qcom_macos-radxa_q8b-installer.zip`，首装另带 XZ | `5` 首装，`6` 更新或修复单槽 EFI |

**`3` 与 `5` 重建所选盘的分区和 Data，`9` 清空 Data 中的账户与文件。** 要保留文件，可选 `4`、`6` 或双槽切换。

## 制作和启动维护盘

把 `qcom_macos-radxa_q8b-recovery_usb_writer.zip` 和所选的镜像目录并排放在电脑上。每个目录需同时携带对应镜像、`release.json` 和 `SHA256SUMS`。

| 用途 | 清单 `kind` | 镜像路径（相对 `./out/recovery/`） |
| --- | --- | --- |
| 完整安装盘 | `install` | `install/qcom_macos-radxa_q8b-recovery_install.img` |
| 同版修复盘 | `rescue` | `rescue/qcom_macos-radxa_q8b-recovery_repair.img` |
| 最小联网盘 | `minimal` | `minimal/qcom_macos-radxa_q8b-recovery_network.img` |

在制盘 ZIP 所在目录用 Python 3.9+ 运行以下命令。`--release` 指向镜像目录。制作修复盘或联网盘时，将三条命令中的 `--release install` 分别换成 `--release rescue` 或 `--release minimal`。

1. 先核对 `release.json` 的 `kind`、`system_build`、`data_mode`、`bytes` 和可选的 `boot_version`。运行离线校验，核对输出的镜像 SHA-256 和双槽版本号。

   ```sh
   python3 -I -B qcom_macos-radxa_q8b-recovery_usb_writer.zip --release install --verify-only
   ```

2. 接入容量至少为 `bytes` 的外接可移动 USB 整盘，卸载其所有分区，保留连接。工具要求 512 B 逻辑扇区、唯一设备身份和独占读写权限。macOS 通过磁盘工具和 IOKit 确认设备，Linux 需要可解析的本机块设备及 `diskseq`，Windows 需要 RAW 无分区盘。预览只列出符合条件的设备。

   ```sh
   python3 -I -B qcom_macos-radxa_q8b-recovery_usb_writer.zip --release install --dry-run
   ```

3. **写入会覆盖选中的 U 盘。** 对照型号、序列号和容量，将 `NAME`、`ID`、`BYTES` 分别换成本次预览中的整盘名、`id=` 值和整盘 `bytes=` 值。重新插拔或换镜像后重新预览。

   ```sh
   python3 -I -B qcom_macos-radxa_q8b-recovery_usb_writer.zip --release install --write --target NAME --confirm-id ID --confirm-bytes BYTES
   ```

4. 工具按实盘容量重算保护 MBR、备 GPT 位置与校验值，刷新并回读。看到 `Verified all written bytes and both GPTs` 后安全弹出，接到 Q8B 的 USB 主机端口。在原厂 UEFI 中选择外部盘的 ARM64 默认入口 `EFI/BOOT/BOOTAA64.EFI`。若只枚举到内置 SSD，先检查外部介质识别和启动入口。

[维护菜单](../firmware/recovery/menu.c)识别到两块盘时先显示选盘页。按 `1` 选 J3、`2` 选 UFS，再按回车，也可用指针点选目标和 Next。识别到单盘时直接进入操作菜单。核对型号、LUN 或 NSID、扇区大小与总数、Disk ID、Data 容量和 LBA 范围。**下文离线操作的目标确认词在 J3 上是 `J3`，在 UFS 上是 `UFS0`**。每个确认词后按回车。确认中按 Esc 取消，主菜单按 `0` 或 Esc 退出，`1` 重新探测。

UFS 通过[设备路径及卡信息](../firmware/recovery/ufs_target.h)识别。固件需要提供可归属到目标的 UFS Device Config 或 Qualcomm CardInfo 协议。按实际盘尾向下对齐 1 MiB，保留 1 MiB 盘尾与 32 MiB 日志，备 GPT 表头位于最后一个原生扇区。UFS 和 NVMe 的事务分别绑定 LUN 0 和实际 NSID。

图形菜单优先使用固件提供的指针协议。遇到只有 USB 键盘能操作的固件，菜单还会寻找未被驱动占用、支持 HID 启动协议的 USB 鼠标。接好鼠标后重新打开维护程序，用左键点选操作和屏幕键盘。绝对定位设备需要固件提供 Absolute Pointer。见[虚拟 USB 键鼠实测](./milestones.md#虚拟-usb-启动与键鼠回归)。

## 离线首装

先核对 `install` 的 `data_mode`。以下流程适用于默认的 `on-board`，预制卷按本节末尾的分支操作。离线文件来自启动 Recovery 的外部卷。

1. 从完整盘启动，确认目标、容量和可清空范围。选 `3`，输入目标确认词 → `ERASE` → `Y`。固件先核对启动镜像、恢复环境、分片摘要表和 17 个 System 文件的长度。
2. 保持供电和 U 盘连接。固件使旧 ESP 失效，然后按 8 MiB 分片比对目标盘。已匹配的分片直接跳过。其余分片从 U 盘按需读取，摘要匹配后写入、刷新并回读。介质中途读错时修好来源再从步骤 1 重试，已写成功的片段可复用。全部就绪后清理日志头，在 System 保护区末页提交 `PREPARED`，仅使 Data 的第一个 4 KiB 卷头失效。
3. 独立 XNU 用 RAM Data 运行，将目标 Data 单独交给[制卷程序](../board/runtime/q8b_recovery_data.c)。核对设备身份和容量后直接执行 `newfs_apfs`，从只读 System 恢复目录模板，卸载后检查 APFS 检查点并运行 `fsck_apfs -n`，再只读重挂核对内容、属主和权限。卸载并关闭写入后，内核把新容器首块摘要写进 `READY` 记录并请求重启。
4. **再次从同一完整盘启动并选择原目标。** 看到 `Data ready` 时，`8` 是唯一写入选项。选 `8`，输入目标确认词 → `FINISH`。[固件](../firmware/recovery/media.c)复核事务、盘身份、System 索引和首尾分片、启动镜像及 APFS 容器首块（NXSB），依次发布 EFI、备 GPT、主 GPT，回读通过后清除事务记录。需要重新比对全部 System 分片时先选 `2`。
5. 结果页显示 `Complete` 后，拔下维护盘，从刚安装的盘启动。在 Apple 设置助理创建首个账户并进入 Finder。若显示 `Failed`，按画面上的错误码与提示处理。按回车、Esc 或点 Exit now 可返回固件。

**预制卷分支**　若 `data_mode=prebuilt`，先比对 `data_bytes` 与目标 Data 字节数。匹配且确认可擦除 J3 后选 `3`，输入 `J3` → `ERASE` → `Y`。固件写入预制空白卷，最后写 NXSB，并在本次运行发布 EFI 和双 GPT。成功后直接执行第 5 步。容量不符时降为 EFI 修复模式。`rescue` 只携带启动内容和 System 摘要表，缺少离线首装所需的 System 分段与 Data 来源。

## 检查、修复与双槽切换

- **`2` 只读检查。** 外部盘核验来源启动文件、目标双 GPT、完整 System 和 NXSB。普通单槽逐片比对目标 ESP 与发布镜像，运行时新增的文件也可能引起差异。已绑定双槽时，比对槽和状态页之外的公共区域，核验状态页、稳定槽及已登记的候选或保留版。发布前的 `Data ready` 状态会单独复核来源、System、事务和新卷首块。个人文件需登录后核对。
- **`4` 重建 ESP。** 仅在已识别安装且同版 System、双 GPT、NXSB 均通过时，选 `4`，输入目标确认词 → `EFI`。固件用介质中的整个 `Q8B/BOOT.IMG` 恢复启动区，保留分区表、System 和 Data。核对单槽或双槽格式再确认，原 ESP 上的自定义文件、双槽状态和保留版都会被替换。有线 `6` 同样覆盖整个 ESP。
- **`7` RAM 制卷实验。** 在已有安装上用 `on-board` 完整盘选 `7`，输入 `J3` → `LAB`。也可从原 J3 ESP 手动执行单文件 `Q8BApfsLab.efi`。两种入口均只读 J3，制卷对象均为 RAM 中的两个文件。

### 双槽更新与回退

双槽共用同一份 System 和 Data。首次从双槽 ESP 启动时，`Q8BSlotStart` 将 A 槽设为稳定版，初始化两份状态页并绑定板卡、磁盘、APFS 容器和本次安装。双槽安装及重建需要可识别的板卡和控制器身份。若出现 `A/B board identity unavailable`，先核对板卡身份，普通单槽可独立使用。

1. 从带另一启动版本的完整盘或修复盘进入 Recovery，选 `U`。核对 `Boot version` 显示的当前值和目标值，输入 `J3` → `UPDATE`。固件校验同版 System、版本号和载荷摘要，写入并回读非活动槽后才登记候选。此操作会覆盖该槽原先保留的版本。看到 `inactive slot verified` 后移除维护盘，冷启 J3。
2. 在 `Q8BSlotStart` 按回车或等待自动选择，观察 `trial` 或 `stable`。候选最多试启动三次，每次启动前扣减一次。下一次启动时，只有同一次启动的健康回执 `QBH1` 和就绪回执 `QBR1` 同时匹配本次安装、候选槽、版本和尝试代号，候选才转为稳定版。三次均未确认时，下次自动回到原稳定版。试用期间可按 `S` 放弃候选。按 `F` 从 ESP 的公共区域启动独立 USB Fastboot 救援，两份状态页均损坏时仍可使用这条入口。
3. 新版转为稳定版后，要切回保留版，从外部维护盘选 `R`，核对目标版本并输入 `J3` → `REVERT`。看到 `previous version selected` 后冷启 J3。`R` 使用盘内另一槽已保留的启动组件。

`U` 和 `R` 要求已有有效双槽绑定、状态页正常且没有待决候选。`U` 还要求介质提供与稳定版不同的版本，`R` 要求另一槽有可验证的保留版。菜单缺项时先检查是否已从 J3 完成首次启动、是否仍在试用，以及所选介质的版本。见[菜单探测](../firmware/recovery/slot_media.c)和[试启动判定](../firmware/loader/boot_slots.c)。

## 单文件重置 Data

适用于已安装的单槽 UFS 或 J3，要求双 GPT 完好、同版 System 和有效的原 NXSB。程序只处理同一父盘，写入范围限于 Data 与前一页的 4 KiB 事务记录。双槽绑定已有 APFS 身份，需用匹配的双槽介质进行维护。

1. 将本次发布的 `qcom_macos-reset_data.efi` 放在目标盘的第一个分区（ESP）。从这个卷运行该程序。选择 `2` 可核验完整 System、GPT 和 Data 首块。
2. **确认清除全部账户和文件后**，选 `9`，输入目标标识（UFS 为 `UFS0`，NVMe 为 `J3`）、`RESET` 和 `Y`。程序写入 PREPARED，交给恢复内核快速格式化并恢复模板。空闲区可留有旧数据。
3. 等待 READY 和重启，在同一 ESP 上重新执行该程序。看到 `Data ready` 后选 `8`，输入相同目标标识和 `FINISH`。程序对照原目标及 GPT，核对新卷并清理记录。成功后从该盘开机并重新建账。

## 中断后如何恢复

先记录最后的阶段、错误码、目标盘参数和所用发布版本。重新进入原维护入口，选 `1` 重探。外部首装绑定启动镜像索引，单文件重置绑定内嵌内容摘要，两种入口各自核对[跨重启记录](../firmware/recovery/transaction.h)。

| 现场 | 操作 |
| --- | --- |
| 首装在制卷前或制卷时中断 | `PREPARED` 只表示已准备制卷。核对原完整盘和目标，确认尚未生成 `READY` 且可以再次擦除所选盘 后才可重选 `3`。 |
| 重置显示 `Interrupted reset` | 控制器、命名空间、容量、双 GPT、System 和记录校验均匹配时，可用同版系统的新重置工具重新选 `9`，确认后发起一次新的快速格式化。已封卷的 `READY` 仍需使用封卷时的工具完成。 |
| 引导器提示 `Recovery pending`，或首装在发布 EFI、GPT 时中断 | 回到原入口，看到 `Data ready` 后选 `8` 完成 `FINISH`。首装允许原双表、仅备表已发布或两表均已发布的状态。重置要求两表都与原记录一致。 |
| 看到 `Unfinished job` | 找回上次发起事务的恢复程序和配套物料。普通更新、预制卷安装和整区修复会停止，防止覆盖恢复现场。完整板端制卷盘上的 `3` 会清除整盘重新安装。 |
| 看到 `Invalid Recovery files` | 校验原始三文件目录，重新制作介质。双槽版的 `Q8BMED02` 将 `SLOTS.IDX` 摘要绑定到介质头，缺失或混用索引都会停止。 |
| 看到 `A/B preflight failed` | 检查固件能否报告板卡身份、SSD 控制器身份和匹配的索引。需要单槽首装时选择省略 `--boot-version` 的完整盘。 |
| 预期有 `8` 却未出现，或显示 `Reset unavailable`、校验失败 | 停止写入，核对介质、同一份 EFI、控制器、NSID、容量、GPT 和 NXSB。保留现场，禁止手工清除事务页或用擦盘代替续接。 |
| 已完成安装，只有 ESP 损坏 | 从同版外部盘核对后用 `4`。System、分区表或 Data 首块损坏时先保全数据，EFI 修复只覆盖启动区。 |

## 有线安装与更新

使用可达板端 TCP 54572 的电脑。接收器可从最小联网盘、完整安装盘、同版修复盘或 UEFI Shell 独立运行。当前指令使用 V2 通用计划。主机需要 Python 3.9+ 和 `qcom_macos-radxa_q8b-installer.zip`。首次安装将同版 `.simg.xz` 放在 ZIP 同目录。

1. 连接有线网络，核对板端 IPv4。如果使用 UEFI Shell，运行 `connect -r` 和 `ifconfig -l`，按实际连接的网口设置地址。运行 `qcom_macos-installer.efi ufs` 或 `qcom_macos-installer.efi nvme` 只读探测。使用菜单时选择目标盘，记录显示的介质和完整 `--disk` 字段。
2. 下表示例选 UFS，J3 改为 `--storage nvme` 并使用对应盘的实际指纹。把 `BOARD_IP` 和 `SIZE:COUNT:FINGERPRINT` 换成板端本次报告的值。存在地址转换时加 `--peer-ip HOST_IP`，填写板端看到的主机 IPv4。按目的执行一条命令。

   | 目的 | 主机命令 | 菜单操作 |
   | --- | --- | --- |
   | 重建分区并首装 | `python3 -I -B qcom_macos-radxa_q8b-installer.zip install --storage ufs --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT --yes` | `5`，目标标识 → `ERASE` → `Y` |
   | 保留 Data 更新 EFI | `python3 -I -B qcom_macos-radxa_q8b-installer.zip update --storage ufs --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT --yes` | `6`，目标标识 → `EFI` |
   | 恢复同版 EFI | `python3 -I -B qcom_macos-radxa_q8b-installer.zip repair --storage ufs --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT --yes` | `6`，目标标识 → `EFI` |

3. 在 UEFI Shell 执行主机打印的完整命令。使用图形菜单时按提示输入板端地址、主机地址、64 位十六进制计划摘要与确认词，UFS 的目标标识为 `UFS0`，J3 为 `J3`。看到 `Q8B listening 54572` 后，在主机终端按回车。
4. 板端确认回读并显示 `Q8B result 0` 后，从目标盘开机。首装会自动进入 Recovery、快速格式化 Data 并完成收尾。主机传输完成时，板端可能仍在制卷。遇到断线，先查看板端结果，再重新探测和生成计划。

## 开发者构建与交付核验

命令相对工程根。按[构建说明](../README.md#构建)准备同版原件与工具。以下两条构建命令按启动布局选一条，默认都发布到 `./out/recovery/install/` 和 `./out/recovery/rescue/`。保留多套交付件时用 `--out-dir` 指定不同输出根。

```sh
# 通用单槽。完整盘同时导出修复和重置工具所需的 SYSTEM.IDX
./unixnu build recovery-media recovery-rescue --storage both --backend host

# 同一 System 的 J3 双槽完整盘和修复盘
./unixnu build recovery-media recovery-rescue --backend host --boot-version 2027010101
```

- [构建计划](../scripts/lib/build_plan.py)会为以上两种镜像和 `recovery-minimal` 自动构建 `recovery-writer`，输出 `./out/recovery/qcom_macos-radxa_q8b-recovery_usb_writer.zip`。单独取制盘工具时运行 `./unixnu build recovery-writer --backend host`。
- 默认单槽清单省略 `boot_version`。显式传入 `--boot-version N` 时用非零无符号 64 位整数标识启动组件。完整盘和修复盘均内置双槽 `Q8B/BOOT.IMG`、`Q8B/SLOTS.IDX` 和 192 MiB 的 `Q8B/UPDATE.BIN`。发下一版时用新版本号构建 `recovery-rescue` 即可供 `U` 使用。
- `--release-dir` 可复用含 `esp.img`、`esp.json` 的正式发布目录。已有同版系统分段目录或配有同名 `.simg.json` 索引的 `.simg.xz` 时，指定 `--recovery-source` 即可省去构建机上的原始 SHNGROOT。完整盘默认包含板端制卷环境，J3 还可用 `--recovery-data` 指定匹配容量的预制空白卷。
- `--storage both` 或 `--storage ufs` 要求具备动态 UFS 支持的单槽物料。通用盘头为 `Q8BMED03`，旧版 J3 单槽和双槽分别沿用 `Q8BMED01` 与 `Q8BMED02`。最终目标在板端选择。
- `install/SYSTEM.IDX` 是从完整盘同步导出的 67,168 字节分片摘要表。一起构建时，修复盘和重置工具自动复用这份索引。单独迭代时用下面的命令直接指定索引。制作 U 盘只需要镜像和两份回执。

最小盘输出到 `./out/recovery/minimal/`。三种镜像都将 `./build/firmware/qcom_macos-recovery.efi` 放到 `EFI/BOOT/BOOTAA64.EFI`。RAM 实验和重置程序分别输出到 `./build/firmware/Q8BApfsLab.efi` 和 `./build/firmware/qcom_macos-reset_data.efi`。单独生成的 `./out/recovery/slots/esp.img` 和 `./out/recovery/slots/UPDATE.BIN` 供开发者核对。

```sh
./unixnu build recovery-minimal --backend host
./unixnu build recovery-rescue recovery-reset --backend host --recovery-source out/recovery/install/SYSTEM.IDX
./unixnu build recovery-lab --backend host
./unixnu build boot-slots boot-update --backend host --boot-version 2027010101
```

执行 `./unixnu build release` 生成全套介质。`./out/install/q8b-macos27/` 下的 `qcom_macos-radxa_q8b-installer.zip`、压缩系统、`qcom_macos-installer.efi` 和 `qcom_macos-reset_data.efi` 也可用 `./unixnu build os-package` 单独生成。

仅归档 J3 V1 时使用 `./unixnu build recovery-kit --recovery-disk SECTOR:COUNT --recovery-data SIMG`。归档包 `qcom_macos-radxa_q8b-recovery_nvme_tcp.zip` 和配套文件输出到 `./out/recovery/wired/`。

### 验证范围

| 检查 | 可以确认的内容 |
| --- | --- |
| [制盘 ZIP](../scripts/lib/recovery_usb.py) 的 `--verify-only` | 离线核验清单、镜像 SHA-256、双 GPT、FAT、ARM64 入口和对应模式的载荷。双槽另查索引、组件摘要及更新文件与槽 A 的一致性。[通用单槽完整盘](./milestones.md#通用单槽恢复盘)为 18,344,837,120 字节，修复盘为 541,065,216 字节。最小盘为 538,968,064 字节。实际交付以随包清单为准。 |
| [通用 ZIP](../scripts/lib/storage_kit.py) | `verify` 核对载荷和随包的系统介质。带板端指纹的 TCP4 预演按实际几何显示数据容量、备用 GPT 位置和记录数。 |
| `./unixnu build qemu-recovery qemu-reset qemu-slots qemu-slot-update --backend host` | 用虚拟盘和模拟回执检查菜单、[跨重启发布](../scripts/50-verify/verify-qemu-provision.py)、[重置与重试](../scripts/50-verify/verify-qemu-reset.py)、[候选试启动](../scripts/50-verify/verify-qemu-slots.py)和[更新回退](../scripts/50-verify/verify-qemu-slot-update.py)。 |
| Q8B 实机 | 分别记录外部介质冷启、板端真实制卷与 `FINISH`、拔盘后登录、跨冷启文件与权限、修复和双槽回退结果。启动回执与实际登录分别验收。 |
