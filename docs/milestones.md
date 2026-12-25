# 里程碑与真机验收记录

## 已完成里程碑

| 里程碑 | 状态 | 核心验收结论 |
| --- | --- | --- |
| M1：硬件基线与引导器 | 真机通过 | 完成 ESP/GPT 备份、`Q8BProbe.efi` / `Q8BUfsProbe.efi` 实机探测与 `Q8BStart.efi` + `DarwinBoot.efi`（`UNIXNU_LOADER_PROTOCOL` v2）交接验证 |
| M2：XNU 内核与早期设施 | 真机通过 | 编通 `16 KiB` `arm64e` XNU `12377.121.6` + 80 kext，打通 UFSHCI 轮询日志（`LBA 16..255`）与纯整数 ARMv8.2+ 模拟（`q8b_isa_emu.c`），真机推进至 `Waiting on IOMedia UUID 84581E99-85BE-4957-AC53-2947E887B3E4` |
| M3a：存储栈 + SMP（单核/8 核） | 真机通过 | 见下方 Run 5a R2 与 Run 5b R2 详情 |

## Milestone 3a 真机关键证据

- **SMMU 修正**：SC8280XP `apps_smmu@0x15000000` 的 `IDR1=0x6000006e`（`pages=128`、`banks=110`，`0xEE000 > 0xd0000`），将 `ShengUfs` 映射与边界校验放宽至 `0x100000`，并以 `native-ufs-coherent=0` 保持 `CB[0]`（`SID 0xe0`）只读旁路。
- **交接后 Panic 留痕**：`BootLog.c` 记录首条 panic 文本，`BootReset.c` 在 `PsciSystemReset` 前严格依次执行 `boot_log_panic_flush()` → `q8b_ufs_log_panic_dump()`。
- **Run 5a R2（单核）**：`kernel.macho` SHA-256 `6db71a9d259ee513414db458d3e96ceb5b3af108b3b57aa19e1337102ab78f91`，挂载 `OS`（`84581E99-85BE-4957-AC53-2947E887B3E4`，`disk5s1` `Macintosh HD`）、`SystemOS`（`6678E466-2F88-4C56-9408-DC7361BAA0BA`，`disk1s1`）、`App`（`F2AEA010-C8EB-4AF8-92A9-4B90781CD668`），注册 `SoftwareAES`，`SHLOG001` v5 `rounds=2 write_errors=0`，`Q8B PANIC DUMP` `writes=821 errs=0`，停在预期门禁 `offline scratch Data mount failed: 2`。
- **Run 5b R2（8 核 SMP）**：移除 SC8280XP 不支持的 `armcpu-spi-ipi=1`（`max_intid=992`），启用原生 `ICC_SGI1R_EL1`；`cpu 0..7`（4×A78C + 4×X1C，`Scheduler: Default of edge`）4.6 ms 全在线，跨核 SGI 零 `cpu_signal failed`，12.808s 挂载 `Macintosh HD`、12.815s 挂载 `SystemOS`，`SHLOG001` v5 `rounds=2 write_errors=0 msgbuf=42450 B`，`Q8B PANIC DUMP` `writes=850 errs=0`，干净 PSCI 自重启回 Ubuntu。

## 后续路线图（M3b–M5）

- **M3b（`/sbin/launchd` 与持久化 Data 卷）**：
  1. 用户在本机运行 `./scripts/q8b.sh make-data-seed --dry-run` 给出的 `sudo` 命令，生成 `third_party/UniXNU/out/q8b/macos-27.3-26C5035r/q8b_macos/runtime/data.dbr`。
  2. 执行 `unixnu build runtime` 生成 `boot-shims.bin` 与 `owner-trust.bundle`，绑定真实 Data UUID 后重编内核。
  3. 暂存 `scratch-data.img` 并执行首启（`m3b-init`）与续启（`m3b-resume`）验收直达 `/sbin/launchd`。
- **M4**：基于 GOP `0xc6200000`（`1920×1080` BGRA）打通 macOS 桌面（`WindowServer`/`loginwindow`/`Dock`/`Finder`）与 `QcomDwc3` USB。
- **M5**：原生 MDSS DPU（`0x0ae00000`）与 Adreno 690 GPU（`0x03d00000`）加速。
