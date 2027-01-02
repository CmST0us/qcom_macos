// SPDX-License-Identifier: BSD-2-Clause-Patent
// A fault while reading a user stack must not block the persistent log writer.
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/misc_protos.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "QcomMacosSignIn.h"
#include <string.h>

extern int nprocs;
extern void boot_process_capture(int trace_activation);
extern void qcom_macos_footprint_capture(void);
extern unsigned qcom_macos_activation_exits(void);
extern void qcom_macos_activation_report_capture(unsigned exits);
extern void qcom_macos_bootlog_capture(void);
extern void qcom_macos_loginlog_capture(void);
extern int qcom_macos_console_login_enabled(void);
extern void qcom_macos_commission_login_capture(void);
static int commission_login;
static unsigned started;
static unsigned stacks, memory;

static void capture_worker(void *argument, wait_result_t result) {
  (void)argument;
  (void)result;
  thread_set_thread_name(current_thread(), "boot_process_probe");
  unsigned ram = 0, last_exits = 0, attempts = 0, scans = 0;
  unsigned duration = 0, summary_checks = 0, login = 0, persist = 0;
  uint64_t next_scan = 0, next_summary = 0;
  // Leave room for one extra character so longer exception filters cannot match.
  char name[sizeof("mobileactivationd") + 1];
  const int ram_trace = stacks == 1 && memory == 1 &&
      PE_parse_boot_argn("q8b-ram", &ram, sizeof ram) && ram == 1;
  const int reports = ram_trace &&
      PE_parse_boot_arg_str("exc-name", name, sizeof name) && !strcmp(name, "mobileactivationd");
  PE_parse_boot_argn("autoreset", &duration, sizeof duration);
  const int ram_login = ram_trace && !reports && duration >= 100 && duration <= 1440 &&
      PE_parse_boot_argn("data-persist", &persist, sizeof persist) && persist == 0 &&
      PE_parse_boot_argn("q8b-login-trace", &login, sizeof login) && login == 1;
  const int login_trial = ram_login || (stacks == 1 && memory == 1 && qcom_macos_persistent_login());
  if (commission_login) {
    clock_interval_to_deadline(30, NSEC_PER_SEC, &next_summary);
  } else if (reports) {
    clock_interval_to_deadline(50, NSEC_PER_SEC, &next_summary);
    printf("[Q8B] activation-report enabled\n");
  } else if (login_trial) {
    // The optional login observer publishes once near the end of the trial.
    clock_interval_to_deadline(duration - 82, NSEC_PER_SEC, &next_summary);
  }
  for (;;) {
    if (nprocs > 0) {
      if (memory == 1) qcom_macos_footprint_capture();
      if (stacks == 1) boot_process_capture(reports);
      // An ordinary service can report an error without crashing.
      if (commission_login && mach_absolute_time() >= next_summary) {
        qcom_macos_commission_login_capture();
        if (++summary_checks >= 120) break;
        clock_interval_to_deadline(6, NSEC_PER_SEC, &next_summary);
      } else if ((reports || login_trial) && summary_checks < 16 && mach_absolute_time() >= next_summary) {
        ++summary_checks;
        if (reports) qcom_macos_bootlog_capture();
        else qcom_macos_loginlog_capture();
        clock_interval_to_deadline(6, NSEC_PER_SEC, &next_summary);
      }
      if (reports && scans < 16) {
        const unsigned exits = qcom_macos_activation_exits();
        if (exits != last_exits) {
          last_exits = exits;
          attempts = 3;  // ReportCrash may finish several seconds after exit.
        }
        if (attempts && mach_absolute_time() >= next_scan) {
          --attempts;
          ++scans;
          qcom_macos_activation_report_capture(exits);
          // Spread the I/O budget over the trial even when ReportCrash is late.
          clock_interval_to_deadline((duration + 15) / 16, NSEC_PER_SEC, &next_scan);
        }
      }
    }
    assert_wait_timeout((event_t)&started, THREAD_UNINT, 2000, NSEC_PER_MSEC);
    thread_block(THREAD_CONTINUE_NULL);
  }
  thread_terminate(current_thread());
}

void boot_process_start(void) {
  if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
  PE_parse_boot_argn("boot-ui-trace", &stacks, sizeof stacks);
  PE_parse_boot_argn("q8b-uart", &memory, sizeof memory);
  commission_login = qcom_macos_console_login_enabled();
  if (stacks != 1 && memory != 1 && !commission_login) return;
  thread_t thread;
  if (kernel_thread_start_priority(capture_worker, NULL, MINPRI_KERNEL, &thread) == KERN_SUCCESS) {
    thread_deallocate(thread);
    printf("log: process worker stacks=%u memory=%u\n", stacks, memory);
  } else {
    __atomic_store_n(&started, 0, __ATOMIC_RELEASE);
    printf("log: process stack worker could not start\n");
  }
}
