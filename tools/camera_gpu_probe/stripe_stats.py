"""Сводка ранних отправок. Все интервалы по CLOCK_BOOTTIME, включая callback AVC."""
import csv
import sys
from pathlib import Path

import numpy as np


def read(path):
    with path.open() as f:
        return [{k: int(v) for k, v in row.items()} for row in csv.DictReader(f)]


def percentiles(values):
    if not values:
        return "-"
    return "/".join("%.2f" % x for x in np.percentile(np.array(values) / 1e6, [50, 95, 99]))


def pulse_report(path, items):
    # В каждом PTS по две половины первой и последней строки каждой полосы.
    log = path / "log.txt"
    if not log.exists():
        return
    rows = [list(map(int, line.split("PulseY pts=")[1].split())) for line in log.read_text().splitlines() if "PulseY pts=" in line]
    if not rows:
        return
    exposure = {r["sensor_ns"]: r["exposure_ns"] for r in read(path / "meta.csv")}
    early = {x["pts_us"]: exposure[x["sensor_ns"]] for x in items if x["lane"] == 0 and x["sensor_ns"] in exposure
             and 0 < x["queued_ns"] < x["returned_ns"]}
    matched = [r for r in rows if r[0] in early]
    bright = np.array([early[r[0]] > 2500000 for r in matched], dtype=bool)
    if not bright.any() or bright.all():
        print("Pulse check unavailable, need both exposures after early submit")
        return
    # Усредняем строчку целиком, не полагаемся на освещённость концов кадра.
    values = np.array([r[1:] for r in matched]).reshape(len(matched), -1, 2).mean(axis=2) / 640
    print("Pulse early frames", len(matched), "of", len(rows), "decoded")
    for i, line in enumerate(values.T):
        low, high = np.median(line[~bright]), np.median(line[bright])
        errors = np.count_nonzero((line > (low + high) / 2) != bright) if high - low >= 0.5 else "insufficient contrast"
        print("lane", i // 2, "bottom" if i % 2 else "top", "Y %.2f/%.2f" % (low, high), "mismatches", errors)


def report(path):
    packets = read(path / "packets.csv")
    if not packets:
        print(path.name, "no AVC")
        return
    if "lane" not in packets[0]:
        clock = "boottime_ns" if (path / "gpu.csv").exists() else "arrival_ns"
        print(path.name, "full AVC", percentiles([p[clock] - 1000*p["pts_us"] for p in packets[30:-5]]))
        return
    items = read(path / "gpu.csv")
    pulse_report(path, items)
    n = 1 + max(x["lane"] for x in items)
    avc = {(p["pts_us"], p["lane"]): p["boottime_ns"] for p in packets if not p["flags"] & 8}
    frames = {}
    verified = errors = early = 0
    for x in items:
        if x["bad_rows"] >= 0:
            verified += 1
            early += int(x["queued_ns"] < x["returned_ns"])
            errors += int(x["bad_rows"] > 0)
        ts = x["sensor_ns"]
        lanes = frames.setdefault(ts, {})
        key = (x["pts_us"], x["lane"])
        if x["queued_ns"] and key in avc:
            lanes[x["lane"]] = (x["ready_ns"] - ts, x["queued_ns"] - ts, avc[key] - ts, avc[key] - x["returned_ns"])
    sample = list(frames.values())[30:-5]
    complete = [f for f in sample if len(f) == n]
    print(path.name, "verified", verified, "queued before return", early, "bad", errors, "complete", len(complete), "/", len(sample),
          "all AVC", percentiles([max(v[2] for v in f.values()) for f in complete]))
    for i in range(n):
        values = [f[i] for f in sample if i in f]
        print(i, len(values), *[percentiles(col) for col in zip(*values)], "before return", sum(v[3] < 0 for v in values))


if __name__ == "__main__":
    for directory in sys.argv[1:]:
        report(Path(directory))
