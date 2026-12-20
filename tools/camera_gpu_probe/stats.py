"""Frame-level telemetry. Clock conversion is verified against camera metadata for each access unit."""

import argparse
import csv
import json
import re
from collections import Counter, defaultdict
from decimal import Decimal
from pathlib import Path
import numpy as np


def load(folder, name):
    with (folder / name).open() as f:
        return list(csv.DictReader(f))


def percentile(values):
    values = np.asarray([v for v in values if v is not None], dtype=float)
    return (
        dict(zip(("p50", "p95", "p99", "max"), np.round(np.percentile(values, [50, 95, 99, 100]), 3)))
        if len(values)
        else None
    )


def timestamps(folder, irq_stats=None):
    path = folder / "trace.txt"
    if not path.exists():
        return {}, 0
    trace = path.read_text()
    counts = re.search(r"entries-in-buffer/entries-written: (\d+)/(\d+)", trace)
    if not counts:
        raise ValueError(f"{path}: missing tracefs header, check adb transfer and permissions")
    n, w = map(int, counts.groups())
    if n != w:
        raise ValueError("Kernel trace overrun")
    sof = []
    eof = []
    for tm, ev, hw in re.findall(r"(\d+\.\d+): cam_isp_activated_irq:.* event=(\d+) ts=(\d+)", trace):
        t = int(Decimal(tm) * 10**9)
        if ev == "1":
            sof.append((int(hw), t))
        if ev == "4":
            eof.append(t)
    if irq_stats is not None:
        # В High Speed IRQ может приходить один раз на серию. Длительность IRQ-пары
        # можно измерить независимо от того, к какому PTS относится результат Camera2.
        times = np.asarray([t for _, t in sof])
        indices = np.searchsorted(eof, times)
        pairs = np.flatnonzero(np.diff(indices) == 1)
        irq_stats["sof_interval_ms"] = percentile(np.diff(times) / 1e6)
        irq_stats["sof_to_eof_ms"] = percentile((eof[indices[i]] - times[i]) / 1e6 for i in pairs)
        irq_stats["pairs"] = len(pairs)
    meta = [int(r["sensor_ns"]) for r in load(folder, "meta.csv")]
    # Derive the offset from independent hardware timestamp intervals, rejecting ambiguous alignments.
    diffs = Counter(h - s for h, _ in sof[:48] for s in meta[:48])
    keys = {h for h, _ in sof}
    candidates = sorted(((sum(ts + d in keys for ts in meta), d) for d, _ in diffs.most_common(24)), reverse=True)
    if (
        not candidates
        or candidates[0][0] < len(meta) * 0.8
        or (len(candidates) > 1 and candidates[1][0] == candidates[0][0])
    ):
        return {}, 0
    _, off = candidates[0]
    by_stamp = {}
    for (hw, t), (_, next_t) in zip(sof, sof[1:]):
        lo, hi = np.searchsorted(eof, [t, next_t])
        if hi - lo == 1:
            by_stamp[hw - off] = (t, eof[lo])
    return by_stamp, len(by_stamp)


def load_stats(folder):
    cpu = defaultdict(list)
    busy = []
    temp = []
    thermal = []
    freq = []
    prev = {}
    for group in (folder / "load.txt").read_text().strip().split("\n\n"):
        lines = group.splitlines()
        if not lines:
            continue
        host = float(lines[0])
        names = {}
        for line in lines[1:]:
            m = re.match(r"PIDNAME (\d+) (.+)", line)
            if m:
                names[m[1]] = m[2].split()[0]
            m = re.match(r"(\d+) \((.*)\) ([A-Z]) (.*)", line)
            if m:
                pid = m[1]
                fields = m[4].split()
                key = names.get(pid, m[2])
                category = (
                    "app"
                    if "cameragpu" in key
                    else "camera_service"
                    if "cameraserver" in key
                    else "camera_hal"
                    if "camera.provider" in key
                    else "codec_hal"
                    if "hwcodec" in key
                    else None
                )
                ticks = int(fields[10]) + int(fields[11])
                if category and pid in prev and host > prev[pid][0]:
                    cpu[category].append(
                        (ticks - prev[pid][1]) / (host - prev[pid][0])
                    )  # Android USER_HZ=100 -> % of one core
                prev[pid] = (host, ticks)
            m = re.fullmatch(r"\s*(\d+)\s+(\d+)", line)
            if m and int(m[2]):
                busy.append(100 * int(m[1]) / int(m[2]))
            if line.isdigit():
                freq.append(int(line) / 1e6)
            m = re.search(r"mValue=([.\d]+).*mName=AP,", line)
            if m:
                temp.append(float(m[1]))
            m = re.match(r"Thermal Status: (\d+)", line)
            if m:
                thermal.append(int(m[1]))
    return dict(
        cpu_percent_one_core={c: percentile(v) for c, v in cpu.items()},
        gpu_system_busy_percent=percentile(busy),
        gpu_clock_MHz=percentile(freq),
        ap_peak_C=max(temp, default=None),
        thermal_peak=max(thermal, default=None),
    )


def analyze(folder):
    packets = load(folder, "packets.csv")
    metas = load(folder, "meta.csv")
    sensors = np.asarray([int(r["sensor_ns"]) for r in metas])
    if len(packets) < 5 or len(sensors) < 5:
        raise ValueError(f"{folder}: too few frames")
    mlookup = {int(r["sensor_ns"]): r for r in metas}
    log = (folder / "log.txt").read_text()
    burst = re.search(r"HIGH_SPEED fps=(\d+) burst=(\d+) encoderLimit=(\d+)", log)
    irq_stats = {}
    trace, trace_n = timestamps(folder, irq_stats)
    if burst:
        # Метаданные серии и прерывания ISP нельзя автоматически приписать
        # одному AVC-кадру, даже при постоянной разнице аппаратных меток.
        trace = {}
    direct = "INPUT direct " in log
    codec_input, codec_output = {}, {}
    if (folder / "trace.txt").exists():
        pattern = (r"(\d+\.\d+): msm_v4l2_vidc_buffer_event_(start: ETB|end: FTB),"
                   r"[^\n]*? timestamp : (\d+), [^\n]*? filled_len : (0x[\da-fA-F]+)")
        for stamp, event, pts, size in re.findall(pattern, (folder / "trace.txt").read_text()):
            if int(pts) == 0 or int(size, 16) == 0:
                continue
            target = codec_input if event == "start: ETB" else codec_output
            if int(pts) in target:
                raise ValueError(f"{folder}: ambiguous VIDC {event} for PTS {pts}")
            target[int(pts)] = int(Decimal(stamp) * 10**9)
    gpu = {}
    timer = {}
    if (folder / "gpu.csv").exists():
        for r in load(folder, "gpu.csv"):
            ts = int(r["sensor_ns"])
            if r["event"] == "timer":
                timer[ts] = int(r["acquired_or_gpu_ns"])
            else:
                gpu[ts] = r
    unreliable_timer = bool(timer) and "resize+BT709+NV12 compute" in log and np.median(list(timer.values())) < 10_000
    rows = []
    for p in packets:
        pts = int(p["pts_us"]) * 1000
        arr = int(p["arrival_ns"])
        boot = int(p["boottime_ns"])
        candidates = []
        for t in (pts, pts + boot - arr):
            idx = int(np.searchsorted(sensors, t))
            candidates.extend(
                (abs(int(sensors[i]) - t), int(sensors[i])) for i in [idx - 1, idx] if 0 <= i < len(sensors)
            )
        err, stamp = min(candidates)
        ts = stamp if err < 100000 else None
        row = dict(
            pts_us=pts // 1000,
            arrival_ns=arr,
            sensor_ns=ts,
            sensor_to_avc_ms=None,
            sof_to_eof_ms=None,
            eof_to_avc_ms=None,
            eof_to_raw_ms=None,
            raw_upload_ms=None,
            raw_to_submit_ms=None,
            submit_to_return_ms=None,
            gpu_draw_ms=None,
            return_to_avc_ms=None,
            exposure_ms=None,
            reported_gpu_timer_ms=None,
        )
        if ts is not None:
            exposure = mlookup[ts]["exposure_ns"]
            row.update(sensor_to_avc_ms=(boot - ts) / 1e6, exposure_ms=int(exposure) / 1e6 if exposure.isdigit() else None)
        if "readout_ns" in metas[0]:
            readout = int(mlookup[ts]["readout_ns"] or 0) if ts is not None else 0
            valid = ts is not None and readout > ts
            row["sensor_to_readout_ms"] = (readout - ts) / 1e6 if valid else None
            row["readout_to_sof_ms"] = (trace[ts][0] - (readout - boot + arr)) / 1e6 if valid and ts in trace else None
        if direct:
            row["surface_pts_to_avc_ms"] = (arr - pts) / 1e6
        if ts in trace:
            sof, eof = trace[ts]
            row.update(sof_to_eof_ms=(eof - sof) / 1e6, eof_to_avc_ms=(arr - eof) / 1e6)
        if codec_input or codec_output:
            etb, ftb = codec_input.get(pts // 1000), codec_output.get(pts // 1000)
            if direct:
                row["surface_pts_to_vidc_input_ms"] = (etb - pts) / 1e6 if etb is not None else None
            row.update(sensor_pts_to_sof_ms=(trace[ts][0] - (ts - boot + arr)) / 1e6 if ts in trace else None,
                       eof_to_vidc_input_ms=(etb - trace[ts][1]) / 1e6 if ts in trace and etb is not None else None,
                       vidc_input_to_output_ms=(ftb - etb) / 1e6 if etb is not None and ftb is not None else None,
                       vidc_output_to_app_ms=(arr - ftb) / 1e6 if ftb is not None else None)
        if ts in gpu:
            f = gpu[ts]
            acq = int(f["acquired_or_gpu_ns"])
            sub = int(f["submit_ns"])
            ret = int(f["returned_ns"])
            row.update(
                raw_upload_ms=(int(f["uploaded_ns"]) - int(f["upload_start_ns"])) / 1e6,
                raw_to_submit_ms=(sub - acq) / 1e6,
                submit_to_return_ms=(ret - sub) / 1e6,
                return_to_avc_ms=(arr - ret) / 1e6,
            )
            if ts in trace:
                row["eof_to_raw_ms"] = (acq - trace[ts][1]) / 1e6
        if ts in timer:
            row["reported_gpu_timer_ms"] = timer[ts] / 1e6
            if not unreliable_timer:
                row["gpu_draw_ms"] = row["reported_gpu_timer_ms"]
        rows.append(row)
    with (folder / "frames.csv").open("w") as f:
        out = csv.DictWriter(f, fieldnames=rows[0])
        out.writeheader()
        out.writerows(rows)
    stable = rows[12:-3]
    counts = re.search(r"DONE .* encoded=(\d+) captures=(\d+) changes=(\d+) failures=(\d+) lost=(\d+)", log)
    duration = (rows[-1]["arrival_ns"] - rows[0]["arrival_ns"]) / 1e9
    info = dict(
        run=folder.name,
        frames=len(rows),
        duration_s=round(duration, 2),
        fps=round((len(rows) - 1) / duration, 3),
        distinct_pts=len({r["pts_us"] for r in rows}),
        sensor_matched=sum(r["sensor_ns"] is not None for r in rows),
        sof_eof_matched=sum(r["eof_to_avc_ms"] is not None for r in rows),
        trace_available=trace_n,
        captures=int(counts[2]),
        camera_failures=int(counts[4]),
        camera_buffer_lost=int(counts[5]),
    )
    encoded_sensors = {r["sensor_ns"] for r in rows if r["sensor_ns"] is not None}
    missing = [int(stamp) for stamp in sensors if stamp not in encoded_sensors]
    info["camera_results_without_matched_avc"] = len(missing)
    info["last_unmatched_camera_result_ms_from_start"] = (
        round((missing[-1] - int(sensors[0])) / 1e6, 3) if missing else None
    )
    info.update({k: percentile(r[k] for r in stable) for k in list(rows[0])[3:]})
    if len(stable) > 1:
        info["stable_fps"] = round((len(stable) - 1) * 1e9 / (stable[-1]["arrival_ns"] - stable[0]["arrival_ns"]), 3)
    if irq_stats:
        info["isp_irq"] = irq_stats
    if "readout_ns" in metas[0]:
        received = [m for m in metas if m["readout_ns"]]
        info["readout_missing"] = len(metas) - len(received)
        info["readout_invalid"] = sum(int(m["readout_ns"]) <= int(m["sensor_ns"]) for m in received)
    if burst:
        info["high_speed"] = dict(requested_fps=int(burst[1]), burst=int(burst[2]), encoder_limit=int(burst[3]))
        info["high_speed"]["exposure_ms"] = percentile(int(m["exposure_ns"]) / 1e6 for m in metas if m["exposure_ns"].isdigit())
        print(folder.name, "high speed", info["high_speed"], "Surface PTS→AVC", info.get("surface_pts_to_avc_ms"), "ISP IRQ", irq_stats)
    if codec_input or codec_output:
        info["vidc_stable_frames"] = len(stable)
        info["vidc_io_matched"] = sum(r["vidc_input_to_output_ms"] is not None for r in stable)
        info["vidc_all_stages_matched"] = sum(
            r["eof_to_vidc_input_ms"] is not None and r["vidc_input_to_output_ms"] is not None for r in stable
        )
    if (folder / "profile.csv").exists():
        pf = load(folder, "profile.csv")[12:-3]
        raw_frames = {int(r["sensor_ns"]): r for r in gpu.values()}
        for r in pf:
            if int(r["sensor_ns"]) in raw_frames:
                r["upload_start_ns"] = raw_frames[int(r["sensor_ns"])]["upload_start_ns"]
        ranges = {
            "map_raw_plane": ("upload_start", "plane_ready"),
            "GL_upload_raw": ("plane_ready", "copied_raw"),
            "release_raw_image": ("copied_raw", "transferred"),
            "dequeue_bind_codec_target": ("transferred", "uploaded"),
            "driver_before_draw_to_issue": ("before_draw", "issued"),
            "driver_dispatch_call": ("before_draw", "after_dispatch"),
            "timer_end_call": ("after_dispatch", "issued"),
            "issue_to_verified_complete": ("issued", "verified"),
            "draw_start_to_verified_complete": ("before_draw", "verified"),
            "map_output_including_wait": ("submit", "mapped"),
            "copy_to_codec_including_slot": ("mapped", "copied"),
            "queue_codec": ("copied", "queued"),
        }
        info["profile_ms"] = {
            label: percentile(
                (int(r[b + "_ns"]) - int(r[a + "_ns"])) / 1e6
                for r in pf
                if int(r.get(a + "_ns", 0)) > 0 and int(r.get(b + "_ns", 0)) > 0
            )
            for label, (a, b) in ranges.items()
        }
    if unreliable_timer:
        info["compute_timer_unreliable_ms"] = info["reported_gpu_timer_ms"]
    for label, seq in [
        ("sensor", sensors[12:-3]),
        ("avc_pts", [r["pts_us"] * 1000 for r in stable]),
        ("avc_arrival", [r["arrival_ns"] for r in stable]),
    ]:
        intervals = np.diff(seq) / 1e6
        info[label + "_interval_ms"] = percentile(intervals)
        info[label + "_intervals_over_50ms"] = int(np.count_nonzero(intervals > 50))
    info.update(load_stats(folder))
    optical_file = folder / "optical.csv"
    if optical_file.exists():
        events = load(folder, "optical.csv")
        info.update(optical_samples=len(events), optical_ms=percentile(float(r["latency_ms"]) for r in events))
    for label, group in [("first", stable[:900]), ("last", stable[-900:])]:
        info[label + "_sensor_to_avc_ms"] = percentile(r["sensor_to_avc_ms"] for r in group)
    (folder / "summary.json").write_text(json.dumps(info, indent=2) + "\n")
    print(
        folder.name,
        "fps",
        info["fps"],
        "matched",
        info["sensor_matched"],
        "EOF",
        info["sof_eof_matched"],
        "sensor→AVC",
        info["sensor_to_avc_ms"],
        "gpu",
        info["gpu_draw_ms"],
    )
    return info


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder", type=Path, nargs="+")
    for folder in p.parse_args().folder:
        analyze(folder)
