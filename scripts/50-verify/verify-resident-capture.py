#!/usr/bin/env python3
"""只读核验独占 UFS 的一次常驻启动或连续两轮采集。标准输出为 JSON，诊断写入标准错误。"""
import argparse
import json
from pathlib import Path
import re
import runpy
import stat
import struct
import sys
from types import SimpleNamespace
import zlib

if __name__ == "__main__":
    sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
sys.path.insert(0, str(ROOT / "third_party/UniXNU/drivers/DarwinBoot/Test"))
import display_log_decoder as graphics  # noqa: E402
import packed_ramdisk  # noqa: E402
from mk_esp_image import run_mtools  # noqa: E402
from apfs_partition import validate_superblock  # noqa: E402
from nvme_layout import NvmeLayout  # noqa: E402
from storage_geometry import ufs_layout_from_probe  # noqa: E402
from ufs_layout import BLOCK, EFI_BLOCKS, LAYOUT_VERSION, PartitionLayout  # noqa: E402

BOOT_HEALTH = runpy.run_path(str(Path(__file__).with_name("verify-qemu-boot-health.py")))
READER = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
LEGACY = SimpleNamespace(data_bytes=10 << 30, data_pages=(10 << 30) // BLOCK, store_first=28_362_415,
                         metadata_blocks=81, log_first=BOOT_HEALTH["LOG_LBA"], log_reserve_mib=1024)
OVERLAY = SimpleNamespace(data_bytes=109_801_422_848, data_pages=26_806_988, store_first=4_430_080,
                          metadata_blocks=820, log_first=31_237_888, log_reserve_mib=32)
OVERLAYS = {layout.data_bytes: layout for layout in (LEGACY, OVERLAY)}
ESP_BYTES = EFI_BLOCKS * BLOCK
SIZES = {"esp.img": (ESP_BYTES,), "logwin.bin": (graphics.LOG_BLOCKS * BLOCK,),
         "store.bin": (BLOCK, *(layout.metadata_blocks * BLOCK for layout in OVERLAYS.values())),
         "early.bin": (240 * BLOCK,)}
BYTE_COUNTS = bytes(bin(value).count("1") for value in range(256))
STATES = {3: "fresh", 2: "resume"}
HEALTH = struct.Struct("<4sIQIIII")  # QcomMacosBootHealth.h, byte 256 in SHLOG001 v5.


class Invalid(ValueError):
    """Only fixed diagnostics may reach stdout/stderr. Never echo private log or FAT data."""


def snapshot(directory):
    if not stat.S_ISDIR(directory.lstat().st_mode) or "@@" in str(directory):
        raise Invalid("需要普通采集目录")
    files = {}
    for name, sizes in SIZES.items():
        try:
            info = (directory / name).lstat()
        except FileNotFoundError:
            if name == "early.bin":
                continue
            raise Invalid(f"缺少 {name}") from None
        if not stat.S_ISREG(info.st_mode) or info.st_size not in sizes:
            raise Invalid(f"{name} 类型或长度不符")
        files[name] = (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns)
    return files


def read_esp(image):
    with image.open("rb") as stream:
        bpb = stream.read(512)
    if (bpb[82:90] != b"FAT32   " or bpb[510:] != b"\x55\xaa"
            or struct.unpack_from("<H", bpb, 11)[0] != 512
            or struct.unpack_from("<I", bpb, 32)[0] * 512 != ESP_BYTES):
        raise Invalid("esp.img FAT32 容量或扇区不符")
    prefix = BOOT_HEALTH["Q8B"]
    try:
        listing = run_mtools(["mdir", "-a", "-b", "-i", str(image), prefix])
        names = [line.rsplit("/", 1)[-1].upper() for line in listing.splitlines()]
        files = ("AUTO_BOOT.FLAG", "BOOT_FAIL.CNT", "BOOT_ARGS.TXT", "XNU_PREBOOT.LOG")
        if "SCRATCH-DATA.IMG" in names:
            files += ("scratch-data.img",)
        if (any(names.count(name.upper()) != 1 for name in files)
                or any(name.endswith(".FLAG") and name != "AUTO_BOOT.FLAG" for name in names)
                or "FBBOOT.LZ4" in names):
            raise Invalid("ESP 常驻文件缺失、重复或存在临时启动请求")
        return {name: run_mtools(["mcopy", "-i", str(image), prefix + name, "-"], binary=True)
                for name in files}
    except (OSError, RuntimeError) as exc:
        raise Invalid("mtools 读取 ESP 失败") from exc


def boot_attempt(files):
    if files["AUTO_BOOT.FLAG"] != b"1":
        raise Invalid("AUTO_BOOT.FLAG 无效")
    try:
        # Q8BStart logs the effective count after acknowledging the last boot, then
        # persists the pending count and the CRC with its own field zeroed.
        return BOOT_HEALTH["read_attempt"](files["BOOT_FAIL.CNT"], 1)
    except ValueError:
        raise Invalid("BOOT_FAIL.CNT 格式、计数、掩码或 CRC 无效") from None


def preboot(files, layout, *, nsid=None):
    attempt = boot_attempt(files)
    accepted, words = check_handoff(files, layout, attempt, nsid=nsid)
    return attempt, accepted, words


def check_handoff(files, layout, attempt, *, nsid=None):
    raw = files["BOOT_ARGS.TXT"]
    # Match load_boot_args(), including the order of trimming and ASCII conversion.
    if raw[990:].strip(b" \t\r\n\0"):
        raise Invalid("BOOT_ARGS.TXT 有截断参数")
    args = re.sub(rb"[^ -~]", b" ", raw[:990].rstrip(b" \t\r\n\0")).decode("ascii")
    words = args.split()
    keys = {word.partition("=")[0] for word in words}
    required = {"data-persist=2", "data-fua=1", f"log-reserve={layout.log_reserve_mib}",
                "log=1", "log-display=1", "q8b-usb=1", "native-ufs-root=1", "native-ufs-coherent=0"}
    forbidden = {"q8b-boot", "q8b-nsid", "build-tag", "q8s", "q8b-ram", "data-reset", "passcode-reset", "autoreset",
                 "q8b-uart", "q8b-login-trace", "armcpu-spi-ipi"}
    if (isinstance(layout, NvmeLayout) != (nsid is not None)
            or nsid is not None and (type(nsid) is not int or not 0 < nsid < 0xffffffff)):
        raise Invalid("Invalid NVMe namespace or Data layout")
    if isinstance(layout, PartitionLayout):
        required.add("q8b-apfs=1")
        forbidden.add("data-init-empty")
        ramdisk = "none"
    else:
        required.add("data-init-empty=1")
        forbidden.update(("q8b-apfs", "q8b-disk"))
        ramdisk = f"{len(files['scratch-data.img'])} bytes"
    if layout is not LEGACY:
        forbidden.update(("q8b-shot", "diag", "diag-export", "gpu-trace", "phase1-obs"))
    if (len(keys) != len(words) or keys & forbidden or not required.issubset(words)
            or any(key in keys and f"{key}=1" not in words and f"{key}=0" not in words
                   for key in ("q8b-commission", "log-sys", "exec-log"))):
        raise Invalid("常驻启动参数缺失、重复或冲突")
    report = files["XNU_PREBOOT.LOG"]
    if len(report) > 16 * 1024 or b"\0" in report or b"Loader->Boot FAILED" in report:
        raise Invalid("XNU_PREBOOT.LOG 无效或交权失败")
    lines = report.decode("ascii").splitlines()
    # The capture's disk (and independently verified namespace) selects the
    # expected handoff. Never infer the transport from the reported BootArgs.
    try:
        args = BOOT_HEALTH["handoff_args"](args, lines, nsid=nsid)
    except ValueError:
        raise Invalid("常驻磁盘选择或固件时钟记录无效") from None
    accepted = "BootHealth: accepted" in lines
    expected = {"BootMode": "STANDALONE_AUTO", "AUTO_BOOT.FLAG present": "YES",
                "BOOT_XNU.FLAG consumed": "NO", "ENTER_FASTBOOT.FLAG consumed": "NO",
                "BOOT_FAIL.CNT": "0", "BootHealth": "accepted" if accepted else None,
                "KernelPath": r"\EFI\Q8B\kernel.macho", "Ramdisk": ramdisk,
                "ArgsSource": "BOOT_ARGS.TXT", "BootArgs": f"{args} q8b-boot=0x{attempt:016x}"}
    for key, value in expected.items():
        found = [line for line in lines if line.startswith(key + ":")]
        if found != ([] if value is None else [f"{key}: {value}"]):
            raise Invalid(f"XNU_PREBOOT.LOG 的 {key} 与常驻交权不符")
    if lines[-1:] != ["Calling Loader->Boot()..."] or lines.count("Calling Loader->Boot()...") != 1:
        raise Invalid("XNU_PREBOOT.LOG 交权记录不完整")
    return accepted, words


def check_store(store, layout, extents):
    if len(store) != layout.metadata_blocks * BLOCK:
        raise Invalid("store.bin 长度与 DBRDISK1 所需的卷头及位图不符")
    magic, version, length, pages, identity, generation, crc = struct.unpack_from("<8sIIQ32sII", store)
    if ((magic, version, length, pages) != (b"SHNGDATA", 1, 64, layout.data_pages)
            or not generation or crc != zlib.crc32(store[:60]) or any(store[64:BLOCK])
            or identity.hex() != packed_ramdisk.seed_identity(layout.data_bytes, extents)):
        raise Invalid("SHNGDATA 头、种子身份、代次或 CRC 无效")
    raw = store[BLOCK:]
    bitmap = int.from_bytes(raw, "little")
    if bitmap.bit_length() > pages:
        raise Invalid("SHNGDATA 位图超出 Data 容量的尾位非零")
    if not bitmap:
        raise Invalid("SHNGDATA 无已提交页")
    # macOS Python 3.9 lacks int.bit_count(). Count bytes without expanding the bitmap to text.
    present = bitmap.bit_count() if hasattr(int, "bit_count") else sum(raw.translate(BYTE_COUNTS))
    return generation, bitmap, present


def check_log_layout(h, layout):
    if h["first_lba"] != layout.log_first:
        raise Invalid("SHLOG001 日志起点与分区布局不符")
    # Only the original overlay reserved export buffers below the log.
    blocks = graphics.EXPORT_BLOCKS if layout is LEGACY else 0
    if h["export_blocks"] != blocks or h["export_below"] != blocks:
        raise Invalid("SHLOG001 导出区与 Data 布局冲突")
    half = blocks // 2
    for prefix in ("export", "diag"):
        first, size = h[prefix + "_first"], h[prefix + "_bytes"]
        if first not in (0, half) or size > half * BLOCK or (first and not size):
            raise Invalid("SHLOG001 导出位置或长度无效")
    if (bool(h["export_generation"]) != bool(h["export_bytes"])
            or (h["export_bytes"] and h["diag_bytes"] and h["export_first"] == h["diag_first"])):
        raise Invalid("SHLOG001 导出代次无效或导出区重叠")


def check_receipt(window, attempt, layout):
    receipt = read_receipt(window, attempt)
    check_log_layout(receipt[0], layout)
    return receipt


def read_receipt(window, attempt):
    """先验证 QBH1 和消息环边界，再从本轮已提交消息读取 UFS 几何。"""
    magic, required, current, ready, state, observed, crc = HEALTH.unpack_from(window, 256)
    if magic != b"QBH1" or zlib.crc32(window[:284]) != crc:
        raise Invalid("QBH1 标识或 CRC 无效")
    if current != attempt:
        raise Invalid("QBH1 与 BOOT_FAIL.CNT 启动代号不一致")
    if required != BOOT_HEALTH["REQUIRED"] or observed != required:
        raise Invalid(f"QBH1 健康掩码异常 required={required} observed={observed}")
    h = READER["header"](window)
    if (h["magic"] != b"SHLOG001" or h["version"] != 5 or h["header_bytes"] != 168 or not h["boot_id"]
            or h["window_blocks"] != graphics.LOG_BLOCKS
            or (h["msg_first"], h["msg_blocks"], h["slot_first"], h["slot_blocks"], h["slot_count"])
            != (1, 1024, 1025, 16, 447)):
        raise Invalid("SHLOG001 v5 布局错误")
    if h["state"] != 2 or h["write_errors"] or h["gpt_open"] or h["gpt_last"]:
        raise Invalid(f"SHLOG001 state={h['state']} write_errors={h['write_errors']} "
                      f"gpt={h['gpt_open']}/{h['gpt_last']}")
    if state not in STATES or not 3 <= ready <= h["rounds"] == h["slots_written"]:
        raise Invalid(f"QBH1 data={state} ready={ready} rounds={h['rounds']} slots={h['slots_written']}")
    cap = h["msg_blocks"] * BLOCK
    if (h["msg_mode"] not in (0, 1) or not 0 < h["msg_bytes"] <= cap
            or (h["msg_mode"] == 1 and h["msg_bytes"] != min(h["msg_head"], cap))):
        raise Invalid("SHLOG001 消息环长度异常")
    return h, ready, state, required, observed


def check_attempt(data, attempt):
    for token in re.findall(rb"(?<![\w-])q8b-boot=(0x[0-9a-fA-F]{16})", data):
        if int(token, 16) != attempt:
            raise Invalid("内核日志出现其他启动代号")


def check_messages(data, attempt):
    check_attempt(data, attempt)
    if any(token in data for token in (b"[panic]", b"panic(cpu ", b"Boot task failed:",
                                        b"offline scratch Data mount failed", b"persistent store refused:",
                                        b"Q8B native APFS Data refused:", b"Q8B APFS shutdown synchronization failed")):
        raise Invalid("内核报告 panic、持久化或启动任务失败")


def native_ufs_layout(messages):
    """依据 NativeUfs::startRoot 记录的 LUN 0 原始块数核对 Data 和日志。"""
    if b"Q8B NVMe layout v3" in messages:
        raise Invalid("UFS 采集包含 NVMe 启动布局")
    # The kernel can replay the same line when it resynchronizes its message ring.
    rows = set(re.findall(rb"Q8B UFS layout v3[^\r\n]*", messages))
    if len(rows) > 1:
        raise Invalid("UFS 启动日志包含冲突的分区几何")
    report = None
    if rows:
        report = re.fullmatch(rb"Q8B UFS layout v3: (?:lun0=([1-9][0-9]{0,9}) )?"
                              rb"data=([1-9][0-9]{0,9}) log=([1-9][0-9]{0,9})", rows.pop())
        if not report:
            raise Invalid("UFS 启动日志的分区几何无效")
    if report and report[1]:
        try:
            layout = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=BLOCK, total_blocks=int(report[1]))
        except ValueError:
            raise Invalid("UFS LUN 0 块数与 GPT v3 布局不符") from None
        source = "boot-log"
    else:
        # Older captures lack the unrounded LUN size. The historical geometry
        # must still match SHLOG001, NXSB and every recorded Data sample.
        from legacy_ufs import FULL
        layout = FULL
        source = "legacy-ufs"
    if report and (int(report[2]), int(report[3])) != (layout.data_pages, layout.log_first):
        raise Invalid("UFS 启动日志的 Data 容量或日志起点与 LUN 0 不符")
    return layout, source


def check_early(raw, attempt, *, empty_log_header=False):
    lines = raw[:BLOCK].split(b"\0", 1)[0].splitlines()
    fields = dict(line.split(b"=", 1) for line in lines[1:])
    if (lines[:1] != [b"Q8BLOG01"] or len(fields) != len(lines) - 1 or fields.get(b"errs") != b"0"
            or not all(fields.get(key, b"").isdigit() for key in (b"total_bytes", b"sec_pos", b"cur_lba"))):
        raise Invalid("Q8BLOG01 早期日志头或写入状态异常")
    total = int(fields[b"total_bytes"])
    pos = int(fields[b"sec_pos"])
    if not 0 < total <= 239 * BLOCK or pos >= BLOCK or total != (int(fields[b"cur_lba"]) - 17) * BLOCK + pos:
        raise Invalid("Q8BLOG01 早期日志长度或位置异常")

    # A newline can flush the current sector before the next header update.
    # Only extend a failed boot with a cleared SHLOG001 header. At a sector
    # boundary the following block may belong entirely to a previous boot.
    end = BLOCK + total
    limit = end + (-end % BLOCK) if empty_log_header else end
    evidence = raw[BLOCK:limit].split(b"\0", 1)[0]
    panic = re.search(rb"(?m)^panic\(cpu [0-9]+\b[^)\r\n]*\):[ \t]*(kmem_range_init:)?", evidence)
    if panic or fields.get(b"stage") == b"panic dump":
        check_attempt(evidence, attempt)
        if panic and panic[1]:
            raise Invalid("Q8BLOG01 早期内核 panic (kmem_range_init)")
        raise Invalid("Q8BLOG01 早期内核 panic")
    check_messages(raw[BLOCK:end], attempt)


def data_sample(slot, state, present, layout):
    rows = re.findall(r"^\[data\]\n(D .*)$", slot, re.M)
    if len(rows) != 1 or slot.count("[data]") != 1 or slot.count("\nD st=") != 1:
        raise Invalid("Data 日志缺失或重复")
    fields = rows[0].split()[1:]
    data = dict(field.split("=", 1) for field in fields)
    if (len(fields) != len(data) or data["er"] != "0"
            or any(not re.fullmatch(r"[0-9]{1,20}", data[key]) for key in ("pres", "wr", "cm"))
            or int(data["pres"]) > (0 if present is None else present)):
        raise Invalid("Data 计数重复、越界或出现写入错误")
    lba, pages = f"{layout.store_first:x}", str(layout.data_pages)
    if data["st"] == "0":
        if data["lba"] not in ("0", lba) or data["pages"] not in ("0", pages):
            raise Invalid("Data 挂接中的位置或页数与分区布局不符")
        return None  # The store may still be attaching during the first samples.
    expected_header = "1" if state == 3 else "0"
    if (data["st"] != str(state) or data["hdr"] != expected_header or data["gpt"] != "0/0"
            or data["lba"] != lba or data["pages"] != pages):
        raise Invalid("Data 快照与 QBH1 或分区布局不符")
    return {"wr": int(data["wr"]), "cm": int(data["cm"])}


def check_slots(window, h, state, present, layout, detailed):
    # Without log-sys the resident filter also drops q8b-ui and q8b-gop.
    # The display bit in QBH1 still requires three synced samples with a confirmed frame.
    tag = h["tag"].split(b"\0", 1)[0].decode("ascii")
    last_time = -1
    last_data = None
    data_required = detailed
    display = False
    desktop = None
    for second, ui, gop, slot in graphics._slots(window, h, tag):
        if not last_time <= second <= h["uptime_s"] or "[panic]" in slot:
            raise Invalid("SHLOG001 槽时间异常或存在 panic")
        last_time = second
        if gop and gop.get("fail") != "0":
            raise Invalid("GOP 报告显示传输失败")
        if (gop.get("stage") == "10" and ui.get("ws") == gop.get("ws") and int(ui.get("ws", 0)) > 1
                and (graphics.display_generation(gop) or graphics.display_generation(gop, direct=True))):
            display = True
            graphics._session_pids(ui)
            desktop = desktop or (all(ui[key] != "0" for key in ("login", "finder", "dock"))
                                  and ui["setup"] == ui["chooser"] == "0")
        sample = None
        if "[data]" in slot or "\nD st=" in slot:
            data_required = True
            sample = data_sample(slot, state, present, layout)
        if last_data is not None and sample is None:
            raise Invalid("已提交槽的持久化记录中断")
        last_data = sample
    if last_time != h["uptime_s"] or (detailed and not display) or (data_required and last_data is None):
        raise Invalid("缺少已提交的末槽或已启用的显示、Data 明细")
    if last_data is not None and min(last_data.values()) <= 0:
        raise Invalid("缺少本轮 Data 写入或提交")
    return {"display": "QBH1+GOP" if display else "QBH1", "desktop_observed": desktop,
            "login_verified": False, "data_counters": last_data}


def capture(directory):
    before = snapshot(directory)
    files = read_esp(directory / "esp.img")
    native = "scratch-data.img" not in files
    if not native:
        try:
            size, extents = packed_ramdisk.regions(files["scratch-data.img"])
        except ValueError:
            raise Invalid("DBRDISK1 头、区段或页对齐无效") from None
        layout = OVERLAYS.get(size)
        if layout is None:
            raise Invalid("DBRDISK1 逻辑容量与已知 UFS 布局不符")
    attempt = boot_attempt(files)
    window = (directory / "logwin.bin").read_bytes()
    if "early.bin" in before:
        check_early((directory / "early.bin").read_bytes(), attempt, empty_log_header=not any(window[:BLOCK]))
    store = (directory / "store.bin").read_bytes()
    if len(store) != before["store.bin"][2]:
        raise Invalid("store.bin 读取长度与采集记录不符")
    h, ready, state, required, observed = read_receipt(window, attempt)
    messages = READER["messages"](window, h)
    check_messages(messages, attempt)
    if native:
        layout, geometry_source = native_ufs_layout(messages)
    check_log_layout(h, layout)
    accepted, words = check_handoff(files, layout, attempt)
    if native:
        try:
            validate_superblock(store, layout.data_pages)
        except ValueError:
            raise Invalid("Data 分区 APFS NXSB 格式、校验和或容量错误") from None
        # nx_uuid is stable across transactions. The checksum and xid are not.
        identity = store[72:88]
        if state != 2:
            raise Invalid("APFS 挂载状态错误")
        version, generation, bitmap, present = LAYOUT_VERSION, None, None, None
    else:
        generation, bitmap, present = check_store(store, layout, extents)
        identity = store[:64]
        version = 1 if layout is LEGACY else 2
        if state == 3 and (generation != 1 or accepted):
            raise Invalid("Fresh 代次或上轮回执异常")
    details = check_slots(window, h, state, present, layout, detailed="log-sys=1" in words)
    if snapshot(directory) != before:
        raise Invalid("核验期间采集文件发生变化")
    summary = dict(mode=STATES[state], data_state=state, attempt=f"0x{attempt:016x}",
                   boot_id=f"0x{h['boot_id']:016x}", previous_accepted=accepted, count_before=0, count_after=1,
                   required=required, observed=observed, ready_round=ready, rounds=h["rounds"],
                   layout_version=version, block_bytes=BLOCK,
                   log_lba=h["first_lba"], log_state=h["state"], log_blocks=h["window_blocks"],
                   log_reserve_mib=layout.log_reserve_mib, store_lba=layout.store_first,
                   metadata_blocks=layout.metadata_blocks, page_first_lba=layout.store_first + layout.metadata_blocks,
                   pages=layout.data_pages, data_bytes=layout.data_bytes, data_gib=layout.data_bytes / (1 << 30),
                   data_gb=layout.data_bytes / 1_000_000_000,
                   gpt=[h["gpt_open"], h["gpt_last"]], write_errors=h["write_errors"], uptime_s=h["uptime_s"],
                   generation=generation, present=present, early="early.bin" in before,
                   commission="q8b-commission=1" in words, log_sys="log-sys=1" in words,
                   exec_log="exec-log=1" in words, **details)
    if native:
        summary.update(data_mode="native-apfs", xid=struct.unpack_from("<Q", store, 16)[0],
                       geometry_source=geometry_source, sector_size=BLOCK, sector_count=layout.total)
    return summary, identity, bitmap


def verify(directory, previous=None, expect=None):
    current, header, bits = capture(directory)
    if expect and current["mode"] != expect:
        raise Invalid("Data 状态与 --expect 不符")
    current["paired"] = False
    if previous is not None:
        prior, prior_header, prior_bits = capture(previous)
        next_id = (int(prior["attempt"], 16) + 1) & 0xffffffffffffffff or 1
        if (current["mode"] != "resume" or not current["previous_accepted"]
                or current["boot_id"] == prior["boot_id"] or int(current["attempt"], 16) != next_id):
            raise Invalid("两轮启动未连续、代号复用或前一轮回执未被接受")
        if current["layout_version"] != prior["layout_version"]:
            raise Invalid("两轮采集的 UFS 布局版本不一致")
        if header != prior_header:
            raise Invalid("续启改变了 Data 身份或代次")
        if bits is None:
            if current["sector_count"] != prior["sector_count"]:
                raise Invalid("两轮采集的 UFS LUN 0 块数不一致")
            if current["xid"] < prior["xid"]:
                raise Invalid("APFS 容器事务号回退")
        else:
            if (prior_bits & bits) != prior_bits:
                raise Invalid("续启丢失已提交页")
            current.update(previous_present=prior["present"], added_pages=current["present"] - prior["present"])
        current.update(paired=True, previous_mode=prior["mode"], previous_attempt=prior["attempt"])
    return current


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--capture", type=Path, required=True, metavar="DIR")
    parser.add_argument("--previous", type=Path, metavar="DIR")
    parser.add_argument("--expect", choices=("fresh", "resume"))
    args = parser.parse_args(argv)
    try:
        result = verify(args.capture, args.previous, args.expect)
    except (OSError, ValueError, KeyError, struct.error, OverflowError) as error:
        reason = str(error) if isinstance(error, Invalid) else "采集文件读取失败或字段格式错误"
        print(f"[Resident] FAIL  {reason}", file=sys.stderr)
        print(json.dumps({"status": "FAIL", "error": reason}, ensure_ascii=False))
        return 1
    print(f"[Resident] PASS  {result['mode']}  QBH1={result['attempt']}  "
          f"ready={result['ready_round']}/{result['rounds']}  display={result['display']}  "
          f"pages={result['pages']}  accepted={int(result['previous_accepted'])}  "
          f"paired={int(result['paired'])}  登录待独立核验", file=sys.stderr)
    print(json.dumps({"status": "PASS", **result}, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
