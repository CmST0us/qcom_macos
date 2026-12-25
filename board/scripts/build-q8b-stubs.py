#!/usr/bin/env python3
"""Compile minimal board-level link stubs for Radxa Dragon Q8B (Milestone 2)."""
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd()
sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import TRIPLE

OUT = ROOT / "build/q8b-stubs"
OUT.mkdir(parents=True, exist_ok=True)
SRC = OUT / "q8b_stubs.c"
OBJ = OUT / "q8b_stubs.o"
LOG_SRC = Path(__file__).resolve().parent / "q8b_ufs_log.c"
LOG_OBJ = OUT / "q8b_ufs_log.o"
EMU_SRC = Path(__file__).resolve().parent / "q8b_isa_emu.c"
EMU_OBJ = OUT / "q8b_isa_emu.o"
LIB = OUT / "libQ8bStubs.a"

SRC.write_text(
    """#include <stdint.h>
#include <stdbool.h>

/* ArmCpu optional platform sleep/idle hooks */
void (*arm64_platform_sleep_hook)(int boot_cpu) = 0;
int (*arm64_platform_idle_enter_hook)(void *cpu_id, int no_local_timer, int (*migrate)(void)) = 0;
void (*arm64_platform_idle_resume_hook)(void *cpu_id) = 0;

/* ArmCpu optional GPU/display state flags */
volatile uint32_t native_external_display_active = 0;
volatile uint32_t native_legacy_panel_off = 0;
volatile uint32_t sheng_system_sleeping = 0;
bool sheng_sched_has_active_gpu_render(void) { return false; }

/* BootProgress optional display extension rows (used by KeyStoreProbe.cpp) */
char boot_progress_ext[8][48];

/* Optional SM8550 board-telemetry weak defaults (BootLog/BootDiagExport/BootLatencyTrace/BootUiTraceProbe/BootWatchdogPolicy) */
#define Q8B_WEAK __attribute__((weak, visibility("hidden")))
#define Q8B_ZERO_DATA(name, sz) Q8B_WEAK uint8_t name[sz] __attribute__((aligned(16))) = {0}
#define Q8B_RET_NEG1(name) Q8B_WEAK int name(void) { return -1; }
#define Q8B_RET_ZERO(name) Q8B_WEAK uint64_t name(void) { return 0; }
#define Q8B_RET_VOID(name) Q8B_WEAK void name(void) {}

Q8B_ZERO_DATA(boot_reset_wdt_sleep, 64);
Q8B_ZERO_DATA(native_adreno_bo_hook, 16);
Q8B_ZERO_DATA(native_adreno_tl, 16);
Q8B_ZERO_DATA(native_adreno_tl_cap, 16);
Q8B_ZERO_DATA(native_als_ev_stats, 128);
Q8B_ZERO_DATA(native_als_hid_stats, 64);
Q8B_ZERO_DATA(native_als_pkt_log, 640);
Q8B_ZERO_DATA(native_backlight_bl_en, 64);
Q8B_ZERO_DATA(native_charge_thermal_stats, 128);
Q8B_ZERO_DATA(native_cpufreq_count, 16);
Q8B_ZERO_DATA(native_cpufreq_ring, 16);
Q8B_ZERO_DATA(native_fastrpc_misses, 256);
Q8B_ZERO_DATA(native_fastrpc_stats, 128);
Q8B_ZERO_DATA(native_gop_virtual, 16);
Q8B_ZERO_DATA(native_gop_wait_ring, 64 * 3 * 8);
Q8B_ZERO_DATA(native_gop_wait_ring_count, 16);
Q8B_ZERO_DATA(native_gpu_dcvs_extra, 64);
Q8B_ZERO_DATA(native_gpu_ifpc, 128);
Q8B_ZERO_DATA(native_gpu_llcc, 128);
Q8B_ZERO_DATA(native_keyboard_lid_closed, 16);
Q8B_ZERO_DATA(native_legacy_ring, 16);
Q8B_ZERO_DATA(native_legacy_ring_cap, 16);
Q8B_ZERO_DATA(native_legacy_ring_count, 16);
Q8B_ZERO_DATA(native_legacy_snap, 64 * 2 * 8);
Q8B_ZERO_DATA(native_legacy_snap_count, 16);
Q8B_ZERO_DATA(native_legacy_vsync_count, 16);
Q8B_ZERO_DATA(native_legacy_vsync_ring, 16);
Q8B_ZERO_DATA(native_tftp_stats, 64);
Q8B_ZERO_DATA(native_touch_detect, 64);
Q8B_ZERO_DATA(native_touch_error, 16);
Q8B_ZERO_DATA(native_touch_filter, 64);
Q8B_ZERO_DATA(native_touch_frames, 16);
Q8B_ZERO_DATA(native_touch_report_count, 16);
Q8B_ZERO_DATA(native_touch_report_ring, 256);
Q8B_ZERO_DATA(native_touch_snapshot, 4096);
Q8B_ZERO_DATA(native_touch_snapshot_request, 16);
Q8B_ZERO_DATA(native_touch_snapshot_seq, 16);
Q8B_ZERO_DATA(native_touch_stage_done, 16);
Q8B_ZERO_DATA(native_touch_wake_diag, 64);
Q8B_ZERO_DATA(native_wifi_aspm, 64);
Q8B_ZERO_DATA(sheng_charge_limit_pct, 16);
Q8B_ZERO_DATA(sheng_kb_backlight_level, 16);
Q8B_ZERO_DATA(sheng_led_mode, 16);
Q8B_ZERO_DATA(sheng_pm_settings_mask, 16);
Q8B_ZERO_DATA(sheng_pmu_fixup, 16);
Q8B_ZERO_DATA(sheng_power_mode, 16);
Q8B_ZERO_DATA(sheng_power_policy_stats, 64);
Q8B_ZERO_DATA(sheng_sb_wait_hook, 16);
Q8B_ZERO_DATA(sheng_sb_wait_tid, 16);
Q8B_ZERO_DATA(sheng_unnest_hook, 16);
Q8B_ZERO_DATA(sheng_user_exit_hook, 16);
Q8B_ZERO_DATA(sheng_user_fault_hook, 16);
Q8B_ZERO_DATA(sheng_wifi_sleep_off_enabled, 16);
Q8B_ZERO_DATA(sheng_wifi_sleep_stats, 64);
Q8B_ZERO_DATA(vt_host_error_stage, 16);
Q8B_ZERO_DATA(vt_host_errors, 16);
Q8B_ZERO_DATA(vt_host_frames_dropped, 16);
Q8B_ZERO_DATA(vt_host_frames_in, 16);
Q8B_ZERO_DATA(vt_host_frames_out, 16);
Q8B_ZERO_DATA(vt_host_sessions, 16);
Q8B_ZERO_DATA(vt_paravirt_messages, 16);
Q8B_ZERO_DATA(vt_paravirt_opens, 16);
Q8B_ZERO_DATA(vt_paravirt_refused, 16);
Q8B_ZERO_DATA(vt_paravirt_stage, 16);

Q8B_RET_ZERO(native_dpu_ubwc_ready)
Q8B_RET_ZERO(native_gpu_role_thread)
Q8B_RET_ZERO(native_gpu_trace_snapshot)
Q8B_RET_VOID(native_legacy_direct_snapshot)
Q8B_RET_ZERO(native_legacy_phase1_e1_snapshot)
Q8B_RET_ZERO(native_legacy_phase1_latch_snapshot)
Q8B_RET_ZERO(native_touch_pin_level)
Q8B_RET_NEG1(nw_awdl_diag_rxcfg)
Q8B_RET_ZERO(nw_wifi_diag_summary)
Q8B_RET_ZERO(qcom_dwc3_format_diag)
Q8B_RET_VOID(sheng_battery_charge_limit_refresh)
Q8B_RET_NEG1(sheng_cpufreq_bright_save_control)
Q8B_RET_ZERO(sheng_cpufreq_lut_snapshot_copy)
Q8B_RET_NEG1(sheng_cpufreq_panel_off_park_control)
Q8B_RET_ZERO(sheng_cpufreq_snapshot_text)
Q8B_RET_NEG1(sheng_display_standby_control)
Q8B_RET_NEG1(sheng_display_standby_diag_row)
Q8B_RET_NEG1(sheng_dp_control)
Q8B_RET_ZERO(sheng_dp_format_report)
Q8B_RET_NEG1(sheng_fp_status_text)
Q8B_RET_VOID(sheng_kb_backlight_apply)
Q8B_RET_VOID(sheng_led_refresh)
Q8B_RET_NEG1(sheng_panel_power_control)
Q8B_RET_NEG1(sheng_panel_power_stats)
Q8B_RET_VOID(sheng_power_policy_set_mode)
Q8B_RET_ZERO(sheng_touch_trace_freeze)
Q8B_RET_VOID(sheng_wait_display_ready)
Q8B_RET_NEG1(sheng_wifi_aspm_control)
"""
)

for src_path, obj_path in ((SRC, OBJ), (LOG_SRC, LOG_OBJ), (EMU_SRC, EMU_OBJ)):
    subprocess.run(
        [
            "xcrun", "--sdk", "iphoneos", "clang",
            "-target", TRIPLE,
            "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
            "-mgeneral-regs-only",
            "-O2", "-Wall", "-Wextra",
            "-c", str(src_path), "-o", str(obj_path),
        ],
        check=True,
    )
LIB.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(LIB), str(OBJ), str(LOG_OBJ), str(EMU_OBJ)], check=True)
print(f"PASS: built {LIB}")
