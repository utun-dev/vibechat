#!/usr/bin/env python3
"""Замер BBR внутри свежего unshare -Urn, на bench_etcp_throughput."""
import argparse
import csv
import hashlib
import math
import os
from pathlib import Path
import signal
import statistics
import subprocess
import sys
import time

SHAPES = {"step": 0, "linear-half": 1, "linear": 2, "ease-out": 3, "guarded": 4, "tapered": 5}

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("repo", type=Path)
parser.add_argument("out", type=Path)
parser.add_argument("mode", choices=("startup", "cruise"))
parser.add_argument("--warmup", type=int, default=24)
parser.add_argument("--seconds", type=int)
parser.add_argument("--initial", type=float, default=1, help="Начальный лимит DATA, Мбит/с")
parser.add_argument("--reverse", type=float, default=1, help="Постоянный лимит обратного канала, Мбит/с")
parser.add_argument("--raised", type=float, default=4, help="Лимит DATA после отметки warmup, Мбит/с")
parser.add_argument("--one-way-us", type=int, default=100000, help="Задержка распространения в каждом направлении, мкс")
parser.add_argument("--message-bytes", type=int, default=1200, help="Размер сообщения приложения, байты")
parser.add_argument("--workers", type=int, default=4, help="Число crypto workers для TX и RX")
parser.add_argument("--min-final-mbit", type=float, help="Минимальный goodput приложения за последние две секунды после смены полосы")
parser.add_argument("--max-step", type=int, choices=range(1, 21), metavar="1..20", help="Шаг пробы прежнего BBR")
parser.add_argument("--budget", type=int, choices=range(20, 51), metavar="20..50", help="Бюджет пробы прежнего BBR")
parser.add_argument("--shape", choices=SHAPES, help="Форма пробы прежнего BBR")
parser.add_argument("--production-profile", action="store_true", help="Не переопределять профиль ядра")
args = parser.parse_args()
legacy = any((args.max_step, args.budget, args.shape))
if legacy and args.production_profile:
    parser.error("Параметры прежнего BBR несовместимы с --production-profile")
repo = args.repo.resolve()
sys.path.insert(0, str(repo / "tests"))
from bench_etcp_rtt import (accidental_drops, cmd, configure_path, network_snapshot,
                            one_way_probes, save_json, wait_for_origin, wait_until)

bench = repo / "tests" / "bench_etcp_throughput"
duration = args.seconds if args.seconds is not None else (20 if args.mode == "startup" else args.warmup + 60)
if not os.access(bench, os.X_OK):
    parser.error("Сначала соберите tests/bench_etcp_throughput")
if (not all(math.isfinite(rate) and rate > 0 for rate in (args.initial, args.raised, args.reverse)) or
        min(args.warmup, duration) < 1 or (args.mode == "cruise" and duration <= args.warmup)):
    parser.error("Скорости и времена положительные, --seconds должен превышать --warmup для cruise")
if args.one_way_us < 1 or not 5 <= args.message_bytes <= 8192 or not 0 <= args.workers <= 64:
    parser.error("Нужны положительная задержка, размер сообщения 5..8192 и 0..64 workers")
if args.min_final_mbit is not None and (not math.isfinite(args.min_final_mbit) or args.min_final_mbit <= 0 or
                                        args.mode != "cruise" or duration - args.warmup <= 2):
    parser.error("--min-final-mbit требует положительный порог и более двух секунд CRUISE после переключения")
one_way_ms = args.one_way_us / 1000
out = args.out.resolve()
out.mkdir(parents=True, exist_ok=False)


def set_forward_rate(rate):
    cmd("tc", "qdisc", "change", "dev", "lo", "parent", "1:2", "handle", "20:", "netem",
        "limit", "16384", "delay", f"{args.one_way_us}us", "rate", f"{rate}mbit")


def boottime_offset_ns():
    before = time.monotonic_ns()
    boot = time.clock_gettime_ns(time.CLOCK_BOOTTIME)
    return boot - (before + time.monotonic_ns()) // 2


configure_path(one_way_ms, args.reverse)
delays = one_way_probes()
if any(abs(statistics.median(samples) - one_way_ms) > max(2, one_way_ms / 10) for samples in delays.values()):
    raise RuntimeError(f"Unexpected base delay: {delays}")
if args.initial != args.reverse:
    set_forward_rate(args.initial)
env = dict(os.environ, UTUN_BENCH_BBR_FORWARD="1")
if legacy:
    step, budget, shape = args.max_step or 1, args.budget or 20, args.shape or "step"
    env.update(UTUN_BENCH_BBR_STEP_PCT=str(step), UTUN_BENCH_BBR_BUDGET_PCT=str(budget), UTUN_BENCH_BBR_SHAPE=str(SHAPES[shape]))
else:
    for key in ("UTUN_BENCH_BBR_STEP_PCT", "UTUN_BENCH_BBR_BUDGET_PCT", "UTUN_BENCH_BBR_SHAPE"):
        env.pop(key, None)
    step, budget, shape = 0, 0, "adaptive"
env.pop("UTUN_BENCH_CWND", None)
samples = out / "samples.csv"
command = [str(bench), str(args.workers), str(args.message_bytes), "8192", str(duration), str(args.workers), str(samples)]
info = dict(mode=args.mode, duration_s=duration, one_way_ms=one_way_ms, forward_start_mbit=args.initial, reverse_mbit=args.reverse,
            max_step_pct=step, budget_pct=budget, shape=shape, profile_source="override" if legacy else "core",
            controller="legacy" if legacy else "adaptive",
            initial_network=network_snapshot(), delay_probes_ms=delays,
            commit=subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip(),
            bench_sha256=hashlib.sha256(bench.read_bytes()).hexdigest(), command=command,
            boottime_offset_ns=min(boottime_offset_ns() for _ in range(5)))
meta = out / "trial.json"
save_json(meta, info)
with (out / "bench.log").open("w") as log:
    proc = subprocess.Popen(command, env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        origin = wait_for_origin(samples, proc)
        info["origin_ns"] = origin
        print(f"{args.mode}: traffic started", flush=True)
        if args.mode == "cruise":
            if not wait_until(origin + args.warmup * 10**9, proc):
                raise RuntimeError(f"Early benchmark exit: {proc.returncode}")
            keys = ("time_ns", "bbr_mode", "bbr_cycle", "pacing_Bps", "cwnd_bytes", "bbr_inflight_hi", "min_rtt_us")
            with samples.open(newline="") as stream:
                snapshots = [{key: int(row[key]) for key in keys} for row in csv.DictReader(stream)
                             if all(row.get(key) for key in keys)]
            info["before_switch"] = snapshots[-1]
            if not any(row["bbr_mode"] == 2 and row["bbr_cycle"] == 2 for row in snapshots):
                raise RuntimeError(f"No CRUISE during warmup: {info['before_switch']}")
            before = time.monotonic_ns()
            if args.raised != args.initial:
                set_forward_rate(args.raised)
            after = time.monotonic_ns()
            info.update(switch_s=((before + after) / 2 - origin) / 1e9, switch_ms=(after - before) / 1e6,
                        forward_after_mbit=args.raised, switched_network=network_snapshot())
            save_json(meta, info)
            print(f"cruise: DATA {args.initial} → {args.raised} Mbit/s at {info['switch_s']:.3f}s: "
                  f"{info['before_switch']}", flush=True)
        info["exit"] = proc.wait(timeout=duration + 40)
    except Exception as exc:
        info["error"] = str(exc)
        raise
    finally:
        if proc.poll() is None:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
        info["final_network"] = network_snapshot()
        info["drops"] = accidental_drops(info["initial_network"], info["final_network"])
        info["exit"] = proc.returncode
        save_json(meta, info)
if info["exit"] or any(n for counters in info["drops"].values() for n in counters.values()):
    raise RuntimeError(f"Benchmark validation failed: {meta}.")
if args.min_final_mbit is not None:
    with samples.open(newline="") as stream:
        points = [(int(row["time_ns"]), int(row["app_rx_bytes"])) for row in csv.DictReader(stream)]
    end_ns, end_bytes = points[-1]
    start = next((p for p in reversed(points) if p[0] <= end_ns - 2_000_000_000), None)
    if start is None or start[0] < info["switch_s"] * 1e9:
        raise RuntimeError("В CSV нет двух секунд измерений после переключения")
    goodput = (end_bytes - start[1]) * 8000 / (end_ns - start[0])
    info.update(final_goodput_mbit=goodput, min_final_mbit=args.min_final_mbit)
    save_json(meta, info)
    print(f"Final payload goodput {goodput:.3f} Mbit/s, minimum {args.min_final_mbit:.3f}", flush=True)
    if goodput < args.min_final_mbit:
        raise RuntimeError(f"Payload goodput below threshold: {meta}")
print(f"{args.mode}: PASS, no qdisc/UDP drops", flush=True)
