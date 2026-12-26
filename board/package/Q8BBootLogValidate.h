// SPDX-License-Identifier: MIT
#pragma once

#include "Q8BBootLogSummary.h"

// ELAST in the target XNU, independent of the host running the tests.
enum { Q8BLogMaxErrno = 107 };

static inline bool q8b_bootlog_validate(struct q8b_bootlog_summary *summary, const char *boot_uuid) {
    if (summary->version != Q8B_SUMMARY_VERSION || summary->reserved[0] ||
        summary->reserved[1] || summary->reserved[2]) return false;
    const size_t uuid_length = sizeof summary->boot_uuid - 1;
    if (!boot_uuid || summary->boot_uuid[uuid_length] || memchr(summary->boot_uuid, 0, uuid_length) ||
        !strcmp(summary->boot_uuid, "00000000-0000-0000-0000-000000000000") ||
        strncasecmp(summary->boot_uuid, boot_uuid, sizeof summary->boot_uuid)) return false;

    if (summary->hardware_error > Q8BLogMaxErrno || summary->activation_error > Q8BLogMaxErrno ||
        summary->factory_error > Q8BLogMaxErrno || summary->status > Q8B_LOG_TIMEOUT ||
        summary->events > Q8B_SUMMARY_MAX_EVENTS || summary->count > Q8B_SUMMARY_CAPACITY ||
        summary->count > summary->events) return false;

    // An incomplete log query can still report the three directory checks.
    if (summary->status != Q8B_LOG_OK) {
        summary->events = 0;
        summary->count = 0;
        return true;
    }
    if ((summary->events > 0) != (summary->count > 0)) return false;
    for (unsigned i = 0; i < summary->count; ++i) {
        const struct q8b_log_observation *item = &summary->observations[i];
        if (item->pid < 2 || item->pid > Q8B_SUMMARY_PID_MAX ||
            item->category < 1 || item->category > 3) return false;
        const unsigned verification = Q8B_LOG_OIC | Q8B_LOG_OIC_UCRT;
        const unsigned timing = Q8B_LOG_SEP_BEFORE | Q8B_LOG_SEP_AFTER;
        if (item->detail & ~(verification | Q8B_LOG_REDACTED | Q8B_LOG_SEPARATE_SEP | timing)) return false;
        if ((item->category >= 2) != ((item->detail & verification) != 0)) return false;
        if (item->category == 1 && (item->detail & Q8B_LOG_REDACTED)) return false;
        if ((item->detail & timing) && (item->category == 1 || !(item->detail & Q8B_LOG_SEPARATE_SEP)))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (summary->observations[j].pid == item->pid) return false;
    }
    return true;
}
