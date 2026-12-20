"""Связь реальных показов слоя SurfaceFlinger с исходными кадрами по точной метке времени."""

import argparse
import csv
import json
from pathlib import Path

import numpy as np

from optical import measure
from stats import analyze, load, percentile, timestamps


def match(layers, source):
    times = np.asarray([stamp for stamp, _ in source])
    matches = {}
    last = -1
    for row in layers:
        desired = int(row["desired_ns"])
        k = np.searchsorted(times, desired)
        candidates = sorted((abs(t - desired), idx) for t, idx in source[max(0, k - 1) : k + 1])
        if candidates and candidates[0][0] <= 2000 and candidates[0][1] > last:
            last = candidates[0][1]
            matches[int(row["present_ns"])] = last
    return matches


def analyze_layer(folder):
    analyze(folder)
    frames = load(folder, "frames.csv")
    packets = load(folder, "packets.csv")
    layers = load(folder, "layer.csv")
    if not layers:
        raise ValueError(f"{folder}: no layer presentation feedback")
    # Камера и декодер могут передать монотонный PTS или метку в исходных часах сенсора.
    sources = {
        "pts_us": [(int(f["pts_us"]) * 1000, i) for i, f in enumerate(frames)],
        "sensor_ns": [(int(f["sensor_ns"]), i) for i, f in enumerate(frames) if f["sensor_ns"]],
    }
    if (folder / "decode.csv").exists():
        by_pts = {int(f["pts_us"]): i for i, f in enumerate(frames)}
        sources["surface_ns"] = [
            (int(r["surface_ns"]), by_pts[int(r["pts_us"])])
            for r in load(folder, "decode.csv")
            if r["event"] == "output" and r.get("surface_ns") and int(r["pts_us"]) in by_pts
        ]
    mappings = {key: match(layers, source) for key, source in sources.items() if source}
    key = max(mappings, key=lambda k: len(mappings[k]))
    indices = mappings[key]
    irq, _ = timestamps(folder)
    rows = []
    for layer in layers:
        row = {k: int(v) for k, v in layer.items()}
        i = indices.get(row["present_ns"])
        row.update(packet_index=i, sensor_to_present_ms=None, eof_to_present_ms=None, avc_to_present_ms=None)
        if i is not None and frames[i]["sensor_ns"]:
            sensor = int(frames[i]["sensor_ns"])
            arrival = int(frames[i]["arrival_ns"])
            offset = int(packets[i]["boottime_ns"]) - arrival
            row["sensor_to_present_ms"] = (row["present_ns"] - sensor + offset) / 1e6
            if sensor in irq:
                row["eof_to_present_ms"] = (row["present_ns"] - irq[sensor][1]) / 1e6
            if "surface_ns" in sources:
                row["avc_to_present_ms"] = (row["present_ns"] - arrival) / 1e6
        rows.append(row)
    with (folder / "display-frames.csv").open("w") as f:
        out = csv.DictWriter(f, fieldnames=rows[0])
        out.writeheader()
        out.writerows(rows)

    steady = rows[60:-5]
    intervals = np.diff([r["present_ns"] for r in steady]) / 1e6
    ready = [(r["present_ns"] - r["ready_ns"]) / 1e6 for r in steady]
    indices_seen = [r["packet_index"] for r in steady if r["packet_index"] is not None]
    holes = sum(max(0, gap - 1) for gap in np.diff(indices_seen))
    info = dict(
        run=folder.name,
        observed=len(rows),
        matched=len(indices),
        match_key=key,
        missing_source_indices=int(holes),
        intervals=len(intervals),
        ready_to_present_ms=percentile(ready),
        interval_ms=percentile(intervals),
        long_intervals=int(np.count_nonzero(intervals > 41.7)),
    )
    for stage in ["sensor_to_present_ms", "eof_to_present_ms", "avc_to_present_ms"]:
        info[stage] = percentile(r[stage] for r in steady)
    # Отсутствие записи слоя не доказывает, что кадр пропущен панелью.
    if len(indices) > 0.9 * len(rows) and holes <= 0.01 * len(steady):
        measure(folder, displayed=True)
        events = load(folder, "optical-screen.csv")
        info.update(optical_samples=len(events), optical_ms=percentile(float(e["latency_ms"]) for e in events))
    print(folder.name, info)
    (folder / "layer-summary.json").write_text(json.dumps(info, indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, nargs="+")
    for folder in parser.parse_args().folder:
        analyze_layer(folder)
