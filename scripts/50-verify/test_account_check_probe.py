"""Run the Darwin probe against scripted directory, membership and clock replies."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


RUNTIME = Path(__file__).resolve().parents[2] / "board" / "runtime"
ARGS = "q8b-ram=1 data-persist=0 q8b-login-trace=1 autoreset=100"
LAB_ARGS = ARGS + " lab=1"

# Use real CF containers, but replace every account, filesystem, clock and
# boot-argument lookup. Each poll consumes one step, repeating the last step.
HARNESS = r"""
#include <OpenDirectory/OpenDirectory.h>
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static char *steps;
static const char *args, *step, *fault;
static unsigned now, polls, last_poll, boot_reads;
static bool expect_lab;
static bool saw_empty, confirmed_admin, checked_local_guid, checked_auth_guid, checked_policy;
static ODRecordRef home_user, admin_group, auth_user;

static bool at(const char *name) { return !strcmp(step, name); }

static int bootargs(const char *key, void *buf, size_t *length, void *in, size_t size)
{
    assert(!strcmp(key, "kern.bootargs") && !in && !size);
    ++boot_reads;
    assert(boot_reads == 1);
    if (!strcmp(fault, "sysctl")) return -1;
    size_t count = strlen(args) + 1;
    if (count > *length) return -1;
    memcpy(buf, args, count);
    if (!strcmp(fault, "truncated")) --count;
    if (!strcmp(fault, "embedded")) ((char *)buf)[1] = 0;
    *length = count;
    return 0;
}

static uint64_t uptime(clockid_t clock)
{
    assert(clock == CLOCK_UPTIME_RAW);
    return (uint64_t)now * 1000000000;
}

static unsigned advance(unsigned seconds)
{
    assert(seconds && seconds <= 60);
    now += seconds;
    return 0;
}

static ODQueryRef query_records(CFAllocatorRef alloc, ODNodeType node, CFTypeRef type,
                                ODAttributeType attr, ODMatchType match, CFTypeRef value,
                                CFTypeRef projection, CFIndex maximum, CFErrorRef *error)
{
    assert(!alloc && !*error);
    assert(match == kODMatchEqualTo && maximum == 2);
    if (type == kODRecordTypeGroups) {
        assert(node == kODNodeTypeLocalNodes && home_user && !admin_group);
        assert(attr == kODAttributeTypeRecordName && CFEqual(value, CFSTR("admin")));
        assert(projection == kODAttributeTypeGUID);
        if (at("group-unavailable")) return NULL;
        return (ODQueryRef)CFRetain(CFSTR("group-query"));
    }
    assert(type == kODRecordTypeUsers && attr == kODAttributeTypeUniqueID);
    assert(CFEqual(value, CFSTR("501")));
    if (node == kODNodeTypeAuthentication) {
        assert(confirmed_admin && !auth_user && projection == kODAttributeTypeGUID);
        if (at("auth-blocked")) pause();
        if (at("auth-unavailable")) return NULL;
        return (ODQueryRef)CFRetain(CFSTR("auth-query"));
    }
    assert(node == kODNodeTypeLocalNodes && !confirmed_admin);
    assert(projection == kODAttributeTypeNFSHomeDirectory);
    assert(!expect_lab || !polls);
    assert(now >= 60 && (!polls || now >= last_poll + 12));
    home_user = NULL;
    admin_group = NULL;
    last_poll = now;
    ++polls;
    if (steps) step = strsep(&steps, ",");
    if (at("blocked")) pause();
    if (at("unavailable")) return NULL;
    return (ODQueryRef)CFRetain(CFSTR("user-query"));
}

static CFArrayRef results(ODQueryRef query, bool partial, CFErrorRef *error)
{
    assert(query && !partial && !*error);
    if (CFEqual(query, CFSTR("auth-query"))) {
        if (at("auth-no-reply")) return NULL;
        if (at("auth-empty-error") || at("auth-error") || at("auth-duplicate-error"))
            *error = CFErrorCreate(NULL, kCFErrorDomainPOSIX, 5, NULL);
        const void *records[] = {CFSTR("auth-entry"), CFSTR("other-entry")};
        CFIndex count = at("auth-duplicate") || at("auth-duplicate-error") ? 2 : 1;
        if (at("auth-missing") || at("auth-empty-error")) count = 0;
        if (!*error && count == 1) auth_user = (ODRecordRef)records[0];
        return CFArrayCreate(NULL, records, count, &kCFTypeArrayCallBacks);
    }
    if (CFEqual(query, CFSTR("group-query"))) {
        if (at("no-group-reply")) return NULL;
        if (at("group-error"))
            *error = CFErrorCreate(NULL, kCFErrorDomainPOSIX, 5, NULL);
        const void *groups[] = {CFSTR("admin-entry"), CFSTR("other-group")};
        CFIndex count = at("duplicate-group") ? 2 : 1;
        if (at("missing-group")) count = 0;
        if (!*error && count == 1) admin_group = (ODRecordRef)groups[0];
        return CFArrayCreate(NULL, groups, count, &kCFTypeArrayCallBacks);
    }
    assert(CFEqual(query, CFSTR("user-query")));
    if (at("no-reply")) return NULL;
    if (at("partial-error") || at("duplicate-error"))
        *error = CFErrorCreate(NULL, kCFErrorDomainPOSIX, 5, NULL);
    if (at("absent")) saw_empty = true;
    // Distinct identities on successive polls expose stale membership checks.
    const void *records[] = {polls % 2 ? CFSTR("odd") : CFSTR("even"), CFSTR("duplicate")};
    CFIndex count = (at("duplicate") || at("duplicate-error")) ? 2 : 1;
    if (at("absent") || at("partial-error")) count = 0;
    return CFArrayCreate(NULL, records, count, &kCFTypeArrayCallBacks);
}

static CFArrayRef mock_values(ODRecordRef entry, ODAttributeType attr, CFErrorRef *error)
{
    if (attr == kODAttributeTypeGUID) {
        assert(confirmed_admin && auth_user && !*error);
        bool local = entry == home_user;
        assert(local || entry == auth_user);
        if (local) checked_local_guid = true;
        else checked_auth_guid = true;
        if (local && at("local-guid-missing")) return NULL;
        if (!local && at("auth-guid-error"))
            *error = CFErrorCreate(NULL, kCFErrorDomainPOSIX, 5, NULL);
        // The same synthetic GUID has different capitalization on each node.
        CFTypeRef guid = local ? CFSTR("aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa")
                               : CFSTR("AAAAAAAA-AAAA-AAAA-AAAA-AAAAAAAAAAAA");
        if (!local && at("guid-mismatch")) guid = CFSTR("bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb");
        if (at("guid-binary")) guid = kCFBooleanFalse;
        if (at("guid-invalid")) guid = CFSTR("invalid");
        if (at("guid-null")) guid = CFSTR("00000000-0000-0000-0000-000000000000");
        const void *values[] = {guid, guid};
        CFIndex count = !local && at("auth-guid-multiple") ? 2 : 1;
        if (!local && at("auth-guid-empty")) count = 0;
        return CFArrayCreate(NULL, values, count, &kCFTypeArrayCallBacks);
    }
    assert(saw_empty != expect_lab);
    assert(!home_user && !at("duplicate") && !at("duplicate-error"));
    assert(CFEqual(entry, polls % 2 ? CFSTR("odd") : CFSTR("even")));
    home_user = entry;
    assert(attr == kODAttributeTypeNFSHomeDirectory && !*error);
    if (at("home-query-error")) {
        *error = CFErrorCreate(NULL, kCFErrorDomainPOSIX, 5, NULL);
        return NULL;
    }
    if (at("missing-home")) return NULL;
    CFTypeRef value = CFSTR("/fixture");
    if (at("relative")) value = CFSTR("fixture");
    if (at("embedded-zero")) value = CFSTR("/fixture\0other");
    if (at("binary")) value = kCFBooleanFalse;
    const void *values[] = {value, value};
    return CFArrayCreate(NULL, values, at("many-homes") ? 2 : 1, &kCFTypeArrayCallBacks);
}

static int metadata(int dir, const char *path, struct stat *st, int flags)
{
    assert(saw_empty != expect_lab && dir == AT_FDCWD && !strcmp(path, "/fixture"));
    assert(flags == AT_SYMLINK_NOFOLLOW_ANY);
    if (at("not-ready")) return -1;
    st->st_mode = S_IFDIR | 0700;
    if (at("file")) st->st_mode = S_IFREG;
    if (at("link")) st->st_mode = S_IFLNK;
    st->st_uid = at("wrong-owner") ? 502 : 501;
    return 0;
}

static bool membership(ODRecordRef group, ODRecordRef member, CFErrorRef *error)
{
    assert(home_user && member == home_user);
    assert(admin_group && group == admin_group && !*error);
    if (at("member-blocked")) pause();
    if (at("member-error") || at("negative-error"))
        *error = CFErrorCreate(NULL, kCFErrorDomainPOSIX, 5, NULL);
    bool is_member = !at("non-admin") && !at("negative-error");
    confirmed_admin = is_member && !*error;
    return is_member;
}

static bool authentication_allowed(ODRecordRef entry, CFErrorRef *error)
{
    assert(confirmed_admin && auth_user && entry == auth_user && !*error);
    assert(checked_local_guid && checked_auth_guid && !checked_policy);
    checked_policy = true;
    if (at("policy-blocked")) pause();
    if (at("policy-no-error")) return false;
    if (at("policy-wrong-domain")) {
        *error = CFErrorCreate(NULL, kCFErrorDomainPOSIX, kODErrorCredentialsAccountDisabled, NULL);
        return false;
    }
    const struct { const char *step; CFIndex code; } cases[] = {
        {"disabled", kODErrorCredentialsAccountDisabled},
        {"expired", kODErrorCredentialsAccountExpired},
        {"inactive", kODErrorCredentialsAccountInactive},
        {"temporary-lock", kODErrorCredentialsAccountTemporarilyLocked},
        {"locked", kODErrorCredentialsAccountLocked},
        {"hours", kODErrorCredentialsInvalidLogonHours},
        {"computer", kODErrorCredentialsInvalidComputer},
        {"policy-unsupported", kODErrorPolicyUnsupported},
        {"policy-not-authorized", kODErrorCredentialsNotAuthorized},
        {"policy-true-error", kODErrorCredentialsAccountDisabled},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (at(cases[i].step)) {
            *error = CFErrorCreate(NULL, kODErrorDomainFramework, cases[i].code, NULL);
            return at("policy-true-error");
        }
    }
    return true;
}

#define sysctlbyname bootargs
#define getuid() (strcmp(fault, "root") ? 65534 : 0)
#define geteuid() (strcmp(fault, "effective-root") ? 65534 : 0)
#define sleep advance
#define clock_gettime_nsec_np uptime
#define ODQueryCreateWithNodeType query_records
#define ODQueryCopyResults results
#define ODRecordCopyValues mock_values
#define fstatat metadata
#define ODRecordContainsMember membership
#define ODRecordAuthenticationAllowed authentication_allowed
#define main guest_main
#include "qcom_macos_account_check.c"
#undef main

int main(int argc, char **argv)
{
    assert(argc == 7);
    args = argv[1];
    steps = argv[2];
    now = (unsigned)atoi(argv[3]);
    fault = argv[4];
    expect_lab = atoi(argv[6]) != 0;
    int result = guest_main();
    assert(boot_reads == 1 && polls == (unsigned)atoi(argv[5]));
    bool success = result == (expect_lab ? PROVISIONED_ADMIN : NEW_ADMIN) || result == RESUMED_ADMIN;
    assert(confirmed_admin == (success || (result >= AUTH_UID_MISSING && result <= AUTH_TIMEOUT)));
    assert(checked_policy == (success || result == AUTH_POLICY_DENIED ||
                              result == AUTH_POLICY_UNKNOWN));
    return result;
}
"""


@unittest.skipUnless(sys.platform == "darwin", "Requires the Darwin OpenDirectory SDK")
class AccountCheckTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name).resolve()
        cls.program = cls.root / "mock-account"
        cls.env = dict(os.environ, TMPDIR=str(cls.root), CLANG_MODULE_CACHE_PATH=str(cls.root / "cache"))
        subprocess.run(
            ["xcrun", "--no-cache", "--sdk", "macosx", "clang", "-std=gnu11", "-O2",
             "-Wall", "-Wextra", "-Werror", "-framework", "CoreFoundation",
             "-framework", "OpenDirectory", "-I", RUNTIME, "-x", "c", "-", "-o", cls.program],
            cwd=cls.root, env=cls.env, input=HARNESS, text=True, check=True,
        )

    def check(self, steps, code, polls, *, args=ARGS, now=20, fault=""):
        result = subprocess.run(
            [self.program, args, steps, str(now), fault, str(polls),
             str(int("lab=1" in args.split() or ("q8b-login-trace=2" in args.split() and steps.startswith("admin"))))],
            cwd=self.root, env=self.env, capture_output=True, timeout=5,
        )
        self.assertEqual((result.returncode, result.stdout, result.stderr), (code, b"", b""))

    def test_exact_boot_arguments(self):
        for word in ARGS.split():
            key, value = word.split("=")
            conflict = key + "=" + ("120" if key == "autoreset" else str(1 - int(value)))
            for part in ("", key, key + "=", "x" + word, word + "x", word + "=1",
                         word + " " + word, word + " " + conflict, conflict + " " + word):
                args = ARGS.replace(word, part)
                with self.subTest(args=args):
                    self.check("admin", 7, 0, args=args)
                    self.check("admin", 7, 0, args=args + " lab=1")
        for value in ("0", "99", "1441", "-100", "+100", "0100", "100s", "4294967396"):
            self.check("admin", 7, 0, args=ARGS.replace("100", value))
        for fault in ("truncated", "sysctl", "embedded", "root", "effective-root"):
            self.check("admin", 7, 0, fault=fault)
            self.check("admin", 7, 0, args=LAB_ARGS, fault=fault)
        self.check("admin", 7, 0, args=ARGS + " " + "x" * 2048)
        self.check("absent,admin", 0, 2,
                   args="other=1  autoreset=1440\tq8b-login-trace=1 data-persist=0 q8b-ram=1")

    def test_exact_optional_lab_flag(self):
        for option in ("lab", "lab=", "lab=0", "lab=01", "lab=1x", "lab=1=1",
                       "lab=1 lab=1", "lab=1 lab=0", "lab=0 lab=1", "lab lab=1"):
            with self.subTest(option=option):
                self.check("admin", 7, 0, args=ARGS + " " + option)
        for option in ("xlab=1", "labx=1", "other=lab=1"):
            with self.subTest(option=option):
                self.check("admin", 1, 1, args=ARGS + " " + option)
        self.check("admin", 17, 1, args="lab=1\t" + ARGS)

    def test_provisioned_account_requires_first_poll_success(self):
        for step, code in (("admin", 17), ("absent", 2), ("non-admin", 3),
                           ("unavailable", 4), ("no-reply", 4), ("partial-error", 4),
                           ("home-query-error", 4), ("member-error", 5), ("duplicate-group", 5),
                           ("wrong-owner", 6), ("link", 6), ("duplicate", 9), ("duplicate-error", 9),
                           ("auth-missing", 10), ("auth-duplicate", 11), ("guid-mismatch", 12),
                           ("auth-unavailable", 13), ("local-guid-missing", 13),
                           ("disabled", 14), ("policy-unsupported", 15)):
            with self.subTest(step=step):
                self.check(f"{step},admin", code, 1, args=LAB_ARGS)

    def test_empty_baseline_required(self):
        self.check("admin", 1, 1)
        self.check("unavailable,admin", 1, 2)
        self.check("partial-error,admin", 1, 2)
        self.check("absent", 2, 3)
        self.check("absent,admin", 0, 2)
        self.check("unavailable,absent,admin", 0, 3)

    def test_persistent_first_and_second_login(self):
        args = "q8b-login-trace=2 data-persist=2 data-fua=1 autoreset=100"
        self.check("absent,admin", 0, 2, args=args)
        self.check("admin", 18, 1, args=args)
        self.check("unavailable,admin", 4, 1, args=args)
        for word in args.split():
            self.check("admin", 7, 0, args=args.replace(word, ""))
            self.check("admin", 7, 0, args=args + " " + word)
        for conflict in ("lab=1", "q8b-ram=1", "data-reset=1", "data-init-empty=1"):
            self.check("admin", 7, 0, args=args + " " + conflict)
        self.check("absent,non-admin", 3, 3)
        self.check("absent,non-admin,admin", 0, 3)

    def test_duplicate_uid_stops_the_trial(self):
        self.check("duplicate,absent,admin", 9, 1)
        self.check("absent,duplicate,admin", 9, 2)
        self.check("absent,non-admin,duplicate,admin", 9, 3, args=ARGS.replace("100", "120"))
        self.check("duplicate-error,absent,admin", 9, 1)

    def test_errors_are_not_absence_or_membership(self):
        for step in ("unavailable", "no-reply", "partial-error", "home-query-error"):
            with self.subTest(step=step):
                self.check("absent," + step, 4, 3)

    def test_unique_local_group_and_same_user_record(self):
        for step in ("group-unavailable", "no-group-reply", "group-error", "missing-group",
                     "duplicate-group", "member-error", "negative-error"):
            with self.subTest(step=step):
                self.check("absent," + step, 5, 3)
        self.check("absent,member-error,admin", 0, 3)
        self.check("absent,duplicate-group,admin", 0, 3)

    def test_home_metadata(self):
        for step in ("missing-home", "relative", "embedded-zero", "binary", "many-homes",
                     "not-ready", "file", "link", "wrong-owner"):
            with self.subTest(step=step):
                self.check("absent," + step, 6, 3)
        self.check("absent,not-ready,admin", 0, 3)

    def test_authentication_node_requires_one_matching_identity(self):
        for step, code in (("auth-missing", 10), ("auth-duplicate", 11),
                           ("auth-duplicate-error", 11), ("guid-mismatch", 12)):
            with self.subTest(step=step):
                self.check(f"absent,{step},admin", code, 2)

    def test_authentication_node_and_guid_must_be_available(self):
        for step in ("auth-unavailable", "auth-no-reply", "auth-empty-error", "auth-error",
                     "local-guid-missing", "auth-guid-error", "auth-guid-empty",
                     "auth-guid-multiple", "guid-binary", "guid-invalid", "guid-null"):
            with self.subTest(step=step):
                self.check(f"absent,{step},admin", 13, 2)

    def test_only_explicit_account_policy_errors_mean_denial(self):
        for step in ("disabled", "expired", "inactive", "temporary-lock", "locked", "hours", "computer"):
            with self.subTest(step=step):
                self.check(f"absent,{step},admin", 14, 2)
        for step in ("policy-no-error", "policy-wrong-domain", "policy-unsupported",
                     "policy-not-authorized", "policy-true-error"):
            with self.subTest(step=step):
                self.check(f"absent,{step},admin", 15, 2)

    def test_deadline_and_stalled_services(self):
        self.check("admin", 7, 0, now=90)
        self.check("absent", 2, 1, now=89)
        self.check("blocked", 8, 1, now=89)
        self.check("absent,member-blocked", 8, 2, now=77)
        self.check("absent,auth-blocked", 16, 2, now=77)
        self.check("absent,policy-blocked", 16, 2, now=77)
        self.check("admin", 7, 0, args=LAB_ARGS, now=90)
        for step, code in (("blocked", 8), ("member-blocked", 8),
                           ("auth-blocked", 16), ("policy-blocked", 16)):
            with self.subTest(step=step):
                self.check(step, code, 1, args=LAB_ARGS, now=89)


if __name__ == "__main__":
    unittest.main()
