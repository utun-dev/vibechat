"""Геометрия пары. Калибровка задаёт центр камеры в метрах и поворот из общей системы в камеру OpenCV."""
from itertools import combinations, product
import logging

import cv2
import numpy as np

from motion import VISIBLE


JOINTS = ("head", "left_shoulder", "right_shoulder", "left_elbow", "right_elbow", "left_wrist", "right_wrist",
          "left_hip", "right_hip", "left_knee", "right_knee", "left_ankle", "right_ankle")
TORSO = [1, 2, 7, 8]
HIPS = [7, 8]
COUNT = len(JOINTS)
MIN_ANGLE = np.sin(np.deg2rad(8.0))


class Camera:
    """В мире Z направлена вверх. Камера видит вдоль своей оси z, x вправо, y вниз."""

    def __init__(self, size, K, dist, R, center, calibrated=True):
        self.size = tuple(size)
        self.K = np.asarray(K, float)
        self.dist = np.asarray(dist, float)
        self.R = np.asarray(R, float)
        self.center = np.asarray(center, float)
        self.calibrated = calibrated
        if len(size) != 2 or not all(np.isfinite(v) and v > 0 and int(v) == v for v in size):
            raise ValueError(f"Invalid camera size {size}")
        if self.K.shape != (3, 3) or self.center.shape != (3,):
            raise ValueError("Invalid camera size, intrinsics or centre")
        if self.dist.shape not in ((4,), (5,), (8,)) or not all(np.isfinite(v).all() for v in (self.K, self.dist, self.R, self.center)):
            raise ValueError("Invalid distortion or non-finite calibration")
        if min(self.K[0, 0], self.K[1, 1]) <= 0 or not np.allclose(self.K[2], [0, 0, 1]):
            raise ValueError("Invalid focal length or camera matrix")
        if self.R.shape != (3, 3) or not np.allclose(self.R @ self.R.T, np.eye(3), atol=1e-4) or np.linalg.det(self.R) < 0:
            raise ValueError("Expected right-handed orthonormal camera rotation")

    @classmethod
    def approximate(cls, width, height):
        """Одна камера без калибровки. Масштаб и глубина ориентировочные."""
        f = 1.1 * max(width, height)
        return cls((width, height), [[f, 0, width / 2], [0, f, height / 2], [0, 0, 1]], [0] * 4,
                   [[1, 0, 0], [0, 0, -1], [0, 1, 0]], [0, 0, 0], False)

    def rays(self, uv):
        """Ненормированные лучи в мире. Умножение на глубину и прибавление center дают мировую точку."""
        xy = cv2.undistortPoints(np.ascontiguousarray(uv, float).reshape(-1, 2), self.K, self.dist)
        return np.column_stack((xy.reshape(-1, 2), np.ones(len(xy)))) @ self.R

    def project(self, xyz):
        """Пиксели, включая дисторсию. Точки позади камеры не должны участвовать в назначении."""
        xyz = np.asarray(xyz, float)
        flat = xyz.reshape(-1, 3)
        pix = cv2.projectPoints(np.ascontiguousarray(flat), self.R, -self.R @ self.center, self.K, self.dist)[0][:, 0]
        pix[(flat - self.center) @ self.R[2] <= 0] = np.nan
        return pix.reshape((*xyz.shape[:-1], 2))


class Sight:
    """Измерения одного человека. Прогнозов и заполнения пропусков в лучах нет."""

    def __init__(self, cam, obs):
        self.cam, self.obs = cam, obs
        p = obs.points
        # Даже если передана уже обработанная поза, фильтр не должен подтверждать прогноз вторым лучом.
        bad = (obs.age_ms > 0) | ~np.isfinite(p).all(axis=1)
        if bad.any():
            logging.debug("Omitting %d predicted or invalid camera landmarks", bad.sum())
            p = p.copy()
            p[bad] = 0
        self.uv = np.zeros((COUNT, 2))
        self.uv[1:] = p[5:, :2]
        self.conf = np.zeros(COUNT)
        self.conf[1:] = p[5:, 2]
        # Середина ушей ближе к центру головы, чем кончик носа при разных ракурсах.
        face = np.where(p[:5, 2] >= VISIBLE, p[:5, 2], 0)
        if face[3] and face[4]:
            face[:3] = 0
        if face.any():
            self.uv[0] = np.average(p[:5, :2], weights=face, axis=0)
            self.conf[0] = face.max()
        self.conf[self.conf < VISIBLE] = 0
        self.ray = cam.rays(self.uv)
        self.unit = self.ray / np.linalg.norm(self.ray, axis=1, keepdims=True)
        self.angle = max(0.08, obs.scale / cam.K[1, 1])


def association_cost(a, b):
    """Сравниваем проекции корпуса в двух камерах по отклонению лучей от эпиполярной плоскости."""
    if a is None or b is None:
        return 0.55
    valid = (a.conf > 0) & (b.conf > 0)
    if np.count_nonzero(valid) < 3:
        return 0.55
    baseline = b.cam.center - a.cam.center
    normal = np.cross(a.unit[valid], baseline)
    scale = np.linalg.norm(normal, axis=1)
    distance = np.abs((b.unit[valid] * normal).sum(1)) / np.maximum(scale, 1e-8)
    penalty = np.where(scale > 1e-6, np.minimum(1, distance / (0.17 * b.angle)), 0.55)
    weight = np.ones(COUNT)
    weight[TORSO] = 3
    return np.average(penalty, weights=weight[valid])


class Association:
    """Локальный A может оказаться B в другой камере. Для четырёх ракурсов всего 16 комбинаций."""

    def __init__(self, count):
        self.order = [None] * count
        self.options = np.array(list(product((0, 1), repeat=count)))

    def align(self, views, previous):
        if len(views) == 1:
            return views
        costs = np.zeros(len(self.options))
        for i, view in enumerate(views):
            flip = self.options[:, i]
            if self.order[i] is not None:
                costs += 0.10 * (flip != self.order[i])
            if not view:
                continue
            for local, obs in view.items():
                for slot, xyz in previous.items():
                    uv = obs.cam.project(xyz[TORSO])
                    d = np.linalg.norm(uv - obs.uv[TORSO], axis=1) / obs.obs.scale
                    ok = np.isfinite(d) & (obs.conf[TORSO] > 0)
                    error = min(1, np.median(d[ok]) / 0.28) if ok.any() else 0.5
                    costs += 0.6 * (error - 0.5) * (flip == (slot ^ local))
        for i, j in combinations(range(len(views)), 2):
            if not views[i] or not views[j]:
                continue
            different = self.options[:, i] ^ self.options[:, j]
            for order in (0, 1):
                cost = sum(association_cost(views[i].get(s), views[j].get(s ^ order)) for s in (0, 1))
                costs += (different == order) * cost
        best = self.options[np.argmin(costs)]
        result = []
        for i, view in enumerate(views):
            swap = int(best[i])
            if view and self.order[i] != swap:
                logging.info("3D view %d maps local A to %s", i + 1, "AB"[swap])
                self.order[i] = swap
            result.append({slot ^ swap: sight for slot, sight in view.items()})
        return result


def triangulate(observations):
    """Вернуть мировые точки и битовую маску камер на каждый сустав. Нулевая маска означает нехватку геометрии."""
    empty = np.zeros(COUNT, np.uint8)
    if len(observations) < 2:
        return np.zeros((COUNT, 3)), empty
    indices, sights = zip(*observations)
    centers = np.array([s.cam.center for s in sights])
    rays = np.array([s.unit for s in sights])
    conf = np.array([s.conf for s in sights])
    tolerance = np.array([max(0.006, s.angle * 0.055) for s in sights])
    # Середины кратчайших отрезков между парами лучей. Неустойчивые и обращённые назад пересечения отбрасываем.
    a, b = np.array(list(combinations(range(len(sights)), 2))).T
    u, v = rays[a], rays[b]
    delta = (centers[b] - centers[a])[:, None]
    cos = (u * v).sum(2)
    sin2 = 1 - cos ** 2
    du = (u * delta).sum(2)
    dv = (v * delta).sum(2)
    t = (du - cos * dv) / np.maximum(sin2, 1e-9)
    h = t * cos - dv
    good = (sin2 >= MIN_ANGLE ** 2) & (conf[a] > 0) & (conf[b] > 0) & (t > 0) & (h > 0)
    mid = (centers[a, None] + t[..., None] * u + centers[b, None] + h[..., None] * v) / 2
    # Для каждой гипотезы ищем согласующиеся ракурсы с учётом видимого размера человека.
    offset = mid[:, None] - centers[None, :, None]
    length = (offset * rays).sum(3)
    residual = np.linalg.norm(offset - length[..., None] * rays, axis=3)
    residual /= np.maximum(1e-8, length) * tolerance[None, :, None]
    agree = (residual < 1) & (length > 0) & (conf > 0)
    rows = np.arange(len(a))
    good &= agree[rows, a] & agree[rows, b]
    quality = np.sum(agree * (1 + 0.3 * conf - 0.5 * residual), axis=1)
    best = np.argmax(np.where(good, quality, -1), axis=0)
    keep = agree[best, :, np.arange(COUNT)].T & good.any(axis=0)
    # Уточнение по всем поддержавшим гипотезу лучам. Решаем 13 малых систем вместе.
    planes = np.eye(3) - rays[..., None] * rays[..., None, :]
    weighted = planes * (keep * conf ** 2)[..., None, None]
    lhs = weighted.sum(0) + np.eye(3) * 1e-10
    rhs = (weighted @ centers[:, None, :, None]).sum(0)
    xyz = np.linalg.solve(lhs, rhs)[..., 0]
    mask = (keep * (1 << np.asarray(indices))[:, None]).sum(0).astype(np.uint8)
    return xyz, mask
