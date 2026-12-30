"""Exercise the opt-in blank RAM setup guide without any serial, HID or board I/O."""
from contextlib import redirect_stdout
import io
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import setup_assistant_guide as guide  # noqa: E402

TRIAL = {"ram_trial": "setup", "profile": "data-resume",
         "boot_args": "q8b-uart=1 q8b-hid=1 q8b-ram=1 data-persist=0"}
CHOOSER = b"[q8b-ui] ws=104 login=108 chooser=304 setup=0 frame=430"
SETUP = b"[q8b-ui] ws=104 login=108 chooser=0 setup=714 frame=954"
OVERLAP = SETUP.replace(b"chooser=0", b"chooser=304")


class GuideTests(unittest.TestCase):
    def setUp(self):
        self.enterContext(redirect_stdout(io.StringIO()))
        self.pages = []
        self.guide = guide.SetupGuide("setup", "form", TRIAL, self.pages.append)

    def match_page(self, page, live, number, now):
        self.guide.heartbeat(live, now)
        self.assertEqual(self.guide.request(now), "small")
        with patch.object(guide, "identify", return_value=page):
            self.guide.preview(number, b"", now + 2)

    def send_english_enter(self):
        self.match_page("english", CHOOSER, 430, 0)
        self.assertEqual(self.guide.request(2), "key enter")

    def test_explicit_blank_ram_only(self):
        for goal in ("display", "desktop", "signin"):
            with self.assertRaises(ValueError):
                guide.SetupGuide(goal, "form", TRIAL, self.fail)
        for suffix in (" lab=1", " data-persist=2", " q8b-hid=2", " q8b-ram=1"):
            with self.assertRaises(ValueError):
                guide.SetupGuide("full", "chooser", dict(TRIAL, boot_args=TRIAL["boot_args"] + suffix), self.fail)
        with self.assertRaises(ValueError):
            guide.SetupGuide("account", "form", dict(TRIAL, persistent_login=True), self.fail)

    def test_each_step_needs_a_distinct_frame_and_current_session(self):
        route = ["welcome", "english", "region", "region_focused", "united", "us", "migration", "new",
                 "dictation", "accessibility", "privacy", "account"]
        commands = []
        for i, page in enumerate(route):
            now = i * 8
            live = CHOOSER if i < 2 else SETUP
            self.match_page(page, live, (430 if i < 2 else 954) + i, now)
            while command := self.guide.request(now + 2):
                commands.append(command)
                self.guide.acknowledged(True)
        self.assertTrue(self.guide.complete)
        self.assertEqual(self.pages, ["page_" + page for page in route])
        self.assertEqual(commands, ["key enter", "key enter", "click 770 464", "key u", "key n",
                                    "key down", "key down", guide.CONTINUE, "click 744 711"] + [guide.CONTINUE] * 4)
        self.guide.heartbeat(SETUP, 200)
        self.assertIsNone(self.guide.request(200))

    def test_ambiguous_frames_and_changed_processes_cannot_send_input(self):
        for i, pixels in enumerate((b"", bytes(320 * 180 * 2), b"\xff" * (320 * 180 * 2))):
            now = i * 5
            self.guide.heartbeat(CHOOSER, now)
            self.assertEqual(self.guide.request(now), "small")
            self.guide.preview(430 + i, pixels, now + 2)
        self.assertFalse(self.pages)
        self.assertFalse(self.guide.actions)
        self.guide.heartbeat(CHOOSER.replace(b"304", b"338"), 15)
        self.assertIsNone(self.guide.request(100))
        self.assertIsNone(self.guide.stage)

    def test_migration_uses_selected_control_even_with_an_unrelated_focus_ring(self):
        for rows, expected in (([], None), ([106], "migration"), ([118], "new"),
                               ([110], None), ([114], None), ([106, 118], None)):
            with self.subTest(rows=rows):
                pixels = bytearray(b"\xff" * (320 * 180 * 2))
                for row in rows:
                    start = (320 * row + 123) * 2
                    pixels[start:start + 4] = b"\x1f\x03" * 2
                self.assertEqual(guide.migration_selection(pixels), expected)

    def test_delayed_action_is_discarded(self):
        self.match_page("welcome", CHOOSER, 430, 0)
        self.assertIsNone(self.guide.request(6))
        self.assertIsNone(self.guide.stage)
        self.assertFalse(self.guide.complete)

    def test_delayed_chooser_exit_does_not_exhaust_region_previews(self):
        self.send_english_enter()
        self.guide.acknowledged(True)
        for tick in range(5, 105, 5):
            self.guide.heartbeat(OVERLAP, tick)
            self.assertIsNone(self.guide.request(tick))
        self.guide.heartbeat(SETUP, 110)
        self.assertEqual(self.guide.request(110), "small")

    def test_chooser_return_cancels_remaining_region_keys(self):
        self.send_english_enter()
        self.guide.acknowledged(True)
        self.match_page("region_focused", SETUP, 954, 5)
        self.assertEqual(self.guide.request(7), "key u")
        self.guide.heartbeat(OVERLAP, 7.1)
        self.guide.acknowledged(True)
        self.guide.heartbeat(SETUP, 7.2)
        self.assertIsNone(self.guide.request(7.2))
        self.assertFalse(self.guide.actions)
        self.assertIsNone(self.guide.stage)

    def test_chooser_return_invalidates_in_flight_region_preview(self):
        self.send_english_enter()
        self.guide.acknowledged(True)
        self.guide.heartbeat(SETUP, 5)
        self.assertEqual(self.guide.request(5), "small")
        self.guide.heartbeat(OVERLAP, 6)
        with patch.object(guide, "identify", return_value="region") as identify:
            self.guide.preview(955, b"", 7)
            identify.assert_not_called()
        self.assertIsNone(self.guide.request(7))
        self.assertFalse(self.guide.complete)

    def test_chooser_needs_a_new_setup_live_after_final_ok(self):
        self.guide = guide.SetupGuide("setup", "chooser", TRIAL, self.pages.append)
        self.send_english_enter()
        self.guide.heartbeat(SETUP, 2.1)
        self.assertFalse(self.guide.complete)
        self.guide.acknowledged(True)
        self.assertIsNone(self.guide.request(5))
        self.assertFalse(self.guide.complete)
        self.guide.heartbeat(SETUP, 6)
        self.assertTrue(self.guide.complete)
        self.assertIsNone(self.guide.request(6))

    def test_chooser_waits_for_foreground_setup(self):
        self.guide = guide.SetupGuide("setup", "chooser", TRIAL, self.pages.append)
        self.send_english_enter()
        self.guide.acknowledged(True)
        self.guide.heartbeat(OVERLAP, 5)
        self.assertFalse(self.guide.complete)
        self.assertIsNone(self.guide.request(5))
        self.guide.heartbeat(SETUP, 10)
        self.assertTrue(self.guide.complete)

    def test_early_setup_live_cannot_override_failed_enter(self):
        self.guide = guide.SetupGuide("setup", "chooser", TRIAL, self.pages.append)
        self.send_english_enter()
        self.guide.heartbeat(SETUP, 2.1)
        self.guide.acknowledged(False)
        self.guide.heartbeat(SETUP, 5)
        self.assertFalse(self.guide.complete)
        self.assertIsNone(self.guide.stage)

    def test_frame_older_than_request_live_cannot_confirm_account(self):
        self.guide.stage = "privacy"
        self.match_page("privacy", SETUP, 960, 0)
        self.assertEqual(self.guide.request(2), guide.CONTINUE)
        self.guide.acknowledged(True)
        newer = SETUP.replace(b"954", b"1000")
        self.guide.heartbeat(newer, 5)
        self.assertEqual(self.guide.request(5), "small")
        with patch.object(guide, "identify", return_value="account") as identify:
            self.guide.preview(961, b"", 7)
            identify.assert_not_called()
        self.assertFalse(self.guide.complete)
        self.assertIsNone(self.guide.request(10))
        self.match_page("account", newer, 1000, 10)
        self.assertTrue(self.guide.complete)
        self.assertEqual(self.pages, ["page_privacy", "page_account"])

    def test_in_flight_live_does_not_move_the_request_frame_floor(self):
        self.guide.heartbeat(CHOOSER, 0)
        self.assertEqual(self.guide.request(0), "small")
        self.guide.heartbeat(CHOOSER.replace(b"430", b"450"), 1)
        with patch.object(guide, "identify", return_value="welcome"):
            self.guide.preview(435, b"", 2)
        self.assertEqual(self.guide.request(2), "key enter")
        self.guide.acknowledged(True)
        self.assertIsNone(self.guide.request(5))

    def test_same_frame_cannot_advance_two_pages(self):
        self.match_page("welcome", CHOOSER, 430, 0)
        self.assertEqual(self.guide.request(2), "key enter")
        self.guide.acknowledged(True)
        self.match_page("english", CHOOSER, 430, 5)
        self.assertIsNone(self.guide.request(7))
        self.assertEqual(self.pages, ["page_welcome"])

    def test_preview_expiry_requires_a_live_after_the_late_reply(self):
        self.guide.heartbeat(CHOOSER, 0)
        self.assertIsNone(self.guide.request(6.1))
        self.guide.heartbeat(CHOOSER, 7)
        self.assertEqual(self.guide.request(7), "small")
        self.guide.heartbeat(CHOOSER, 12)
        with patch.object(guide, "identify", return_value="english") as identify:
            self.guide.preview(431, b"", 13.1)
            identify.assert_not_called()
        self.assertIsNone(self.guide.request(13.1))
        self.guide.heartbeat(CHOOSER, 14)
        self.assertEqual(self.guide.request(14), "small")

    def test_slow_preview_does_not_extend_the_region_key_deadline(self):
        self.send_english_enter()
        self.guide.acknowledged(True)
        self.guide.heartbeat(SETUP, 5)
        self.assertEqual(self.guide.request(5), "small")
        with patch.object(guide, "identify", return_value="region_focused"):
            self.guide.preview(955, b"", 10.9)
        self.assertEqual(self.guide.request(10.9), "key u")
        self.guide.acknowledged(True)
        self.assertIsNone(self.guide.request(11.1))
        self.assertFalse(self.guide.actions)
        self.assertIsNone(self.guide.stage)

    def test_click_ack_alone_cannot_type_a_region(self):
        self.send_english_enter()
        self.guide.acknowledged(True)
        self.match_page("region", SETUP, 954, 5)
        self.assertEqual(self.guide.request(7), "click 770 464")
        self.guide.acknowledged(True)
        self.assertIsNone(self.guide.request(7.1))
        self.match_page("region", SETUP, 955, 10)
        self.assertIsNone(self.guide.request(12))
        self.match_page("region_focused", SETUP, 956, 15)
        self.assertEqual(self.guide.request(17), "key u")

    def test_typeahead_selection_can_regain_focus_only_once(self):
        self.guide.stage = "united"
        self.match_page("united_unfocused", SETUP, 955, 0)
        for action in ("click 793 664", "move 1420 350"):
            self.assertEqual(self.guide.request(2), action)
            self.guide.acknowledged(True)
        self.match_page("united_unfocused", SETUP, 956, 5)
        self.assertIsNone(self.guide.request(7))
        self.match_page("united", SETUP, 957, 10)
        self.assertEqual(self.guide.request(12), "key down")
        self.assertEqual(self.pages, ["page_united_unfocused", "page_united"])

    def test_unexpected_region_result_cannot_trigger_a_click(self):
        self.guide.stage = "us"
        self.match_page("united_unfocused", SETUP, 955, 0)
        self.assertIsNone(self.guide.request(2))
        self.assertFalse(self.pages)

    def test_preview_err_requires_live_and_keeps_the_retry_limit(self):
        for i in range(12):
            now = i * 5
            self.guide.heartbeat(CHOOSER, now)
            self.assertEqual(self.guide.request(now), "small")
            self.guide.heartbeat(CHOOSER, now + 1)
            self.guide.preview_failed()
            self.assertIsNone(self.guide.request(now + 5))
        self.guide.heartbeat(CHOOSER, 60)
        self.assertIsNone(self.guide.request(60))
        self.assertIsNone(self.guide.stage)
        self.assertFalse(self.guide.complete)

    def test_commissioning_factory_supports_chooser_and_form_only(self):
        with self.assertRaises(ValueError):
            guide.SetupGuide.commissioning("off", self.pages.append)
        g = guide.SetupGuide.commissioning("chooser", self.pages.append)
        g.heartbeat(CHOOSER, 0)
        self.assertEqual(g.request(0), "small")
        with patch.object(guide, "identify", return_value="english"):
            g.preview(430, b"", 2)
        self.assertEqual(g.request(2), "key enter")
        g.acknowledged(True)
        g.heartbeat(SETUP, 5)
        self.assertTrue(g.complete)
