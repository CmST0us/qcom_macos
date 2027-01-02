#!/usr/bin/env python3
"""QcomMacos Recovery USB writer. Run from the repository or an extracted distribution."""
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE if (HERE / "recovery_usb.py").is_file() else HERE.parent / "lib"))
from recovery_usb import main  # noqa: E402


if __name__ == "__main__":
    raise SystemExit(main())
