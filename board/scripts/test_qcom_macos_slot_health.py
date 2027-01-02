#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the XNU health writer against the EFI slot manager on an in-memory disk."""
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
PACKAGE = ROOT / "board/package"


def writer_source():
    log = (PACKAGE / "BootLog.c").read_text()

    def section(start, stop):
        begin = log.index(start)
        return log[begin:log.index(stop, begin)]

    # Keep the actual exec/exit, device tree, publication and sync decisions.
    # Replace XNU thread startup and message composition with host fixtures.
    return "\n".join([
        section("// Only observe process transitions.", "// Mirror only the block"),
        section("void qcom_macos_ui_process(", "// Where the writer's round is:"),
        section("void boot_log_tick(", "  log_groups_read();"),
        section("  init_health();", "  boot_log_live = &h;"),
        "}",
        "static void write_round(void) {",
        "    int ok = 1;",
        "    unsigned now = 2 * boot_log_rounds;",
        "    ++h.slots_written;",
        section("    const unsigned window = ui_pid(", "    if (ok) report_receipt("),
        "}",
        "static void flush_now(void) {",
        "    struct boot_log_header *live = &h;",
        "    int ok = 1;",
        section("    memset(flush_hdr_block,", "    (void)ok;"),
        "}",
    ])


def main():
    with tempfile.TemporaryDirectory(prefix="qcom-macos-slot-health-") as directory:
        work = Path(directory).resolve()
        (work / "SlotWriter.inc").write_text(writer_source())
        binary = work / "slot-health"
        # The kernel's weak data imports have concrete addresses in the fixture.
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra",
                        "-Werror", "-Wno-address", "-I", PACKAGE / "BootPayload", "-I", work,
                        Path(__file__).with_suffix(".c"), ROOT / "firmware/loader/boot_slots.c",
                        "-o", binary], check=True, cwd=work, timeout=60,
                       env=dict(os.environ, TMPDIR=str(work), CLANG_MODULE_CACHE_PATH=str(work / "cache")))
        subprocess.run([binary], check=True, cwd=work, timeout=30)


if __name__ == "__main__":
    main()
