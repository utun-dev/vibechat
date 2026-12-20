"""Local pose viewer for a video, a camera or a ChatGUI preview pipe."""
import argparse
from collections import deque
from contextlib import ExitStack
import json
import logging
from pathlib import Path
import select
import sys
import time

import cv2
import numpy as np

from model import PoseEngine
from overlay import draw, display_head
from tracker import PairTracker, VISIBLE


TITLE = "Pair pose"
JOINTS = ("shoulder", "elbow", "wrist", "hip", "knee", "ankle")


def pose_record(obs):
    head, measured, age = display_head(obs)
    points = {}
    forecasts = {}
    for i, (x, y, score) in enumerate(obs.points[5:]):
        key = ("left_" if i % 2 == 0 else "right_") + JOINTS[i // 2]
        points[key] = [round(float(v), 3) for v in (x, y, score)] if score >= VISIBLE else None
        if obs.age_ms[i + 5]:
            forecasts[key] = [round(float(x), 3), round(float(y), 3), int(obs.age_ms[i + 5])]
    return {"head": head.tolist() if head is not None else None, "head_observed": measured,
            "head_age_ms": age, "joints": points, "predicted_joints": forecasts}


def read_preview(display):
    """Request exactly one BGR frame. A stalled worker cannot queue up preview frames."""
    stream = sys.stdin.buffer
    sys.stdout.write("ready\n")
    sys.stdout.flush()
    while not select.select([stream], [], [], 0.05)[0]:
        if display and (cv2.waitKey(1) in (27, ord("q")) or cv2.getWindowProperty(TITLE, cv2.WND_PROP_VISIBLE) < 1):
            return None
    header = stream.readline(128)
    if not header:
        return None
    w, h, stride, pts, generation = map(int, header.split())
    if not (0 < w <= 1280 and 0 < h <= 1280 and 3 * w <= stride <= 3 * w + 3):
        raise ValueError(f"Invalid preview frame: {header!r}")
    raw = stream.read(h * stride)
    if len(raw) != h * stride:
        raise EOFError(f"Truncated preview: {len(raw)} of {h * stride} bytes")
    frame = np.frombuffer(raw, np.uint8).reshape(h, stride)[:, :3 * w].reshape(h, w, 3)
    return frame, pts / 1e6, generation


def run(args, resources):
    cv2.setNumThreads(1)
    model = PoseEngine(args.model, args.device, args.cache, args.second_model, live=not args.video, refine_path=args.refine_model)
    tracker = PairTracker(args.motion)
    video = None
    fps = 30.0
    if args.video or args.camera is not None:
        video = cv2.VideoCapture(args.video if args.video else args.camera)
        resources.callback(video.release)
        if not video.isOpened():
            raise OSError(f"Cannot open {args.video or args.camera!r}")
        if args.video:
            fps = video.get(cv2.CAP_PROP_FPS) or fps
        else:
            video.set(cv2.CAP_PROP_BUFFERSIZE, 1)
    index = round(args.start * fps)
    if index and not video.set(cv2.CAP_PROP_POS_FRAMES, index):
        raise OSError(f"Cannot seek to frame {index}")
    records = resources.enter_context(open(args.jsonl, "x", encoding="utf-8")) if args.jsonl else None
    writer = None
    if not args.headless:
        cv2.namedWindow(TITLE, cv2.WINDOW_NORMAL | cv2.WINDOW_GUI_NORMAL)
        cv2.resizeWindow(TITLE, 1000, 562)
        resources.callback(cv2.destroyAllWindows)
    logging.info("Viewer started source=%s fps=%.2f start=%d stride=%d motion=%s fusion=%s refine=%s",
                 args.video or ("pipe" if args.pipe else "camera"), fps, index, args.stride, args.motion, bool(args.second_model), bool(args.refine_model))
    elapsed = deque(maxlen=2000)
    counts = [0, 0, 0]
    predicted = 0
    measured_pairs = 0
    refined = 0
    deadline = time.monotonic()
    previous_source = None
    paused = False
    mode = 1
    while not args.frames or sum(counts) < args.frames:
        if args.pipe:
            packet = read_preview(not args.headless)
            if packet is None:
                break
            image, pts, generation = packet
            source = (generation, image.shape)
            if previous_source != source:
                tracker = PairTracker(args.motion)
                previous_source = source
                logging.info("New preview source %s", source)
        else:
            ok, image = video.read()
            if not ok:
                if not args.video or not sum(counts):
                    raise OSError(f"No image at frame {index}")
                break
            pts = index / fps if args.video else time.monotonic()
            # Пропускаем кадры сразу после выбранного, чтобы перемотка попадала точно на заданный индекс.
            for _ in range(args.stride - 1):
                if not video.grab():
                    break
        start = time.perf_counter()
        obs = tracker.step(image, *model(image), pts)
        output = draw(image, obs, index, mode == 2)
        elapsed.append((time.perf_counter() - start) * 1000)
        counts[len(obs)] += 1
        refined += int(model.refined)
        predicted += sum(np.count_nonzero(o.age_ms[5:]) for o in obs.values())
        measured_pairs += int(len(obs) == 2 and all(np.any(o.points[5:, 2] >= VISIBLE) for o in obs.values()))
        if records:
            record = {"frame": index, "seconds": pts, "width": image.shape[1], "height": image.shape[0],
                      "fused": model.fused, "refined": model.refined,
                      "people": {"AB"[slot]: pose_record(o) for slot, o in obs.items()}}
            records.write(json.dumps(record, allow_nan=False) + "\n")
        if args.output:
            if writer is None:
                writer = cv2.VideoWriter(args.output, cv2.VideoWriter_fourcc(*"mp4v"), fps / args.stride, image.shape[1::-1])
                if not writer.isOpened():
                    raise OSError(f"Cannot create {args.output}")
                resources.callback(writer.release)
            writer.write(output)
        index += args.stride
        if sum(counts) % 150 == 0:
            logging.info("Processed=%d pair measured=%d displayed=%d predicted joints=%d median=%.1f ms",
                         sum(counts), measured_pairs, counts[2], predicted, np.median(elapsed))
        if args.headless:
            continue
        if args.video:
            deadline = max(deadline + args.stride / fps, time.monotonic())
        while True:
            cv2.imshow(TITLE, output if mode else image)
            wait = 30 if paused else max(1, round(1000 * (deadline - time.monotonic())))
            key = cv2.waitKey(wait) & 255
            if key in (27, ord("q")) or cv2.getWindowProperty(TITLE, cv2.WND_PROP_VISIBLE) < 1:
                return
            if key == ord("v"):
                mode = (mode + 1) % 3
                output = draw(image, obs, index - args.stride, mode == 2)
            if key == ord("r"):
                tracker = PairTracker(args.motion)
                logging.info("Manual track reset")
            if args.video:
                if key == 32:
                    paused = not paused
                    deadline = time.monotonic()
                if key in (ord("."), ord("n")):
                    paused = True
                    break
                if key in (ord("a"), ord("d")):
                    last = max(0, int(video.get(cv2.CAP_PROP_FRAME_COUNT)) - 1)
                    index = min(last, max(0, index + round(fps * (5 if key == ord("d") else -5))))
                    if not video.set(cv2.CAP_PROP_POS_FRAMES, index):
                        raise OSError(f"Cannot seek to frame {index}")
                    tracker = PairTracker(args.motion)
                    deadline = time.monotonic()
                    logging.info("Seek to frame %d", index)
                    break
            if not paused:
                break
    if elapsed:
        latency = np.array(elapsed)
        if len(latency) > 20:
            latency = latency[10:]
        logging.info("Frames=%d empty=%d single=%d pair=%d process_ms median=%.2f p95=%.2f mean=%.2f",
                     sum(counts), *counts, *np.percentile(latency, [50, 95]), latency.mean())
        logging.info("Pairs with observations=%d predicted joints=%d skipped second pass=%d", measured_pairs, predicted, model.skipped)
        if model.refiner:
            logging.info("RTMPose-X refined frames=%d skipped after full detection=%d", refined, model.skipped_refine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--video")
    source.add_argument("--camera", type=int)
    source.add_argument("--pipe", action="store_true")
    parser.add_argument("--model", type=Path, required=True)
    parser.add_argument("--second-model", type=Path, help="Combine a second full-frame pose detector with the first")
    parser.add_argument("--refine-model", type=Path, help="Refine two foreground poses with RTMPose-X 384x288")
    parser.add_argument("--motion", choices=("raw", "smooth", "predict"), default="smooth", help="Temporal filter and short occlusion forecasts")
    parser.add_argument("--stride", type=int, choices=(1, 2, 3), default=1, help="Process every Nth video frame at source speed")
    parser.add_argument("--device", default="auto", help="auto, GPU.1, GPU.0, CPU or ort")
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--start", type=float, default=0, help="Video offset in seconds")
    parser.add_argument("--frames", type=int, default=0)
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--output", help="New MP4 file for offline export")
    parser.add_argument("--jsonl", help="New file with joint coordinates per frame")
    args = parser.parse_args()
    if args.frames < 0 or args.start < 0 or (args.start and not args.video):
        parser.error("Use non-negative frame counts and offsets, offsets only with --video")
    if args.stride != 1 and not args.video:
        parser.error("--stride is for files only. Live preview requests frames when ready")
    if args.output and (not args.video or not args.headless or Path(args.output).exists()):
        parser.error("--output requires --headless, --video and a new filename")
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    try:
        with ExitStack() as resources:
            run(args, resources)
    except Exception:
        logging.exception("Pose viewer failed")
        return 1
    finally:
        logging.info("Pose viewer stopped")
    return 0


if __name__ == "__main__":
    sys.exit(main())
