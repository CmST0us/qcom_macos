#!/usr/bin/env python3
"""Compile board-level link stubs and the early Q8B storage logger."""
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd()
sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import TRIPLE

OUT = ROOT / "build/qcom-macos-stubs"
OUT.mkdir(parents=True, exist_ok=True)
SRC = OUT / "qcom_macos_stubs.c"
OBJ = OUT / "qcom_macos_stubs.o"
LOG_SRC = Path(__file__).resolve().parent / "radxa_q8b_ufs_log.c"
LOG_OBJ = OUT / "radxa_q8b_ufs_log.o"
EMU_SRC = Path(__file__).resolve().parent / "qcom_macos_isa_emu.c"
EMU_OBJ = OUT / "qcom_macos_isa_emu.o"
LIB = OUT / "libQcomMacosStubs.a"

SRC.write_text(
    """#include <stdint.h>
#include <stdbool.h>

/* ArmCpu optional platform sleep/idle hooks */
void (*arm64_platform_sleep_hook)(int boot_cpu) = 0;
int (*arm64_platform_idle_enter_hook)(void *cpu_id, int no_local_timer, int (*migrate)(void)) = 0;
void (*arm64_platform_idle_resume_hook)(void *cpu_id) = 0;

/* ArmCpu optional GPU/display state flags */
volatile uint32_t native_external_display_active = 0;
volatile uint32_t sheng_system_sleeping = 0;
bool sheng_sched_has_active_gpu_render(void) { return false; }

/* BootProgress optional display extension rows (used by KeyStoreProbe.cpp) */
char boot_progress_ext[8][48];

/* Optional SM8550 board-telemetry weak defaults (BootLog/BootDiagExport/BootLatencyTrace/BootUiTraceProbe/BootWatchdogPolicy) */
#define QCOM_MACOS_WEAK __attribute__((weak, visibility("hidden")))
#define QCOM_MACOS_ZERO_DATA(name, sz) QCOM_MACOS_WEAK uint8_t name[sz] __attribute__((aligned(16))) = {0}
#define QCOM_MACOS_RET_NEG1(name) QCOM_MACOS_WEAK int name(void) { return -1; }
#define QCOM_MACOS_RET_ZERO(name) QCOM_MACOS_WEAK uint64_t name(void) { return 0; }
#define QCOM_MACOS_RET_VOID(name) QCOM_MACOS_WEAK void name(void) {}

QCOM_MACOS_ZERO_DATA(boot_reset_wdt_sleep, 64);
QCOM_MACOS_ZERO_DATA(native_adreno_bo_hook, 16);
QCOM_MACOS_ZERO_DATA(native_adreno_tl, 16);
QCOM_MACOS_ZERO_DATA(native_adreno_tl_cap, 16);
QCOM_MACOS_ZERO_DATA(native_als_ev_stats, 128);
QCOM_MACOS_ZERO_DATA(native_als_hid_stats, 64);
QCOM_MACOS_ZERO_DATA(native_als_pkt_log, 640);
QCOM_MACOS_ZERO_DATA(native_backlight_bl_en, 64);
QCOM_MACOS_ZERO_DATA(native_charge_thermal_stats, 128);
QCOM_MACOS_ZERO_DATA(native_cpufreq_count, 16);
QCOM_MACOS_ZERO_DATA(native_cpufreq_ring, 16);
QCOM_MACOS_ZERO_DATA(native_fastrpc_misses, 256);
QCOM_MACOS_ZERO_DATA(native_fastrpc_stats, 128);
QCOM_MACOS_ZERO_DATA(native_gop_virtual, 16);
QCOM_MACOS_ZERO_DATA(native_gop_wait_ring, 64 * 3 * 8);
QCOM_MACOS_ZERO_DATA(native_gop_wait_ring_count, 16);
QCOM_MACOS_ZERO_DATA(native_gpu_dcvs_extra, 64);
QCOM_MACOS_ZERO_DATA(native_gpu_ifpc, 128);
QCOM_MACOS_ZERO_DATA(native_gpu_llcc, 128);
QCOM_MACOS_ZERO_DATA(native_keyboard_lid_closed, 16);
QCOM_MACOS_ZERO_DATA(native_legacy_vsync_count, 16);
QCOM_MACOS_ZERO_DATA(native_legacy_vsync_ring, 16);
QCOM_MACOS_ZERO_DATA(native_tftp_stats, 64);
QCOM_MACOS_ZERO_DATA(native_touch_detect, 64);
QCOM_MACOS_ZERO_DATA(native_touch_error, 16);
QCOM_MACOS_ZERO_DATA(native_touch_filter, 64);
QCOM_MACOS_ZERO_DATA(native_touch_frames, 16);
QCOM_MACOS_ZERO_DATA(native_touch_report_count, 16);
QCOM_MACOS_ZERO_DATA(native_touch_report_ring, 256);
QCOM_MACOS_ZERO_DATA(native_touch_snapshot, 4096);
QCOM_MACOS_ZERO_DATA(native_touch_snapshot_request, 16);
QCOM_MACOS_ZERO_DATA(native_touch_snapshot_seq, 16);
QCOM_MACOS_ZERO_DATA(native_touch_stage_done, 16);
QCOM_MACOS_ZERO_DATA(native_touch_wake_diag, 64);
QCOM_MACOS_ZERO_DATA(native_wifi_aspm, 64);
QCOM_MACOS_ZERO_DATA(sheng_charge_limit_pct, 16);
QCOM_MACOS_ZERO_DATA(sheng_kb_backlight_level, 16);
QCOM_MACOS_ZERO_DATA(sheng_led_mode, 16);
QCOM_MACOS_ZERO_DATA(sheng_pm_settings_mask, 16);
QCOM_MACOS_ZERO_DATA(sheng_pmu_fixup, 16);
QCOM_MACOS_ZERO_DATA(sheng_power_mode, 16);
QCOM_MACOS_ZERO_DATA(sheng_power_policy_stats, 64);
QCOM_MACOS_ZERO_DATA(sheng_sb_wait_hook, 16);
QCOM_MACOS_ZERO_DATA(sheng_sb_wait_tid, 16);
QCOM_MACOS_ZERO_DATA(sheng_unnest_hook, 16);
QCOM_MACOS_ZERO_DATA(sheng_user_exit_hook, 16);
QCOM_MACOS_ZERO_DATA(sheng_user_fault_hook, 16);
QCOM_MACOS_ZERO_DATA(sheng_wifi_sleep_off_enabled, 16);
QCOM_MACOS_ZERO_DATA(sheng_wifi_sleep_stats, 64);
QCOM_MACOS_ZERO_DATA(vt_host_error_stage, 16);
QCOM_MACOS_ZERO_DATA(vt_host_errors, 16);
QCOM_MACOS_ZERO_DATA(vt_host_frames_dropped, 16);
QCOM_MACOS_ZERO_DATA(vt_host_frames_in, 16);
QCOM_MACOS_ZERO_DATA(vt_host_frames_out, 16);
QCOM_MACOS_ZERO_DATA(vt_host_sessions, 16);
QCOM_MACOS_ZERO_DATA(vt_paravirt_messages, 16);
QCOM_MACOS_ZERO_DATA(vt_paravirt_opens, 16);
QCOM_MACOS_ZERO_DATA(vt_paravirt_refused, 16);
QCOM_MACOS_ZERO_DATA(vt_paravirt_stage, 16);

QCOM_MACOS_RET_ZERO(native_dpu_ubwc_ready)
QCOM_MACOS_RET_ZERO(native_gpu_role_thread)
QCOM_MACOS_RET_ZERO(native_gpu_trace_snapshot)
QCOM_MACOS_RET_ZERO(native_touch_pin_level)
QCOM_MACOS_RET_NEG1(nw_awdl_diag_rxcfg)
QCOM_MACOS_RET_ZERO(nw_wifi_diag_summary)
QCOM_MACOS_RET_ZERO(qcom_dwc3_format_diag)
QCOM_MACOS_RET_VOID(sheng_battery_charge_limit_refresh)
QCOM_MACOS_RET_NEG1(sheng_cpufreq_bright_save_control)
QCOM_MACOS_RET_ZERO(sheng_cpufreq_lut_snapshot_copy)
QCOM_MACOS_RET_NEG1(sheng_cpufreq_panel_off_park_control)
QCOM_MACOS_RET_ZERO(sheng_cpufreq_snapshot_text)
QCOM_MACOS_RET_NEG1(sheng_display_standby_control)
QCOM_MACOS_RET_NEG1(sheng_display_standby_diag_row)
QCOM_MACOS_RET_NEG1(sheng_dp_control)
QCOM_MACOS_RET_ZERO(sheng_dp_format_report)
QCOM_MACOS_RET_NEG1(sheng_fp_status_text)
QCOM_MACOS_RET_VOID(sheng_kb_backlight_apply)
QCOM_MACOS_RET_VOID(sheng_led_refresh)
QCOM_MACOS_RET_NEG1(sheng_panel_power_control)
QCOM_MACOS_RET_NEG1(sheng_panel_power_stats)
QCOM_MACOS_RET_VOID(sheng_power_policy_set_mode)
QCOM_MACOS_RET_ZERO(sheng_touch_trace_freeze)
QCOM_MACOS_RET_VOID(sheng_wait_display_ready)
QCOM_MACOS_RET_NEG1(sheng_wifi_aspm_control)
"""
)

for src_path, obj_path in ((SRC, OBJ), (LOG_SRC, LOG_OBJ), (EMU_SRC, EMU_OBJ)):
    diagnostic = src_path == LOG_SRC and os.getenv("QCOM_MACOS_BOOT_BENCH") == "1"
    subprocess.run(
        [
            "xcrun", "--sdk", "iphoneos", "clang",
            "-target", TRIPLE,
            "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
            "-mgeneral-regs-only",
            "-O2", "-Wall", "-Wextra",
            *(["-DQCOM_MACOS_BOOT_BENCH=1"] if diagnostic else []),
            "-c", str(src_path), "-o", str(obj_path),
        ],
        check=True,
    )
LIB.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(LIB), str(OBJ), str(LOG_OBJ), str(EMU_OBJ)], check=True)
print(f"PASS: built {LIB}")
