// SPDX-License-Identifier: MIT
// One unprivileged launchd invocation. Only the wait status goes to BootLog.
#include <OpenDirectory/OpenDirectory.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include "qcom_macos_login_trial.h"
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>

enum result {
    NEW_ADMIN = 0,
    PREEXISTING = 1,
    NOT_OBSERVED = 2,
    NOT_ADMIN = 3,
    DIRECTORY_ERROR = 4,
    MEMBERSHIP_ERROR = 5,
    HOME_INVALID = 6,
    NOT_ENABLED = 7,
    QUERY_TIMEOUT = 8,
    AMBIGUOUS_UID = 9,
    // Terminal observations after local administrator membership is confirmed.
    AUTH_UID_MISSING = 10,
    AUTH_UID_AMBIGUOUS = 11,
    AUTH_GUID_MISMATCH = 12,
    AUTH_UNAVAILABLE = 13,
    AUTH_POLICY_DENIED = 14,
    AUTH_POLICY_UNKNOWN = 15,
    AUTH_TIMEOUT = 16,
    PROVISIONED_ADMIN = 17,
    RESUMED_ADMIN = 18,
};

enum { FIRST_UID = 501, START_AT = 60, POLL_SECONDS = 12, QUERY_SECONDS = 10, RESET_MARGIN = 10 };
static volatile sig_atomic_t timeout_result = QUERY_TIMEOUT;

static bool owns_home(CFStringRef home)
{
    char path[PATH_MAX];
    CFIndex size = 0, length = CFStringGetLength(home);
    if (CFStringGetBytes(home, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false,
                         (UInt8 *)path, sizeof(path) - 1, &size) != length ||
        size < 2 || path[0] != '/' || memchr(path, 0, size))
        return false;
    path[size] = 0;

    // Metadata only. The job need not be able to open the user's private home.
    struct stat st;
    return fstatat(AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW_ANY) == 0 &&
           S_ISDIR(st.st_mode) && st.st_uid == FIRST_UID;
}

// Two matches suffice to disprove uniqueness. Request only the needed attribute.
static CFArrayRef copy_records(ODNodeType node, ODRecordType type, ODAttributeType key,
                               CFStringRef value, ODAttributeType attribute, CFErrorRef *error)
{
    ODQueryRef query = ODQueryCreateWithNodeType(NULL, node,
        type, key, kODMatchEqualTo, value, attribute, 2, error);
    if (!query)
        return NULL;
    CFArrayRef records = *error ? NULL : ODQueryCopyResults(query, false, error);
    CFRelease(query);
    return records;
}

static enum result check_membership(ODRecordRef user)
{
    CFErrorRef error = NULL;
    CFArrayRef groups = copy_records(kODNodeTypeLocalNodes, kODRecordTypeGroups,
        kODAttributeTypeRecordName, CFSTR("admin"), kODAttributeTypeGUID, &error);
    enum result result = MEMBERSHIP_ERROR;
    if (groups && !error && CFArrayGetCount(groups) == 1) {
        ODRecordRef group = (ODRecordRef)CFArrayGetValueAtIndex(groups, 0);
        bool member = ODRecordContainsMember(group, user, &error);
        if (!error)
            result = member ? NEW_ADMIN : NOT_ADMIN;
    }
    if (groups) CFRelease(groups);
    if (error) CFRelease(error);
    return result;
}

static bool read_guid(ODRecordRef record, uuid_t guid)
{
    CFErrorRef error = NULL;
    CFArrayRef values = ODRecordCopyValues(record, kODAttributeTypeGUID, &error);
    bool valid = false;
    if (values && !error && CFArrayGetCount(values) == 1) {
        CFTypeRef value = CFArrayGetValueAtIndex(values, 0);
        uuid_string_t text;
        valid = CFGetTypeID(value) == CFStringGetTypeID() &&
                CFStringGetCString(value, text, sizeof(text), kCFStringEncodingASCII) &&
                uuid_parse(text, guid) == 0 && !uuid_is_null(guid);
    }
    if (values) CFRelease(values);
    if (error) CFRelease(error);
    return valid;
}

static bool account_denied(CFErrorRef error)
{
    if (!error || !CFEqual(CFErrorGetDomain(error), kODErrorDomainFramework))
        return false;
    switch (CFErrorGetCode(error)) {
    case kODErrorCredentialsAccountDisabled:
    case kODErrorCredentialsAccountExpired:
    case kODErrorCredentialsAccountInactive:
    case kODErrorCredentialsAccountTemporarilyLocked:
    case kODErrorCredentialsAccountLocked:
    case kODErrorCredentialsInvalidLogonHours:
    case kODErrorCredentialsInvalidComputer:
        return true;
    default:
        return false;
    }
}

static enum result check_authentication_node(ODRecordRef local, CFStringRef uid)
{
    // Keep the original alarm running across the entire observation.
    timeout_result = AUTH_TIMEOUT;
    CFErrorRef error = NULL;
    CFArrayRef records = copy_records(kODNodeTypeAuthentication, kODRecordTypeUsers,
        kODAttributeTypeUniqueID, uid, kODAttributeTypeGUID, &error);
    enum result result = AUTH_UNAVAILABLE;
    if (!records)
        goto done;
    CFIndex count = CFArrayGetCount(records);
    if (count > 1) {
        result = AUTH_UID_AMBIGUOUS;
        goto done;
    }
    if (error)
        goto done;
    if (!count) {
        result = AUTH_UID_MISSING;
        goto done;
    }
    ODRecordRef record = (ODRecordRef)CFArrayGetValueAtIndex(records, 0);
    uuid_t local_guid, auth_guid;
    if (!read_guid(local, local_guid) || !read_guid(record, auth_guid))
        goto done;
    if (uuid_compare(local_guid, auth_guid)) {
        result = AUTH_GUID_MISMATCH;
        goto done;
    }
    bool allowed = ODRecordAuthenticationAllowed(record, &error);
    if (allowed && !error)
        result = NEW_ADMIN;
    else
        result = !allowed && account_denied(error) ? AUTH_POLICY_DENIED : AUTH_POLICY_UNKNOWN;
done:
    if (records) CFRelease(records);
    if (error) CFRelease(error);
    return result;
}

static enum result observe(bool validate_account)
{
    CFErrorRef error = NULL;
    CFStringRef uid = CFSTR("501");
    CFArrayRef records = copy_records(kODNodeTypeLocalNodes, kODRecordTypeUsers,
        kODAttributeTypeUniqueID, uid, kODAttributeTypeNFSHomeDirectory, &error);
    CFArrayRef homes = NULL;
    enum result result = DIRECTORY_ERROR;
    if (!records)
        goto done;
    CFIndex count = CFArrayGetCount(records);
    // Even a partial reply with multiple matches invalidates this entire run.
    if (count > 1) {
        result = AMBIGUOUS_UID;
        goto done;
    }
    if (error)
        goto done;
    if (count == 0) {
        result = NOT_OBSERVED;
    } else if (!validate_account) {
        result = PREEXISTING;
    } else {
        ODRecordRef record = (ODRecordRef)CFArrayGetValueAtIndex(records, 0);
        homes = ODRecordCopyValues(record, kODAttributeTypeNFSHomeDirectory, &error);
        if (error)
            goto done;
        result = HOME_INVALID;
        if (homes && CFArrayGetCount(homes) == 1) {
            CFTypeRef home = CFArrayGetValueAtIndex(homes, 0);
            if (CFGetTypeID(home) == CFStringGetTypeID() && owns_home(home))
                result = check_membership(record);
            if (result == NEW_ADMIN)
                result = check_authentication_node(record, uid);
        }
    }
done:
    if (homes) CFRelease(homes);
    if (records) CFRelease(records);
    if (error) CFRelease(error);
    return result;
}

static void query_timeout(int signal_number)
{
    (void)signal_number;
    _exit(timeout_result);
}

static uint64_t uptime_seconds(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / UINT64_C(1000000000);
}

int main(void)
{
    enum qcom_macos_login_volume volume;
    unsigned seconds = qcom_macos_login_trial_options(&volume);
    if (!seconds || !getuid() || !geteuid())
        return NOT_ENABLED;

    // Bound even a stalled synchronous directory or membership request.
    struct sigaction action = {.sa_handler = query_timeout};
    sigset_t alarms;
    sigemptyset(&action.sa_mask);
    sigemptyset(&alarms);
    sigaddset(&alarms, SIGALRM);
    if (sigaction(SIGALRM, &action, NULL) || sigprocmask(SIG_UNBLOCK, &alarms, NULL))
        return NOT_ENABLED;

    const unsigned deadline = seconds - RESET_MARGIN;
    uint64_t next = START_AT;
    bool baseline = false;
    enum result last = NOT_ENABLED;
    while (next < deadline) {
        uint64_t now = uptime_seconds();
        if (now >= deadline)
            break;
        if (now < next) {
            sleep((unsigned)(next - now));
            continue;
        }
        unsigned remaining = (unsigned)(deadline - now);
        alarm(remaining < QUERY_SECONDS ? remaining : QUERY_SECONDS);
        const bool first_ufs = volume == QCOM_MACOS_RESUME_UFS && last == NOT_ENABLED;
        last = observe(volume == QCOM_MACOS_LAB_RAM || first_ufs || baseline);
        alarm(0);
        if (first_ufs && last != NOT_OBSERVED)
            return last == NEW_ADMIN ? RESUMED_ADMIN : last;
        // A provisioned account must pass on the first poll. A retry could
        // observe a different account that appeared after the trial began.
        if (volume == QCOM_MACOS_LAB_RAM)
            return last == NEW_ADMIN ? PROVISIONED_ADMIN : last;
        if (last == PREEXISTING || last == NEW_ADMIN || last == AMBIGUOUS_UID ||
            last >= AUTH_UID_MISSING)
            return last;
        // A failed query cannot prove absence. Allow home creation, group
        // changes and transient directory failures to settle on later polls.
        if (last == NOT_OBSERVED)
            baseline = true;
        next = uptime_seconds() + POLL_SECONDS;
    }
    return last;
}
