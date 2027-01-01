# Q8B 独立安装与恢复

原厂 SPI UEFI 从外部 GPT 盘的 FAT32 分区读取 `EFI/BOOT/BOOTAA64.EFI`。支持 J3 上唯一的 NVMe，块长可为 512 B 或 4096 B。UFS 目前只列出设备线索。实际验证范围见[路线图](./storage-roadmap.html)和[实测记录](./milestones.md#板端-apfs-隔离制卷)。

## 选择交付件

| 构建目标 | 目录 | 用途 |
|---|---|---|
| `recovery-media` | `out/recovery/install` | 离线首装、检查和修复。完整系统和板端制卷环境，建议 32 GB 以上 U 盘 |
| `recovery-rescue` | `out/recovery/rescue` | 同版本系统核验和重建 EFI。只携带启动镜像和系统摘要表 |
| `recovery-minimal` | `out/recovery/minimal` | 单独启动有线接收端。主机提供匹配的完整套件 |
| `recovery-kit` | `out/recovery/wired` | 绑定实际盘容量的有线过渡套件，含主机程序、EFI、System 和匹配的空白卷 |

构建命令相对工程根。已有常驻交付目录时可加 `--release-dir` 复用。构建完整盘时可用 `--recovery-source` 指定配有同名 JSON 索引的系统 `.simg.xz`。构建机逐帧展开并验证，与原始 SHNGROOT 共用同一份摘要表。完整盘命令省略 `--recovery-data` 时自动加入板端制卷工具。

```sh
./unixnu build recovery-media --backend host
./unixnu build recovery-minimal recovery-rescue --backend host
./unixnu build recovery-lab --backend host
./unixnu build qemu-recovery --backend host
```

## 制作 U 盘

分发所选目录中的 `Q8B-Recovery.img`、`release.json` 和 `SHA256SUMS`，配合独立制盘工具使用。开发者可从源码生成工具 ZIP。下例把工具放在交付目录旁边，后三条命令可以在只有 Python 和交付件的电脑执行。

```sh
python3 -I -B scripts/40-deploy/write-recovery-usb.py --package out/recovery/Q8B-Recovery-USB.zip
cd out/recovery
python3 -I -B Q8B-Recovery-USB.zip --release install --verify-only
python3 -I -B Q8B-Recovery-USB.zip --release install --dry-run
```

**写入会覆盖选中的 U 盘。** 对照预览中的设备名、连接身份和容量，卸载分区后再次预览，用本次输出替换下面三个占位符。工具只接受独占的外接可移动 USB 整盘，要求 512 B 逻辑扇区。Windows 还要求 RAW 无分区介质。macOS 使用磁盘工具与 IOKit 共同识别，Linux 校验块设备、挂载和连接代次。需要已有原始设备读写权限。

```sh
python3 -I -B Q8B-Recovery-USB.zip --release install --write --target NAME --confirm-id ID --confirm-bytes BYTES
```

制盘程序先校验镜像、FAT 和载荷，写入时按实盘容量重算保护 MBR、备表位置与 CRC。运行结束会重新读取写入内容和主备 GPT。安全弹出后接到 Q8B 的 USB 主机端口，从原厂 UEFI 选择这张盘的 ARM64 启动入口。

## 离线安装

1. 查看型号、容量、命名空间和预计 Data 范围。无盘、双盘或容量不合格时只允许重探或退出。使用键盘、串口或可用的指针设备选择操作。
2. **首次安装会清空 J3 上全部账户、文件和分区。** 选择 3，依次输入 `J3`、`ERASE`、`Y` 并分别回车。确认前可按 Esc 返回。系统分为 17 个 FAT 文件，每个文件至多 1 GiB。固件先核验整个来源，再逐片写入、刷新和回读。
3. 保持 U 盘连接。固件核对控制器和双 GPT 的原始状态，在 System 末端保护区记录 PREPARED。独立 XNU 将恢复环境自身挂在 RAM Data，将目标盘的剩余 Data 暴露为独立设备。全范围核零完成后，原生程序执行 `newfs_apfs`、恢复对应版本的目录模板、卸载、`fsck_apfs -n` 和只读重挂验证。完整通过后封闭写窗口，写入 READY 并重启。
4. 再次从同一 U 盘启动，确认目标后选 8，输入 `J3` 和 `FINISH`。固件核对上次安装标识、System、APFS 首块和启动版本，发布 EFI、备 GPT、主 GPT，回读完成后清除事务。已发布备表时可重新进入此步。
5. 完成后拔下 U 盘，冷启动，在 Apple 设置助理创建本地账户。用同一账户再启动登录，验证持久化文件和权限。

## 检查、修复和有线维护

- 操作 1 重探，2 只读比对发布镜像与磁盘。7 在已安装系统上进行两次 RAM 文件制卷实验，确认词为 `J3`、`LAB`。单文件实验程序 `build/firmware/Q8BApfsLab.efi` 也可在原 J3 ESP 上手动执行。
- 操作 4 使用同版外部介质重新写入 EFI，确认词为 `J3`、`EFI`。固件先比对双 GPT、System 和 Data 首块。System 不匹配或 Data 头无效时停止。此操作仅修复启动文件。
- 操作 5 和 6 分别提供有线首装和有线更新。接收端监听 TCP4 端口 54572。主机须使用刚刚探测的 `--disk` 和板端 IP，地址经转换时显式提供 `--peer-ip`。按提示在板端确认计划摘要，等板端监听就绪再在主机继续。TCP Fastboot 使用独立的 5554 端口。

以下有线套件构建示例对应 512 B × 1,000,215,216 的 SN530，需先准备匹配的原生 APFS 稀疏空白卷。复制整个 `wired` 目录后可独立预演。保留账户和文件时选择 `update`。

```sh
./unixnu build recovery-kit --recovery-disk 512:1000215216 --recovery-data build/recovery/blank-493929627648.simg
cd out/recovery/wired
python3 -I -B -S Q8B-Recovery.zip install --dry-run
python3 -I -B -S Q8B-Recovery.zip update --dry-run
python3 -I -B -S Q8B-Recovery.zip update --tcp BOARD_IP --disk SIZE:COUNT:FINGERPRINT --yes
```

若中途停电，重新进入维护盘并核对盘型和状态。只有匹配当前介质、设备身份和 APFS 首块的 READY 允许继续发布。PREPARED 表示尚未确认新卷；若重新执行首装，会再次清空目标。系统与 EFI 全量回读失败时保留现场，使用同版本介质重新检查。
