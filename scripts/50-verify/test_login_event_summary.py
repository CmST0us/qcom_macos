"""Read-only login event classification, summary bounds and old guest compatibility."""
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from login_event_summary import report_loginlog  # noqa: E402

HEADER = "[Q8B] loginlog status=0 up=1390 scanned=2 count=1 od=0 host=2 agent=0 login=0\n"
EVENT = "[Q8B] loginlog pid=2468 kind=7 code=9 n=2 first=1156 last=1244\n"


class LoginLogTests(unittest.TestCase):
    def test_summary_is_atomic_and_bounded(self):
        records = HEADER + EVENT
        report = report_loginlog(records)
        self.assertIn("PAM 认证失败 错误码=9 次数=2", report)
        self.assertIn("末次=1244s", report)
        for bad in (records.rstrip(), records + HEADER, records.replace("host=2", "host=0"),
                    records.replace("last=1244", "last=1500"), records.replace("kind=7", "kind=34"),
                    records.replace("pid=2468", "pid=1"), records.replace("n=2", "n=3"),
                    records.replace(" n=2 ", " n=1 "),
                    records.replace("count=1", "count=2") + EVENT, records.replace("kind=7", "kind=3"),
                    records.replace("code=9", "code=malformed"), EVENT + HEADER, EVENT, HEADER):
            with self.subTest(line=bad):
                self.assertEqual(report_loginlog(bad), "登录汇总不完整或格式错误")
        self.assertIn("缺少", report_loginlog(""))
        empty = HEADER.replace("scanned=2", "scanned=0").replace("host=2", "host=0").replace("count=1", "count=0")
        self.assertIn("日志条目=0", report_loginlog(empty))
        self.assertIn("不可用", report_loginlog(empty.replace("status=0", "status=1")))
        self.assertIn("分组超限", report_loginlog(empty.replace("status=0", "status=5")))

    def test_distinct_codes_from_one_process_stay_separate(self):
        first = EVENT.replace("n=2", "n=1").replace("last=1244", "last=1156")
        second = EVENT.replace("n=2", "n=1").replace("first=1156", "first=1244").replace("code=9", "code=7")
        report = report_loginlog(HEADER.replace("count=1", "count=2") + first + second)
        self.assertIn("PAM 认证失败 错误码=9 次数=1", report)
        self.assertIn("PAM 认证失败 错误码=7 次数=1", report)

    def test_account_policy_requires_a_matching_guest(self):
        status = runpy.run_path(str(ROOT / "scripts/50-verify/verify-boot-logs.py"))["account_status"]
        messages = "exec: pid 201 q8b-account\nexit: pid 201 q8b-account status "
        self.assertNotIn("策略", status(messages + "0\n"))
        self.assertIn("策略允许认证", status(messages + "0\n", policy=True))
        for code in range(10, 17):
            event = messages + hex(code << 8) + "\n"
            self.assertNotIn("属于管理员组", status(event))
            self.assertIn("属于管理员组", status(event, policy=True))
            self.assertNotIn("策略允许认证", status(event, policy=True))
        self.assertIn("策略限制", status(messages + "0xe00\n", policy=True))

    @unittest.skipUnless(sys.platform == "darwin", "OSLog framework requires macOS")
    def test_guest_matches_only_numeric_templates(self):
        # Test doubles provide no way to access a user's message or arguments.
        source = r"""
#include <assert.h>
#define main loginlog_main
#include "q8b_loginlog.m"
#undef main
@interface Entry : NSObject
@property NSString *process;
@property NSString *formatString;
@property NSArray *components;
@property int processIdentifier;
@end
@implementation Entry
@end
@interface Number : NSObject
@end
@implementation Number
- (NSInteger)argumentCategory { return OSLogMessageComponentArgumentCategoryInt64; }
- (NSNumber *)argumentNumberValue { return @9; }
@end
@interface OtherNumber : Number
@end
@implementation OtherNumber
- (NSNumber *)argumentNumberValue { return @7; }
@end
int main(void) {
    @autoreleasepool {
        const char *base = "login-log=1 q8b-commission=1 q8b-nvme=1 q8b-apfs=1 data-persist=2 "
                           "data-fua=1 q8b-radio=1 q8b-usb=1";
        char args[256];
        strcpy(args, base);
        assert(commissioning_args(args));
        strcpy(args, base + strlen("login-log=1 "));
        assert(!commissioning_args(args));
        for (NSString *suffix in @[@"q8b-ram=1", @"autoreset=600", @"q8b-login-trace=2", @"data-init-empty",
                                    @"login-log=1", @"data-persist=2", @"q8b-nvme=0", @"q8s=1"]) {
            snprintf(args, sizeof args, "%s %s", base, suffix.UTF8String);
            assert(!commissioning_args(args));
        }
        struct q8b_login_log s = {.version=1, .boot_uuid="11223344-0102-0102-0102-010203040506", .uptime=1390};
        Entry *e = [Entry new];
        e.processIdentifier = 2468;
        NSPredicate *predicate = login_filter();
        e.process = @"opendirectoryd";
        e.formatString = @"Looked up directory service record";
        for (unsigned i = 0; i < Q8B_LOGIN_LOG_LIMIT + 1; ++i) {
            @autoreleasepool {
                assert(![predicate evaluateWithObject:e]);
            }
        }
        e.formatString = @"Authentication failed with %{odtypes:ODError}d";
        assert([predicate evaluateWithObject:e]);
        e.formatString = @"Failed creating unlock record %{public,uuid_t}.16P: failed to set unlock record: %{darwin.errno}d";
        assert([predicate evaluateWithObject:e]);
        struct q8b_login_log other = {0};
        e.components = @[[Number new]];
        e.formatString = @"Failed to set unlock record (%d)";
        assert([predicate evaluateWithObject:e] && add_event(&other, (OSLogEntryLog *)(id)e, 373));
        assert(other.rows[0].kind == Q8B_OD_UNLOCK_WRITE_ERROR && !other.rows[0].code);
        e.formatString = @"operation failed to get unlock record";
        assert([predicate evaluateWithObject:e] && add_event(&other, (OSLogEntryLog *)(id)e, 374));
        assert(other.rows[1].kind == Q8B_OD_UNLOCK_READ_ERROR && !other.rows[1].code);
        e.process = @"authorizationhost";
        e.formatString = @"pam_authenticate failed: %d";
        assert([predicate evaluateWithObject:e]);
        e.process = @"other";
        assert(![predicate evaluateWithObject:e]);
        OSLogEntryLog *row = (OSLogEntryLog *)(id)e;
        assert(add_event(&s, row, 1100) && !s.count && !s.scanned);
        e.process = @"authorizationhost";
        e.components = @[[Number new]];
        assert(add_event(&s, row, 1244) && add_event(&s, row, 1156));
        assert(s.scanned == 2 && s.count == 1 && s.rows[0].count == 2);
        assert(s.rows[0].first == 1156 && s.rows[0].last == 1244 && s.rows[0].code == 9);
        assert(s.rows[0].kind == Q8B_PAM_AUTH_FAILED);
        e.formatString = @"pam_authenticate failed: %@";
        e.components = @[[NSObject new]];
        assert(add_event(&s, row, 1300) && s.count == 1 && s.host == 3);
        e.process = @"opendirectoryd";
        e.formatString = @"Password change succeeded for '%@'";
        assert(add_event(&s, row, 1360) && s.count == 2 && s.rows[1].code == 0);
        assert(q8b_login_log_valid(&s, s.boot_uuid));
        assert(!q8b_login_log_valid(&s, "21223344-0102-0102-0102-010203040506"));
        s.rows[1] = s.rows[0];
        assert(!q8b_login_log_valid(&s, s.boot_uuid));
        s.count = Q8B_LOGIN_LOG_SLOTS;
        assert(!add_event(&s, row, 1340));
        assert(!q8b_login_log_valid(&s, s.boot_uuid));
        s.count = 1;
        s.status = Q8B_LOGIN_TIMEOUT;
        assert(!q8b_login_log_valid(&s, s.boot_uuid));

        s = (struct q8b_login_log){.version=1, .boot_uuid="11223344-0102-0102-0102-010203040506", .uptime=1390};
        e.process = @"authorizationhost";
        e.formatString = @"pam_authenticate failed: %d";
        e.components = @[[Number new]];
        assert(add_event(&s, row, 1156));
        e.components = @[[OtherNumber new]];
        assert(add_event(&s, row, 1244));
        assert(s.count == 2 && s.rows[0].code == 9 && s.rows[1].code == 7);
        assert(q8b_login_log_valid(&s, s.boot_uuid));

        s = (struct q8b_login_log){.version=1, .boot_uuid="11223344-0102-0102-0102-010203040506", .uptime=1390};
        e.process = @"loginwindow";
        e.formatString = @"%s | ERROR | Unable to Fast User Switch: Unable to communicate with SecurityAgent";
        assert([predicate evaluateWithObject:e] && add_event(&s, row, 700));
        assert(s.rows[0].kind == Q8B_LOGIN_AGENT_UNAVAILABLE);
        e.formatString = @"%s |      pam_authenticate failed with error: %d";
        e.components = @[[Number new], [Number new]];
        assert([predicate evaluateWithObject:e] && add_event(&s, row, 701));
        assert(s.rows[1].kind == Q8B_PAM_AUTH_FAILED && !s.rows[1].code);
        e.process = @"opendirectoryd";
        e.formatString = @"Failed to replace user record: Missing or invalid password attribute.";
        assert([predicate evaluateWithObject:e] && add_event(&s, row, 702));
        assert(s.rows[2].kind == Q8B_OD_PASSWORD_MISSING);
        while (s.count < Q8B_LOGIN_LOG_SLOTS) {
            ++e.processIdentifier;
            assert(add_event(&s, row, 703));
        }
        assert(add_event(&s, row, 704));
        assert(s.rows[Q8B_LOGIN_LOG_SLOTS - 1].count == 2 && q8b_login_log_valid(&s, s.boot_uuid));
        ++e.processIdentifier;
        assert(!add_event(&s, row, 705));
        s = (struct q8b_login_log){.scanned=Q8B_LOGIN_LOG_LIMIT - 1, .directory=Q8B_LOGIN_LOG_LIMIT - 1};
        assert(add_event(&s, row, 706) && s.scanned == Q8B_LOGIN_LOG_LIMIT);
        assert(!add_event(&s, row, 707));
    }
}
"""
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "loginlog-test"
            subprocess.run(["xcrun", "clang", "-std=gnu11", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                            "-framework", "OSLog", "-framework", "Foundation", "-I", str(ROOT / "board/package"),
                            "-I", str(ROOT / "board/runtime"), "-x", "objective-c", "-", "-o", binary],
                           input=source, text=True, check=True)
            subprocess.run([binary], check=True, timeout=10)
