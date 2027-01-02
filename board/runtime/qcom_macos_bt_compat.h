// SPDX-License-Identifier: MIT
#ifndef QCOM_MACOS_BT_COMPAT_H
#define QCOM_MACOS_BT_COMPAT_H

#include <signal.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum qcom_macos_bt_compat_stage {
    QCOM_MACOS_BT_COMPAT_MATCH = 1,
    QCOM_MACOS_BT_COMPAT_INTERFACE,
    QCOM_MACOS_BT_COMPAT_DEVICE,
    QCOM_MACOS_BT_COMPAT_OPEN_DEVICE,
    QCOM_MACOS_BT_COMPAT_OPEN_INTERFACE,
    QCOM_MACOS_BT_COMPAT_PIPE,
    QCOM_MACOS_BT_COMPAT_SOURCES,
    QCOM_MACOS_BT_COMPAT_RESET_READ,
    QCOM_MACOS_BT_COMPAT_RESET_CONTROL,
    QCOM_MACOS_BT_COMPAT_RESET_EVENT,
    QCOM_MACOS_BT_COMPAT_VERSION_READ,
    QCOM_MACOS_BT_COMPAT_VERSION_CONTROL,
    QCOM_MACOS_BT_COMPAT_VERSION_EVENT,
    QCOM_MACOS_BT_COMPAT_CLOSE,
    QCOM_MACOS_BT_COMPAT_DONE,
    QCOM_MACOS_BT_COMPAT_COMMANDS_READ = 16,
    QCOM_MACOS_BT_COMPAT_COMMANDS_CONTROL,
    QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT,
    QCOM_MACOS_BT_COMPAT_SCO_MATCH,
    QCOM_MACOS_BT_COMPAT_SCO_DESCRIPTORS,
    QCOM_MACOS_BT_COMPAT_SCO_OPEN,
    QCOM_MACOS_BT_COMPAT_SCO_ZERO,
    QCOM_MACOS_BT_COMPAT_SCO_IDLE,
    QCOM_MACOS_BT_COMPAT_SCO_ARM,
    QCOM_MACOS_BT_COMPAT_SCO_ACTIVE
};

struct qcom_macos_bt_compat_result {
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
int qcom_macos_bt_compat(uint64_t interface_id, const volatile sig_atomic_t *cancel,
                  unsigned timeout_ms, struct qcom_macos_bt_compat_result *out);

#ifdef __cplusplus
}
#endif
#endif
