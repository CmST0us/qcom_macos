// SPDX-License-Identifier: MIT
// Only the login trial's bounded numeric summary crosses the runtime directory.
#pragma once

#define QCOM_MACOS_LOGIN_LOG_PATH "/private/var/run/QcomMacosLogin-v1"
#define QCOM_MACOS_LOGIN_POLICY_PATH "/private/var/run/QcomMacosLoginPolicy-v1"
#define QCOM_MACOS_LOGIN_LOG_SLOTS 48u
#define QCOM_MACOS_LOGIN_LOG_LIMIT 65536u

enum qcom_macos_login_status {
    QCOM_MACOS_LOGIN_OK,
    QCOM_MACOS_LOGIN_STORE_UNAVAILABLE,
    QCOM_MACOS_LOGIN_QUERY_FAILED,
    QCOM_MACOS_LOGIN_LIMIT,
    QCOM_MACOS_LOGIN_TIMEOUT,
    QCOM_MACOS_LOGIN_GROUP_LIMIT,
};

enum qcom_macos_login_kind {
    QCOM_MACOS_OD_VERIFY_FAILED = 1,
    QCOM_MACOS_OD_CHANGE_FAILED,
    QCOM_MACOS_OD_CHANGE_SUCCEEDED,
    QCOM_MACOS_OD_UPDATE_FAILED,
    QCOM_MACOS_OD_QUALITY_FAILED,
    QCOM_MACOS_PAM_START,
    QCOM_MACOS_PAM_AUTH_FAILED,
    QCOM_MACOS_PAM_ACCOUNT,
    QCOM_MACOS_PAM_ACCOUNT_FAILED,
    QCOM_MACOS_PAM_SETCRED_FAILED,
    QCOM_MACOS_PAM_CONFIG_FAILED,
    QCOM_MACOS_PAM_USER_INVALID,
    QCOM_MACOS_PAM_USER_LOCKED,
    QCOM_MACOS_PAM_POLICY_FAILED,
    QCOM_MACOS_PAM_HOME_FAILED,
    QCOM_MACOS_PAM_SHELL_FAILED,
    QCOM_MACOS_LOGIN_APFS_FAILED,
    QCOM_MACOS_AGENT_AUTH_FAILED,
    QCOM_MACOS_LOGIN_SWITCH_FAILED,
    QCOM_MACOS_LOGIN_SESSION_STARTED,
    QCOM_MACOS_LOGIN_SESSION_FAILED,
    QCOM_MACOS_OD_AUTH_FAILED,
    QCOM_MACOS_OD_PASSWORD_CHANGE_ERROR,
    QCOM_MACOS_OD_UNLOCK_WRITE_ERROR,
    QCOM_MACOS_OD_UNLOCK_READ_ERROR,
    QCOM_MACOS_OD_UNLOCK_MISSING,
    QCOM_MACOS_OD_PASSWORD_MISSING,
    QCOM_MACOS_OD_PASSWORD_VERIFY_ERROR,
    QCOM_MACOS_OD_PASSWORD_CHANGE_RESTRICTION,
    QCOM_MACOS_LOGIN_AUTHORIZATION_FAILED,
    QCOM_MACOS_LOGIN_USER_UNAVAILABLE,
    QCOM_MACOS_LOGIN_AGENT_UNAVAILABLE,
    QCOM_MACOS_PAM_ITEM_FAILED,
};

struct qcom_macos_login_event {
    uint32_t pid, kind, code, count;
    uint32_t first, last; // Whole seconds since boot, independent of BootLog's start.
};

struct qcom_macos_login_log {
    uint32_t version;
    char boot_uuid[37];
    uint8_t reserved[3];
    uint32_t status, uptime, scanned, count;
    uint32_t directory, host, agent, login;
    struct qcom_macos_login_event rows[QCOM_MACOS_LOGIN_LOG_SLOTS];
};

_Static_assert(sizeof(struct qcom_macos_login_log) == 1228, "Q8B login log ABI");

// A separate file keeps directory latency and policy availability independent
// of the event summary. Only the NVMe commissioning observer publishes it.
enum qcom_macos_policy_result {
    QCOM_MACOS_POLICY_UNKNOWN = -1,
    QCOM_MACOS_POLICY_MISSING = -2,
    QCOM_MACOS_POLICY_AMBIGUOUS = -3,
    QCOM_MACOS_POLICY_MISMATCH = -4,
};

struct qcom_macos_login_policy {
    uint32_t version;
    char boot_uuid[37];
    uint8_t reserved[3];
    uint32_t uptime, utc, last;
    int32_t local, auth, failed, limit, denied;
    uint32_t padding;
    int64_t wait;
};

_Static_assert(sizeof(struct qcom_macos_login_policy) == 88, "Q8B login policy ABI");

static inline bool qcom_macos_login_boot_matches(const char boot[37], const char *uuid)
{
    return uuid && uuid[0] && !boot[36] && !memchr(boot, 0, 36) &&
           !strncasecmp(boot, uuid, 37) && strcmp(boot, "00000000-0000-0000-0000-000000000000");
}

static inline bool qcom_macos_login_policy_valid(const struct qcom_macos_login_policy *p, const char *uuid)
{
    return p->version == 1 && qcom_macos_login_boot_matches(p->boot_uuid, uuid) &&
           !p->reserved[0] && !p->reserved[1] && !p->reserved[2] && !p->padding &&
           p->uptime && p->uptime <= 1440 && p->utc <= 4102444799u && p->last <= 4102444799u &&
           p->local >= QCOM_MACOS_POLICY_MISMATCH && p->local <= 10003 &&
           p->auth >= QCOM_MACOS_POLICY_MISMATCH && p->auth <= 10003 &&
           p->failed >= -1 && p->failed <= 65535 && p->limit >= -1 && p->limit <= 65535 &&
           p->denied >= -1 && p->denied <= 65535 && p->wait >= -1 && p->wait <= 4294967295LL;
}

static inline bool qcom_macos_login_log_valid(const struct qcom_macos_login_log *s, const char *uuid)
{
    if (s->version != 1 || !qcom_macos_login_boot_matches(s->boot_uuid, uuid) ||
        s->reserved[0] || s->reserved[1] || s->reserved[2] ||
        s->status > QCOM_MACOS_LOGIN_GROUP_LIMIT || !s->uptime || s->uptime > 1440 ||
        s->scanned > QCOM_MACOS_LOGIN_LOG_LIMIT || s->count > QCOM_MACOS_LOGIN_LOG_SLOTS ||
        (uint64_t)s->directory + s->host + s->agent + s->login != s->scanned)
        return false;

    if (s->status != QCOM_MACOS_LOGIN_OK)
        return !s->count && !s->scanned;
    uint32_t remaining = s->scanned;
    for (unsigned i = 0; i < s->count; ++i) {
        const struct qcom_macos_login_event *row = &s->rows[i];
        if (row->pid < 2 || row->pid > 99999 || row->kind < QCOM_MACOS_OD_VERIFY_FAILED ||
            row->kind > QCOM_MACOS_PAM_ITEM_FAILED || row->code > 99999 ||
            !row->count || row->count > remaining || row->first > row->last || row->last > s->uptime)
            return false;
        if (row->code && row->kind != QCOM_MACOS_OD_VERIFY_FAILED && row->kind != QCOM_MACOS_OD_UPDATE_FAILED &&
            row->kind != QCOM_MACOS_PAM_AUTH_FAILED && row->kind != QCOM_MACOS_PAM_ACCOUNT_FAILED &&
            row->kind != QCOM_MACOS_PAM_SETCRED_FAILED && row->kind != QCOM_MACOS_OD_AUTH_FAILED &&
            row->kind != QCOM_MACOS_OD_PASSWORD_CHANGE_ERROR && row->kind != QCOM_MACOS_OD_UNLOCK_WRITE_ERROR &&
            row->kind != QCOM_MACOS_OD_UNLOCK_READ_ERROR && row->kind != QCOM_MACOS_PAM_ITEM_FAILED)
            return false;
        remaining -= row->count;
        for (unsigned j = 0; j < i; ++j) {
            const struct qcom_macos_login_event *prior = &s->rows[j];
            if (prior->pid == row->pid && prior->kind == row->kind && prior->code == row->code)
                return false;
        }
    }
    return true;
}
