"""Простой интерактивный просмотр живой сцены OpenCV. Вращение меняет только камеру просмотра."""
import math
import time

import cv2
import numpy as np

from viewer import TITLE


COLORS = ((209, 218, 48), (73, 158, 255))
TEXT = (226, 232, 241)
FAINT = (157, 151, 141)
BONES = ((0, 13), (1, 2), (1, 3), (2, 4), (3, 5), (4, 6), (7, 8), (13, 14), (7, 9), (8, 10), (9, 11), (10, 12))


def caption(image, text, x, y, color=TEXT, scale=0.56):
    cv2.putText(image, text, (x, y), cv2.FONT_HERSHEY_SIMPLEX, scale, color, 1, cv2.LINE_AA)


class Orbit:
    def __init__(self, front=0.0):
        self.front = front
        self.preset("r")
        self.drag = None
        self.paused = False
        self.grid = True

    def mouse(self, event, x, y, flags, _):
        if event == cv2.EVENT_LBUTTONDOWN:
            self.drag = x, y
        elif event == cv2.EVENT_MOUSEMOVE and self.drag:
            self.azimuth -= (x - self.drag[0]) * 0.009
            self.elevation = np.clip(self.elevation + (y - self.drag[1]) * 0.009, -math.pi / 2, math.pi / 2)
            self.drag = x, y
        elif event == cv2.EVENT_LBUTTONUP:
            self.drag = None
        elif event == cv2.EVENT_MOUSEWHEEL:
            self.zoom = np.clip(self.zoom * (1.12 if (flags >> 16) > 0 else 1 / 1.12), 0.35, 3.5)
        elif event == cv2.EVENT_LBUTTONDBLCLK:
            self.preset("r")
        else:
            return
        self.dirty = True

    def preset(self, key):
        angle, self.elevation = {"r": (-0.48, 0.25), "1": (0, 0), "2": (math.pi / 2, 0), "3": (0, math.pi / 2)}[key]
        self.azimuth = self.front + angle
        self.zoom = 1
        self.dirty = True

    def project(self, points):
        a, b = self.azimuth, self.elevation
        sa, ca, sb, cb = math.sin(a), math.cos(a), math.sin(b), math.cos(b)
        matrix = np.array([[ca, sa, 0], [sa * sb, -ca * sb, -cb], [sa * cb, -ca * cb, sb]])
        screen = np.asarray(points) @ matrix.T
        factor = 285 * self.zoom / np.maximum(0.35, 1 - screen[:, 2:3] / 5)
        screen[:, :2] = screen[:, :2] * factor + [414, 345]
        return screen

    def render(self, frame, image, elapsed):
        out = np.full((720, 1280, 3), [31, 23, 16], np.uint8)
        if self.grid:
            lines = []
            floor = frame.floor_z - frame.origin[2] if frame.floor_z is not None else -0.95
            for t in np.arange(-2, 2.1, 0.5):
                lines.extend([[t, -2, floor], [t, 2, floor], [-2, t, floor], [2, t, floor]])
            points = np.rint(self.project(lines)[:, :2]).astype(int)
            for x, y in points.reshape(-1, 2, 2):
                cv2.line(out, x, y, (56, 46, 36), 1, cv2.LINE_AA)
            o, *ends = np.rint(self.project([[0, 0, 0], [0.35, 0, 0], [0, 0.35, 0], [0, 0, 0.35]])[:, :2]).astype(int)
            for end, label, color in zip(ends, "XYZ", [(101, 100, 226), (124, 208, 112), (235, 149, 99)]):
                cv2.line(out, o, end, color, 1, cv2.LINE_AA)
                caption(out, label, *(end + [4, 0]), color, 0.44)
        parts = []
        counts = [0, 0, 0]
        for slot, pose in frame.people.items():
            color = COLORS[slot]
            xyz = np.vstack((pose.xyz, pose.xyz[1:3].mean(0), pose.xyz[7:9].mean(0))) - frame.origin
            screen = self.project(xyz)
            valid = np.isfinite(screen[:, 0])
            pixels = np.rint(np.nan_to_num(screen[:, :2])).astype(int)
            age = np.r_[pose.age_ms, pose.age_ms[1:3].max(), pose.age_ms[7:9].max()]
            multi = (pose.mask & (pose.mask - 1)) != 0
            counts[0] += int(multi.sum())
            counts[1] += int(np.count_nonzero(pose.mask) - multi.sum())
            counts[2] += int(np.count_nonzero(pose.age_ms))
            for i, j in BONES:
                if valid[i] and valid[j]:
                    shade = tuple(c // 2 for c in color) if max(age[i], age[j]) else color
                    parts.append(((screen[i, 2] + screen[j, 2]) / 2, pixels[i], pixels[j], shade, 8))
            for i in np.flatnonzero(valid[:13]):
                shade = tuple(c // 2 for c in color) if age[i] else color
                parts.append((screen[i, 2], pixels[i], None, shade, 26 if i == 0 else (7 if multi[i] else 6)))
        for _, p, q, color, size in sorted(parts, key=lambda x: x[0]):
            size = max(2, round(size * self.zoom))
            if q is None:
                cv2.circle(out, p, size + 2, (29, 21, 14), -1, cv2.LINE_AA)
                cv2.circle(out, p, size, color, -1, cv2.LINE_AA)
            else:
                cv2.line(out, p, q, (29, 21, 14), size + 3, cv2.LINE_AA)
                cv2.line(out, p, q, color, size, cv2.LINE_AA)
        cv2.drawMarker(out, (414, 345), TEXT, cv2.MARKER_CROSS, 13, 1, cv2.LINE_AA)
        out[:, 824:] = (42, 33, 24)
        caption(out, "PAIR   /   3D", 28, 38, TEXT, 0.70)
        caption(out, "A", 207, 38, COLORS[0], 0.7)
        caption(out, "B", 242, 38, COLORS[1], 0.7)
        caption(out, "Center of hips" if frame.centered else "Pair center unavailable", 28, 682, FAINT)
        caption(out, "PAUSED" if self.paused else f"{elapsed:.1f} ms", 685, 38)
        caption(out, f"{frame.views.bit_count()} camera(s)     {frame.seconds:.3f} s", 844, 38)
        h, w = image.shape[:2]
        factor = min(416 / w, 342 / h)
        w, h = round(w * factor), round(h * factor)
        x, y = 1052 - w // 2, 224 - h // 2
        out[y:y + h, x:x + w] = cv2.resize(image, (w, h))
        caption(out, f"Triangulated {counts[0]}    Mono {counts[1]}    Predicted {counts[2]}", 844, 434)
        caption(out, "Single-view depth is approximate" if counts[1] else "Origin = midpoint between hips", 844, 468, FAINT)
        for i, text in enumerate(("Drag to rotate   /   Wheel to zoom", "1 Front    2 Side    3 Top    R Reset",
                                  "Space Pause    N Next    G Grid", "Esc or Q Close")):
            caption(out, text, 844, 554 + i * 41, TEXT)
        return out

    def show(self, frame, image, elapsed, deadline):
        """Во время паузы не просим следующий кадр. Мышь и смена ракурса продолжают работать."""
        self.dirty = True
        while True:
            if self.dirty:
                cv2.imshow(TITLE, self.render(frame, image, elapsed))
                self.dirty = False
            remaining = max(1, round(1000 * (deadline - time.monotonic())))
            code = cv2.waitKey(16 if self.paused else min(16, remaining)) & 255
            if code in (27, ord("q")) or cv2.getWindowProperty(TITLE, cv2.WND_PROP_VISIBLE) < 1:
                return False
            key = chr(code)
            if key in "123r":
                self.preset(key)
            elif key == "g":
                self.grid = not self.grid
                self.dirty = True
            elif key == " ":
                self.paused = not self.paused
                self.dirty = True
            elif key == "n":
                self.paused = True
                return True
            if not self.paused and time.monotonic() >= deadline:
                return True
