"""M4 时间线的内存反例和本地只读回放。"""
import io
import json
import os
from pathlib import Path
import runpy
import struct
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import display_log_decoder as graphics  # noqa: E402
import boot_observation_timeline as timeline  # noqa: E402


READER = runpy.run_path(str(timeline.READER))
with patch.object(sys, "path", sys.path.copy()):
    REPLAY = runpy.run_path(str(ROOT / "scripts/50-verify/replay-boot-captures.py"))
BLOCK = READER["BLOCK"]
TAG = "q8b-abcdef01"
TRIAL = dict(tag=TAG, boot_args=f"build-tag={TAG} autoreset=8", login_log=True, account_check=True)
CREATE = b"apfs_keybag_create:3781: failed to add apfs unlock records range in nx keybag, err = 6"
GET = b"apfs_keybag_get:2822: failed to get apfs volume keybag, err = 6"
ACCOUNT = b"[ 13.6]: exec: pid 42 QcomMacosUser\n[ 16.75]: exit: pid 42 QcomMacosUser status 0x1200\n"
GOP = b"[Q8B] GOP frame=12 export=1 adler32=1234abcd\n"
SUMMARY = (
    b"[Q8B] loginlog status=0 up=20 scanned=5 count=5 od=3 host=2 agent=0 login=0\n"
    b"[Q8B] loginlog pid=72 kind=7 code=9 n=1 first=19 last=19\n"
    b"[Q8B] loginlog pid=51 kind=24 code=0 n=1 first=15 last=15\n"
    b"[Q8B] loginlog pid=51 kind=25 code=6 n=1 first=16 last=16\n"
    b"[Q8B] loginlog pid=51 kind=23 code=5103 n=1 first=15 last=15\n"
    b"[Q8B] loginlog pid=71 kind=7 code=9 n=1 first=17 last=17\n"
)
MESSAGES = (b"[ 14.01]: " + CREATE.replace(b"create", b"init") + b"\n[ 14.2]: " + CREATE + b"0\n"
            b"[ 15.226583]: " + CREATE + b"\n[ 15.3]: " + CREATE + b"\n" + ACCOUNT + GOP + SUMMARY)


def samples(times=(0, 2, 4, 6, 8), setups=(0, 21, 21, 21, 0), *, scanout=None):
    rows = []
    for index, (seconds, setup) in enumerate(zip(times, setups)):
        shot = "1/12/1234abcd" if index >= 3 else "0/0/00000000"
        counters = f"copy={12 if index >= 3 else 11}"
        if scanout is not None:
            direct, copies = scanout[index]
            counters = f"copy={copies} cpu={copies}/0 direct={direct}"
        rows.append(
            f"#slot {index} t={seconds}s tag={TAG}\n"
            f"[cmdline] len=90 autoreset=1/8 tail={TRIAL['boot_args']}\n"
            f"[timebase] frequency=19200000 absolute={315000000 + seconds * 24000000} second=24000000\n"
            f"[q8b-ui] ws=10 login=11 setup={setup} chooser={22 if index == 0 else 0} "
            f"finder={31 if index >= 3 else 0} dock={32 if index >= 4 else 0}\n"
            f"[q8b-gop] {counters} shot={shot}\n")
    return rows


def window(rows=None, messages=MESSAGES, *, generation=12, resyncs=0, head=None, **changes):
    """真实 reader 布局。仅填充内存，保留未提交区的诱饵消息。"""
    if rows is None:
        rows = samples()
    header = dict(magic=b"SHLOG001", version=5, header_bytes=168, boot_id=1,
                  first_lba=31246080 - READER["LOG_BLOCKS"], window_blocks=READER["LOG_BLOCKS"],
                  msg_first=1, msg_blocks=1, msg_bytes=len(messages), slot_first=2, slot_blocks=1,
                  slot_count=len(rows), slots_written=len(rows), uptime_s=8, rounds=len(rows),
                  write_errors=0, gpt_open=0, gpt_last=0, state=2, tag=TAG.encode())
    header.update(changes)
    blob = bytearray((len(rows) + 2) * BLOCK)
    READER["HEADER"].pack_into(blob, 0, *(header[key] for key in READER["FIELDS"]))
    struct.pack_into("<11I", blob, READER["HEADER"].size, 0, graphics.EXPORT_BLOCKS,
                     graphics.FRAME_BYTES if generation else 0, generation, graphics.EXPORT_BLOCKS,
                     0, 0, 1, resyncs, len(messages) if head is None else head, 0)
    blob[BLOCK:2 * BLOCK] = (messages + SUMMARY).ljust(BLOCK, b"\0")
    for index, row in enumerate(rows, 2):
        blob[index * BLOCK:(index + 1) * BLOCK] = row.encode().ljust(BLOCK, b"\0")
    return bytes(blob).ljust(READER["LOG_BLOCKS"] * BLOCK, b"\0")


class TimelineTests(unittest.TestCase):
    def test_system_seconds_and_numeric_output(self):
        trial = dict(TRIAL, unused="fixture-only")
        with patch.object(timeline, "CAPTURES", None):
            result = timeline.summarize_window(trial, window())
        self.assertEqual(result, dict(
            tag=TAG, duration_s=8, chooser_s=13.125, setup_s=15.125, setup_stable_s=19.125,
            four_processes_s=21.125, gop_export_s=19.125, gop_frame=12, last_sample_s=21.125,
            apfs_create_err6_count=2, apfs_create_err6_s=15.226583, other_apfs_create_errno=60,
            apfs_get_err6_count=0, apfs_get_err6_s=None, other_apfs_get_errno=None,
            other_login_failure_kind=None, od_change_success_s=None, pam_account_s=None, session_authenticated_s=None,
            od_unlock_write_error_s=15, od_unlock_read_error_s=16,
            od5103_s=15, pam9_s=17, pam9_last_s=19, loginlog_up_s=20,
            account_exit_code=18, account_exit_s=16.75))
        self.assertEqual(json.loads(json.dumps(result, allow_nan=False)), result)
        self.assertEqual(trial, dict(TRIAL, unused="fixture-only"))

    def test_get_failure_can_precede_setup_and_be_joined_to_a_previous_line(self):
        messages = b"[ 13.01]: " + GET + b"\ncontinued" + GET + b"\n" + ACCOUNT + GOP + SUMMARY
        row = timeline.summarize_window(TRIAL, window(messages=messages))
        self.assertEqual(row["apfs_get_err6_count"], 2)
        self.assertEqual(row["apfs_get_err6_s"], 13.01)
        self.assertEqual(row["apfs_create_err6_count"], 0)
        self.assertTrue(timeline.has_volume_error(row))
        for truncated in (GET, GET + b"junk\n", GET.partition(b", err")[0]):
            with self.subTest(truncated=truncated), self.assertRaisesRegex(ValueError, "APFS"):
                timeline.summarize_window(TRIAL, window(messages=messages + truncated))

    def test_apfs_origin_uses_its_own_time_and_late_scope(self):
        messages = (b"[ 13.01]: unrelated" + GET + b"\n" + CREATE + b"\n"
                    b"[Q8B] apfs-event id=1 step=get error=6 pid=54 at_us=13011123\n"
                    b"[Q8B] apfs-event id=2 step=create error=6 pid=73 at_us=14222345\n"
                    b"[Q8B] apfs-scope id=2 via=volume bsd=disk2s1\n")
        row = timeline.volume_errors(messages, 16)
        self.assertIsNone(row["apfs_get_err6_s"])
        self.assertEqual(row["apfs_events"], [
            dict(id=1, stage="get", errno=6, pid=54, at_s=13.011123, scope=None, bsd=None),
            dict(id=2, stage="create", errno=6, pid=73, at_s=14.222345, scope="volume", bsd="disk2s1"),
        ])
        for old, new in ((b"id=1", b"id=2"), (b"step=create", b"step=get"), (b"13011123", b"15000000"),
                         (b"14222345", b"16000001"), (b"error=6", b"error=256"),
                         (b"scope id=2", b"scope id=3"), (b"disk2s1", b"disk2s1/name"), (GET, b"")):
            with self.subTest(new=new), self.assertRaisesRegex(ValueError, "APFS"):
                timeline.volume_errors(messages.replace(old, new), 16)
        with self.assertRaisesRegex(ValueError, "APFS"):
            timeline.volume_errors(messages + b"[Q8B] apfs-scope id=2 via=container bsd=-\n", 16)

    def test_container_identity_is_local_to_one_boot(self):
        mapping = b"[Q8B] apfs-containers data=57 system=58\n"
        messages = (GET + b"\n[Q8B] apfs-event id=1 step=get error=6 pid=74 at_us=13011123\n"
                    b"[Q8B] apfs-scope id=1 via=container bsd=- registry=57\n")
        for entry, name in ((57, "Data"), (58, "System"), (59, None)):
            row = timeline.volume_errors(mapping + messages.replace(b"=57", f"={entry}".encode()), 14)
            self.assertEqual(row["apfs_events"][0]["container"], name)
            self.assertIsNone(row["apfs_events"][0]["bsd"])
        row = timeline.volume_errors(messages + b"[Q8B] apfs-dropped count=3\n", 14)
        self.assertIsNone(row["apfs_events"][0]["container"])
        self.assertEqual(row["apfs_dropped"], 3)
        for invalid in (mapping * 2, mapping.replace(b"58", b"57"), mapping[:-1],
                        b"[Q8B] apfs-dropped count=3\n[Q8B] apfs-dropped count=2\n"):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(ValueError, "APFS"):
                timeline.volume_errors(invalid + messages, 14)

    def test_storage_service_snapshot_is_a_bounded_observation(self):
        sample = (b"[Q8B] storage-services at_us=13800000 events=1 "
                  b"container=1 volume=1 bsd=1 acm=1 aks=1 fde=-1 sep=0\n")
        original = GET + b"\n"
        event = b"[Q8B] apfs-event id=1 step=get error=6 pid=73 at_us=13700000\n"
        row = timeline.volume_errors(original + sample + event, 14)
        self.assertEqual(row["storage_services"], [
            dict(at_s=13.8, events=1, container=1, volume=1, bsd=1, acm=1, aks=1, fde=-1, sep=0)])
        self.assertNotIn("apfs_containers", row)
        for invalid in (sample * 2, sample[:-1], sample.replace(b"sep=0", b"sep=2"),
                        sample.replace(b"events=1", b"events=2"), sample.replace(b"138", b"136"),
                        sample.replace(b"138", b"148")):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(ValueError, "存储服务"):
                timeline.volume_errors(original + invalid + event, 14)
        scope = b"[Q8B] apfs-scope id=1 via=container bsd=- registry=57\n"
        for invalid in (sample + original + event, event + original, original + scope + event):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                timeline.volume_errors(invalid, 14)
        self.assertTrue(row["apfs_events"][0]["nearby_sample"])
        late = timeline.volume_errors(original + sample.replace(b"138", b"208") + event, 21)
        self.assertFalse(late["apfs_events"][0]["nearby_sample"])

    def test_internal_error_and_dispatch_result_are_independent(self):
        message = (CREATE + b"\n[Q8B] apfs-event id=1 step=create error=6 pid=73 at_us=13700000\n"
                   b"[Q8B] apfs-scope id=1 via=container bsd=- registry=57 returned_us=13700045 ok=1\n")
        for status in (0, 1):
            row = timeline.volume_errors(message.replace(b"ok=1", f"ok={status}".encode()), 14)
            event, = row["apfs_events"]
            self.assertEqual(event["returned_s"], 13.700045)
            self.assertIs(event["call_succeeded"], bool(status))
            self.assertTrue(timeline.has_volume_error(row))
        for invalid in (message.replace(b"13700045", b"13699999"), message.replace(b"13700045", b"14700045"),
                        message.replace(b"ok=1", b"ok=2"), message.replace(b" ok=1", b"")):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(ValueError, "APFS"):
                timeline.volume_errors(invalid, 14)

    def test_success_events_do_not_hide_a_separate_write_failure(self):
        messages = MESSAGES.replace(b"kind=7 code=9", b"kind=8 code=0")
        messages = messages.replace(b"kind=25 code=6", b"kind=3 code=0").replace(b"kind=23 code=5103", b"kind=20 code=0")
        row = timeline.summarize_window(TRIAL, window(messages=messages))
        self.assertEqual(row["od_unlock_write_error_s"], 15)
        self.assertEqual(row["od_change_success_s"], 16)
        self.assertEqual(row["pam_account_s"], 17)
        self.assertEqual(row["session_authenticated_s"], 15)
        self.assertIsNone(row["pam9_s"])

    def test_other_explicit_login_errors_are_not_reported_as_absent(self):
        messages = MESSAGES.replace(b"kind=7 code=9", b"kind=7 code=12")
        row = timeline.summarize_window(TRIAL, window(messages=messages))
        self.assertIsNone(row["pam9_s"])
        self.assertEqual(row["other_login_failure_kind"], 7)
        self.assertEqual(row["other_apfs_create_errno"], 60)
        self.assertEqual(row["apfs_create_err6_count"], 2)

    def test_three_consecutive_samples_of_one_setup_pid(self):
        cases = (
            ((0, 2, 4, 6, 8), (21, 21, 22, 22, 22), 21.125),
            ((0, 2, 4, 6, 8), (21, 21, 0, 21, 21), None),
            ((0, 2, 4, 6, 8), (21, 21, 21, 21, 21), 17.125),
            ((0, 5, 10, 12, 14), (21, 21, 21, 0, 0), 23.125),
            ((0, 2, 8, 10, 12), (21, 21, 21, 21, 21), 25.125),
        )
        for times, setups, expected in cases:
            with self.subTest(times=times, setups=setups):
                result = timeline.summarize_window(TRIAL, window(samples(times, setups), uptime_s=times[-1]))
                self.assertEqual(result["setup_stable_s"], expected)
        rows = samples((0, 5, 10, 12, 14), (21, 21, 21, 0, 0))
        rows[1] = rows[1].replace("435000000", "435000001")
        result = timeline.summarize_window(TRIAL, window(rows, uptime_s=14))
        self.assertIsNone(result["setup_stable_s"])

    def test_missing_optional_observations(self):
        rows = [row.replace("1/12/1234abcd", "0/0/00000000") for row in samples(setups=(0,) * 5)]
        trial = dict(TRIAL, login_log=False, account_check=False)
        result = timeline.summarize_window(trial, window(rows, b"[ 14.0]: other\n", generation=0))
        self.assertEqual(result["apfs_create_err6_count"], 0)
        for field in ("setup_s", "setup_stable_s", "gop_frame", "gop_export_s", "loginlog_up_s",
                      "od5103_s", "pam9_s", "apfs_create_err6_s", "account_exit_code", "account_exit_s"):
            self.assertIsNone(result[field], field)

    def test_window_start_is_checked_even_without_a_frame(self):
        rows = [row.replace("1/12/1234abcd", "0/0/00000000") for row in samples()]
        trial = dict(TRIAL, display=True)
        messages = MESSAGES.replace(GOP, b"")
        result = timeline.summarize_window(trial, window(rows, messages, generation=0))
        self.assertIsNone(result["gop_frame"])
        self.assertIsNone(result["gop_export_s"])
        for offset in (-1, 1):
            first_lba = 31246080 - READER["LOG_BLOCKS"] + offset
            with self.subTest(offset=offset), self.assertRaisesRegex(ValueError, "SHLOG001"):
                timeline.summarize_window(trial, window(rows, messages, generation=0, first_lba=first_lba))

    def test_untimed_exit_requires_a_complete_pair(self):
        for status, code in ((b"0", 0), (b"0x1100", 17), (b"0x1200", 18)):
            with self.subTest(code=code):
                messages = MESSAGES.replace(b"[ 16.75]: ", b"continuation ").replace(b"0x1200", status)
                row = timeline.summarize_window(TRIAL, window(messages=messages))
                self.assertEqual(row["account_exit_code"], code)
                self.assertIsNone(row["account_exit_s"])
                self.assertEqual(row["apfs_create_err6_s"], 15.226583)
        for old, new in ((b"exec: pid 42", b"exec: pid 41"), (b"0x1200", b"0x1209"), (b"0x1200\n", b"0")):
            with self.subTest(old=old), self.assertRaisesRegex(ValueError, "账户观察器"):
                messages = MESSAGES.replace(b"[ 16.75]: ", b"").replace(old, new)
                timeline.summarize_window(TRIAL, window(messages=messages))

    def test_untimed_first_apfs_error_cannot_borrow_a_later_timestamp(self):
        messages = MESSAGES.replace(b"[ 15.226583]: ", b"continuation ")
        row = timeline.summarize_window(TRIAL, window(messages=messages))
        self.assertEqual(row["apfs_create_err6_count"], 2)
        self.assertIsNone(row["apfs_create_err6_s"])
        self.assertEqual(row["account_exit_s"], 16.75)
        for truncated in (CREATE, CREATE + b"\r", CREATE[:-1], CREATE + b"junk\n"):
            with self.subTest(truncated=truncated), self.assertRaisesRegex(ValueError, "APFS"):
                timeline.summarize_window(TRIAL, window(messages=ACCOUNT + GOP + SUMMARY + truncated))

    def test_strict_tag_and_metadata(self):
        blob = window()
        for tag in (None, 42, "q8b-1234", "q8b-ABCDEF01", TAG + "\n", "../" + TAG, TAG + "/other"):
            with self.subTest(tag=tag), self.assertRaisesRegex(ValueError, "标签"):
                timeline.summarize(tag)
            with self.subTest(tag=tag), self.assertRaisesRegex(ValueError, "标签"):
                timeline.summarize_window(dict(TRIAL, tag=tag), blob)
        for trial in (None, {}, dict(TRIAL, tag="q8b-ffffffff"), dict(TRIAL, boot_args=""),
                      dict(TRIAL, boot_args=TRIAL["boot_args"] + " autoreset=8"),
                      dict(TRIAL, boot_args=TRIAL["boot_args"] + " build-tag=" + TAG),
                      dict(TRIAL, login_log=1), dict(TRIAL, account_check="true")):
            with self.subTest(trial=trial), self.assertRaises(ValueError):
                timeline.summarize_window(trial, blob)

    def test_armed_manifest_requires_one_valid_tag(self):
        with patch.object(os, "getenv", return_value=""), patch.object(Path, "is_file", return_value=True):
            with patch.object(Path, "read_bytes", return_value=json.dumps(TRIAL).encode()):
                self.assertEqual(REPLAY["select_tags"]([]), [TAG])
            for data in (b"null", b"[]", b"{}", b"{", b'{"tag":42}',
                         b'{"tag":"q8b-ffffffff","tag":"q8b-abcdef01"}'):
                with self.subTest(data=data), patch.object(Path, "read_bytes", return_value=data):
                    with self.assertRaises(ValueError):
                        REPLAY["select_tags"]([])

    def test_reject_conflicting_boot_evidence(self):
        for old, new in (("tail=", "tail=build-tag=q8b-ffffffff "),
                         ("tail=", "tail=other-"),
                         ("tail=", "tail=autoreset=9 "),
                         ("tail=", "tail=build-tag=" + TAG + " "),
                         ("autoreset=8\n", "autoreset=8 autoreset=8\n"),
                         ("tag=" + TAG + "\n", "tag=" + TAG + " tag=q8b-ffffffff\n"),
                         ("tag=" + TAG + "\n", "tag=" + TAG + "\ttag=q8b-ffffffff\n")):
            rows = samples()
            rows[1] = rows[1].replace(old, new, 1)
            with self.subTest(new=new), self.assertRaises(ValueError):
                timeline.summarize_window(TRIAL, window(rows))
        echo = b"[ 13.4]: Boot args: build-tag=" + TAG.encode() + b" autoreset=8\n"
        self.assertEqual(timeline.summarize_window(TRIAL, window(messages=echo + MESSAGES))["tag"], TAG)
        with self.assertRaises(ValueError):
            timeline.summarize_window(TRIAL, window(messages=echo.replace(TAG.encode(), b"q8b-ffffffff") + MESSAGES))

    def test_read_only_files_and_directory_binding(self):
        directory = timeline.CAPTURES / TAG
        files = {directory / "trial.json": json.dumps(TRIAL).encode(), directory / "logwin.bin": window()}

        def read(path, mode="r", *args, **kwargs):
            self.assertEqual(mode, "rb")
            return io.BytesIO(files[path])

        with patch.object(Path, "is_file", lambda path: path in files), patch.object(Path, "open", read):
            self.assertEqual(timeline.summarize(TAG), timeline.summarize_window(TRIAL, files[directory / "logwin.bin"]))
            with patch.object(Path, "is_symlink", lambda path: path == directory / "logwin.bin"):
                with self.assertRaisesRegex(ValueError, "软链接"):
                    timeline.summarize(TAG)
            for invalid in (b'{"tag":"q8b-ffffffff"}', b'{"tag":"a","tag":"q8b-abcdef01"}', b"{"):
                files[directory / "trial.json"] = invalid
                with self.assertRaisesRegex(ValueError, "trial.json"):
                    timeline.summarize(TAG)
            del files[directory / "logwin.bin"]
            with self.assertRaisesRegex(ValueError, "缺少"):
                timeline.summarize(TAG)

    def test_reject_incomplete_windows_and_overwritten_starts(self):
        with self.assertRaisesRegex(ValueError, "SHLOG001"):
            timeline.summarize_window(TRIAL, b"SHLOG001")
        for change in (dict(magic=b"SHLOG000"), dict(tag=b"q8b-ffffffff"), dict(header_bytes=0),
                       dict(msg_blocks=2), dict(slot_count=4), dict(slots_written=0), dict(boot_id=0),
                       dict(head=len(MESSAGES) + 1), dict(resyncs=1), dict(write_errors=1), dict(uptime_s=9)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                timeline.summarize_window(TRIAL, window(**change))

    def test_reject_mixed_slots_clocks_and_exports(self):
        for old, new in (("tag=" + TAG, "tag=q8b-fffffffe"), ("#slot 3", "#slot 4"),
                         ("build-tag=" + TAG, "build-tag=q8b-fffffffe"), ("1/8 tail=", "1/9 tail="),
                         ("[timebase]", "[missing]"), ("[timebase]", "[timebase]\n[timebase]"),
                         ("459000000", "315000000"), ("second=24000000", "second=12000000"),
                         ("login=11", "login=10"), ("setup=21", "setup=21 setup=21"),
                         ("1/12/1234abcd", "1/13/1234abcd"), ("1234abcd", "1234abce"), ("copy=12", "copy=11")):
            rows = samples()
            self.assertIn(old, rows[3])
            rows[3] = rows[3].replace(old, new, 1)
            with self.subTest(old=old, new=new), self.assertRaises(ValueError):
                timeline.summarize_window(TRIAL, window(rows))
        with self.assertRaisesRegex(ValueError, "GOP"):
            timeline.summarize_window(TRIAL, window(generation=13))

    def test_dpu_export_tracks_the_driver_generation_even_after_fallback(self):
        legacy = timeline.summarize_window(TRIAL, window())
        probe = dict(TRIAL, gpu_mode=4, dpu_mode=1)
        self.assertEqual(timeline.summarize_window(probe, window()), legacy)
        # Frame 12 was exported between slots 2 and 3. A CPU fallback still
        # publishes direct + copy for diagnostics, as seen in round 104.
        direct = [(9, 0), (10, 0), (11, 0), (13, 0), (14, 0)]
        fallback = [(9, 0), (10, 0), (10, 1), (10, 3), (10, 4)]
        for counts in (direct, fallback):
            with self.subTest(counts=counts):
                blob = window(samples(scanout=counts))
                for mode in (2, 3):
                    self.assertEqual(timeline.summarize_window(dict(probe, dpu_mode=mode), blob), legacy)
                for trial in (TRIAL, probe):
                    with self.assertRaisesRegex(ValueError, "GOP"):
                        timeline.summarize_window(trial, blob)

    def test_dpu_export_rejects_wrong_slot_bounds_and_hidden_counter_regressions(self):
        trial = dict(TRIAL, gpu_mode=4, dpu_mode=2)
        counts = [(9, 0), (10, 0), (10, 1), (10, 3), (10, 4)]
        for index, replacement in ((2, (10, 3)), (3, (10, 1)),  # frame 12 outside [before, after]
                                   (3, (9, 4)), (4, (12, 2)),  # sum advances while one counter drops
                                   (4, (0xffffffff, 4))):
            bad = counts.copy()
            bad[index] = replacement
            with self.subTest(index=index, counts=replacement), self.assertRaisesRegex(ValueError, "GOP"):
                timeline.summarize_window(trial, window(samples(scanout=bad)))
        for missing in ("copy", "direct"):
            rows = samples(scanout=counts)
            rows[1] = rows[1].replace(f"{missing}=", "missing=")
            with self.subTest(missing=missing), self.assertRaisesRegex(ValueError, missing):
                timeline.summarize_window(trial, window(rows))

    def test_clock_cannot_accumulate_subsecond_errors(self):
        for drift in (0.2, 0.9, -0.9):
            rows = samples()
            for index, row in enumerate(rows):
                absolute = 315000000 + index * 48000000
                shifted = absolute + index * round(drift * 24000000)
                rows[index] = row.replace(f"absolute={absolute}", f"absolute={shifted}")
            with self.subTest(drift=drift):
                if drift == 0.2:
                    self.assertEqual(timeline.summarize_window(TRIAL, window(rows))["last_sample_s"], 21.925)
                else:
                    with self.assertRaisesRegex(ValueError, "时钟"):
                        timeline.summarize_window(TRIAL, window(rows))

    def test_event_time_bounds_and_pair_order(self):
        for old, new in ((b"13.6", b"18.6"), (b"13.6", b"999.1"), (b"16.75", b"21.125001"),
                         (b"15.226583", b"999.2"), (b"15.3", b"999.2"), (b"15.3", b"14.9"),
                         (b"[ 13.6]: ", b"[ 13.5]: [ 13.6]: "),
                         (b"[ 15.3]: ", b"[ 15.2]: [ 15.3]: "),
                         (b"16.75", b"16.7500000"), (b"15.226583", b"15.2265831"),
                         (b"exec: pid", b"noexec: pid"), (b"exit: pid", b"preexit: pid")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                timeline.summarize_window(TRIAL, window(messages=MESSAGES.replace(old, new)))
        messages = MESSAGES.replace(b"16.75", b"21.125")
        self.assertEqual(timeline.summarize_window(TRIAL, window(messages=messages))["account_exit_s"], 21.125)

    def test_account_start_after_sandbox_path(self):
        prefix = b"Sandbox: mobileassetd(165) deny(1) file-read-metadata /private/var/root/Library"
        messages = MESSAGES.replace(b"exec: pid 42", prefix + b"exec: pid 42")
        self.assertEqual(timeline.summarize_window(TRIAL, window(messages=messages))["account_exit_code"], 18)
        with self.assertRaises(ValueError):
            timeline.summarize_window(TRIAL, window(messages=messages.replace(b"Libraryexec", b"Librarynoexec")))

    def test_account_start_after_tcp_flow(self):
        # Round 108: the TCP and sandbox records have no trailing newline.
        tcp = (b"so_gencnt: 514 t_state: ESTABLISHED process: trustd:195 SYN in/out: 1/6 "
               b"bytes in/out: 0/0 pkts in/out: 0/0 rtt: 0.0 ms rttvar: 250.0 ms "
               b"base_rtt: 0 ms error: 0 so_error: 0 svc/tc: 0 flow: 0x93811fbd")
        messages = MESSAGES.replace(b"[ 13.6]: ", tcp).replace(
            b"[ 16.75]: ", b"[ 16.75]: Sandbox apply: secd[425] <bytes>")
        row = timeline.summarize_window(TRIAL, window(messages=messages))
        self.assertEqual(row["account_exit_code"], 18)
        self.assertIsNone(row["account_exit_s"])
        for invalid in (tcp[:-1], tcp + b"no", tcp + b"a", tcp[4:]):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(ValueError, "事件名称"):
                timeline.summarize_window(TRIAL, window(messages=messages.replace(tcp, invalid)))

    def test_account_exit_can_follow_a_joined_kernel_record(self):
        for prefix in (b"[ 16.75]: ", b""):
            messages = MESSAGES.replace(b"[ 16.75]: ", prefix + b"service: 7 state: finished")
            result = timeline.summarize_window(TRIAL, window(messages=messages))
            self.assertEqual(result["account_exit_code"], 18)
            self.assertIsNone(result["account_exit_s"])

    def test_joined_sandbox_exit_requires_the_same_kernel_wait_status(self):
        prefix = b"Sandbox: secd(424) deny(1) file-write-create /Volumes/test/Library/Caches"
        messages = MESSAGES.replace(b"exit: pid 42", prefix + b"exit: pid 42")
        with self.assertRaisesRegex(ValueError, "事件名称"):
            timeline.summarize_window(TRIAL, window(messages=messages))
        rows = samples()
        for i in range(2, len(rows)):
            rows[i] = rows[i].replace("[q8b-ui]", "[q8b-ui] acctdone=1 acctstatus=4608")
        result = timeline.summarize_window(TRIAL, window(rows, messages))
        self.assertEqual(result["account_exit_code"], 18)
        self.assertIsNone(result["account_exit_s"])
        for bad in (messages.replace(b"Cachesexit", b"Cachespreexit"), messages.replace(b"0x1200", b"0x1100")):
            with self.assertRaises(ValueError):
                timeline.summarize_window(TRIAL, window(rows, bad))
        rows[-1] = rows[-1].replace("4608", "0")
        with self.assertRaisesRegex(ValueError, "冲突"):
            timeline.summarize_window(TRIAL, window(rows, messages))

    def test_filecache_join_needs_a_complete_record_and_matching_callback(self):
        start = b"filecache_entry_invalidate: invalidating 0x0123456789abcdef"
        messages = MESSAGES.replace(b"exec: pid 42", start + b"exec: pid 42")
        with self.assertRaisesRegex(ValueError, "事件名称"):
            timeline.summarize_window(TRIAL, window(messages=messages))
        rows = samples()
        rows[-1] = rows[-1].replace("[q8b-ui]", "[q8b-ui] acctdone=1 acctstatus=4608")
        self.assertEqual(timeline.summarize_window(TRIAL, window(rows, messages))["account_exit_code"], 18)
        for bad in (messages.replace(start, start[:-1]), messages.replace(start, start + b"a"),
                    messages.replace(b"0x1200", b"0x1100")):
            with self.assertRaises(ValueError):
                timeline.summarize_window(TRIAL, window(rows, bad))

    def test_two_joined_observer_events_need_independent_corroboration(self):
        start = b"service: started identity: example.app"
        messages = MESSAGES.replace(b"exec: pid 42", start + b"exec: pid 42")
        messages = messages.replace(b"exit: pid 42", b"other: state code: okexit: pid 42")
        with self.assertRaisesRegex(ValueError, "事件名称"):
            timeline.summarize_window(TRIAL, window(messages=messages))
        rows = samples()
        rows[-1] = rows[-1].replace("[q8b-ui]", "[q8b-ui] acctdone=1 acctstatus=4608")
        report = timeline.summarize_window(TRIAL, window(rows, messages))
        self.assertEqual(report["account_exit_code"], 18)
        self.assertIsNone(report["account_exit_s"])
        for bad in (messages.replace(b"pid 42", b"pid 43", 1), messages.replace(b"0x1200", b"0x1100"),
                    messages.replace(start, b"no")):
            with self.assertRaises(ValueError):
                timeline.summarize_window(TRIAL, window(rows, bad))

    def test_reject_ambiguous_or_truncated_events(self):
        for old, new in ((ACCOUNT, b""), (ACCOUNT, ACCOUNT * 2), (b"exit: pid 42", b"exit: pid 41"),
                         (b"0x1200", b"0x1209"), (b"0x1200\n", b"0"), (b"[ 16.75]: ", b"[ 15.1]: [ 16.75]: "),
                         (b"[ 15.226583]: ", b"[ 14.1]: [ 15.226583]: "), (GOP, b""), (SUMMARY, b""),
                         (SUMMARY, SUMMARY.rstrip()), (b"count=5", b"count=6"), (b"up=20", b"up=22")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                timeline.summarize_window(TRIAL, window(messages=MESSAGES.replace(old, new)))


class LocalCaptureTests(unittest.TestCase):
    def test_native_gop_probe_and_fallback_export_times(self):
        for tag, frame, published in (("m3b-52381e2e", 1412, 405.366507),
                                      ("m3b-922528ba", 786, 135.119124),
                                      ("m3b-675512cc", 728, 135.232802),
                                      ("m3b-14161f6e", 491, 150.675964),
                                      ("m3b-38082ed6", 3020, 271.318676)):
            with self.subTest(tag=tag):
                if not (timeline.CAPTURES / tag / "logwin.bin").is_file():
                    self.skipTest("需要本地采集")
                report = timeline.summarize(tag)
                self.assertEqual((report["gop_frame"], report["gop_export_s"]), (frame, published))

    def test_first_password_returns_failure_after_the_internal_diagnostic(self):
        tag = "m3b-2a96d49e"
        if not (timeline.CAPTURES / tag / "logwin.bin").is_file():
            self.skipTest("需要第 66 轮采集")
        report = timeline.summarize(tag)
        error, = report["apfs_events"]
        self.assertEqual((error["container"], error["stage"], error["pid"]), ("Data", "create", 73))
        self.assertIs(error["call_succeeded"], False)
        self.assertIs(error["nearby_sample"], True)
        self.assertEqual(round((error["returned_s"] - error["at_s"]) * 1_000_000), 47)
        self.assertEqual((report["account_exit_code"], report["od5103_s"], report["pam9_s"]), (0, 389, 400))
        self.assertIsNone(report["four_processes_s"])

    def test_service_registration_on_both_sides_of_the_first_password_error(self):
        tag = "m3b-697dc50e"
        if not (timeline.CAPTURES / tag / "logwin.bin").is_file():
            self.skipTest("需要第 63 轮采集")
        report = timeline.summarize(tag)
        failure, = report["apfs_events"]
        self.assertEqual((failure["container"], failure["stage"], failure["pid"]), ("Data", "create", 73))
        self.assertEqual((report["od5103_s"], report["pam9_s"]), (393, 398))
        self.assertEqual(len(report["storage_services"]), 10)
        self.assertEqual([row["events"] for row in report["storage_services"]], [0] * 7 + [1] * 3)
        for row in report["storage_services"]:
            self.assertEqual(row["sep"], 0)
            self.assertEqual(row["events"], int(row["at_s"] >= failure["at_s"]))
            self.assertTrue(all(row[key] == 1 for key in ("container", "volume", "bsd", "acm", "aks", "fde")))

    def test_first_password_and_early_reads_bind_to_their_own_data_containers(self):
        tags = ("m3b-b36ff708", "m3b-4b9a300f", "m3b-fea5fe64")
        if not all((timeline.CAPTURES / tag / "logwin.bin").is_file() for tag in tags):
            self.skipTest("需要第 60–62 轮采集")
        previous, account, sibling = map(timeline.summarize, tags)
        self.assertNotIn("apfs_containers", previous)
        self.assertTrue(all("container" not in e for e in previous["apfs_events"]))
        self.assertEqual([e["pid"] for e in previous["apfs_events"]], [73] + [336] * 4)
        self.assertEqual([e["pid"] for e in sibling["apfs_events"]], [73] + [336] * 4)
        self.assertEqual(sibling["apfs_get_err6_count"], 5)
        self.assertIsNone(sibling["apfs_get_err6_s"])
        self.assertEqual(sibling["apfs_events"][0]["at_s"], 22.527826)
        self.assertNotEqual(account["apfs_containers"]["data"], sibling["apfs_containers"]["data"])
        for report in (account, sibling):
            for event in report["apfs_events"]:
                self.assertEqual(event["registry"], report["apfs_containers"]["data"])
                self.assertEqual(event["container"], "Data")
                self.assertIsNone(event["bsd"])
        creation, = account["apfs_events"]
        self.assertEqual((creation["stage"], creation["errno"], creation["pid"]), ("create", 6, 73))
        self.assertEqual(account["apfs_get_err6_count"], 0)
        self.assertEqual(creation["at_s"], 394.532433)
        self.assertEqual(account["od_unlock_write_error_s"], account["od5103_s"])
        self.assertEqual((account["account_exit_code"], account["od5103_s"], account["pam9_s"]), (0, 394, 400))
        self.assertIsNone(account["session_authenticated_s"])

    def test_read_error_control_uses_the_same_loader_kernel_and_runtime(self):
        tags = ("m3b-7d744fd6", "m3b-749ebc70")
        manifests = [timeline.CAPTURES / tag / "trial.json" for tag in tags]
        if not all(path.exists() for path in manifests):
            self.skipTest("需要第 58、59 轮采集")
        left, right = map(timeline.read_manifest, manifests)
        for key in ("loader_sha256", "kernel_sha256", "addon_sha256", "trustcache", "vroot",
                    "base_sha256", "store_seed_sha256", "data_uuid", "memory_mib", "store_generation"):
            self.assertEqual(left[key], right[key], key)
        self.assertEqual(left["boot_args"].replace(tags[0], tags[1]), right["boot_args"])
        self.assertEqual(left["boot_id_after"], right["boot_id"])
        self.assertNotEqual(left["ram_seed_identity"], right["ram_seed_identity"])
        self.assertEqual(len({trial[key] for trial in (left, right)
                              for key in ("store_before", "store_after")}), 1)
        self.assertEqual([timeline.summarize(tag)["apfs_get_err6_count"] for tag in tags], [5, 0])

    def test_short_volume_trials_separate_disk_opens_from_all_devices(self):
        cases = (("m3b-9e783539", 5, 22.086246), ("m3b-0aa54b19", 0, None),
                 ("m3b-7d744fd6", 5, None))  # The timestamp belongs to a joined Sandbox diagnostic.
        for tag, count, first in cases:
            directory = timeline.CAPTURES / tag
            if not directory.exists():
                self.skipTest("需要第 56–58 轮采集")
            result = timeline.summarize(tag)
            self.assertEqual(result["apfs_get_err6_count"], count)
            self.assertEqual(result["apfs_get_err6_s"], first)
            self.assertEqual(result["apfs_create_err6_count"], 0)
            blob = (directory / "logwin.bin").read_bytes()
            slots = list(graphics._slots(blob, READER["header"](blob), tag))
            _, ui, _, last = slots[-1]
            self.assertEqual(ui["geterr"], "6" if count else "0")
            self.assertEqual(ui["createerr"], "0")
            if tag == "m3b-7d744fd6":
                self.assertIn("[q8b-volume] open calls=2711 enxio=49 ", last)
                self.assertIn("[q8b-volume] diskopen calls=12 enxio=0 ", last)

    def test_reference_captures(self):
        captures = {
            "m3b-efc4bda1": dict(
                duration_s=840, last_sample_s=853.757771, four_processes_s=187.260158, gop_frame=1467,
                gop_export_s=825.73859, apfs_create_err6_count=0, loginlog_up_s=798,
                account_exit_code=17),
            "m3b-8c5a14e3": dict(
                duration_s=1440, last_sample_s=1453.749775, chooser_s=47.163747, setup_s=169.241938,
                setup_stable_s=173.244446, gop_frame=7157, gop_export_s=1425.731858,
                apfs_create_err6_count=1, apfs_create_err6_s=486.322809, loginlog_up_s=1396,
                od5103_s=486, pam9_s=494, pam9_last_s=1208, account_exit_code=0),
            "m3b-ada15515": dict(
                duration_s=1440, last_sample_s=1453.784949, chooser_s=33.141186, setup_s=159.218821,
                setup_stable_s=163.220808, gop_frame=6289, gop_export_s=1425.759059,
                apfs_create_err6_count=1, apfs_create_err6_s=373.226583, loginlog_up_s=1399,
                od5103_s=373, pam9_s=379, pam9_last_s=1064, account_exit_code=0, account_exit_s=373.807779),
            "m3b-eb49e8af": dict(
                duration_s=480, last_sample_s=493.491459, gop_frame=464, gop_export_s=465.469387,
                apfs_create_err6_count=0, loginlog_up_s=433, pam9_s=108, pam9_last_s=108,
                account_exit_code=18),
            "m3b-c953ff68": dict(
                duration_s=1440, last_sample_s=1453.784451, chooser_s=49.224077, gop_frame=18861,
                gop_export_s=1425.768193, apfs_create_err6_count=0, loginlog_up_s=1393,
                account_exit_code=2, account_exit_s=1425.44061),
            "m3b-a4fe35ba": dict(
                duration_s=1200, last_sample_s=1213.690358, chooser_s=49.189228, setup_s=161.257836,
                setup_stable_s=165.259805, gop_frame=6929, gop_export_s=1185.673499,
                apfs_create_err6_count=1, apfs_create_err6_s=602.946213, loginlog_up_s=1156,
                od_unlock_write_error_s=602, od5103_s=602, pam9_s=608, pam9_last_s=608,
                account_exit_code=0),
            "m3b-2a5166aa": dict(
                duration_s=240, last_sample_s=253.463569, chooser_s=47.163162, apfs_create_err6_count=0),
            "m3b-a8e438df": dict(
                duration_s=1200, last_sample_s=1213.72109, chooser_s=49.222847, setup_s=157.288763,
                setup_stable_s=161.291972, gop_frame=6026, gop_export_s=1185.705625,
                apfs_create_err6_count=1, apfs_create_err6_s=404.54267, loginlog_up_s=1156,
                od_unlock_write_error_s=404, od5103_s=404, pam9_s=411, pam9_last_s=1036, account_exit_code=0),
            "m3b-7a0823ff": dict(
                duration_s=856, last_sample_s=869.853535, chooser_s=47.158431, setup_s=147.22507,
                setup_stable_s=151.227799, gop_frame=5376, gop_export_s=705.678392,
                apfs_create_err6_count=0, apfs_get_err6_count=17, apfs_get_err6_s=22.414038,
                loginlog_up_s=677, od_unlock_write_error_s=410, od5103_s=410, pam9_s=416,
                pam9_last_s=416, account_exit_code=0),
        }
        for tag, expected in captures.items():
            with self.subTest(tag=tag):
                directory = timeline.CAPTURES / tag
                if not directory.exists():
                    self.skipTest("需要本地采集")
                row = timeline.summarize(tag)
                self.assertEqual({k: v for k, v in row.items() if v is not None},
                                 {"tag": tag, "apfs_get_err6_count": 0, **expected})
                if tag in ("m3b-8c5a14e3", "m3b-a8e438df"):
                    self.assertIsNone(row["account_exit_s"])
                trial = json.loads((directory / "trial.json").read_bytes())
                blob = (directory / "logwin.bin").read_bytes()
                self.assertEqual(row, timeline.summarize_window(trial, blob))


if __name__ == "__main__":
    unittest.main()
