// SPDX-License-Identifier: MIT
// Bounded public log metadata from this boot. The NVMe observer also asks
// Open Directory for policy decisions, without attempting authentication.
#import <Foundation/Foundation.h>
#import <OSLog/OSLog.h>
#import <OpenDirectory/OpenDirectory.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>
#include "qcom_macos_login_trial.h"
#include "QcomMacosLoginLog.h"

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
static unsigned classify(struct qcom_macos_login_log *s, OSLogEntryLog *entry, unsigned *code)
{
    NSString *process = entry.process;
    NSString *format = entry.formatString;
    if ([process isEqual:@"opendirectoryd"]) {
        ++s->directory;
        if ([format isEqual:@"Failed RecordVerifyPassword: %{odtypes:ODError}d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_OD_VERIFY_FAILED;
        }
        if ([format hasPrefix:@"Changing password failed for "]) return QCOM_MACOS_OD_CHANGE_FAILED;
        if ([format hasPrefix:@"Password change succeeded for "]) return QCOM_MACOS_OD_CHANGE_SUCCEEDED;
        if ([format isEqual:@"failed to update authentication authority error %{odtypes:ODError}d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_OD_UPDATE_FAILED;
        }
        if ([format hasPrefix:@"Password quality check failed during change for "] ||
            [format hasPrefix:@"Password malformed error during change for "]) return QCOM_MACOS_OD_QUALITY_FAILED;
        if ([format isEqual:@"Authentication failed with %{odtypes:ODError}d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_OD_AUTH_FAILED;
        }
        if ([format isEqual:@"Change password failed with %{odtypes:ODError}d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_OD_PASSWORD_CHANGE_ERROR;
        }
        if ([format isEqual:@"Failed creating unlock record %{public,uuid_t}.16P: failed to set unlock record: %{darwin.errno}d"] ||
            [format isEqual:@"Failed creating raw unlock record %{public,uuid_t}.16P: failed to set unlock record: %{darwin.errno}d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_OD_UNLOCK_WRITE_ERROR;
        }
        if ([format isEqual:@"Failed verifying %{public,uuid_t}.16P: failed to get unlock record: %{darwin.errno}d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_OD_UNLOCK_READ_ERROR;
        }
        // Other OS builds use a different prefix or no public integer.
        // Count these operations without inspecting any message components.
        if ([format localizedCaseInsensitiveContainsString:@"failed to set unlock record"])
            return QCOM_MACOS_OD_UNLOCK_WRITE_ERROR;
        if ([format localizedCaseInsensitiveContainsString:@"failed to get unlock record"])
            return QCOM_MACOS_OD_UNLOCK_READ_ERROR;
        if ([format containsString:@"No unlock record exists"]) return QCOM_MACOS_OD_UNLOCK_MISSING;
        if ([format containsString:@"Missing or invalid password attribute"] ||
            [format hasSuffix:@"Cached user does not have shadowhash data"]) return QCOM_MACOS_OD_PASSWORD_MISSING;
        if ([format hasPrefix:@"Failed to verify password"]) return QCOM_MACOS_OD_PASSWORD_VERIFY_ERROR;
        if ([format localizedCaseInsensitiveContainsString:@"password change not allowed"])
            return QCOM_MACOS_OD_PASSWORD_CHANGE_RESTRICTION;
    } else if ([process isEqual:@"authorizationhost"] || [process isEqual:@"authorizationhos"]) {
        ++s->host;
        if ([format isEqual:@"Starting PAM authentication"]) return QCOM_MACOS_PAM_START;
        if ([format isEqual:@"Starting PAM account management"]) return QCOM_MACOS_PAM_ACCOUNT;
        if ([format isEqual:@"pam_authenticate failed: %d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_PAM_AUTH_FAILED;
        }
        if ([format isEqual:@"pam_acct_mgmt failed: %d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_PAM_ACCOUNT_FAILED;
        }
        if ([format isEqual:@"pam_setcred failed: %d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_PAM_SETCRED_FAILED;
        }
        if ([format isEqual:@"pam_start failed: %d"] || [format hasPrefix:@"Unsupported PAM configuration"])
            return QCOM_MACOS_PAM_CONFIG_FAILED;
        if ([format isEqual:@"pam_set_item failed: %d"] || [format isEqual:@"pam_set_item2 failed: %d"] ||
            [format isEqual:@"pam_set_item3 failed: %d"] || [format isEqual:@"pam_set_data failed: %d"] ||
            [format isEqual:@"pam_set_data right failed: %d"] || [format isEqual:@"pam_set_data2 failed: %d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_PAM_ITEM_FAILED;
        }
        if ([format hasSuffix:@"Account not found or invalid."]) return QCOM_MACOS_PAM_USER_INVALID;
        if ([format containsString:@"Account locked after "] || [format containsString:@"Account temporarily locked "] ||
            [format containsString:@"account is disabled or inactive"]) return QCOM_MACOS_PAM_USER_LOCKED;
        if ([format containsString:@"check password policy failed"]) return QCOM_MACOS_PAM_POLICY_FAILED;
        if ([format containsString:@"check homedir failed"]) return QCOM_MACOS_PAM_HOME_FAILED;
        if ([format containsString:@"shell check failed"]) return QCOM_MACOS_PAM_SHELL_FAILED;
        if ([format hasPrefix:@"Unable to get APFS record"]) return QCOM_MACOS_LOGIN_APFS_FAILED;
    } else if ([process isEqual:@"SecurityAgent"]) {
        ++s->agent;
        if ([format isEqual:@"Authentication failure type = %ld"] ||
            [format containsString:@"authentication failed, "]) return QCOM_MACOS_AGENT_AUTH_FAILED;
    } else if ([process isEqual:@"loginwindow"]) {
        ++s->login;
        if ([format hasSuffix:@"Unable to Fast User Switch: User Authentication failed"])
            return QCOM_MACOS_LOGIN_SWITCH_FAILED;
        if ([format containsString:@"Unable to Fast User Switch: Authorization failed"])
            return QCOM_MACOS_LOGIN_AUTHORIZATION_FAILED;
        if ([format hasSuffix:@"Unable to Fast User Switch: Unable to communicate with SecurityAgent"])
            return QCOM_MACOS_LOGIN_AGENT_UNAVAILABLE;
        if ([format hasSuffix:@"Unable to Fast User Switch: user data unavailable"] ||
            [format hasSuffix:@"Unable to Fast User Switch: user attributes unavailable"] ||
            [format hasSuffix:@"Unable to Fast User Switch: in user attributes nil"])
            return QCOM_MACOS_LOGIN_USER_UNAVAILABLE;
        if ([format isEqual:@"%s |      pam_authenticate failed with error: %d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_PAM_AUTH_FAILED;
        }
        if ([format isEqual:@"%s |      pam_setcred failed: %d"]) {
            *code = error_code(entry);
            return QCOM_MACOS_PAM_SETCRED_FAILED;
        }
        if ([format containsString:@"pam_acct_mgmt failed"]) return QCOM_MACOS_PAM_ACCOUNT_FAILED;
        if ([format hasSuffix:@"pam_set_data failed"]) return QCOM_MACOS_PAM_ITEM_FAILED;
        if ([format hasSuffix:@"SASetSessionAuthenticatedFlag success"]) return QCOM_MACOS_LOGIN_SESSION_STARTED;
        if ([format containsString:@"SASetSessionAuthenticatedFlag failed"]) return QCOM_MACOS_LOGIN_SESSION_FAILED;
    }
    return 0;
}

static bool add_event(struct qcom_macos_login_log *s, OSLogEntryLog *entry, unsigned seconds)
{
    if (s->scanned >= QCOM_MACOS_LOGIN_LOG_LIMIT) return false;
    if (entry.processIdentifier < 2 || entry.processIdentifier > 99999) return true;
    unsigned code = 0;
    unsigned kind = classify(s, entry, &code);
    s->scanned = s->directory + s->host + s->agent + s->login;
    if (!kind) return true;
    unsigned pid = (unsigned)entry.processIdentifier;
    for (unsigned i = 0; i < s->count; ++i) {
        struct qcom_macos_login_event *row = &s->rows[i];
        if (row->pid == pid && row->kind == kind && row->code == code) {
            ++row->count;
            if (seconds < row->first) row->first = seconds;
            if (seconds > row->last) row->last = seconds;
            return true;
        }
    }
    if (s->count == QCOM_MACOS_LOGIN_LOG_SLOTS) return false;
    s->rows[s->count++] = (struct qcom_macos_login_event){pid, kind, code, 1, seconds, seconds};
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

static enum qcom_macos_login_status collect(struct qcom_macos_login_log *s)
{
    uint64_t deadline = uptime() + 36;
    OSLogStore *store = [OSLogStore localStoreAndReturnError:nil];
    if (!store) return QCOM_MACOS_LOGIN_STORE_UNAVAILABLE;
    OSLogPosition *start = [store positionWithTimeIntervalSinceLatestBoot:0];
    OSLogEnumerator *events = [store entriesEnumeratorWithOptions:0 position:start predicate:login_filter() error:nil];
    if (!events) return QCOM_MACOS_LOGIN_QUERY_FAILED;
    NSTimeInterval boot = NSDate.date.timeIntervalSince1970 - NSProcessInfo.processInfo.systemUptime;
    for (OSLogEntry *item in events) {
        @autoreleasepool {
            if (uptime() >= deadline) return QCOM_MACOS_LOGIN_TIMEOUT;
            if (![item isKindOfClass:OSLogEntryLog.class]) continue;
            NSTimeInterval time = item.date.timeIntervalSince1970 - boot;
            if (time >= 0 && time <= 1440 && !add_event(s, (OSLogEntryLog *)item, (unsigned)time))
                return s->scanned >= QCOM_MACOS_LOGIN_LOG_LIMIT ? QCOM_MACOS_LOGIN_LIMIT : QCOM_MACOS_LOGIN_GROUP_LIMIT;
        }
    }
    return uptime() >= deadline ? QCOM_MACOS_LOGIN_TIMEOUT : QCOM_MACOS_LOGIN_OK;
}

// This selector is independent of the timed login trial.
static bool commissioning_args(char *args)
{
    const char *required[] = {"login-log=1", "q8b-commission=1", "q8b-nvme=1", "q8b-apfs=1",
                              "data-persist=2", "data-fua=1", "q8b-radio=1", "q8b-usb=1"};
    bool found[sizeof required / sizeof *required] = {0};
    char *word;
    while ((word = strsep(&args, " \t\r\n"))) {
        size_t n = strcspn(word, "=");
        if (!n) continue;
        const char *excluded[] = {"q8b-ram", "autoreset", "q8s", "data-reset", "data-init-empty", "q8b-login-trace"};
        for (size_t i = 0; i < sizeof excluded / sizeof *excluded; ++i)
            if (strlen(excluded[i]) == n && !strncmp(word, excluded[i], n)) return false;
        for (size_t i = 0; i < sizeof found / sizeof *found; ++i) {
            if (strcspn(required[i], "=") != n || strncmp(word, required[i], n)) continue;
            if (found[i] || strcmp(word, required[i])) return false;
            found[i] = true;
        }
    }
    for (size_t i = 0; i < sizeof found / sizeof *found; ++i)
        if (!found[i]) return false;
    return true;
}

static bool commissioning_boot(void)
{
    char args[2048];
    size_t length = sizeof args;
    return !sysctlbyname("kern.bootargs", args, &length, NULL, 0) && length && length <= sizeof args &&
           strnlen(args, length) == length - 1 && commissioning_args(args);
}

static bool publish(const char *path, const void *data, size_t size, bool replace)
{
    char temporary[] = QCOM_MACOS_LOGIN_LOG_PATH ".XXXXXX";
    int fd = mkstemp(temporary);
    if (fd < 0) return false;
    bool complete = write(fd, data, size) == (ssize_t)size;
    if (close(fd) == 0 && complete && renamex_np(temporary, path, replace ? 0 : RENAME_EXCL) == 0)
        return true;
    unlink(temporary);
    return false;
}

// Unknown is distinct from zero. Reject booleans and out-of-range values
// instead of treating malformed directory data as a successful evaluation.
static int64_t policy_number(id value, uint32_t maximum)
{
    if (![value isKindOfClass:NSNumber.class] ||
        CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID()) return -1;
    double number = [value doubleValue];
    if (!(number >= 0 && number <= maximum) || number != (int64_t)number) return -1;
    return (int64_t)number;
}

static int policy_decision(BOOL allowed, NSError *error, struct qcom_macos_login_policy *p)
{
    if (allowed && !error) return 0;
    if (allowed || ![error.domain isEqual:ODFrameworkErrorDomain] ||
        error.code <= 0 || error.code > 10003) return QCOM_MACOS_POLICY_UNKNOWN;
    int64_t seconds = policy_number(error.userInfo[kODBackOffSeconds], UINT32_MAX);
    // Each field is shared by both nodes. Unknown (-1) ranks below a known zero.
    p->wait = MAX(p->wait, seconds);
    NSArray *details = error.userInfo[kODPolicyKeyEvaluationDetails];
    if ([details isKindOfClass:NSArray.class] && details.count && details.count <= 65535) {
        int failed = 0;
        for (NSDictionary *item in details) {
            if (![item isKindOfClass:NSDictionary.class]) return (int)error.code;
            NSNumber *ok = item[kODPolicyKeyPolicySatisfied];
            if (![ok isKindOfClass:NSNumber.class] ||
                CFGetTypeID((__bridge CFTypeRef)ok) != CFBooleanGetTypeID()) return (int)error.code;
            if (!ok.boolValue) ++failed;
        }
        p->denied = MAX(p->denied, failed);
    }
    return (int)error.code;
}

static int policy_limit(NSDictionary *policies)
{
    NSArray *rules = policies[kODPolicyCategoryAuthentication];
    if (![rules isKindOfClass:NSArray.class]) return -1;
    int limit = -1;
    for (NSDictionary *rule in rules) {
        if (![rule isKindOfClass:NSDictionary.class]) continue;
        NSDictionary *parameters = rule[kODPolicyKeyParameters];
        if (![parameters isKindOfClass:NSDictionary.class]) continue;
        int value = (int)policy_number(parameters[kODPolicyAttributeMaximumFailedAuthentications], 65535);
        if (value < 0) continue;
        if (limit >= 0 && value != limit) return -1;
        limit = value;
    }
    return limit;
}

// Optional local-node metadata. Keep only the retry count and last failure
// timestamp. The native attribute can be absent on other directory backends.
static void retry_metadata(id raw, struct qcom_macos_login_policy *p)
{
    if ([raw isKindOfClass:NSString.class]) raw = [raw dataUsingEncoding:NSUTF8StringEncoding];
    if (![raw isKindOfClass:NSData.class] || [raw length] > 65536) return;
    NSDictionary *info = [NSPropertyListSerialization propertyListWithData:raw
        options:NSPropertyListImmutable format:NULL error:nil];
    if (![info isKindOfClass:NSDictionary.class]) return;
    p->failed = (int)policy_number(info[@"failedLoginCount"], 65535);
    NSNumber *stamp = info[@"failedLoginTimestamp"];
    if ([stamp isKindOfClass:NSNumber.class] && CFGetTypeID((__bridge CFTypeRef)stamp) != CFBooleanGetTypeID() &&
        stamp.doubleValue > 0 && stamp.doubleValue <= 4102444799.0) p->last = (uint32_t)stamp.doubleValue;
}

static int32_t policy_lookup_error(NSError *error)
{
    if (![error.domain isEqual:ODFrameworkErrorDomain]) return QCOM_MACOS_POLICY_UNKNOWN;
    switch (error.code) {
    case kODErrorRecordNoLongerExists:
    case kODErrorCredentialsAccountNotFound:
    case kODErrorRecordAttributeNotFound:
    case kODErrorRecordAttributeValueNotFound:
        return QCOM_MACOS_POLICY_MISSING;
    default:
        return QCOM_MACOS_POLICY_UNKNOWN;
    }
}

static ODRecord *policy_record(ODNode *node, ODAttributeType attribute, NSString *value, int32_t *status)
{
    *status = QCOM_MACOS_POLICY_UNKNOWN;
    if (!node) return nil;
    NSArray *attributes = [attribute isEqual:kODAttributeTypeUniqueID]
        ? @[kODAttributeTypeRecordName, kODAttributeTypeGUID] : @[kODAttributeTypeGUID];
    NSError *error = nil;
    ODQuery *query = [ODQuery queryWithNode:node forRecordTypes:kODRecordTypeUsers
        attribute:attribute matchType:kODMatchEqualTo queryValues:value
        returnAttributes:attributes maximumResults:2 error:&error];
    NSArray *rows = error ? nil : [query resultsAllowingPartial:NO error:&error];
    if (rows.count > 1) {
        *status = QCOM_MACOS_POLICY_AMBIGUOUS;
        return nil;
    }
    if (!rows || error) {
        *status = policy_lookup_error(error);
        return nil;
    }
    if (!rows.count) *status = QCOM_MACOS_POLICY_MISSING;
    return rows.firstObject;
}

static NSUUID *policy_guid(ODRecord *record, int32_t *status)
{
    NSError *error = nil;
    NSArray *values = [record valuesForAttribute:kODAttributeTypeGUID error:&error];
    if (error) {
        *status = policy_lookup_error(error);
        return nil;
    }
    if (values.count != 1) {
        *status = values.count ? QCOM_MACOS_POLICY_AMBIGUOUS : QCOM_MACOS_POLICY_MISSING;
        return nil;
    }
    NSString *value = values.firstObject;
    if (![value isKindOfClass:NSString.class]) return nil;
    NSUUID *guid = [[NSUUID alloc] initWithUUIDString:value];
    if (!guid) return nil;
    uuid_t bytes;
    [guid getUUIDBytes:bytes];
    return uuid_is_null(bytes) ? nil : guid;
}

static void inspect_policy(struct qcom_macos_login_policy *p)
{
    ODSession *session = ODSession.defaultSession;
    ODNode *local = [ODNode nodeWithSession:session name:@"/Local/Default" error:nil];
    ODRecord *record = policy_record(local, kODAttributeTypeUniqueID, @"501", &p->local);
    if (!record) return;
    NSArray *values = [record valuesForAttribute:@"dsAttrTypeNative:accountPolicyData" error:nil];
    if (values.count == 1) retry_metadata(values.firstObject, p);
    NSError *error = nil;
    BOOL allowed = [record authenticationAllowedAndReturnError:&error];
    p->local = policy_decision(allowed, error, p);
    p->limit = policy_limit([record accountPoliciesAndReturnError:nil]);
    if (p->limit < 0) p->limit = policy_limit([local accountPoliciesAndReturnError:nil]);

    // Match PAM's name lookup. Keep the canonical name and both GUIDs in memory only.
    NSString *name = record.recordName;
    if (![name isKindOfClass:NSString.class] || !name.length) {
        p->auth = QCOM_MACOS_POLICY_MISSING;
        return;
    }
    NSUUID *first = policy_guid(record, &p->auth);
    if (!first) return;
    ODNode *search = [ODNode nodeWithSession:session type:kODNodeTypeAuthentication error:nil];
    ODRecord *other = policy_record(search, kODAttributeTypeRecordName, name, &p->auth);
    if (!other) return;
    NSUUID *second = policy_guid(other, &p->auth);
    if (!second) return;
    if (![first isEqual:second]) {
        p->auth = QCOM_MACOS_POLICY_MISMATCH;
        return;
    }
    error = nil;
    allowed = [other authenticationAllowedAndReturnError:&error];
    p->auth = policy_decision(allowed, error, p);
}

static void sample_policy(const char *uuid)
{
    struct qcom_macos_login_policy p = {.version = 1, .local = QCOM_MACOS_POLICY_UNKNOWN, .auth = QCOM_MACOS_POLICY_UNKNOWN,
        .wait = -1, .failed = -1, .limit = -1, .denied = -1};
    memcpy(p.boot_uuid, uuid, sizeof p.boot_uuid);
    inspect_policy(&p);
    time_t now = time(NULL);
    if (now > 0 && now <= 4102444799LL) p.utc = (uint32_t)now;
    p.uptime = (uint32_t)uptime();
    if (qcom_macos_login_policy_valid(&p, uuid)) publish(QCOM_MACOS_LOGIN_POLICY_PATH, &p, sizeof p, true);
}

static bool sample(struct qcom_macos_login_log *summary, bool live)
{
    memset(&summary->status, 0, sizeof *summary - offsetof(struct qcom_macos_login_log, status));
    alarm(40);
    enum qcom_macos_login_status status = collect(summary);
    if (status != QCOM_MACOS_LOGIN_OK) {
        memset(&summary->scanned, 0, sizeof *summary - offsetof(struct qcom_macos_login_log, scanned));
        summary->status = status;
    }
    summary->uptime = (unsigned)uptime();
    bool ok = qcom_macos_login_log_valid(summary, summary->boot_uuid) &&
              publish(QCOM_MACOS_LOGIN_LOG_PATH, summary, sizeof *summary, live);
    alarm(0);
    return ok;
}

int main(void)
{
    @autoreleasepool {
        unsigned duration = qcom_macos_login_trial_seconds();
        if (getuid() || geteuid() || (!duration && !commissioning_boot())) return 1;
        struct qcom_macos_login_log summary = {.version = 1};
        size_t size = sizeof summary.boot_uuid;
        uuid_t uuid;
        if (sysctlbyname("kern.bootsessionuuid", summary.boot_uuid, &size, NULL, 0) ||
            size != sizeof summary.boot_uuid || summary.boot_uuid[36] ||
            uuid_parse(summary.boot_uuid, uuid) || uuid_is_null(uuid)) return 1;
        if (!duration) {
            // No persistent listener. The kernel accepts only this boot UUID.
            dispatch_semaphore_t idle = dispatch_semaphore_create(1);
            NSData *boot = [NSData dataWithBytes:summary.boot_uuid length:sizeof summary.boot_uuid];
            while (uptime() < 30) sleep(1);
            while (uptime() <= 600) {
                @autoreleasepool {
                    // A stalled directory query must not stall event collection
                    // or cause an unbounded queue of overlapping snapshots.
                    if (!dispatch_semaphore_wait(idle, DISPATCH_TIME_NOW)) {
                        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                            @autoreleasepool { sample_policy(boot.bytes); }
                            dispatch_semaphore_signal(idle);
                        });
                    }
                    if (!sample(&summary, true)) return 3;
                }
                sleep(15);
            }
            return 0;
        }
        // Include the manual sign-in and leave time to publish before reset.
        while (uptime() < duration - 50) sleep(1);
        if (uptime() >= duration - 40) return 2;
        return sample(&summary, false) ? 0 : 3;
    }
}
