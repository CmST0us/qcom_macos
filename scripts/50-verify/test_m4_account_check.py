"""Run the Darwin probe against scripted directory, membership and clock replies."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


RUNTIME = Path(__file__).resolve().parents[2] / "board" / "runtime"
ARGS = "q8b-ram=1 data-persist=0 q8b-login-trace=1 autoreset=100"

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
static unsigned now, polls, last_poll;
static bool saw_empty;
static ODRecordRef home_user, admin_group;

static bool at(const char *name) { return !strcmp(step, name); }

static int bootargs(const char *key, void *buf, size_t *length, void *in, size_t size)
{
    assert(!strcmp(key, "kern.bootargs") && !in && !size);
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

static ODQueryRef query_local(CFAllocatorRef alloc, ODNodeType node, CFTypeRef type,
                              ODAttributeType attr, ODMatchType match, CFTypeRef value,
                              CFTypeRef projection, CFIndex maximum, CFErrorRef *error)
{
    assert(!alloc && !*error && node == kODNodeTypeLocalNodes);
    assert(match == kODMatchEqualTo && maximum == 2);
    if (type == kODRecordTypeGroups) {
        assert(home_user && !admin_group);
        assert(attr == kODAttributeTypeRecordName && CFEqual(value, CFSTR("admin")));
        assert(projection == kODAttributeTypeGUID);
        if (at("group-unavailable")) return NULL;
        return (ODQueryRef)CFRetain(CFSTR("group-query"));
    }
    assert(type == kODRecordTypeUsers && attr == kODAttributeTypeUniqueID);
    assert(CFEqual(value, CFSTR("501")) && projection == kODAttributeTypeNFSHomeDirectory);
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

static CFArrayRef mock_homes(ODRecordRef entry, ODAttributeType attr, CFErrorRef *error)
{
    assert(saw_empty && !home_user && !at("duplicate") && !at("duplicate-error"));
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
    assert(saw_empty && dir == AT_FDCWD && !strcmp(path, "/fixture"));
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
    return !at("non-admin") && !at("negative-error");
}

#define sysctlbyname bootargs
#define getuid() (strcmp(fault, "root") ? 65534 : 0)
#define geteuid() (strcmp(fault, "effective-root") ? 65534 : 0)
#define sleep advance
#define clock_gettime_nsec_np uptime
#define ODQueryCreateWithNodeType query_local
#define ODQueryCopyResults results
#define ODRecordCopyValues mock_homes
#define fstatat metadata
#define ODRecordContainsMember membership
#define main guest_main
#include "q8b_account_check.c"
#undef main

int main(int argc, char **argv)
{
    assert(argc == 6);
    args = argv[1];
    steps = argv[2];
    now = (unsigned)atoi(argv[3]);
    fault = argv[4];
    int result = guest_main();
    assert(polls == (unsigned)atoi(argv[5]));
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
            [self.program, args, steps, str(now), fault, str(polls)],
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
        for value in ("0", "99", "1441", "-100", "+100", "0100", "100s", "4294967396"):
            self.check("admin", 7, 0, args=ARGS.replace("100", value))
        for fault in ("truncated", "sysctl", "embedded", "root", "effective-root"):
            self.check("admin", 7, 0, fault=fault)
        self.check("admin", 7, 0, args=ARGS + " " + "x" * 2048)
        self.check("absent,admin", 0, 2,
                   args="other=1  autoreset=1440\tq8b-login-trace=1 data-persist=0 q8b-ram=1")

    def test_empty_baseline_required(self):
        self.check("admin", 1, 1)
        self.check("unavailable,admin", 1, 2)
        self.check("partial-error,admin", 1, 2)
        self.check("absent", 2, 3)
        self.check("absent,admin", 0, 2)
        self.check("unavailable,absent,admin", 0, 3)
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

    def test_deadline_and_stalled_services(self):
        self.check("admin", 7, 0, now=90)
        self.check("absent", 2, 1, now=89)
        self.check("blocked", 8, 1, now=89)
        self.check("absent,member-blocked", 8, 2, now=77)


if __name__ == "__main__":
    unittest.main()
