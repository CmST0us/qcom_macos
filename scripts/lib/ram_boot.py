"""按厂商板级说明用 Qualcomm qdl ks 引导 Q8B。调用方负责确认 USB Fastboot 枚举。

本地 JSON 清单的 board、soc、boot 分别为 Q8B、SC8280XP、flashless。
bsp 标明厂商文档或启动包版本。images 每项含整数 id、role、path、sha256。
厂商分多次启动 qdl ks 时，按从 1 开始的连续整数填写 stage，缺省为 1。
所有 ID、映像和用途均须来自该 BSP。清单只选一种交付方式。

* firmware 为厂商前级。efi 的 path 固定写 RadxaQ8BRamFastboot.efi，指向调用方
  传入的 application，由前级随后请求。
* package 为厂商已封装的成品。该项须按打包回执同时填写成品 sha256 和
  输入 application_sha256。其他前级仍用 firmware。封装关系由厂商回执证明。

firmware 和 package 的路径相对清单目录。清单仅作映射，签名验证归原厂启动链。
"""
from contextlib import ExitStack
import fcntl
import hashlib
import json
import mmap
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import time

import qcom_macos_edl
from ufs_layout import LOADER, TOOL_PINS


_APPLICATION = "RadxaQ8BRamFastboot.efi"
_NEED_BSP = "需要 Q8B 厂商 flashless boot JSON 清单及配套映像，单独的 Firehose 无法引导 RAM Fastboot"


def _manifest(path):
    if not path or not path.is_file():
        raise ValueError(_NEED_BSP)
    try:
        spec = json.loads(path.read_bytes(), object_pairs_hook=qcom_macos_edl._unique)
    except (ValueError, RecursionError):
        raise ValueError(_NEED_BSP + "，请检查 JSON 格式和重复字段") from None
    if not isinstance(spec, dict) or set(spec) != {"board", "soc", "boot", "bsp", "images"}:
        raise ValueError(_NEED_BSP + "，字段为 board、soc、boot、bsp、images")
    if (spec["board"], spec["soc"], spec["boot"]) != ("Q8B", "SC8280XP", "flashless"):
        raise ValueError("需要 Q8B / SC8280XP 的 flashless boot 映射，不能使用 Firehose 清单")
    if not isinstance(spec["bsp"], str) or not spec["bsp"].strip():
        raise ValueError("bsp 须注明提供板级 Sahara 映射的厂商文档或启动包版本")
    if not isinstance(spec["images"], list) or not spec["images"]:
        raise ValueError("images 须列出厂商明确指定的 Sahara 映像")
    return spec["images"]


def _open_image(files, path, *, application=False):
    if not path.is_file():
        raise ValueError(f"缺少 RAM 启动映像 {path.name}")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    files.callback(os.close, fd)
    info = os.fstat(fd)
    if not stat.S_ISREG(info.st_mode) or not info.st_size:
        raise ValueError(f"需要非空普通文件 {path.name}")
    with mmap.mmap(fd, 0, access=mmap.ACCESS_READ) as data:
        if application:
            pe = int.from_bytes(data[60:64], "little")
            marker = "Q8B RAM Fastboot - connect USB-C".encode("utf-16le")
            if (data[:2] != b"MZ" or pe < 64 or data[pe:pe + 6] != b"PE\0\0\x64\xaa"
                    or data[pe + 24:pe + 26] != b"\x0b\x02" or data[pe + 92:pe + 94] != b"\x0a\x00"
                    or data.find(marker) < 0):
                raise ValueError(f"{_APPLICATION} 缺少 AArch64 EFI 应用头或 USB RAM Fastboot 标识")
        elif data[:2] == b"#!" or path.suffix.lower() in (".sh", ".py", ".bat", ".cmd", ".ps1", ".xml"):
            raise ValueError("Sahara 映射只接受启动映像，不能使用脚本或刷写 XML")
        digest = hashlib.sha256(data).hexdigest()
    return fd, info.st_ctime_ns, digest


def _application(files, application):
    if not application or application.name != _APPLICATION:
        raise ValueError(f"请指定本次构建的 {_APPLICATION}")
    return _open_image(files, application, application=True)


def check_application(application: Path):
    with ExitStack() as files:
        _application(files, application)


def _mappings(files, manifest, application):
    images = _manifest(manifest)
    app_fd, app_revision, app_sha = _application(files, application)
    root = manifest.resolve().parent
    stages = {}
    payload = None
    for image in images:
        if not isinstance(image, dict) or image.get("role") not in ("firmware", "efi", "package"):
            raise ValueError("Sahara 映像角色须为 firmware、efi 或 package，禁止使用 Firehose")
        role = image["role"]
        fields = {"id", "role", "path", "sha256"}
        stage = image.get("stage", 1)
        if type(stage) is not int or not 1 <= stage <= len(images):
            raise ValueError("Sahara stage 须为从 1 开始的连续整数")
        if "stage" in image:
            fields.add("stage")
        mappings = stages.setdefault(stage, {})
        if role == "package":
            fields.add("application_sha256")
        if set(image) != fields:
            raise ValueError(f"{role} 映像字段应为 {', '.join(sorted(fields))}")
        image_id = image["id"]
        # Qualcomm qdl 的 ks_add_mapping 按十进制索引 MAPPING_SZ 个槽位。
        if type(image_id) is not int or not 0 <= image_id < 128 or image_id in mappings:
            raise ValueError("Sahara id 必须是厂商指定的唯一整数，qdl ks 支持 0 至 127")
        name = image["path"]
        if not isinstance(name, str) or not name.strip() or "\0" in name:
            raise ValueError(f"Sahara 映像 {image_id} 缺少有效路径")
        if role == "efi":
            if name != _APPLICATION:
                raise ValueError(f"efi 必须引用本次 {_APPLICATION}")
            fd, revision, digest = app_fd, app_revision, app_sha
        else:
            relative = Path(name)
            path = root / relative
            if relative.is_absolute() or ".." in relative.parts or not path.resolve().is_relative_to(root):
                raise ValueError(f"Sahara 映像 {image_id} 须使用清单目录内的相对路径")
            if "firehose" in path.name.lower() or "devprg" in path.name.lower():
                raise ValueError(_NEED_BSP)
            fd, revision, digest = _open_image(files, path)
            if digest == TOOL_PINS[LOADER]:
                raise ValueError(_NEED_BSP)
            if digest == app_sha:
                raise ValueError(f"裸 {_APPLICATION} 只能由厂商前级按 efi 映射请求")
        if not isinstance(image["sha256"], str) or image["sha256"].lower() != digest:
            raise ValueError(f"Sahara 映像 {image_id} 的 SHA-256 不符")
        if role == "package":
            expected = image["application_sha256"]
            if not isinstance(expected, str) or expected.lower() != app_sha:
                raise ValueError(f"成品打包回执与本次 {_APPLICATION} 的 SHA-256 不符")
        if role != "firmware":
            if payload is not None:
                raise ValueError("清单只能指定一个 efi 或 package 载荷")
            payload = stage, image_id
        mappings[image_id] = fd, revision
    if payload is None:
        raise ValueError(_NEED_BSP + "，缺少 efi 或 package 载荷")
    if sorted(stages) != list(range(1, len(stages) + 1)) or payload[0] != len(stages):
        raise ValueError("Sahara stage 应连续，EFI 或成品须位于最后阶段")
    raw_efi = stages[payload[0]][payload[1]][0] == app_fd
    if raw_efi and len(images) == 1:
        raise ValueError("裸 EFI 需要先加载厂商 flashless boot 前级")
    return [stages[i] for i in sorted(stages)], payload[1], raw_efi


def _receipt(output, mappings, payload, raw_efi):
    # sahara_run 在已进入 Firehose 或未收到 HELLO 时也可能返回 0。
    requested = set()
    accepted = set()
    for line in output.splitlines():
        event = re.fullmatch(rb"(?:\d\d:\d\d:\d\d\.\d{3} )?SAHARA: RX: (.*)", line)
        if not event:
            continue
        message = event[1]
        read = re.fullmatch(rb"READ_DATA(?:64)? image: (\d+) offset: 0x[\da-f]+ "
                            rb"length: 0x[1-9a-f][\da-f]*", message)
        if read:
            image_id = int(read[1])
            if image_id not in mappings:
                raise RuntimeError("设备请求了厂商清单之外的 Sahara 映像")
            if raw_efi and image_id == payload and not accepted:
                raise RuntimeError("未确认厂商前级成功加载就收到了裸 EFI 请求")
            requested.add(image_id)
            continue
        end = re.fullmatch(rb"END_OF_IMAGE image: (\d+) status: 0x0 \(success\)", message)
        if end and int(end[1]) in requested:
            accepted.add(int(end[1]))
        if message == b"DONE status: 1 (complete)":
            if (payload is None and accepted) or payload in accepted:
                return
        # qdl may finish a single-programmer stage with DONE pending. Only
        # an explicitly configured next stage can complete that handoff.
        if message == b"DONE status: 0 (pending)" and payload is None and accepted == set(mappings):
            return
    raise RuntimeError("未确认 Sahara 请求并接收 RAM Fastboot 载荷，请检查厂商启动链及设备是否已进入 Firehose")


def _next_device(previous):
    """A second ks invocation requires a fresh EDL generation on the same port."""
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        try:
            visible = list(qcom_macos_edl._usb_devices())
        except FileNotFoundError:
            # Linux can remove a sysfs device between enumeration and the
            # read of its devnum when the first loader disconnects.
            visible = []
        if visible:
            if len(visible) != 1 or visible[0][:2] != (0x9008, previous[0]):
                raise RuntimeError("Sahara 交接时下载口或设备数量改变")
            if visible[0][2] != previous[1]:
                return qcom_macos_edl._device(previous[0])
        time.sleep(0.2)
    raise TimeoutError("等待下一阶段 Sahara USB 重新枚举超时")


def _kickstart(qdl, lock, device, mappings):
    listing = qcom_macos_edl._run([qdl, "list"], 8, pass_fds=(lock,))
    match = re.fullmatch(rb"05c6:9008\t([^\r\n\t]+)\r?\n?", listing)
    if not match:
        raise RuntimeError("qdl list 需要且仅能看到一台 05c6:9008")
    args = [qdl, "ks", "--backend", "usb", "--debug"]
    if match[1] != b"(none)":
        args.append("--serial=" + os.fsdecode(match[1]))
    descriptors = [lock]
    for image_id, (fd, revision) in mappings.items():
        if os.fstat(fd).st_ctime_ns != revision:
            raise ValueError(f"Sahara 映像 {image_id} 在核对摘要后已改变")
        descriptors.append(fd)
        args.extend(["-s", f"{image_id}:{Path(os.sep, 'dev', 'fd', str(fd))}"])
    if not os.path.samestat(os.fstat(lock), qcom_macos_edl._LOCK.lstat()) or qcom_macos_edl._device(device[0]) != device:
        raise RuntimeError("Q8B 的 EDL 锁或 USB 连接已改变")
    return qcom_macos_edl._run(args, 120, pass_fds=tuple(descriptors))


def launch(manifest: Path, application: Path, *, location=None, dry_run=True) -> None:
    """默认只核对本地物料。显式 dry_run=False 时独占唯一的 9008 并完成 Sahara 交接。"""
    if type(dry_run) is not bool:
        raise ValueError("dry_run 必须是布尔值")
    with ExitStack() as files:
        stages, payload, raw_efi = _mappings(files, manifest, application)
        if dry_run:
            mode = "efi" if raw_efi else "package"
            print(f"[plan] qdl ks USB, Sahara stages {[list(s) for s in stages]}, {mode} ID {payload}")
            return
        qdl = shutil.which(os.environ.get("QDL_BIN") or "qdl")
        if not qdl:
            raise ValueError("请安装支持 USB kickstart 的 Qualcomm qdl 2.9 或更高版本")
        if sys.platform == "darwin" and isinstance(location, str):
            location = int(location, 0)

        # 共享 qcom_macos_edl 的锁。交接后 9008 会离线，不能沿用 Firehose 的退出检查。
        lock = os.open(qcom_macos_edl._LOCK, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
        files.callback(os.close, lock)
        if not stat.S_ISREG(os.fstat(lock).st_mode):
            raise RuntimeError("Invalid Q8B host lock")
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise RuntimeError("Another Q8B transfer is active") from None
        device = qcom_macos_edl._device(location)
        for number, mappings in enumerate(stages, 1):
            if number > 1:
                device = _next_device(device)
            output = _kickstart(qdl, lock, device, mappings)
            final = number == len(stages)
            _receipt(output, mappings, payload if final else None, raw_efi and number == 1)
            print(f"[Sahara] {number}/{len(stages)}", flush=True)
