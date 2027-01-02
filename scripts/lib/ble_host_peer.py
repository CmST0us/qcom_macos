"""为一轮 Q8B 试验运行宿主 BLE 外设，并在回收成功后发布回执。"""
from contextlib import closing, contextmanager
import os
from pathlib import Path
import select
import subprocess
import tempfile
import time

from boot_observation_timeline import _check_tag


_READY = b"QCOM_MACOS_BLE_PEER READY\n"
_TAIL = b"QCOM_MACOS_BLE_PEER READ\nQCOM_MACOS_BLE_PEER PASS\n"
_READY_TIMEOUT = 30
_EXIT_TIMEOUT = 5
_STOP_TIMEOUT = 2
# 外设从启动就开始计时，另计发布、冷启动（150 秒）、重启（120 秒）和回收。
_CYCLE_ALLOWANCE = 900


def _wait_ready(stream):
    # 只读首行所需的字节。半行也受同一截止时间约束，后续行留给 communicate。
    deadline = time.monotonic() + _READY_TIMEOUT
    pending = _READY
    while pending:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([stream], [], [], remaining)[0]:
            raise ValueError("宿主 BLE 外设等待 READY 超时")
        chunk = os.read(stream.fileno(), len(pending))
        if not chunk or not pending.startswith(chunk):
            raise ValueError("宿主 BLE 外设首行缺少完整 READY")
        pending = pending[len(chunk):]


def _stop(peer):
    with closing(peer.stdout):
        try:
            if peer.poll() is None:
                peer.terminate()
                peer.wait(timeout=_STOP_TIMEOUT)
        except subprocess.TimeoutExpired:
            pass
        finally:
            if peer.returncode is None:
                peer.kill()
                peer.wait()


def _check_directory(directory):
    if any(path.is_symlink() for path in (directory, directory.parent, directory.parent.parent)):
        raise ValueError("BLE 采集目录含有软链")
    if directory.exists() and not directory.is_dir():
        raise ValueError("BLE 采集目录无效")


def _publish(directory, tag, output):
    _check_directory(directory)
    directory.mkdir(parents=True, exist_ok=True)
    prefix = f"Q8B {tag} ".encode("ascii")
    with tempfile.NamedTemporaryFile(dir=directory) as stream:
        for line in (_READY + output + b"EXIT 0\n").splitlines(keepends=True):
            stream.write(prefix + line)
        stream.flush()
        os.fsync(stream.fileno())
        os.link(stream.name, directory / "ble-peer.log")


@contextmanager
def ble_peer(root: Path, directory: Path, tag: str, seconds: int):
    """等到外设广播就绪再上板，保留上板或回收过程中抛出的原始异常。"""
    _check_tag(tag)
    if directory != root / "out/hardware-captures" / tag:
        raise ValueError("BLE 采集目录与本轮标签不符")
    if type(seconds) is not int or not 1 <= seconds <= 3600 - _CYCLE_ALLOWANCE:
        raise ValueError("BLE 试验时长无效或超出宿主外设计时范围")
    try:
        _check_directory(directory)
        if os.path.lexists(directory / "ble-peer.log"):
            raise ValueError("本轮 ble-peer.log 已存在")
        command = [root / "build/radio/QcomMacosBLEPeer", "--timeout", str(seconds + _CYCLE_ALLOWANCE)]
        peer = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE)
    except OSError as error:
        raise ValueError(f"无法启动宿主 BLE 外设，{error}") from error

    try:
        try:
            _wait_ready(peer.stdout)
        except OSError as error:
            raise ValueError(f"读取宿主 BLE 外设 READY 失败，{error}") from error
        yield
        try:
            output, _ = peer.communicate(timeout=_EXIT_TIMEOUT)
            if peer.returncode != 0 or output != _TAIL:
                raise ValueError(f"宿主 BLE 外设 READ/PASS 或退出码异常，exit={peer.returncode}")
            _publish(directory, tag, output)
        except subprocess.TimeoutExpired as error:
            raise ValueError("宿主 BLE 外设退出超时") from error
        except OSError as error:
            raise ValueError(f"收取宿主 BLE 外设回执失败，{error}") from error
    except BaseException as original:
        try:
            _stop(peer)
        except BaseException as cleanup:
            raise original from cleanup
        raise
