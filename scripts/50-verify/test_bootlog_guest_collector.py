"""Run the macOS log collector against synthetic ndjson in a private working directory."""
import json
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "board"
BOOT = "DEADBEEF-0000-4000-ACED-000000000001"
ARM64E = "828906FF-D325-3BC9-9F28-0B3A8FD7AF5B"
EVENT = dict(processImagePath="/usr/libexec/mobileactivationd", processID=186, eventType="logEvent",
             bootUUID=BOOT, processImageUUID=ARM64E, eventMessage="service initialized")
OIC = "Failed to validate OIC."
SEP = "SEP communication"
FAULT = "Unexpected OIC/UCRT verification failure: "
RECORD = struct.Struct("<I37s3x6I48I")

# Test the actual Foundation pipe reader and atomic publisher without querying the host.
HARNESS = r"""
#include <stdint.h>
#include "QcomMacosBootLogSummary.h"
#undef QCOM_MACOS_SUMMARY_PATH
#define QCOM_MACOS_SUMMARY_PATH "summary"
#define main guest_main
#include "qcom_macos_bootlog.m"
#undef main

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "timebase")) {
        mach_timebase_info_data_t tb;
        if (mach_timebase_info(&tb) != KERN_SUCCESS || !tb.numer || !tb.denom) return 5;
        printf("%u %u\n", tb.numer, tb.denom);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "stall")) {
        signal(SIGTERM, SIG_IGN);
        close(STDOUT_FILENO);
        sleep(10);
        return 0;
    }
    @autoreleasepool {
        if (argc != 3 || !trial_arguments(argv[1])) return 2;
        struct qcom_macos_bootlog_summary s = {.version = QCOM_MACOS_SUMMARY_VERSION, .boot_uuid = TEST_BOOT};
        bool timeout = !strcmp(argv[2], "stall");
        char *const command[] = {timeout ? argv[0] : argv[2], timeout ? "stall" : "input", NULL};
        s.hardware_error = directory_error(".");
        s.activation_error = directory_error("absent");
        s.factory_error = directory_error("input");
        s.status = collect(&s, command, timeout ? NSEC_PER_MSEC * 100 : NSEC_PER_SEC * 3);
        if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD) return 4;
        return publish(&s) ? 0 : 3;
    }
}
"""
ARGS = "q8b-ram=1 data-persist=0 q8b-uart=1 boot-ui-trace=1 exc-name=mobileactivationd"


def ndjson(*rows):
    footer = dict(finished=1, count=len(rows))
    return b"".join(json.dumps(row).encode() + b"\n" for row in (*rows, footer))


def timed(pid, message, ticks):
    return dict(EVENT, processID=pid, eventMessage=message, machTimestamp=ticks)


@unittest.skipUnless(sys.platform == "darwin", "The guest probe uses the macOS SDK")
class BootLogGuestTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.program = Path(tmp.name) / "test-probe"
        subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-x", "objective-c", "-std=gnu11",
                        "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-framework", "Foundation",
                        "-I", BOARD / "package", "-I", BOARD / "runtime",
                        f'-DQCOM_MACOS_ACTIVATION_UUID="{ARM64E.lower()}"', f'-DTEST_BOOT="{BOOT}"',
                        "-", "-o", cls.program], input=HARNESS, text=True, check=True)
        timebase = subprocess.check_output([cls.program, "timebase"], text=True)
        numer, denom = map(int, timebase.split())
        cls.window = 250_000_000 * denom // numer

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.path = self.folder / "summary"

    def run_probe(self, data, program="/bin/cat", args=ARGS, expected=0):
        (self.folder / "input").write_bytes(data)
        run = subprocess.run([self.program, args, program], cwd=self.folder,
                             capture_output=True, timeout=6)
        self.assertEqual((run.returncode, run.stdout, run.stderr), (expected, b"", b""))
        self.assertFalse((self.folder / "summary.tmp").exists())
        if expected:
            return
        self.assertEqual(stat.S_IMODE(self.path.stat().st_mode), 0o600)
        fields = RECORD.unpack(self.path.read_bytes())
        self.assertEqual(fields[:5], (2, BOOT.encode() + b"\0", 0, 2, 20))
        return fields[5:]

    def test_categories_and_atomic_publication(self):
        data = ndjson(EVENT, dict(EVENT, eventMessage=OIC), dict(EVENT, eventMessage=SEP),
                      dict(EVENT, processID=244, eventMessage=OIC + " " + SEP),
                      dict(EVENT, processID=313))
        self.assertEqual(self.run_probe(data)[:12], (0, 5, 3, 186, 2, 9, 244, 3, 1, 313, 1, 0))
        previous = self.path.read_bytes()
        self.run_probe(ndjson(), expected=3)
        self.assertEqual(self.path.read_bytes(), previous)

    def test_verification_fault_redaction_and_same_event_cause(self):
        events = ndjson(
            dict(EVENT, eventMessage=FAULT + "<private>"),
            dict(EVENT, eventMessage="Failed to validate OIC, deactivating device."),
            dict(EVENT, eventMessage=SEP),
            dict(EVENT, processID=244, eventMessage=FAULT + SEP),
            dict(EVENT, processID=313, eventMessage="<redacted> SEP communication"),
            dict(EVENT, processID=378, eventMessage=FAULT + "<redacted>"))
        self.assertEqual(self.run_probe(events)[:15],
                         (0, 6, 4, 186, 2, 15, 244, 3, 2, 313, 1, 8, 378, 2, 6))

    def test_sep_order_uses_ticks_in_either_input_order(self):
        t = 10 * self.window
        events = ndjson(
            timed(186, OIC, t), timed(244, SEP, t + self.window),
            timed(313, SEP, t - 1), timed(313, SEP, t + 1),
            timed(186, SEP, t - self.window), timed(244, FAULT + "<private>", t),
            timed(313, OIC, t), timed(378, OIC, t), timed(378, SEP, t + 1))
        self.assertEqual(self.run_probe(events)[:15],
                         (0, 9, 4, 186, 2, 25, 244, 2, 46, 313, 2, 57, 378, 2, 41))

    def test_equal_distant_cross_pid_and_same_event_do_not_establish_order(self):
        t = 10 * self.window
        events = ndjson(
            timed(186, SEP, t), timed(186, OIC, t),
            timed(244, OIC, t), timed(244, SEP, t - self.window - 1),
            timed(244, SEP, t + self.window + 1),
            timed(313, SEP, t - 1), timed(378, OIC, t),
            timed(411, FAULT + SEP, t), timed(411, OIC, t + 1))
        self.assertEqual(self.run_probe(events)[:18],
                         (0, 9, 5, 186, 2, 9, 244, 2, 9, 313, 1, 8, 378, 2, 1, 411, 3, 3))

    def test_missing_and_invalid_ticks_preserve_untimed_evidence(self):
        rows = [dict(EVENT, eventMessage=OIC), timed(186, SEP, 2),
                timed(244, OIC, 2), dict(EVENT, processID=244, eventMessage=SEP)]
        for invalid in (None, False, True, 0, -1, 1.0, 1.25, "1", {}, [], 2**64 + 1):
            rows.extend([timed(186, OIC, invalid), timed(244, SEP, invalid)])
        self.assertEqual(self.run_probe(ndjson(*rows))[:9],
                         (0, len(rows), 2, 186, 2, 9, 244, 2, 9))

    def test_only_native_mach_timestamp_can_establish_order(self):
        events = ndjson(
            dict(EVENT, eventMessage=SEP, machContinuousTimestamp=1,
                 timestamp="2026-01-01 00:00:00.000000+0000"),
            dict(EVENT, eventMessage=OIC, machContinuousTimestamp=2,
                 timestamp="2026-01-01 00:00:00.001000+0000"),
            timed(244, OIC + " " + SEP, 1))
        self.assertEqual(self.run_probe(events)[:9], (0, 3, 2, 186, 2, 9, 244, 3, 1))

    def test_unsigned_ticks_preserve_one_tick_and_do_not_wrap(self):
        last = 2**64 - 1
        events = ndjson(timed(186, SEP, last - 1), timed(186, OIC, last),
                        timed(244, OIC, last), timed(244, SEP, 1), timed(244, SEP, -2),
                        timed(313, OIC, last - self.window - 1), timed(313, SEP, last))
        self.assertEqual(self.run_probe(events)[:12],
                         (0, 7, 3, 186, 2, 25, 244, 2, 9, 313, 2, 9))

    def test_timing_history_uses_the_event_limit(self):
        rows = [timed(186, SEP, 1)] + [timed(186, SEP, 3 * self.window)] * 2046
        rows.append(timed(186, OIC, 2))
        self.assertEqual(self.run_probe(ndjson(*rows))[:6], (0, 2048, 1, 186, 2, 25))
        self.path.unlink()
        self.assertEqual(self.run_probe(ndjson(*rows, EVENT)), (2,) + (0,) * 50)

    def test_wrong_identity_and_invalid_streams(self):
        wrong = [dict(EVENT, **change) for change in (
            dict(bootUUID="DEADBEEF-0000-4000-ACED-000000000002"),
            dict(processImageUUID="9D5DFFA2-6446-39B8-BF6A-532F032816A2"),
            dict(processImagePath="/usr/libexec/other"), dict(processID=True),
            dict(processID=100000), dict(eventMessage=None))]
        invalid = [ndjson(EVENT, row) for row in wrong]
        invalid.extend([b"", b"{\n", ndjson(EVENT)[:-1], ndjson() * 2,
                        ndjson(EVENT).replace(b'"count": 1', b'"count": 0')])
        for stream in invalid:
            with self.subTest(length=len(stream)):
                self.assertEqual(self.run_probe(stream), (3,) + (0,) * 50)
                self.path.unlink()

    def test_empty_query_failure_limits_and_deadline(self):
        many = ndjson(*(dict(EVENT, processID=100 + i) for i in range(17)))
        cases = [(ndjson(), "/bin/cat", 0), (b"", "/usr/bin/false", 1),
                 (many, "/bin/cat", 2), (b"X" * 65537 + b"\n", "/bin/cat", 2),
                 (b"X" * (4 * 1024 * 1024 + 1), "/bin/cat", 2), (b"", "stall", 4)]
        for data, program, status in cases:
            with self.subTest(program=program, length=len(data)):
                self.assertEqual(self.run_probe(data, program), (status,) + (0,) * 50)
                self.path.unlink()

    def test_probe_requires_ram_activation_trial(self):
        for args in ("", ARGS + " data-persist=2", ARGS + " data-persist", ARGS + " exc-name",
                     ARGS.replace("q8b-ram=1", "q8b-ram=10"),
                     ARGS.replace("exc-name=mobileactivationd", "exc-name=mobileactivationdX")):
            self.run_probe(ndjson(), args=args, expected=2)
            self.assertFalse(self.path.exists())


if __name__ == "__main__":
    unittest.main()
