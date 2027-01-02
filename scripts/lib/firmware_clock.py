"""Encode and decode Q8BStart's UTC and physical-counter sample."""
import re


BOOT_ARGS_CAP = 1024
RTC_ARG_LENGTH = len(" q8b-rtc=0x0000000000000000")


def _valid_sample(utc, counter):
    return 1735689600 <= utc < 4102444800 and 0 <= counter < 2**32


def clock_argument(row):
    if row == "Q8B RTC: unavailable":
        return ""
    match = re.fullmatch(r"Q8B RTC: utc=([0-9]{10}) counter=([0-9]{1,10}) zone=(0|2047)", row)
    if not match:
        raise ValueError("Q8B RTC 记录格式不符")
    utc, counter = int(match[1]), int(match[2])
    if not _valid_sample(utc, counter):
        raise ValueError("Q8B RTC 时间或计数器越界")
    return f" q8b-rtc=0x{utc:08x}{counter:08x}"


def parse_clock_argument(word):
    match = re.fullmatch(r"q8b-rtc=0x([0-9a-f]{8})([0-9a-f]{8})", word)
    if not match:
        return None
    utc, counter = int(match[1], 16), int(match[2], 16)
    return (utc, counter) if _valid_sample(utc, counter) else None
