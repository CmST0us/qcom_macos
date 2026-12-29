// SPDX-License-Identifier: MIT
#ifndef Q8B_BT_COMPAT_H
#define Q8B_BT_COMPAT_H

#include <signal.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum q8b_bt_compat_stage {
    Q8B_BT_COMPAT_MATCH = 1,
    Q8B_BT_COMPAT_INTERFACE,
    Q8B_BT_COMPAT_DEVICE,
    Q8B_BT_COMPAT_OPEN_DEVICE,
    Q8B_BT_COMPAT_OPEN_INTERFACE,
    Q8B_BT_COMPAT_PIPE,
    Q8B_BT_COMPAT_SOURCES,
    Q8B_BT_COMPAT_RESET_READ,
    Q8B_BT_COMPAT_RESET_CONTROL,
    Q8B_BT_COMPAT_RESET_EVENT,
    Q8B_BT_COMPAT_VERSION_READ,
    Q8B_BT_COMPAT_VERSION_CONTROL,
    Q8B_BT_COMPAT_VERSION_EVENT,
    Q8B_BT_COMPAT_CLOSE,
    Q8B_BT_COMPAT_DONE,
    Q8B_BT_COMPAT_COMMANDS_READ = 16,
    Q8B_BT_COMPAT_COMMANDS_CONTROL,
    Q8B_BT_COMPAT_COMMANDS_EVENT,
    Q8B_BT_COMPAT_SCO_MATCH,
    Q8B_BT_COMPAT_SCO_DESCRIPTORS,
    Q8B_BT_COMPAT_SCO_OPEN,
    Q8B_BT_COMPAT_SCO_ZERO,
    Q8B_BT_COMPAT_SCO_IDLE,
    Q8B_BT_COMPAT_SCO_ARM,
    Q8B_BT_COMPAT_SCO_ACTIVE
};

struct q8b_bt_compat_result {
    int stage, usb_status, cleanup_rc;
    int reset, version;  // validated command completions
    int hci, vendor;     // from Read Local Version Information
    int commands;        // validated Read Local Supported Commands completion
    unsigned idle, active; // completed alternate settings, in order, with IF0 idle or armed
    unsigned max_ms;       // longest synchronous SCO selection
};

/* Call once after successful WMT and clean release, before system handoff.
 * Supply the original interface 0 registry ID. Returns 0 or negative errno.
 * HCI and the two SCO passes share timeout_ms. Allow 200 ms more for cleanup.
 * A nonzero cleanup_rc forbids handoff. Late I/O retains its own storage
 * and exclusive session until drained. Only one probe can run at a time. */
int q8b_bt_compat(uint64_t interface_id, const volatile sig_atomic_t *cancel,
                  unsigned timeout_ms, struct q8b_bt_compat_result *out);

#ifdef __cplusplus
}
#endif
#endif
