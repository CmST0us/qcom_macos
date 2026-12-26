// SPDX-License-Identifier: BSD-2-Clause-Patent
// A fault while reading a user stack must not block the persistent log writer.
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/misc_protos.h>
#include <pexpert/pexpert.h>

extern int nprocs;
extern void boot_process_capture(void);
extern void q8b_footprint_capture(void);
static unsigned started;
static unsigned stacks, memory;

static void capture_worker(void *argument, wait_result_t result) {
  (void)argument;
  (void)result;
  thread_set_thread_name(current_thread(), "boot_process_probe");
  for (;;) {
    if (nprocs > 0) {
      if (memory == 1) q8b_footprint_capture();
      if (stacks == 1) boot_process_capture();
    }
    assert_wait_timeout((event_t)&started, THREAD_UNINT, 2000, NSEC_PER_MSEC);
    thread_block(THREAD_CONTINUE_NULL);
  }
}

void boot_process_start(void) {
  if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
  PE_parse_boot_argn("boot-ui-trace", &stacks, sizeof stacks);
  PE_parse_boot_argn("q8b-uart", &memory, sizeof memory);
  if (stacks != 1 && memory != 1) return;
  thread_t thread;
  if (kernel_thread_start_priority(capture_worker, NULL, MINPRI_KERNEL, &thread) == KERN_SUCCESS) {
    thread_deallocate(thread);
    printf("log: process worker stacks=%u memory=%u\n", stacks, memory);
  } else {
    __atomic_store_n(&started, 0, __ATOMIC_RELEASE);
    printf("log: process stack worker could not start\n");
  }
}
