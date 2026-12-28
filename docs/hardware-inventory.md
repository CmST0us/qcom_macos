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
| GPU ZAP | `0x8bf00000` / `0x2000` | — | 固件保留区，PAS 13 认证的板载签名镜像 |
| USB MP（Linux `usb_2`） | `0x0a400000` | SPI 133，INTID 165 | SID `0x800`，USB-A 固定 Host，4 HS + 2 SS |
| USB 主口（Linux `usb_0`） | `0x0a600000` | SPI 803，INTID 835 | SID `0x820`，ADB 和 Fastboot UDC |
| USB 副口（Linux `usb_1`） | `0x0a800000` | SPI 810，INTID 842 | SID `0x860`，独立控制器 |
| MDSS0 / DPU 8.0 | `0x0ae00000` / `0x1000`（主体 `0x0ae01000/0x8f000`） | SPI `0x53`（83） | Apps SMMU `SMR[4]=0x84021000`（SID `0x1000`、掩码 `0x402`），独占 CB4，固件初始 `SCTLR=0xe0` |
| 固件 HDMI 管线 | VIG2 `+0x9000`、CTL2 `+0x18000`、LM2 `+0x47000`、INTF6 `+0x3b000` | 轮询物理帧计数 | 相对 MDSS0。PP2 经 DP2 输出，源地址 `+0x9014`，刷新 `+0x18018` 的 bit 2，帧计数 `+0x3b0ac`。第 103 轮实测 59.999 Hz |

## LUN 0（`KLUDG4UHGC-B0E1`，4096 B 逻辑扇区，共 `31,246,336` 块）布局

| 区域 | 4K LBA 范围 | 大小 | 访问规则 |
| --- | --- | --- | --- |
| Primary GPT | `0..15` | 64 KiB | 只读保护（已备份至 `./backups/sda-gpt-orig.bin`） |
| Early UFSHCI Log | `16..255` | 960 KiB | `q8b_ufs_log.c` 硬保护，仅写 `16..255` |
| `sda1`（`efi`, `EF00`） | `256..65791` | 256.0 MiB | FAT32 `bps=512`，必须经 `losetup --sector-size 512` 挂载 |
| `sda2`（`rootfs`, `8300`） | `65792..23658751` | 90.0 GiB | Ubuntu + `adb` 系统盘，**严禁裸写** |
| `sda3`（`userdata`, `8300`） | `23658752..31246079` | 28.9 GiB（`7,587,328` 块） | 前段存放 `SHNGROOT` v2（`4,297,728` 块 = `16.39 GiB`），保留 `4 MiB+` 隔离带；尾部 `65536` 块导出区 + 最后 `8192` 块（`31237888..31246079`）`SHLOG001` v5 `BootLog` |
| Backup GPT | `31246080..31246335` | 1.0 MiB | 只读保护 |
