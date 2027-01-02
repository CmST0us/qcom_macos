// SPDX-License-Identifier: MIT
// A single record on the trial RAM disk. Only numeric observations cross into BootLog.
#pragma once

#define QCOM_MACOS_SUMMARY_PATH "/private/var/run/QcomMacosBoot-v2"
#define QCOM_MACOS_SUMMARY_VERSION 2u
#define QCOM_MACOS_SUMMARY_CAPACITY 16u
#define QCOM_MACOS_SUMMARY_MAX_EVENTS 2048u
#define QCOM_MACOS_SUMMARY_PID_MAX 99999u

enum qcom_macos_log_status {
    QCOM_MACOS_LOG_OK = 0,
    QCOM_MACOS_LOG_TOOL_ERROR = 1,
    QCOM_MACOS_LOG_LIMIT = 2,
    QCOM_MACOS_LOG_INVALID = 3,
    QCOM_MACOS_LOG_TIMEOUT = 4,
};

enum qcom_macos_log_detail {
    QCOM_MACOS_LOG_OIC = 1u,
    QCOM_MACOS_LOG_OIC_UCRT = 2u,
    QCOM_MACOS_LOG_REDACTED = 4u,
    QCOM_MACOS_LOG_SEPARATE_SEP = 8u,
    QCOM_MACOS_LOG_SEP_BEFORE = 16u,
    QCOM_MACOS_LOG_SEP_AFTER = 32u,
};

struct qcom_macos_log_observation {
    uint32_t pid;
    uint32_t category;  // 1 = logged, 2 = verification failure, 3 = same event includes SEP communication
    uint32_t detail;    // OR of qcom_macos_log_detail flags for this PID
};

struct qcom_macos_bootlog_summary {
    uint32_t version;
    char boot_uuid[37];
    uint8_t reserved[3];
    uint32_t hardware_error;
    uint32_t activation_error;
    uint32_t factory_error;
    uint32_t status;
    uint32_t events;
    uint32_t count;
    struct qcom_macos_log_observation observations[QCOM_MACOS_SUMMARY_CAPACITY];
};

_Static_assert(sizeof(struct qcom_macos_bootlog_summary) == 260, "Q8B boot log ABI");
