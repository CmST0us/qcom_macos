"""Read-only Q8B RAM snapshot preflight and recovery checks."""
import json
import re
import shlex

import ram_trial_binding


# Absolute 4 KiB LUN 0 LBAs, end exclusive. Holes are not part of the stream.
EXTENTS = ((27957504, 28123392), (28133632, 28362240), (30999040, 31031552))

# Only fixed layout constants and the requested check cross the command line.
# Validate the tag before printing it. Never return a block, even on failure.
_READER = r"""
import hashlib, json, re, struct, sys

block = 4096
header = struct.Struct("<8sIIQQ32s32s16s")
empty = sys.argv[1] == "empty"
extents = json.loads(sys.argv[2])
capacity = (sum(end - first for first, end in extents) - 1) * block
payload = hashlib.sha256()
whole = hashlib.sha256()
remaining = 0

def read_exact(size):
    data = device.read(size)
    if len(data) != size:
        sys.exit("Short Q8B snapshot read")
    if not empty:
        whole.update(data)
    return data

with open("/dev/sda3", "rb", buffering=0) as device:
    for index, (first, end) in enumerate(extents):
        device.seek((first - 23658752) * block)
        size = (end - first) * block
        if index == 0 and not empty:
            data = read_exact(block)
            size -= block
            magic, version, records, logical, length, seed, expected, tag = header.unpack_from(data)
            # Each record contributes an 8-byte prefix and 1..65536 bytes.
            if (magic != b"Q8BSNAP1" or version != 1 or logical != (10 << 30)
                    or not 1 <= records <= 163840
                    or not 9 * records <= length <= min(capacity, (8 + 65536) * records)
                    or not re.fullmatch(rb"(?:q8b|m3b)-[0-9a-f]{8}\0{4}", tag)
                    or any(data[header.size:])):
                sys.exit("Invalid Q8B snapshot header")
            remaining = length
        while size:
            data = read_exact(min(size, 4 << 20))
            size -= len(data)
            used = min(len(data), remaining)
            if used:
                payload.update(data[:used])
                remaining -= used
            if data.count(0, used) != len(data) - used:
                sys.exit("Nonzero Q8B snapshot area" if empty else "Nonzero Q8B snapshot tail")

if empty:
    print("empty")
elif remaining or payload.digest() != expected:
    sys.exit("Invalid Q8B snapshot payload digest")
else:
    print(tag[:12].decode("ascii"), seed.hex(), payload.hexdigest(), records, length, whole.hexdigest())
"""


def _scan(shell, check):
    command = shlex.join(["python3", "-c", _READER, check, json.dumps(EXTENTS)])
    return shell(command, 240)


def _check_seed(trial, result):
    if result["seed"] != (ram_trial_binding.configured_seed(trial) or trial["seed_identity"]):
        raise ValueError("Q8B snapshot belongs to a different RAM seed")


def _committed(shell, trial):
    reply = _scan(shell, "committed")
    match = re.fullmatch(r"((?:q8b|m3b)-[0-9a-f]{8}) ([0-9a-f]{64}) ([0-9a-f]{64}) "
                         r"([1-9][0-9]{0,5}) ([1-9][0-9]{0,9}) ([0-9a-f]{64})", reply)
    if not match:
        raise ValueError("Invalid Q8B snapshot response")
    tag, seed, checksum, records, length, whole = match.groups()
    result = dict(source_tag=tag, seed=seed, payload_sha256=checksum,
                  records=int(records), payload_bytes=int(length))
    _check_seed(trial, result)
    return result, whole


def snapshot_before(shell, trial, captures):
    """Require a blank target or an exact match to a completed save capture."""
    if trial["snapshot"] == "save":
        state = _scan(shell, "empty")
        if state != "empty":
            raise ValueError("Missing confirmation of empty Q8B snapshot area")
        return state

    result, whole = _committed(shell, trial)
    tag = result["source_tag"]
    path = captures / tag / "trial.json"
    if tag == trial["tag"] or path.parent.is_symlink() or path.is_symlink() or not path.is_file():
        raise ValueError("Missing independent Q8B snapshot save capture")
    source = json.loads(path.read_text())
    if (not isinstance(source, dict) or source.get("tag") != tag or ram_trial_binding.snapshot_mode(source) != "save"
            or source.get("seed_identity") != trial["seed_identity"]
            or not source.get("boot_id") or not source.get("boot_id_after")
            or source["boot_id"] == source["boot_id_after"]):
        raise ValueError("Incomplete Q8B snapshot save capture")
    saved = source.get("snapshot_result")
    store = source.get("store_after")
    if (saved != result or type(saved["records"]) is not int or type(saved["payload_bytes"]) is not int
            or not isinstance(store, str) or not re.fullmatch("[0-9a-f]{64}", store)
            or store != source.get("store_before")):
        raise ValueError("Q8B snapshot does not match the recovered save trial")
    _check_seed(source, result)
    return {"sha256": whole, "store": store}


def snapshot_after(shell, trial):
    result, whole = _committed(shell, trial)
    if trial["snapshot"] == "save":
        if trial.get("snapshot_before") != "empty" or result["source_tag"] != trial["tag"]:
            raise ValueError("Q8B snapshot was not saved by the armed trial")
    elif trial.get("snapshot_before") != {"sha256": whole, "store": trial["store_after"]}:
        raise ValueError("Q8B snapshot or persistent Data changed during restore")
    return result
