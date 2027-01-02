"""Exercise the desktop command without opening the host's account or contacting Apple."""
from pathlib import Path
import subprocess
import unittest


COMMAND = Path(__file__).resolve().parents[2] / "board/runtime/desktop/QcomMacosAppleAccount.command"
PANE = "x-apple.systempreferences:com.apple.systempreferences.AppleIDSettings"


class AppleAccountCommand(unittest.TestCase):
    def invoke(self, *args, offline=False):
        script = COMMAND.read_text()
        # Keep production commands bound to Apple system paths. Substitute
        # only this in-memory copy so the tests run on Linux builders too.
        for binary in ("usr/bin/open", "usr/bin/curl", "bin/launchctl", "bin/date"):
            script = script.replace("/" + binary, "fake_" + Path(binary).name)
        script = script.replace("/System/Library/ExtensionKit/Extensions/AppleIDSettings.appex/"
                                "Contents/MacOS/AppleIDSettings", "/bin/sh")
        stubs = r"""
fake_open() { echo "open $*"; }
fake_launchctl() {
    echo 'private launchd details'
    case "$2" in
        */com.apple.akd) [ "$offline" = 0 ] ;;
    esac
}
fake_date() {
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
"""
        return subprocess.run(["/bin/sh", "-c", stubs + script, COMMAND.name, *args],
                              env={"offline": str(int(offline))}, capture_output=True, text=True)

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
        requests = result.stderr.splitlines()
        self.assertEqual({request.split()[-1] for request in requests},
                         {"https://account.apple.com/", "https://appleid.cdn-apple.com/",
                          "https://idmsa.apple.com/", "https://gsa.apple.com/"})
        for request in requests:
            self.assertTrue(request.startswith("request -q --silent --head --output /dev/null "))
            self.assertNotIn("--insecure", request)

    def test_service_dns_and_certificate_failures_are_distinct(self):
        result = self.invoke("--check", offline=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("com.apple.akd  未能确认注册", result.stdout)
        self.assertIn("idmsa.apple.com  DNS", result.stdout)
        self.assertIn("gsa.apple.com  证书", result.stdout)
        self.assertNotIn("private launchd details", result.stdout)
