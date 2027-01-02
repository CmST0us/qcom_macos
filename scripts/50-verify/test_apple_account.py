"""Exercise the desktop command without opening the host's account or contacting Apple."""
from pathlib import Path
import subprocess
import tempfile
import unittest


COMMAND = Path(__file__).resolve().parents[2] / "board/runtime/desktop/QcomMacosAppleAccount.command"
PANE = "x-apple.systempreferences:com.apple.systempreferences.AppleIDSettings"


def compact(time, message, process="akd"):
    return f"2027-01-02 {time} E  {process}[123:456] [com.apple.authkit:auth] Error {message}"


class AppleAccountCommand(unittest.TestCase):
    def setUp(self):
        home = tempfile.TemporaryDirectory()
        self.addCleanup(home.cleanup)
        self.desktop_home = Path(home.name)
        for name in ("Application Support", "Preferences", "Caches"):
            (self.desktop_home / "Library" / name).mkdir(parents=True)

    def invoke(self, *args, offline=False, records=(), log_status=0, standby=False):
        script = COMMAND.read_text()
        script = script.replace("$HOME/Library/", "$fixture_dir/Library/")
        # Keep production commands bound to Apple system paths. Substitute
        # only this in-memory copy so the tests run on Linux builders too.
        for binary in ("usr/bin/open", "usr/bin/curl", "bin/launchctl", "bin/date", "usr/bin/log",
                       "usr/bin/nscurl", "usr/bin/sw_vers", "bin/ps", "usr/sbin/scutil",
                       "System/Library/PrivateFrameworks/ApplePushService.framework/apsctl"):
            script = script.replace("/" + binary, "fake_" + Path(binary).name)
        script = script.replace("/System/Library/ExtensionKit/Extensions/AppleIDSettings.appex/"
                                "Contents/MacOS/AppleIDSettings", "/bin/sh")
        stubs = r"""
fake_open() { echo "open $*"; }
fake_sw_vers() { echo '26C5035r'; }
fake_apsctl() {
    [ "$1" = status ] || return 1
    echo 'connection environment: development'
    echo 'courier status: Disconnected'
    echo 'connection environment: production'
    echo 'courier status: Connected'
    echo 'private metadata'
}
fake_scutil() {
    echo '  HTTPSEnable : 1'
    echo '  HTTPSProxy : private.example.invalid'
    echo '  SOCKSEnable : 0'
}
# Keep the query trace separate from any redirection of log's stderr.
exec 9>&2
fake_log() {
    printf 'query %s\n' "$*" >&9
    printf '%s\n' "$log_records"
    return "$log_status"
}
fake_launchctl() {
    echo 'private launchd details'
    if [ "$1" = print-disabled ]; then
        if [ "$standby" = 1 ] && [ "$2" = system ]; then
            echo '"com.apple.apsd" => disabled,'
        fi
        return 0
    fi
    case "$2" in
        */com.apple.akd) [ "$offline" = 0 ] ;;
        system/com.apple.mobileactivationd) echo 'pid = 32' ;;
        system/com.apple.apsd) echo 'pid = 57' ;;
    esac
}
fake_ps() {
    # Real Q8B: comm still shows the requested daemon even when ucomm is the stand-in.
    if [ "$4" = comm= ] && [ "$2" = 32 ]; then
        echo '/usr/libexec/mobileactivationd'
        return
    fi
    [ "$4" = ucomm= ] || return 1
    case "$standby $2" in
        "1 32") printf '%-16s\n' 'unixnu-absentd' ;;
        "0 32") echo 'mobileactivationd' ;;
        *" 57") echo 'apsd' ;;
    esac
}
fake_date() {
    case "$1 ${2-} ${3-}" in
        '-ju -f %Y-%m-%dT%H:%M:%SZ')
            case "$4" in
                2027-01-02T08:33:57Z|2027-01-02T08:33:57Zextra) echo 1798878837 ;;
                *) return 1 ;;
            esac
            return ;;
        '-ur 1798878837 +%Y-%m-%dT%H:%M:%SZ') echo '2027-01-02T08:33:57Z'; return ;;
    esac
    case "$1" in
        -ju) echo 1798675200 ;;
        +%s) echo 1798675204 ;;
        -u) echo '2026-12-31 00:00:04' ;;
    esac
}
fake_curl() {
    echo "request $*" >&2
    case "$offline $*" in
        1*idmsa.apple.com/) return 6 ;;
        1*gsa.apple.com/) return 60 ;;
        *) echo '403 Thu, 31 Dec 2026 00:00:00 GMT' ;;
    esac
}
fake_nscurl() {
    echo "native $*" >&9
    case "$offline $*" in
        1*idmsa.apple.com/) echo 'Error Domain=NSURLErrorDomain Code=-1003 userInfo=private' >&2; return 1 ;;
        1*gsa.apple.com/) echo 'private error'; return 1 ;;
        *) printf 'HTTP/2 302\r\nLocation: /private\r\nSet-Cookie: private\r\n' ;;
    esac
}
"""
        env = {"fixture_dir": str(self.desktop_home), "offline": str(int(offline)), "log_records": "\n".join(records),
               "log_status": str(log_status), "standby": str(int(standby))}
        return subprocess.run(["/bin/sh", "-c", stubs + script, COMMAND.name, *args],
                              env=env, capture_output=True, text=True)

    def test_only_opens_system_settings(self):
        result = self.invoke()
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout.strip(), "open -b com.apple.systempreferences " + PANE)
        self.assertEqual(result.stderr, "")
        bad = self.invoke("unexpected-input")
        self.assertEqual(bad.returncode, 64)
        self.assertNotIn("unexpected-input", bad.stdout + bad.stderr)

    def test_check_reports_transport_and_clock_without_opening_a_session(self):
        result = self.invoke("--check")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("private launchd details", result.stdout)
        self.assertNotIn("open ", result.stdout)
        self.assertIn("+4 秒", result.stdout)
        self.assertEqual(result.stdout.count("HTTP 403"), 4)
        self.assertEqual(result.stdout.count("URLSession HTTP 302"), 4)
        self.assertNotIn("private", result.stdout)
        self.assertIn("system/com.apple.apsd  launchd 已注册，进程在运行", result.stdout)
        self.assertEqual(result.stdout.count("/com.apple.akd  launchd 已注册"), 2)
        self.assertIn("HTTPSEnable", result.stdout)
        self.assertIn("APNs production  connected", result.stdout)
        self.assertNotIn("disconnected", result.stdout)
        self.assertNotIn("SOCKSEnable", result.stdout)
        urls = {"https://account.apple.com/", "https://appleid.cdn-apple.com/",
                "https://idmsa.apple.com/", "https://gsa.apple.com/"}
        for prefix in ("request -q --silent --head --output /dev/null ",
                       "native --head --ignore-location --max-time 8 --dump-header - --output /dev/null "):
            requests = [row for row in result.stderr.splitlines() if row.startswith(prefix)]
            self.assertEqual(len(requests), 4)
            self.assertEqual({row.split()[-1] for row in requests}, urls)
        self.assertNotIn("--insecure", result.stderr)

    def test_check_distinguishes_standin_and_disabled_from_registration(self):
        result = self.invoke("--check", standby=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("system/com.apple.apsd  launchd 已禁用", result.stdout)
        self.assertIn("system/com.apple.mobileactivationd  launchd 已注册，平台占位进程", result.stdout)
        self.assertNotIn("unixnu-absentd", result.stdout)

    def test_missing_user_directory_has_no_path_disclosure(self):
        (self.desktop_home / "Library/Preferences").rmdir()
        result = self.invoke("--check")
        self.assertEqual(result.returncode, 1)
        self.assertIn("用户目录不可用  Library/Preferences", result.stdout)
        self.assertNotIn(str(self.desktop_home), result.stdout + result.stderr)

    def test_web_opens_only_the_official_account_site(self):
        result = self.invoke("--web")
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout.strip(), "open -b com.apple.Safari https://account.apple.com/")
        self.assertEqual(result.stderr, "")
        self.assertEqual(self.invoke("--web", "extra").returncode, 64)

    def test_service_dns_and_certificate_failures_are_distinct(self):
        result = self.invoke("--check", offline=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("com.apple.akd  未能确认注册", result.stdout)
        self.assertIn("idmsa.apple.com  DNS", result.stdout)
        self.assertIn("gsa.apple.com  证书", result.stdout)
        self.assertIn("idmsa.apple.com  URLSession NSURLErrorDomain Code=-1003", result.stdout)
        self.assertIn("gsa.apple.com  URLSession 未确认响应", result.stdout)
        self.assertNotIn("private", result.stdout)

    def test_errors_query_once_and_keep_domain_pairs_on_their_record(self):
        result = self.invoke("--errors", records=[
            compact("08:33:56.199", "Domain=AKUnderlyingADIErrors Code=-45061 "
                    "Error Domain=AKAnisetteError Code=-8025 <private>"),
            compact("08:33:57.698", "Domain=AKAuthenticationServerError Code=-22410 "
                    "Error Domain=AKAuthenticationError Code=-7010 "
                    "sample@example.invalid +1-202-555-0142 /tmp/synthetic-private"),
            compact("08:33:57.698", "Domain=UnsupportedError Code=123 "
                    "Error Domain=NSURLErrorDomain Code=-1009"),
            compact("08:33:57.911", "Domain=AKAuthenticationError Code=42"),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(result.stderr.splitlines()), 1)
        self.assertIn("query show --info --style compact --timezone UTC", result.stderr)
        self.assertIn("--last 2m", result.stderr)
        for text in ("<private>", "sample@example.invalid", "202-555-0142", "/tmp/synthetic-private"):
            self.assertNotIn(text, result.stderr)
        self.assertEqual(result.stdout.splitlines(), [
            "2027-01-02T08:33:56.199Z akd AKUnderlyingADIErrors=-45061 AKAnisetteError=-8025",
            "2027-01-02T08:33:57.698Z akd AKAuthenticationServerError=-22410 AKAuthenticationError=-7010",
            "2027-01-02T08:33:57.698Z akd NSURLErrorDomain=-1009",
            "2027-01-02T08:33:57.911Z akd AKAuthenticationError=42",
        ])

    def test_errors_at_explicit_utc(self):
        result = self.invoke("--errors", "2027-01-02T08:33:57Z", records=[
            compact("08:33:57.145", "Domain=AKAnisetteError Code=-8004"),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr.count("query show "), 1)
        self.assertIn("--timezone UTC", result.stderr)
        self.assertNotIn("--last", result.stderr)
        self.assertIn("--start @1798878777 --end @1798878897", result.stderr)
        self.assertEqual(result.stdout.strip(), "2027-01-02T08:33:57.145Z akd AKAnisetteError=-8004")

    def test_errors_reject_invalid_time_before_query(self):
        for value in ("not-a-time", "2027-01-02T08:33:57", "2027-02-30T08:33:57Z",
                      "2027-01-02T08:33:57Zextra"):
            with self.subTest(value=value):
                result = self.invoke("--errors", value)
                self.assertEqual(result.returncode, 64)
                self.assertNotIn("query ", result.stderr)

    def test_errors_ignore_unknown_domains_and_malformed_codes(self):
        result = self.invoke("--errors", records=[
            compact("08:33:57.145", "Domain=OtherAKAnisetteError Code=-8004"),
            compact("08:33:57.146", "Domain=AKAuthenticationError Code=<private>"),
            compact("08:33:57.147", "Domain=AKAnisetteError Code=-8004suffix"),
            compact("08:33:57.148", "Domain=AKAuthenticationError Domain=Other Code=-42"),
            compact("08:33:57.149", "Domain=AKAnisetteError Code=99999999999"),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("未发现", result.stdout)
        for text in ("Other", "AKAnisetteError=", "AKAuthenticationError=", "<private>", "suffix"):
            self.assertNotIn(text, result.stdout + result.stderr)

    def test_errors_report_query_failure(self):
        result = self.invoke("--errors", log_status=1)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("query show ", result.stderr)
        self.assertIn("失败", result.stdout + result.stderr)
        self.assertNotIn("未发现", result.stdout + result.stderr)

    def test_push_and_activation_errors_expose_numeric_codes_only(self):
        result = self.invoke("--errors", records=[
            compact("08:33:57.123", "Domain=com.apple.MobileActivation.ErrorDomain Code=-1 "
                    "Error Domain=NSOSStatusErrorDomain Code=-25308} private", "apsd"),
            compact("08:33:57.124", "Domain=APSErrorDomain Code=1 private", "unlisted-private-name"),
        ])
        self.assertEqual(result.stdout.splitlines(), [
            "2027-01-02T08:33:57.123Z apsd com.apple.MobileActivation.ErrorDomain=-1 NSOSStatusErrorDomain=-25308",
            "2027-01-02T08:33:57.124Z APSErrorDomain=1",
        ])

    def test_volume_group_vfs_patch_and_primary_interface_invariants(self):
        repo = COMMAND.parents[3]
        series = (repo / "board/patches/xnu-12377/series").read_text().splitlines()
        self.assertIn("qcom-macos-volume-group-vfs.patch", series)
        patch = (repo / "board/patches/xnu-12377/qcom-macos-volume-group-vfs.patch").read_text()
        for token in (
            "VOL_CAP_FMT_VOL_GROUPS",
            "MNTK_SYSTEMDATA",
            "MNT_DONTBROWSE",
            "NATIVE_VG_SYS_INO_TAG   0x0ffffffe00000000ULL",
            "NATIVE_VG_DATA_ROOT_INO 0x0fffffff00000002ULL",
            "native_owner_vg_vget",
            "native_owner_vg_deactivate",
            "native_owner_vg_pack_ino",
            "VFC_VFSREADDIR_EXTENDED",
        ):
            self.assertIn(token, patch)

        for rel in ("board/package/RadxaQ8BLanInterface.cpp", "board/package/QcomMacosEthernet.cpp"):
            text = (repo / rel).read_text()
            self.assertIn("setProperty(kIOPrimaryInterface, getUnitNumber() == 0)", text, rel)
