#!/usr/bin/env python3
"""Build, preflight and observe one tagged Q8B development trial."""
import argparse
import getpass
import hashlib
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, nullcontext, redirect_stdout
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
from trial_lock import TRIAL, stage_trial, trial_lock  # noqa: E402
from setup_assistant_guide import SetupGuide  # noqa: E402
from ram_trial_binding import snapshot_mode  # noqa: E402
from persistent_signin_check import persistent_login  # noqa: E402
from resident_package_policy import RADIO_BT, RADIO_PRELOAD, hardware_selectors, radio_trial, video_trial  # noqa: E402
from boot_observation_timeline import CAPTURES, has_volume_error, summarize, summarize_window  # noqa: E402
from tc9563_lan_verify import verify as verify_lan  # noqa: E402
from ble_host_peer import ble_peer  # noqa: E402

DEVICE = runpy.run_path(str(Path(__file__).with_name("dualboot-trial-device.py")))
CONSOLE = runpy.run_path(str(Path(__file__).with_name("trial-uart-console.py")))
REPORT = runpy.run_path(str(ROOT / "scripts/50-verify/replay-boot-captures.py"))
WINDOWS = {"display": 150, "setup": 300, "account": 720, "desktop": 300, "signin": 300, "full": 1440}
GUIDES = ("off", "chooser", "form")


def parameters(goal, seconds, seed, *, snapshot="", usb="0", gpu="0", dpu="0", motion="0", radio="0",
               bt="probe", wlan="0", lan="0", video="0", video_4k60="0", video_hdr10="0"):
    if video_hdr10 not in ("0", "1") or (video_hdr10 == "1" and (video_4k60 != "1" or video != "1")):
        raise ValueError("VIDEO_HDR10 需要为 0 或 1，启用时需要 VIDEO_4K60=1 VIDEO_CODEC=1")
    if video_4k60 not in ("0", "1") or (video_4k60 == "1" and video != "1"):
        raise ValueError("VIDEO_4K60 需要为 0 或 1，启用时需要 VIDEO_CODEC=1")
    if video not in ("0", "1") or (video == "1" and (gpu != "4" or motion != "0")):
        raise ValueError("VIDEO_CODEC=1 需要原生 Metal 和关闭动画的独立 RAM 试验")
    if radio not in ("0", "1"):
        raise ValueError("RADIO_TRIAL 需要为 0 或 1")
    if bt not in RADIO_BT:
        raise ValueError("BT_MODE 需要为 probe、usb、load、auto 或 h4")
    if wlan not in ("0", "1"):
        raise ValueError("WLAN_PROBE 需要为 0 或 1")
    if lan not in ("0", "1"):
        raise ValueError("LAN_PROBE 需要为 0 或 1")
    if radio != "1" and (bt != "probe" or wlan == "1" or lan == "1"):
        raise ValueError("硬件 BT_MODE、WLAN_PROBE=1 和 LAN_PROBE=1 需要 RADIO_TRIAL=1")
    if radio == "1" and (gpu != "4" or usb != "1" or motion != "0" or snapshot
                         or goal not in ("display", "desktop")):
        raise ValueError("RADIO_TRIAL=1 需要 GPU_MODE=4、USB_HOST=1 且关闭快照和动画的 display 或 desktop RAM 试验")
    if gpu not in ("0", "1", "2", "3", "4"):
        raise ValueError("GPU_MODE 需要为 0、1、2、3 或 4")
    if gpu != "0" and (goal not in ("display", "desktop") or snapshot):
        raise ValueError("GPU_MODE 仅用于关闭快照的 display 或 desktop RAM 试验")
    if dpu not in ("0", "1", "2", "3") or (dpu != "0" and gpu != "4"):
        raise ValueError("DPU_MODE 为 0、1、2 或 3，启用时需要 GPU_MODE=4")
    if motion not in ("0", "1") or (motion == "1" and (goal != "desktop" or dpu not in ("2", "3"))):
        raise ValueError("AQUA_MOTION=1 需要 DPU_MODE=2 或 3 的独立 RAM 桌面")
    if usb not in ("0", "1"):
        raise ValueError("USB_HOST 需要为 0 或 1")
    if usb == "1" and (goal not in ("display", "desktop") or snapshot):
        raise ValueError("USB_HOST=1 仅用于关闭快照的 display 或 desktop RAM 试验")
    if snapshot and (snapshot not in ("save", "restore") or goal not in ("desktop", "display")
                     or (goal == "display" and seed)):
        raise ValueError("RAM_SNAPSHOT=save 或 restore 仅用于独立 desktop 或原始种子的 display")
    if goal == "desktop" and not seed:
        raise ValueError("桌面短测需要已配置管理员的 RAM_DATA_SEED")
    if seed and goal not in ("display", "account", "desktop", "full"):
        raise ValueError("独立试验种子仅用于 display、account、desktop 或 full")
    if seed and (not re.fullmatch(r"[a-zA-Z0-9_./-]+", seed) or Path(seed).is_absolute()
                 or ".." in Path(seed).parts or not (ROOT / seed).is_file()
                 or not (ROOT / seed).resolve().is_relative_to(ROOT)):
        raise ValueError("请指定项目内的 RAM_DATA_SEED 相对文件路径")
    trace = "activation" if goal == "setup" else "auth"
    maximum = 840 if trace == "activation" else 1440
    if not 100 <= seconds <= maximum:
        raise ValueError(f"{goal} 试验观察窗口为 100–{maximum} 秒")
    return {"TRIAL_GOAL": goal, "TRIAL_SESSION": "signin" if goal == "signin" else "setup",
            "USB_HOST": int(usb), "GPU_MODE": int(gpu), "DPU_MODE": int(dpu), "AQUA_MOTION": int(motion),
            "RADIO_TRIAL": int(radio), "BT_MODE": bt, "WLAN_PROBE": int(wlan), "LAN_PROBE": int(lan),
            "VIDEO_CODEC": int(video), "VIDEO_4K60": int(video_4k60), "VIDEO_HDR10": int(video_hdr10),
            "RAM_SNAPSHOT": snapshot,
            "TRIAL_TRACE": trace, "TRIAL_UART": 1, "TRIAL_MEMORY_MIB": 12256, "TRIAL_SECONDS": seconds,
            "RAM_DATA_SEED": seed, "RAM_FIRST_INSTALL": int(bool(seed) and goal != "desktop")}


def make(*args):
    command = [os.getenv("QCOM_MACOS_MAKE", "make"), "--no-print-directory", *args]
    subprocess.run(command, cwd=ROOT, check=True, stdin=subprocess.DEVNULL)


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
            print(f"[Trial +{elapsed:.3f}s] {stage}", flush=True)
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
        print("[Trial 计时]", path.relative_to(ROOT))


def check_gpu_trial(trial, words, gpu):
    selectors = [word for word in words if word.partition("=")[0] == "q8b-gpu"]
    metal = [word for word in words if word.partition("=")[0] == "q8b-metal"]
    if (trial.get("metal_device_check", False) is not (gpu == 4)
            or trial.get("metal_shader_test", False) is not (gpu == 4)
            or trial.get("gpu_drain_report", False) is not (gpu in (3, 4))):
        raise ValueError("GPU_MODE 自测或关机回执能力与内核和图形组件不符，请重新构建")
    if not gpu:
        if "gpu_mode" in trial or selectors or (metal and metal != ["q8b-metal=1"]):
            raise ValueError("GPU_MODE=0 的试验清单含有未授权的 GPU 配置")
        return
    if (type(trial.get("gpu_mode")) is not int or trial["gpu_mode"] != gpu
            or selectors != [f"q8b-gpu={gpu}"] or metal != [f"q8b-metal={2 if gpu == 4 else 1}"]):
        raise ValueError("试验清单与 GPU_MODE 选择不一致")
    required = {"q8b-ram=1", "data-persist=0", "q8b-login-trace=1", "q8b-uart=1"}
    if (trial.get("memory_mib") != 12256 or trial.get("display") is not True
            or trial.get("login_log") is not True or not required.issubset(words)
            or len({word.partition("=")[0] for word in words}) != len(words)):
        raise ValueError("GPU_MODE 需要 12256 MiB、串口和 auth 诊断的 RAM 图形试验")


def prepare(config, jobs, timing, preflight):
    with stage_trial(TRIAL) as work:
        make("_trial-pack", "ONESHOT_TRIAL_DIR=" + str(work.relative_to(ROOT)),
             *(f"{key}={value}" for key, value in config.items()))
        trial = json.loads((work / "trial.json").read_bytes())
        words = trial["boot_args"].split()
        if (not re.fullmatch(r"q8b-[0-9a-f]{8}", trial["tag"])
                or trial.get("profile") != "data-resume" or trial.get("delta_format") != "QFD3"
                or ("autoreset=" + str(config["TRIAL_SECONDS"])) not in words):
            raise ValueError("试验清单与本轮参数不一致")
        usb = [word for word in words if word.partition("=")[0] == "q8b-usb"]
        if usb != (["q8b-usb=1"] if config.get("USB_HOST") else []):
            raise ValueError("试验清单与 USB_HOST 选择不一致")
        gpu = config.get("GPU_MODE", 0)
        check_gpu_trial(trial, words, gpu)
        video = video_trial(trial, expect_4k60=bool(config.get("VIDEO_4K60")),
                            expect_hdr10=bool(config.get("VIDEO_HDR10")))
        if video != bool(config.get("VIDEO_CODEC")):
            raise ValueError("试验清单与 VIDEO_CODEC 选择不一致")
        motion = bool(config.get("AQUA_MOTION"))
        if (any(trial.get(flag, False) is not motion for flag in ("motion_test", "motion_report"))
                or (trial.get("motion_seconds") != (26 if motion else None))):
            raise ValueError("试验清单与 AQUA_MOTION 选择不一致")
        radio = radio_trial(trial)
        if radio != bool(config.get("RADIO_TRIAL")):
            raise ValueError("试验清单与 RADIO_TRIAL 选择不一致")
        bt = config.get("BT_MODE", "probe")
        usb_bt = RADIO_BT[bt] is not None
        if radio and trial.get("radio_stop_report") is not True:
            raise ValueError("RADIO_TRIAL 新试验需要停机回执标记")
        if (trial.get("radio_hardware", False) is not usb_bt or trial.get("radio_bt_transport") != RADIO_BT[bt]
                or trial.get("radio_wmt_only", False) is not (bt in RADIO_PRELOAD)
                or trial.get("radio_preload", False) is not (bt in RADIO_PRELOAD)
                or trial.get("radio_bt_auto", False) is not (bt == "auto")
                or trial.get("radio_h4_reopen", False) is not (bt == "h4")
                or trial.get("radio_h4_relay", False) is not (bt == "h4")
                or trial.get("radio_h4_userland", False) is not (bt == "h4")):
            raise ValueError("试验清单与 BT_MODE 选择不一致")
        if any(trial.get(key, False) is not bool(config.get("WLAN_PROBE")) for key in ("radio_wlan", "radio_p2p")):
            raise ValueError("试验清单与 WLAN_PROBE 选择不一致")
        if trial.get("radio_lan", False) is not bool(config.get("LAN_PROBE")):
            raise ValueError("试验清单与 LAN_PROBE 选择不一致")
        dpu = config.get("DPU_MODE", 0)
        selected = [word for word in words if word.partition("=")[0] in ("q8b-dpu", "vmm-hide")]
        keys = {word.partition("=")[0] for word in words}
        if (("dpu_mode" in trial) != bool(dpu)
                or type(trial.get("dpu_mode", 0)) is not int or trial.get("dpu_mode", 0) != dpu
                or selected != hardware_selectors(dpu, usb_bt)
                or (dpu and "dpu-scanout=0" not in words)
                or ((dpu or "gop-hw-vblank" in keys) and f"gop-hw-vblank={int(dpu == 3)}" not in words)
                or (dpu == 3 and ("vsync=60" not in words or "offline-legacy-transfer" in keys))
                or (dpu and "fb-gpu" in keys and "fb-gpu=0" not in words)):
            raise ValueError("试验清单与 DPU_MODE 选择不一致")
        if (CAPTURES / trial["tag"]).exists():
            raise ValueError("本次试验标签已被使用，请重新打包")
        if snapshot_mode(trial) != (config.get("RAM_SNAPSHOT") or None):
            raise ValueError("试验清单与快照选择不一致")
        if not (trial.get("shot_stats") and trial.get("live_progress") and (radio or trial.get("uart_ethernet"))):
            target = "adreno-kernel" if gpu else "data-kernel"
            raise ValueError(f"请执行 make {target}，更新串口、实时观察和抓帧统计")
        if config["TRIAL_SESSION"] == "signin":
            if not persistent_login(trial):
                raise ValueError("需要已初始化的持久卷登录配置")
        elif trial.get("ram_trial") != "setup" or persistent_login(trial):
            raise ValueError("需要独立 RAM 试验配置")
        expected_layout = os.getenv("TRIAL_EXPECT_LAYOUT")
        if expected_layout and trial.get("ram_layout") != expected_layout:
            raise ValueError("初装试验卷布局与 TRIAL_EXPECT_LAYOUT 不符")
        expected_seed = os.getenv("TRIAL_EXPECT_SEED_SHA256")
        if expected_seed and trial.get("ram_seed_sha256") != expected_seed:
            raise ValueError("试验镜像与 TRIAL_EXPECT_SEED_SHA256 不符")
    timing.record("packed")
    print(f"[Trial] {trial['tag']}，{config['TRIAL_SECONDS']} 秒，{config['TRIAL_TRACE']}")

    def verify_qemu():
        targets = ["qemu-delta"]
        if trial["uart_ethernet"]:
            targets.append("uart-slirp")
        make(f"-j{jobs}", *targets)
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


def wifi_request(trial):
    source = os.getenv("WIFI_JOIN", "")
    if not source:
        return None
    if not trial.get("radio_test") or source not in ("prompt", "stdin"):
        raise ValueError("WIFI_JOIN=prompt 或 stdin 需要无线 RAM 试验")
    if source == "prompt":
        if not sys.stdin.isatty():
            raise ValueError("WIFI_JOIN=prompt 需要终端")
        name = getpass.getpass("Wi-Fi SSID（隐藏输入） ").encode()
        password = getpass.getpass("WPA2 密码（隐藏输入） ").encode()
    else:
        if sys.stdin.isatty():
            raise ValueError("WIFI_JOIN=stdin 需要专用管道")
        name, password = (sys.stdin.buffer.readline(128).rstrip(b"\r\n") for _ in range(2))
    if not 1 <= len(name) <= 32 or not 8 <= len(password) <= 63:
        raise ValueError("Wi-Fi SSID 需为 1–32 字节，WPA2 密码需为 8–63 字节")
    return bytearray(name + hashlib.pbkdf2_hmac("sha1", password, name, 4096, 32))


@contextmanager
def wifi_pipe(config, preflight):
    # Consume the two input lines before make, adb or the BLE peer can
    # inherit the pipe. Keep interactive prompts after the board checks.
    payload = None
    if not preflight and os.getenv("WIFI_JOIN") == "stdin":
        payload = wifi_request({"radio_test": config.get("RADIO_TRIAL") == 1})
    try:
        yield payload
    finally:
        if payload is not None:
            payload[:] = bytes(len(payload))


def run_board(trial, timing, guide, prefetched, wifi=None):
    with CONSOLE["session"](trial, os.getenv("RADXA_Q8B_UART"), trial["uart_ethernet"]) as connection:
        with ThreadPoolExecutor(max_workers=1) as pool:
            if wifi is None:
                wifi = wifi_request(trial)
            try:
                shutdown = DEVICE["BenchShutdown"](timing.shutdown)
                options = {"wifi": wifi} if wifi else {}
                worker = pool.submit(DEVICE["execute"], "run", progress=timing.record,
                                     prefetched=prefetched, shutdown=shutdown)
                try:
                    CONSOLE["monitor"](*connection, finished=worker.done, on_live=timing.live, guide=guide,
                                       on_shutdown=shutdown.observe, **options)
                except KeyboardInterrupt:
                    print("已退出串口输入，等待本轮有序重启及回收")
            finally:
                if wifi:
                    wifi[:] = bytes(len(wifi))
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
        raise ValueError("bench-trial 仅绑定本台架已核实的 Q8B 与 C2 端口 3，请核对 ADB_SERIAL 与 RADXA_Q8B_POWER_PORT")


def check_lan(tag, required):
    # Default trials may have no cable. Always show each port's own
    # result, and require the specified port when requested by the caller.
    passed = set()
    for port in (1, 0):
        try:
            verify_lan(tag, port)
            passed.add(str(port))
        except ValueError as error:
            print(f"[TC9563 LAN] {tag} port={port} 未通过  {error}")
    return not required or required in passed


def cycle(goal, config, jobs, preflight, guide_mode="off"):
    timing = Timing()
    peer = os.getenv("BLE_PEER", "0")
    wifi = os.getenv("WIFI_JOIN", "")
    wired = os.getenv("LAN_PORT", "")
    if wired and (wired not in ("0", "1") or not config.get("LAN_PROBE")):
        raise ValueError("指定 LAN_PORT 时需要 LAN_PROBE=1，端口为 0 或 1")
    if peer not in ("0", "1") or wifi not in ("", "prompt", "stdin"):
        raise ValueError("请使用 BLE_PEER=0 或 1 及 WIFI_JOIN=prompt 或 stdin")
    if (peer == "1" or wifi) and not config.get("RADIO_TRIAL"):
        raise ValueError("BLE_PEER 和 WIFI_JOIN 需要 RADIO_TRIAL=1")
    system = config.get("BT_MODE") in (*RADIO_PRELOAD, "h4")
    if system and peer == "1":
        raise ValueError("BLE_PEER=1 需要 BT_MODE=probe 或 usb")
    with trial_lock(TRIAL), wifi_pipe(config, preflight) as payload:
        trial, prefetched = prepare(config, jobs, timing, preflight)
        guide = SetupGuide(goal, guide_mode, trial, timing.record) if guide_mode != "off" else None
        if preflight:
            return
        tag = trial["tag"]
        passed = False
        try:
            peripheral = (ble_peer(ROOT, CAPTURES / tag, tag, config["TRIAL_SECONDS"])
                          if peer == "1" else nullcontext())
            with peripheral:
                run_board(trial, timing, guide, prefetched, payload)
            row = summarize(tag)
            REPORT["print_row"](row)
            verify = "desktop-verify" if goal in ("desktop", "signin", "full") else "display-verify"
            checks = [(verify, "CAPTURE_TAG=" + tag)]
            lan_ok = True
            if config.get("RADIO_TRIAL"):
                lan_ok = not config.get("LAN_PROBE") or check_lan(tag, wired)
                if system:
                    radio_goal = "system-online" if wifi else "system"
                elif wifi:
                    radio_goal = "full" if peer == "1" else "online"
                else:
                    radio_goal = "peer" if peer == "1" else "scan"
                checks.append(("radio-verify", "CAPTURE_TAG=" + tag, "RADIO_GOAL=" + radio_goal, "BLE_PEER=" + peer))
            if config.get("VIDEO_CODEC"):
                checks.append(("video-verify", "CAPTURE_TAG=" + tag))
            # All replays use the recovered capture. Report independent results
            # even when an earlier check failed, and keep the cycle failed.
            first_failure = None
            for command in checks:
                try:
                    make(*command)
                except subprocess.CalledProcessError as error:
                    if first_failure is None:
                        first_failure = error
            if first_failure is not None:
                raise first_failure
            if not lan_ok:
                raise ValueError(f"TC9563 指定端口 {wired} 未通过联网及停机验证")
            if "uart" not in timing.times:
                raise ValueError("串口缺少与试验标签匹配的 LIVE 心跳")
            check_goal(goal, row)
            if guide and not guide.complete:
                raise ValueError("自动引导未到达指定页面，已保留本轮观测")
            passed = True
            if goal == "account":
                print(f"[Trial] {tag} 已观察到管理员目录记录，设密和登录仍需桌面验收")
            else:
                print(f"[Trial] {tag} {goal} 单轮检查通过")
        finally:
            timing.record("finished")
            timing.save(tag, goal, passed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--preflight", action="store_true", help="打包及并行预检后停止")
    parser.add_argument("--goal", choices=WINDOWS, default=os.getenv("TRIAL_GOAL", "display"))
    parser.add_argument("--seconds", type=int, default=os.getenv("TRIAL_SECONDS"))
    parser.add_argument("--jobs", type=int, choices=range(1, 5), default=os.getenv("TRIAL_JOBS", "4"))
    parser.add_argument("--guide", choices=GUIDES, default=os.getenv("SETUP_GUIDE", "off"))
    args = parser.parse_args()
    os.umask(0o077)
    if args.goal not in WINDOWS:
        parser.error("TRIAL_GOAL 可用值为 " + ", ".join(WINDOWS))
    if args.jobs not in range(1, 5):
        parser.error("TRIAL_JOBS 需要在 1–4 之间")
    if args.guide not in GUIDES or (args.guide != "off" and args.goal not in ("setup", "account", "full")):
        parser.error("SETUP_GUIDE=chooser 或 form 仅用于 setup、account 或 full，默认 off")
    default_seconds = 360 if args.goal == "setup" and args.guide == "form" else WINDOWS[args.goal]
    seconds = default_seconds if args.seconds is None else args.seconds
    radio = os.getenv("RADIO_TRIAL", "0")
    try:
        config = parameters(args.goal, seconds, os.getenv("RAM_DATA_SEED", ""),
                            snapshot=os.getenv("RAM_SNAPSHOT", ""), usb=os.getenv("USB_HOST", "0"),
                            gpu=os.getenv("GPU_MODE", "0"), dpu=os.getenv("DPU_MODE", "0"),
                            motion=os.getenv("AQUA_MOTION", "0"), radio=radio, bt=os.getenv("BT_MODE", "probe"),
                            wlan=os.getenv("WLAN_PROBE", "0"), lan=os.getenv("LAN_PROBE", radio),
                            video=os.getenv("VIDEO_CODEC", "0"), video_4k60=os.getenv("VIDEO_4K60", "0"),
                            video_hdr10=os.getenv("VIDEO_HDR10", "0"))
        if not args.preflight:
            check_bench(DEVICE["ADB"][-1], os.getenv("RADXA_Q8B_POWER_PORT", "3"))
        with redirect_stdout(BenchOutput(sys.stdout)):
            cycle(args.goal, config, args.jobs, args.preflight, args.guide)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"[Trial] {error}")


if __name__ == "__main__":
    main()
