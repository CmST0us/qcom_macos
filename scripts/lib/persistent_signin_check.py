"""One-shot login diagnostics on the original, already initialized Q8B store."""
import re

from display_log_decoder import large_trial_args_match


def persistent_login(trial):
    words = trial.get("boot_args", "").split()
    if "persistent_login" not in trial and "q8b-login-trace=2" not in words:
        return False
    keys = {word.partition("=")[0] for word in words}
    required = {"q8b-login-trace=2", "data-persist=2", "data-fua=1", "vm_compressor=2",
                "log-reserve=1024", "q8b-uart=1", "q8b-hid=1", "boot-ui-trace=1",
                "ethernet=1", "aks-keybag=1"}
    forbidden = {"data-reset", "data-init-empty", "q8b-ram", "q8b-rtc", "lab", "exc-name",
                 "boot-ui-focus3", "autoreset-clean", "q8s"}
    flags = ("persistent_login", "display", "login_trace", "account_check", "account_policy",
             "login_log", "uart_ethernet")
    ram_fields = {"ram_trial", "ram_policy", "ram_seed_identity", "ram_seed_sha256", "ram_first_install",
                  "store_seed_sha256", "ram_layout", "ram_seed_report", "ram_io_report", "activation_reports",
                  "snapshot", "snapshot_result"}
    timer = re.fullmatch(r"autoreset=([1-9]\d{2,3})", next((w for w in words if w.startswith("autoreset=")), ""))
    if (not all(trial.get(flag) is True for flag in flags) or ram_fields.intersection(trial)
            or trial.get("addon_files", 16) != 16
            or trial.get("profile") not in ("data-resume", "m3b-resume") or trial.get("memory_mib") != 12256
            or trial.get("delta_format") != "QFD3" or not trial.get("base_sha256")
            or not timer or int(timer[1]) > 1440 or f"q8b-shot={int(timer[1]) - 30}" not in words
            or len(keys) != len(words) or forbidden & keys or not required.issubset(words)
            or not large_trial_args_match(words)):
        raise ValueError("持久化登录试验需要原始 UFS 续启卷、限时诊断和完整的写入保护参数")
    return True
