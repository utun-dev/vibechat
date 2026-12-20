"""Проверка SENSOR_TIMESTAMP на отражении метки для RAW60 ×4, stripes-decode."""
import sys
from pathlib import Path
import numpy as np
from stripe_stats import read


def report(path):
    markers = [m for m in read(path / "display.csv") if m["present_ns"] > 0]
    meta = {r["sensor_ns"]: r for r in read(path / "meta.csv")}
    packets = read(path / "packets.csv")
    offset = int(np.median([p["boottime_ns"] - p["arrival_ns"] for p in packets]))
    output = {(p["pts_us"], p["lane"]): p["boottime_ns"] for p in packets}
    gpu = {(r["pts_us"], r["lane"]): r for r in read(path / "gpu.csv")}
    samples = {}
    for line in (path / "log.txt").read_text().splitlines():
        if "MarkerY pts=" in line:
            pts, *values = map(int, line.split("MarkerY pts=")[1].split())
            if (pts, 0) in gpu and all((pts, k) in output for k in range(4)) and gpu[pts, 0]["sensor_ns"] in meta:
                samples[pts] = values
    if len(samples) < 60 or len(markers) < 10:
        raise ValueError("Need RAW60 stripes-decode ×4 with visible marker and display timestamps")
    pts = sorted(samples)
    data = np.array([samples[p] for p in pts]) / 640
    sensor = np.array([gpu[p, 0]["sensor_ns"] for p in pts])
    exposure = np.array([meta[t]["exposure_ns"] for t in sensor])
    skew = np.array([meta[t]["skew_ns"] for t in sensor])
    print(path.name, "exposure ms", np.percentile(exposure, [5, 50, 95])/1e6)
    # Первая и последняя строка каждой полосы, половина кадра с отражением.
    earliest = {}
    for i, y in enumerate((0, 175, 176, 351, 352, 543, 544, 719)):
        center = sensor + exposure/2 + skew * (6 + (y + .5)*1844/720) / 1856
        hits = []
        signal = data[:, 2*i]
        for marker in markers:
            tm = marker["present_ns"] + offset
            dt = (center - tm)/1e6
            before, after = signal[(dt > -150) & (dt < -50)], signal[(dt > 50) & (dt < 150)]
            if min(len(before), len(after)) < 3:
                continue
            a, b = np.median(before), np.median(after)
            if abs(a - b) < 12:
                continue
            v = (signal - a)/(b - a)
            crossings = np.flatnonzero((dt[1:] > -40) & (dt[1:] < 50) & (v[:-1] < .5) & (v[1:] >= .5))
            if len(crossings) != 1:
                continue
            j = crossings[0] + 1
            if dt[j] - dt[j-1] > 22:
                continue
            fraction = (.5 - v[j-1])/(v[j] - v[j-1])
            lane = gpu[pts[j], i//2]
            hits.append([dt[j-1] + fraction*(dt[j] - dt[j-1]), dt[j], (lane["ready_ns"]-tm)/1e6,
                         (lane["returned_ns"]-tm)/1e6, (output[pts[j], 3]-tm)/1e6, (output[pts[j], i//2]-tm)/1e6])
            times = np.array(hits[-1])[[2, 5]]
            earliest[tm] = np.minimum(earliest.get(tm, times), times)
        if hits:
            stats = np.percentile(hits, [5, 50, 95], axis=0).T.round(2).tolist()
            under = (np.array(hits)[:, [2, 5]] < 1000/60).sum(axis=0)
            print("row", y, "events", len(hits), "cross/first/stripe/RAW/AVC/stripeAVC ms P05/50/95", stats,
                  "stripe/stripeAVC below 16.67 ms", under.tolist())
    if earliest:
        times = np.array(list(earliest.values()))
        print("first response across sampled rows, events", len(times), "stripe/stripeAVC ms P05/50/95",
              np.percentile(times, [5, 50, 95], axis=0).T.round(2).tolist(),
              "below 16.67 ms", (times < 1000/60).sum(axis=0).tolist())


if __name__ == "__main__":
    for directory in sys.argv[1:]:
        report(Path(directory))
