# RadxaQ8B 有线网络、Wi-Fi 与蓝牙

在 16 GiB Radxa Dragon Q8B、macOS 27.3 `26C5035r` 上，板载 TC9563 双网口连接 PCIe3a。M.2 E-Key 槽位的无线网卡（支持 MediaTek MT7925 与 Intel AX210 双卡自动识别）Wi-Fi 连接 PCIe4，蓝牙连接 USB MP。硬件地址见[实测清单](./hardware-inventory.md)，试验标签和结果见[里程碑](./milestones.md#mt7925-无线与蓝牙适配)与[Intel AX210 适配记录](./milestones.md#intel-ax210-wi-fi-6e-与蓝牙-53-适配)。

## 正式系统的网络

[板型](../configs/radxa-q8b-macos_defconfig) 的 `QCOM_MACOS_NETWORK=1` 同时启用无线和两路以太网。构建图把固件、网络服务和设备树节点一起装入通用 EFI。切换 UFS 与 J3 NVMe 时，启动盘选择只影响存储交接。实际卡型由 PCIe 枚举决定。无线卡缺席或初始化失败时，TC9563 继续启动。

系统通过 `/arm-io/wlan` 发布无线接口。`airportd` 负责原生扫描和连接，`awdl=1` 使系统可以启动 `wifip2pd`。登录前，`QcomMacosNet` 按实际接口和类型补齐当前网络位置中缺失的服务，尊重已有手动配置和停用状态。DHCP、已知网络、服务优先级由 macOS 管理。串口只读输出启动时的驱动和链路摘要。

## 正式系统的蓝牙

板型的 `QCOM_MACOS_BLUETOOTH=1` 配合 USB 主控制器启用蓝牙。Wi-Fi 和蓝牙各自由自己的总线枚举，启动盘选择由引导器处理。AX210 的 USB 设备 `8087:0032` 需要配置 1 才会发布接口 0。构建前将 `ibt-0041-0041.sfi` 和 `ibt-0041-0041.ddc` 放入 `dl/q8b-ax210/`。正式构建会[核对两份固件](../board/scripts/qcom_macos_ax210_fw.py)，同时打入 MT7925 的 WMT 固件。

挂载助手启动 [USB 中继](../board/runtime/qcom_macos_radio.m) 的 `--relay` 模式。中继按控制器型号选择 Intel 或 MediaTek 初始化流程，重新打开接口后执行复位、读取版本与硬件地址，再发布 H4 就绪信号。系统的 `bluetoothd` 通过 `/dev/cu.BLTH` 发出命令并接收事件。串口回执中的 `ready` 表示控制器已就绪，`open` 表示系统进程已打开端口，`tx/rx` 统计对端实际读到的字节，`reset/version` 统计收到成功应答的两类初始化命令。应用层收发需要另行使用外设验证。

### 用 CoreBluetooth 验证 GATT 双向读写

在构建 Mac 上执行以下命令。将 `--storage` 设为实际启动盘。装机镜像附带手动启动的[中央设备客户端](../board/runtime/qcom_macos_ble_central.m)，正式版只包含日常运行所需组件。

```sh
./unixnu build boot-image commissioning-kernel --storage ufs --backend host
python3.13 -B scripts/30-storage/build-commissioning-esp.py \
    --release out/release/radxa-q8b-macos --ble-central
make ble-host-peer
```

用 `build/commissioning/bluetooth-esp.img` 启动 Q8B 并登录桌面。Mac 运行 `./build/radio/QcomMacosBLEPeer --timeout 120`，看到 `QCOM_MACOS_BLE_PEER READY` 后，在 Q8B 终端运行 `/Library/PrivilegedHelperTools/QcomMacosBLE`。首次使用时按系统提示允许蓝牙访问。客户端只查找[测试服务](../board/runtime/qcom_macos_ble_peer.h)。两端都输出 `PASS` 表示同一个中央设备读出了本次随机生成的 16 字节、原样写回、收到写入应答并断开连接。蓝牙键鼠配对、跨启动重连和音频分别验收。

## NVMe 常驻系统的有线网络

在已有 [NVMe 发布物](../README.md#j3-nvme-系统盘) 的主机上构建带 AX210、MT7925 和板载 TC9563 的装机诊断镜像。运行目录为仓库根。

```sh
./unixnu build commissioning-kernel radio-runtime --backend host
python3.13 -B scripts/30-storage/build-commissioning-esp.py \
    --release out/release/radxa-q8b-macos --nvme --radio
```

该路径生成 `build/commissioning/nvme-radio-esp.img`。普通 `nvme-update` 选用正式发布目录的 `esp.img`。核对目标镜像时，用 `mtype -i build/commissioning/nvme-radio-esp.img ::/EFI/Q8B/BOOT_ARGS.TXT` 检查 `q8b-radio=1`、`q8b-lan=1` 和 `offline-legacy-register=1`。

登录前，系统启动 [QcomMacosRadio](../board/runtime/qcom_macos_radio.m)。[有线助手](../board/runtime/qcom_macos_radio_net.c) 按 `QcomMacosTransport` 和接口索引识别两口，先给系统 20 秒恢复当前网络位置。缺少服务时，它在偏好锁内复核设备并建立默认以太网服务。已有的手动配置和停用状态按原设置处理。系统负责后续 DHCP 和链路变化，助手的联网检查窗口为 180 秒。

```sh
python3.13 -B scripts/40-deploy/resident-uart-console.py \
    --port "$RADXA_Q8B_UART" --output out/reports/nvme-wired
```

按一次启动的标签读取 `boot.log`。以下字段来自 [驱动](../board/package/RadxaQ8BLan.cpp) 和助手，均可在登录前观测。

| 观测 | 含义 |
| --- | --- |
| `mask=3 phy=0/1000` | 两个端口完成初始化，端口 1 的物理层已协商千兆，端口 0 无载波。 |
| `p1=0/0/0` | MAC 当前生效速率、发送完成帧数、接收帧数均为零。若物理层为千兆，继续检查 BSD 接口及网络服务。 |
| `service=created up=0 running=0 result=0` | 采样时接口尚未启用，助手已提交并应用新服务。下次启动可直接上线。 |
| `port=1 stage=online` | 该端口持有有效租约，绑定本口的 DNS 和 HTTP 200 正文校验均通过。`primary=1` 另表明系统 IPv4 主接口匹配且有有效网关。 |
| `stop=1 ready=3 idle=3 master=0` | 有序关机时两口 DMA 排空并关闭总线主控。 |

## NVMe 装机版原生 Wi-Fi

在 AX210 上用 macOS 控制中心展开「其他网络」，选择自己的 WPA2 个人网络。也可在「其他…」输入网络名，选择 WPA2 Personal 后加入。凭据由系统对话框接收，系统保存已知网络并负责自动加入。此路径覆盖 2.4 GHz 与 5 GHz 信道，真机连接样本为 5 GHz。MT7925 的原生菜单连接仍需换卡复测。

同一装机镜像带 HDMI 音频和两种网卡的前端。使用上面的 NVMe 发布物作输入，运行以下命令构建和核对参数。

```sh
./unixnu build nvme-audio-esp --backend host
mtype -i build/commissioning/nvme-audio-esp.img ::/EFI/Q8B/BOOT_ARGS.TXT
```

在写入该装机 EFI 的开发板冷启动时，按一次启动选用新的输出目录，采集前 3 分钟。使用普通发布镜像的 `nvme-update` 会替换装机 EFI。

```sh
python3.13 -IBu scripts/40-deploy/resident-uart-console.py \
    --port "$RADXA_Q8B_UART" --output out/reports/nvme-wifi/cold-start
```

装机助手在 `q8b-commission=1 q8b-wlan=1` 下按注册表身份确认唯一无线接口。在系统启动第 45 秒后通过 CoreWLAN 发起两次扫描，间隔至少 15 秒，最迟在第 165 秒结束采样。联网探测从助手启动起最多运行 180 秒，每次成功后约一分钟复查。无线接口沿用系统的网络服务和 DHCP 配置。DNS 和 HTTP 套接字同时绑定无线接口索引和源地址，验证完成后再次检查租约、地址与解析器。

| 同一启动标签下的记录 | 核对事项 |
| --- | --- |
| `[q8b-wifi-client]` | `rows` 和 `end` 随非空列表交付增长，`errors=0`。每个 IOKit 连接独立枚举；GET 11 以 `EIO` 结束。 |
| `[q8b-wlan]` | `assoc=1/656/0` 记录关联请求的次数、结构长度和返回值。`auth=1/8/6` 为实测格式，`event=1/0` 为成功结果及内核投递状态。断开请求单独更新 `op`。 |
| `[q8b-radio]` | `state=5 result=0 link=1 port=1 ptk=1`，`eapol` 四项均非零，`tx` 和 `rx` 持续增长。 |
| `[q8b-net] cw=1`、`scan=1`、`scan=2` | 检查系统接口、上电状态、缓存和主动扫描返回的网络数。多个 BSS 可以对应同一个网络。 |
| `[q8b-net] stage=online` | 无线 DHCP、DNS、HTTP 200 和完整正文通过。有线端口的结果另见 `[q8b-lan]`。 |

装机版在已有缓存时也发起第二次扫描。判断原生扫描时核对两条 `scan` 回执的 `rc=0` 和非零 `count`，同时观察驱动与客户端的 `rows`、`end` 增量。下文的 RAM 试验仅在第一次扫描后缓存仍为空时重试。两种网卡共用无线诊断格式，换卡时另用 UEFI Shell 的 `pci` 确认型号，AX210 对应 `8086:2725`。

登录后可用 `networkQuality -I en0 -M 15 -c` 在已核对接口编号的 AX210 上复验双向传输。多网卡场景下，系统默认 DNS 可能属于有线网络。单独绑定 HTTP 连接时，应同时核对解析来源。详见[真机对照](./milestones.md#ax210-原生扫描与自动加入)。

## RAM 试验构建与启动

使用完成 [图形台架配置](./desktop-graphics-session.md)与 [Adreno 图形准备](./adreno-metal-display.md)的主机。所有命令从项目根目录执行。宿主 macOS 使用 Xcode 工具链生成 arm64e 内核、Metal 和蓝牙组件，Docker 负责打包和 QEMU 预演。首次构建先用 `make fetch` 获取[版本清单](../third_party/pins.json)内的固定输入。

```sh
make adreno-firmware ADB_SERIAL="$ADB_SERIAL"
make QCOM_MACOS_BACKEND=host radio-kernel
make QCOM_MACOS_BACKEND=host radio-runtime
```

在已核实的双系统板上，设置绑定该板的 `ADB_SERIAL`、`RADXA_Q8B_UART` 和 C2 供电口。先用 `bench-preflight` 做只读检查，再执行一次限时试验。初次使用宿主 BLE 外设时，由 macOS 提示授权蓝牙。

```sh
make QCOM_MACOS_BACKEND=docker bench-preflight TRIAL_GOAL=display GPU_MODE=4 DPU_MODE=3 \
    USB_HOST=1 RADIO_TRIAL=1 BLE_PEER=1 TRIAL_SECONDS=160 TRIAL_JOBS=2 \
    ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3

make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=display GPU_MODE=4 DPU_MODE=3 \
    USB_HOST=1 RADIO_TRIAL=1 BLE_PEER=1 TRIAL_SECONDS=160 TRIAL_JOBS=2 \
    ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3
```

- `RADIO_TRIAL=1` 选择独立 RAM Data 和签名的网络运行组件。调试串口继续承载心跳和键鼠，MT7925 使用 `en0`。本模式支持 `display` 和提供预置账户种子的 `desktop`，与快照和运动负载互斥。
- 有线驱动随 `RADIO_TRIAL=1` 默认启用。用 `LAN_PROBE=0` 单独回归无线。启用时试验清单含 `radio_lan=true`，命令行含 `q8b-lan=1`。调度器按控制器的 `TC9563-0` 和 `TC9563-1` 属性分别检查两口。用 `LAN_PORT=0` 或 `LAN_PORT=1` 将指定网口的联网和关闭结果纳入整轮退出码。省略时打印两口观测，允许拔线测试。
- 单独验证无线扫描时省略 `BLE_PEER`。选用 `BLE_PEER=1` 时，[调度器](../scripts/lib/ble_host_peer.py)在上板前确认宿主广播就绪，回收后按本轮标签写入 `ble-peer.log`。启动或回收异常时关闭对应的宿主进程。
- 连接授权的 WPA2-Personal 测试网络时在 `bench-trial` 上加 `WIFI_JOIN=prompt`。在宿主终端隐藏输入网络名和口令。自动化可用 `WIFI_JOIN=stdin`，通过专用管道依次提供两行。SSID 为 1–32 字节，口令为 8–63 字节。保留首尾空格。配置按次提供。
- [宿主](../scripts/40-deploy/run-bench-trial.py)在内存中派生 PMK。[串口](../scripts/40-deploy/trial-uart-console.py)在匹配本轮 LIVE、驱动就绪和对应请求的 READY 后传输 SSID 和 PMK，板端校验长度与 CRC。串口承载敏感信息，使用可信的直连调试线。日志仅保留阶段和计数。

### 选择系统接口和蓝牙所有者

默认 `WLAN_PROBE=0` 使用 MT7925 的 Ethernet 前端。`WLAN_PROBE=1` 让同一块网卡注册为 Wi-Fi，并启动原版 `wifip2pd`，供 `airportd` 初始化时查询。用 `WIFI_JOIN=prompt` 由宿主发起一次授权关联。该控制路径独占本轮关联目标，系统要求断开该目标时驱动返回 `EBUSY`。测试系统自己选网时省略 `WIFI_JOIN`，由系统管理端提交关联，核对 `join_op=20`、实际四次握手和关联完成事件。

```sh
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=display GPU_MODE=4 DPU_MODE=3 \
    USB_HOST=1 RADIO_TRIAL=1 WLAN_PROBE=1 WIFI_JOIN=prompt BLE_PEER=1 LAN_PORT=1 \
    TRIAL_SECONDS=215 TRIAL_JOBS=2 ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3
```

| `BT_MODE` | 接管方式 | 适用目标 |
| --- | --- | --- |
| `probe`（默认） | 板端助手在真实 USB HCI 上扫描 BLE，选用宿主外设时执行受控读写 | `scan`、`peer`、`online`、`full` |
| `usb` | 板端完成 BLE 试验后释放接口，观察系统接管 | 同 `probe`，成功范围限于板端通信 |
| `load` | 挂载阶段装载 WMT 固件。通过 IOUSBLib 942 重开同一接口，查验复位、版本和 70 字节支持命令应答。对同一设备的语音接口分别在 HCI 空闲、已提交读取时切换 0→1→2→3→4→5→6→0，恢复并清理后交接系统 USB 传输 | `system`、`system-online` |
| `auto` | 同样提前装载，保留设备原名，由系统选择传输 | `system`、`system-online` |
| `h4` | 挂载阶段提前启动 H4 转发，通过 `kern.q8b_bt_h4_ready` 通知板级 `BlueTool`，并选用 17 项 `radio-h4` 运行组件（经 `/usr/{lib,sbin}` 联合挂载 `QcaBTType0.dylib`、`BlueTool` 与 type-0 适配的 `bluetoothd`，附带 `no-lc=1`），在 USB IF0 与 `cu.BLTH` 间转发真实 H4 命令、事件与异步 ACL，停机前用 `QCOM_MACOS_BT_H4_QUIESCE` 静默串口 | `system`、`system-online` |

最后三种模式由系统独占上层协议，使用 `BLE_PEER=0`。`BT_MODE=h4` 启用原生系统蓝牙上电与同机有线/Wi-Fi 联测：

```sh
make QCOM_MACOS_BACKEND=docker bench-trial TRIAL_GOAL=display GPU_MODE=4 DPU_MODE=3 \
    USB_HOST=1 RADIO_TRIAL=1 WLAN_PROBE=1 LAN_PROBE=1 LAN_PORT=1 BT_MODE=h4 BLE_PEER=0 \
    TRIAL_SECONDS=200 TRIAL_JOBS=2 ADB_SERIAL="$ADB_SERIAL" RADXA_Q8B_UART="$RADXA_Q8B_UART" RADXA_Q8B_POWER_PORT=3
```

加 `WIFI_JOIN=prompt` 联合检查同轮联网。每轮结束，调度器归档启动、关机、USB、图形与无线回执并回到开发板的 Ubuntu。

## 回放

读取 `out/hardware-captures/<标签>/` 中的试验清单、固件日志、SHLOG001 已提交范围及带标签的回执。

```sh
make radio-verify CAPTURE_TAG="$tag" RADIO_GOAL=peer BLE_PEER=1
make display-verify CAPTURE_TAG="$tag"
```

在同时使用 `WLAN_PROBE=1 BLE_PEER=1 WIFI_JOIN=prompt LAN_PROBE=1` 的一轮中，用同一标签检查联网、系统扫描、蓝牙两端以及有线端口 1。

```sh
make radio-verify CAPTURE_TAG="$tag" RADIO_GOAL=full BLE_PEER=1
make radio-verify CAPTURE_TAG="$tag" RADIO_GOAL=manager
make lan-verify CAPTURE_TAG="$tag" LAN_PORT=1
```

在 `BT_MODE=h4 WLAN_PROBE=1 LAN_PROBE=1` 的一轮中，用同一标签复核系统蓝牙、Wi-Fi 管理端、千兆有线与显示：

```sh
make radio-verify CAPTURE_TAG="$tag" RADIO_GOAL=system
make radio-verify CAPTURE_TAG="$tag" RADIO_GOAL=manager
make lan-verify CAPTURE_TAG="$tag" LAN_PORT=1
make display-verify CAPTURE_TAG="$tag"
```

有线回放要求对应端口的桥初始化、MAC 注册、持续载波和最近两次成功探测。每次都要核对本口的 DHCP 租约、绑定的 DNS 和 HTTP 200 正文，探测前后要有同口物理 TX、RX 的独立增量。助手检测到接口、地址或 DNS 变化时重新累计两次成功。末尾的 `lan-stop.log` 记录本轮标签、就绪和已排空端口掩码以及主控关闭确认。串口 `p0` 与 `p1` 三项数字依次为生效速率（Mbps）、发送完成帧数和接收帧数。BSD 启用接口后才启动该口 DMA。

| 无线目标 | 同一轮的证据 |
| --- | --- |
| `scan` | PCIe 端点、WFDMA、固件、扫描及 BLE 广播都有实际进展。带硬件交接标志的试验还要有 `radio-stop.log` 的 `stage=8 rc=0`。 |
| `peer` | 在扫描基础上，板端识别指定服务、连接、读取 16 字节随机值、原样回写并收到 ATT 确认，最后断开。加 `BLE_PEER=1` 同时要求宿主 READY、READ、PASS 及成功退出。 |
| `online` | 在扫描基础上，同一条受保护的无线链路完成关联、四次握手和双向收发，接口取得 DHCP 租约，绑定接口的 DNS 与 HTTP 内容探测成功。 |
| `full` | 同时满足 `peer` 和 `online`，用 `BLE_PEER=1` 核实两端。 |
| `manager` | 单个 `airportd` 进程在同一次启动内发出非缓存扫描请求，硬件完成后成功发送事件，至少两批 GET11 回读有非空增量。 |
| `corewlan` | 核对 Wi-Fi 接口所有者、上电、信道以及连续两次非空系统缓存。含主动扫描和服务观测的版本还要有扫描结果及启用的 IEEE80211 服务。 |
| `system` | 系统报告蓝牙已上电，传输类型与预期一致，协议栈启动成功。USB 检查系统独占，H4 检查系统发出的复位与版本查询各有匹配应答。 |
| `system-online` | 同轮满足 `system` 和 `online` 的联网部分。 |

`bench-trial` 按输入选择对应无线目标，同时检查图形、USB 输入、启动顺序和持久 Data 摘要。仅回放某一目标时，其他子系统的历史结果查同标签的 `timing.json` 及验收输出。系统蓝牙接管另看控制器电源、接口所有者及系统协议栈状态。

## 驱动边界

| 组件 | 职责 |
| --- | --- |
| [PCIe3a](../board/package/RadxaQ8BLanLink.cpp) 和 [TC9563 交换桥](../board/package/RadxaQ8BLanPcie.cpp) | 训练 x2 链路，核对两级交换桥和两个 PCI 功能，校验 64 位 BAR、ECAM、内存和 DMA 地址转换。 |
| [QCA8081](../board/package/RadxaQ8BLanPhy.cpp)、[XGMAC2](../board/package/RadxaQ8BLanMac.cpp)、[IOKit](../board/package/RadxaQ8BLanInterface.cpp) 和 [有线工作线程](../board/package/RadxaQ8BLan.cpp) | 每口独立队列、局部管理单播地址和 512 KiB 连续 DMA 内存。动态检测载波。正在发送的队列连续 5 秒无完成进展时停机。关机先停两口 DMA，清两口总线主控并等待在途事务排空，再关闭各级桥的总线主控。全部确认后释放缓冲区。 |
| [有线验收](../scripts/lib/tc9563_lan_verify.py)和 [DualPortEthernet](../specs/tla/DualPortEthernet.tla) | 校验特定端口双向流量、失效后的证据重建及关闭顺序。 |
| [PCIe4](../board/package/RadxaQ8BPcie.cpp) | 读取完整 64 位 PARF 地址，识别固件 ECAM 配置（含 L0 `0x111` 与 L1_IDLE `0x114`），保留可用的 QMP 校准后重建 DBI 与 iATU，按 VID/PID 自动识别 MT7925（`14c3:7925`，2 MiB BAR0）或 Intel AX210（`8086:2725`，16 KiB BAR0、关闭 ASPM 与 INTx）。 |
| [Intel AX210 Gen3 核心](../board/package/QcomMacosAx210Core.cpp)、[固件解析](../board/package/QcomMacosAx210Fw.cpp)与[寄存器定义](../board/package/QcomMacosAx210Regs.h) | 在同一 4 MiB 低地址 DMA 池内以 16 KiB 对齐合并分配（峰值 2,992 KiB、稳态 2,144 KiB），完成 Gen3 Context Info、IML/LMAC/UMAC/Paging 加载、ALIVE、SKU 匹配 PNVM、NVM、MVM 初始化、UMAC v14 扫描、WPA2-PSK 四次握手、CCMP 加解密与防重放，并以 `mtk_core_ops_v6` 接入 `QcomMacosWifi`。 |
| [低地址池](../board/patches/xnu-12377/radxa-q8b-radio-dma.patch)与 [DMA](../board/package/QcomMacosMtDma.cpp) | 在 4 GiB 以下保留连续 4 MiB，复核 256 个 16 KiB 页。MT7925 五组环使用 225 页，AX210 峰值 187 页、稳态 134 页。硬件空闲且总线主控已关闭后才回收环。 |
| [无线驱动](../board/package/QcomMacosRadio.cpp)与 [Ethernet](../board/package/QcomMacosEthernet.cpp) | 启动阶段先为 TimeSync 发布稳定的板级地址，按网络配置启用，支持 UFS、NVMe 及限时 RAM 试验。按 PCIe4 探测结果调度 MT7925（`MT7925-PCIe`）或 AX210（`AX210-PCIe`），在工作循环中处理关联和收发，链路通知在循环外送出。 |
| [网络验证](../board/runtime/qcom_macos_radio_net.c) | 核对 `QcomMacosTransport=MT7925-PCIe` 和租约有效期，绑定实际接口和源地址查询 DNS，再校验 Apple 联网检测页。路由变化时丢弃过期结果。 |
| [Wi-Fi 前端](../board/package/QcomMacosWifi.cpp)、[事件](../board/package/QcomMacosWifiEvents.cpp)与 [CoreWLAN](../board/runtime/qcom_macos_radio_cw.m) | 处理 Apple80211 请求，动态上报当前硬件/驱动名（MT7925 / Intel AX210），按实际关联和扫描状态发布通知，记录系统扫描、缓存与网络服务状态。 |
| [系统蓝牙](../board/runtime/qcom_macos_bt_system.m)、[H4](../board/runtime/qcom_macos_bt_h4.c)与 [BlueTool](../board/runtime/qcom_macos_bluetool.c) | 从系统控制器、接口所有者和启动日志交叉确认接管。H4 路径通过[板级双端串口](../board/package/QcomMacosBtSerial.c)传递命令、事件和异步 ACL；`BlueTool` 读取 `kern.q8b_bt_h4_ready` 应答 `boot`/`init` 脚本，兼容 MT7925（`vendor=70`）与 Intel AX210（`vendor=2`）。 |
| [USB 蓝牙](../board/runtime/qcom_macos_btusb_host.m)、[MTK HCI](../board/runtime/qcom_macos_btusb_hci.c)与 [Intel 装载器](../board/runtime/qcom_macos_btusb_intel.c) | 按接口号和最近父设备识别 MT7925（`0e8d:7925`）或 Intel AX210（`8087:0032`，自动对 `0xE0` 类设备发送 `SET_CONFIGURATION(1)`），执行 WMT 或 `btintel` TLV + `.sfi`（RSA/ECDSA）+ `.ddc` 装载并查询控制器版本。 |
| [BLE 中央设备](../board/runtime/qcom_macos_btusb_peer.c)与 [CoreBluetooth 外设](../board/runtime/qcom_macos_ble_peer.m) | 仅连接约定服务，按同一读取者验证随机值，成功或故障后收尾。 |
| [无线验收](../scripts/lib/mt7925_radio_verify.py)与 [TLA+](../specs/tla/WirelessRadioHandoff.tla) | 从同一启动中核对硬件与主机证据。形式化模型检查所有权、故障恢复和有序停机。 |

[构建器](../board/scripts/qcom_macos_radio.py)使用 WTLWireless 的固定提交，在隔离目录应用[板级补丁](../board/patches/radio/)，分别检查 MT7925 三个固件的 SHA-256；[AX210 固件打包器](../board/scripts/qcom_macos_ax210_fw.py)以固定 SHA-256 校验本地 `dl/q8b-ax210/` 内的 `iwlwifi-ty-a0-gf-a0-72.ucode`、`iwlwifi-ty-a0-gf-a0.pnvm`、`ibt-0041-0041.sfi` 和 `ibt-0041-0041.ddc`。离线诊断构建允许使用空桩，正式 H4 中继要求两份 Intel 蓝牙固件齐全。来源和版权归属见固定检出的 `third_party/WTLWireless/NOTICE.md` 及 `LICENSES/`。正式 H4 中继、RAM 试验 `radio-h4` 与装机诊断版 `resident-radio-h4` 复用了固定检出 `third_party/QcaBluetooth`（见[版本清单](../third_party/pins.json)）的 macOS 27.3 `26C5035r` type-0 蓝牙能力适配脚本，并由本地提取的同版本 `bluetoothd` 构建签名，不向仓库提交任何 Apple 二进制。独立 NVMe 装机诊断无线镜像由 `scripts/30-storage/build-commissioning-esp.py --release <nvme-dir> --nvme --radio` 生成，复用或补齐 `/arm-io/wlan` 与 `/arm-io/bluetooth` 设备树节点并保持启动参数总长低于 1024 B。板级 PCIe 时序参考 Linux 的 `pcie-qcom.c`、`phy-qcom-qmp-pcie.c`、`gcc-sc8280xp.c` 与 OpenBSD `if_iwx.c`，蓝牙装载顺序对照 `btmtk.c`、`btintel.c` 和 `btusb.c`。

```sh
python3.13 -B board/scripts/test_qcom_macos_radio.py
python3.13 -B -m unittest scripts/50-verify/test_mt7925_radio_verify.py scripts/50-verify/test_tc9563_lan_verify.py scripts/50-verify/test_wifi_console_join.py scripts/50-verify/test_bluetooth_system_handoff.py scripts/50-verify/test_ble_host_peer.py
bash scripts/50-verify/verify-tla.sh --model WirelessRadioHandoff
bash scripts/50-verify/verify-tla.sh --model DualPortEthernet
```
