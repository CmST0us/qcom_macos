#!/usr/bin/env python3
"""Translate unordered Make goals and environment variables for unixnu."""
import argparse
from pathlib import Path
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))

from build_cli import clean, main, run_graph, target  # noqa: E402


def make_request(argv, env):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("goals", nargs="+")
    parser.add_argument("--commands", action="store_true", help="print commands without running them")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    goals = set(args.goals)
    views = goals & {"plan", "why"}
    if len(views) > 1:
        parser.error("Select either plan or why")
    if goals & {"clean-build", "defconfig"}:
        if len(goals) != 1:
            parser.error("Use clean-build or defconfig separately")
        if "defconfig" in goals:
            target("select", env.get("QCOM_MACOS_CONFIG"), storage=env.get("QCOM_MACOS_STORAGE"), preview=args.commands)
        else:
            clean(args.commands)
        return
    goals -= views
    if views:
        goals.update(env.get("BUILD_TARGETS", "").split())
    output = "json" if args.json else env.get("BUILD_FORMAT", "text")
    run_graph(goals, env, view=next(iter(views), None), output=output,
              commands=args.commands, device_args=None)


if __name__ == "__main__":
    sys.exit(main(make_request))
