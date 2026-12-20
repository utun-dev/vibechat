"""Single-frame, multi-person COCO pose inference. Coordinates refer to the unpadded image."""
from functools import cache
import logging
import time

import cv2
import numpy as np


@cache
def openvino_runtime(device):
    """Один Core на выбранное устройство в процессе просмотрщика. Другие плагины для поиска Arc не нужны."""
    import openvino as ov

    core = ov.Core()
    if device == "auto":
        device = "CPU"
        try:
            for index in core.get_property("GPU", "AVAILABLE_DEVICES"):
                name = f"GPU.{index}"
                if "Arc" in core.get_property(name, "FULL_DEVICE_NAME"):
                    device = name
                    break
        except RuntimeError as error:
            logging.warning("GPU discovery failed, using CPU: %s", error)
        logging.info("OpenVINO auto selected %s", device)
    return core, device


class PoseNetwork:
    """Общие настройки исполнения для всего кадра и для пары вырезок."""

    def __init__(self, path, device, cache, shape):
        if device == "ort":
            import onnxruntime as ort
            options = ort.SessionOptions()
            options.intra_op_num_threads = 6
            session = ort.InferenceSession(str(path), options, providers=["CPUExecutionProvider"])
            name = session.get_inputs()[0].name
            outputs = [port.name for port in session.get_outputs()]
            self.run = lambda blob: session.run(None, {name: blob})
            self.device = "ORT CPU"
        else:
            core, device = openvino_runtime(device)
            model = core.read_model(str(path))
            model.reshape(shape)
            outputs = [port.any_name for port in model.outputs]
            options = {"PERFORMANCE_HINT": "LATENCY"}
            if cache:
                options["CACHE_DIR"] = str(cache)
            if device == "CPU":
                options["INFERENCE_NUM_THREADS"] = 6
            else:
                options["INFERENCE_PRECISION_HINT"] = "f16"
            logging.info("Compiling %s for %s", path, core.get_property(device, "FULL_DEVICE_NAME"))
            request = core.compile_model(model, device, options).create_infer_request()
            self.run = lambda blob: list(request.infer(blob, share_inputs=True).values())
            self.device = device
        self.outputs = outputs
        logging.info("Pose model ready: %s on %s, input=%s outputs=%s", path, self.device, shape, outputs)


class PoseModel(PoseNetwork):
    def __init__(self, path, device="auto", cache=None):
        super().__init__(path, device, cache, [1, 3, 640, 640])
        if self.outputs not in (["dets", "keypoints"], ["logits"]):
            raise ValueError(f"Unknown pose export {path}, output names: {self.outputs}")
        self.rtmo = self.outputs == ["dets", "keypoints"]

    def __call__(self, image):
        h, w = image.shape[:2]
        scale = 640 / max(h, w)
        rw, rh = max(1, round(w * scale)), max(1, round(h * scale))
        x, y = (0, 0) if self.rtmo else ((640 - rw) // 2, (640 - rh) // 2)
        canvas = np.full((640, 640, 3), 114, np.uint8)
        cv2.resize(image, (rw, rh), dst=canvas[y:y + rh, x:x + rw])
        out = self.run(cv2.dnn.blobFromImage(canvas, 1 if self.rtmo else 1 / 255, swapRB=not self.rtmo))
        if self.rtmo:
            boxes, joints = out[0][0], out[1][0]
            keep = boxes[:, 4] >= 0.22
            boxes, joints = boxes[keep], joints[keep]
        else:
            rows = out[0][0]
            rows = rows[rows[:, 4] >= 0.22]
            boxes = rows[:, :5].copy()
            boxes[:, :4] *= 640
            # The onnx-community export divides ALL 51 values by 640, including visibility.
            joints = rows[:, 6:].reshape(-1, 17, 3) * 640
        boxes[:, :4] -= (x, y, x, y)
        boxes[:, :4] /= scale
        joints[:, :, :2] -= (x, y)
        joints[:, :, :2] /= scale
        outside = (joints[:, :, 0] < 0) | (joints[:, :, 0] >= w) | (joints[:, :, 1] < 0) | (joints[:, :, 1] >= h)
        joints[outside, 2] = 0
        return boxes, joints


class PoseRefiner(PoseNetwork):
    """RTMPose-X уточняет две фигуры из исходного кадра одним пакетом. При несогласии оставляем исходный сустав."""

    def __init__(self, path, device, cache):
        super().__init__(path, device, cache, [2, 3, 384, 288])
        if self.outputs != ["simcc_x", "simcc_y"]:
            raise ValueError(f"Expected RTMPose-X SimCC export {path}, output names: {self.outputs}")
        self.batch = np.empty((2, 3, 384, 288), np.float32)
        self.mean = np.array([123.675, 116.28, 103.53], np.float32)[:, None, None]
        self.inv_std = 1 / np.array([58.395, 57.12, 57.375], np.float32)[:, None, None]

    def __call__(self, image, boxes, points):
        if not len(boxes):
            return boxes, points
        height = boxes[:, 3] - boxes[:, 1]
        rank = height * (0.45 + boxes[:, 4]) * (0.7 + 0.3 * points[:, [5, 6, 11, 12], 2].mean(1))
        idx = np.argsort(-rank)[:2]
        sizes = boxes[idx, 2:4] - boxes[idx, :2]
        # Квадратные пиксели, пропорции входа 3:4 и запас 25% вокруг фигуры.
        wh = np.maximum(sizes[:, 0:1] / 0.75, sizes[:, 1:2]) * np.array([0.75, 1], np.float32) * 1.25
        origin = boxes[idx, :2] + 0.5 * sizes - wh / 2
        step = wh / np.array([288, 384], np.float32)
        if len(idx) == 1:
            self.batch[1].fill(0)
        for k, (dx, dy) in enumerate(step):
            transform = np.array([[dx, 0, origin[k, 0]], [0, dy, origin[k, 1]]], np.float32)
            crop = cv2.warpAffine(image, transform, (288, 384), flags=cv2.INTER_LINEAR | cv2.WARP_INVERSE_MAP)
            self.batch[k] = cv2.cvtColor(crop, cv2.COLOR_BGR2RGB).transpose(2, 0, 1)
        self.batch -= self.mean
        self.batch *= self.inv_std
        x, y = self.run(self.batch)
        if x.shape != (2, 17, 576) or y.shape != (2, 17, 768):
            raise ValueError(f"Unexpected RTMPose-X output sizes: {x.shape}, {y.shape}")
        # Экспорт SimCC даёт два отсчёта на пиксель. Пик распределения иногда больше единицы.
        xy = np.stack((x.argmax(2), y.argmax(2)), axis=2)[:len(idx)]
        xy = (xy / 2 * step[:, None] + origin[:, None]).astype(np.float32)
        scores = np.minimum(x.max(2), y.max(2))[:len(idx)].clip(0, 1)
        distance = np.linalg.norm(xy - points[idx, :, :2], axis=2)
        inside = ((xy >= 0) & (xy < image.shape[1::-1])).all(2)
        keep = inside & (scores > 0.37) & (distance < 0.095 * height[idx, None])
        person, joint = np.nonzero(keep)
        result = points.copy()
        result[idx[person], joint, :2] = xy[person, joint]
        result[idx[person], joint, 2] = np.maximum(scores[person, joint], points[idx[person], joint, 2])
        logging.debug("RTMPose-X crops=%d accepted=%d", len(idx), len(joint))
        return boxes, result


def combine_poses(primary, secondary):
    """Сопоставить позы двух сетей в координатах одного кадра, до назначения постоянных ID."""
    boxes, points = primary
    other_boxes, other = secondary
    if not len(points):
        return secondary
    if not len(other):
        return primary

    # При объятии рамки совпадают. Для каждой пары сравниваем сами суставы относительно роста.
    h = boxes[:, 3] - boxes[:, 1]
    h2 = other_boxes[:, 3] - other_boxes[:, 1]
    scale = np.maximum(1, (h[:, None] + h2) / 2)
    distance = np.linalg.norm(points[:, None, :, :2] - other[None, :, :, :2], axis=-1)
    weights = 0.08 + np.minimum(points[:, None, :, 2], other[None, :, :, 2])
    cost = ((distance * weights).sum(2) / weights.sum(2) + 0.08 * abs(h[:, None] - h2)) / scale
    used = set()
    taken = set()
    merged_boxes = boxes.copy()
    merged = points.copy()
    for flat in np.argsort(cost, axis=None):
        i, k = divmod(flat, len(other))
        if cost[i, k] > 0.15:
            break
        if i in used or k in taken:
            continue
        used.add(i)
        taken.add(k)
        merged_boxes[i, 4] = max(boxes[i, 4], other_boxes[k, 4])
        a, b = points[i], other[k]
        # Усреднять можно только близкие оценки. При разногласии не рисуем сустав между двумя людьми.
        delta = distance[i, k] / scale[i, k]
        agree = delta < 0.10
        prefer_b = (b[:, 2] > a[:, 2] + 0.18) & (delta < 0.20)
        fraction = b[:, 2] / np.maximum(0.05, a[:, 2] + b[:, 2])
        w = np.where(agree, fraction, prefer_b)[:, None]
        merged[i, :, :2] = a[:, :2] * (1 - w) + b[:, :2] * w
        merged[i, :, 2] = np.where(agree | prefer_b, np.maximum(a[:, 2], b[:, 2]), a[:, 2])

    extra = [k for k in range(len(other)) if k not in taken and cost[:, k].min() > 0.11 and other_boxes[k, 4] > 0.40]
    logging.debug("Pose fusion primary=%d secondary=%d matched=%d additional=%d", len(points), len(other), len(used), len(extra))
    merged_boxes = np.concatenate((merged_boxes, other_boxes[extra]))
    merged = np.concatenate((merged, other[extra]))
    order = np.argsort(-merged_boxes[:, 4])
    return merged_boxes[order], merged[order]


class PoseEngine:
    """Второй проход уточняет позу на том же кадре. В прямом эфире оставляем запас на показ и передачу."""

    def __init__(self, path, device, cache_dir, second_path=None, live=False, refine_path=None):
        self.primary = PoseModel(path, device, cache_dir)
        self.secondary = PoseModel(second_path, device, cache_dir) if second_path else None
        self.refiner = PoseRefiner(refine_path, device, cache_dir) if refine_path else None
        self.live = live
        self.skipped = 0
        self.fused = False
        self.refined = False
        self.skipped_refine = 0

    def __call__(self, image):
        start = time.perf_counter()
        poses = self.primary(image)
        self.refined = False
        # На Arc для YOLO26x нужно около 1,3 времени RTMO-l. Остаток из 100 мс нужен для трекера, IPC и окна.
        if self.secondary:
            elapsed = time.perf_counter() - start
            self.fused = not self.live or elapsed < 0.033
            if not self.fused:
                self.skipped += 1
                if self.skipped == 1 or self.skipped % 150 == 0:
                    logging.warning("Live primary took %.1f ms, using its pose only. Skipped second pass on %d frames",
                                    elapsed * 1000, self.skipped)
                return poses
            poses = combine_poses(poses, self.secondary(image))
        if self.refiner and len(poses[0]):
            elapsed = time.perf_counter() - start
            self.refined = not self.live or elapsed < 0.060
            if self.refined:
                return self.refiner(image, *poses)
            self.skipped_refine += 1
            if self.skipped_refine == 1 or self.skipped_refine % 150 == 0:
                logging.warning("Full frame took %.1f ms, skipped RTMPose-X on %d frames", elapsed * 1000, self.skipped_refine)
        return poses


def detect_views(engine, images, compact=False):
    """Вернуть по набору 2D-точек на камеру. В компактном режиме два широких или высоких кадра делят вход 640×640."""
    if not compact:
        return [engine(image) if image is not None else None for image in images]
    output = [None] * len(images)
    groups = [[], []]
    for i, image in enumerate(images):
        if image is None:
            continue
        h, w = image.shape[:2]
        if max(w, h) < 1.5 * min(w, h):
            output[i] = engine(image)
        else:
            groups[int(h > w)].append(i)
    for tall, indices in enumerate(groups):
        if len(indices) % 2:
            i = indices.pop()
            output[i] = engine(images[i])
        for first in range(0, len(indices), 2):
            pair = indices[first:first + 2]
            canvas = np.full((640, 640, 3), 114, np.uint8)
            transforms = []
            # Между полями оставляем 16 пикселей. Начало и масштаб каждого ракурса независимы.
            for n, i in enumerate(pair):
                h, w = images[i].shape[:2]
                scale = min(640 / max(w, h), 312 / min(w, h))
                rw, rh = max(1, round(w * scale)), max(1, round(h * scale))
                x = n * 328 if tall else (640 - rw) // 2
                y = (640 - rh) // 2 if tall else n * 328
                cv2.resize(images[i], (rw, rh), dst=canvas[y:y + rh, x:x + rw])
                transforms.append((x, y, rw, rh, rw / w, rh / h))
            boxes, joints = engine(canvas)
            centers = (boxes[:, :2] + boxes[:, 2:4]) / 2
            for i, (x, y, rw, rh, sx, sy) in zip(pair, transforms):
                keep = ((centers >= [x, y]) & (centers < [x + rw, y + rh])).all(1)
                b, p = boxes[keep], joints[keep]
                b[:, :4] = (b[:, :4] - [x, y, x, y]) / [sx, sy, sx, sy]
                p[:, :, :2] = (p[:, :, :2] - [x, y]) / [sx, sy]
                outside = ((p[:, :, :2] < 0) | (p[:, :, :2] >= images[i].shape[1::-1])).any(2)
                p[outside, 2] = 0
                output[i] = b, p
            logging.debug("Paired camera inference %d/%d detections=%d/%d", pair[0] + 1, pair[1] + 1,
                          len(output[pair[0]][0]), len(output[pair[1]][0]))
    return output
