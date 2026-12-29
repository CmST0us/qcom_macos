#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

require_cmd git
require_cmd python3

python3 - "$THIRD_PARTY_DIR/pins.json" "$REPO_ROOT" <<'PY'
import json, subprocess, sys
from pathlib import Path

pins = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
root = Path(sys.argv[2])

for repo in pins["repositories"]:
    target = root / repo["path"]
    want = repo["commit"]
    if not (target / ".git").exists():
        print(f"[fetch] cloning {repo['name']} -> {repo['path']} @ {want[:12]}")
        target.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "clone", repo["url"], str(target)], check=True)
        subprocess.run(["git", "-C", str(target), "checkout", "--detach", want], check=True)
        if repo.get("submodules"):
            subprocess.run(["git", "-C", str(target), "submodule", "update", "--init", "--recursive"], check=True)
    else:
        head = subprocess.check_output(["git", "-C", str(target), "rev-parse", "HEAD"], text=True).strip()
        if head != want:
            raise SystemExit(f"[fetch] commit mismatch for {repo['name']}: got {head}, expected {want}")
        print(f"[fetch] OK {repo['name']} @ {head[:12]}")
PY

# The four Linux sources used by Iris have their own pinned digest list.
python3 -B "$THIRD_PARTY_DIR/QcomIris/tools/fetch-sources.py"
