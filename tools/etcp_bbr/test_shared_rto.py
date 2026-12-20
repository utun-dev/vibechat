"""Проверка границ замера и разделения RTO на общей очереди."""
from pathlib import Path
import tempfile
import unittest

from shared_rto import measure


class SharedRtoTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.samples = Path(tmp.name) / "in01.csv"
        self.samples.write_text(
            "clock_origin_ns,time_ns,app_rx_bytes,data_attempts,retries_sent,rto,rto_logical_acked,"
            "gap_losses,max_attempt,peak_seq,resets,reinit\n"
            "100,0,264,0,1,1,0,0,0,0,0,0\n"
            "100,1000000000,528,5,3,5,1,0,3,7,0,0\n")
        self.events = self.samples.with_suffix(".csv.rto")
        self.events.write_text("seq,logical_acked\n7,0\n7,0\n8,0\n7,1\n")

    def test_warmup_and_logical_ack(self):
        row = measure(self.samples)
        self.assertEqual((row["delivered"], row["attempts"], row["retries"]), (264, 5, 2))
        self.assertEqual((row["pending_rto"], row["acked_rto"], row["peak_rto"]), (3, 1, 2))
        self.assertEqual((row["max_attempt"], row["peak_seq"]), (3, 7))

    def test_missing_event(self):
        self.events.write_text("seq,logical_acked\n7,0\n")
        with self.assertRaisesRegex(ValueError, "RTO events"):
            measure(self.samples)


if __name__ == "__main__":
    unittest.main()
