"""Проверки сводок стенда, диагностики END, JOIN и учёта ресурсов."""

import io
import sqlite3
import tempfile
import unittest
from contextlib import closing, redirect_stdout
from pathlib import Path

from join_report import aggregate, db_windows, report, verify_members
from report import cpu_by_phase, interface_bytes
from scenario import Scenario


def sample(phase, time, cpu):
    return {"phase": phase, "nodes": {"n01": {"sample_ns": time * 1000000000, "cpu_ns": cpu * 1000000000}}}


class ReportTest(unittest.TestCase):
    def test_end_waits_for_delivery_even_when_boundary_is_known(self):
        stream = {"source": "a", "next_seq": 42, "ends": 0, "age_ms": 180, "signed_last": 60,
                  "missing_at_next": [1], "paths": [
                      {"sub": 0, "seq": 60, "nodes": ["a", "c"]},
                      {"sub": 1, "seq": 47, "nodes": ["a", "b", "c"], "receive_rate": 5700, "source_rate": 17000}]}
        snapshot = {"n01": {"node": "a", "streams": []}, "n02": {"node": "b", "streams": []},
                    "n03": {"node": "c", "streams": [stream]}}
        expected = [("n01", "a", {"n03"})]
        text = Scenario.end_report(snapshot, expected)
        self.assertIn("next=42 signed_last=60", text)
        self.assertIn("missing_at_next=[1]", text)
        self.assertIn("sub=1 last_seq=47 last_path=n01->n02->n03 receive_Bps=5700 source_Bps=17000", text)
        self.assertNotIn("sub=0", text)
        stream["ends"] = 1
        self.assertFalse(any(Scenario.pending_ends(snapshot, expected)))

    def test_end_without_more_published_data(self):
        snapshot = {"n01": {"node": "a", "streams": [{"source": "a", "generated": 42}]},
                    "n02": {"node": "b", "streams": [{"source": "a", "next_seq": 42, "ends": 0, "age_ms": 5,
                                                     "missing_at_next": [0, 1]}]}}
        text = Scenario.end_report(snapshot, [("n01", "a", {"n02"})])
        self.assertIn("next=42 signed_last=unknown generated=42", text)
        self.assertIn("waiting_for=END_event", text)
        self.assertNotIn("missing_at_next", text)

    def test_end_reports_only_subscribed_viewers_of_each_source(self):
        snapshot = {"n01": {"node": "a", "streams": []}, "n02": {"node": "b", "streams": []},
                    "n03": {"node": "c", "streams": [{"source": "a", "ends": 1},
                                                     {"source": "b", "ends": 0, "next_seq": 20, "age_ms": 30}]}}
        expected = [("n01", "a", {"n03"}), ("n02", "b", {"n01", "n03"})]
        text = Scenario.end_report(snapshot, expected)
        self.assertIn("n02 -> n01 no stream", text)
        self.assertIn("n02 -> n03 next=20 signed_last=unknown", text)
        self.assertNotIn("n01 ->", text)

    def test_join_survives_restart(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "events.jsonl").write_text('{"stage":"channel_created","t":1}\n')
            node = root / "n02"
            node.mkdir()
            (node / "utun-before-restart-123.log").write_text("JOIN finish result=0\nDB window t=10 job=first n=2\n")
            (node / "utun.log").write_text("DB window t=20 job=second n=3\n")
            output = io.StringIO()
            with redirect_stdout(output):
                report(root, [], 0, 1)
            self.assertIn("successful_nodes=1 failed_attempts=0", output.getvalue())
            self.assertRegex(output.getvalue(), r"TOTAL\s+5\s+0\b")

    def test_membership_includes_wal_and_checks_keys_even_at_same_count(self):
        channel, key, wrong = "ab" * 32, "01" * 32, "02" * 32
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            directory = root / "n01" / "db"
            directory.mkdir(parents=True)
            with closing(sqlite3.connect(directory / "chats.db", isolation_level=None)) as db:
                db.execute("PRAGMA journal_mode=WAL")
                db.execute(f"CREATE TABLE peers_{channel}(ed25519_pubkey,record_state,admitted,deleted,identity_verified)")
                insert = f"INSERT INTO peers_{channel} VALUES(?,0,1,0,?)"
                db.execute(insert, (bytes.fromhex(wrong), 0))
                db.execute(insert, (bytes.fromhex(key), 1))
                self.assertTrue((directory / "chats.db-wal").exists())
                with redirect_stdout(io.StringIO()):
                    verify_members(root, 1, channel, {key: "n01"})
                with self.assertRaisesRegex(ValueError, "n01.*" + key):
                    verify_members(root, 1, channel, {wrong: "n01"})
                db.execute(insert, (bytes.fromhex(key), 1))
                with self.assertRaisesRegex(ValueError, "лишние ключи.*" + key):
                    verify_members(root, 1, channel, {key: "n01"})
                with self.assertRaisesRegex(ValueError, "2 разных узлов"):
                    verify_members(root, 2, channel, {key: "n01"})

    def test_db_windows_keep_maxima_and_sum_durations(self):
        lines = [
            "other log line",
            "DB window t=10 span_us=10 job=skip n=1 peak=9 max_wait_us=31",
            "DB window t=20 span_us=10 job=member read n=2 peak=4 max_wait_us=6 work_us=8",
            "DB window t=20 span_us=10 job=save n=1 peak=2 max_wait_us=7 work_us=1",
            "DB window t=30 span_us=10 job=member read n=1 peak=3 max_wait_us=2 work_us=3",
            "DB window t=40 span_us=10 job=skip n=1 peak=9 max_wait_us=31",
        ]
        costs = aggregate(db_windows(lines, 10, 30))
        self.assertEqual(costs["TOTAL"], {"n": 4, "peak": 4, "max_wait_us": 7, "work_us": 12})
        self.assertEqual(costs["member read"], {"n": 3, "peak": 4, "max_wait_us": 6, "work_us": 11})
        self.assertNotIn("skip", costs)

    def test_weighted_cpu_and_phase_boundary(self):
        measured = cpu_by_phase([sample("baseline", 1, 0), sample("baseline", 2, 0.5),
                                 sample("baseline", 5, 0.8), sample("fault", 10, 4.8), sample("fault", 12, 5)])
        self.assertEqual(measured["baseline"]["n01"], {"core_percent": 20, "sampled_seconds": 4})
        self.assertEqual(measured["fault"]["n01"], {"core_percent": 10, "sampled_seconds": 2})

    def test_counter_reset_is_an_error(self):
        with self.assertRaisesRegex(ValueError, "non-monotonic"):
            cpu_by_phase([sample("baseline", 1, 3), sample("baseline", 2, 1)])

    def test_single_sample_has_no_measured_interval(self):
        self.assertEqual(cpu_by_phase([sample("baseline", 1, 3)]), {})

    def test_ingress_ifb_not_counted_twice(self):
        links = [{"ifname": name, "stats64": {"tx": {"bytes": tx}, "rx": {"bytes": rx}}}
                 for name, tx, rx in [("lo", 3, 3), ("ifb0", 7, 9), ("eth0", 11, 13)]]
        self.assertEqual(interface_bytes({"n01": {"links": links}}, "n01"), {"tx": 11, "rx": 13})


if __name__ == "__main__":
    unittest.main()
