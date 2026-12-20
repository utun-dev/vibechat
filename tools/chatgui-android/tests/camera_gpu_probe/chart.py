"""Decode the reflected color chart, compare color ordering and median RGB in the same scene."""

from pathlib import Path
import argparse
import csv
import subprocess
import numpy as np
from scipy import ndimage


def colors(folder):
    events = np.genfromtxt(folder / "display.csv", names=True, dtype="i8", delimiter=",")
    times = np.genfromtxt(folder / "packets.csv", names=True, dtype="i8", delimiter=",")["arrival_ns"]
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
            "rgb24",
            "-f",
            "rawvideo",
            "-",
        ]
    )
    images = np.frombuffer(raw, "u1").reshape(-1, 72, 128, 3)
    if len(images) != len(times):
        raise ValueError("frame/PTS mismatch")
    patches = []
    for phase in range(8):
        ts = events["present_ns"][(events["phase"] == phase) & (events["present_ns"] > 0)]
        samples = [images[(times > t + 240e6) & (times < t + 355e6)] for t in ts]
        patches.append(np.median(np.concatenate(samples), axis=0))
    delta = (patches[1] - patches[0]).mean(axis=2)
    labs, n = ndimage.label(delta > max(18, ndimage.median_filter(delta, 3).max() * 0.65))
    if n == 0:
        raise ValueError("No reflected chart")
    sizes = np.bincount(labs.ravel())
    sizes[0] = 0
    mask = labs == sizes.argmax()
    print(folder.name, "mask pixels", mask.sum())
    values = np.asarray([np.median(p[mask], axis=0) for p in patches])
    with (folder / "colors.csv").open("w") as f:
        out = csv.writer(f)
        out.writerow(["patch", "R", "G", "B"])
        out.writerows(zip(["dark", "light", "red", "green", "blue", "yellow", "cyan", "skin"], *values.T))
    return values


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder", type=Path, nargs="+")
    for folder in p.parse_args().folder:
        print(colors(folder))
