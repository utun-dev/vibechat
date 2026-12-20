"""Reproduce the local latency comparison on consecutive decoded frames."""
import argparse
import csv
import logging
import sys
import time
from pathlib import Path

import cv2
import numpy as np

from model import PoseEngine
from overlay import draw
from tracker import PairTracker, VISIBLE


def measure(model, video, start, frames, stride, motion):
    source = cv2.VideoCapture(video)
    tracker = PairTracker(motion)
    latency = []
    counts = [0, 0, 0]
    joints = np.zeros(3, dtype=int)
    try:
        fps = source.get(cv2.CAP_PROP_FPS)
        if not source.isOpened() or not fps or not source.set(cv2.CAP_PROP_POS_FRAMES, round(fps * start)):
            raise OSError(f"Cannot open or seek {video}")
        for i in range(frames):
            ok, image = source.read()
            if not ok:
                raise EOFError(f"Missing frame {i} after {start}s")
            if i == 0:
                for _ in range(10):
                    model(image)
            begin = time.perf_counter_ns()
            people = tracker.step(image, *model(image), start + i * stride / fps)
            draw(image, people, i * stride)
            latency.append((time.perf_counter_ns() - begin) / 1e6)
            counts[len(people)] += 1
            for obs in people.values():
                visible = obs.points[:, 2] >= VISIBLE
                joints += [visible[5:].sum(), visible[9:11].sum(), visible[15:17].sum()]
            for _ in range(stride - 1):
                if not source.grab():
                    break
    finally:
        source.release()
    return [*np.percentile(latency, [50, 95]), np.mean(latency), *counts, *joints]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("video")
    parser.add_argument("models", nargs="+", type=Path)
    parser.add_argument("--devices", nargs="+", default=["auto"])
    parser.add_argument("--second-model", type=Path, help="Fuse this model with each primary")
    parser.add_argument("--refine-model", type=Path, help="Refine two foreground poses with RTMPose-X 384x288")
    parser.add_argument("--stride", type=int, choices=(1, 2, 3), default=1)
    parser.add_argument("--motion", choices=("raw", "smooth", "predict"), default="smooth")
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--start", default=0.0, type=float)
    parser.add_argument("--frames", default=150, type=int)
    args = parser.parse_args()
    if args.frames < 1 or args.start < 0:
        parser.error("Use a positive frame count and non-negative start time")
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    cv2.setNumThreads(1)
    output = csv.writer(sys.stdout)
    output.writerow(["model", "device", "start_s", "stride", "motion", "frames", "p50_ms", "p95_ms", "mean_ms",
                     "empty", "single", "displayed_pair", "joint_count", "wrist_count", "ankle_count"])
    for device in args.devices:
        for path in args.models:
            engine = PoseEngine(path, device, args.cache, args.second_model, refine_path=args.refine_model)
            stats = measure(engine, args.video, args.start, args.frames, args.stride, args.motion)
            name = "+".join(model.stem for model in (path, args.second_model, args.refine_model) if model)
            output.writerow([name, engine.primary.device, args.start, args.stride, args.motion, args.frames, *[round(v, 2) for v in stats]])
            sys.stdout.flush()
            del engine
