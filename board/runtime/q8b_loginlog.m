// SPDX-License-Identifier: MIT
// One read-only query of public log metadata from the current boot.
// Never request composed messages, string arguments, account data or payloads.
#import <Foundation/Foundation.h>
#import <OSLog/OSLog.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>
#include "q8b_login_trial.h"
#include "Q8BLoginLog.h"

static uint64_t uptime(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_SEC;
}

// Only called for known formats with a single integer error. Zero means that the
// system did not expose a usable public error code.
static unsigned error_code(OSLogEntryLog *entry)
{
    NSNumber *number = nil;
    for (OSLogMessageComponent *part in entry.components) {
        if (part.argumentCategory != OSLogMessageComponentArgumentCategoryInt64 &&
            part.argumentCategory != OSLogMessageComponentArgumentCategoryUInt64)
            continue;
        if (number || !part.argumentNumberValue) return 0;
        number = part.argumentNumberValue;
    }
    int64_t code = number.longLongValue;
    return code > 0 && code <= 99999 ? (unsigned)code : 0;
}

// Match the system's static format strings, scoped to the emitting process.
static unsigned classify(struct q8b_login_log *s, OSLogEntryLog *entry, unsigned *code)
{
    NSString *process = entry.process;
    NSString *format = entry.formatString;
    if ([process isEqual:@"opendirectoryd"]) {
        ++s->directory;
        if ([format isEqual:@"Failed RecordVerifyPassword: %{odtypes:ODError}d"]) {
            *code = error_code(entry);
            return Q8B_OD_VERIFY_FAILED;
        }
        if ([format hasPrefix:@"Changing password failed for "]) return Q8B_OD_CHANGE_FAILED;
        if ([format hasPrefix:@"Password change succeeded for "]) return Q8B_OD_CHANGE_SUCCEEDED;
        if ([format isEqual:@"failed to update authentication authority error %{odtypes:ODError}d"]) {
            *code = error_code(entry);
            return Q8B_OD_UPDATE_FAILED;
        }
        if ([format hasPrefix:@"Password quality check failed during change for "] ||
            [format hasPrefix:@"Password malformed error during change for "]) return Q8B_OD_QUALITY_FAILED;
        if ([format isEqual:@"Authentication failed with %{odtypes:ODError}d"]) {
            *code = error_code(entry);
            return Q8B_OD_AUTH_FAILED;
        }
        if ([format isEqual:@"Change password failed with %{odtypes:ODError}d"]) {
            *code = error_code(entry);
            return Q8B_OD_PASSWORD_CHANGE_ERROR;
        }
        if ([format isEqual:@"Failed creating unlock record %{public,uuid_t}.16P: failed to set unlock record: %{darwin.errno}d"] ||
            [format isEqual:@"Failed creating raw unlock record %{public,uuid_t}.16P: failed to set unlock record: %{darwin.errno}d"]) {
            *code = error_code(entry);
            return Q8B_OD_UNLOCK_WRITE_ERROR;
        }
        if ([format isEqual:@"Failed verifying %{public,uuid_t}.16P: failed to get unlock record: %{darwin.errno}d"]) {
            *code = error_code(entry);
            return Q8B_OD_UNLOCK_READ_ERROR;
        }
        // Other OS builds use a different prefix or no public integer.
        // Count these operations without inspecting any message components.
        if ([format localizedCaseInsensitiveContainsString:@"failed to set unlock record"])
            return Q8B_OD_UNLOCK_WRITE_ERROR;
        if ([format localizedCaseInsensitiveContainsString:@"failed to get unlock record"])
            return Q8B_OD_UNLOCK_READ_ERROR;
        if ([format containsString:@"No unlock record exists"]) return Q8B_OD_UNLOCK_MISSING;
        if ([format containsString:@"Missing or invalid password attribute"] ||
            [format hasSuffix:@"Cached user does not have shadowhash data"]) return Q8B_OD_PASSWORD_MISSING;
        if ([format hasPrefix:@"Failed to verify password"]) return Q8B_OD_PASSWORD_VERIFY_ERROR;
        if ([format localizedCaseInsensitiveContainsString:@"password change not allowed"])
            return Q8B_OD_PASSWORD_CHANGE_RESTRICTION;
    } else if ([process isEqual:@"authorizationhost"] || [process isEqual:@"authorizationhos"]) {
        ++s->host;
        if ([format isEqual:@"Starting PAM authentication"]) return Q8B_PAM_START;
        if ([format isEqual:@"Starting PAM account management"]) return Q8B_PAM_ACCOUNT;
        if ([format isEqual:@"pam_authenticate failed: %d"]) {
            *code = error_code(entry);
            return Q8B_PAM_AUTH_FAILED;
        }
        if ([format isEqual:@"pam_acct_mgmt failed: %d"]) {
            *code = error_code(entry);
            return Q8B_PAM_ACCOUNT_FAILED;
        }
        if ([format isEqual:@"pam_setcred failed: %d"]) {
            *code = error_code(entry);
            return Q8B_PAM_SETCRED_FAILED;
        }
        if ([format isEqual:@"pam_start failed: %d"] || [format hasPrefix:@"Unsupported PAM configuration"])
            return Q8B_PAM_CONFIG_FAILED;
        if ([format isEqual:@"pam_set_item failed: %d"] || [format isEqual:@"pam_set_item2 failed: %d"] ||
            [format isEqual:@"pam_set_item3 failed: %d"] || [format isEqual:@"pam_set_data failed: %d"] ||
            [format isEqual:@"pam_set_data right failed: %d"] || [format isEqual:@"pam_set_data2 failed: %d"]) {
            *code = error_code(entry);
            return Q8B_PAM_ITEM_FAILED;
        }
        if ([format hasSuffix:@"Account not found or invalid."]) return Q8B_PAM_USER_INVALID;
        if ([format containsString:@"Account locked after "] || [format containsString:@"Account temporarily locked "] ||
            [format containsString:@"account is disabled or inactive"]) return Q8B_PAM_USER_LOCKED;
        if ([format containsString:@"check password policy failed"]) return Q8B_PAM_POLICY_FAILED;
        if ([format containsString:@"check homedir failed"]) return Q8B_PAM_HOME_FAILED;
        if ([format containsString:@"shell check failed"]) return Q8B_PAM_SHELL_FAILED;
        if ([format hasPrefix:@"Unable to get APFS record"]) return Q8B_LOGIN_APFS_FAILED;
    } else if ([process isEqual:@"SecurityAgent"]) {
        ++s->agent;
        if ([format isEqual:@"Authentication failure type = %ld"] ||
            [format containsString:@"authentication failed, "]) return Q8B_AGENT_AUTH_FAILED;
    } else if ([process isEqual:@"loginwindow"]) {
        ++s->login;
        if ([format hasSuffix:@"Unable to Fast User Switch: User Authentication failed"])
            return Q8B_LOGIN_SWITCH_FAILED;
        if ([format containsString:@"Unable to Fast User Switch: Authorization failed"])
            return Q8B_LOGIN_AUTHORIZATION_FAILED;
        if ([format hasSuffix:@"Unable to Fast User Switch: Unable to communicate with SecurityAgent"])
            return Q8B_LOGIN_AGENT_UNAVAILABLE;
        if ([format hasSuffix:@"Unable to Fast User Switch: user data unavailable"] ||
            [format hasSuffix:@"Unable to Fast User Switch: user attributes unavailable"] ||
            [format hasSuffix:@"Unable to Fast User Switch: in user attributes nil"])
            return Q8B_LOGIN_USER_UNAVAILABLE;
        if ([format isEqual:@"%s |      pam_authenticate failed with error: %d"]) {
            *code = error_code(entry);
            return Q8B_PAM_AUTH_FAILED;
        }
        if ([format isEqual:@"%s |      pam_setcred failed: %d"]) {
            *code = error_code(entry);
            return Q8B_PAM_SETCRED_FAILED;
        }
        if ([format containsString:@"pam_acct_mgmt failed"]) return Q8B_PAM_ACCOUNT_FAILED;
        if ([format hasSuffix:@"pam_set_data failed"]) return Q8B_PAM_ITEM_FAILED;
        if ([format hasSuffix:@"SASetSessionAuthenticatedFlag success"]) return Q8B_LOGIN_SESSION_STARTED;
        if ([format containsString:@"SASetSessionAuthenticatedFlag failed"]) return Q8B_LOGIN_SESSION_FAILED;
    }
    return 0;
}

static bool add_event(struct q8b_login_log *s, OSLogEntryLog *entry, unsigned seconds)
{
    if (s->scanned >= Q8B_LOGIN_LOG_LIMIT) return false;
    if (entry.processIdentifier < 2 || entry.processIdentifier > 99999) return true;
    unsigned code = 0;
    unsigned kind = classify(s, entry, &code);
    s->scanned = s->directory + s->host + s->agent + s->login;
    if (!kind) return true;
    unsigned pid = (unsigned)entry.processIdentifier;
    for (unsigned i = 0; i < s->count; ++i) {
        struct q8b_login_event *row = &s->rows[i];
        if (row->pid == pid && row->kind == kind && row->code == code) {
            ++row->count;
            if (seconds < row->first) row->first = seconds;
            if (seconds > row->last) row->last = seconds;
            return true;
        }
    }
    if (s->count == Q8B_LOGIN_LOG_SLOTS) return false;
    s->rows[s->count++] = (struct q8b_login_event){pid, kind, code, 1, seconds, seconds};
    return true;
}

// Ask logd to filter static formats before the enumerator's limit. Directory
// lookups alone can fill a whole trial's budget before the login page appears.
static NSPredicate *login_filter(void)
{
    return [NSPredicate predicateWithFormat:
        @"(process == 'opendirectoryd' AND ("
         "formatString BEGINSWITH 'Failed RecordVerifyPassword:' OR "
         "formatString BEGINSWITH 'Changing password failed for ' OR "
         "formatString BEGINSWITH 'Password change succeeded for ' OR "
         "formatString BEGINSWITH 'failed to update authentication authority error ' OR "
         "formatString BEGINSWITH 'Password quality check failed' OR "
         "formatString BEGINSWITH 'Password malformed error' OR "
         "formatString BEGINSWITH 'Authentication failed with ' OR "
         "formatString BEGINSWITH 'Change password failed with ' OR "
         "formatString CONTAINS[c] 'failed to set unlock record' OR "
         "formatString CONTAINS[c] 'failed to get unlock record' OR "
         "formatString CONTAINS 'No unlock record exists' OR "
         "formatString CONTAINS 'Missing or invalid password attribute' OR "
         "formatString CONTAINS 'Cached user does not have shadowhash data' OR "
         "formatString BEGINSWITH 'Failed to verify password' OR "
         "formatString CONTAINS[c] 'password change not allowed')) OR "
         "((process == 'authorizationhost' OR process == 'authorizationhos') AND ("
         "formatString CONTAINS[c] 'pam' OR formatString CONTAINS[c] 'account ' OR "
         "formatString CONTAINS 'check password policy failed' OR "
         "formatString CONTAINS 'check homedir failed' OR formatString CONTAINS 'shell check failed' OR "
         "formatString BEGINSWITH 'Unable to get APFS record')) OR "
         "(process == 'SecurityAgent' AND (formatString CONTAINS 'authentication failed, ' OR "
         "formatString BEGINSWITH 'Authentication failure type')) OR "
         "(process == 'loginwindow' AND (formatString CONTAINS 'Unable to Fast User Switch' OR "
         "formatString CONTAINS 'pam_' OR "
         "formatString CONTAINS 'SASetSessionAuthenticatedFlag'))"];
}

static enum q8b_login_status collect(struct q8b_login_log *s)
{
    uint64_t deadline = uptime() + 36;
    OSLogStore *store = [OSLogStore localStoreAndReturnError:nil];
    if (!store) return Q8B_LOGIN_STORE_UNAVAILABLE;
    OSLogPosition *start = [store positionWithTimeIntervalSinceLatestBoot:0];
    OSLogEnumerator *events = [store entriesEnumeratorWithOptions:0 position:start predicate:login_filter() error:nil];
    if (!events) return Q8B_LOGIN_QUERY_FAILED;
    NSTimeInterval boot = NSDate.date.timeIntervalSince1970 - NSProcessInfo.processInfo.systemUptime;
    for (OSLogEntry *item in events) {
        @autoreleasepool {
            if (uptime() >= deadline) return Q8B_LOGIN_TIMEOUT;
            if (![item isKindOfClass:OSLogEntryLog.class]) continue;
            NSTimeInterval time = item.date.timeIntervalSince1970 - boot;
            if (time >= 0 && time <= 1440 && !add_event(s, (OSLogEntryLog *)item, (unsigned)time))
                return s->scanned >= Q8B_LOGIN_LOG_LIMIT ? Q8B_LOGIN_LIMIT : Q8B_LOGIN_GROUP_LIMIT;
        }
    }
    return uptime() >= deadline ? Q8B_LOGIN_TIMEOUT : Q8B_LOGIN_OK;
}

static bool publish(const struct q8b_login_log *s)
{
    const char temporary[] = Q8B_LOGIN_LOG_PATH ".tmp";
    int fd = open(temporary, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool complete = write(fd, s, sizeof *s) == sizeof *s;
    if (close(fd) == 0 && complete && renamex_np(temporary, Q8B_LOGIN_LOG_PATH, RENAME_EXCL) == 0)
        return true;
    unlink(temporary);
    return false;
}

int main(void)
{
    @autoreleasepool {
        unsigned duration = q8b_login_trial_seconds();
        if (!duration || getuid() || geteuid()) return 1;
        struct q8b_login_log summary = {.version = 1};
        size_t size = sizeof summary.boot_uuid;
        uuid_t uuid;
        if (sysctlbyname("kern.bootsessionuuid", summary.boot_uuid, &size, NULL, 0) ||
            size != sizeof summary.boot_uuid || summary.boot_uuid[36] ||
            uuid_parse(summary.boot_uuid, uuid) || uuid_is_null(uuid)) return 1;
        // Include the manual sign-in and leave time to publish before reset.
        while (uptime() < duration - 50) sleep(1);
        if (uptime() >= duration - 40) return 2;
        alarm(40);
        enum q8b_login_status status = collect(&summary);
        if (status != Q8B_LOGIN_OK) {
            memset(&summary.scanned, 0, sizeof summary - offsetof(struct q8b_login_log, scanned));
            summary.status = status;
        }
        summary.uptime = (unsigned)uptime();
        return q8b_login_log_valid(&summary, summary.boot_uuid) && publish(&summary) ? 0 : 3;
    }
}
