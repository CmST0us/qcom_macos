#!/usr/bin/env python3
"""Build, preflight and observe one tagged Q8B development trial."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stdout
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
from threading import Lock
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from m3b_trial import TRIAL, stage_trial, trial_lock  # noqa: E402
from m4_guide import SetupGuide  # noqa: E402
from m4_ram import snapshot_mode  # noqa: E402
from m4_signin import persistent_login  # noqa: E402
from m4_timeline import CAPTURES, has_volume_error, summarize, summarize_window  # noqa: E402

DEVICE = runpy.run_path(str(Path(__file__).with_name("m3b-device.py")))
CONSOLE = runpy.run_path(str(Path(__file__).with_name("m4-console.py")))
REPORT = runpy.run_path(str(ROOT / "scripts/50-verify/m4-replay.py"))
WINDOWS = {"display": 150, "setup": 300, "account": 720, "desktop": 300, "signin": 300, "full": 1440}
GUIDES = ("off", "chooser", "form")


def parameters(goal, seconds, seed, *, snapshot="", usb="0", gpu="0", dpu="0", motion="0"):
    if gpu not in ("0", "1", "2", "3", "4"):
        raise ValueError("M5_GPU 需要为 0、1、2、3 或 4")
    if gpu != "0" and (goal not in ("display", "desktop") or snapshot):
        raise ValueError("M5_GPU 仅用于关闭快照的 display 或 desktop RAM 试验")
    if dpu not in ("0", "1", "2", "3") or (dpu != "0" and gpu != "4"):
        raise ValueError("M5_DPU 为 0、1、2 或 3，启用时需要 M5_GPU=4")
    if motion not in ("0", "1") or (motion == "1" and (goal != "desktop" or dpu not in ("2", "3"))):
        raise ValueError("M5_MOTION=1 需要 M5_DPU=2 或 3 的独立 RAM 桌面")
    if usb not in ("0", "1"):
        raise ValueError("M4_USB 需要为 0 或 1")
    if usb == "1" and (goal not in ("display", "desktop") or snapshot):
        raise ValueError("M4_USB=1 仅用于关闭快照的 display 或 desktop RAM 试验")
    if snapshot and (snapshot not in ("save", "restore") or goal not in ("desktop", "display")
                     or (goal == "display" and seed)):
        raise ValueError("M4_SNAPSHOT=save 或 restore 仅用于独立 desktop 或原始种子的 display")
    if goal == "desktop" and not seed:
        raise ValueError("桌面短测需要已配置管理员的 M4_RAM_SEED")
    if seed and goal not in ("display", "account", "desktop", "full"):
        raise ValueError("独立试验种子仅用于 display、account、desktop 或 full")
    if seed and (not re.fullmatch(r"[a-zA-Z0-9_./-]+", seed) or Path(seed).is_absolute()
                 or ".." in Path(seed).parts or not (ROOT / seed).is_file()
                 or not (ROOT / seed).resolve().is_relative_to(ROOT)):
        raise ValueError("请指定项目内的 M4_RAM_SEED 相对文件路径")
    trace = "activation" if goal == "setup" else "auth"
    maximum = 840 if trace == "activation" else 1440
    if not 100 <= seconds <= maximum:
        raise ValueError(f"{goal} 试验观察窗口为 100–{maximum} 秒")
    return {"M4_GOAL": goal, "M4_SESSION": "signin" if goal == "signin" else "setup",
            "M4_USB": int(usb), "M5_GPU": int(gpu), "M5_DPU": int(dpu), "M5_MOTION": int(motion),
            "M4_SNAPSHOT": snapshot,
            "M4_TRACE": trace, "M4_UART": 1, "M4_MEMORY_MIB": 12256, "M3B_SECONDS": seconds,
            "M4_RAM_SEED": seed, "M4_RAM_FIRST_INSTALL": int(bool(seed) and goal != "desktop")}


def make(*args):
    command = [os.getenv("Q8B_MAKE", "make"), "--no-print-directory", *args]
    subprocess.run(command, cwd=ROOT, check=True)


class BenchOutput:
    """A closed progress pipe must not interrupt the supply or recovery."""
    def __init__(self, stream):
        self.stream = stream

    def write(self, text):
        if self.stream:
            try:
                return self.stream.write(text)
            except OSError:
                self.stream = None
        return len(text)

    def flush(self):
        if self.stream:
            try:
                self.stream.flush()
            except OSError:
                self.stream = None


class Timing:
    def __init__(self):
        self.start = time.monotonic()
        self.times = {}
        self.lock = Lock()

    def record(self, stage, trial=None, window=None):
        with self.lock:
            if stage in self.times:
                return
            elapsed = round(time.monotonic() - self.start, 3)
            self.times[stage] = elapsed
            print(f"[M4 +{elapsed:.3f}s] {stage}", flush=True)
        if stage == "log":
            # Early feedback is advisory. Keep collecting the ESP, Data and
            # frame even when this particular boot has incomplete telemetry.
            REPORT["print_row"](summarize_window(trial, window))

    def live(self, row):
        self.record("uart")
        fields = dict(re.findall(rb"\b([a-z0-9]+)=(\d+)\b", row))
        for key in ("frame", "chooser", "setup", "createerr", "geterr", "acctdone", "finder", "dock"):
            if fields.get(key.encode(), b"0") != b"0":
                self.record(key)

    def shutdown(self, event):
        if event == "bench_ready" or ("poweroff" in self.times and
                                     "power_on" not in self.times and "auto_boot" not in self.times):
            self.record(event)

    def save(self, tag, goal, passed):
        directory = CAPTURES / tag
        if not directory.is_dir():
            directory = TRIAL / tag
        if not directory.is_dir() or directory.is_symlink():
            return
        report = {"tag": tag, "goal": goal, "passed": passed, "elapsed_s": self.times}
        path = directory / "timing.json"
        with tempfile.NamedTemporaryFile(mode="w", dir=directory) as stream:
            json.dump(report, stream, indent=2)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
            os.link(stream.name, path)
        print("[M4 计时]", path.relative_to(ROOT))


def check_gpu_trial(trial, words, gpu):
    selectors = [word for word in words if word.partition("=")[0] == "q8b-gpu"]
    metal = [word for word in words if word.partition("=")[0] == "q8b-metal"]
    if (trial.get("metal_device_check", False) is not (gpu == 4)
            or trial.get("metal_shader_test", False) is not (gpu == 4)
            or trial.get("gpu_drain_report", False) is not (gpu in (3, 4))):
        raise ValueError("M5_GPU 自测或关机回执能力与内核和图形组件不符，请重新构建")
    if not gpu:
        if "gpu_mode" in trial or selectors or (metal and metal != ["q8b-metal=1"]):
            raise ValueError("M5_GPU=0 的试验清单含有未授权的 GPU 配置")
        return
    if (type(trial.get("gpu_mode")) is not int or trial["gpu_mode"] != gpu
            or selectors != [f"q8b-gpu={gpu}"] or metal != [f"q8b-metal={2 if gpu == 4 else 1}"]):
        raise ValueError("试验清单与 M5_GPU 选择不一致")
    required = {"q8b-ram=1", "data-persist=0", "q8b-login-trace=1", "q8b-uart=1"}
    if (trial.get("memory_mib") != 12256 or trial.get("display") is not True
            or trial.get("login_log") is not True or not required.issubset(words)
            or len({word.partition("=")[0] for word in words}) != len(words)):
        raise ValueError("M5_GPU 需要 12256 MiB、串口和 auth 诊断的 RAM 图形试验")


def prepare(config, jobs, timing, preflight):
    with stage_trial(TRIAL) as work:
        make("_m4-pack", "M3B_TRIAL_DIR=" + str(work.relative_to(ROOT)),
             *(f"{key}={value}" for key, value in config.items()))
        trial = json.loads((work / "trial.json").read_bytes())
        words = trial["boot_args"].split()
        if (not re.fullmatch(r"m3b-[0-9a-f]{8}", trial["tag"])
                or trial.get("profile") != "m3b-resume" or trial.get("delta_format") != "QFD3"
                or ("autoreset=" + str(config["M3B_SECONDS"])) not in words):
            raise ValueError("试验清单与本轮参数不一致")
        usb = [word for word in words if word.partition("=")[0] == "q8b-usb"]
        if usb != (["q8b-usb=1"] if config.get("M4_USB") else []):
            raise ValueError("试验清单与 M4_USB 选择不一致")
        gpu = config.get("M5_GPU", 0)
        check_gpu_trial(trial, words, gpu)
        motion = bool(config.get("M5_MOTION"))
        if (any(trial.get(flag, False) is not motion for flag in ("motion_test", "motion_report"))
                or (trial.get("motion_seconds") != (26 if motion else None))):
            raise ValueError("试验清单与 M5_MOTION 选择不一致")
        dpu = config.get("M5_DPU", 0)
        selected = [word for word in words if word.partition("=")[0] in ("q8b-dpu", "vmm-hide")]
        keys = {word.partition("=")[0] for word in words}
        if (("dpu_mode" in trial) != bool(dpu)
                or type(trial.get("dpu_mode", 0)) is not int or trial.get("dpu_mode", 0) != dpu
                or selected != ([f"q8b-dpu={dpu}", "vmm-hide=WindowServer"] if dpu else [])
                or (dpu and "dpu-scanout=0" not in words)
                or ((dpu or "gop-hw-vblank" in keys) and f"gop-hw-vblank={int(dpu == 3)}" not in words)
                or (dpu == 3 and ("vsync=60" not in words or "offline-legacy-transfer" in keys))
                or (dpu and "fb-gpu" in keys and "fb-gpu=0" not in words)):
            raise ValueError("试验清单与 M5_DPU 选择不一致")
        if (CAPTURES / trial["tag"]).exists():
            raise ValueError("本次试验标签已被使用，请重新打包")
        if snapshot_mode(trial) != (config.get("M4_SNAPSHOT") or None):
            raise ValueError("试验清单与快照选择不一致")
        if not (trial.get("uart_ethernet") and trial.get("shot_stats") and trial.get("live_progress")):
            target = "m5-kernel" if gpu else "m3b-kernel"
            raise ValueError(f"请执行 make {target}，更新串口网络、实时观察和抓帧统计")
        if config["M4_SESSION"] == "signin":
            if not persistent_login(trial):
                raise ValueError("需要已初始化的持久卷登录配置")
        elif trial.get("ram_trial") != "setup" or persistent_login(trial):
            raise ValueError("需要独立 RAM 试验配置")
        expected_layout = os.getenv("M4_EXPECT_LAYOUT")
        if expected_layout and trial.get("ram_layout") != expected_layout:
            raise ValueError("初装试验卷布局与 M4_EXPECT_LAYOUT 不符")
        expected_seed = os.getenv("M4_EXPECT_SEED_SHA256")
        if expected_seed and trial.get("ram_seed_sha256") != expected_seed:
            raise ValueError("试验镜像与 M4_EXPECT_SEED_SHA256 不符")
    timing.record("packed")
    print(f"[M4] {trial['tag']}，{config['M3B_SECONDS']} 秒，{config['M4_TRACE']}")

    def verify_qemu():
        make(f"-j{jobs}", "qemu-m4", "m4-slirp")
        timing.record("qemu_checked")

    with ThreadPoolExecutor(max_workers=1) as pool:
        qemu = pool.submit(verify_qemu)
        binding = DEVICE["execute"]("check")
        timing.record("board_checked")
        # Only the full cycle needs the before digest. Keep the binding in
        # memory under trial_lock, and recheck it before publication.
        prefetched = None
        if not preflight:
            prefetched = binding, DEVICE["store_digest"]()
            timing.record("data_read")
        qemu.result()
        timing.record("preflight")
    return trial, prefetched


def run_board(trial, timing, guide, prefetched):
    with CONSOLE["session"](trial, os.getenv("Q8B_UART"), True) as connection:
        shutdown = DEVICE["BenchShutdown"](timing.shutdown)
        with ThreadPoolExecutor(max_workers=1) as pool:
            worker = pool.submit(DEVICE["execute"], "run", progress=timing.record,
                                 prefetched=prefetched, shutdown=shutdown)
            try:
                CONSOLE["monitor"](*connection, finished=worker.done, on_live=timing.live, guide=guide,
                                   on_shutdown=shutdown.observe)
            except KeyboardInterrupt:
                print("已退出串口输入，等待本轮有序重启及回收")
            worker.result()
    timing.record("recovered")


def check_goal(goal, row):
    if goal in ("setup", "account", "full") and row["setup_stable_s"] is None:
        raise ValueError("设置助理缺少同一 PID 的三次连续观测")
    if goal in ("account", "desktop", "signin", "full"):
        expected = {"account": 0, "desktop": 17, "signin": 18, "full": 0}[goal]
        if row["account_exit_code"] != expected:
            raise ValueError(f"账户观察器需要退出码 {expected}")
        if (has_volume_error(row)
                or row.get("other_login_failure_kind") or row.get("od_unlock_read_error_s") is not None
                or row["od_unlock_write_error_s"] is not None
                or row["od5103_s"] is not None or row["pam9_s"] is not None):
            raise ValueError("已观察到卷记录写入、设密或 PAM 认证失败")


def check_bench(serial, port):
    if serial != DEVICE["BENCH_SERIAL"] or port != "3":
        raise ValueError("m4-cycle 仅绑定本台架已核实的 Q8B 与 C2 端口 3，请核对 ADB_SERIAL 与 Q8B_POWER_PORT")


def cycle(goal, config, jobs, preflight, guide_mode="off"):
    timing = Timing()
    with trial_lock(TRIAL):
        trial, prefetched = prepare(config, jobs, timing, preflight)
        guide = SetupGuide(goal, guide_mode, trial, timing.record) if guide_mode != "off" else None
        if preflight:
            return
        tag = trial["tag"]
        passed = False
        try:
            run_board(trial, timing, guide, prefetched)
            row = summarize(tag)
            REPORT["print_row"](row)
            verify = "m4-verify" if goal in ("desktop", "signin", "full") else "m4-display-verify"
            make(verify, "M3B_TAG=" + tag)
            if "uart" not in timing.times:
                raise ValueError("串口缺少与试验标签匹配的 LIVE 心跳")
            check_goal(goal, row)
            if guide and not guide.complete:
                raise ValueError("自动引导未到达指定页面，已保留本轮观测")
            passed = True
            if goal == "account":
                print(f"[M4] {tag} 已观察到管理员目录记录，设密和登录仍需桌面验收")
            else:
                print(f"[M4] {tag} {goal} 单轮检查通过")
        finally:
            timing.record("finished")
            timing.save(tag, goal, passed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--preflight", action="store_true", help="打包及并行预检后停止")
    parser.add_argument("--goal", choices=WINDOWS, default=os.getenv("M4_GOAL", "display"))
    parser.add_argument("--seconds", type=int, default=os.getenv("M3B_SECONDS"))
    parser.add_argument("--jobs", type=int, choices=range(1, 5), default=os.getenv("M4_JOBS", "4"))
    parser.add_argument("--guide", choices=GUIDES, default=os.getenv("M4_GUIDE", "off"))
    args = parser.parse_args()
    os.umask(0o077)
    if args.goal not in WINDOWS:
        parser.error("M4_GOAL 可用值为 " + ", ".join(WINDOWS))
    if args.jobs not in range(1, 5):
        parser.error("M4_JOBS 需要在 1–4 之间")
    if args.guide not in GUIDES or (args.guide != "off" and args.goal not in ("setup", "account", "full")):
        parser.error("M4_GUIDE=chooser 或 form 仅用于 setup、account 或 full，默认 off")
    default_seconds = 360 if args.goal == "setup" and args.guide == "form" else WINDOWS[args.goal]
    seconds = default_seconds if args.seconds is None else args.seconds
    try:
        config = parameters(args.goal, seconds, os.getenv("M4_RAM_SEED", ""),
                            snapshot=os.getenv("M4_SNAPSHOT", ""), usb=os.getenv("M4_USB", "0"),
                            gpu=os.getenv("M5_GPU", "0"), dpu=os.getenv("M5_DPU", "0"),
                            motion=os.getenv("M5_MOTION", "0"))
        if not args.preflight:
            check_bench(DEVICE["ADB"][-1], os.getenv("Q8B_POWER_PORT", "3"))
        with redirect_stdout(BenchOutput(sys.stdout)):
            cycle(args.goal, config, args.jobs, args.preflight, args.guide)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"[M4] {error}")


if __name__ == "__main__":
    main()
