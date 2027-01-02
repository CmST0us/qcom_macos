# RadxaQ8B Adreno 690 原生 Metal 与 DPU 零拷贝显示

16 GiB 的 Radxa Dragon Q8B（SC8280XP）已在 macOS 27.3 `26C5035r`、XNU `12377.121.6` 上运行原生 Metal。第 100、101 轮完成[渲染和桌面交互验证](./milestones.md#adreno-690-原生-metal-真机交接)。第 110、111 轮用同一版内核通过[空白卷直扫和登录桌面验收](./milestones.md#dpu-直接扫描输出)，每轮均确认硬件签名、停机回收及 Ubuntu 恢复。

第 132、133 轮使用发布内核，在同一 HDMI 链路上连续两次冷启动验证[硬件 VBlank 和异步翻页](./milestones.md#dpu-硬件-vblank-和异步翻页)。两轮固定窗口各 24 秒，每秒显示 60 张独立新画面，图形栈正常回收。像素证据来自 HDMI 桥前的 INTF6。当前验证对象是全屏平移动画和图形桌面。

## 图形管线

应用调用 Metal，`NativeAdrenoMetal.bundle` 将 AIR 经 NIR、IR3 编译成 A690 着色器。用户态生成 PM4 命令，经 IOAccelerator 的 IOKit ABI v2（打开类型 `0x4147`）交给 GPU。系统服务按进程创建地址空间，共用一个命令环。已验证的原生调用方包括 WindowServer、受信任的 Apple 系统应用和诊断包内的签名自测程序。任意第三方应用兼容性、完整 Metal 特性集和睡眠恢复仍待验证。

HDMI 复用 UEFI 已点亮的 1920×1080 管线。启用板级 DPU 需要 `GPU_MODE=4`。

| `DPU_MODE` | 显示路径 | 使用范围 |
| --- | --- | --- |
| 0 | GOP 复制 | 默认路径 |
| 1 | 只读探测硬件、布局和像素格式 | 限时 RAM 试验 |
| 2 | VIG2 直读 WindowServer 最终面，提交线程同步等待 | RAM 试验和 `-dpu2` 常驻包 |
| 3 | 同一零拷贝路径，由 INTF6 硬件 VBlank 驱动异步翻页 | RAM 试验和 `-dpu3` 常驻包 |

| 组件 | 责任 |
| --- | --- |
| [板级交接](../board/package/RadxaQ8BAdreno.cpp) | 依次核对 GPUCC、GIC、SMMU 和固件初态，分别建立 GPU 与 GMU 路由。硬件资源见[清单](./hardware-inventory.md)。 |
| [GMU](../board/package/RadxaQ8BGmu.c) 与 [命令处理器](../board/package/RadxaQ8BAdrenoCp.cpp) | 处理 HFI、GX 和签名 ZAP，先用直接命令再用间接缓冲验证寄存器回读和 fence。 |
| [IOKit 客户端](../board/package/RadxaQ8BAdrenoClient.cpp) | 绑定实际打开的服务和发起任务，管理页表、资源生命周期、作业归属与关机排空。 |
| [Metal 构建](../scripts/30-storage/build-adreno-metal.py) | 固定上游版本和摘要，编译 arm64e 插件，校验签名、导入、主机 AIR 编译和 PM4 指令。 |
| [图形组件校验](../scripts/lib/resident_package_policy.py) | 核对插件、封装资源、诊断程序、信任模块和启动参数。 |
| [真机验收](../scripts/lib/adreno_gpu_log.py) | 从同轮 SHLOG001 有效槽和带标签的串口终态回执核对硬件执行与关机。 |
| [显示驱动](../board/package/RadxaQ8BDpu.cpp) 与[显示页表](../board/package/RadxaQ8BDpuSmmu.h) | 绑定生产者、固定 IOSurface、建立只读映射、提交新面并在退出时归还固件管线。 |
| [硬件中断](../board/package/RadxaQ8BDpuIrq.h) 与[采样器](../board/package/RadxaQ8BDpuMisr.h) | 确认 MDSS 中断来源，读取上一扫描周期的 INTF6 像素签名，唤醒 IOMFB。 |
| [直扫回放](../scripts/lib/dpu_scanout_log.py) | 比对有序页指纹、GPU 完成值、VIG2 取数地址、硬件帧计数、复制计数和停机回执。 |

### 从合成面到 HDMI

Q8B 上的 `VIG2 → CTL2/LM2 → PP2 → INTF6 → DP2 → CH7218A → HDMI` 来自固件交接。驱动按[板级管线](../board/package/RadxaQ8BDpuPipe.h)核对路由、时序和像素布局。Ubuntu 使用的 DMA0 与这条管线不同。`dpu-scanout=0` 选择 UniXNU 通用入口，Q8B 在[显示提交点](../board/patches/gpu/radxa-q8b-dpu-display.patch)按 `q8b-dpu` 接管。

1. `vmm-hide=WindowServer`、`IOMFBSupportsICC=false` 和首次挂载时的 `CAEnableIOSurfaceCompression=false` 让合成器输出单平面、线性 BGRA，每行 7,680 字节。挂载工具仅在首选项缺失时原子创建文件。已有设置造成不兼容时，从 `format` 和 `pitch` 核对实际输入。
2. GPU 驱动在提交完成后按 WindowServer 的导入对象、写入范围和有序物理页确认生产者。显示侧取得写保护租约，等待硬件 fence 与导入对象的缓存同步完成，再发布映射。当前帧和待显帧都受租约保护。
3. 每个可见面有 8,294,400 字节。16 KiB 对齐的分配大小为 8,306,688 字节。显示专用 CB4 在两个 8 MiB 窗口 `0x10000000`、`0x10800000` 之间交替，仅映射 2,025 个 4 KiB 页，逐项回读叶表并检查末尾 23 项无效。
4. 写 VIG2 源地址和 CTL2 的 VIG2 刷新位。确认刷新位清除、源地址匹配和 INTF6 硬件帧前进。模式 2 再等一帧归还旧面，模式 3 在合格边沿经工作循环复核后归还。同一 IOSurface 和描述符重复呈现时，复核当前地址和映射，沿用已有显示租约。
5. 停机先排空 GPU 作业，再切回固件 GOP `0xc6200000`、恢复 CB4、释放引用，最后停止 GPU。故障后只有确认归还成功才允许回退。发生任何中转或回退都会使直扫验收失败。

零拷贝的范围是 WindowServer 最终合成面到 DPU 取数。试验中的串口预览和导出截图单独读回当前锁存面。硬件刷新率来自 INTF6 帧计数与采样时钟，`flip` 表示锁存的实际新帧数，`jobs` 表示 GPU 作业数。模式切换、热插拔和睡眠恢复需单独实测。

### 硬件 VBlank 与异步翻页

模式 3 选择 `q8b-dpu=3 vsync=60 gop-hw-vblank=1`。MDSS0 使用 SPI 83，GIC INTID 115，高电平触发。驱动检查 `+0x10` 的 MDP 汇总位及 `+0x1010/14/18` 的使能、状态和清除寄存器，只处理 INTF6 的 VSync 位 17 和欠载位 16。遇到其他共享来源、链路错误或超时，先停用中断并复核 GOP 和 CB4 恢复结果。

IOMFB 最多保留一笔在途请求，提交后立即返回队列。中断记录硬件帧号、时间、VIG2 源地址和 CTL2 刷新位，同一帧只保留首次边沿。工作循环检查提交后的新中断及硬件回读，撤销旧映射、归还租约，再按确认中断时间通知释放。呈现时间使用本次触发后首次无歧义的锁存边沿。遇到中断缺口或读数矛盾时采用最终确认时间。90 ms 看门狗处理超时。停机先关闭提交，等待翻页和完成回调排空，再停用中断。并发交错与失败回收见 [DpuAsyncVBlank](../specs/tla/README.md#dpu-硬件-vblank-与异步翻页)。

诊断模式下，[硬件像素采样](../board/package/RadxaQ8BDpuMisr.h)在启用后跳过前两帧。从第三帧起，每个中断先记录刚结束的扫描周期，再用当前源地址和刷新位确定下一周期的画面归属。工作循环延迟时仍按实际扫描周期计算。BootLog 分批导出记录，槽和消息写入成功才消费这一批。每条记录含硬件帧号、微秒时钟、签名、代次、生产者 fence、可见帧号以及提交至归还的时间戳。关停采样后复核原控制值，并在队列排空后释放缓冲区。

### 参考实现与固定输入

原生插件复用 UniXNU/NativeMetal `6e484f52`、gaokun3/macos `2d7ca177` 的 A690 适配、UniXNU/UniXNU `733ec93c` 的插件构建逻辑和 Mesa `85fda3b3` 的编译器。完整提交及下载摘要在构建脚本中。板级时钟和电源时序参考 Linux 的 `gpucc-sc8280xp.c` 与 `a6xx_gmu.c`。实机 SMMU 为 9 个流匹配项和 7 个上下文，GMU 与 GPU 分别使用 CB1 和 CB0。

直扫路径参考 gaokun3 的 `GaokunDpuFlip.h` 和 Linux v6.12 的 `drivers/gpu/drm/msm/disp/dpu1/`。从 `catalog/dpu_8_0_sc8280xp.h` 和 `dpu_hw_ctl.c` 核对块布局与刷新位，从 `dpu_hw_interrupts.c`、`dpu_encoder_phys_vid.c` 核对中断位与完成判据，从 `dpu_crtc.c`、`dpu_hw_intf.c` 和 `dpu_hw_util.c` 核对 MISR 的输入选择、预热与签名读取。Q8B 的管线选择依据第 102 轮固件交接实读值。采样实现见 [RadxaQ8BDpuMisr.h](../board/package/RadxaQ8BDpuMisr.h)。

## 构建

从仓库根执行。先按 [持久化 Data 输入](./persistent-data-boot.md) 准备上游源码、IPSW、初装 Data 种子及 SHNGROOT。编译内核和签名插件需要 Apple Silicon macOS 主机、Xcode 27、Python 3.12 和 3.13、LLVM、Ninja、rustup。脚本在下载缓存中准备 Rust 1.98.0 和 rust-src。Docker 负责 ADT、试验打包、独立 ESP 和 QEMU。

```sh
source ./envsetup.sh
make fetch
make adreno-firmware ADB_SERIAL="$ADB_SERIAL"
make QCOM_MACOS_BACKEND=host adreno-kernel
make QCOM_MACOS_BACKEND=host GPU_MODE=4 adreno-runtime
```

首次使用 `adreno-firmware` 从已连接开发板只读导入 GMU、SQE 和签名 ZAP，按[固件清单](../scripts/20-kernel/adreno_firmware.py)检查型号、大小和 SHA-256。后续可复用 `QCOM_MACOS_DL_DIR` 下的 `q8b-adreno` 缓存。内核位于 `build/adreno/unixnu`，构建收据位于 `build/adreno/nativemetal/bundle-receipt.json`。

选择 `radxa-q8b-macos_defconfig` 后，`make -j1 QCOM_MACOS_BACKEND=host kernel adreno-runtime` 使用该内核和原生插件。编译器将临时补丁目录映射为稳定的相对调试路径。同机重复构建时，可比较 `build/adreno/unixnu/RadxaQ8B/macos-27.3-26C5035r/RadxaQ8B_macos/kernel/kernel.macho`、插件收据以及 `build/adreno/native-runtime/` 下的 addon 和信任模块摘要。

| `GPU_MODE` | 一次性试验 | 运行组件 |
| --- | --- | --- |
| 0 | CPU 软件渲染基线 | `data-kernel` 和 `cpu-metal-runtime` |
| 1 | 时钟、SMMU、故障中断 | `adreno-kernel` 和 `cpu-metal-runtime` |
| 2 | 增加 GMU、GX、PAS、CP 直接命令与间接缓冲 | `adreno-kernel` 和 `cpu-metal-runtime` |
| 3 | XnuCpuMetal 经 metal2vulkan 和 Turnip 提交至 A690 | `adreno-kernel` 和 `make GPU_MODE=3 adreno-runtime` |
| 4 | NativeAdrenoMetal 直接提交至 A690 | `adreno-kernel` 和 `make GPU_MODE=4 adreno-runtime` |

## 双系统开发板

按 [图形台架准备](./desktop-graphics-session.md#重现实机试启动) 设置 `ADB_SERIAL`、`RADXA_Q8B_UART`、`RADXA_Q8B_POWER_PORT` 并准备差量基线。使用 `bench-preflight` 可先校验试验包、QEMU 交接和设备身份。硬件试验固定 12,256 MiB 窗口、独立 RAM Data、串口与有序重启计时器。

```sh
make QCOM_MACOS_BACKEND=docker bench-trial GPU_MODE=4 TRIAL_GOAL=display TRIAL_SECONDS=150
make QCOM_MACOS_BACKEND=host lab-data-seed RAM_DATA_SEED=build/adreno/lab-gpu.dbr
make QCOM_MACOS_BACKEND=docker bench-trial GPU_MODE=4 USB_HOST=1 TRIAL_GOAL=desktop \
    TRIAL_SECONDS=360 RAM_DATA_SEED=build/adreno/lab-gpu.dbr
```

第一个命令单独验证空白种子上的图形栈。后两个命令按[预置测试账户流程](./desktop-graphics-session.md#独立-ram-卷复现桌面)创建隔离卷，再交互登录并打开 Finder。台架的 `bench-trial` 使用导出的环境变量，USB 事件与串口输入分开记录。试验结束核对 BootOrder 和持久化 Data 全区摘要。

复现 DPU 直扫时，先用原始种子运行显示试验，再用上一步的独立测试卷登录。需要核对物理管线和输入格式时，把第一条命令中的 `DPU_MODE` 设为 `1`。

```sh
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=display GPU_MODE=4 DPU_MODE=2 USB_HOST=1 TRIAL_SECONDS=165
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=desktop GPU_MODE=4 DPU_MODE=2 USB_HOST=1 \
    TRIAL_SECONDS=420 RAM_DATA_SEED=build/adreno/lab-gpu.dbr
```

串口可用 `small` 检查当前画面，再用 `click x y` 和 `key` 操作。输入密码期间暂停预览。截图计划在结束前 30 秒执行，尽量提前完成交互。试验在第 1、4、16、64 次锁存和完整截图时，分别对 INTF6 做两次硬件像素签名采样。两次采样共用同一地址、物理页序和生产者 fence，每次跨至少两个物理帧，结束后恢复输入选择。回放核对同帧签名一致、不同画面存在变化、截图代号与导出帧号一致。签名取自 HDMI 桥前的显示接口。常驻包关闭诊断抓帧。

### 1080p60 动画试验

在同一个临时管理员 RAM 种子、内核和运行组件上依次运行。新建试验先执行 `make QCOM_MACOS_BACKEND=host adreno-kernel` 和 `make QCOM_MACOS_BACKEND=host GPU_MODE=4 adreno-runtime`。桌面出现后等待动画自己退出，再打开 Finder。动画期间让串口只接收日志，保留实际的合成负载。

```sh
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=desktop GPU_MODE=4 DPU_MODE=3 \
    USB_HOST=1 AQUA_MOTION=1 TRIAL_SECONDS=420 TRIAL_JOBS=2 RAM_DATA_SEED=build/adreno/lab-gpu.dbr
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=desktop GPU_MODE=4 DPU_MODE=2 \
    USB_HOST=1 AQUA_MOTION=1 TRIAL_SECONDS=420 TRIAL_JOBS=2 RAM_DATA_SEED=build/adreno/lab-gpu.dbr
```

[Aqua 测试程序](../board/runtime/qcom_macos_motion.m)每秒检查当前会话和 Finder、Dock。三者连续就绪 60 秒，且距离定时关机 100 秒以内时，程序显示全屏图案。420 秒试验可在开机后第 320 秒显示图案。窗口稳定可见 2 秒后向 Core Animation 提交一次线性平移动画。图案上下边缘编码绝对列号，每列宽 4 像素，共移动 6,240 像素。回放要求同一开机会话、同一 PID 启动和正常退出，核对位移、时间顺序和 CPU 时间。延长 `TRIAL_SECONDS` 可推迟动画，保持测量窗口长度相同。

| 回放记录 | 读法 |
| --- | --- |
| [VBlank](../scripts/lib/dpu_vblank_trace.py) | `irq` 统计实际中断，`done` 统计工作循环确认的锁存。`repeat` 表示 IOMFB 再次提交当前面。静态桌面仍按原频率扫描。快照读数与中断存在相位差，速率优先取两端都已确认锁存的中断时间。 |
| [像素](../scripts/lib/aqua_motion_check.py) | 报告 26 秒动画内全部完整物理刷新间隔。预先指定从启动回调 1 秒后的第一个边沿起取连续 1,440 个间隔，逐一核对上一个扫描周期的代次、fence 和签名。新画面要求锁存推进且签名在本段动画中首次出现。 |
| 时序 | 用同一微秒时钟对齐生产者写入、完成、呈现、取得租约、触发和归还。跨帧归还从首次可见边沿计时。未取到归还时间的代次单列。 |
| 1080p60 | 固定窗口 1,440 次刷新都出现新画面，且按首尾硬件时间计算的速率与 60 FPS 相差小于 0.01。同步模式只用动画窗口内的硬件快照估算锁存吞吐。桌面验收另查运行状态、截图、硬件错误和停机。 |

旧采集按原有证据回放。第 116、117 轮只有硬件锁存记录，第 119 轮开始有 24 秒动画及连续输出签名。第 121 轮开始同时报告完整动画和固定窗口。试验结束按 [测试卷清理约定](./desktop-graphics-session.md#独立-ram-卷复现桌面)清理临时测试卷。

### 实机验收与回放

本地采集位于 `out/hardware-captures/<标签>/`。在有对应采集的主机上可直接执行以下命令。

```sh
make display-verify CAPTURE_TAG=m3b-9727d7cf
make display-verify CAPTURE_TAG=m3b-ed996522
make desktop-verify CAPTURE_TAG=m3b-1bdfe08b
make desktop-verify CAPTURE_TAG=m3b-52381e2e
make desktop-verify CAPTURE_TAG=m3b-98aba2c1
make display-verify CAPTURE_TAG=m3b-922528ba
make display-verify CAPTURE_TAG=m3b-57a7628a
make desktop-verify CAPTURE_TAG=m3b-00f7276e
make desktop-verify CAPTURE_TAG=m3b-5faaebb0
make desktop-verify CAPTURE_TAG=m3b-2d5a39e5
make desktop-verify CAPTURE_TAG=m3b-46e44b31
make display-verify CAPTURE_TAG=m3b-14161f6e
make desktop-verify CAPTURE_TAG=m3b-38082ed6
make desktop-verify CAPTURE_TAG=m3b-81e1a0ab
make desktop-verify CAPTURE_TAG=m3b-e2add417
make desktop-verify CAPTURE_TAG=m3b-470c6210
make desktop-verify CAPTURE_TAG=m3b-de107931
make desktop-verify CAPTURE_TAG=m3b-a08039f7
make desktop-verify CAPTURE_TAG=m3b-cbe46bde
make desktop-verify CAPTURE_TAG=m3b-09fcaa2f
make desktop-verify CAPTURE_TAG=m3b-83ed6118
make desktop-verify CAPTURE_TAG=m3b-b424a205
make desktop-verify CAPTURE_TAG=m3b-bf0c6494
make desktop-verify CAPTURE_TAG=m3b-72765e2d
```

第 100 轮 `m3b-52381e2e` 的 [Metal 自测](../board/runtime/qcom_macos_metal_test.m) 核对默认设备名称、统一内存和非零 `registryID`。设备列表中该名称与 ID 唯一匹配，命令队列也绑定该 ID。Blit 校验私有缓冲的填充和复制，MPS 校验滤镜输出。现场编译的 MSL 计算核逐项比对 16,384 个整数，绘图管线逐像素比对 128×128 RGBA 图案。自测退出码、内核记录的进程身份和四次提交完成数须同时匹配。

关机前核对每个就绪槽的 SMMU、CP、作业计数和客户端错误。关机后用同标签的 `gpu-stop.log` 或已提交的 BootLog 终态槽检查排空与 GX 下电，两处都有回执时要求字段完全一致。第 99 轮的 Dock 主循环退出栈、WindowServer 正常关机栈及 launchd 关机顺序同时匹配，验收保留退出码 1 告警。缺少这组证据的第 95、97、98 轮仍按原判据失败。

## 独立 EDL 和 Fastboot 包

使用独占 LUN 0 的专用安装目标。先按 [USB Fastboot](../README.md#qcommacos-usb-fastboot) 准备救援输入，按[构建说明](../README.md#构建)准备固件与系统镜像。`make -j1 QCOM_MACOS_BACKEND=docker ufs-release` 生成含 VPU、USB-A 键鼠、USB-C 救援和 DPU 异步翻页的[个人安装包](../README.md#安装与更新)。独占盘布局和交付包用 [GPT v3](../README.md#独占-ufs-的-gpt-v3) 与[装机回读](../README.md#独占盘装机取证)核验。

12,256 MiB 的固定窗口使用 `vm_compressor=2 vm_compression_limit=294912 vm_max_num_swap_files=1 kern.compressor_pool_multiplier=3`。按 16 KiB 页计算，压缩池上限为 4.5 GiB。试启动和常驻构建共用这组参数。若串口停在 `Exit EBS`，先确认早期日志当前扇区和 SHLOG001 的本轮回执，参考[实机记录](./milestones.md#启动与发布)。

```sh
export QCOM_MACOS_CONFIG=radxa-q8b-macos_defconfig
export USB_HOST=1 QCOM_MACOS_USB_FASTBOOT=1 DPU_MODE=3 VIDEO_CODEC=1
make QCOM_MACOS_BACKEND=docker test-adreno-resident-policy
make -j1 QCOM_MACOS_BACKEND=docker ufs-release
make QCOM_MACOS_BACKEND=docker qemu-smoke
make QCOM_MACOS_BACKEND=docker qemu-usb-boot
make QCOM_MACOS_BACKEND=docker qemu-fastboot
cd out/release/radxa-q8b-macos-ufs
shasum -a 256 -c SHA256SUMS
./flash-edl.sh --dry-run
./flash-fastboot.sh --dry-run
```

正式目标统一为 `radxa-q8b-macos`。异步翻页使用 `DPU_MODE=3`。开发时可在 `esp-image` 上用 `DPU_MODE=2` 选择同步模式，变体镜像存放在 `out/release/variants/`。选择 `DPU_MODE=1` 或 `AQUA_MOTION=1` 仅用于限时试验。

常驻 `adreno-metal` 固定 `q8b-gpu=4 q8b-metal=2 q8b-apfs=1 data-persist=2`，使用 `AUTO_BOOT.FLAG` 启动。正式 addon 包含挂载工具、发布标记、原生插件及网络服务。首装时将稀疏 APFS 写入完整 Data 分区，开机后由板端设置助理创建账户。既有[板端建账记录](./milestones.md#板端原生设置助理首次建账secure-token-与改密2026-12-30上海时间)来自 GPT v2。
