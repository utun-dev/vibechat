"""Attribute late display intervals to differences in consecutive frames' stage latencies."""

from collections import Counter
import csv
import json
import numpy as np


def description(v):
    if not len(v):
        return None
    return dict(zip(("p50", "p95", "p99", "max"), np.round(np.percentile(v, [50, 95, 99, 100]), 3)))


def analyze_jitter(folder, events, hz):
    path = ["sensor_mono_ns", "eof_ns"]
    if any("dec_queue_ns" in r for r in events):
        path += ["arrival_ns", "dec_queue_ns", "dec_output_ns"]
    path += ["available_ns", "start_ns", "render_complete_ns", "latch_ns", "present_ns"]
    rows = []
    gaps = []
    source = []
    stage = {}
    dominant = Counter()
    # Считаем соседние реально показанные кадры, включая интервалы через пропущенную отправку.
    shown = [r for r in events if r["present_ns"] > 0]
    for a, b in zip(shown, shown[1:]):
        if any(a.get(k, 0) is None or b.get(k, 0) is None or a.get(k, 0) <= 0 or b.get(k, 0) <= 0 for k in path):
            continue
        interval = (b["present_ns"] - a["present_ns"]) / 1e6
        if interval <= 0:
            continue
        src = (b["sensor_mono_ns"] - a["sensor_mono_ns"]) / 1e6
        gaps.append(interval)
        source.append(src)
        parts = {"source_interval_change": src - 1000 / 30}
        for lhs, rhs in zip(path, path[1:]):
            label = lhs.removesuffix("_ns") + "_to_" + rhs.removesuffix("_ns")
            parts[label] = ((b[rhs] - a[rhs]) - (b[lhs] - a[lhs])) / 1e6
            stage.setdefault(label, []).append((b[rhs] - b[lhs]) / 1e6)
        if interval > 1000 / 30 + 500 / hz:
            label = max(parts, key=parts.get)
            if b["egl_id"] - a["egl_id"] > 1:
                label = "intermediate_submission_without_present_feedback"
            dominant[label] += 1
            rows.append(
                dict(
                    egl_id=b["egl_id"],
                    source_ns=b["texture_ns"],
                    interval_ms=interval,
                    source_interval_ms=src,
                    stage_with_largest_increase=label,
                    **parts,
                )
            )
    with (folder / "long-intervals.csv").open("w") as f:
        if rows:
            w = csv.DictWriter(f, fieldnames=rows[0])
            w.writeheader()
            w.writerows(rows)
    info = dict(
        interval_ms=description(gaps),
        source_interval_ms=description(source),
        intervals=len(gaps),
        long_intervals=len(rows),
        shown_source_intervals_above_50ms=int(np.count_nonzero(np.array(source) > 50)),
        largest_stage_increase=dict(dominant),
        stage_ms={k: description(v) for k, v in stage.items()},
    )
    (folder / "jitter.json").write_text(json.dumps(info, indent=2) + "\n")
    return info
