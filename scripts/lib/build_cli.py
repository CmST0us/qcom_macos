"""Shared Q8B build commands and the public unixnu CLI."""
import argparse
from functools import partial
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys

from board_config import config_path, parse_kv_config, selected_config
from build_graph import Engine, Task, read_receipt, replace_text, workspace_lock
from build_plan import DEVICE, IPSW, NVME_DEVICE, Plan, Workspace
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
        print(json.dumps(dict(target=plan.target.name, config=str(plan.target.config), downloads=str(plan.dl),
                              release=str(plan.release), installer=str(plan.kit), tasks=rows), indent=2))
        return
    print(f"{plan.target.config}  {plan.target.name}")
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
            print(f"[target] {plan.target.name}", flush=True)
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


def target(action, name=None, *, machine=False, preview=False):
    if action == "list":
        show_names((path.name for path in Path("configs").glob("*_defconfig") if path.is_file()), machine)
        return
    path = config_path(name or selected_config())
    settings = parse_kv_config(path)
    if action == "select" and not preview:
        replace_text(Path(".q8b-config"), path.name + "\n")
    if machine:
        print(json.dumps(dict(config=path.name, settings=settings), indent=2))
    else:
        print(f"Q8B_CONFIG={path.name}")
        if action == "show":
            for key, value in settings.items():
                print(f"{key}={value}")


def workspace_command(args, env):
    if args.command == "docker" and args.action == "build":
        full = args.stage == "full-xnu"
        image = env.get("Q8B_DOCKER_FULL_IMAGE" if full else "Q8B_DOCKER_IMAGE",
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
        task = Task("prepare", (workspace.python, "-I", "-B", "scripts/00-env/prepare_release.py",
                                "--firmware-dir", args.firmware_dir or str(workspace.dl),
                                "--system-dir", args.system_dir or str(IPSW)))
    elif args.command == "docker":
        task = Task("docker-shell", ("bash",), backend="docker")
    elif args.command == "ufs-layout":
        task = Task("ufs-layout", (workspace.python, "-B", "scripts/lib/ufs_layout.py"))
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
    options.add_argument("--target", "--config", type=config_name, dest="Q8B_CONFIG", metavar="NAME",
                         help="临时使用指定 defconfig")
    options.add_argument("--backend", choices=("host", "docker"), dest="Q8B_BACKEND", help="选择执行环境")
    options.add_argument("--out-dir", dest="Q8B_OUT_DIR", metavar="DIR", help="交付根目录")
    options.add_argument("--dl-dir", dest="Q8B_DL_DIR", metavar="DIR", help="下载和种子目录")
    options.add_argument("--release-dir", dest="RESIDENT_RELEASE", metavar="DIR", help="使用已有发布目录")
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
        description="Q8B macOS 构建、验证与安装。路径相对工具所在的仓库根目录。",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""常用命令
  unixnu target list
  unixnu prepare --firmware-dir DIR --system-dir DIR
  unixnu plan --backend docker --json
  unixnu build firmware stage
  unixnu why firmware
  unixnu build --backend docker
  unixnu os-install --dry-run
  unixnu build nvme-release --backend docker
  unixnu nvme-probe""")
    commands = parser.add_subparsers(dest="command", title="命令", metavar="COMMAND",
                                     parser_class=partial(argparse.ArgumentParser, allow_abbrev=False))
    board = commands.add_parser("target", help="列出、选择或查看板级配置")
    board.add_argument("action", choices=("list", "select", "show"))
    board.add_argument("name", nargs="?", type=config_name, help="select 需要指定 defconfig")
    commands.add_parser("components", help="列出当前配方与可构建的组合目标")
    for name, help_text in (("plan", "查看组件、依赖和输入输出"), ("why", "解释缓存命中与重建原因"),
                            ("build", "按依赖顺序构建一个或多个组件")):
        command = commands.add_parser(name, help=help_text, description=help_text)
        command.add_argument("components", nargs="*", metavar="COMPONENT",
                             help="默认 os-release，常用 firmware、kernel、stage、esp-image、release、os-package")
        if name == "build":
            command.add_argument("-n", "--dry-run", action="store_true", help="只打印构建命令")
    for name, (_, help_text) in WORKSPACE_SCRIPTS.items():
        commands.add_parser(name, help=help_text)
    prepare = commands.add_parser("prepare", help="在 macOS 准备正式构建的源码、固件和系统原件",
                                  description="在 macOS 获取锁定依赖，按摘要导入缺少的原件并编译 DarwinBoot。")
    prepare.add_argument("--firmware-dir", metavar="DIR", help="板级原件所在的目录，默认使用下载目录")
    prepare.add_argument("--system-dir", metavar="DIR", help="三份系统 DMG 所在的目录，默认使用项目 IPSW 缓存")
    commands.add_parser("ufs-layout", help="查看 UFS 分区布局")
    for name, help_text in (("nvme-probe", "只读查询 J3 上的 NVMe 容量及分区"),
                            ("nvme-capture", "只读回收 NVMe 启动回执，核对相邻两次冷启动"),
                            ("nvme-install", "在 J3 上安装 macOS 并新建全容量 APFS Data"),
                            ("nvme-update", "核验同版系统并更新 J3 的 EFI，保留 Data")):
        command = commands.add_parser(name, help=help_text, description=help_text)
        command.add_argument("--location", help="macOS USB locationID 或 Linux sysfs 端口")
        if name == "nvme-capture":
            command.add_argument("--output", required=True, help="本次启动回执的新目录")
            command.add_argument("--previous", help="前一次冷启动的回执目录")
        if name in ("nvme-install", "nvme-update"):
            command.add_argument("--tcp", metavar="BOARD_IP", help="使用目标板 UEFI 有线 IPv4 地址")
            command.add_argument("--peer-ip", help="使用源地址转换时，板端看到的发送主机 IPv4 地址")
            command.add_argument("--disk", help="板端 Q8BNvmeInstall.efi 打印的扇区大小:扇区数:指纹")
            group = command.add_mutually_exclusive_group()
            group.add_argument("--yes", action="store_true", help="写入已指定的 NVMe")
            group.add_argument("--dry-run", action="store_true", help="仅核验本地镜像（默认）")
        if name == "nvme-install":
            command.add_argument("--data-image", help="预制的匹配容量的新 APFS 稀疏卷，默认在 Mac 上自动制卷")
    docker = commands.add_parser("docker", help="构建镜像或进入容器 Shell")
    docker.add_argument("action", choices=("build", "shell"))
    docker.add_argument("stage", choices=("sdk-lite", "full-xnu"), nargs="?")
    commands.add_parser("clean-build", help="清除组件构建记录，保留产物")
    for name in (*WORKSPACE_SCRIPTS, "prepare", "docker", "ufs-layout", "clean-build"):
        commands.choices[name].add_argument("-n", "--dry-run", action="store_true", help="只显示操作")
    for name, help_text in (("os-install", "首装并初始化空白 Data"), ("os-update", "更新兼容系统的 EFI")):
        command = commands.add_parser(name, help=help_text, description=help_text + "。默认预演。")
        command.add_argument("--location", help="指定 USB 物理位置")
        command.add_argument("--media", help="指定系统 .simg.xz 介质")
        write = command.add_mutually_exclusive_group()
        write.add_argument("--yes", action="store_true", help="执行设备写入")
        write.add_argument("--dry-run", action="store_true", help="运行安装器预演")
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
            parser.error("docker shell uses Q8B_DOCKER_IMAGE")
        args.stage = args.stage or "sdk-lite"
    return args


def dispatch(argv, env):
    args = parse_args(argv)
    for key in ("Q8B_CONFIG", "Q8B_BACKEND", "Q8B_OUT_DIR", "Q8B_DL_DIR", "RESIDENT_RELEASE", "OS_INSTALL_DIR"):
        value = getattr(args, key)
        if value is not None:
            if not value:
                raise ValueError(f"{key} cannot be empty")
            env[key] = value
    if args.Q8B_CONFIG:
        env["Q8B_CONFIG_EXPLICIT"] = "1"
    if args.command == "components":
        plan = Plan(set(), env)
        show_names(plan.recipes.keys() | plan.aliases().keys(), args.json)
    elif args.command == "target":
        if args.action == "select":
            if not args.name or args.Q8B_CONFIG:
                raise ValueError("Use unixnu target select NAME")
        elif args.name:
            raise ValueError("Only target select accepts a name")
        target(args.action, args.name or env.get("Q8B_CONFIG"), machine=args.json)
    elif args.command in ("build", "plan", "why"):
        goals = set(args.components)
        if args.command == "build" and goals & DEVICE:
            raise ValueError("Device operations must run separately from build")
        view = None if args.command == "build" else args.command
        run_graph(goals, env, view=view, output="json" if args.json else "text",
                  commands=args.commands or getattr(args, "dry_run", False))
    elif args.command in NVME_DEVICE:
        flags = []
        if args.location is not None:
            flags.extend(("--location", args.location))
        if args.command == "nvme-capture":
            flags.extend(("--output", args.output))
            if args.previous:
                flags.extend(("--previous", args.previous))
        if args.command in ("nvme-install", "nvme-update"):
            if args.peer_ip is not None and args.tcp is None:
                raise ValueError("--peer-ip requires --tcp")
            if (args.tcp is None) != (args.disk is None) or (args.tcp is not None and args.location is not None):
                raise ValueError("Use --tcp BOARD_IP and --disk together, or --location for EDL")
            if args.tcp is not None:
                flags.extend(("--tcp", args.tcp, "--disk", args.disk))
                if args.peer_ip is not None:
                    flags.extend(("--peer-ip", args.peer_ip))
            flags.append("--yes" if args.yes else "--dry-run")
        if getattr(args, "data_image", None) is not None:
            flags.extend(("--data-image", args.data_image))
        run_graph({args.command}, env, commands=args.commands, device_args=flags)
    elif args.command in ("os-install", "os-update"):
        flags = ["--yes"] if args.yes else ["--dry-run"]
        if args.location is not None:
            flags.extend(("--location", args.location))
        if args.media is not None:
            flags.extend(("--media", args.media))
        run_graph({args.command}, env, commands=args.commands, device_args=flags)
    elif args.command == "clean-build":
        clean(args.dry_run or args.commands)
    else:
        args.dry_run = args.dry_run or args.commands
        workspace_command(args, env)


def project_environment():
    env = dict(os.environ)
    # Refresh defaults exported by envsetup, preserving explicit overrides.
    previous = env.get("Q8B_TOP")
    if previous and Path(previous).resolve() != ROOT:
        for key, folder in (("Q8B_DL_DIR", "dl"), ("Q8B_OUT_DIR", "out")):
            if env.get(key) == str(Path(previous) / folder):
                env.pop(key)
    env["Q8B_TOP"] = str(ROOT)
    inherited = env.pop("Q8B_ENV_CONFIG", None)
    if inherited and inherited == env.get("Q8B_CONFIG") and env.get("Q8B_CONFIG_EXPLICIT") != "1":
        env.pop("Q8B_CONFIG")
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
