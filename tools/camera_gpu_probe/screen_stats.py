"""Profile camera-to-display stages with actual presentation feedback, including skipped refreshes."""

import argparse
import csv
import json
from pathlib import Path
import numpy as np
from stats import analyze, load, percentile, timestamps
from optical import measure
from jitter import analyze_jitter


def display_profile(folder):
    render = load(folder, "render.csv")
    packets = load(folder, "packets.csv")
    if not (folder / "frames.csv").exists():
        analyze(folder)
    frame_rows = load(folder, "frames.csv")
    stages, _ = timestamps(folder)
    by_sensor = {int(r["sensor_ns"]): i for i, r in enumerate(frame_rows) if r["sensor_ns"]}
    by_pts = {int(r["pts_us"]) * 1000: i for i, r in enumerate(packets)}
    decoded = {}
    if (folder / "decode.csv").exists():
        for r in load(folder, "decode.csv"):
            decoded.setdefault(int(r["pts_us"]), {})[r["event"]] = r
    released_pts = {
        int(v["output"]["surface_ns"]): by_pts[pts * 1000]
        for pts, v in decoded.items()
        if "output" in v and v["output"].get("surface_ns") and pts * 1000 in by_pts
    }
    events = []
    durations = {}
    for raw in render:
        r = {k: int(v) for k, v in raw.items()}
        stamp = r["texture_ns"]
        idx = by_sensor.get(stamp) if not decoded else (released_pts or by_pts).get(stamp)
        r["packet_index"] = idx
        r["sensor_ns"] = None
        r["arrival_ns"] = None
        if idx is not None:
            row = frame_rows[idx]
            sensor = int(row["sensor_ns"]) if row["sensor_ns"] else None
            r["sensor_ns"] = sensor
            r["arrival_ns"] = int(row["arrival_ns"])
            r["eof_ns"] = stages.get(sensor, [None, None])[1]
            off = int(packets[idx]["boottime_ns"]) - int(row["arrival_ns"])
            r["sensor_mono_ns"] = sensor - off if sensor else None
            if decoded:
                dec = decoded.get(int(row["pts_us"]), {})
                r["dec_queue_ns"] = int(dec["input"]["queue_or_output_ns"]) if "input" in dec else None
                r["dec_output_ns"] = int(dec["output"]["queue_or_output_ns"]) if "output" in dec else None
                r["dec_released_ns"] = int(dec["output"]["released_ns"]) if "output" in dec else None
        events.append(r)
    keys = list(dict.fromkeys(k for r in events for k in r))
    with (folder / "display-frames.csv").open("w") as f:
        out = csv.DictWriter(f, fieldnames=keys)
        out.writeheader()
        out.writerows(events)
    measures = {
        "camera_eof_to_preview_callback": ("eof_ns", "available_ns"),
        "camera_ts_to_present": ("sensor_mono_ns", "present_ns"),
        "eof_to_present": ("eof_ns", "present_ns"),
        "callback_to_render_start": ("available_ns", "start_ns"),
        "update_texture": ("start_ns", "updated_ns"),
        "issue_video_draw": ("updated_ns", "draw_called_ns"),
        "egl_swap": ("before_swap_ns", "after_swap_ns"),
        "swap_start_to_gpu_ready": ("before_swap_ns", "render_complete_ns"),
        "gpu_ready_to_present": ("render_complete_ns", "present_ns"),
        "latch_to_present": ("latch_ns", "present_ns"),
        "compositor_start_to_present": ("compose_start_ns", "present_ns"),
        "callback_to_present": ("available_ns", "present_ns"),
    }
    if decoded:
        measures.pop("camera_eof_to_preview_callback")
        measures.update(
            encode_after_eof=("eof_ns", "arrival_ns"),
            encoder_to_decoder_queue=("arrival_ns", "dec_queue_ns"),
            decode=("dec_queue_ns", "dec_output_ns"),
            release_decoder=("dec_output_ns", "dec_released_ns"),
            decoder_output_to_texture=("dec_output_ns", "available_ns"),
            avc_to_present=("arrival_ns", "present_ns"),
        )
    steady = events[60:-5]
    for name, (a, b) in measures.items():
        durations[name] = percentile(
            (r[b] - r[a]) / 1e6 for r in steady if r.get(a, 0) and r[a] > 0 and r.get(b, 0) and r[b] > 0
        )
    valid = np.array([r["present_ns"] for r in steady if r["present_ns"] > 0])
    diffs = np.diff(valid) / 1e6
    # Panel period from the actual refresh rate logged for this session.
    import re

    log = (folder / "log.txt").read_text()
    actual = re.findall(r"SCREEN actualHz=([.\d]+)", log)
    hz = float(actual[-1]) if actual else float(re.search(r" hz=([.\d]+)", log)[1])
    vsync = np.rint(diffs * hz / 1000).astype(int)
    analyze_jitter(folder, steady, hz)
    cadence = {str(k): int((vsync == k).sum()) for k in np.unique(vsync)}
    measure(folder)
    measure(folder, displayed=True)
    opt = load(folder, "optical-screen.csv")
    info = dict(
        run=folder.name,
        frames=len(render),
        matched=sum(r["packet_index"] is not None for r in events),
        presented=sum(r["present_ns"] > 0 for r in events),
        panel_hz=hz,
        refresh_intervals=cadence,
        display_fps=round((len(valid) - 1) * 1e9 / (valid[-1] - valid[0]), 2),
        present_interval_ms=percentile(diffs),
        optical_ms=percentile(float(r["latency_ms"]) for r in opt),
        optical_samples=len(opt),
        stages_ms=durations,
    )
    (folder / "screen-summary.json").write_text(json.dumps(info, indent=2) + "\n")
    print(
        folder.name,
        "presented",
        info["presented"],
        "matched",
        info["matched"],
        "optical",
        info["optical_ms"],
        "available→display",
        durations["callback_to_present"],
    )
    return info


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder", type=Path, nargs="+")
    for folder in p.parse_args().folder:
        display_profile(folder)
