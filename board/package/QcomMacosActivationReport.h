// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only, bounded classifier for Apple's two-object .ips crash reports.
// Keep all free-form strings in the input buffer. Only a PID and an enum leave it.
#pragma once

struct qcom_macos_ips_span {
    const char *begin;
    const char *end;
};

static const char *qcom_macos_ips_space(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    return p;
}

static const char *qcom_macos_ips_string_end(const char *p, const char *end) {
    if (p == end || *p != '"') return NULL;
    while (++p < end) {
        if (*p == '"') return p + 1;
        if ((unsigned char)*p < 0x20) return NULL;
        if (*p == '\\' && ++p == end) return NULL;
    }
    return NULL;
}

// Skip nested values (notably the thread and image arrays) without recursion.
static const char *qcom_macos_ips_value_end(const char *p, const char *end) {
    char close[32];
    unsigned depth = 0;
    while (p < end) {
        if (*p == '"') {
            p = qcom_macos_ips_string_end(p, end);
            if (!p || !depth) return p;
            continue;
        }
        if (*p == '{' || *p == '[') {
            if (depth == sizeof close) return NULL;
            close[depth++] = *p == '{' ? '}' : ']';
        } else if (*p == '}' || *p == ']') {
            if (!depth) return p;
            if (close[--depth] != *p) return NULL;
            if (!depth) return p + 1;
        } else if (!depth && (*p == ',' || qcom_macos_ips_space(p, end) != p)) {
            return p;
        }
        ++p;
    }
    return NULL;
}

static int qcom_macos_ips_is(struct qcom_macos_ips_span value, const char *text) {
    size_t length = strlen(text);
    return value.begin && (size_t)(value.end - value.begin) == length &&
           memcmp(value.begin, text, length) == 0;
}

// Extract only a direct member. Reject ambiguous fields, broken boundaries
// and truncated reports, even if the requested key preceded the truncation.
static struct qcom_macos_ips_span qcom_macos_ips_field(struct qcom_macos_ips_span object, const char *name) {
    const struct qcom_macos_ips_span missing = {NULL, NULL};
    struct qcom_macos_ips_span result = missing;
    if (!object.begin) return missing;
    const char *end = object.end;
    const char *p = qcom_macos_ips_space(object.begin, end);
    if (p == end || *p++ != '{') return missing;
    for (;;) {
        p = qcom_macos_ips_space(p, end);
        const char *key = p;
        p = qcom_macos_ips_string_end(p, end);
        if (!p) return missing;
        struct qcom_macos_ips_span field = {key + 1, p - 1};
        p = qcom_macos_ips_space(p, end);
        if (p == end || *p++ != ':') return missing;
        const char *value = qcom_macos_ips_space(p, end);
        p = qcom_macos_ips_value_end(value, end);
        if (!p || p == value) return missing;
        if (qcom_macos_ips_is(field, name)) {
            if (result.begin) return missing;
            result = (struct qcom_macos_ips_span){value, p};
        }
        p = qcom_macos_ips_space(p, end);
        if (p == end) return missing;
        if (*p == '}' && qcom_macos_ips_space(p + 1, end) == end) return result;
        if (*p++ != ',') return missing;
    }
}

static int qcom_macos_ips_contains(const char *p, const char *end, const char *text) {
    const size_t length = strlen(text);
    for (; (size_t)(end - p) >= length; ++p) {
        if (*p == *text && !memcmp(p, text, length)) return 1;
    }
    return 0;
}

static int qcom_macos_ips_reason(struct qcom_macos_ips_span value) {
    if (!value.begin || *value.begin != '{') return 1;
    int category = 1;
    const char *p = value.begin;
    while (p < value.end) {
        if (*p != '"') {
            ++p;
            continue;
        }
        const char *start = p + 1;
        p = qcom_macos_ips_string_end(p, value.end);
        if (!p) return 1;
        const char *after = qcom_macos_ips_space(p, value.end);
        if (after < value.end && *after == ':') continue;
        if (qcom_macos_ips_contains(start, p - 1, "Failed to validate OIC")) {
            category = 2;
            // Both phrases must occur within one diagnostic string.
            if (qcom_macos_ips_contains(start, p - 1, "SEP communication")) return 3;
        }
    }
    return category;
}

// 0 unconfirmed, 1 this boot's SIGTRAP, 2 explicit OIC error, 3 OIC plus SEP.
static int qcom_macos_classify_activation_report(const char *data, size_t length,
                                          const char *boot_uuid, unsigned *pid) {
    if (!length || !boot_uuid || strlen(boot_uuid) != 36 ||
        !strcmp(boot_uuid, "00000000-0000-0000-0000-000000000000")) return 0;
    const char *end = data + length;
    const char *newline = data;
    while (newline < end && *newline != '\n') ++newline;
    if (newline == end) return 0;
    const struct qcom_macos_ips_span meta = {data, newline};
    const struct qcom_macos_ips_span body = {newline + 1, end};
    if (!qcom_macos_ips_is(qcom_macos_ips_field(meta, "bug_type"), "\"309\"") ||
        !qcom_macos_ips_is(qcom_macos_ips_field(body, "procName"), "\"mobileactivationd\"")) return 0;
    struct qcom_macos_ips_span uuid = qcom_macos_ips_field(body, "bootSessionUUID");
    if (!uuid.begin || uuid.end - uuid.begin != 38 || *uuid.begin != '"' ||
        uuid.end[-1] != '"' || strncasecmp(uuid.begin + 1, boot_uuid, 36)) return 0;
    const struct qcom_macos_ips_span exception = qcom_macos_ips_field(body, "exception");
    if (!qcom_macos_ips_is(qcom_macos_ips_field(exception, "type"), "\"EXC_BREAKPOINT\"") ||
        !qcom_macos_ips_is(qcom_macos_ips_field(exception, "signal"), "\"SIGTRAP\"")) return 0;
    const struct qcom_macos_ips_span process = qcom_macos_ips_field(body, "pid");
    if (!process.begin || process.end - process.begin > 6 || *process.begin == '0') return 0;
    unsigned number = 0;
    for (const char *p = process.begin; p < process.end; ++p) {
        if (*p < '0' || *p > '9') return 0;
        number = number * 10 + (unsigned)(*p - '0');
    }
    if (number < 2) return 0;
    *pid = number;
    const int asi = qcom_macos_ips_reason(qcom_macos_ips_field(body, "asi"));
    const int termination = qcom_macos_ips_reason(qcom_macos_ips_field(body, "termination"));
    return asi > termination ? asi : termination;
}
