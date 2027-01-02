"""Entry point of the portable QcomMacos installation zip."""
import importlib
from pathlib import Path
import shutil
import sys
import tempfile
import zipfile


def main():
    with tempfile.TemporaryDirectory(prefix="qcom-macos-kit-") as temp:
        root = Path(temp)
        seen = set()
        with zipfile.ZipFile(sys.argv[0]) as kit:
            if sum(entry.file_size for entry in kit.infolist()) > 768 << 20:
                raise ValueError("Unexpected installer size")
            for entry in kit.infolist():
                path = Path(entry.filename)
                if path.is_absolute() or ".." in path.parts or path in seen:
                    raise ValueError("Invalid installer path")
                seen.add(path)
                target = root / path
                if entry.is_dir():
                    target.mkdir(parents=True, exist_ok=True)
                else:
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with kit.open(entry) as source, target.open("xb") as dest:
                        shutil.copyfileobj(source, dest, 1 << 20)
        # Keep argv[0] pointing at the zip to discover its optional system media.
        sys.dont_write_bytecode = True
        sys.path[:0] = [str(root / "scripts/40-deploy"), str(root / "package")]
        return importlib.import_module("os-install").main()


if __name__ == "__main__":
    raise SystemExit(main())
