// SPDX-License-Identifier: MIT
// Synthetic records only. Exercise the same RAM summary checks as BootDiagExport.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "../package/QcomMacosBootLogValidate.h"
#include "../package/QcomMacosLoginProgress.h"

#define BOOT "01234567-89AB-CDEF-0123-456789ABCDEF"

static unsigned feed(struct qcom_macos_login_progress *progress, const char *chunk) {
    unsigned latest = 0;
    for (; *chunk; ++chunk) {
        const unsigned error = qcom_macos_apfs_progress(progress, (unsigned char)*chunk, qcom_macos_apfs_create_marker);
        if (error) latest = error;
    }
    return latest;
}

static void test_progress(void) {
    struct qcom_macos_login_progress progress = {0};
    const char *prefix = "apfs_keybag_create:3781: failed to add apfs unlock records range in nx keybag, err = ";
    assert(!feed(&progress, "other err = 6\napfs_keybag_cre"));
    assert(!feed(&progress, "ate:3781: failed to add apfs unlock records range in nx keybag, err = 6"));
    assert(feed(&progress, "\n") == 6);
    const char *bad[] = {"-6\n", "6x\n", "256\n", "1234\n", "6 extra\n", "\n"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        assert(!feed(&progress, prefix));
        assert(!feed(&progress, bad[i]));
    }
    assert(!feed(&progress, prefix));
    assert(feed(&progress, "60\r\n") == 60);

    struct qcom_macos_login_progress read_progress = {0};
    const char *get = "apfs_keybag_get:2822: failed to get apfs volume keybag, err = 6\n";
    assert(!feed(&progress, get));
    for (; *get; ++get) {
        const unsigned result = qcom_macos_apfs_progress(&read_progress, (unsigned char)*get, qcom_macos_apfs_get_marker);
        assert(result == (*get == '\n' ? 6u : 0u));
    }
}

static void test_volume_origin(void) {
    struct qcom_macos_volume_match state = {0};
    char line[160];
    const char *markers[] = {qcom_macos_apfs_create_marker, qcom_macos_apfs_get_marker};
    for (unsigned type = 0; type < 2; ++type) {
        int size = snprintf(line, sizeof line, "previous message%s6\n", markers[type]);
        assert(size > 0 && (size_t)size < sizeof line);
        for (int split = 0; split < size; ++split) {
            bool reading = false;
            for (int i = 0; i < size; ++i) {
                unsigned error = qcom_macos_volume_byte(&state, i == split ? 43 : 42, line[i], 100 + i, &reading);
                if (i == size - 1 && split < (int)strlen("previous message")) {
                    assert(error == 6 && reading == (type == 1));
                    assert(state.start == 100 + strlen("previous message"));
                    assert(qcom_macos_volume_within(state.tid, state.start, 42, 100));
                    assert(!qcom_macos_volume_within(state.tid, state.start, 43, 100));
                    assert(!qcom_macos_volume_within(state.tid, state.start, 42, 100 + i - 1));
                } else {
                    assert(!error);
                }
            }
        }
        bool ignored;
        for (int i = 0; i < size; ++i) assert(!qcom_macos_volume_byte(&state, 0, line[i], i, &ignored));
    }
    unsigned count = 0;
    for (unsigned i = 0; i < 64; ++i) if (qcom_macos_volume_room(count, true)) ++count;
    assert(count == 56 && qcom_macos_volume_room(count, false));
    assert(!qcom_macos_volume_room(64, false));
    assert(!strcmp(qcom_macos_disk_label("/dev/disk2s1"), "disk2s1"));
    assert(!strcmp(qcom_macos_disk_label("disk11"), "disk11"));
    const char *invalid[] = {NULL, "", "/dev/rdisk2", "disk", "disks1", "disk2s", "disk0s3s1",
                             "disk2s1/file", "disk00000", "disk3\n", "Data"};
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i)
        assert(!strcmp(qcom_macos_disk_label(invalid[i]), "-"));
}

int main(void) {
    test_progress();
    test_volume_origin();
    struct qcom_macos_bootlog_summary summary = {
        .version = QCOM_MACOS_SUMMARY_VERSION,
        .boot_uuid = "01234567-89ab-cdef-0123-456789abcdef",
        .hardware_error = 2, .activation_error = 13, .factory_error = QcomMacosLogMaxErrno,
    };
    assert(qcom_macos_bootlog_validate(&summary, BOOT));
    assert(!qcom_macos_bootlog_validate(&summary, NULL));
    assert(!qcom_macos_bootlog_validate(&summary, ""));
    assert(!qcom_macos_bootlog_validate(&summary, BOOT "0"));
    assert(!qcom_macos_bootlog_validate(&summary, "01234567-89AB-CDEF-0123-456789ABCDE0"));
    struct qcom_macos_bootlog_summary zero_uuid = {
        .version = QCOM_MACOS_SUMMARY_VERSION,
        .boot_uuid = "00000000-0000-0000-0000-000000000000",
    };
    assert(!qcom_macos_bootlog_validate(&zero_uuid, zero_uuid.boot_uuid));

    summary.events = QCOM_MACOS_SUMMARY_MAX_EVENTS;
    summary.count = QCOM_MACOS_SUMMARY_CAPACITY;
    for (unsigned i = 0; i < summary.count; ++i)
        summary.observations[i] = (struct qcom_macos_log_observation){i + 2, i % 3 + 1, i % 3 ? QCOM_MACOS_LOG_OIC : 0};
    const unsigned last = summary.count - 1;
    summary.observations[last].pid = QCOM_MACOS_SUMMARY_PID_MAX;
    assert(qcom_macos_bootlog_validate(&summary, BOOT));

    // A bad field anywhere rejects the entire record before the first print.
#define REJECT(field, value) do { \
        struct qcom_macos_bootlog_summary bad = summary; \
        bad.field = (value); \
        assert(!qcom_macos_bootlog_validate(&bad, BOOT)); \
    } while (0)
    REJECT(version, QCOM_MACOS_SUMMARY_VERSION + 1);
    REJECT(boot_uuid[0], 0);
    REJECT(boot_uuid[36], 'x');
    REJECT(reserved[0], 1);
    REJECT(reserved[1], 1);
    REJECT(reserved[2], 1);
    REJECT(hardware_error, QcomMacosLogMaxErrno + 1);
    REJECT(activation_error, UINT32_MAX);
    REJECT(factory_error, QcomMacosLogMaxErrno + 1);
    REJECT(status, QCOM_MACOS_LOG_TIMEOUT + 1);
    REJECT(events, QCOM_MACOS_SUMMARY_MAX_EVENTS + 1);
    REJECT(events, 0);
    REJECT(events, summary.count - 1);
    REJECT(count, 0);
    REJECT(count, QCOM_MACOS_SUMMARY_CAPACITY + 1);
    REJECT(observations[last].pid, 0);
    REJECT(observations[last].pid, 1);
    REJECT(observations[last].pid, QCOM_MACOS_SUMMARY_PID_MAX + 1);
    REJECT(observations[last].pid, summary.observations[1].pid);
    REJECT(observations[last].category, 0);
    REJECT(observations[last].category, 4);
    REJECT(observations[0].detail, QCOM_MACOS_LOG_OIC);
    REJECT(observations[0].detail, QCOM_MACOS_LOG_REDACTED);
    REJECT(observations[1].detail, 0);
    REJECT(observations[2].detail, 64 | QCOM_MACOS_LOG_OIC);
    REJECT(observations[2].detail, QCOM_MACOS_LOG_SEP_BEFORE | QCOM_MACOS_LOG_OIC);
    REJECT(observations[0].detail, QCOM_MACOS_LOG_SEP_AFTER | QCOM_MACOS_LOG_SEPARATE_SEP);
    summary.observations[0].detail = QCOM_MACOS_LOG_SEPARATE_SEP;
    summary.observations[1].detail = QCOM_MACOS_LOG_OIC_UCRT | QCOM_MACOS_LOG_REDACTED | QCOM_MACOS_LOG_SEPARATE_SEP;
    summary.observations[1].detail |= QCOM_MACOS_LOG_SEP_BEFORE | QCOM_MACOS_LOG_SEP_AFTER;
    assert(qcom_macos_bootlog_validate(&summary, BOOT));
#undef REJECT

    for (unsigned status = QCOM_MACOS_LOG_TOOL_ERROR; status <= QCOM_MACOS_LOG_TIMEOUT; ++status) {
        struct qcom_macos_bootlog_summary failed = summary;
        failed.status = status;
        assert(qcom_macos_bootlog_validate(&failed, BOOT));
        assert(failed.status == status && !failed.events && !failed.count);
        assert(failed.hardware_error == 2 && failed.activation_error == 13 &&
               failed.factory_error == QcomMacosLogMaxErrno);
        assert(qcom_macos_bootlog_validate(&failed, BOOT));
    }
    puts("PASS: Q8B boot log session, field bounds, unique PIDs and error summaries");
    return 0;
}
