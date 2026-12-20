"""Два трека. Назначение ID использует наблюдения, фильтрация для показа выполняется после него."""
from copy import copy
from itertools import product
import logging

import cv2
import numpy as np

from motion import Motion, VISIBLE


TORSO = [5, 6, 11, 12]


def appearance(image, shoulders, hips, scale):
    """Local colour and texture above and below the belt, without using faces."""
    radius = max(3, round(scale * 0.045))
    samples = []
    for fraction in (0.45, 1.18):
        x, y = np.rint(shoulders + fraction * (hips - shoulders)).astype(int)
        patch = image[max(0, y - radius):max(0, y + radius), max(0, x - radius):max(0, x + radius)]
        if not patch.size:
            return None
        mean, std = cv2.meanStdDev(cv2.cvtColor(patch, cv2.COLOR_BGR2YCrCb))
        samples.extend((mean[0, 0], mean[1, 0] * 2, mean[2, 0] * 2, std[0, 0] * 1.5))
    return np.array(samples)


class Observation:
    def __init__(self, image, box, points):
        self.box = box
        self.points = points
        self.age_ms = np.zeros(17, np.int32)
        shoulders, hips = points[TORSO, :2].reshape(2, 2, 2).mean(axis=1)
        self.center = (shoulders + hips) / 2
        self.scale = max(box[3] - box[1], 2.5 * np.linalg.norm(hips - shoulders), 1)
        self.look = appearance(image, shoulders, hips, self.scale)
        self.rank = self.scale * (0.45 + box[4]) * (0.7 + 0.3 * points[TORSO, 2].mean())


class Track:
    def __init__(self, obs, now):
        self.last = obs
        self.time = now
        self.velocity = np.zeros(2)
        self.look = obs.look
        self.cut = False
        self.motion = None

    def cost(self, obs, now, reacquire):
        dt = now - self.time
        shift = self.velocity * min(dt, 0.22)
        scale = self.last.scale
        distance = np.linalg.norm(obs.center - self.last.center - shift) / scale
        size = abs(np.log(obs.scale / scale))
        if not reacquire and (distance > 0.2 + min(1.7 * dt, 0.7) or size > 0.65):
            return 10.0
        old, new = self.last.points, obs.points
        common = (old[:, 2] >= VISIBLE) & (new[:, 2] >= VISIBLE)
        joints = distance
        if common.any():
            residual = new[common, :2] - old[common, :2] - shift
            joints = np.linalg.norm(residual, axis=1).mean() / scale
        colour = 0
        if self.look is not None and obs.look is not None:
            colour = min(1, np.abs(self.look - obs.look).mean() / 55)
        if reacquire:
            return 0.12 * min(distance, 1) + 0.20 * min(size, 1) + 0.35 * colour + 0.14 * (1 - obs.box[4])
        return (distance + 0.55 * joints) / (1 + 3 * dt) + 0.20 * size + 0.22 * colour + 0.09 * (1 - obs.box[4])

    def update(self, obs, now, separated):
        dt = max(0.001, now - self.time)
        speed = (obs.center - self.last.center) / dt
        self.velocity = 0.65 * self.velocity + 0.35 * speed if dt < 0.2 and not self.cut else np.zeros(2)
        if separated and obs.look is not None and obs.box[4] > 0.55:
            self.look = obs.look if self.look is None else 0.93 * self.look + 0.07 * obs.look
        if self.cut or dt >= 0.25:
            self.motion = None
        self.last, self.time = obs, now
        self.cut = False


class PairTracker:
    def __init__(self, motion="smooth", calibrated=False):
        if motion not in ("raw", "smooth", "predict"):
            raise ValueError(f"Unknown motion mode {motion}")
        self.motion = motion
        self.calibrated = calibrated
        self.scene_cut = False
        self.tracks = {}
        self.previous = None
        self.previous_time = None
        self.mismatch = 0

    def correct_assignment(self, found, now):
        """После перекрытия меняем ID местами только при устойчивом взаимном совпадении одежды."""
        wrong = False
        if len(found) == 2 and all(self.tracks[s].look is not None and found[s].look is not None for s in found):
            separation = np.linalg.norm(found[0].center - found[1].center) / max(o.scale for o in found.values())
            if separation > 0.13:
                margin = [np.abs(found[s].look - self.tracks[s].look).mean() -
                          np.abs(found[s].look - self.tracks[1 - s].look).mean() for s in (0, 1)]
                wrong = min(margin) > 6 and sum(margin) > 26
        self.mismatch = self.mismatch + 1 if wrong else 0
        if self.mismatch >= 2:
            logging.info("Restored track colours at %.3f s, appearance margins %.1f / %.1f", now, *margin)
            found[0], found[1] = found[1], found[0]
            self.tracks[0].cut = self.tracks[1].cut = True
            self.mismatch = 0

    def filtered(self, found, now):
        """Фильтр не меняет исходные точки, историю сопоставления и время последнего обнаружения."""
        output = {}
        predict = self.motion == "predict"
        for slot, track in self.tracks.items():
            if track.cut or (slot not in found and (not predict or track.motion is None)):
                continue
            if track.motion is None:
                track.motion = Motion()
            obs = copy(track.last)
            points = obs.points if slot in found else np.zeros_like(obs.points)
            obs.points, obs.age_ms = track.motion.update(points, now, obs.scale, predict)
            if slot in found or obs.age_ms[5:].any():
                output[slot] = obs
        return output

    def step(self, image, boxes, joints, now):
        """Вернуть {слот: поза}. Время в секундах источника, age_ms > 0 только у прогнозов."""
        # На четырёх 1080p камерах прямой INTER_AREA тратит десятки мс на проход по всем пикселям.
        # Для определения склейки достаточно усреднить прореженную сетку из 16 отсчётов на ячейку.
        sample = cv2.resize(image, (160, 96)) if self.calibrated and max(image.shape[:2]) > 960 else image
        thumb = cv2.resize(sample, (40, 24), interpolation=cv2.INTER_AREA)
        self.scene_cut = self.previous is not None and cv2.absdiff(thumb, self.previous).mean() > 35
        if self.scene_cut:
            logging.debug("Scene change at %.3f s, dropping motion prior", now)
            self.mismatch = 0
            for track in self.tracks.values():
                track.cut = True
                track.motion = None
                track.velocity.fill(0)
        self.previous = thumb
        last_frame = self.previous_time
        self.previous_time = now
        for slot, track in list(self.tracks.items()):
            if not 0 <= now - track.time <= 0.9:
                logging.info("Released track %s after %.2f s", slot, now - track.time)
                del self.tracks[slot]
        candidates = []
        for box, points in zip(boxes, joints):
            if box[3] - box[1] < image.shape[0] * 0.16 or points[TORSO, 2].max() < VISIBLE:
                continue
            obs = Observation(image, box, points)
            if any(np.linalg.norm(obs.center - other.center) < 0.055 * other.scale and
                   np.linalg.norm(points[:, :2] - other.points[:, :2], axis=1).mean() < 0.09 * other.scale
                   for other in candidates):
                continue
            candidates.append(obs)
            if len(candidates) == 8:
                break
        # A nearby partner of similar apparent size takes priority over background dancers.
        pair = False
        if candidates:
            lead = max(candidates, key=lambda o: o.rank)
            # В калиброванной зоне съёмки один из партнёров может быть вдвое дальше другого от боковой камеры.
            min_scale = 0.42 if self.calibrated else 0.60
            candidates = [o for o in candidates if o.scale >= min_scale * lead.scale
                          and np.linalg.norm(o.center - lead.center) < (1.2 if o.scale >= 0.85 * lead.scale else 0.9) * lead.scale]
            partners = [o for o in candidates if o is not lead and o.box[4] >= 0.52
                        and np.linalg.norm(o.center - lead.center) < 0.86 * lead.scale]
            if partners and lead.box[4] >= 0.52:
                partner = max(partners, key=lambda o: o.rank / (1 + np.linalg.norm(o.center - lead.center) / lead.scale))
                candidates = [lead, partner]
                pair = True
        # Exhaustive assignment is small for two slots. Each may independently go missing.
        slots = list(self.tracks)
        costs = []
        for slot in slots:
            track = self.tracks[slot]
            # В режиме 10 Гц интервал 100 мс штатный. Пропуск означает отсутствие на предыдущем обработанном кадре.
            dt = now - track.time
            reacquire = track.cut or (pair and (dt > 0.20 or (dt > 0.09 and track.time != last_frame)))
            if reacquire:
                logging.debug("Reacquiring slot %d at %.3f s, gap %.3f s cut=%s missed=%s",
                              slot, now, dt, track.cut, track.time != last_frame)
            miss = 0.9 if pair and reacquire else 0.48
            costs.append([track.cost(o, now, reacquire) for o in candidates] + [miss])
        choices = product(range(-1, len(candidates)), repeat=len(slots))
        valid = (p for p in choices if len(p) < 2 or p[0] < 0 or p[0] != p[1])
        best = min(valid, key=lambda p: sum(row[i] for row, i in zip(costs, p)))
        found = {s: candidates[i] for s, i in zip(slots, best) if i >= 0}
        self.correct_assignment(found, now)
        for slot, obs in found.items():
            separated = all(o is obs or np.linalg.norm(o.center - obs.center) > 0.28 * obs.scale for o in candidates)
            self.tracks[slot].update(obs, now, separated)
        for obs in sorted(candidates, key=lambda o: o.rank, reverse=True):
            if len(self.tracks) == 2:
                break
            if obs in found.values() or obs.box[4] < 0.40:
                continue
            if found and not pair and not self.calibrated and obs.scale < 0.85 * max(o.scale for o in found.values()):
                continue
            slot = 0 if 0 not in self.tracks else 1
            self.tracks[slot] = Track(obs, now)
            found[slot] = obs
            logging.info("Started track %s at %.3f s, score %.2f", slot, now, obs.box[4])
        return found if self.motion == "raw" else self.filtered(found, now)
