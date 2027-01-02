// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic .ips reports only. Exercise the same bounded reader as BootDiagExport.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "../package/QcomMacosActivationReport.h"
#include "../package/QcomMacosTrialClock.h"

#define BOOT "01234567-89AB-CDEF-0123-456789ABCDEF"
#define META "{\"bug_type\":\"309\"}\n"
#define BODY "{\"procName\" : \"mobileactivationd\", \"pid\" : 193," \
             "\"bootSessionUUID\":\"01234567-89ab-cdef-0123-456789abcdef\"," \
             "\"exception\":{\"signal\":\"SIGTRAP\",\"type\":\"EXC_BREAKPOINT\"}"
#define OIC "Failed to validate OIC."
#define SEP "Failed to validate OIC: SEP communication"
#define REPORT META BODY ",\"asi\":{\"libsystem\":[\"" SEP "\"]}}"

static void check(const char *report, int category) {
    unsigned pid = 0;
    assert(qcom_macos_classify_activation_report(report, strlen(report), BOOT, &pid) == category);
    assert(pid == (category ? 193u : 0u));
}

int main(void) {
    const uint64_t rtc = (1798296000ULL << 32) | 12;
    uint64_t utc = 0;
    assert(!qcom_macos_trial_utc(rtc, 19200000 * 15 + 1, 19200000, &utc) && utc == 1798296003);
    assert(!qcom_macos_trial_utc(rtc, 62500000 * 12, 62500000, &utc) && utc == 1798296000);
    assert(qcom_macos_trial_utc(rtc, 0, 0, &utc));
    assert(qcom_macos_trial_utc(rtc, 19200000 * 11, 19200000, &utc));
    assert(qcom_macos_trial_utc(0, 0, 19200000, &utc));
    assert(qcom_macos_trial_utc(4102444799ULL << 32, 19200000, 19200000, &utc));
    assert(utc == 1798296000);
    check(REPORT, 3);
    check(META BODY ",\"termination\":{\"reasons\":[\"" SEP "\"]}}\n", 3);
    check(META BODY ",\"asi\":{\"app\":[\"" OIC "\",\"SEP communication\"]}}", 2);
    check(META BODY ",\"asi\":{\"app\":[\"" OIC "\"]},\"termination\":{\"indicator\":\"SEP communication\"}}", 2);
    check(META BODY ",\"asi\":{\"app\":[\"SEP communication\"]}}", 1);
    check(META BODY ",\"threads\":[{\"asi\":{\"key\":[\"" SEP "\"]}}]}", 1);
    check(META BODY ",\"asi\":{\"" SEP "\":[\"unrelated\"]}}", 1);
    check(META BODY ",\"threads\":[{\"name\":\"ignore \\\"asi\\\":{} ] }\"}]}", 1);
    check(META BODY "}", 1);
    check(META BODY ",\"pid\":195}", 0);
    check(META BODY ",\"procName\":\"other\"}", 0);
    check(META BODY ",\"threads\":[{}]}", 1);
    check(META BODY ",\"threads\":[{}}]}", 0);
    check("{\"bug_type\":\"298\"}\n" BODY "}", 0);
    check(META "{\"pid\":193,\"other\":" BODY "}}", 0);
    check(META BODY ",\"deep\":[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]}" , 0);
    check("", 0);

    char changed[] = REPORT;
    char *keys[] = {"mobileactivationd", "SIGTRAP", "EXC_BREAKPOINT", "193", "01234567-89ab"};
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; ++i) {
        char *where = strstr(changed, keys[i]);
        assert(where);
        *where = 'x';
        check(changed, 0);
        *where = keys[i][0];
    }
    unsigned pid = 0;
    assert(!qcom_macos_classify_activation_report(REPORT, strlen(REPORT), "", &pid));
    for (size_t length = 0; length < strlen(REPORT); ++length) {
        assert(qcom_macos_classify_activation_report(REPORT, length, BOOT, &pid) == 0);
    }
    assert(pid == 0);
    puts("PASS: Q8B native activation report identity, truncation and diagnostic scope");
    return 0;
}
