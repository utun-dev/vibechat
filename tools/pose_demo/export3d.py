"""Собрать автономную вращаемую сцену из JSONL просмотрщика и местного видео. Изображения никуда не передаются."""
import argparse
import base64
import json
import logging
import math
from pathlib import Path
import subprocess
import tempfile

import cv2
import numpy as np

from geometry3d import Camera, JOINTS
from sources3d import read_rig


def compact(pose, origin=None, cameras=()):
    if pose is None:
        return None
    # Проекция готовой 3D-позы для визуальной проверки даже по ракурсу, не участвовавшему в расчёте.
    projections = []
    if cameras:
        xyz = np.array([p if p is not None else [np.nan] * 3 for p in pose["xyz"]]) + origin
        for cam in cameras:
            projections.append(cam.project(xyz) / cam.size)
    points = []
    for i, (p, mask, age) in enumerate(zip(pose["xyz"], pose["mask"], pose["age_ms"], strict=True)):
        if p is None:
            points.append(None)
        else:
            item = [*(round(x, 4) for x in p), -age if age else mask.bit_count()]
            for uv in projections:
                item.extend([round(x * 10000) for x in uv[i]] if np.isfinite(uv[i]).all() else [None, None])
            points.append(item)
    return points


def load_track(path, cameras):
    frames = []
    views = 0
    floor_z = None
    with Path(path).open(encoding="utf-8") as src:
        for line in src:
            r = json.loads(line)
            t = round(r["seconds"], 6)
            if tuple(r["joints"]) != JOINTS or (frames and t <= frames[-1][0]):
                raise ValueError(f"{path}: invalid joint order or time {t} at record {len(frames) + 1}")
            if frames and r.get("floor_z") != floor_z:
                raise ValueError(f"{path}: floor height changed during the recording")
            floor_z = r.get("floor_z")
            floor = None if floor_z is None else round(floor_z - r["origin"][2], 4)
            a, b = [compact(r["people"].get(s), r["origin"], cameras) for s in "AB"]
            frames.append([t, int(r["centered"]), a, b, r["views"], floor])
            views |= r["views"]
    if not frames:
        raise ValueError(f"No 3D frames in {path}")
    end = frames[-1][0] + (frames[-1][0] - frames[-2][0] if len(frames) > 1 else 1 / 30)
    logging.info("Loaded %s frames=%d cameras=%d interval=%.3f..%.3f s", path, len(frames), views.bit_count(), frames[0][0], end)
    return dict(views=views.bit_count(), frames=frames, end=end, floor=floor_z is not None and views.bit_count() == 1)


def webm(path):
    """WebM встраивается как есть. Для остальных форматов FFmpeg создаёт перематываемый файл с ключевыми кадрами."""
    path = Path(path)
    if path.suffix.lower() == ".webm":
        return base64.b64encode(path.read_bytes()).decode("ascii")
    parent = Path.home() / "codex-tmp"
    parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pair3d-", dir=parent) as work:
        result = Path(work) / "preview.webm"
        logging.info("Encoding local video %s", path)
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-i", str(path), "-map", "0:v:0", "-map", "0:a:0?",
                        "-vf", "setpts=PTS-STARTPTS,scale=512:600:force_original_aspect_ratio=decrease:force_divisible_by=2",
                        "-c:v", "libvpx-vp9", "-b:v", "530k", "-crf", "37", "-g", "30", "-row-mt", "1",
                        "-speed", "5", "-pix_fmt", "yuv420p", "-c:a", "libopus", "-b:a", "64k", "-shortest", str(result)], check=True)
        return webm(result)


def make_clip(title, videos, poses, rig=None, start=None, speed=1, marks=(), credit="", audio=True):
    """Все варианты числа камер относятся к одной временной шкале. Ракурс плеера выбирается независимо."""
    if not 1 <= len(videos) <= 4 or (rig and len(rig) != len(videos)):
        raise ValueError("Expected one video per reference camera")
    if rig:
        cameras = [src.camera for src in rig]
    else:
        video = cv2.VideoCapture(str(videos[0]))
        try:
            if not video.isOpened():
                raise OSError(f"Cannot open reference video {videos[0]}")
            cameras = [Camera.approximate(video.get(cv2.CAP_PROP_FRAME_WIDTH), video.get(cv2.CAP_PROP_FRAME_HEIGHT))]
        finally:
            video.release()
    tracks = sorted((load_track(p, cameras) for p in poses), key=lambda t: (t["views"], t["floor"]))
    modes = {(t["views"], t["floor"]) for t in tracks}
    if len(modes) != len(tracks) or not all(1 <= n <= len(cameras) for n, _ in modes):
        raise ValueError(f"Expected distinct camera counts or floor options for {len(cameras)} cameras, got {modes}")
    forward = rig[0].camera.R[2] if rig else [0, 1, 0]
    offsets = [s.offset for s in rig] if rig else [0] * len(videos)
    start = tracks[-1]["frames"][0][0] if start is None else start
    return dict(title=title, front=math.atan2(-forward[0], forward[1]), start=start, speed=speed, marks=marks, credit=credit,
                audio=audio, offsets=offsets, videos=[webm(src) for src in videos], tracks=tracks)


def export(path, clips):
    directory = Path(__file__).parent
    template = (directory / "scene.html").read_text(encoding="utf-8")
    script = (directory / "scene.js").read_text(encoding="utf-8")
    data = json.dumps(clips, ensure_ascii=False, allow_nan=False, separators=(",", ":")).replace("<", "\\u003c")
    html = template.replace("__SCENE_JS__", script).replace("__POSE_DATA__", data)
    with Path(path).open("x", encoding="utf-8") as dest:
        dest.write(html)
    logging.info("Standalone scene %s, %d recordings, %.1f MiB", path, len(clips), Path(path).stat().st_size / 2**20)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--video", type=Path)
    source.add_argument("--rig", type=Path)
    parser.add_argument("--poses", type=Path, required=True, nargs="+")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--start", type=float)
    args = parser.parse_args()
    rig = read_rig(args.rig) if args.rig else None
    videos = [s.source for s in rig] if rig else [args.video]
    if any(isinstance(v, int) for v in videos):
        parser.error("HTML export requires recordings")
    export(args.output, [make_clip("Запись", videos, args.poses, rig, args.start)])


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    try:
        main()
    except Exception:
        logging.exception("3D scene export failed")
        raise SystemExit(1)
