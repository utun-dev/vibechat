"""Проверки парного сравнения и защиты от несовместимых серий."""
import csv
from pathlib import Path
import tempfile
import threading
import unittest
from unittest.mock import patch

from compare import aggregate, compare, differences
from requirements import run_batch


class ComparisonTest(unittest.TestCase):
    def test_controller_pairs_keep_cpu_and_order(self):
        state = threading.local()

        def bind(pid, cpus):
            self.assertEqual(pid, 0)
            state.cpu, = cpus

        def measure(job, profile, adaptive, causes):
            return job, state.cpu, adaptive, causes

        with patch("requirements.os.sched_setaffinity", bind), patch("requirements.run", measure):
            for adaptive, causes in ((False, False), (True, False), (True, True)):
                result = run_batch(range(7), [2, 4, 6], adaptive=adaptive, causes=causes)
                self.assertEqual(result, [(i, [2, 4, 6][i % 3], adaptive, causes) for i in range(7)])

    def test_paired_median_is_not_difference_of_medians(self):
        rows = [[{"app": str(x)} for x in values] for values in ((1, 21, 4), (20, 19, 20), (30, 29, 28))]
        summary = aggregate("app", [differences(pair, "app") for pair in rows])
        self.assertEqual((summary["base"], summary["test"], summary["delta"]), (20, 21, -1))
        self.assertEqual((summary["better"], summary["worse"], summary["noise"]), (1, 2, 2))
        self.assertEqual((summary["control"], summary["better_both"], summary["worse_both"], summary["control_n"]), (20, 1, 1, 3))

    def test_zero_time_and_unreached_target(self):
        rows = [[dict(stable="1", stable_ms="0"), dict(stable="1", stable_ms="20")],
                [dict(stable="0", stable_ms=""), dict(stable="1", stable_ms="30")]]
        hits = aggregate("stable", [differences(pair, "stable") for pair in rows])
        times = aggregate("stable_ms", [differences(pair, "stable_ms") for pair in rows])
        self.assertEqual((hits["base"], hits["test"], hits["better"]), (1, 2, 1))
        self.assertEqual((times["n"], times["runs"], times["delta"], times["worse"]), (1, 2, 20, 1))
        self.assertIsNone(times["noise"])
        self.assertIsNone(times["control"])
        self.assertEqual(times["control_n"], 0)
        self.assertIsNone(aggregate("stable_ms", [differences(rows[1], "stable_ms")])["delta"])

    def test_unmatched_inputs(self):
        with tempfile.TemporaryDirectory() as name:
            a, b = [Path(name)/v for v in ("base", "test")]
            row = dict(case="9.55", mode="speed", seed="1", source=0, load=0, real=True, full=False,
                       id="test", result=0, affinity="[1]")

            def series(folder, *rows):
                with (folder/"runs.csv").open("w") as f:
                    writer = csv.DictWriter(f, fieldnames=row)
                    writer.writeheader()
                    writer.writerows(rows)

            for folder in (a, b):
                (folder/"test").mkdir(parents=True)
                (folder/"test/plan.txt").write_text(folder.name)
                series(folder, row)
            with self.assertRaisesRegex(ValueError, "планы"):
                compare([a, b])
            (b/"test/plan.txt").write_text(a.name)
            for key, value, reason in (("seed", 3, "непарная"), ("affinity", "[2]", "CPU"), ("result", 1, "ошибка")):
                series(b, {**row, key: value})
                with self.assertRaisesRegex(ValueError, reason):
                    compare([a, b])
            row.update(source=1500, mode="latency", title="Video")
            for folder in (a, b):
                series(folder, row)
            with patch("compare.trace", return_value=[]) as trace:
                compare([a, b])
                self.assertEqual([call.args[1] for call in trace.call_args_list], [True, True])
            series(b, row, row)
            with self.assertRaisesRegex(ValueError, "неоднозначная"):
                compare([a, b])
