"""Bindings between SHNGDATA, the RAM trial and its optional UFS checkpoint."""
import re

from display_log_decoder import large_trial_args_match


def snapshot_mode(trial):
    words = trial.get("boot_args", "").split()
    keys = {word.partition("=")[0] for word in words}
    if "q8s" not in keys and "snapshot" not in trial:
        if "snapshot_result" in trial:
            raise ValueError("普通试验混入快照回读")
        return None
    mode = trial.get("snapshot")
    if mode not in ("save", "restore"):
        raise ValueError("快照模式必须为 save 或 restore")
    required = {"q8s=1" if mode == "save" else "q8s=2", "q8b-ram=1", "data-persist=0",
                "q8b-login-trace=1", "vm_compressor=2", "log-reserve=1024", "q8b-uart=1",
                "q8b-hid=1", "log=1", "boot-ui-trace=1", "build-tag=" + trial["tag"]}
    forbidden = {"data-reset", "data-init-empty", "data-fua", "autoreset-clean", "q8b-rtc"}
    flags = ("display", "ram_io_report", "ram_seed_report", "login_trace", "account_check",
             "login_log", "uart_ethernet")
    timer = next((w[10:] for w in words if w.startswith("autoreset=")), "")
    if (trial.get("profile") not in ("data-resume", "m3b-resume") or trial.get("ram_trial") != "setup" or
            trial.get("ram_policy") != 3 or trial.get("memory_mib") != 12256 or
            trial.get("delta_format") != "QFD3" or not trial.get("base_sha256") or
            "persistent_login" in trial or "ram_first_install" in trial or
            any(trial.get(flag) is not True for flag in flags) or not large_trial_args_match(words) or
            not re.fullmatch(r"[1-9][0-9]{2,3}", timer) or int(timer) > 1440 or
            len(words) != len(keys) or not required.issubset(words) or forbidden & keys):
        raise ValueError("快照需要受保护的双系统限时 RAM 卷和完整登录观测")
    configured_seed(trial)
    return mode


def configured_seed(trial):
    """Return the RAM identity, or None for a conventional single-seed capture."""
    words = trial.get("boot_args", "").split()
    fields = ("ram_seed_identity", "ram_seed_sha256", "store_seed_sha256")
    keys = [word.partition("=")[0] for word in words]
    if "ram_layout" in trial and (trial.get("ram_first_install") is not True or
                                  trial["ram_layout"] not in ("single", "role", "group", "sibling")):
        raise ValueError("RAM 卷布局与初装模式不符")
    if "ram_first_install" not in trial and "lab" not in keys and not any(field in trial for field in fields):
        return None
    if not all(isinstance(trial.get(field), str) and re.fullmatch("[0-9a-f]{64}", trial[field])
               for field in ("seed_identity", *fields)):
        raise ValueError("配置卷缺少两份完整的种子身份或文件摘要")
    if trial["seed_identity"] == trial["ram_seed_identity"] or trial["store_seed_sha256"] == trial["ram_seed_sha256"]:
        raise ValueError("配置卷与原始持久化种子相同")
    login = "q8b-login-trace=1" in words
    fresh = trial.get("ram_first_install", False)
    if "ram_first_install" in trial and (fresh is not True or not login):
        raise ValueError("独立初装卷需要本轮首次建账观察器")
    if (trial.get("profile") not in ("data-resume", "m3b-resume") or trial.get("ram_trial") != "setup" or
            trial.get("ram_seed_report") is not True or login != bool(trial.get("login_trace")) or
            [word for word in words if word.partition("=")[0] == "lab"] != (["lab=1"] if login and not fresh else []) or
            not trial.get("display") or trial.get("delta_format") != "QFD3" or not trial.get("base_sha256") or
            len(set(keys)) != len(keys) or {"data-reset", "data-init-empty"} & set(keys) or
            not {"q8b-ram=1", "data-persist=0", "vm_compressor=2"} <= set(words)):
        raise ValueError("配置卷仅支持单次启动的 M4 RAM 试验")
    return trial["ram_seed_identity"]
