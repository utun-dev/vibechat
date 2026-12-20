"""Сплошные линии показывают наблюдения, пунктир и пустые суставы обозначают прогноз."""
import cv2
import numpy as np

from tracker import VISIBLE


COLOURS = ((255, 235, 25), (30, 165, 255))
INK = (25, 20, 17)
BONES = ((5, 6), (5, 7), (7, 9), (6, 8), (8, 10), (5, 11),
         (6, 12), (11, 12), (11, 13), (13, 15), (12, 14), (14, 16))


def head_position(points):
    """Approximate head centre. A back-facing dancer may have no visible facial keypoints."""
    features = points[:5]
    weights = np.where(features[:, 2] >= VISIBLE, features[:, 2], 0)
    if weights.sum():
        return np.average(features[:, :2], weights=weights, axis=0), True
    if np.min(points[[5, 6, 11, 12], 2]) >= VISIBLE:
        neck = points[5:7, :2].mean(axis=0)
        hips = points[11:13, :2].mean(axis=0)
        return neck + 0.39 * (neck - hips), False
    return None, False


def display_head(obs):
    """Вернуть центр головы, признак наблюдения и возраст прогноза в мс."""
    head, measured = head_position(obs.points)
    if measured or not obs.age_ms[:5].any():
        return head, measured, 0
    predicted = obs.age_ms[:5] > 0
    return obs.points[:5, :2][predicted].mean(axis=0), False, int(obs.age_ms[:5].max())


def dashes(a, b):
    """Разбить прогнозируемую кость на короткие штрихи."""
    start = np.asarray(a)
    direction = np.subtract(b, start)
    length = max(1, np.linalg.norm(direction))
    for offset in range(0, round(length), 14):
        x = start + direction * (offset / length)
        y = start + direction * min(1, (offset + 7) / length)
        yield x.astype(int), y.astype(int)


def draw(image, observations, frame_no, skeleton_only=False):
    result = np.full_like(image, INK) if skeleton_only else image.copy()
    thickness = max(2, round(image.shape[0] / 180))
    for slot, obs in observations.items():
        colour = COLOURS[slot]
        points = obs.points
        coords = np.rint(points[:, :2]).astype(int)
        visible = points[:, 2] >= VISIBLE
        forecast = obs.age_ms > 0
        present = visible | forecast
        lines = []
        for a, b in BONES:
            if not (present[a] and present[b]):
                continue
            if forecast[a] or forecast[b]:
                lines.extend(dashes(coords[a], coords[b]))
            else:
                lines.append((coords[a], coords[b]))
        head, measured, age = display_head(obs)
        if head is not None:
            head = tuple(np.rint(head).astype(int))
            if present[5] and present[6]:
                neck = (coords[5] + coords[6]) // 2
                if age or forecast[5] or forecast[6]:
                    lines.extend(dashes(head, neck))
                else:
                    lines.append((head, neck))
        for stroke, width in ((INK, thickness + 2), (colour, thickness)):
            for a, b in lines:
                cv2.line(result, a, b, stroke, width, cv2.LINE_AA)
        for p in coords[5:][visible[5:]]:
            cv2.circle(result, p, thickness + 2, INK, -1, cv2.LINE_AA)
            cv2.circle(result, p, thickness + 1, colour, -1, cv2.LINE_AA)
        for p in coords[5:][forecast[5:]]:
            cv2.circle(result, p, thickness + 3, INK, -1, cv2.LINE_AA)
            cv2.circle(result, p, thickness + 1, colour, 2, cv2.LINE_AA)
        if head is not None:
            radius = max(5, round(obs.scale * 0.048))
            cv2.circle(result, head, radius, INK, thickness + 2, cv2.LINE_AA)
            cv2.circle(result, head, radius, colour, thickness, cv2.LINE_AA)
            if measured:
                cv2.circle(result, head, thickness, colour, -1, cv2.LINE_AA)
    cv2.rectangle(result, (8, 8), (195, 38), INK, -1)
    for slot, colour in enumerate(COLOURS):
        cv2.putText(result, "AB"[slot] if slot in observations else "-", (18 + slot * 28, 30),
                    cv2.FONT_HERSHEY_SIMPLEX, 0.6, colour, 2, cv2.LINE_AA)
    cv2.putText(result, f"#{frame_no:06}", (79, 30), cv2.FONT_HERSHEY_SIMPLEX, 0.57,
                (240, 240, 240), 1, cv2.LINE_AA)
    return result
