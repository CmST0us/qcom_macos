"""Recreate the loader's clock argument from its independent EFI sample."""
import re


def clock_argument(row):
    if row == "Q8B RTC: unavailable":
        return ""
    match = re.fullmatch(r"Q8B RTC: utc=([0-9]{10}) counter=([0-9]{1,10}) zone=(0|2047)", row)
    if not match:
        raise ValueError("Q8B RTC 记录格式不符")
    utc, counter = int(match[1]), int(match[2])
    if not 1735689600 <= utc < 4102444800 or counter >= 2**32:
        raise ValueError("Q8B RTC 时间或计数器越界")
    return f" q8b-rtc=0x{utc:08x}{counter:08x}"
