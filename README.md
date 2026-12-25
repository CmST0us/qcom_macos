# qcom_macos

Radxa Dragon Q8B（Qualcomm `SC8280XP` / Snapdragon 8cx Gen 3）裸机 **macOS 27.3（`26C5035r`）** 工程仓：覆盖独立 UEFI 探针与启动器、XNU `12377.121.6`（`16 KiB` `arm64e`）板级移植、`VerifiedRoot` 签名存储与分层可复现工具链，并配套 3 份经过 TLC 穷举检验的 TLA+ 形式化规约。

## 当前状态

- **Milestone 1（已真机验证）**：硬件基线采集、ESP/GPT 备份、`Q8BProbe.efi` / `Q8BUfsProbe.efi`、`Q8BStart.efi` + `DarwinBoot.efi`。
- **Milestone 2（已真机验证）**：`16 KiB` `arm64e` XNU + 轮询 UFSHCI `LBA 16..255` 日志 + ARMv8.2+ 指令陷阱模拟（`q8b_isa_emu.c`），真机启动至 APFS `IOMedia` 等待点。
- **Milestone 3a（已真机验证，单核 + 8 核全开 SMP）**：`NativeUfs` 复用 `CB[0]` 旁路，完整挂载签名 `OS`（`Macintosh HD`）、`SystemOS`、`App`，注册 `SoftwareAES`，`SHLOG001` v5 `BootLog` 零错误落盘，8 核（4×A78C + 4×X1C）原生 GICv3 SGI 全在线，停在缺少 Data 种子的预期门禁 `offline scratch Data mount failed: 2`。
- **Milestone 3b–5（进行中）**：生成 `data.dbr` 后推进 `/sbin/launchd` 与持久化 Data 卷，再接 GOP 桌面、USB DWC3、MDSS 与 Adreno 690。详见 [docs/milestones.md](./docs/milestones.md)。

## 目录结构

| 路径 | 职责 | Git 跟踪 |
| --- | --- | --- |
| `./board/` | `UniXNU` 板级配置、`SC8280XP` SoC 描述、补丁、`ShengUfs` 移植、`q8b_ufs_log.c`、`q8b_isa_emu.c` 与签名策略头 | 是 |
| `./firmware/` | 零依赖 freestanding AArch64 UEFI 探针（`probe/`）与 `Q8BStart.efi` 启动器（`loader/`） | 是 |
| `./specs/tla/` | 3 份 TLA+ 形式化规约（分区安全、UFS 权属交接、引导生命周期）与 `.cfg` | 是 |
| `./scripts/` | 分层统一入口 `./scripts/q8b.sh`（`00-env` → `50-verify`）与共享库 `lib/` | 是 |
| `./docs/` | 硬件实测清单、六层架构说明与里程碑记录 | 是 |
| `./third_party/pins.json` | 上游仓 `UniXNU` 与 `UniXNU-sheng` 精确 commit 锁定 | 是 |
| `./third_party/{UniXNU,UniXNU-sheng}/` | 上游源码与 IPSW/编译缓存 | 忽略 |
| `./backups/`、`./build/`、`./out/` | 原始 ESP/GPT 备份、构建中间产物、真机抓取日志 | 忽略 |

## 快速开始

```sh
# 1. 环境与工具链自检
./scripts/q8b.sh doctor

# 2. 按 pins.json 检出或核验上游依赖
./scripts/q8b.sh fetch

# 3. 运行全仓静态检查、ISA 模拟器单测、UEFI 编译与 3 份 TLA+ TLC 穷举验证
./scripts/q8b.sh verify-repo

# 4. 构建独立 UEFI 启动器/探针、DarwinBoot 与 XNU 内核
./scripts/q8b.sh build-uefi
./scripts/q8b.sh build-darwinboot
./scripts/q8b.sh build-kernel

# 5. 打包并校验 payload，执行 QEMU AAVMF 烟雾测试
./scripts/q8b.sh stage --profile smp
./scripts/q8b.sh qemu --profile smp

# 6. 刷写与真机单次引导（均支持 --dry-run）
./scripts/q8b.sh flash-esp --profile smp --dry-run
./scripts/q8b.sh boot-once --no-power
./scripts/q8b.sh harvest --tag run-smp
```

解锁 Milestone 3b（生成需要 `root` 保留属主的 APFS Data 种子）：

```sh
./scripts/q8b.sh make-data-seed --dry-run
```

## TLA+ 形式化校验

```sh
./scripts/q8b.sh verify-tla
```

`verify-tla` 会同时执行 TLC 全状态空间模型检验（0 错误、0 死锁）和面向代码/脚本的静态一致性核验，确保代码实现持续满足规约不变量。详见 [specs/tla/README.md](./specs/tla/README.md)。
