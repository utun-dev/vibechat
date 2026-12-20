"""Measure optical switch times from decoded display-order H.264 and packet arrival times."""

import argparse
import csv
import subprocess
from pathlib import Path
import numpy as np
from scipy import ndimage


def measure(folder, displayed=False):
    def read(name):
        return np.atleast_1d(np.genfromtxt(folder / name, delimiter=",", names=True, dtype=np.int64))

    packets = read("packets.csv")
    raw = subprocess.check_output(
        [
            "ffmpeg",
            "-v",
            "error",
            "-i",
            str(folder / "video.h264"),
            "-vf",
            "scale=128:72:flags=area",
            "-threads",
            "1",
            "-fps_mode",
            "passthrough",
            "-pix_fmt",
            "gray",
            "-f",
            "rawvideo",
            "-",
        ]
    )
    images = np.frombuffer(raw, "u1").reshape(-1, 72, 128)
    if len(images) != len(packets) or not np.all(np.diff(packets["pts_us"]) > 0):
        raise ValueError(f"{folder}: decoded={len(images)} packets={len(packets)} or PTS order mismatch")
    stim = read("display.csv")
    stim = stim[stim["present_ns"] > 0]
    t = packets["arrival_ns"]
    if len(stim) < 24:
        raise ValueError(f"{folder}: insufficient display timestamps {len(stim)}")
    if displayed:
        with (folder / "display-frames.csv").open() as f:
            shown = [r for r in csv.DictReader(f) if r["packet_index"] and int(r["present_ns"]) > 0]
        if len(shown) < 20:
            raise ValueError(f"{folder}: too few matched, presented images")
        order = np.argsort([int(r["present_ns"]) for r in shown])
        shown = [shown[i] for i in order]
        images = images[[int(r["packet_index"]) for r in shown]]
        packets = packets[[int(r["packet_index"]) for r in shown]]
        t = np.array([int(r["present_ns"]) for r in shown])
    templates = []
    for phase in (0, 1):
        selections = [
            images[(t > tm + 245e6) & (t < tm + 360e6)] for tm in stim[:16][stim[:16]["phase"] == phase]["present_ns"]
        ]
        templates.append(np.median(np.concatenate(selections), axis=0))
    diff = templates[1] - templates[0]
    channels = []
    for sign in (1, -1):
        delta = sign * diff
        mask = delta > max(12, ndimage.median_filter(delta, 3).max() * 0.45)
        labs, n = ndimage.label(mask)
        if not n:
            continue
        sizes = np.bincount(labs.ravel())
        sizes[0] = 0
        mask = labs == sizes.argmax()
        if mask.sum() < 4:
            continue
        lo, hi = [im[mask].mean() for im in templates]
        channels.append((images[:, mask].mean(axis=1) - lo) / (hi - lo))
    if not channels:
        raise ValueError(f"{folder}: no visible reflected marker")
    signal = np.mean(channels, axis=0)
    hits = []
    for ev in stim[16:]:
        tm = ev["present_ns"]
        signed = signal if ev["phase"] else 1 - signal
        before = np.flatnonzero((t > tm - 100e6) & (t < tm))
        after = np.flatnonzero((t >= tm) & (t < tm + 340e6))
        if (
            len(before) < 2
            or len(after) < 3
            or np.median(signed[before]) > 0.25
            or np.median(signed[after[-3:]]) < 0.75
        ):
            continue
        idx = next((i for i in after[:-1] if signed[i - 1] < 0.5 <= signed[i] and signed[i + 1] >= 0.5), None)
        if idx is not None:
            hits.append((ev["seq"], ev["phase"], tm, t[idx], packets["pts_us"][idx], (t[idx] - tm) / 1e6))
    with (folder / ("optical-screen.csv" if displayed else "optical.csv")).open("w") as f:
        out = csv.writer(f)
        out.writerow(["switch", "phase", "present_ns", "arrival_ns", "pts_us", "latency_ms"])
        out.writerows(hits)
    if not hits:
        raise ValueError(f"{folder}: no stable switches")
    print(
        folder.name,
        len(hits),
        "of",
        len(stim) - 16,
        "median,p95",
        np.round(np.percentile([r[-1] for r in hits], [50, 95]), 2),
    )


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder", type=Path, nargs="+")
    for folder in p.parse_args().folder:
        measure(folder)
