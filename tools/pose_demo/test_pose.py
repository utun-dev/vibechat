"""Small deterministic tests without model weights, a camera or a display."""
import unittest
from unittest.mock import patch

import numpy as np

from model import PoseEngine, PoseModel, PoseRefiner, combine_poses
from motion import Motion
from overlay import draw, head_position
from tracker import PairTracker
from viewer import pose_record


def dancer(x, score=0.9):
    p = np.zeros((17, 3), np.float32)
    p[:, 0] = x
    p[:, 1] = 45
    p[:, 2] = 0.9
    p[5:, 0] += [-15, 15] * 6
    p[5:, 1] = np.repeat([80, 110, 150, 155, 210, 265], 2)
    return np.array([x - 30, 20, x + 30, 280, score]), p


class PairTests(unittest.TestCase):
    def setUp(self):
        self.tracker = PairTracker()
        self.image = np.zeros((300, 600, 3), np.uint8)

    def step(self, t, *people):
        boxes, points = zip(*people) if people else ([], [])
        return self.tracker.step(self.image, boxes, points, t)

    def test_crossing_and_missing_partner(self):
        for i in range(10):
            left = dancer(180 + 12 * i, 0.95)
            right = dancer(420 - 12 * i, 0.85)
            order = (right, left) if i % 2 else (left, right)
            obs = self.step(i / 30, *order)
            self.assertLess(obs[0].center[0], obs[1].center[0])
        self.assertEqual(len(self.step(10 / 30, dancer(300))), 1)
        obs = self.step(11 / 30, dancer(288), dancer(312))
        self.assertGreater(obs[0].center[0], obs[1].center[0])
        self.assertFalse(self.step(12 / 30))
        self.assertEqual(len(self.tracker.tracks), 2)
        self.assertFalse(self.step(2.0))
        self.assertFalse(self.tracker.tracks)

    def test_clothes_at_hard_cut(self):
        self.image[:, 90:210] = (5, 5, 230)
        self.image[:, 390:510] = (230, 5, 5)
        self.step(1, dancer(150), dancer(450, 0.8))
        self.image = self.image[:, ::-1].copy()
        self.image[:60] = 245
        people = self.step(1.03, dancer(150), dancer(450))
        self.assertEqual(people[0].center[0], 450)
        self.assertEqual(people[1].center[0], 150)

    def test_missing_points_and_duplicate(self):
        box, p = dancer(100)
        p[:5, 2] = 0
        p[9, 2] = 0.1
        obs = self.step(0, (box, p), (box.copy(), p.copy()))
        self.assertEqual(len(obs), 1)
        head, observed = head_position(p)
        self.assertFalse(observed)
        self.assertLess(head[1], 80)
        data = pose_record(obs[0])
        self.assertIsNone(data["joints"]["left_wrist"])
        self.assertEqual(len(data["joints"]), 12)
        self.assertTrue(draw(self.image, obs, 0).any())
        self.assertFalse(self.image.any())

    def test_single_track_not_replaced_by_spectator(self):
        self.step(0, dancer(100), dancer(300))
        obs = self.step(0.03, dancer(101), dancer(550))
        self.assertEqual(list(obs), [0])
        self.assertEqual(self.step(0.4, dancer(308))[1].center[0], 308)

    def test_foreground_pair_replaces_background_after_cut(self):
        spectators = []
        for x in (100, 260):
            box, p = dancer(x, 0.99)
            box[:4] *= 0.45
            p[:, :2] *= 0.45
            spectators.append((box, p))
        self.assertEqual(len(self.step(0, *spectators)), 2)
        self.image[:] = 190
        people = self.step(0.03, *spectators, dancer(390), dancer(470))
        self.assertEqual(sorted(obs.center[0] for obs in people.values()), [390, 470])
        people = self.step(0.06, *spectators, dancer(392))
        self.assertEqual(len(people), 1)

    def test_letterbox_and_joint_scores(self):
        model = PoseModel.__new__(PoseModel)
        model.rtmo = False
        out = np.zeros((1, 2, 57), np.float32)
        out[0, 0, :6] = [0.25, 0.25, 0.75, 0.75, 0.9, 0]
        out[0, 0, 6:12] = [0.5, 0.5, 0.8 / 640, 0.5, 0.1, 1 / 640]
        model.run = lambda image: [out]
        boxes, joints = model(self.image)
        np.testing.assert_allclose(boxes[0, :4], [150, 0, 450, 300], atol=1e-4)
        np.testing.assert_allclose(joints[0, 0], [300, 150, 0.8], atol=1e-4)
        self.assertEqual(joints[0, 1, 2], 0)
        self.assertEqual(len(joints), 1)

    def test_combine_by_pose_when_boxes_overlap(self):
        a, b = dancer(235), dancer(315)
        boxes = np.stack([a[0], a[0]])
        points = np.stack([a[1], b[1]])
        other = points[::-1].copy()
        other[:, :, 0] += 4
        other[1, 9, 0] += 100
        other[0, 10, 2] = 0.1
        other[0, 10, 0] += 38
        _, combined = combine_poses((boxes, points), (boxes, other))
        combined = combined[np.argsort(combined[:, 0, 0])]
        np.testing.assert_allclose(combined[:, 0, 0], [237, 317])
        np.testing.assert_array_equal(combined[0, 9], a[1][9])
        np.testing.assert_array_equal(combined[1, 10], b[1][10])
        np.testing.assert_array_equal(points[0], a[1])

    def test_secondary_finds_missing_partner_and_duplicate(self):
        a, b = dancer(200), dancer(360)
        one = (a[0][None], a[1][None])
        both = (np.stack([b[0], a[0], a[0]]), np.stack([b[1], a[1], a[1]]))
        boxes, points = combine_poses(one, both)
        self.assertEqual(len(boxes), 2)
        self.assertEqual(sorted(points[:, 0, 0]), [200, 360])
        empty = (boxes[:0], points[:0])
        self.assertIs(combine_poses(empty, one), one)
        self.assertIs(combine_poses(one, empty), one)

    def test_refine_two_crops_by_rank_and_preserve_unmatched_joints(self):
        boxes, points = map(np.stack, zip(dancer(100, 0.6), dancer(240, 0.8), dancer(400, 0.95)))
        x = np.zeros((2, 17, 576), np.float32)
        y = np.zeros((2, 17, 768), np.float32)
        x[0, [0, 9], 288] = y[0, [0, 9], 384] = 1.2
        x[1, 10, 288] = y[1, 10, 384] = 0.8
        x[1, 9, 288] = y[1, 9, 384] = 0.25
        with patch("model.PoseNetwork.__init__", return_value=None):
            with patch.object(PoseRefiner, "outputs", ["simcc_x", "simcc_y"], create=True):
                model = PoseRefiner("crops", "auto", None)
        model.run = lambda batch: (x, y)
        _, out = model(self.image, boxes, points)
        np.testing.assert_array_equal(out[0], points[0])
        np.testing.assert_array_equal(out[2, 0], points[2, 0])
        np.testing.assert_array_equal(out[1, 9], points[1, 9])
        np.testing.assert_allclose(out[1, 10], [240, 150, 0.9])
        np.testing.assert_allclose(out[2, 9], [400, 150, 1])
        np.testing.assert_allclose(points[2, 9], [385, 150, 0.9])
        self.assertEqual(len(model(self.image, boxes[:1], points[:1])[1]), 1)
        self.assertEqual(len(model(self.image, boxes[:0], points[:0])[1]), 0)

    def test_live_refiner_skips_slow_detection_and_empty_frame(self):
        a = dancer(125)
        pair = (a[0][None], a[1][None])
        empty = (pair[0][:0], pair[1][:0])
        with patch("model.PoseModel") as factory, patch("model.PoseRefiner") as refine:
            factory.return_value.side_effect = [pair, pair, empty]
            refine.return_value.return_value = pair
            engine = PoseEngine("first", "auto", None, live=True, refine_path="crops")
        with patch("model.time.perf_counter", side_effect=[0, 0.062, 1, 1.051, 2]):
            with self.assertLogs(level="WARNING"):
                engine(self.image)
            self.assertFalse(engine.refined)
            self.assertEqual(engine.skipped_refine, 1)
            engine(self.image)
            self.assertTrue(engine.refined)
            engine(self.image)
            self.assertFalse(engine.refined)
        refine.return_value.assert_called_once()

    def test_motion_uses_source_time_and_does_not_feed_back(self):
        tracker = PairTracker("predict")
        for i in range(3):
            box, sample = dancer(125 + 4 * i)
            tracker.step(self.image, [box], [sample], 0.1 * i)
        expected = sample.copy()
        obs = tracker.step(self.image, [], [], 0.3)[0]
        self.assertEqual(obs.age_ms[9], 100)
        self.assertLess(obs.points[9, 2], 0.4)
        self.assertGreater(obs.points[9, 0], sample[9, 0])
        self.assertEqual(tracker.tracks[0].time, 0.2)
        np.testing.assert_array_equal(tracker.tracks[0].last.points, expected)
        self.assertFalse(tracker.step(self.image, [], [], 0.301))
        self.assertFalse(tracker.step(self.image, [], [], 1.2))
        self.assertFalse(tracker.tracks)

    def test_wrist_follows_elbow_until_timeout(self):
        state = Motion()
        for i in range(3):
            state.update(dancer(100)[1], i * 0.1, 260, True)
        points = dancer(100)[1]
        points[9] = (450, 15, 0.1)
        points[7, 0] += 18
        out, age = state.update(points, 0.4, 260, True)
        self.assertEqual(age[9], 200)
        self.assertAlmostEqual(out[9, 0], out[7, 0], places=3)
        self.assertEqual(out[9, 1], 150)
        self.assertEqual(state.update(points, 0.401, 260, True)[1][9], 0)
        self.assertFalse(state.update(dancer(100)[1], 0.5, 260, True)[1].any())

    def test_no_prediction_after_cut_or_rewind(self):
        self.tracker = PairTracker("predict")
        self.step(0, dancer(140))
        self.step(0.04, dancer(142))
        self.image[:] = 200
        self.assertFalse(self.step(0.08))
        self.step(0.12, dancer(100))
        self.step(0.16, dancer(101))
        self.assertFalse(self.step(0.01))
        self.assertFalse(self.tracker.tracks)

    def test_draw_and_export_predictions_separately(self):
        self.tracker = PairTracker("predict")
        for i in range(3):
            self.step(i / 30, dancer(100 + i))
        obs = self.step(0.1)
        row = pose_record(obs[0])
        self.assertFalse(row["head_observed"])
        self.assertEqual(row["head_age_ms"], 33)
        self.assertIsNone(row["joints"]["left_elbow"])
        self.assertEqual(row["predicted_joints"]["left_elbow"][2], 33)
        self.assertTrue(draw(self.image, obs, 3)[50:].any())
        self.assertFalse(self.image.any())
        fresh = pose_record(self.step(0.14, dancer(104))[0])
        self.assertTrue(fresh["head_observed"])
        self.assertFalse(fresh["predicted_joints"])

    def test_motion_damps_noise_and_resets_after_gap(self):
        state = Motion()
        result = []
        for i in range(24):
            points = dancer(200 + (-1) ** i * 2)[1]
            out, age = state.update(points, i / 30, 260, False)
            self.assertFalse(age.any())
            result.append(out[9, 0])
        self.assertLess(np.std(result[8:]), 1.0)
        fresh = dancer(214)[1]
        np.testing.assert_array_equal(state.update(fresh, 2, 260, True)[0], fresh)

    def test_ten_fps_keeps_motion_matching_unless_partner_was_missing(self):
        self.step(0, dancer(140), dancer(240))
        with self.assertNoLogs(level="DEBUG"):
            self.step(0.1, dancer(142), dancer(238))
        self.step(0.2, dancer(144))
        with self.assertLogs(level="DEBUG") as events:
            self.step(0.3, dancer(146), dancer(234))
        self.assertTrue(any("Reacquiring" in msg and "missed=True" in msg for msg in events.output))

    def test_slow_live_frame_uses_only_primary_then_resumes(self):
        a, b = dancer(125), dancer(240)
        with patch("model.PoseModel") as factory:
            factory.side_effect = [lambda image: (a[0][None], a[1][None]), lambda image: (b[0][None], b[1][None])]
            engine = PoseEngine("first", "auto", None, "second", live=True)
        times = [0, 0.045, 1, 1.020, 2, 2.060]
        with patch("model.time.perf_counter", side_effect=times):
            with self.assertLogs(level="WARNING"):
                self.assertEqual(len(engine(self.image)[0]), 1)
            self.assertFalse(engine.fused)
            self.assertEqual(len(engine(self.image)[0]), 2)
            self.assertTrue(engine.fused)
            engine.live = False
            self.assertEqual(len(engine(self.image)[0]), 2)
            self.assertEqual(engine.skipped, 1)


if __name__ == "__main__":
    unittest.main()
