// SPDX-License-Identifier: BSD-2-Clause-Patent
// Radxa Dragon Q8B (SC8280XP) platform power handler (pure PSCI).
// SPMI/Gunyah watchdog calls from SM8550 BootLog/SourceStorage are safe no-ops here.
#include <stdint.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include "QcomMacosNvmeHost.h"

enum {
  PsciFeatures = 0x8400000au,
  PsciSystemOff = 0x84000008u,
  PsciSystemReset = 0x84000009u,
};

static uint64_t radxa_q8b_psci(uint64_t fid, uint64_t a1) {
  register uint64_t x0 __asm__("x0") = fid;
  register uint64_t x1 __asm__("x1") = a1;
  register uint64_t x2 __asm__("x2") = 0;
  register uint64_t x3 __asm__("x3") = 0;
  __asm__ volatile("smc #0"
                   : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                   :
                   : "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                     "x12", "x13", "x14", "x15", "x16", "x17");
  return x0;
}

static int g_off_ok = 0;
static int g_reset_ok = 0;
volatile int32_t boot_reset_wdt_stats[4] = {0, 0, 0, 0};

extern void boot_log_panic_flush(void) __attribute__((weak_import));
extern void radxa_q8b_ufs_log_panic_dump(const char *panic_text) __attribute__((weak_import));
extern char boot_progress_panic_text[2048] __attribute__((weak_import));
extern int radxa_q8b_ufs_log_early_active(void);

// halt_all_cpus may request a restart before IOPlatformExpert exists.
// Only a timed RAM trial still owning the early UFS queue can use this path.
void qcom_macos_early_restart(void) {
  unsigned trial = 0, seconds = 0;
  if (PE_halt_restart || !radxa_q8b_ufs_log_early_active() || !&radxa_q8b_ufs_log_panic_dump ||
      !PE_parse_boot_argn("q8b-ram", &trial, sizeof trial) || trial != 1 ||
      !PE_parse_boot_argn("autoreset", &seconds, sizeof seconds) || !seconds) return;
  radxa_q8b_ufs_log_panic_dump(&boot_progress_panic_text ? boot_progress_panic_text : NULL);
  if ((int32_t)radxa_q8b_psci(PsciFeatures, PsciSystemReset) >= 0)
    (void)radxa_q8b_psci(PsciSystemReset, 0);
}

static int qcom_macos_halt_restart(unsigned type) {
  IOLog("[q8b-power] request=%u off=%d reset=%d\n", type, g_off_ok, g_reset_ok);
  switch (type) {
    case kPEHaltCPU:
    case kPEUPSDelayHaltCPU:
      if (g_off_ok) {
        (void)qcom_macos_nvme_shutdown();
        (void)radxa_q8b_psci(PsciSystemOff, 0);
      }
      return -1;
    case kPERestartCPU:
      if (g_reset_ok) {
#ifdef QCOM_MACOS_NVME_RECOVERY
        qcom_macos_recovery_uart("restart", type);
#endif
        (void)qcom_macos_nvme_shutdown();
        (void)radxa_q8b_psci(PsciSystemReset, 0);
      }
      return -1;
    case kPEPanicRestartCPU:
    case kPEPanicRestartCPUNoCallouts:
#ifdef QCOM_MACOS_NVME_RECOVERY
      qcom_macos_recovery_uart("panic", type);
      if (&boot_progress_panic_text && boot_progress_panic_text[0])
        qcom_macos_recovery_uart(boot_progress_panic_text, type);
#endif
      if (&boot_log_panic_flush) boot_log_panic_flush();
      if (&radxa_q8b_ufs_log_panic_dump) {
        radxa_q8b_ufs_log_panic_dump(&boot_progress_panic_text ? boot_progress_panic_text : NULL);
      }
      if (g_reset_ok) (void)radxa_q8b_psci(PsciSystemReset, 0);
      return -1;
    case kPEPanicSync:
    case kPEPagingOff:
    case kPEPanicBegin:
    case kPEPanicEnd:
    case kPEPanicDiagnosticsDone:
    case kPEPanicDiagnosticsInProgress:
      return 0;
    default:
      return -1;
  }
}

void boot_reset_install_platform(void) {
  g_off_ok = (int32_t)radxa_q8b_psci(PsciFeatures, PsciSystemOff) >= 0;
  g_reset_ok = (int32_t)radxa_q8b_psci(PsciFeatures, PsciSystemReset) >= 0;
  int (*expected)(unsigned) = NULL;
  (void)__atomic_compare_exchange_n(&PE_halt_restart, &expected,
                                    qcom_macos_halt_restart, 0, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
  IOLog("[q8b-power] PSCI handler installed off=%d reset=%d\n", g_off_ok, g_reset_ok);
}

int boot_reset_probe(char *text, unsigned cap) {
  if (text && cap) {
    snprintf(text, cap, "q8b-psci off=%d reset=%d", g_off_ok, g_reset_ok);
  }
  // BootLog can request an orderly RB_AUTOBOOT once PSCI is available.
  return g_reset_ok ? 0 : -1;
}

int boot_reset_mark_bootloader(char *text, unsigned cap) {
  if (text && cap) snprintf(text, cap, "unsupported on Q8B");
  return -1;
}

int boot_reset_bootloader(char *text, unsigned cap) {
  if (text && cap) snprintf(text, cap, "unsupported on Q8B");
  return -1;
}

void boot_reset_watchdog_stop(void) {}
void boot_reset_watchdog_ping(void) {}
int boot_reset_watchdog_arm(uint32_t deadline_s, char *text, unsigned cap) {
  (void)deadline_s;
  if (text && cap) snprintf(text, cap, "no gunyah watchdog on Q8B");
  return -1;
}
int boot_reset_watchdog_start(uint32_t deadline_s, char *text, unsigned cap) {
  return boot_reset_watchdog_arm(deadline_s, text, cap);
}
void boot_reset_after(uint32_t seconds) { (void)seconds; }
