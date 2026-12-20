"""Воспроизводимые проверки 3D без весов, GPU и камеры. Запуск python -m unittest discover tools/pose_demo."""
import json
from pathlib import Path
from queue import Queue
import unittest
from unittest.mock import Mock, patch

import cv2
import numpy as np

from export3d import compact
from geometry3d import Association, Camera, COUNT, HIPS, Sight, triangulate
from lift3d import HandContact, complete_pose, root_depth
from model import detect_views
from orbit3d import Orbit
from pair3d import PairScene, PoseFilter
from sources3d import Recording, Source, camera_bundles, prefetch_recording, read_rig, synchronized
from tracker import Observation


def camera(x, y=0, z=0):
    return Camera((640, 480), [[540, 0, 320], [0, 540, 240], [0, 0, 1]],
                  [.01, -.002, 0, 0], [[1, 0, 0], [0, 0, -1], [0, 1, 0]], [x, y, z])


def body(x, y, z):
    p = np.zeros((COUNT, 3))
    p[0, 2] = .73
    p[1:, 0] = np.repeat([.17, .24, .26, .10, .10, .10], 2) * np.tile([1, -1], 6)
    p[1:, 2] = np.repeat([.50, .23, .04, 0, -.42, -.82], 2)
    p[5:7, 1] = [-.14, -.16]
    return p + [x, y, z]


def observation(cam, points, score=.93):
    uv = cam.project(points)
    p = np.ones((17, 3), np.float32)
    p[:5, :2] = uv[0]
    p[5:, :2] = uv[1:]
    box = np.r_[uv.min(0) - 6, uv.max(0) + 6, score]
    return Observation(np.zeros((480, 640, 3), np.uint8), box, p)


def depth_for(cam, points, sight):
    dz = (points - points[HIPS].mean(0)) @ cam.R[2]
    return dz, sight.uv, np.ones(COUNT), 1.0


class Pair3DTests(unittest.TestCase):
    def setUp(self):
        self.cams = [camera(-1), camera(1), camera(.3, -.5, .8), camera(-.8, .2, -.5)]
        self.a, self.b = body(-.33, 3.8, 0), body(.24, 4.1, .14)
        self.sights = [Sight(c, observation(c, self.a)) for c in self.cams]

    def test_project_and_robust_triangulation(self):
        # Четвёртая камера видит неверную кисть, третья не видит колено.
        self.sights[3].unit[5] = [0, 0, -1]
        self.sights[2].conf[9] = 0
        xyz, mask = triangulate(list(enumerate(self.sights)))
        np.testing.assert_allclose(xyz, self.a, atol=1e-5)
        self.assertEqual(mask[5], 0b0111)
        self.assertEqual(mask[9], 0b1011)
        self.assertEqual(mask[0], 0b1111)
        self.assertTrue(np.isnan(self.cams[0].project(np.array([[0, -1, 0]]))).all())

    def test_reject_single_view_parallel_and_bad_angles(self):
        for cams in [[self.cams[0]], [camera(0), camera(0)], [camera(0), camera(.001)]]:
            obs = [(i, Sight(c, observation(c, self.a))) for i, c in enumerate(cams)]
            self.assertFalse(triangulate(obs)[1].any())

    def test_ignore_predicted_and_invalid_rays(self):
        obs = observation(self.cams[1], self.a)
        obs.age_ms[9] = 20
        obs.points[10] = np.nan
        other = Sight(self.cams[1], obs)
        p, mask = triangulate([(0, self.sights[0]), (1, other)])
        self.assertTrue(np.isfinite(p).all())
        self.assertEqual(list(mask[5:7]), [0, 0])
        self.assertEqual(mask[9], 3)

    def test_cross_view_assignment_and_disappearance(self):
        views = []
        for i, cam in enumerate(self.cams):
            views.append({i % 2: self.sights[i], (i + 1) % 2: Sight(cam, observation(cam, self.b))})
        assign = Association(len(views))
        aligned = assign.align(views, {})
        self.assertEqual(assign.order, [0, 1, 0, 1])
        for i, view in enumerate(aligned):
            self.assertIs(view[0], self.sights[i])
        aligned = assign.align([{}, views[1], {}, {}], {0: self.a, 1: self.b})
        self.assertIs(aligned[1][0], self.sights[1])

    def test_monocular_pose_respects_rays_and_observed_geometry(self):
        sight = self.sights[0]
        estimate = depth_for(self.cams[0], self.a, sight)
        self.assertAlmostEqual(root_depth(sight, estimate[0], 1), 3.8, places=5)
        xyz = np.zeros_like(self.a)
        mask = np.zeros(COUNT, np.uint8)
        xyz[7], mask[7] = self.a[7], 3
        complete_pose(sight, 0, estimate, 1.7, xyz, mask, None, .1)
        self.assertEqual(mask[7], 3)
        self.assertEqual(mask[5], 1)
        np.testing.assert_allclose(xyz, self.a, atol=1e-5)
        np.testing.assert_allclose(sight.cam.project(xyz), sight.uv, atol=1e-4)

    def test_forecast_does_not_extend_measurement(self):
        tracker = PoseFilter(1.70)
        visible = np.full(COUNT, 3, np.uint8)
        tracker.update(self.a.copy(), visible, 0, .05)
        mask = visible.copy()
        mask[6] = 0
        for t in (.05, .1, .15, .20):
            pose = tracker.update(self.a.copy(), mask, t, .05)
            self.assertEqual(pose.mask[6], 0)
            self.assertEqual(pose.age_ms[6], round(t * 1000))
        pose = tracker.update(self.a.copy(), mask, .25, .05)
        self.assertEqual(pose.age_ms[6], 0)
        self.assertTrue(np.isnan(pose.xyz[6]).all())

    def test_sustained_hand_contact_changes_depth_only(self):
        cam = camera(0)
        a = body(-.25, 4, 0)
        b = body(.25, 4.5, 0)
        view = {s: Sight(cam, observation(cam, p)) for s, p in enumerate((a, b))}
        poses = {s: (p.copy(), np.ones(COUNT, np.uint8)) for s, p in enumerate((a, b))}
        contact = HandContact()
        contact.correct(view, poses, 1)
        contact.correct(view, poses, 1.05)
        np.testing.assert_array_equal(poses[0][0], a)
        contact.correct(view, poses, 1.15)
        self.assertLess(abs(poses[0][0][5, 1] - poses[1][0][6, 1]), .15)
        for s, p in enumerate((a, b)):
            np.testing.assert_allclose(cam.project(poses[s][0]), cam.project(p), atol=1e-6)
        current = poses[0][0].copy()
        contact.correct({0: view[0]}, poses, 1.2)
        contact.correct(view, poses, 1.25)
        np.testing.assert_array_equal(poses[0][0], current)
        view[0].conf[5] = 0
        contact.correct(view, poses, 1.4)
        np.testing.assert_array_equal(poses[0][0], current)

    def test_pair_center_loss_resume_and_time_jump(self):
        cams = self.cams[:2]
        frames = [np.full((480, 640, 3), i, np.uint8) for i in range(2)]
        bodies = [self.a, self.b]

        def detect(image):
            cam = cams[image[0, 0, 0]]
            obs = [observation(cam, p) for p in bodies]
            return [x.box for x in obs], [x.points for x in obs]

        def depth(image, sight):
            match = min(bodies, key=lambda p: np.linalg.norm(sight.cam.project(p) - sight.uv))
            return depth_for(sight.cam, match, sight)

        scene = PairScene(cams, detect, depth)
        frame = scene.step(frames, 1.0)
        self.assertTrue(frame.centered)
        origin = (self.a[HIPS].mean(0) + self.b[HIPS].mean(0)) / 2
        np.testing.assert_allclose(frame.origin, origin, atol=1e-5)
        rec = json.loads(json.dumps(frame.record(), allow_nan=False))
        roots = [np.array(p["xyz"])[HIPS].mean(0) for p in rec["people"].values()]
        np.testing.assert_allclose(np.mean(roots, axis=0), [0, 0, 0], atol=1e-5)
        self.assertEqual(compact(rec["people"]["A"])[0][3], 2)
        frame = scene.step([frames[0], None], 1.05)
        self.assertEqual(frame.views, 1)
        self.assertTrue(frame.centered)
        self.assertTrue(all((p.mask == 1).all() for p in frame.people.values()))
        frame = scene.step(frames, 1.1)
        self.assertTrue(all((p.mask == 3).all() for p in frame.people.values()))
        before = frame.origin
        bodies.pop()
        frame = scene.step(frames, 1.15)
        self.assertTrue(frame.centered)
        self.assertTrue(any(p.age_ms.any() for p in frame.people.values()))
        frame = scene.step(frames, 1.25)
        self.assertFalse(frame.centered)
        self.assertEqual(len(frame.people), 1)
        np.testing.assert_allclose(frame.origin, before, atol=1e-5)
        with self.assertLogs(level="WARNING"):
            frame = scene.step([None, None], .1)
        self.assertFalse(frame.people)
        self.assertFalse(frame.centered)

    def test_calibration_validation(self):
        bad = Camera.approximate(640, 480)
        with self.assertRaises(ValueError):
            PairScene([bad, self.cams[0]], None, None)
        with self.assertRaises(ValueError):
            Camera(bad.size, bad.K, bad.dist, -bad.R, bad.center)
        with self.assertRaises(ValueError):
            Camera(bad.size, bad.K, [0] * 3, bad.R, bad.center)
        with self.assertRaises(ValueError):
            PairScene([bad], None, None, [1.7, float("nan")])
        with self.assertRaises(ValueError):
            PairScene([bad], None, None, floor_z=0)

    def test_floor_constraint_preserves_projection_and_ignores_airborne_feet(self):
        cam = camera(0, z=1.6)
        pose_filter = PoseFilter(1.7)
        visible = np.ones(COUNT, np.uint8)
        base = body(0, 4, .45)
        raw = pose_filter.update(base.copy(), visible, 0, .05)
        pose = pose_filter.constrain_floor(raw, cam, 0, .05)
        self.assertGreater(pose.xyz[11, 2], raw.xyz[11, 2])
        np.testing.assert_allclose(cam.project(pose.xyz), cam.project(base), atol=1e-6)
        np.testing.assert_allclose(pose_filter.xyz, base)
        airborne = PoseFilter(1.7)
        high = body(0, 4, 1.2)
        jump = airborne.update(high.copy(), visible, 0, .05)
        np.testing.assert_allclose(airborne.constrain_floor(jump, cam, 0, .05).xyz, high)

    def test_angular_controls_keep_origin(self):
        view = Orbit()
        points = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0], [0, 0, 1]], float)
        view.preset("1")
        front = view.project(points)
        view.mouse(cv2.EVENT_LBUTTONDOWN, 2, 0, 0, None)
        view.mouse(cv2.EVENT_MOUSEMOVE, 140, 50, 0, None)
        view.mouse(cv2.EVENT_MOUSEWHEEL, 0, 0, 120 << 16, None)
        self.assertGreater(view.zoom, 1)
        rotated = view.project(points)
        self.assertFalse(np.allclose(rotated[:, :2], front[:, :2]))
        np.testing.assert_allclose(rotated[0], front[0])
        view.preset("3")
        top = view.project(points)
        np.testing.assert_allclose(top[0, :2], top[3, :2])
        self.assertGreater(abs(top[2, 1] - top[0, 1]), 200)
        view = Orbit(.8)
        view.preset("1")
        self.assertAlmostEqual(view.azimuth, .8)


class SourceTests(unittest.TestCase):
    def test_live_drop_late_frame_and_continue_with_one_reader(self):
        # Затвор B запаздывает на 40 мс. Первая поправленная метка B старше уже обработанного кадра A.
        a, b = Queue(), Queue()
        first, second = Mock(), Mock()
        for cap, feed in ((first, a), (second, b)):
            cap.get.return_value = 30
            cap.grab.side_effect = lambda feed=feed: feed.get(timeout=3)
        first.retrieve.return_value = True, "A"
        second.retrieve.side_effect = [(True, "late"), (True, "B")]
        stream = camera_bundles([Source(0), Source(1, offset=-.04)], .001)
        with patch("cv2.VideoCapture", side_effect=[first, second]), patch("sources3d.time") as clock, self.assertLogs(level="DEBUG") as logs:
            clock.monotonic.side_effect = [10., 10.02, 10.08]
            try:
                a.put(True)
                self.assertEqual(next(stream), (["A", None], 10., 0))
                a.put(False)
                b.put(True)
                b.put(True)
                images, stamp, spread = next(stream)
                self.assertEqual(images, [None, "B"])
                self.assertAlmostEqual(stamp, 10.04)
                self.assertEqual(spread, 0)
                b.put(False)
                with self.assertRaisesRegex(OSError, "All camera readers failed"):
                    next(stream)
            finally:
                a.put(False)
                b.put(False)
                stream.close()
        self.assertTrue(any("Dropped late camera 2" in line for line in logs.output))
        first.release.assert_called_once()
        second.release.assert_called_once()

    def test_prefetch_order_failure_and_early_close(self):
        self.assertEqual(list(prefetch_recording(iter(range(6)))), list(range(6)))
        calls = []

        def source():
            for i in range(4):
                calls.append(i)
                yield i
            raise OSError("decode failed")

        reader = prefetch_recording(source())
        self.assertEqual(next(reader), 0)
        reader.close()
        self.assertLessEqual(len(calls), 2)
        with self.assertRaisesRegex(OSError, "decode failed"):
            list(prefetch_recording(source()))

    def test_packed_views_are_separate_and_keep_original_pixels(self):
        for tall in (False, True):
            shapes = [(100, 200), (150, 300)]
            images = [np.full(size[::-1] if tall else size, i + 1, np.uint8) for i, size in enumerate(shapes)]
            images = [cv2.cvtColor(a, cv2.COLOR_GRAY2BGR) for a in images]

            def infer(canvas):
                self.assertEqual(canvas.shape, (640, 640, 3))
                # Третья гипотеза попадает в промежуток между изображениями.
                xy = np.array([[320, 156], [320, 484], [320, 320]], np.float32)
                if tall:
                    xy = xy[:, ::-1]
                for i, (x, y) in enumerate(xy.astype(int)):
                    self.assertEqual(canvas[y, x, 0], [1, 2, 114][i])
                boxes = np.column_stack((xy - 10, xy + 10, np.ones(3)))
                joints = np.ones((3, 17, 3), np.float32)
                joints[:, :, :2] = xy[:, None]
                joints[0, 9, :2] = xy[1]
                return boxes, joints

            found = detect_views(infer, [images[0], None, images[1]], compact=True)
            self.assertIsNone(found[1])
            for image, (boxes, joints) in zip(images, (found[0], found[2])):
                self.assertEqual(len(boxes), 1)
                np.testing.assert_allclose(joints[0, 0, :2], np.array(image.shape[1::-1]) / 2)
            self.assertEqual(found[0][1][0, 9, 2], 0)
            self.assertEqual(found[2][1][0, 9, 2], 1)

    def test_squares_and_unpaired_camera_keep_individual_inputs(self):
        images = [np.zeros((n, m, 3), np.uint8) for n, m in [(90, 160), (60, 60), (200, 100)]]
        self.assertEqual(detect_views(lambda im: im.shape, images, compact=True), [im.shape for im in images])

    def test_tolerance_is_full_span(self):
        views, pts, spread = synchronized([(0, "a"), (.009, "b"), None, (.018, "d")], .012)
        self.assertEqual(views, [None, "b", None, "d"])
        self.assertEqual(pts, .018)
        self.assertAlmostEqual(spread, .009)
        with self.assertRaises(ValueError):
            synchronized([None], .01)

    def test_recording_offset_and_no_frame_reuse(self):
        class Capture:
            index = -1

            def grab(self):
                self.index += 1
                return self.index < 3

            def retrieve(self):
                return True, self.index

            def get(self, prop):
                return 25 if prop == cv2.CAP_PROP_FPS else self.index * 40

        src = Recording(Capture(), Source("test", offset=.008), 0)
        self.assertEqual(src.sample(.0, .012), (.008, 0))
        self.assertIsNone(src.sample(.0, .012))
        self.assertEqual(src.sample(.04, .012), (.048, 1))
        self.assertEqual(src.sample(.08, .012)[1], 2)
        self.assertIsNone(src.sample(.12, .012))

    def test_rig_paths_offsets_and_limit(self):
        cam = camera(0)
        data = dict(source="cam.mp4", size=cam.size, K=cam.K.tolist(), dist=cam.dist.tolist(),
                    R=cam.R.tolist(), center=cam.center.tolist(), offset_ms=-7)
        with patch.object(Path, "read_text", return_value=json.dumps(dict(cameras=[data, data]))):
            source = read_rig("rig.json", 1)[0]
            self.assertEqual(source.source, str(Path("cam.mp4").resolve()))
            self.assertAlmostEqual(source.offset, -.007)
            with self.assertRaises(ValueError):
                read_rig("rig.json")
            with self.assertRaises(ValueError):
                read_rig("rig.json", 3)


if __name__ == "__main__":
    unittest.main()
