"""Подсчёт ACK в дуплексе по срезам, включая одновременную работу двух путей."""
import csv
from pathlib import Path
import tempfile
import unittest

from duplex import FIELDS, PATHS, measure


class DuplexTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path = Path(folder.name)/"test.csv"
        self.checks = self.path.with_suffix(".csv.checks.csv")
        with self.checks.open("w", newline="") as stream:
            out = csv.writer(stream)
            out.writerow(("case", "mask", "path", "side", "check", "actual", "passed"))
            for mask in (1, 2, 3):
                for side in (0, 1):
                    out.writerow(("bidirectional", mask, -1, side, "application goodput", 1000*mask+side, 1))
                    out.writerow(("bidirectional", mask, -1, side, "complete ordered delivery", 30, 1))
            out.writerow(("bidirectional", 3, 1, 0, "queue delay", 123456, 0))
        with self.path.open("w", newline="") as stream:
            out = csv.writer(stream)
            out.writerow(("phase", "mask", "path", "side", *FIELDS))
            for mask, link in PATHS:
                for side in (0, 1):
                    out.writerow(("warmup", mask, link, side, *([9000]*len(FIELDS))))
                    out.writerow(("steady", mask, link, side, 2000, 1, 120, 0, 0, 2, 1000, 0, 25000, 0, 25, 0))
                    out.writerow(("steady", mask, link, side, 3000, 0, 0, 2, 80, 3, 250, 1, 25000, 25, 25, 25))

    def test_sums_before_ratios(self):
        rows = list(measure(self.path))
        self.assertEqual(len(rows), 8)
        self.assertEqual([r["app"] for r in rows[-4:]], [3000, 3001, 3000, 3001])
        self.assertEqual([r["failed"] for r in rows[-4:]], [0, 0, 1, 0])
        for r in rows:
            self.assertEqual((r["cost"], r["ack_kbps"], r["hold"], r["size"]), (4.5, 36, 250, 40))
            self.assertEqual((r["repeat_kbps"], r["repeat_piggy_kbps"]), (8, 4))
            self.assertEqual((r["piggy"], r["separate"], r["retries"]), (40, 20, 1))

    def test_missing_drain_is_not_a_pass(self):
        lines = self.checks.read_text().splitlines()
        self.checks.write_text("\n".join(lines[:-2]))
        with self.assertRaisesRegex(ValueError, "неполный замер"):
            list(measure(self.path))


if __name__ == "__main__":
    unittest.main()
