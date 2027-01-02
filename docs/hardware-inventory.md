# Radxa Dragon Q8B（SC8280XP）硬件实测清单

来源：实机 Linux DTB 反编译、`/proc/iomem`、`/proc/interrupts`、UEFI 裸机探针（`Q8BProbe.efi` / `Q8BUfsProbe.efi`）与 `GICD_TYPER` 实读结果。

## 平台与 CPU

| 项目 | 实测值 | 说明 |
| --- | --- | --- |
| 型号 / Compatible | `Radxa Dragon Q8B` / `radxa,dragon-q8b`, `qcom,sc8280xp` | UEFI `v2.7`（Qualcomm `0x60260818`） |
| CPU 拓扑 | 4× Cortex-A78C（`MIDR 0x410fd4b0`，`reg=0x000..0x300`，E 簇）+ 4× Cortex-X1C（`MIDR 0x410fd4c0`，`reg=0x400..0x700`，P 簇） | XNU 8 核 `Scheduler: Default of edge` 全在线 |
| 异常级 / 页表 | 裸机 `EL1`，`TGran16=1`（原生支持 `16 KiB` 页），`PARange=2`（40-bit PA） | Linux `mrs` 会屏蔽 `TGran16`，须以 UEFI 实读为准 |
| 指针认证与时钟 | `APA=0x3`、`GPA=0x1`（PAC2 已开启）；`CNTFRQ_EL0 = 19.2 MHz` | 内核启动参数使用 `timebase-hz=24000000` |
| 安全启动 | `SecureBoot=0x00`，`SetupMode=0x01` | `efivars` 可写，支持易失性 `BootNext` |
| 电源管理 | `arm,psci-1.0`（`smc`，固件为 PSCI v1.1） | `SYSTEM_OFF` / `SYSTEM_RESET` 可用；禁用 `EfiResetWarm` |

## 关键外设与中断

| 子系统 | MMIO 基址 / 长度 | 中断（GICv3） | SMMU / 备注 |
| --- | --- | --- | --- |
| GICv3 Distributor | `0x17a00000` / `0x10000` | PPI 9（维护中断） | `GICD_TYPER=0x7b041e`、`ITLines=30`、**`max_intid=992`（960 SPI）** |
| GICv3 Redistributor | `0x17a60000` / `0x100000` | — | `redistributor-stride = 0x20000`，8 核；原生 `ICC_SGI1R_EL1` 可用 |
| GICv3 ITS | `0x17a40000` / `0x20000` | — | MSI 控制器 |
| GCC 时钟控制器 | `0x00100000` / `0x1f0000` | — | UFS / USB / PCIe 时钟与 GDSC |
| Debug UART（`ttyMSM0`） | `0x00884000` / `0x4000` | SPI `0x247`（583） | GENI UART |
| UFSHC（LUN 0 主存储） | `0x01d84000` / `0x3000` | SPI `0x109`（INTID `297`） | `VER=0x300`、`CAP=0x1587031f`、`HCS=0x10f`，`SID 0xe0` |
| UFS QMP PHY | `0x01d87000` / `0x1000` | — | 与 `ufshc@1d84000` 配对 |
| Apps SMMU（MMU-500） | `0x15000000` / **`0x100000`** | 全局 SPI `0x40, 0x41` | `IDR0=0x4c017ea2`、`IDR1=0x6000006e`（`pages=128`, `banks=110`）、`IDR2=0x5111`（36-bit IAS/OAS/UBS） |
| UFS 固件上下文 | `CB[0]` @ `0x15080000` | — | `SMR[0]=0x800000e0`、`S2CR[0]=0x0`、`CBA2R=0x1`（VA64）、`SCTLR=0x0a9f00e0`（bypass） |
| GOP 帧缓冲 | `0xc6200000` / `0x7e9000` | — | `1920×1080`，`stride=1920`，BGRA（`fmt=1`）。板主已确认外接 HDMI 显示器能看到 macOS 画面 |
| Adreno 690 | `0x03d00000` / `0x40000` | SPI 300 | 芯片 ID `0x06090000`，GMEM 4 MiB |
| GPU GMU | `0x03d6a000` / `0x34000` | SPI 304、305 | GPUCC 位于窗口偏移 `0x26000`。RSCC `0x03de0000`，PDC `0x0b290000` |
| GPU SMMU | `0x03da0000` / `0x20000` | SPI 672、673、680、681 | GPU 使用 CB0、SID 0/1，GMU 使用 CB1、SID 5，掩码 `0xc00`，4 KiB 转换页 |
| 视频编解码器 | `0x0aa00000` / `0x100000` | SPI 174，INTID 206 | SC8280XP Iris 2.0，四条 VPP 管线。Apps SMMU 两组 SID `0x2a00`、`0x2a07`，掩码均为 `0x400`，IOVA 自 `0x25800000` 起 |
| VideoCC | `0x0abf0000` / `0x10000` | — | MVS0C、MVS0。GCC AXI0，RPMh DRV2，MX、MMCX 和 MM1 |
| VPU 固件 | `0x8c600000` / `0x700000` | — | 设备树 `no-map`，PAS 9，`vpu20_p4_gen2_s6.mbn`。来源和校验见[视频适配](./iris-video-codec.md) |
| GPU ZAP | `0x8bf00000` / `0x2000` | — | 固件保留区，PAS 13 认证的板载签名镜像 |
| USB MP（Linux `usb_2`） | `0x0a400000` | SPI 133，INTID 165 | SID `0x800`，USB-A 固定 Host，4 HS + 2 SS |
| MT7925 蓝牙 | USB `0e8d:7925`，480 Mbit/s | USB MP | 根口 3 → `1a86:8091` Hub 口 2。设备类 `ef/02/01`，单个 IAD 将接口 0、1、2 归为 `e0/01/01` 蓝牙功能。接口 0 为 HCI，事件 IN `0x81`，ACL IN/OUT `0x82/0x02`。接口 1 为 SCO，等时 IN/OUT `0x83/0x03`，档位 0–6 最大包长分别为 0、9、17、25、33、49、63 字节。接口 2 为中断 IN/OUT `0x8a/0x0a`，档位 0、1 分别为 64、512 字节 |
| Intel AX210 蓝牙 | USB `8087:0032`，12 Mbit/s | USB MP | 替换 M.2 E-Key 后位于同 Hub 口（`0x00320000`）。设备类 `e0/01/01`，2 接口（IF0 HCI `0x81`/`0x82`/`0x02`，IF1 SCO `0x83`/`0x03`）。实测 `CNVi_TOP=0x00400410`、`CNVr_TOP=0x00400410`、`SBE=1`（ECDSA），匹配 `ibt-0041-0041.sfi/.ddc`，运行态为 Bluetooth 5.3（`hci=13, vendor=2`） |
| PCIe4 | PARF `0x01c00000`，QMP `0x01c06000` | 单通道 Gen2 | Linux 域 `0006`，DBI `0x30000000`，iATU `0x30001000`。UEFI 交接时两基址分别为 `0x400000000`、`0x400001000`；MT7925 交接 `ltssm=0x111`（L0），AX210 交接 `ltssm=0x114`（L1_IDLE） |
| MT7925 Wi-Fi | `0006:01:00.0`，`14c3:7925` | WFDMA 轮询 | BAR0 总线 `0x40000000` → CPU `0x410000000`，2 MiB。BAR2 总线 `0x40200000` → CPU `0x410200000`，32 KiB。见[无线适配](./ethernet-wifi-bluetooth.md) |
| Intel AX210 Wi-Fi 6E | `0006:01:00.0`，`8086:2725`（子系统 `8086:0024`，rev `0x1a`） | Gen3 RFH/TFH 轮询 | BAR0 总线 `0x40000000` → CPU `0x410000000`，16 KiB（`0x4000`），桥窗口 `0x40004000`。实测 `CSR_HW_REV=0x420`、`HW_RF_ID=0x10d000`、`SKU=0x510d0`，出厂 MAC `08:b4:d2:6c:44:59`，38 信道（2.4 GHz 13 信道），2×2 MIMO |
| PCIe3a | PARF `0x01c10000`，QMP `0x01c14000` | 双通道 Gen3 | Linux 域 `0004`，实测 8 GT/s × 2。DBI `0x34000000`，iATU `0x34001000`，ECAM `0x480000000`。两级 `1179:0623` 交换桥为 `01:00.0` 和 `02:03.0` |
| TC9563 双口以太网 | `0004:03:00.0` 和 `.1`，`1179:0220` | XGMAC2，版本 `0x7630` | PF0/1 的 BAR0 分别为 `0x491400000`、`0x491410000`，BAR2 为 `0x491000000`、`0x491200000`，BAR4 为 `0x490000000`、`0x490800000`。两口共用 PF0 的地址转换表，主机 DMA 为 36 位 |
| 两颗 QCA8081 | PHY ID `0x004dd101` | 各自 MDIO 地址 `0x1c` | SGMII，复位分别接 TC9563 的 GPIO 0、1。Ubuntu 7.0.11+ 对照中 `eth1` 协商到 1000 Mbps 全双工，`eth0` 无载波。端口对应关系按物理功能号判断，BSD 名称由系统分配 |
| J15 USB-C0（Linux `usb_0`） | `0x0a600000` | SPI 803，INTID 835 | SID `0x820`，总线 1，DP0，固件下载口 |
| J8 USB-C1（Linux `usb_1`） | `0x0a800000` | SPI 810，INTID 842 | SID `0x860`，总线 2，DP1 |
| MDSS0 / DPU 8.0 | `0x0ae00000` / `0x1000`（主体 `0x0ae01000/0x8f000`） | SPI `0x53`（83） | Apps SMMU `SMR[4]=0x84021000`（SID `0x1000`、掩码 `0x402`），独占 CB4，固件初始 `SCTLR=0xe0` |
| 固件 HDMI 管线 | VIG2 `+0x9000`、CTL2 `+0x18000`、LM2 `+0x47000`、INTF6 `+0x3b000` | 轮询物理帧计数 | 相对 MDSS0。PP2 经 DP2 输出，源地址 `+0x9014`，刷新 `+0x18018` 的 bit 2，帧计数 `+0x3b0ac`。第 103 轮实测 59.999 Hz |

## 双 USB-C 数据口

主板的 20 V 供电口独立。J15 与 J8 各有一组 DWC3、HS PHY、USB3/DP 组合 PHY 和 SBU 开关。接口定义见 [Radxa USB 说明](https://docs.radxa.com/en/dragon/q8b/hardware-use/usb)、[板级设备树](https://github.com/radxa/kernel/blob/d054b30afa13c93b0488f3eed1b8a8927c7f4fc1/arch/arm64/boot/dts/qcom/sc8280xp-radxa-dragon-q8b.dts)和 [V1.30 原理图](https://dl.radxa.com/dragon/q8b/hw/radxa_dragon_q8b_schematic_v1.30.pdf)。

| 资源 | J15 · C0 | J8 · C1 |
| --- | --- | --- |
| GCC / QSCRATCH | `0x0010f000` / `0x0a6f8800` | `0x00110000` / `0x0a8f8800` |
| USB2 / USB3+DP | `0x088e5000` / `0x088eb000` | `0x08902000` / `0x08903000` |
| CC_DIR 高电平表示 CC2 | GPIO166 | GPIO49 |
| SBU OE_N / SEL | GPIO101 / 164 | GPIO48 / 47 |
| 显示通路 | DP0 · DMA0 · CTL0 · LM0 · INTF0 | DP1 · DMA1 · CTL1 · LM1 · INTF4 |
| 音频通路 | MultiMedia2 · DAI 104 | MultiMedia3 · DAI 129 |

[PMIC GLINK](../board/package/RadxaQ8BTypeCPolicy.cpp) 从 ADSP 接收 UCSI 供电、数据角色及 DP 通知。供电合同和 VBUS 由端口固件管理。[端口管理器](../board/package/RadxaQ8BUsb.cpp)让两路 USB-C 和 USB-A 使用独立中断与 DMA 域。接口使用与实物验收方法见[双 USB-C 的连接与显示](./desktop-graphics-session.md#双-usb-c-的连接与显示)。

## J3 NVMe

2026-12-31 在拔除 UFS 的 Q8B 上，原厂 UEFI 枚举到 WD PC SN530 512 GB，命名空间 1。两个 GPT 表头的 CRC 与位置匹配。盘容量为 1,000,215,216 × 512 B，即 512,110,190,592 字节。换盘时按 Identify 结果重算容量。

| 实测项目 | 取值 |
| --- | --- |
| J3 链路 | PCIe2a，根桥 `0002:00:00.0`（`17cb:010e`），Gen2 ×1 |
| 交换桥 | ASM1182（`1b21:1182`），上行 `01:00.0`、下行 `02:03.0`，另一分支 `02:07.0` 空闲 |
| 控制器 | `03:00.0`（`15b7:5007`），NVMe 1.4，BAR0 总线地址 `0x40000000`，CPU 地址 `0x510000000` |
| SN530 温控 | Identify 返回警告 356 K、临界 358 K、主机温控范围 273–358 K。首次运行读取的 HCTM 为 354/356 K，组合温度有效，8 个独立传感器均返回 0。 |
| SN530 电源 | 默认 PS0、APST 关闭。PS3 进入与退出延迟上限分别为 3,900、11,000 µs。装机测试已回读 PS2、两级温控 338/343 K 和仅进入 PS3 的 50 ms 空闲表。 |
| 固件窗口 | PARF `0x01c20000`，DBI `0x500000000`，CFG0 `0x500100000`，下行桥 `0x500218000`，端点 `0x500300000` |

温度值以本盘运行时读数为准。原厂给出的工作范围为 0–70 °C，内部 NAND 和控制器的保护条件分别计量。J3 供电与盘温需要单独观测，C2 端口读数只能表示整板输入。[WD SN530 产品手册 §5、§6、§10](https://downloads.sandisk.com/downloads/um/pcsn530-pm.pdf) · [持续读写实测](./milestones.md#nvme-持续读写与温控)

此盘按 [NVMe GPT v3 布局](../scripts/lib/nvme_layout.py) 分配以下区域。起止 LBA 均按 512 B 计算，结束位置包含在内。

| 分区 | 起始 | 结束 |
| --- | ---: | ---: |
| EFI | 2,048 | 1,050,623 |
| macos-system | 1,050,624 | 35,440,639 |
| macos-data | 35,440,640 | 1,000,146,943 |
| q8b-log | 1,000,146,944 | 1,000,212,479 |

Data 包含 120,588,288 个 4096 B 块，合计 493,929,627,648 字节。日志分区后保留对齐空间，备 GPT 表头落在物理末扇区 1,000,215,215。

## LUN 0（`KLUDG4UHGC-B0E1`，4096 B 逻辑扇区，共 `31,246,336` 块）布局

| 区域 | 4K LBA 范围 | 大小 | 访问规则 |
| --- | --- | --- | --- |
| Primary GPT | `0..15` | 64 KiB | 只读保护（已备份至 `./backups/sda-gpt-orig.bin`） |
| Early UFSHCI Log | `16..255` | 960 KiB | `radxa_q8b_ufs_log.c` 硬保护，仅写 `16..255` |
| `sda1`（`efi`, `EF00`） | `256..65791` | 256.0 MiB | FAT32 `bps=512`，必须经 `losetup --sector-size 512` 挂载 |
| `sda2`（`rootfs`, `8300`） | `65792..23658751` | 90.0 GiB | Ubuntu + `adb` 系统盘，**严禁裸写** |
| `sda3`（`userdata`, `8300`） | `23658752..31246079` | 28.9 GiB（`7,587,328` 块） | 前段存放 `SHNGROOT` v2（`4,297,728` 块 = `16.39 GiB`），保留 `4 MiB+` 隔离带；尾部 `65536` 块导出区 + 最后 `8192` 块（`31237888..31246079`）`SHLOG001` v5 `BootLog` |
| Backup GPT | `31246080..31246335` | 1.0 MiB | 只读保护 |
