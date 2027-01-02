"""Shared QcomMacos build commands and the public unixnu CLI."""
import argparse
from functools import partial
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys

import install_options
from release_names import INSTALLER_PYZ
from artifact_publish import media_writer
from board_config import (DEFAULT_STORAGE, LEGACY_RESIDENT, RESIDENT, STORAGE, config_path,
                          parse_kv_config, read_selection)
from build_graph import Engine, Task, read_receipt, replace_text, workspace_lock
from build_plan import DEVICE, IPSW, STORAGE_GOALS, Plan, Workspace
from build_runner import Runner

ROOT = Path(__file__).resolve().parents[2]
CACHE = Path("build/receipts")
WORKSPACE_SCRIPTS = {
    "doctor": ("scripts/00-env/doctor.sh", "检查构建环境和固定版本的源码"),
    "fetch": ("scripts/00-env/fetch-deps.sh", "按 pins.json 准备上游源码"),
    "verify-repo": ("scripts/50-verify/verify-repo.sh", "运行项目全量验证"),
    "verify-tla": ("scripts/50-verify/verify-tla.sh", "校验 TLA+ 模型与源码约束"),
}


def show_command(runner, task):
    command, env = runner.command(task, preview=True)
    quoted = ("--profile", "--stage-dir", "--esp-image", "--out", "--out-dir", "--gpu",
              "--release", "--boot-mode", "scripts/40-deploy/qemu-fastboot-smoke.sh")
    words = []
    for key, value in task.environment.items():
        if key in env:
            shell_value = shlex.quote(value)
            if shell_value == value:
                shell_value = f'"{value}"'
            words.append(f"{key}={shell_value}")
    for index, arg in enumerate(command):
        if index and command[index - 1] in quoted and shlex.quote(arg) == arg:
            words.append(f'"{arg}"')
        else:
            words.append(shlex.quote(arg))
    print(" ".join(words))


def report(plan, reasons, output):
    rows = []
    for task in plan.tasks:
        row = dict(name=task.name, backend=task.backend, tools=task.tools, dependencies=task.dependencies,
                   inputs=list(map(str, task.inputs)), outputs=list(map(str, task.outputs)),
                   command=task.command, environment=task.environment)
        if reasons is not None:
            row["reasons"] = reasons[task.name]
        rows.append(row)
    if output == "json":
        selected = STORAGE if plan.storage == "both" else (plan.storage,)
        print(json.dumps(dict(target=plan.target.name, config=str(plan.target.config), downloads=str(plan.dl),
                              storage=plan.storage, transport=plan.transport, esp=str(plan.esp),
                              releases={disk: str(plan.release) for disk in selected},
                              installers={disk: str(plan.installer) for disk in selected},
                              release=str(plan.release), installer=str(plan.kit),
                              tasks=rows), indent=2))
        return
    print(f"{plan.target.config}  {plan.target.name}  storage={plan.storage}")
    for row in rows:
        deps = ", ".join(row["dependencies"])
        line = f'{row["name"]} [{row["backend"]}]'
        if deps:
            line += f"  <- {deps}"
        if reasons is not None:
            line += "  " + (", ".join(row["reasons"]) or "reuse")
        print(line)
        if reasons is None:
            for key in ("inputs", "outputs"):
                if row[key]:
                    print(f'  {key}  {", ".join(row[key])}')


def clean(preview=False):
    if preview:
        print(f'Invalidate component receipts in {CACHE}')
        return
    # Only invalidate receipts created by this engine. The worktree contains
    # independent boot captures, hand-imported baselines and private test seeds.
    with workspace_lock(ROOT):
        count = 0
        if CACHE.is_symlink():
            raise ValueError(f"Expected a local receipt directory: {CACHE}")
        for path in CACHE.glob("*.json"):
            if path.is_file() and not path.is_symlink() and read_receipt(path):
                path.unlink()
                count += 1
    print(f"[clean] Invalidated {count} local component receipts")


def run_graph(goals, env, *, view=None, output="text", commands=False, device_args=()):
    if output not in ("text", "json"):
        raise ValueError("BUILD_FORMAT must be text or json")
    plan = Plan(goals or {"os-release"}, env, device_args=device_args)
    runner = Runner(plan)
    engine = Engine(CACHE, runner)
    if commands:
        for task in plan.tasks:
            show_command(runner, task)
    elif view:
        reasons = engine.process(plan.tasks, explain=True) if view == "why" else None
        report(plan, reasons, output)
    else:
        with workspace_lock(ROOT):
            print(f"[target] {plan.target.name}  storage={plan.storage}", flush=True)
            engine.process(plan.tasks)
            for task in plan.tasks:
                if task.publish:
                    print(f"[ready] {task.name}  {task.publish[0]}", flush=True)


def config_name(value):
    name = value if value.endswith("_defconfig") else value + "_defconfig"
    return config_path(name).name


def show_names(names, machine):
    values = sorted(names)
    print(json.dumps(values, indent=2) if machine else "\n".join(values))


def target(action, name=None, *, storage=None, machine=False, preview=False):
    if action == "list":
        show_names((path.name for path in Path("configs").glob("*_defconfig") if path.is_file()), machine)
        return
    selection = Path(".qcom-macos-config")
    if action == "select":
        if storage is not None and storage not in STORAGE:
            raise ValueError("Save one storage preference: ufs or nvme")
        with media_writer(selection):
            if not name or storage is None:
                saved_name, previous = read_selection()
                name = name or saved_name
                storage = storage or previous
            path = config_path(RESIDENT if name == LEGACY_RESIDENT else name)
            settings = parse_kv_config(path)
            if storage == "nvme" and path.name != RESIDENT:
                raise ValueError("NVMe requires unixnu target select radxa-q8b-macos --storage nvme")
            if not preview:
                preference = f"QCOM_MACOS_STORAGE={storage}\n" if storage else ""
                replace_text(selection, path.name + "\n" + preference)
    else:
        saved_name, previous = read_selection()
        path = config_path(name or saved_name)
        settings = parse_kv_config(path)
        storage = storage or previous
    storage = storage or DEFAULT_STORAGE
    if machine:
        print(json.dumps(dict(config=path.name, storage=storage, settings=settings), indent=2))
    else:
        print(f"QCOM_MACOS_CONFIG={path.name}")
        print(f"QCOM_MACOS_STORAGE={storage}")
        if action == "show":
            for key, value in settings.items():
                print(f"{key}={value}")


def workspace_command(args, env):
    if args.command == "docker" and args.action == "build":
        full = args.stage == "full-xnu"
        image = env.get("QCOM_MACOS_DOCKER_FULL_IMAGE" if full else "QCOM_MACOS_DOCKER_IMAGE",
                        f"qcom-macos-builder:{args.stage}")
        cmd = ["docker", "build", "--target", args.stage, "-t", image, "-f", "docker/Dockerfile", "."]
        if args.dry_run:
            print(shlex.join(cmd))
        else:
            Path("docker/vendor").mkdir(parents=True, exist_ok=True)
            subprocess.run(cmd, check=True, env=env)
        return

    workspace = Workspace({"os-release"} if args.command == "prepare" else set(), env)
    runner = Runner(workspace)
    if args.command == "prepare":
        channel = args.transport or "edl"
        task = Task("prepare", (workspace.python, "-I", "-B", "scripts/00-env/prepare_release.py",
                                "--firmware-dir", args.firmware_dir or str(workspace.dl),
                                "--system-dir", args.system_dir or str(IPSW), "--transport", channel))
    elif args.command == "docker":
        task = Task("docker-shell", ("bash",), backend="docker")
    elif args.command in ("layout", "ufs-layout"):
        storage = "ufs" if args.command == "ufs-layout" else workspace.storage
        if storage == "both" or (args.command == "ufs-layout" and args.QCOM_MACOS_STORAGE == "nvme"):
            raise ValueError("Choose one storage medium for the layout")
        geometry = ("--disk", args.disk) if args.disk else ()
        task = Task("layout", (workspace.python, "-B", "scripts/lib/storage_geometry.py", storage, *geometry))
    else:
        script, _ = WORKSPACE_SCRIPTS[args.command]
        task = Task(args.command, ("bash", script), backend=workspace.backend)
    if args.dry_run:
        show_command(runner, task)
    elif args.command == "prepare":
        with workspace_lock(ROOT):
            runner.run(task)
    else:
        runner.run(task)


def options_parser():
    options = argparse.ArgumentParser(prog="unixnu", add_help=False, allow_abbrev=False)
    options.add_argument("--target", "--config", type=config_name, dest="QCOM_MACOS_CONFIG", metavar="NAME",
                         help="临时使用指定 defconfig")
    options.add_argument("--storage", choices=(*STORAGE, "both"), dest="QCOM_MACOS_STORAGE", action=install_options.SingleValue,
                         help="选择安装目标，正式发布包通用，target select 保存单盘偏好")
    options.add_argument("--backend", choices=("host", "docker"), dest="QCOM_MACOS_BACKEND", help="选择执行环境")
    options.add_argument("--out-dir", dest="QCOM_MACOS_OUT_DIR", metavar="DIR", help="交付根目录")
    options.add_argument("--dl-dir", dest="QCOM_MACOS_DL_DIR", metavar="DIR", help="下载和种子目录")
    options.add_argument("--release-dir", dest="QCOM_MACOS_INPUT_RELEASE", metavar="DIR", help="使用已有发布目录")
    options.add_argument("--install-dir", dest="OS_INSTALL_DIR", metavar="DIR", help="安装包目录")
    options.add_argument("--json", action="store_true", help="target、components、plan 或 why 输出 JSON")
    options.add_argument("--commands", action="store_true", help="只打印展开的命令")
    return options


def parse_args(argv):
    # Parse global options once, in any position, without subcommand defaults
    # resetting explicit values or changing the order of positional goals.
    options = options_parser()
    flags, words = options.parse_known_args(argv)
    parser = argparse.ArgumentParser(
        prog="unixnu", parents=[options], allow_abbrev=False,
        description="QcomMacos 构建、验证与安装。路径相对工具所在的仓库根目录。",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""常用命令
  unixnu target list
  unixnu target select radxa-q8b-macos --storage nvme
  unixnu prepare --firmware-dir DIR --system-dir DIR
  unixnu plan --backend docker --json
  unixnu build release --backend docker
  unixnu installer
  unixnu installer usb install --image-only
  unixnu install --storage ufs --transport cable --dry-run
  unixnu build recovery-rescue --release-dir DIR
  unixnu install --storage ufs --transport edl --dry-run
  unixnu update --storage nvme --transport tcp --dry-run
  unixnu repair --storage ufs --transport edl --dry-run
  unixnu nvme-probe""")
    commands = parser.add_subparsers(dest="command", title="命令", metavar="COMMAND",
                                     parser_class=partial(argparse.ArgumentParser, allow_abbrev=False))
    board = commands.add_parser("target", help="列出、选择或查看板级配置和存储偏好",
                                description="target select [NAME] [--storage ufs|nvme] 可分别保存板型或存储偏好")
    board.add_argument("action", choices=("list", "select", "show"))
    board.add_argument("name", nargs="?", type=config_name, help="defconfig 名称，可省略 _defconfig")
    commands.add_parser("components", help="列出当前配方与可构建的组合目标")
    for name, help_text in (("plan", "查看组件、依赖和输入输出"), ("why", "解释缓存命中与重建原因"),
                            ("build", "按依赖顺序构建一个或多个组件")):
        command = commands.add_parser(name, help=help_text, description=help_text,
                                      epilog="--storage {ufs,nvme,both} 覆盖本次选择，缺省读取 target select 的偏好")
        command.add_argument("components", nargs="*", metavar="COMPONENT",
                             help="默认 os-release，常用 release、boot-image、recovery-media、verify-release")
        command.add_argument("--recovery-data", metavar="SIMG", help="指定已校验的空白 APFS 卷，默认在板端制卷")
        command.add_argument("--recovery-disk", metavar="SECTOR:COUNT", help="有线安装包匹配的原生扇区字节数和总数")
        command.add_argument("--recovery-source", metavar="SOURCE",
                             help="指定原始系统镜像或分段目录，recovery-rescue 和 recovery-reset 还可直接使用 SYSTEM.IDX")
        command.add_argument("--boot-version", metavar="N", type=int, help="为 J3 同版双槽安装盘或更新包指定非零版本")
        command.add_argument("--system-url", metavar="URL", help="写入 Installer 的 Apple IPSW 公开地址")
        if name == "build":
            command.add_argument("-n", "--dry-run", action="store_true", help="只打印构建命令")
    for name, (_, help_text) in WORKSPACE_SCRIPTS.items():
        commands.add_parser(name, help=help_text)
    prepare = commands.add_parser("prepare", help="在 macOS 准备正式构建的源码、固件和系统原件",
                                  description="在 macOS 获取锁定依赖，按摘要导入缺少的原件并编译 DarwinBoot。")
    prepare.add_argument("--firmware-dir", metavar="DIR", help="板级原件所在的目录，默认使用下载目录")
    prepare.add_argument("--system-dir", metavar="DIR", help="三份系统 DMG 所在的目录，默认使用项目 IPSW 缓存")
    prepare.add_argument("--transport", choices=("edl", "tcp", "cable"), action=install_options.SingleValue,
                         help="默认准备 USB 和 TCP4，tcp 允许省略 Firehose")
    for name in ("layout", "ufs-layout"):
        layout = commands.add_parser(name, help="按实盘扇区大小和数量计算 GPT v3 布局")
        layout.add_argument("--disk", metavar="SIZE:COUNT", help="原生扇区字节数:扇区总数，可带板端指纹")
    boot = commands.add_parser("ram-boot", help="在内存启动或连接 USB Fastboot，可选只读识盘")
    source = boot.add_mutually_exclusive_group(required=True)
    source.add_argument("--ram-manifest", metavar="JSON", action=install_options.SingleValue,
                        help="Q8B 厂商 flashless 启动清单")
    source.add_argument("--attach", action="store_true", help="连接已启动的 RadxaQ8BRamFastboot.efi")
    boot.add_argument("--location", action=install_options.SingleValue, help="EDL 下载口标识")
    mode = boot.add_mutually_exclusive_group()
    mode.add_argument("--yes", action="store_true", help="执行 RAM 引导并确认 USB 协议应答")
    mode.add_argument("--dry-run", action="store_true", help="只核对本地映像和清单（默认）")
    commands.add_parser("installer", help="运行已构建的 QcomMacos Installer，后续参数原样传入")
    for action, text in (("install", "重建分区，板端快速格式化 Data"), ("update", "同版系统更新 EFI"),
                         ("repair", "从同版安装包修复 EFI，保留 Data"), ("reset", "同版重置，清空账户和文件")):
        for prefix in ("", "ufs-", "nvme-", "os-"):
            label = {"ufs-": "UFS", "nvme-": "NVMe"}.get(prefix, "--storage ufs|nvme")
            help_text = f"{text}（{label}，默认预演）"
            command = commands.add_parser(prefix + action, help=help_text, description=help_text)
            install_options.add_options(command, action)
    for name, help_text in (("nvme-probe", "只读查询 J3 上的 NVMe 容量及分区"),
                            ("nvme-capture", "只读回收 NVMe 启动回执，核对相邻两次冷启动")):
        command = commands.add_parser(name, help=help_text, description=help_text)
        command.add_argument("--location", action=install_options.SingleValue, help="macOS USB locationID 或 Linux sysfs 端口")
        if name == "nvme-capture":
            command.add_argument("--output", required=True, help="本次启动回执的新目录")
            command.add_argument("--previous", help="前一次冷启动的回执目录")
    docker = commands.add_parser("docker", help="构建镜像或进入容器 Shell")
    docker.add_argument("action", choices=("build", "shell"))
    docker.add_argument("stage", choices=("sdk-lite", "full-xnu"), nargs="?")
    commands.add_parser("clean-build", help="清除组件构建记录，保留产物")
    for name in (*WORKSPACE_SCRIPTS, "prepare", "docker", "layout", "ufs-layout", "clean-build"):
        commands.choices[name].add_argument("-n", "--dry-run", action="store_true", help="只显示操作")

    if not words or words == ["help"]:
        parser.print_help()
        parser.exit()
    if words[0] == "list-configs":
        words[:1] = ["target", "list"]
    elif words[0] == "defconfig":
        words[:1] = ["target", "select"]
    elif not words[0].startswith("-") and words[0] not in commands.choices:
        words.insert(0, "build")
    args = parser.parse_args(words, namespace=flags)
    if args.json and args.command not in ("plan", "why", "target", "components"):
        parser.error("--json requires target, components, plan or why")
    if args.commands and (args.json or args.command in ("target", "components")):
        parser.error("--commands requires a command preview without --json")
    if args.command == "docker":
        if args.action == "shell" and args.stage:
            parser.error("docker shell uses QCOM_MACOS_DOCKER_IMAGE")
        args.stage = args.stage or "sdk-lite"
    return args


def dispatch(argv, env):
    if argv[:1] == ["installer"]:
        directory = Path(env.get("OS_INSTALL_DIR") or Path(env.get("QCOM_MACOS_OUT_DIR", "out")) / "install")
        kit = directory / INSTALLER_PYZ
        if not kit.is_file():
            raise ValueError(f"缺少 {kit}，请先运行 ./unixnu build release")
        subprocess.run([sys.executable, "-I", "-B", str(kit), *argv[1:]], check=True)
        return
    args = parse_args(argv)
    for key in ("QCOM_MACOS_CONFIG", "QCOM_MACOS_STORAGE", "QCOM_MACOS_BACKEND", "QCOM_MACOS_OUT_DIR", "QCOM_MACOS_DL_DIR",
                "QCOM_MACOS_INPUT_RELEASE", "OS_INSTALL_DIR"):
        value = getattr(args, key)
        if value is not None:
            if not value:
                raise ValueError(f"{key} cannot be empty")
            env[key] = value
    if args.QCOM_MACOS_CONFIG:
        env["QCOM_MACOS_CONFIG_EXPLICIT"] = "1"
    if args.OS_INSTALL_DIR:
        env["OS_INSTALL_DIR_EXPLICIT"] = "1"
    if args.command == "components":
        plan = Plan(set(), env)
        show_names((plan.recipes.keys() | plan.aliases().keys() | STORAGE_GOALS.keys()) - DEVICE, args.json)
    elif args.command == "target":
        if args.action == "select":
            if args.QCOM_MACOS_CONFIG or not (args.name or args.QCOM_MACOS_STORAGE):
                raise ValueError("Use unixnu target select [NAME] [--storage ufs|nvme]")
            target("select", args.name, storage=args.QCOM_MACOS_STORAGE, machine=args.json)
        else:
            if args.name:
                raise ValueError("Only target select accepts a name")
            target(args.action, env.get("QCOM_MACOS_CONFIG"), storage=env.get("QCOM_MACOS_STORAGE"), machine=args.json)
    elif args.command in ("build", "plan", "why"):
        goals = set(args.components)
        if args.system_url is not None:
            if goals and not goals & {"release", "os-release", "os-package", "nvme-release", "ufs-release", "cable-release"}:
                raise ValueError("--system-url 仅用于发布 Installer")
            env["QCOM_MACOS_PUBLISH_URL"] = args.system_url
        if args.boot_version is not None:
            if not 0 < args.boot_version < 1 << 64:
                raise ValueError("--boot-version must be a positive uint64")
            if not goals & {"boot-update", "boot-slots", "recovery-media", "recovery-rescue"}:
                raise ValueError("--boot-version requires boot-update, boot-slots, recovery-media or recovery-rescue")
            env["QCOM_MACOS_BOOT_VERSION"] = str(args.boot_version)
        for field, allowed in (("data", {"recovery-media", "recovery-kit"}), ("disk", {"recovery-kit"}),
                               ("source", {"recovery-media", "recovery-rescue", "recovery-reset"})):
            value = getattr(args, "recovery_" + field)
            if value is not None:
                if not value or not goals & allowed:
                    raise ValueError(f"--recovery-{field} requires {' or '.join(sorted(allowed))}")
                env["QCOM_MACOS_RECOVERY_" + field.upper()] = value
        if args.command == "build" and goals & DEVICE:
            raise ValueError("Device operations must run separately from build")
        view = None if args.command == "build" else args.command
        run_graph(goals, env, view=view, output="json" if args.json else "text",
                  commands=args.commands or getattr(args, "dry_run", False))
    elif args.command == "ram-boot":
        from cable_fastboot import select_ram_disk, start_ram
        if args.QCOM_MACOS_STORAGE == "both" or (args.attach and args.location):
            raise ValueError("Select at most one disk. --location applies to the EDL stage only")
        manifest = Path(args.ram_manifest) if args.ram_manifest else None
        efi = Path("build/firmware/RadxaQ8BRamFastboot.efi")
        try:
            with workspace_lock(ROOT):
                client = start_ram(efi, manifest, location=args.location, dry_run=args.commands or not args.yes)
                if args.QCOM_MACOS_STORAGE:
                    if client:
                        select_ram_disk(client, args.QCOM_MACOS_STORAGE)
                    else:
                        print(f"[plan] Read-only storage probe: {args.QCOM_MACOS_STORAGE}")
        except RuntimeError as exc:
            raise ValueError(str(exc)) from exc
    elif args.command in ("nvme-probe", "nvme-capture"):
        flags = []
        if args.location is not None:
            flags.extend(("--location", args.location))
        if args.command == "nvme-capture":
            flags.extend(("--output", args.output))
            if args.previous:
                flags.extend(("--previous", args.previous))
        run_graph({args.command}, env, commands=args.commands, device_args=flags)
    elif args.command in DEVICE:
        run_graph({args.command}, env, commands=args.commands, device_args=args)
    elif args.command == "clean-build":
        clean(args.dry_run or args.commands)
    else:
        args.dry_run = args.dry_run or args.commands
        workspace_command(args, env)


def project_environment():
    env = dict(os.environ)
    # Normalize old CI and shell variables once, at the public boundary.
    for name in tuple(env):
        if name.startswith("Q8B_"):
            suffix = name[4:]
            prefix = "RADXA_Q8B_" if suffix in ("UART", "POWER_PORT", "ADB_SERIAL", "ADRENO_FIRMWARE", "VIDEO_FIRMWARE") else "QCOM_MACOS_"
            env.setdefault(prefix + suffix, env.pop(name))
    # Refresh defaults exported by envsetup, preserving explicit overrides.
    previous = env.get("QCOM_MACOS_TOP")
    if previous and Path(previous).resolve() != ROOT:
        for key, folder in (("QCOM_MACOS_DL_DIR", "dl"), ("QCOM_MACOS_OUT_DIR", "out")):
            if env.get(key) == str(Path(previous) / folder):
                env.pop(key)
    env["QCOM_MACOS_TOP"] = str(ROOT)
    for key in ("CONFIG", "STORAGE"):
        inherited = env.pop("QCOM_MACOS_ENV_" + key, None)
        field = "QCOM_MACOS_" + key
        if inherited and inherited == env.get(field) and env.get(field + "_EXPLICIT") != "1":
            env.pop(field)
    return env


def main(command=dispatch):
    try:
        os.chdir(ROOT)
        command(sys.argv[1:], project_environment())
    except ValueError as exc:
        print(f"unixnu: {exc}", file=sys.stderr)
        return 2
    except (OSError, subprocess.CalledProcessError) as exc:
        print(f"unixnu: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    return 0
