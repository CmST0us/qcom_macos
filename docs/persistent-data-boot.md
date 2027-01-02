# QcomMacos 持久化 Data 与 launchd 构建验收

实机使用 Radxa Dragon Q8B、SC8280XP、XNU 12377.121.6 和 macOS 27.3（26C5035r）。持久化 Data 启动的完成条件是可写 Data 续启，PID 1 到达 `launchd` 的 main、完成两次挂载任务、派生服务并持续运行至定时重启。结果见[里程碑](./milestones.md)。

正式独占系统使用 [GPT v3 原生 APFS](../README.md#独占-ufs-的-gpt-v3)。以下命令用于旧版独立开发包、RAM 试验和 Ubuntu 双系统台架，10 GiB 种子只属于这些开发路径。

## 共用输入

在仓库根目录执行。复用 [锁定的依赖](../third_party/pins.json)、`./third_party/UniXNU/out/feeds/`、`./third_party/UniXNU/out/ipsw/26C5035r/` 下的系统镜像、解压内核集合与三份 IPSW TrustCache。独立包还需要已准备的 SHNGROOT v2 `userdata-root.img`、DarwinBoot.efi 和[USB 救援输入](../README.md#qcommacos-usb-fastboot)。宿主机使用 Python 3.13、Xcode SDK、Homebrew LLVM、dtc、mtools 和 adb。构建后端使用已有的 `sdk-lite` 镜像。

```sh
source ./envsetup.sh
make QCOM_MACOS_BACKEND=host data-seed
make QCOM_MACOS_BACKEND=host data-kernel
make QCOM_MACOS_BACKEND=docker firmware
```

- `data-seed` 在 macOS 通过 sudo 保留 APFS 模板属主，默认生成 `./dl/q8b-data-seed/data.dbr`，保留系统初始设置。已有文件时只输出 SHA-256。保管这份种子，SHNGDATA 的身份绑定整份逻辑内容。另一个同容量的新种子具有不同身份。
- `data-kernel` 在 `./build/data-boot/unixnu/` 隔离构建，复用 feeds 和 IPSW。检查 Data 卷 UUID、内核候选哈希、映射冲突、未解析引用和桩函数。板级 [RamBlock 补丁](../board/patches/ramblock/init-empty.patch) 仅应用到构建目录里的副本。
- 系统镜像只读，Data 由内核先行挂载。原生 `apfs_boot_util` 在这套布局上会因缺少 xART 角色卷而中止。Q8B 使用 UniXNU 的 `apfs-boot-shim` 接口提供[板级挂载检查程序](../board/runtime/apfs_boot_util.c)。它检查两个挂载点、APFS 类型、读写状态和文件系统 ID，失败时向 launchd 返回错误。[构建脚本](../scripts/30-storage/build-mount-runtime.sh)验证签名，并将该程序的 CDHash 放进一个独立的工程模块，原有三个 IPSW 模块逐字节保留。

## 双系统一次性试启动

适用布局为 Ubuntu 在 `/dev/sda2`、macOS 在 `/dev/sda3`、ESP 256 MiB，`Boot000A` 已指向 QcomMacosStart。设置 `ADB_SERIAL` 为对应 Q8B 的序列号。以下命令默认准备续启包。**首次使用空白 Data 区时**将 `DATA_BOOT_PROFILE` 改为 `data-init`。只有首次登记板卡或备份缺失时需要执行 `dualboot-backup`。

```sh
export DATA_BOOT_PROFILE=data-resume
make QCOM_MACOS_BACKEND=docker oneshot-pack TRIAL_SECONDS=120
make QCOM_MACOS_BACKEND=docker qemu-oneshot
make dualboot-backup
make dualboot-check
```

- `oneshot-pack` 每次生成唯一标签和 `./build/data-boot/trial/BOOT_XNU.FLAG`。QFB2 使用单个原始 LZ4 HC 块封装内核、ADT、种子、参数、信任缓存和挂载工具。解压回环逐字节核对。固件先消费文件，再校验并通过内存卷交权。原 ESP 提供 DarwinBoot 和 VerifiedRoot 策略。每轮测试重新打包，保留同一份种子。
- `dualboot-backup` 将 GPT、根镜像头和完整 ESP 放入 `./backups/dualboot-trial/`。首次初始化还会备份并校验从 LBA 28362415 到 30983935 的 10,737,750,016 字节。`dualboot-check` 在板端内存中暂存文件，按 512 字节逻辑扇区只读挂载 ESP，核对容量、冲突标志和配套文件。
- 初始化仅允许全零的 4 KiB 表头。有效表头需匹配 CRC、页数和种子身份，随后使用 `data-resume`。两种模式均可从一次中断的身份文件创建中恢复。完整表头、位图、页区和日志的布局见[设计规约](../specs/tla/README.md)。

台架的 macOS 宿主机接有 IonBridge，Q8B 由 C2（端口 3）独占供电。下面的命令会发布请求、设置一次性 `BootNext=000A`、正常关闭 Ubuntu、等待本机对应 USB 设备消失、冷启动并等待 Ubuntu 返回，随后采集和验收。调度程序从 `IONBRIDGE_MCP_URL` 或本机 IonBridge 技能配置读取连接信息。

```sh
make dualboot-run ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_POWER_PORT=3
```

手动供电时改用 `make dualboot-arm`，正常关机后冷启动，Ubuntu 返回后执行 `make dualboot-capture` 和 `make boot-log-verify`。同一轮选择一种发布方式。实体 ESP 仅更新 QcomMacosStart、一次性请求及交权日志。若写入完成后设置 BootNext 中断，复用原包重试会比对两个文件的 SHA-256。

`./out/hardware-captures/<标签>/` 保留发布清单、UEFI 报告、早期日志、SHLOG001 窗口和持久化元数据。离线复核指定采集可执行 `make boot-log-verify CAPTURE_TAG=m3b-587c5636`。检查点标识 PID 1 的成功回写，2 秒间隔的快照记录进程名。首轮已执行 launchd 但随后发生 panic 的采集会被判为整轮失败。

## 独立 EDL 与 Fastboot 包

独立包使用 512 MiB ESP 和独立 GPT，整盘刷写会覆盖双系统布局。以下命令生成含实体根镜像的发布目录并预演刷写。

```sh
export QCOM_MACOS_CONFIG=radxa_q8b_macos27_edl_persistent_data_defconfig
export QCOM_MACOS_USB_FASTBOOT=1
make QCOM_MACOS_BACKEND=docker QCOM_MACOS_COPY_USERDATA=1 release
make QCOM_MACOS_BACKEND=docker qemu-smoke
make flash-edl FLASH_ARGS=--dry-run
make flash-fastboot FLASH_ARGS=--dry-run
```

发布目录为 `./out/release/radxa-q8b-macos27-edl-persistent-data-usb/`。用其中的 `SHA256SUMS` 校验随包文件。EDL 使用匹配的 Firehose，Fastboot 整包入口要求目标实现支持写入完整 efi 和 userdata 分区。板载 USB 救援服务支持的文件目标见 [USB Fastboot](../README.md#qcommacos-usb-fastboot)。

常驻 `AUTO_BOOT.FLAG` 使用 `data-init-empty=1`，仅对空白表头初始化。已存在的 Data 由 RamBlock 校验后恢复。日志保留 1 GiB，持久化区域固定为 10 GiB 加 81 个元数据块。更换容量需要单独迁移。独立镜像的实测范围为打包、哈希、刷写预演和 QEMU 交权。
