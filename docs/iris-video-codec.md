# RadxaQ8B 硬件视频编解码

Q8B 裸机 macOS 27.3 `26C5035r`、16 KiB 页 XNU 已通过 H.264 和 HEVC 硬件编解码回环。应用使用系统 VideoToolbox 创建会话。内核中的 VideoToolbox 桥把请求转换成 Iris Gen2 命令，由 SC8280XP 视频子系统执行。真机结果和每轮故障位置见[里程碑](./milestones.md#iris-硬件视频编解码)。

| 真机输入 | H.264 | HEVC | 解码输出路径 |
| --- | --- | --- | --- |
| 640×480，独立 RAM 第 194 轮 | 12 帧，3,579 字节 | 12 帧，7,720 字节 | IOSurface 尾部空间不足，使用内部缓冲区，按平面复制 |
| 1920×1080，独立 RAM 第 195 至 198 轮 | 每轮 12 帧，26,139 字节 | 每轮 12 帧，23,089 字节 | VPU 直写 IOSurface，行跨度 1,920 字节，分配 1,088 行，可见 1,080 行 |
| 1920×1080，第 204 轮默认短测 | 12 帧，25,179 字节 | 12 帧，26,421 字节 | 采用新版色条和帧号，VPU 直写 5、6 个 IOSurface |
| 3840×2160，独立 RAM 第 200 至 203 轮 | 每轮 600 帧，4,371,028 字节 | 每轮 600 帧，2,647,291 字节 | VPU 直写 IOSurface，行跨度 3,840 字节，分配 2,176 行，可见 2,160 行 |
| 3840×2160，HDR10 第 205、206 轮 | — | 每轮 Main10 600 帧，3,574,818 字节 | P010 直读输入，直写 6 个 IOSurface，行跨度 7,680 字节 |

每种格式先编码动态色条，再将本次压缩样本交给解码器。字节数是整段压缩样本的总量。4K60 试验采用 20 Mbps 目标码率、60 帧 GOP 和无 B 帧配置，每种格式的媒体时间为 10 秒。编码与解码依次不限速运行，吞吐按各自实耗计时。两次 HDR10 冷启动的应用吞吐分别为编码 211.053、210.268 FPS，解码 153.915、153.806 FPS。显示器使用独立的 1080p 扫描输出。HDMI HDR 显示、长时间热稳定性和具体播放器兼容性仍待独立实测。

## 准备和构建

在项目根目录执行。复用 [Adreno 工具链和输入](./adreno-metal-display.md)与 [图形台架](./desktop-graphics-session.md)。首次取板上固件时让 Q8B 启动到 Ubuntu，使用该板的 ADB 序列号。已有匹配的本地缓存时可离线使用固件。

```sh
make fetch
make adreno-firmware ADB_SERIAL="$ADB_SERIAL"
make video-firmware ADB_SERIAL="$ADB_SERIAL"
make QCOM_MACOS_BACKEND=host video-kernel
make QCOM_MACOS_BACKEND=host video-runtime
```

固件来自 Q8B 设备树选定的 `qcom/vpu/vpu20_p4_gen2_s6.mbn`。将原件放在下载缓存的 `q8b-video/` 内也可构建。[固件检查](../scripts/20-kernel/iris_firmware.py)要求 2,033,188 字节、SHA-256 `8d0931502da392529c4205226e8caf4ca1c8283c2a1b9e8c904c03442c617cb9`。内核收纳固件并使用 PAS 9 校验。MDT 的 14 段装载数据与零初始化区位于独立的 7 MiB 保留区。

[固定上游版本](../third_party/pins.json)包括 UniXNU/QcomIris、UniXNU-sheng 和 UniXNU-sm8550-common。[内核构建](../board/scripts/qcom_macos_video.py)和两个离线回放使用[同一份源码准备逻辑](../board/scripts/radxa_q8b_iris.py)，在临时副本上应用[板级补丁](../board/patches/video/)。内核与 Adreno 共用一份 ArmSmmu4K。Linux 的缓冲区计算和 HFI 定义按 QcomIris 的 `tools/source-lock.json` 校验。使用与 Adreno、无线构建相同的内核输出目录，切换目标后重新执行对应的内核构建。

## 常驻独立包

准备好 [SHNGROOT、空白 Data 和原生 Metal 输入](./adreno-metal-display.md)并完成上述构建后，在项目根目录执行以下命令。单独用子 Shell 设置参数，退出后可直接运行 RAM 试验。

```sh
(
    set -e
    export QCOM_MACOS_CONFIG=radxa-q8b-macos_defconfig
    export USB_HOST=1 QCOM_MACOS_USB_FASTBOOT=1 DPU_MODE=3 VIDEO_CODEC=1
    make -j1 QCOM_MACOS_BACKEND=docker QCOM_MACOS_COPY_USERDATA=1 ufs-release
    make QCOM_MACOS_BACKEND=docker qemu-smoke
    make QCOM_MACOS_BACKEND=docker qemu-usb-boot
    make QCOM_MACOS_BACKEND=docker qemu-fastboot
    cd out/release/radxa-q8b-macos-ufs
    shasum -a 256 -c SHA256SUMS
    FLASH_CONFIRM=0 ./flash-edl.sh --dry-run
    FLASH_CONFIRM=0 ./flash-fastboot.sh --dry-run
)
```

常驻系统由 `AUTO_BOOT.FLAG` 引导，`q8v=1` 选择 VPU，`data-persist=2` 选择持久化 Data。正式 addon 包含常驻服务，回环程序及其 LaunchDaemon 仅装入 RAM 试验。暂存、ESP、EDL 和 QEMU 按同一组开关选目录，依据实际 FAT 文件复核内核、引导参数和清单中的 `native_graphics.video`。QEMU 验证引导交接，视频硬件由下方实机试验验收。该包使用独占 LUN 0 的独立分区布局，双系统开发板使用限时 RAM 入口。

## 真机验收

开发板使用独立 RAM Data。以下命令运行 HEVC Main10 HDR10，同时启用 USB、Metal、DPU、有线、Wi-Fi 和蓝牙扫描，要求 TC9563 端口 1 接通网络。板端断电与重启由台架调度。

```sh
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=display GPU_MODE=4 DPU_MODE=3 \
    USB_HOST=1 VIDEO_CODEC=1 VIDEO_4K60=1 VIDEO_HDR10=1 \
    RADIO_TRIAL=1 WLAN_PROBE=1 LAN_PROBE=1 LAN_PORT=1 WIFI_JOIN= BLE_PEER=0 BT_MODE=probe \
    TRIAL_SECONDS=150 TRIAL_JOBS=3 ADB_SERIAL="$ADB_SERIAL" \
    RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3
make video-verify CAPTURE_TAG="$TAG"
```

单独验证 VPU 时省去无线与有线选项。省去 `VIDEO_HDR10=1` 运行 8 位 NV12 的 H.264、HEVC 4K60 回环，再省去 `VIDEO_4K60=1` 运行默认 1080p 短测。两个开关只用于 RAM 试验，常驻内核按应用会话参数工作。`TAG` 使用本轮输出的 `q8b-xxxxxxxx`。在保留原始采集的台架上执行 `make video-verify CAPTURE_TAG=m3b-397edd77` 可回放第 205 轮。参见 [HDR10 冷启动记录](./milestones.md#hevc-main10-hdr10)和 [8 位双格式记录](./milestones.md#4k60-硬件编解码)。

调度器在上板前核对测试组件、签名、内核标志和启动参数，并先执行 QEMU 引导与反例检查。串口每三秒更新一次 `[q8b-vpu]`，回收后使用同一标签的原始 `SHLOG001` 和启动清单验收。

- [板端程序](../board/runtime/qcom_macos_video.c)要求硬件编码和解码，并核对压缩样本、帧数、时间戳和图像。4K 输入面按 4 个 RAW 槽循环，编码回调归还后才重用。每张图底部 16 个色块携带格式和帧号。逐帧核对全部 48 个色块中心的 Y、Cb、Cr，每隔 60 帧及末帧检查整图。短测逐帧检查整图。
- [回放](../scripts/50-verify/verify-iris-video.py)同时核对进程生命周期、硬件中断、固件版本、VideoToolbox 和每种编码格式的 HFI 输出完成数。4K60 要求所选格式各编码、解码 600 帧，零丢帧。应用从首次提交计时至排空，600 帧总时长至多 10 秒。固件从第 1 帧完成计至第 600 帧完成，599 个间隔合计至多 9,983,333,333 纳秒。两项分别计算帧率，任何一项低于 60 FPS 即失败。
- 签名任务启用 `--resume`。双格式试验在两个回环之间、HDR10 在编码和解码之间空闲 3 秒，超过 1.5 秒自动挂起延迟。串口 `pm` 依次报告挂起和成功恢复次数。验收要求实际恢复、再次回到空闲、缓冲区全部归还且固件错误计数为零。历史采集缺少恢复试验标志时仅验收当时的回环。
- [TLA+ 模型](../specs/tla/IrisVideoCodec.tla)用两张不同图像代表一组测试帧，检查乱序完成、失败退出、缓冲区持有与验收顺序。用 `bash scripts/50-verify/verify-tla.sh --model IrisVideoCodec` 单独运行。

宿主与 Docker 分别执行 `make QCOM_MACOS_BACKEND=host verify-repo` 和 `make QCOM_MACOS_BACKEND=docker verify-repo`。两个后端都运行 [VT 协议回放](../board/scripts/test_qcom_macos_video_vt.py)和 [IrisMedia 回放](../board/scripts/test_qcom_macos_video_media.py)。macOS 宿主还使用 ASan、UBSan，并在本机校验 VideoToolbox 测试程序。Q8B 真机结果以对应标签的原始采集为准。

### HEVC Main10 HDR10

应用请求 `x420` 和 `HEVC_Main10_AutoLevel`，通过 `VTSessionSetProperty` 逐项设置 BT.2020 原色、PQ 传递函数、BT.2020 非恒定亮度矩阵、主显示信息和内容亮度。当前桥接层只解析逐项设置，批量请求 `emul` 会返回成功但忽略参数。VideoToolbox 桥等待首张输入面再启动 Main10 队列，允许在准备编码后补齐色彩属性。VPU 生成图像码流和 SPS 中的色彩信息，桥接层将应用提供的 24 字节 MDCV 和 4 字节 CLLI 封装进随机访问图像前的 prefix SEI，同时写入格式描述。

[码流解析器](../board/runtime/qcom_macos_hdr10.h)核对 Main10、4:2:0、裁剪后 3840×2160、亮度和色度各 10 位、视频范围和色彩编号 9/16/9。SEI 137 和 144 去掉防竞争字节后必须与输入数据逐字节相同。解码端同时要求固件位深 `0x000a000a` 和 P010 输出。每帧检查 32 个色条中心，Y、Cb 和 Cr 各自的低两位至少有三种取值，且各出现两次以上，排除把 8 位或 9 位图像左移填充的情形。

P010 每个采样占两个字节，使用高 10 位。3840 个采样对应 7680 字节，HFI 线性行距按采样数填写。Y 分配 2176 行，UV 分配 1088 行，合计 25,067,520 字节。板级实现对照 [UniXNU 的 Main10 实现](https://github.com/UniXNU/QcomIris/commit/656db116796c)、[Radxa 的 P010 路径](https://github.com/radxa-pkg/qcom-va-driver/commit/bc3eeb7c3d258cb633e912e28dabc67f97b77fc6)与 [Apple HDR 元数据说明](https://developer.apple.com/av-foundation/High-Dynamic-Range-Metadata-for-Apple-Devices.pdf)。

## 硬件依据

Q8B 的板级配置取自[实机资源表](./hardware-inventory.md)和 [Radxa 平台数据](https://github.com/radxa/kernel/blob/d054b30afa13c93b0488f3eed1b8a8927c7f4fc1/drivers/media/platform/qcom/iris/iris_platform_vpu2.c)。设备树选用 HFI Gen2 固件，编码 LINE 缓冲使用 `iris_vpu33_buf_size`。视频设备地址从 `0x25800000` 分配到 `0xe0000000` 之前。每个 [SMMU 域](../board/package/RadxaQ8BVideoDomain.h)使用 4 KiB 映射，覆盖两个 SID 组。

在 Ubuntu 7.0.11+ 上用 GStreamer 的 `v4l2h264enc`、`v4l2h264dec` 及相应 H.265 元件做硬件对照。两条链路分别返回 24 帧，1920×1080 的 NV12 按 1088 行分配，每组有 24 个不同的亮度平面。640×480 对照运行时，VideoCC 的 PLL0 为 720 MHz，MVS0C、MVS0 的分频寄存器分别为 1 和 2。[时钟驱动](../board/package/RadxaQ8BVideoPower.h)按启动、运行、挂起和故障回收顺序管理相关寄存器。

4K 运行时实测 PLL0 为 1,680 MHz，MVS0C 为 840 MHz，MVS0 为 560 MHz。平台驱动在启动控制器前申请 MX NOM、MMCX TURBO_L1 和 MM1 1002，确认控制器空闲后归还高档投票。带宽表中的 2,403,000 kB/s 按每单位 2,400 kB/s 向上取整。参见 [SC8280XP 工作点](https://github.com/radxa/kernel/blob/d054b30afa13c93b0488f3eed1b8a8927c7f4fc1/arch/arm64/boot/dts/qcom/sc8280xp.dtsi#L4738)和 [Iris 带宽表](https://github.com/radxa/kernel/blob/d054b30afa13c93b0488f3eed1b8a8927c7f4fc1/drivers/media/platform/qcom/iris/iris_platform_sm8250.h#L10)。

[VideoToolbox 桥](../board/patches/video/iris-vt.patch)先返回像素布局，允许应用设置帧率。在准备编码或首次交帧时将静态属性交给硬件并启动队列。[Iris 会话](../board/patches/video/iris-session.patch)在 3840×2160、60 FPS 下默认选择 H.264 Level 5.2 或 HEVC Level 5.1，V4L2 显式设置的级别优先。输入面满足行跨度、平面偏移和尾部空间要求时由 VPU 直读，其余使用复制路径。直读时等待固件归还 RAW 输入并产生压缩结果才交付回调。
