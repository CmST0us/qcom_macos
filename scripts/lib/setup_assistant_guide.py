"""Opt-in navigation of the 26C5035r English setup screens on a blank RAM trial."""
from collections import deque
import hashlib
import re

from ram_trial_binding import configured_seed


# Compare only static title/list regions at the fixed 320x180 UART sampling
# grid. A threshold on the RGB565 red channel removes subpixel variations.
# The fingerprints were checked against separate boots of the same build.
def identify(pixels):
    if len(pixels) != 320 * 180 * 2:
        return None

    def signature(left, top, right, bottom):
        samples = bytearray()
        for row in range(top, bottom):
            start = 2 * (320 * row + left) + 1
            samples.extend(red < 160 for red in pixels[start:start + 2 * (right - left):2])
        return hashlib.sha256(samples).hexdigest()[:12]

    if (signature(150, 157, 171, 164) in ("62ad03275edd", "cf2eeda4bb1e", "8559ca024eb4")
            and all(pixels[2 * (320 * y + x) + 1] >= 248
                    for x in (30, 95, 226, 290) for y in (20, 110, 160))):
        return "welcome"
    if signature(121, 51, 195, 63) == "050e6e6cb0a5":
        return "account"
    if signature(121, 69, 199, 75) == "f209031194f7":
        bottom = signature(121, 108, 152, 112)
        focus = signature(119, 80, 124, 110)
        rows = signature(123, 85, 150, 106)
        # Confirm the visible country rows and the selection outside the
        # pointer. A just-opened window can lose focus after type-ahead.
        if rows == "deaa89ceb8be":
            if focus == "1061768af971" and signature(137, 109, 166, 112) == "449e0155c331":
                return "united"
            if bottom == "bd138c73d6a7":
                return "united_unfocused"
        if rows == "58b03cbaceb7" and bottom == "310be4f3d15b":
            return "us"
        if rows != "85748f55980f":
            return None
        # First-row highlight also appears during the page transition.
        # Require both the blue selection and the actual list focus ring.
        highlighted = signature(151, 75, 194, 81) == "e35264bb74aa"
        if bottom == "a9ee3cc37962" and highlighted and focus == "e6500f4ef6a9":
            return "region_focused"
        return "region" if bottom == "03334f80c786" and not highlighted else None
    body = signature(121, 69, 199, 91)
    if body == "d3dfdd8f3529":
        # The focus ring can remain on a different radio button. Read
        # only the centers of the four options, never the ring or label.
        return migration_selection(pixels)
    return {"1a0fea03bb28": "english", "bd00756166dc": "dictation",
            "bc3401b7f5f4": "accessibility", "85be530f7b80": "privacy"}.get(body)


def migration_selection(pixels):
    selected = []
    for y in (106, 110, 114, 118):
        start = 2 * (320 * y + 123)
        # Blue fill with low red. Both samples are inside the control.
        if all(pixels[i + 1] < 80 and pixels[i] & 31 >= 24 for i in (start, start + 2)):
            selected.append(y)
    if selected == [106]:
        return "migration"
    if selected == [118]:
        return "new"
    return None


PREVIEW_TTL = 6
CONTINUE = "click 1274 803"
# Each transition requires a new, CRC-checked frame of the expected page.
# No automatic action is defined for account, license, or login screens.
STEPS = {
    "welcome": ("english", ["key enter"]),
    "english": ("region", ["key enter"]),
    "region": ("region_focused", ["click 770 464"]),
    "region_focused": ("united", ["key u", "key n"]),
    "united_unfocused": ("united", ["click 793 664", "move 1420 350"]),
    "united": ("us", ["key down", "key down"]),
    "us": ("migration", [CONTINUE]),
    "migration": ("new", ["click 744 711"]),
    "new": ("dictation", [CONTINUE]),
    "dictation": ("accessibility", [CONTINUE]),
    "accessibility": ("privacy", [CONTINUE]),
    "privacy": ("account", [CONTINUE]),
}


class SetupGuide:
    @classmethod
    def commissioning(cls, mode, record):
        if mode not in ("chooser", "form"):
            raise ValueError("装机引导仅支持 chooser 或 form")
        self = cls.__new__(cls)
        self._init_state(mode, record)
        return self

    def __init__(self, goal, mode, trial, record):
        words = trial["boot_args"].split()
        keys = [word.partition("=")[0] for word in words]
        if (mode not in ("chooser", "form") or goal not in ("setup", "account", "full")
                or trial.get("ram_trial") != "setup" or trial.get("profile") not in ("data-resume", "m3b-resume")
                or not {"data-persist=0", "q8b-ram=1", "q8b-uart=1", "q8b-hid=1"} <= set(words)
                or len(set(keys)) != len(keys) or "lab" in keys or trial.get("persistent_login")
                or (configured_seed(trial) and not trial.get("ram_first_install"))):
            raise ValueError("自动引导仅支持空白 RAM 上的 setup、account 或 full")
        self._init_state(mode, record)

    def _init_state(self, mode, record):
        self.mode = mode
        self.record = record
        self.stage = "welcome"
        self.actions = deque()
        self.pids = {}
        self.setup_visible = False
        self.refocused = False
        self.live_at = None
        self.live_frame = 0
        self.pending_preview = None
        self.next_at = 0.0
        self.last_frame = 0
        self.probes = 0
        self.started = False
        self.complete = False

    def stop(self, reason):
        if self.stage:
            print(f"[Setup 引导] {reason}，已交还手动控制")
        self.actions.clear()
        self.pending_preview = None
        self.stage = None

    def heartbeat(self, row, now):
        if not self.stage:
            return
        self.started = True
        fields = {k: int(v) for k, v in re.findall(rb"\b([a-z]+)=(\d{1,10})\b", row)}
        if fields.get(b"finder") or fields.get(b"dock") or fields.get(b"acctdone"):
            self.stop("已离开初装阶段")
            return
        role = b"chooser" if self.stage in ("welcome", "english") else b"setup"
        frame = fields.get(b"frame", 0)
        if fields.get(role, 0) < 2 or not frame:
            if role in self.pids:
                self.stop("初装进程已退出")
            return
        for name in (b"ws", b"login", role):
            pid = fields.get(name, 0)
            if pid < 2 or self.pids.setdefault(name, pid) != pid:
                self.stop("会话进程变化")
                return
        # The chooser often remains in front for a minute after setup is
        # spawned. Do not spend preview retries or UART bandwidth on it.
        if role == b"setup":
            if fields.get(b"chooser"):
                if self.setup_visible:
                    self.stop("语言选择器重新出现")
                return
            self.setup_visible = True
            if self.mode == "chooser" and not self.actions:
                self.complete = True
                self.stop("设置助理已经启动")
                return
        self.live_at = now
        self.live_frame = max(self.live_frame, frame)

    def request(self, now):
        if not self.stage or self.pending_preview is not None:
            return None
        if self.actions:
            if now > self.next_at:
                self.stop("按键已过期")
                return None
            # Keep even the last action queued until its matching ACK.
            return self.actions[0]
        if self.live_at is None or now - self.live_at > PREVIEW_TTL or now < self.next_at:
            return None
        if self.probes >= 12:
            self.stop("页面未匹配")
            return None
        self.probes += 1
        self.next_at = now + 5
        # LIVE and FRAME share the copied counter. A later LIVE can overtake
        # the reply, so use the lower bound at the time of the request.
        self.pending_preview = self.live_frame, now + PREVIEW_TTL
        return "small"

    def acknowledged(self, ok):
        if not self.actions:
            return
        if not ok:
            self.stop("串口未确认引导操作")
            return
        self.actions.popleft()
        if not self.actions:
            self.live_at = None

    def preview_failed(self):
        self.pending_preview = None
        self.live_at = None

    def preview(self, number, pixels, now):
        if self.pending_preview is None:
            return
        minimum, deadline = self.pending_preview
        self.pending_preview = None
        self.live_at = None
        if now > deadline or number < minimum or number <= self.last_frame:
            return
        self.last_frame = number
        page = identify(pixels)
        if page == "account" and self.stage == "account":
            self.record("page_account")
            self.complete = True
            self.stop("已到建账页")
            return
        if self.stage == "united" and page in ("united_unfocused", "region") and not self.refocused:
            self.refocused = True
        elif page != self.stage and (self.stage, page) not in (("welcome", "english"), ("region", "region_focused")):
            return
        self.record("page_" + page)
        self.stage, commands = STEPS[page]
        self.actions.extend(commands)
        self.probes = 0
        self.next_at = min(now + 3, deadline)
