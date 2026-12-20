"""Каузальный фильтр α–β для одного танцора. Все времена берутся из PTS источника, в секундах."""
import numpy as np


VISIBLE = 0.4
FREE_LIMIT = 0.10
LINKED_LIMIT = 0.20
# Локти привязаны к плечам, кисти к локтям, колени к тазу, щиколотки к коленям.
PARENT = np.array([-1] * 7 + [5, 6, 7, 8, -1, -1, 11, 12, 13, 14])


class Motion:
    """Хранит только измерения и оценки скоростей. Прогноз не продлевает срок жизни сустава."""

    def __init__(self):
        self.pos = np.zeros((17, 2), np.float32)
        self.velocity = np.zeros_like(self.pos)
        self.seen = np.full(17, -np.inf)
        self.stable = np.zeros(17, bool)
        self.linked = np.zeros(17, bool)
        self.anchor = np.zeros_like(self.pos)
        self.anchor_velocity = np.zeros_like(self.pos)

    def update(self, points, now, scale, predict):
        """Вернуть точки со штатной уверенностью и возраст прогнозов в мс. Ноль означает отсутствие прогноза."""
        visible = points[:, 2] >= VISIBLE
        age = now - self.seen
        recent = visible & (age > 0) & (age <= LINKED_LIMIT + 1e-6)
        dt = np.where(recent, age, 1.0).astype(np.float32)
        prior = self.pos + self.velocity * dt[:, None]
        residual = points[:, :2] - prior
        distance = np.linalg.norm(residual, axis=1) / scale
        follow = recent & (distance < 0.25)
        # При медленном движении гасим шум. Быстрое отклонение увеличивает вес нового замера.
        # При пропусках сохраняем сглаживание как при 15 Гц. Скорость и прогноз считаем по полному dt.
        alpha = 1 - np.exp(-(11 + 320 * distance) * np.minimum(dt, 1 / 15))
        beta = alpha ** 2 / (2 - alpha)
        self.pos[visible] = points[visible, :2]
        self.pos[follow] = (prior + alpha[:, None] * residual)[follow]
        velocity = 0.92 * self.velocity + (beta / dt)[:, None] * residual
        limit = 1.3 * scale / np.maximum(1, np.linalg.norm(velocity, axis=1))
        self.velocity[visible] = 0
        self.velocity[follow] = (velocity * np.minimum(1, limit)[:, None])[follow]
        self.seen[visible] = now
        self.stable[visible] = follow[visible]
        result = points.copy()
        result[visible, :2] = self.pos[visible]
        age_ms = np.zeros(17, np.int32)
        if not predict:
            return result, age_ms

        # Смещение относительно родительского сустава запоминаем при их последнем совместном наблюдении.
        anchored = (PARENT >= 0) & visible[PARENT]
        self.linked[visible] = anchored[visible]
        linked = self.linked & anchored
        update = visible & linked
        self.anchor[update] = self.pos[PARENT[update]]
        self.anchor_velocity[update] = self.velocity[PARENT[update]]
        missing = ~visible & self.stable & (age > 0) & (age <= np.where(linked, LINKED_LIMIT, FREE_LIMIT) + 1e-6)
        if missing.any():
            idx = np.flatnonzero(missing)
            seconds = age[idx, None]
            damped = 0.15 * (1 - np.exp(-seconds / 0.15))
            shift = self.velocity[idx] * damped
            attached = linked[idx]
            joints = idx[attached]
            delta = self.pos[PARENT[joints]] - self.anchor[joints]
            # Не переносим скачок соседнего сустава на скрытую конечность.
            max_shift = scale * np.minimum(0.20, 1.6 * seconds[attached])
            delta *= np.minimum(1, max_shift / np.maximum(1, np.linalg.norm(delta, axis=1, keepdims=True)))
            shift[attached] += delta - self.anchor_velocity[joints] * damped[attached]
            result[idx, :2] = self.pos[idx] + shift
            age_ms[idx] = np.maximum(1, np.rint(seconds[:, 0] * 1000))
        return result, age_ms
