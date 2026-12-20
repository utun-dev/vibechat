#!/usr/bin/env python3
"""Запускает одинаковые прогоны профилей BBR в независимых user/net namespace."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess
import sys


PROFILES = ((1, 20), (8, 20), (8, 30), (16, 30), (16, 40), (12, 50), (16, 50), (20, 50))
SCENARIOS = {"rise": (1, 4), "steady": (1, 1), "fall": (4, 1)}
SHAPES = ("step", "linear-half", "linear", "ease-out", "guarded", "tapered")
HERE = Path(__file__).resolve().parent


def parse_profile(value):
    try:
        step, budget = map(int, value.split("/"))
        if 1 <= step <= 20 and 20 <= budget <= 50:
            return step, budget
    except ValueError:
        pass
    raise argparse.ArgumentTypeError("Ожидается STEP/BUDGET, например 16/40")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--scenario", choices=SCENARIOS, default="rise")
    parser.add_argument("--profile", type=parse_profile, action="append")
    parser.add_argument("--shape", choices=SHAPES, action="append")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--jobs", type=int, default=1)
    args = parser.parse_args()
    if args.jobs < 1 or args.repeats < 1:
        parser.error("--jobs и --repeats должны быть положительными")

    root = args.out.resolve() / args.scenario
    root.mkdir(parents=True, exist_ok=True)
    profiles = tuple(dict.fromkeys(args.profile or PROFILES))
    shapes = tuple(dict.fromkeys(args.shape or ["step"]))
    cases = [(step, budget, shape, repeat) for repeat in range(1, args.repeats + 1) for step, budget in profiles for shape in shapes]
    initial, after = SCENARIOS[args.scenario]

    def run(case):
        step, budget, shape, repeat = case
        suffix = "" if shape == "step" else f"-{shape}"
        name = f"step{step:02d}-budget{budget:02d}{suffix}-r{repeat}"
        out = root / name
        cmd = ["unshare", "-Urn", sys.executable, str(HERE / "run.py"), str(HERE.parent.parent), str(out), "cruise",
               "--initial", str(initial), "--raised", str(after), "--max-step", str(step), "--budget", str(budget), "--shape", shape]
        with out.with_suffix(".log").open("x") as log:
            status = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT).returncode
        print(f"{args.scenario}/{name}: {'PASS' if not status else f'FAIL ({status})'}", flush=True)
        return status

    with ThreadPoolExecutor(max_workers=args.jobs) as executor:
        return int(any(list(executor.map(run, cases))))


if __name__ == "__main__":
    sys.exit(main())
