// SPDX-License-Identifier: MIT
// A single record on the trial RAM disk. Only numeric observations cross into BootLog.
#pragma once

#define Q8B_SUMMARY_PATH "/private/var/run/q8b-bootlog-v2"
#define Q8B_SUMMARY_VERSION 2u
#define Q8B_SUMMARY_CAPACITY 16u
#define Q8B_SUMMARY_MAX_EVENTS 2048u
#define Q8B_SUMMARY_PID_MAX 99999u

enum q8b_log_status {
    Q8B_LOG_OK = 0,
    Q8B_LOG_TOOL_ERROR = 1,
    Q8B_LOG_LIMIT = 2,
    Q8B_LOG_INVALID = 3,
    Q8B_LOG_TIMEOUT = 4,
};

enum q8b_log_detail {
    Q8B_LOG_OIC = 1u,
    Q8B_LOG_OIC_UCRT = 2u,
    Q8B_LOG_REDACTED = 4u,
    Q8B_LOG_SEPARATE_SEP = 8u,
    Q8B_LOG_SEP_BEFORE = 16u,
    Q8B_LOG_SEP_AFTER = 32u,
};

struct q8b_log_observation {
    uint32_t pid;
    uint32_t category;  // 1 = logged, 2 = verification failure, 3 = same event includes SEP communication
    uint32_t detail;    // OR of q8b_log_detail flags for this PID
};

struct q8b_bootlog_summary {
    uint32_t version;
    char boot_uuid[37];
    uint8_t reserved[3];
    uint32_t hardware_error;
    uint32_t activation_error;
    uint32_t factory_error;
    uint32_t status;
    uint32_t events;
    uint32_t count;
    struct q8b_log_observation observations[Q8B_SUMMARY_CAPACITY];
};

_Static_assert(sizeof(struct q8b_bootlog_summary) == 260, "Q8B boot log ABI");
