"""Reversible XOR transforms of the kernel in a QFB2 bundle."""

from collections import Counter

_TAIL_SIZE = 6 * 1024 * 1024
BLOCK_SIZE = 256 * 1024


def _xor(kernel: memoryview, base: memoryview) -> None:
    # Use Python's C-level integer operations, with bounded temporaries even
    # for a full kernel. Preserve leading and trailing zeros in every block.
    block_size = 1024 * 1024
    for start in range(0, len(kernel), block_size):
        end = min(start + block_size, len(kernel))
        kernel_block = int.from_bytes(kernel[start:end], "little")
        base_block = int.from_bytes(base[start:end], "little")
        kernel[start:end] = (kernel_block ^ base_block).to_bytes(end - start, "little")


def encode(data: bytes, base: bytes, kernel_size: int) -> bytes:
    """XOR from the start and align the last 6 MiB of both kernels by their ends."""
    if not 0 <= kernel_size <= len(data):
        raise ValueError("kernel_size must be within the unpacked bundle")
    if not kernel_size or not base:
        return data

    result = bytearray(data)
    kernel = memoryview(result)[:kernel_size]
    baseline = memoryview(base)
    tail = _TAIL_SIZE if min(kernel_size, len(base)) >= _TAIL_SIZE else 0
    prefix = min(len(base), kernel_size - tail)
    _xor(kernel[:prefix], baseline[:prefix])
    if tail:
        _xor(kernel[-tail:], baseline[-tail:])
    return bytes(result)


def baseline_offsets(kernel: bytes, base: bytes) -> list[int]:
    """Match local shifts of executable code and tables without parsing Mach-O."""
    if not kernel or len(base) < min(len(kernel), BLOCK_SIZE):
        raise ValueError("QFD3 requires a nonempty kernel and matching baseline blocks")
    offsets = []
    for start in range(0, len(kernel), BLOCK_SIZE):
        length = min(BLOCK_SIZE, len(kernel) - start)
        preferred = min(start, len(base) - length)
        remaining = len(kernel) - start
        if start and remaining <= min(len(base), _TAIL_SIZE):
            preferred = len(base) - remaining
        # The first block stays anchored to the Mach-O header. Zero-filled
        # pages are common, so only distinct samples can move an anchor.
        if start and kernel[start:start + length] != base[preferred:preferred + length]:
            votes = Counter()
            for pos in range(start, start + length - 23, 8192):
                sample = kernel[pos:pos + 24]
                relative = pos - start
                if sample == base[preferred + relative:preferred + relative + 24]:
                    votes[preferred] += 1
                elif len(set(sample)) >= 7:
                    match = base.find(sample, max(0, pos - BLOCK_SIZE), pos + BLOCK_SIZE)
                    anchor = match - relative
                    if 0 <= anchor <= len(base) - length:
                        votes[anchor] += 1
            if votes:
                best, count = votes.most_common(1)[0]
                if count >= 2:
                    preferred = best
        offsets.append(preferred)
    return offsets


def apply_offsets(data: bytes, base: bytes, kernel_size: int, offsets: list[int]) -> bytes:
    """QFD3 encodes and restores in exactly the same bounded block order."""
    if (not 0 < kernel_size <= len(data) or len(offsets) != (kernel_size + BLOCK_SIZE - 1) // BLOCK_SIZE
            or offsets[0] != 0):
        raise ValueError("QFD3 kernel length or offset map is invalid")
    result = bytearray(data)
    kernel = memoryview(result)[:kernel_size]
    baseline = memoryview(base)
    for index, offset in enumerate(offsets):
        start = index * BLOCK_SIZE
        block = kernel[start:start + BLOCK_SIZE]
        if not 0 <= offset <= len(base) - len(block):
            raise ValueError("QFD3 block extends beyond the installed baseline")
        _xor(block, baseline[offset:offset + len(block)])
    return bytes(result)
