"""Вход 3D-трекера. Время в секундах захвата, offset_ms прибавляется к метке своей камеры."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from dataclasses import dataclass
import json
import logging
import math
from pathlib import Path
import threading
import time

import cv2

from geometry3d import Camera


@dataclass
class Source:
    source: str | int
    camera: Camera | None = None
    offset: float = 0


def read_rig(path, count=None):
    """JSON со статической калибровкой. Пути к файлам задаются относительно JSON, целое число — локальная камера."""
    path = Path(path)
    entries = json.loads(path.read_text(encoding="utf-8"))["cameras"]
    if not 1 <= len(entries) <= 4 or (count is not None and not 1 <= count <= len(entries)):
        raise ValueError(f"{path}: expected 1–4 cameras, requested {count} of {len(entries)}")
    sources = []
    for cfg in entries[:count]:
        src = cfg["source"]
        if isinstance(src, str):
            src = str((path.parent / src).resolve())
        elif type(src) is not int or src < 0:
            raise ValueError(f"Invalid source {src!r}")
        offset = float(cfg.get("offset_ms", 0)) * 0.001
        if not math.isfinite(offset):
            raise ValueError("Non-finite camera time offset")
        cam = Camera(**{k: cfg[k] for k in ("size", "K", "dist", "R", "center")})
        sources.append(Source(src, cam, offset))
    if len({s.source for s in sources}) != len(sources) or len({type(s.source) for s in sources}) != 1:
        raise ValueError("A rig requires distinct recordings or distinct camera indices")
    logging.info("Loaded %d calibrated sources from %s", len(sources), path)
    return sources


def synchronized(samples, tolerance):
    """Оставить самую большую группу без превышения полного разброса времён, при равенстве выбрать более свежую."""
    times = sorted((value[0], i) for i, value in enumerate(samples) if value is not None)
    if not times:
        raise ValueError("Empty frame bundle")
    spans = [[(t, i) for t, i in times if end - tolerance - 1e-8 <= t <= end] for end, _ in times]
    best = max(spans, key=lambda span: (len(span), span[-1][0]))
    images = [None] * len(samples)
    for _, i in best:
        images[i] = samples[i][1]
    if len(best) < len(times):
        logging.debug("Camera times %s outside %.1f ms span, retained %s", times, tolerance * 1000, best)
    return images, best[-1][0], best[-1][0] - best[0][0]


def open_sources(sources, stack):
    captures = []
    for spec in sources:
        capture = cv2.VideoCapture(spec.source)
        stack.callback(capture.release)
        if not capture.isOpened():
            raise OSError(f"Cannot open {spec.source!r}")
        if isinstance(spec.source, int):
            if not capture.set(cv2.CAP_PROP_BUFFERSIZE, 1):
                logging.warning("Camera %d driver did not accept a single frame buffer", spec.source)
            if spec.camera:
                for prop, value in zip((cv2.CAP_PROP_FRAME_WIDTH, cv2.CAP_PROP_FRAME_HEIGHT), spec.camera.size):
                    if not capture.set(prop, value):
                        logging.warning("Camera %d rejected size property %d=%d, checking actual frame", spec.source, prop, value)
        logging.info("Opened %s %dx%d %.3f Hz offset=%+.2f ms", spec.source, capture.get(cv2.CAP_PROP_FRAME_WIDTH),
                     capture.get(cv2.CAP_PROP_FRAME_HEIGHT), capture.get(cv2.CAP_PROP_FPS), spec.offset * 1000)
        captures.append(capture)
    return captures


class Recording:
    """Сохраняем ближайший ещё не использованный кадр. Пропущенные кадры не конвертируем в BGR."""

    def __init__(self, cap, spec, start):
        self.cap = cap
        self.spec = spec
        self.fps = cap.get(cv2.CAP_PROP_FPS)
        if not math.isfinite(self.fps) or self.fps <= 0:
            raise ValueError(f"No valid recording frame rate for {spec.source}")
        self.index = max(0, round((start - spec.offset) * self.fps))
        if self.index and not cap.set(cv2.CAP_PROP_POS_FRAMES, self.index):
            raise OSError(f"Cannot seek {spec.source} to frame {self.index}")
        self.pts = None
        self.ended = False

    def advance(self):
        if self.ended:
            return False
        if not self.cap.grab():
            self.ended = True
            logging.info("End of recording %s at frame %d", self.spec.source, self.index)
            return False
        stamp = self.cap.get(cv2.CAP_PROP_POS_MSEC) / 1000
        if not math.isfinite(stamp) or (stamp <= 0 and self.index > 0):
            logging.debug("Using frame clock for %s at frame %d", self.spec.source, self.index)
            stamp = self.index / self.fps
        self.pts = stamp + self.spec.offset
        self.index += 1
        return True

    def sample(self, target, tolerance):
        # Идём по меткам времени записи, даже если у камер разные частоты кадров.
        lower = target - min(0.5 / self.fps, tolerance) - 1e-8
        while self.pts is None or self.pts < lower:
            if not self.advance():
                return None
        if self.pts > target + tolerance + 1e-8:
            return None
        ok, image = self.cap.retrieve()
        if not ok:
            raise OSError(f"Cannot decode {self.spec.source} at {self.pts:.4f} s")
        sample = self.pts, image
        self.pts = None
        return sample


def recording_bundles(sources, start, stride, tolerance):
    """Часы первой записи задают темп. Если другая закончилась раньше, остаются доступные камеры."""
    with ExitStack() as stack:
        tracks = [Recording(cap, s, start) for cap, s in zip(open_sources(sources, stack), sources)]
        main = tracks[0]
        while main.advance():
            target = main.pts
            samples = [track.sample(target, tolerance) for track in tracks]
            images, _, spread = synchronized(samples, tolerance)
            yield images, target, spread
            for _ in range(stride - 1):
                if not main.advance():
                    return


def prefetch_recording(stream):
    """Декодировать ровно один следующий пакет параллельно с расчётом. Закрывать stream после выхода из этого генератора."""
    with ThreadPoolExecutor(max_workers=1, thread_name_prefix="pose-decode") as decoder:
        pending = decoder.submit(next, stream, None)
        while True:
            packet = pending.result()
            if packet is None:
                return
            pending = decoder.submit(next, stream, None)
            yield packet


def camera_bundles(sources, tolerance):
    """Для каждой живой камеры только последний кадр. Время приёма на хосте приблизительно, синхрозатвор оно не заменяет."""
    latest = [None] * len(sources)
    errors = []
    changed = threading.Condition()
    stopped = threading.Event()
    last_pts = -math.inf

    def capture(index, cap):
        try:
            while not stopped.is_set():
                if not cap.grab():
                    raise OSError(f"Camera {sources[index].source} grab failed")
                pts = time.monotonic() + sources[index].offset
                ok, image = cap.retrieve()
                if not ok:
                    raise OSError(f"Camera {sources[index].source} decode failed")
                with changed:
                    # Отрицательная поправка времени или медленное декодирование не должны отматывать историю трекера.
                    if pts <= last_pts:
                        logging.debug("Dropped late camera %d frame at %.4f s, already processed %.4f s", index + 1, pts, last_pts)
                        continue
                    latest[index] = (pts, image)
                    changed.notify()
        except (OSError, cv2.error) as error:
            logging.error("Camera %d stopped: %s", index + 1, error)
            with changed:
                latest[index] = None
                errors.append(error)
                changed.notify()

    with ExitStack() as stack:
        caps = open_sources(sources, stack)
        workers = [threading.Thread(target=capture, args=(i, cap), daemon=True) for i, cap in enumerate(caps)]
        for worker in workers:
            worker.start()
        try:
            while True:
                with changed:
                    # Даём другим камерам закончить захват, срок ожидания ограничен одним интервалом допуска.
                    changed.wait_for(lambda: any(latest) or len(errors) == len(workers), 3)
                    if len(errors) == len(workers):
                        raise OSError(f"All camera readers failed: {errors}")
                    if not any(latest):
                        raise OSError(f"No camera frames in 3 seconds, failures: {errors}")
                    changed.wait_for(lambda: sum(x is not None for x in latest) + len(errors) == len(workers), tolerance)
                    if not any(latest):
                        continue
                    images, last_pts, spread = synchronized(latest, tolerance)
                    latest[:] = [None] * len(sources)
                yield images, last_pts, spread
        finally:
            stopped.set()
            for worker in workers:
                worker.join()
            logging.info("Stopped %d camera readers", len(workers))
