"""Включаемый демонстратор 3D-пары. Окно и модели существуют только в этом процессе."""
import argparse
from collections import deque
from contextlib import ExitStack, closing
from itertools import islice
import json
import logging
from pathlib import Path
import sys
import time

import cv2
import numpy as np

from geometry3d import Camera
from lift3d import LandmarkDepth
from model import PoseEngine
from orbit3d import Orbit
from pair3d import PairScene
from sources3d import Source, camera_bundles, prefetch_recording, read_rig, recording_bundles
from viewer import TITLE, read_preview


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--video", help="Local recording")
    source.add_argument("--camera", type=int, help="Camera index")
    source.add_argument("--rig", type=Path, help="1–4 calibrated recordings or cameras in a JSON file")
    source.add_argument("--pipe", action="store_true", help="ChatGUI preview, BGR with timestamp and generation")
    parser.add_argument("--views", type=int, choices=range(1, 5), help="Use the first N rig cameras")
    parser.add_argument("--max-skew-ms", type=float, default=12)
    parser.add_argument("--floor-z", type=float, help="Known floor height in calibrated world coordinates (metres)")
    parser.add_argument("--heights", nargs=2, type=float, default=[1.70, 1.70], metavar=("A", "B"))
    parser.add_argument("--profile", choices=["quality", "fast", "compact"],
                        help="Default: compact for four cameras, quality for one recording, fast otherwise")
    parser.add_argument("--models", type=Path, required=True)
    parser.add_argument("--device", default="auto")
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--start", type=float, default=0, help="Recording position in seconds")
    parser.add_argument("--stride", type=int, default=1, help="Process every Nth recorded frame")
    parser.add_argument("--frames", type=int, default=0, help="Stop after N output frames")
    parser.add_argument("--loop", action="store_true", help="Replay recordings continuously")
    parser.add_argument("--jsonl", type=Path, help="Write 3D coordinates to a new file")
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--debug", action="store_true")
    args = parser.parse_args()
    if args.views and not args.rig:
        parser.error("--views requires --rig")
    if args.floor_z is not None and not args.rig:
        parser.error("--floor-z requires --rig with a known camera position")
    if args.stride < 1 or args.frames < 0 or not 0 <= args.start < np.inf or not 0 <= args.max_skew_ms <= 1000:
        parser.error("Invalid stride, frame count, start position or synchronization tolerance")
    if args.camera is not None and args.camera < 0:
        parser.error("Camera index must be non-negative")
    if args.loop and (args.jsonl or args.headless):
        parser.error("--loop is for interactive playback only")
    return args


def packets(args, sources, live):
    """Отдельная метка поколения гарантирует сброс истории при переключении источника ChatGUI или повторе."""
    if args.pipe:
        while True:
            result = read_preview(not args.headless)
            if result is None:
                return
            image, pts, generation = result
            yield [image], pts, 0, (generation, image.shape)
    else:
        tolerance = args.max_skew_ms / 1000
        generation = 0
        while True:
            batches = camera_bundles(sources, tolerance) if live else recording_bundles(sources, args.start, args.stride, tolerance)
            seen = False
            with closing(batches):
                for images, pts, spread in batches:
                    seen = True
                    yield images, pts, spread, generation
            if not seen:
                raise OSError("No frames at requested start position")
            if not args.loop:
                return
            generation += 1


def run(args, stack):
    cv2.setNumThreads(1)
    sources = read_rig(args.rig, args.views) if args.rig else [Source(args.video if args.video else args.camera)]
    live = args.pipe or isinstance(sources[0].source, int)
    if live and (args.start or args.stride != 1 or args.loop):
        raise ValueError("Live sources do not support --start, --stride or --loop")
    profile = args.profile or ("fast" if live or len(sources) > 1 else "quality")
    if not args.profile and len(sources) == 4:
        profile = "compact"
    primary = "rtmo-s.onnx" if profile == "compact" else "rtmo-l.onnx"
    second = args.models / "yolo26x-pose.onnx" if profile == "quality" else None
    detector = PoseEngine(args.models / primary, args.device, args.cache, second, live=live)
    depth = LandmarkDepth(args.models / "pose-heavy.tflite", args.device, args.cache)
    records = stack.enter_context(args.jsonl.open("x", encoding="utf-8")) if args.jsonl else None
    window = None
    if not args.headless:
        cv2.namedWindow(TITLE, cv2.WINDOW_NORMAL | cv2.WINDOW_GUI_NORMAL)
        stack.callback(cv2.destroyAllWindows)
        cv2.resizeWindow(TITLE, 1280, 720)
        forward = sources[0].camera.R[2] if sources[0].camera else [0, 1, 0]
        window = Orbit(float(np.arctan2(-forward[0], forward[1])))
        cv2.setMouseCallback(TITLE, window.mouse)
    logging.info("3D viewer started, %s profile=%s cameras=%d stride=%d max skew=%.1f ms",
                 "live" if live else "replay", profile, len(sources), args.stride, args.max_skew_ms)
    elapsed = deque(maxlen=2000)
    count = centered = multi = mono = forecast = partial = 0
    worst_skew = 0.0
    scene = generation = None
    previous = None
    start = deadline = time.monotonic()
    stream = stack.enter_context(closing(packets(args, sources, live)))
    if args.frames:
        stream = islice(stream, args.frames)
    if not live and window and len(sources) > 1:
        # ExitStack сначала дождётся декодера, затем закроет генератор с VideoCapture.
        stream = stack.enter_context(closing(prefetch_recording(stream)))

    def report():
        seconds = max(0.001, time.monotonic() - start)
        logging.info("3D frames=%d centered=%d incomplete bundles=%d max skew=%.1f ms multi=%d mono=%d predicted=%d "
                     "compute median/p95=%.2f/%.2f ms wall=%.2f fps", count, centered, partial, worst_skew * 1000,
                     multi, mono, forecast, *np.percentile(elapsed, [50, 95]), count / seconds)

    for images, pts, spread, current in stream:
        image = next(im for im in images if im is not None)
        if generation != current:
            cameras = [src.camera or Camera.approximate(*image.shape[1::-1]) for src in sources]
            scene = PairScene(cameras, detector, depth, args.heights, args.floor_z, compact=profile == "compact")
            generation = current
            previous = None
        before = time.monotonic()
        result = scene.step(images, pts)
        elapsed.append((time.monotonic() - before) * 1000)
        count += 1
        centered += int(result.centered)
        worst_skew = max(worst_skew, spread)
        if result.views.bit_count() < len(sources):
            partial += 1
            if partial == 1 or partial % 150 == 0:
                logging.warning("Partial camera bundle at %.4f s, active mask=%#x incomplete=%d", pts, result.views, partial)
        for pose in result.people.values():
            measured = int(np.count_nonzero(pose.mask & (pose.mask - 1)))
            multi += measured
            mono += int(np.count_nonzero(pose.mask)) - measured
            forecast += int(np.count_nonzero(pose.age_ms))
        if records:
            records.write(json.dumps(result.record(), allow_nan=False, separators=(",", ":")) + "\n")
        if count % 150 == 0:
            report()
        if window:
            step = 0 if live or previous is None else pts - previous
            deadline = max(deadline + step, time.monotonic())
            if not window.show(result, image, elapsed[-1], deadline):
                break
        previous = pts
    if elapsed:
        report()
    logging.info("3D viewer stopped")


if __name__ == "__main__":
    arguments = parse_args()
    logging.basicConfig(level=logging.DEBUG if arguments.debug else logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    try:
        with ExitStack() as resources:
            run(arguments, resources)
    except KeyboardInterrupt:
        logging.info("3D viewer interrupted")
    except Exception:
        logging.exception("3D viewer failed")
        sys.exit(1)
