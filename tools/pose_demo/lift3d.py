"""Восстановление глубины из одной камеры. MediaPipe даёт позу относительно таза, общую сцену строим по лучам."""
import logging

import cv2
import numpy as np

from geometry3d import COUNT, HIPS, TORSO
from model import openvino_runtime


# Сначала левый и правый ориентиры головы, затем те же 12 суставов, что в geometry3d.JOINTS.
LANDMARKS = [7, 8, 11, 12, 13, 14, 15, 16, 23, 24, 25, 26, 27, 28]
# Длинные кости меньше зависят от ошибки в несколько пикселей. Пропорции для условного роста 1,70 м.
START = np.array([1, 2, 7, 8, 9, 10])
END = np.array([7, 8, 9, 10, 11, 12])
LENGTH = np.array([0.50, 0.50, 0.42, 0.42, 0.40, 0.40])


class LandmarkDepth:
    """Pose Landmarker Heavy без отдельного поиска человека, сегментации и мимики."""

    def __init__(self, path, device, cache):
        import openvino as ov

        core, device = openvino_runtime(device)
        model = core.read_model(str(path))
        sizes = [tuple(o.shape) for o in model.outputs]
        if sizes != [(1, 195), (1, 1), (1, 256, 256, 1), (1, 64, 64, 39), (1, 117)]:
            raise ValueError(f"Unexpected Pose Landmarker outputs {sizes}")
        model = ov.Model([model.outputs[i] for i in (0, 1, 4)], model.get_parameters())
        options = {"PERFORMANCE_HINT": "LATENCY"}
        if cache:
            options["CACHE_DIR"] = str(cache)
        if device == "CPU":
            options["INFERENCE_NUM_THREADS"] = 6
        else:
            options["INFERENCE_PRECISION_HINT"] = "f16"
        logging.info("Compiling single-view depth model %s on %s", path, device)
        self.request = core.compile_model(model, device, options).create_infer_request()

    def __call__(self, image, sight):
        """Сориентировать вырезку по корпусу. Вернуть глубины в метрах, пиксели и надёжность всех 13 точек."""
        obs = sight.obs
        p = obs.points
        center = p[11:13, :2].mean(0)
        x, y = center - p[5:7, :2].mean(0)
        length = np.hypot(x, y)
        basis = np.array([[y, x], [-x, y]]) / length if length > 1 else np.eye(2)
        extent = np.linalg.norm(sight.uv[sight.conf > 0] - center, axis=1).max(initial=0)
        side = np.clip(extent * 2.5, obs.scale * 1.05, obs.scale * 1.6)
        transform = np.column_stack((basis * (side / 256), center - basis.sum(1) * side * 0.5))
        crop = cv2.warpAffine(image, transform, (256, 256), flags=cv2.WARP_INVERSE_MAP | cv2.INTER_LINEAR)
        rgb = cv2.cvtColor(crop, cv2.COLOR_BGR2RGB).astype(np.float32)[None] / 255
        coords, presence, world = self.request.infer(rgb, share_inputs=True).values()
        points = coords.reshape(-1, 5)[LANDMARKS]
        depth = world.reshape(-1, 3)[LANDMARKS, 2].astype(float)
        points[1] = points[:2].mean(0)
        depth[1] = depth[:2].mean()
        points, depth = points[1:], depth[1:]
        uv = points[:, :2] @ transform[:, :2].T + transform[:, 2]
        visibility = 1 / (1 + np.exp(-points[:, 3:5].clip(-30, 30)))
        # При тесном контакте в вырезку попадает и партнёр. Сверяемся с независимым детектором всего кадра.
        distance = np.linalg.norm(uv - sight.uv, axis=1) / obs.scale
        valid = sight.conf > 0
        error = np.median(distance[valid]) if valid.sum() >= 4 else 1.0
        trust = float(presence.item()) * np.clip((0.15 - error) / 0.10, 0, 1)
        logging.debug("Depth crop scale=%.1f median disagreement=%.3f trust=%.2f", side, error, trust)
        return depth - depth[HIPS].mean(), uv, visibility.prod(axis=1) * trust, trust


def root_depth(sight, dz, scale):
    """Решить |ray1·(d+z1) − ray2·(d+z2)| = длина для нескольких сегментов и взять медиану."""
    rays = sight.ray
    delta = rays[START] - rays[END]
    offset = rays * dz[:, None]
    diff = offset[START] - offset[END]
    a = (delta ** 2).sum(1)
    b = (delta * diff).sum(1)
    c = (diff ** 2).sum(1) - (LENGTH * scale) ** 2
    disc = b * b - a * c
    depth = (np.sqrt(np.maximum(0, disc)) - b) / np.maximum(1e-8, a)
    ok = (sight.conf[START] * sight.conf[END] > 0) & (disc > 0) & (depth > 0.6)
    return float(np.median(depth[ok])) if ok.any() else 1.70 * scale / sight.angle


def complete_pose(sight, camera_index, estimate, height, xyz, mask, previous, dt):
    """Дополнить только пропуски триангуляции. Один установленный бит означает оценку по одной камере."""
    cam = sight.cam
    dz, uv, confidence, trust = estimate
    scale = height / 1.70
    dz = dz * scale
    prior = None
    if previous is not None and np.isfinite(previous[HIPS]).all():
        old = (previous - cam.center) @ cam.R[2]
        prior = old[HIPS].mean()
        # Не переносим глубину партнёра на этот трек при захвате соседнего человека в вырезке.
        relative = old - prior
        dz = trust * dz + (1 - trust) * np.nan_to_num(relative)
    else:
        dz *= trust
    anchors = [i for i in TORSO if mask[i]]
    if anchors:
        depth = np.median((xyz[anchors] - cam.center) @ cam.R[2] - dz[anchors])
    else:
        depth = root_depth(sight, dz, scale)
        if prior is not None:
            # Глубина от масштаба шумнее поперечного перемещения. Ограничиваем влияние одного неудачного ракурса.
            correction = np.clip(depth - prior, -0.15 * prior, 0.15 * prior)
            depth = prior + correction * (1 - np.exp(-dt / 0.17))
    depth = np.clip(depth, 0.65, 60.0)
    rays = sight.ray.copy()
    missing = (sight.conf == 0) & (mask == 0)
    # Допускаем независимое обнаружение внутри кадра. Предположения за его краем обрабатывает прогноз, а не геометрия.
    visible = missing & (confidence >= 0.45) & ((uv >= 0) & (uv < cam.size)).all(1)
    if visible.any():
        rays[visible] = cam.rays(uv[visible])
    use = ((sight.conf > 0) | visible) & (mask == 0) & (depth + dz > 0.1)
    xyz[use] = cam.center + rays[use] * (depth + dz[use, None])
    mask[use] = 1 << camera_index
    logging.debug("3D single view=%d depth=%.2f m anchored=%s recovered=%d/%d",
                  camera_index + 1, depth, anchors, use.sum(), COUNT)


class HandContact:
    """Мягкая поправка глубины при устойчивом соседстве двух запястий на изображении с одной камеры."""

    def __init__(self):
        self.pair = None
        self.since = 0
        self.relative = None

    def correct(self, view, poses, now):
        pair = None
        if len(view) == 2:
            a, b = view[0], view[1]
            scale = min(a.obs.scale, b.obs.scale)
            delta = (a.uv[5:7, None] - b.uv[None, 5:7]) / scale
            distance = np.linalg.norm(delta, axis=2)
            distance[(a.conf[5:7, None] < .60) | (b.conf[None, 5:7] < .60)] = 1
            i, j = np.unravel_index(distance.argmin(), distance.shape)
            if distance[i, j] < .07:
                pair = int(i + 5), int(j + 5)
                if self.relative is None or np.linalg.norm(self.relative - delta[i, j]) > .04:
                    self.since = now
                self.relative = delta[i, j]
        if pair != self.pair:
            self.pair = pair
            self.since = now
        if pair is None or now - self.since < .10:
            return
        # Допускаем зазор и распределяем поправку поровну между партнёрами, сдвигая точки только по исходным лучам.
        i, j = pair
        cam = a.cam
        gap = (poses[0][0][i] - poses[1][0][j]) @ cam.R[2]
        if not .04 < abs(gap) <= .95:
            return
        correction = np.clip(gap - np.copysign(.04, gap), -.6, .6)
        for (xyz, mask), wrist, sign in ((poses[0], i, -1), (poses[1], j, 1)):
            delta = xyz - cam.center
            rays = delta / np.maximum((delta @ cam.R[2])[:, None], .1)
            weight = np.full(COUNT, .21)
            weight[wrist - 2] = .34
            weight[wrist] = .45
            weight[mask == 0] = 0
            xyz += sign * correction * weight[:, None] * rays
        logging.debug("Monocular wrist constraint A%d/B%d at %.3f s, initial depth gap %.3f m", i, j, now, gap)
