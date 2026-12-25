#!/usr/bin/env python3
"""Power-cycle Radxa Dragon Q8B via configured IonBridge 8509 MCP endpoint (default Port C2 / port 3)."""
import argparse
import json
import os
import re
import sys
import time
import urllib.request

DEFAULT_SKILL_PATH = os.path.expanduser("~/.codex/skills/ionbridge-mcp-8509/SKILL.md")


def load_endpoint(skill_path: str) -> str:
    env_url = os.environ.get("IONBRIDGE_MCP_URL", "").strip()
    if env_url:
        return env_url
    with open(skill_path, "r", encoding="utf-8") as fh:
        text = fh.read()
    m = re.search(r"MCP endpoint:\s*(\S+)", text)
    if not m:
        raise RuntimeError(f"MCP endpoint not found in {skill_path}")
    return m.group(1)


def rpc(url: str, payload: dict, sid: str | None = None):
    headers = {
        "Content-Type": "application/json",
        "Accept": "application/json, text/event-stream",
    }
    if sid:
        headers["Mcp-Session-Id"] = sid
    req = urllib.request.Request(
        url,
        data=json.dumps(payload).encode("utf-8"),
        headers=headers,
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=15) as r:
        raw = r.read().decode("utf-8", "replace")
        new_sid = r.headers.get("Mcp-Session-Id") or sid
    for line in raw.splitlines():
        if line.startswith("data:"):
            return new_sid, json.loads(line[5:].strip())
    return new_sid, json.loads(raw)


def call_tool(url: str, sid: str, req_id: int, name: str, args: dict) -> str:
    _, resp = rpc(
        url,
        {
            "jsonrpc": "2.0",
            "id": req_id,
            "method": "tools/call",
            "params": {"name": name, "arguments": args},
        },
        sid,
    )
    if "error" in resp:
        raise RuntimeError(f"MCP error in {name}: {resp['error']}")
    content = resp.get("result", {}).get("content", [])
    return content[0].get("text", "") if content else ""


def parse_bitmask(text: str) -> int | None:
    try:
        obj = json.loads(text)
        for k in ("charging_status", "status", "status_bitmask", "bitmask", "mask"):
            if k in obj and isinstance(obj[k], int):
                return obj[k]
    except Exception:
        pass
    m = re.search(r"\b(\d+)\b", text)
    return int(m.group(1)) if m else None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--port", type=int, default=int(os.environ.get("Q8B_POWER_PORT", "3")))
    ap.add_argument("--off-seconds", type=float, default=4.0)
    ap.add_argument("--skill-path", default=os.environ.get("IONBRIDGE_SKILL_PATH", DEFAULT_SKILL_PATH))
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    if args.dry_run:
        print(f"[power] dry-run: would power-cycle port {args.port} (off {args.off_seconds:.1f}s)")
        return 0

    url = load_endpoint(args.skill_path)
    sid, init = rpc(
        url,
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "protocolVersion": "2025-03-26",
                "capabilities": {},
                "clientInfo": {"name": "qcom_macos", "version": "1.0"},
            },
        },
    )
    if "error" in init or not sid:
        raise RuntimeError(f"initialize failed: {init}")

    port = args.port
    print(f"[power] Turning OFF port {port} (Port C2)...")
    print("  turn_off_port:", call_tool(url, sid, 2, "turn_off_port", {"ports": [port]}).strip())
    time.sleep(1.0)
    st_off = call_tool(url, sid, 3, "get_charging_status", {})
    bm_off = parse_bitmask(st_off)
    bit_off = (bm_off >> (port - 1)) & 1 if bm_off is not None else "?"
    print(f"  status after OFF: {st_off.strip()} (bit{port - 1}={bit_off})")

    print(f"[power] Waiting {args.off_seconds:.1f}s for discharge...")
    time.sleep(args.off_seconds)

    print(f"[power] Turning ON port {port} (Port C2)...")
    print("  turn_on_port:", call_tool(url, sid, 4, "turn_on_port", {"ports": [port]}).strip())
    time.sleep(2.0)
    st_on = call_tool(url, sid, 5, "get_charging_status", {})
    bm_on = parse_bitmask(st_on)
    bit_on = (bm_on >> (port - 1)) & 1 if bm_on is not None else "?"
    print(f"  status after ON: {st_on.strip()} (bit{port - 1}={bit_on})")

    details = call_tool(url, sid, 6, "get_port_details", {})
    try:
        ports = json.loads(details).get("ports", [])
        p = next((item for item in ports if item.get("port") == port), None)
        if p:
            v = p.get("vout_mv", 0) / 1000.0
            i = p.get("iout_ma", 0)
            print(f"  Port C2 live: {v:.2f} V, {i} mA, proto={p.get('fc_protocol')}, connected={p.get('connected')}")
    except Exception:
        print("  get_port_details:", details[:400])
    return 0


if __name__ == "__main__":
    sys.exit(main())
