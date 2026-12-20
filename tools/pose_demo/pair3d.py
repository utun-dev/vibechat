"""Одна сцена для одной–четырёх камер. Сначала сопоставление и геометрия, затем глубина пропусков и фильтр."""
from dataclasses import dataclass
import logging

import numpy as np

from geometry3d import Association, COUNT, HIPS, JOINTS, Sight, TORSO, triangulate
from lift3d import HandContact, complete_pose
from model import detect_views
from tracker import PairTracker


PARENTS = np.array([1, 7, 8, 1, 2, 3, 4, 8, 7, 7, 8, 9, 10])
# Верхние пределы нужны, чтобы ошибочная глубина кисти или стопы не вытягивала всю цепочку.
MAX_LENGTH = np.array([0.38, 0.62, 0.62, 0.37, 0.37, 0.32, 0.32, 0.31, 0.31, 0.53, 0.53, 0.51, 0.51])


@dataclass
class Pose3D:
    xyz: np.ndarray      # Мировые координаты. Отсутствующая точка обозначается NaN только внутри процесса.
    mask: np.ndarray     # По биту на поддержавшую камеру. 1 ракурс — оценка глубины, 2–4 — триангуляция.
    age_ms: np.ndarray   # Возраст только у прогноза. У пропавшего сустава и у текущей точки равен нулю.

    def relative(self, origin):
        return [list(np.round(p - origin, 5)) if np.isfinite(p).all() else None for p in self.xyz]


@dataclass
class PairFrame:
    seconds: float
    views: int
    people: dict
    origin: np.ndarray
    centered: bool
    floor_z: float | None = None   # Высота известной опорной плоскости в общей системе, метры.

    def record(self):
        people = {}
        for slot, pose in self.people.items():
            people["AB"[slot]] = dict(xyz=pose.relative(self.origin), mask=pose.mask.tolist(), age_ms=pose.age_ms.tolist())
        result = dict(seconds=self.seconds, views=self.views, joints=JOINTS, origin=self.origin.round(6).tolist(),
                      centered=self.centered, people=people)
        if self.floor_z is not None:
            result["floor_z"] = self.floor_z
        return result


class PoseFilter:
    """Каузальный фильтр положения и скорости. Время последней опоры не продлевается прогнозом."""

    def __init__(self, height, mono_axis=None):
        self.height = height
        self.mono_axis = mono_axis
        self.xyz = np.full((COUNT, 3), np.nan)
        self.velocity = np.zeros_like(self.xyz)
        self.seen = np.full(COUNT, -np.inf)
        self.floor_scale = None

    def constrain_floor(self, pose, cam, floor_z, dt):
        """Известная плоскость пола ограничивает масштаб вдоль лучей. Не опускаем поднятые ноги к полу."""
        seen = pose.mask[11:13] != 0
        if seen.any():
            height = cam.center[2] - floor_z - .07 * self.height / 1.70
            drop = cam.center[2] - pose.xyz[11:13, 2][seen].min()
            measured = np.clip(height / max(height, drop), .60, 1)
            alpha = 1 - np.exp(-dt / .18)
            self.floor_scale = measured if self.floor_scale is None else self.floor_scale + alpha * (measured - self.floor_scale)
        if self.floor_scale is None:
            return pose
        # Учитываем неопределённость положения щиколотки. Не подаём поправку обратно в фильтр оценки расстояния.
        scale = 1 + .65 * (self.floor_scale - 1)
        logging.debug("Monocular floor z=%.3f m, scale=%.3f, observed ankles=%d", floor_z, scale, seen.sum())
        xyz = cam.center + scale * (pose.xyz - cam.center)
        return Pose3D(xyz, pose.mask, pose.age_ms)

    def update(self, xyz, mask, now, dt):
        age = now - self.seen
        measured = mask > 0
        multi = (mask & (mask - 1)) != 0
        recent = (age <= 0.21) & np.isfinite(self.xyz[:, 0])
        base = self.xyz + self.velocity * dt
        blend = recent & measured
        # Координаты после триангуляции обычно стабильнее и нуждаются в меньшей задержке.
        speed = np.linalg.norm(xyz[blend] - self.xyz[blend], axis=1) / dt
        tau = np.where(multi[blend], 0.024, 0.050) / (1 + 0.45 * np.minimum(speed, 4))
        alpha = (1 - np.exp(-dt / tau))[:, None]
        # Одна ошибочная кисть в перекрытии может оказаться на другой стороне корпуса. Ограничиваем именно
        # отклонение от ожидаемого движения, не скорость уже сопровождаемой руки.
        delta = xyz[blend] - base[blend]
        limit = (0.045 + 2.6 * dt) * self.height / 1.70
        delta /= np.maximum(1, np.linalg.norm(delta, axis=1, keepdims=True) / limit)
        correction = alpha * delta
        if self.mono_axis is not None:
            # В монорежиме ошибка вдоль оси камеры заметно больше, чем поперёк неё.
            correction -= 0.5 * (correction @ self.mono_axis)[:, None] * self.mono_axis
        xyz[blend] = base[blend] + correction
        self.seen[measured] = now
        # При видимом соседнем суставе короткое время продолжаем движение вместе с ним.
        attached = measured[PARENTS] & np.isfinite(base[PARENTS, 0])
        predict = ~measured & np.isfinite(base[:, 0]) & ((age <= 0.105) | (attached & (age <= 0.205)))
        xyz[~measured] = np.nan
        xyz[predict] = base[predict]
        follow = predict & attached
        parent = PARENTS[follow]
        xyz[follow] += 0.7 * (xyz[parent] - base[parent])
        # Не поправляем длиной кости точки, полученные по нескольким ракурсам.
        for group in ([1, 2, 9, 10], [0, 3, 4, 11, 12], [5, 6]):
            child = np.array(group)
            parent = PARENTS[child]
            diff = xyz[child] - xyz[parent]
            dist = np.linalg.norm(diff, axis=1)
            limit = MAX_LENGTH[child] * (self.height / 1.70)
            clamp = (~multi[child]) & (dist > limit)
            if clamp.any():
                xyz[child[clamp]] = xyz[parent[clamp]] + diff[clamp] * (limit[clamp] / dist[clamp])[:, None]
        velocity = (xyz[blend] - self.xyz[blend]) / dt
        cap = np.maximum(1, np.linalg.norm(velocity, axis=1, keepdims=True) / 5)
        self.velocity[blend] += (velocity / cap - self.velocity[blend]) * (1 - np.exp(-dt / 0.085))
        self.velocity[~blend & ~predict] = 0
        self.velocity[predict] *= np.exp(-dt / 0.12)
        age_ms = np.zeros(COUNT, np.int32)
        age_ms[predict] = np.maximum(1, np.rint(1000 * age[predict])).astype(np.int32)
        self.xyz = xyz
        return Pose3D(xyz, mask, age_ms)


class PairScene:
    """На входе синхронизированные изображения BGR или None для недоступных камер. Состояние живёт до смены источника."""

    def __init__(self, cameras, detector, depth_model, heights=(1.70, 1.70), floor_z=None, compact=False):
        if not 1 <= len(cameras) <= 4 or (len(cameras) > 1 and not all(c.calibrated for c in cameras)):
            raise ValueError("Expected one camera or up to four calibrated cameras")
        if len(heights) != 2 or not all(0.5 <= h <= 2.5 for h in heights):
            raise ValueError("Expected two approximate heights in metres")
        if floor_z is not None and (not np.isfinite(floor_z) or not cameras[0].calibrated or cameras[0].center[2] - floor_z < .3):
            raise ValueError("Floor requires calibration and a reference camera at least 0.3 m above the plane")
        self.floor_z = floor_z
        self.cameras = cameras
        self.detector = detector
        self.depth_model = depth_model
        self.compact = compact
        self.heights = heights
        self.mono_axis = cameras[0].R[2] if len(cameras) == 1 else None
        self.reset()

    def reset(self):
        self.trackers = [PairTracker("raw", calibrated=cam.calibrated) for cam in self.cameras]
        self.association = Association(len(self.cameras))
        self.filters = {}
        self.contact = HandContact()
        self.time = None
        self.origin = None
        self.last_views = None
        logging.info("3D tracking reset, cameras=%d approximate heights=%s floor z=%s", len(self.cameras), self.heights, self.floor_z)

    def step(self, images, now):
        if len(images) != len(self.cameras) or not np.isfinite(now):
            raise ValueError("Invalid 3D frame bundle or capture time")
        if self.time is not None and not 0 < now - self.time <= 0.35:
            logging.warning("3D timestamp discontinuity %.4f -> %.4f, clearing motion", self.time, now)
            self.reset()
        views = []
        active = 0
        cuts = 0
        for index, (cam, image) in enumerate(zip(self.cameras, images)):
            if image is not None and image.shape[1::-1] != cam.size:
                raise ValueError(f"Camera {index + 1} expects {cam.size}, got {image.shape[1::-1]}")
        detections = detect_views(self.detector, images, self.compact)
        for index, (cam, tracker, image) in enumerate(zip(self.cameras, self.trackers, images)):
            if image is None:
                views.append({})
                continue
            active |= 1 << index
            obs = tracker.step(image, *detections[index], now)
            views.append({s: Sight(cam, o) for s, o in obs.items()})
            if tracker.scene_cut:
                cuts += 1
        if cuts and cuts == active.bit_count():
            logging.info("3D scene changed at %.3f s, clearing prior", now)
            self.filters.clear()
            self.contact = HandContact()
            self.origin = None
            self.association = Association(len(views))
        if self.last_views != active:
            logging.info("3D active cameras at %.3f s: %s", now, [i + 1 for i in range(len(views)) if active & (1 << i)])
            self.last_views = active
        previous = {s: f.xyz for s, f in self.filters.items()}
        aligned = self.association.align(views, previous)
        dt = max(0.001, now - self.time) if self.time is not None else 1 / 30
        self.time = now
        poses = {}
        for slot in (0, 1):
            observations = [(i, v[slot]) for i, v in enumerate(aligned) if slot in v]
            if not observations and slot not in self.filters:
                continue
            xyz, mask = triangulate(observations)
            if observations and not mask.all():
                # При потере камеры используем лучшую оставшуюся проекцию и общий масштаб текущей позы.
                i, sight = max(observations, key=lambda pair: pair[1].conf[mask == 0].sum() + pair[1].conf[TORSO].mean())
                estimate = self.depth_model(images[i], sight)
                complete_pose(sight, i, estimate, self.heights[slot], xyz, mask, previous.get(slot), dt)
            poses[slot] = xyz, mask
        if self.mono_axis is not None:
            self.contact.correct(aligned[0], poses, now)
        people = {}
        for slot, (xyz, mask) in poses.items():
            if slot not in self.filters:
                self.filters[slot] = PoseFilter(self.heights[slot], self.mono_axis)
            pose = self.filters[slot].update(xyz, mask, now, dt)
            if self.mono_axis is not None and self.floor_z is not None:
                pose = self.filters[slot].constrain_floor(pose, self.cameras[0], self.floor_z, dt)
            if np.isfinite(pose.xyz).any():
                people[slot] = pose
            else:
                logging.info("3D track %s expired at %.3f s", "AB"[slot], now)
                del self.filters[slot]
        # При временной потере человека не перемещаем начало координат на оставшегося партнёра.
        roots = [pose.xyz[HIPS].mean(0) for pose in people.values() if np.isfinite(pose.xyz[HIPS]).all()]
        centered = len(roots) == 2
        if centered or (self.origin is None and roots):
            self.origin = np.mean(roots, axis=0)
        origin = self.origin if self.origin is not None else np.zeros(3)
        return PairFrame(now, active, people, origin, centered, self.floor_z)
