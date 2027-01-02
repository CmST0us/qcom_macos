// SPDX-License-Identifier: MIT
#ifndef QCOM_MACOS_BT_CRASH_H
#define QCOM_MACOS_BT_CRASH_H

#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

enum qcom_macos_bt_crash_flag {
    QCOM_MACOS_BT_CRASH_USB         = 1u << 0,
    QCOM_MACOS_BT_CRASH_XPC_SYNC    = 1u << 1,
    QCOM_MACOS_BT_CRASH_LOCK        = 1u << 2,
    QCOM_MACOS_BT_CRASH_CALIBRATION = 1u << 3,
    QCOM_MACOS_BT_CRASH_IO          = 1u << 4,
    QCOM_MACOS_BT_CRASH_WAIT        = 1u << 5,
    QCOM_MACOS_BT_CRASH_TRIGGERED   = 1u << 6
};

enum { QCOM_MACOS_BT_CRASH_SAMPLES = 6, QCOM_MACOS_BT_CRASH_OFFSETS = 4 };

struct qcom_macos_bt_crash_sample {
    unsigned flags, count;
    uint32_t offsets[QCOM_MACOS_BT_CRASH_OFFSETS];  // bluetoothd image offsets, leaf first
};

struct qcom_macos_bt_crash {
    // Each category counts threads with matching frames. Categories can overlap.
    unsigned threads, usb, xpc_sync, lock, calibration, io, wait, samples;
    struct qcom_macos_bt_crash_sample sample[QCOM_MACOS_BT_CRASH_SAMPLES];
};

// Pass the exited daemon's PID during a timed Q8B RAM trial.
// Returns 0 or negative errno (-ENOENT if no match). Errors clear *out.
int qcom_macos_bt_crash_summary(pid_t pid, struct qcom_macos_bt_crash *out);

#ifdef __cplusplus
}
#endif
#endif
