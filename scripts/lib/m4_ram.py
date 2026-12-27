"""Bindings between the original SHNGDATA store and an optional RAM-only volume."""
import re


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
    if (trial.get("profile") != "m3b-resume" or trial.get("ram_trial") != "setup" or
            trial.get("ram_seed_report") is not True or login != bool(trial.get("login_trace")) or
            [word for word in words if word.partition("=")[0] == "lab"] != (["lab=1"] if login and not fresh else []) or
            not trial.get("display") or trial.get("delta_format") != "QFD3" or not trial.get("base_sha256") or
            len(set(keys)) != len(keys) or {"data-reset", "data-init-empty"} & set(keys) or
            not {"q8b-ram=1", "data-persist=0", "vm_compressor=2"} <= set(words)):
        raise ValueError("配置卷仅支持单次启动的 M4 RAM 试验")
    return trial["ram_seed_identity"]
