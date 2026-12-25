# 里程碑与真机验收记录

## 已完成里程碑

| 里程碑 | 状态 | 核心验收结论 |
| --- | --- | --- |
| M1：硬件基线与引导器 | 真机通过 | 完成 ESP/GPT 备份、`Q8BProbe.efi` / `Q8BUfsProbe.efi` 探测与 `Q8BStart.efi` + `DarwinBoot.efi` 交接 |
| M2：XNU 内核与早期设施 | 真机通过 | 编通 `16 KiB` `arm64e` XNU `12377.121.6` + 80 kext，打通轮询 UFSHCI 日志（`LBA 16..255`）与 `q8b_isa_emu.c` |
| M3a：存储栈 + SMP（单核/8 核） | 真机通过 | Run 5a R2（单核）与 Run 5b R2（8 核原生 `ICC_SGI1R_EL1`）均完整挂载 `Macintosh HD` / `SystemOS` / `App`，`SHLOG001` v5 `rounds=2 write_errors=0`，停在预期门禁 `offline scratch Data mount failed: 2` |
| 工程化重构（Buildroot/Docker + 独立 EDL 包） | 本地 + Docker 通过 | 新增 `envsetup.sh`、`Makefile` + `mk/*.mk`、`docker/Dockerfile`（`sdk-lite`/`full-xnu`）、`AUTO_BOOT.FLAG` 独立 512 MiB `esp.img`、LUN 0 `rawprogram0.xml`/`patch0.xml` 与升级版 3 份 TLA+ 规约 |

## M3b–M5 路线图

- **M3b（`/sbin/launchd` + 持久化 Data 卷）**：在 macOS 宿主机运行 `make make-data-seed` 输出的 `sudo` 命令生成 `data.dbr`，执行 `unixnu build runtime` 绑定真实 Data UUID 并重编内核，再切 `q8b_lunch q8b_macos27_edl_m3b_defconfig` 构建刷机包。
- **M4**：GOP `0xc6200000`（`1920×1080` BGRA）macOS 桌面与 `QcomDwc3` USB。
- **M5**：原生 MDSS DPU 与 Adreno 690 GPU 加速。
