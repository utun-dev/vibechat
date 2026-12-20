"""Проверка сведения двух сторон передачи и журнала до перезапуска."""

import csv
import json
import tempfile
import unittest
from collections import Counter, defaultdict
from pathlib import Path

from media import balanced_join, topology
from media_inflight import packet_rows, records, slices
from media_report import (Uplink, coordination, piece_history, allocation_metrics, data_participants, delivery_score, disruption_lanes, distribution,
                          first_copy, progress_frame,
                          lane_startup, piece_spread, relay_balance, relay_startup, report, scenario_pauses, search_load, sequential_stripes,
                          seed_continuations, source_coverage, startup_times, timeline_stripes, write_progress, receiver_capacity, slot_notices, branch_progress,
                          ingress_samples, ingress_at, ingress_diagnostics, add_probe_paths, add_pending_connections, write_csv, write_planner)


class MediaReportTest(unittest.TestCase):
    def test_controller_is_not_a_file_endpoint(self):
        nodes = {key: {} for key in ("author", "leader", "relay", "client")}
        names = {"key": "leader"}
        participants = data_participants(nodes, "author", "leader", ["relay", "client"], names, [
            dict(node="author", event="plan_leader", peer="key"), dict(node="leader", event="plan_edge", peer="relay", receiver="client")])
        self.assertEqual(set(participants), {"author", "relay", "client"})
        self.assertIn("leader", nodes)
        self.assertIs(data_participants(nodes, "author", None, [], {}, []), nodes)
        for event in (dict(node="leader", event="begin"), dict(node="author", event="plan_leader", peer="relay"),
                      dict(node="leader", event="plan_edge", receiver="key", peer="relay"),
                      dict(node="leader", event="plan_edge", receiver="client", peer="key")):
            with self.assertRaises(ValueError):
                data_participants(nodes, "author", "leader", ["relay", "client"], names, [event])

    def test_planner_exclusive_modes_across_blocks(self):
        events = []
        def add(event, **fields):
            events.append(dict(node="r", file="f", time_s=len(events), event=event, **fields))

        add("begin", author="a", mode="managed")
        add("request", id="start", peer="a", kind="check")
        add("plan_select", peer="s")
        add("request", id="bad_probe", peer="other", kind="check")
        add("plan_mode", mode="local", block=-1)
        add("request", id="local", peer="other", kind="primary", block=1)
        add("request", id="bad_plan", peer="other", kind="extra", block=0)
        add("assigned", id="bad_plan", planned="1", receiver="r", peer="other", block=0, mask=2, repair=0)
        add("plan_mode", mode="managed", block=-1)
        add("request", id="plan", peer="other", kind="extra", block=1)
        add("assigned", id="plan", planned="1", receiver="r", peer="other", block=1, mask=2, repair=0)
        with tempfile.TemporaryDirectory() as folder:
            result = write_planner(Path(folder), events, {})["modes"]
            with (Path(folder) / "plan_modes.csv").open() as stream:
                self.assertEqual([r["id"] for r in csv.DictReader(stream) if r["id"]], ["bad_probe", "bad_plan"])
        self.assertEqual(result, dict(fallback=["r"], resumed=["r"], violations=2, author_requests=1,
                                      local_requests=1, planned_requests=1))

    def test_planner_decisions_and_actual_data(self):
        rows = [dict(node="r", event="plan_select"), dict(node="r", event="plan_try", decision="limit"),
                dict(node="r", event="plan_local")]
        for uid in ("rejected", "confirmed", "actual"):
            rows.append(dict(time_s=1, node="r", receiver="r", peer="s", event="assigned", block=0, mask=2,
                             planned="1", id=uid, repair="1"))
        with tempfile.TemporaryDirectory() as folder:
            result = write_planner(Path(folder), rows, {"rejected": dict(reserve="1"),
                                   "confirmed": dict(reserve="1", granted_us=11, confirm_us=12),
                                   "actual": dict(first_us=20)})
            with (Path(folder) / "planned.csv").open() as stream:
                self.assertEqual([r["first_data"] for r in csv.DictReader(stream)], ["0", "0", "1"])
        self.assertEqual(result["decisions"], {"limit": 1})
        self.assertEqual(result["autonomous"], ["r"])
        self.assertEqual((result["reservations"], result["granted"], result["replacements_started"]), (2, 1, 1))

    def test_plan_feedback_distinguishes_senders_and_unfinished_status(self):
        sample = dict(file="f", block=0, serial="15", rc="0", peer="n02", time_s=1, event="plan_status")
        rows = [dict(sample, node=name) for name in ("n02", "n03", "n04")]
        rows += [dict(sample, node="n02", peer="n03", event="plan_seen", time_s=3.5, rc="1", reserved=1, want=2, repair=0),
                 dict(sample, node="n02", peer="n03", event="plan_lag", time_s=3.5, mask=1, child="abcd", ready=5,
                      acked=2, growth=2, span_ms=1000, idle_ms=2000),
                 dict(sample, node="n02", peer="n08", receiver="n03", event="plan_edge", time_s=3.51, report="15", serial="42")]
        with tempfile.TemporaryDirectory() as folder:
            result = write_planner(Path(folder), rows, {})
            with (Path(folder) / "plan_feedback.csv").open() as stream:
                status = {r["node"]: r for r in csv.DictReader(stream)}
        feedback = result["feedback"]
        self.assertEqual((feedback["matched"], feedback["median_ms"], feedback["p90_ms"], feedback["over_2s"]), (1, 2500, 2500, 1))
        self.assertEqual((status["n03"]["recommendations"], status["n03"]["growth"]), ("1", "2"))
        self.assertEqual((status["n04"]["received_s"], status["n02"]["delay_ms"]), ("", ""))

    def test_plan_return_age_separates_receipts_and_expired_advice(self):
        status = dict(node="n04", peer="n02", file="f", block=0, serial="1", rc="0", time_s=1, event="plan_status", want=3, repair=0)
        reply = dict(status, event="plan_received", serial="10", report="1", count=0, age_ms=200, decision="fresh")
        rows = [status, dict(status, node="n02", peer="n04", event="plan_seen", time_s=1.1, reserved=0), reply,
                dict(reply, serial="11", count=1, age_ms=350), dict(reply, serial="12", count=2, age_ms=2000, decision="late"),
                dict(reply, node="n02", count=3)]
        with tempfile.TemporaryDirectory() as folder:
            feedback = write_planner(Path(folder), rows, {})["feedback"]
            with (Path(folder) / "plan_feedback.csv").open() as stream:
                status = next(csv.DictReader(stream))
        self.assertEqual(feedback["median_ms"], 100)
        self.assertEqual(feedback["replies"], dict(fresh_replies=2, fresh_edges=1, late_replies=1, late_edges=2))
        self.assertEqual((status["first_reply_ms"], status["last_reply_ms"], status["late_edges"]), ("200", "2000", "2"))

    def test_plan_recommendation_uses_latest_need_at_decision(self):
        status = dict(node="n04", peer="n02", file="f", block=0, serial="1", rc="0", time_s=1, event="plan_status", want=3, repair=48)
        seen = dict(status, node="n02", peer="n04", event="plan_seen", time_s=3.1, rc="1", reserved=48)
        edge = dict(status, node="n02", peer="n08", receiver="n04", event="plan_edge", time_s=3.2, report="1", serial="5", mask=16)
        rows = [status, dict(status, serial="2", time_s=2, want=0, repair=32),
                dict(status, block=1, time_s=2.1), seen, edge, dict(edge, mask=48),
                dict(seen, serial="2", time_s=4, want=0, repair=32), dict(edge, report="2", serial="6", time_s=4.1, mask=32),
                dict(status, serial="3", time_s=4.2, want=0, repair=0)]
        with tempfile.TemporaryDirectory() as folder:
            feedback = write_planner(Path(folder), rows, {})["feedback"]
            with (Path(folder) / "plan_feedback.csv").open() as stream:
                first = next(csv.DictReader(stream))
        self.assertEqual((first["compared"], first["unrequested"]), ("2", "1"))
        self.assertEqual(feedback["advice"]["over_2s"], dict(compared=2, unrequested=1))
        self.assertEqual(feedback["advice"]["within_2s"], dict(compared=1, unrequested=0))

    def test_balanced_join(self):
        nodes = topology(50)
        parents = balanced_join(nodes, 2)
        direct = {n.name for n in nodes[3:]} - parents.keys()
        self.assertEqual(len(direct), 16)
        self.assertEqual(set(parents.values()), direct)
        self.assertEqual(sorted(Counter(parents.values()).values()), [1] + [2] * 15)
        self.assertTrue(all(not n.nat and n.client_type == 1 for n in nodes if n.name in direct))

    def test_balanced_join_small(self):
        self.assertEqual(balanced_join(topology(3), 2), {})
        self.assertEqual(balanced_join(topology(4), 2), {})
        self.assertEqual(balanced_join(topology(7), 0), {"n04": "n02", "n05": "n03", "n06": "n02", "n07": "n03"})

    def test_inflight_bbr_probe(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "n01"
            path.mkdir()
            (path / "utun.log").write_text(
                "MD_FLIGHT t=103 kind=bbr peer=ab conn=000c gen=0 link=1 action=plan-window base=500 planned=4336\n"
                "MD_FLIGHT t=108 kind=bbr peer=ab conn=000c gen=0 link=1 action=window-accepted base_before=500 base=1200000\n")
            (Path(folder) / "n02").mkdir()
            (Path(folder) / "n02/utun.log").touch()
            first, second = records(Path(folder), {"aa": "n01", "ab": "n02"}, 100, 110)
            self.assertEqual((first[0], first[1]["planned"], first[1]["conn"]), ("bbr", 4336, "000c"))
            self.assertEqual((second[1]["peer"], second[1]["action"], second[1]["base"], second[1]["t"]),
                             ("n02", "window-accepted", 1200000, 8))

    def test_inflight_windows(self):
        # Уменьшение окна возможно, когда ранее отправленные байты ещё в пути.
        key = dict(t=42, node="a", conn="c1", gen=2)
        c = dict(**key, send=800, ack=3000, used=3800, limit=3500)
        active = dict(**key, init=1, up=1, retiring=0, used=3000, limit=2000)
        down = dict(**key, init=0, up=0, retiring=0, used=0, limit=1500)
        events = [("conn", c), ("link", active), ("link", down)]
        row = dict(slices(events))["conn"]
        self.assertEqual((row["up_limit"], row["down_limit"], row["flight"]), (2000, 1500, 3000))
        with self.assertRaisesRegex(ValueError, "orphan link"):
            list(slices(events[:1] + [("link", dict(active, gen=3))]))
        with self.assertRaisesRegex(ValueError, "unacked mismatch"):
            list(slices([("conn", dict(c, used=4000))]))

    def test_inflight_packet_retries_and_cutoff(self):
        # Тот же seq в другой эпохе, повтор через другого соседа, приход к посреднику до таймаута.
        a = dict(node="a", dst="c", t=200, bytes=4096, wait_us=100)
        admits = {("e1", 0): a, ("e2", 0): dict(a, t=700)}
        hops = {("e1", 0): [dict(node=n, peer=p, dir=d, t=t, depth=h) for n, p, d, t, h in (
                    ("b", "a", "rx", 350, 1), ("a", "b", "tx", 201, 1), ("b", "c", "tx", 360, 2),
                    ("a", "c", "tx", 390, 1), ("c", "a", "rx", 430, 1), ("c", "b", "rx", 500, 2))],
                ("e2", 0): [dict(node="a", peer="b", dir="tx", t=701, depth=1)]}
        first, second = packet_rows(admits, hops, 900)
        self.assertEqual((first["depth"], first["attempts"], first["duration_us"]), (2, 2, 330))
        self.assertIsNone(second["first_rx_us"])
        self.assertEqual(second["duration_us"], 300)

    def test_branch_progress_separates_first_copy_and_delivery(self):
        lane = dict(time_s=2, block="0", lane=1, holder="slow", receiver="dst")
        base = dict(block=0, lane=1, part=9, holder="owner", path="")
        paths = [dict(base, time_s=1, receiver="slow"), dict(base, time_s=1.5, receiver="dst", part=1),
                 dict(base, time_s=2.2, receiver="other", block=1), dict(base, time_s=3, receiver="relay"),
                 dict(base, time_s=6, receiver="dst", holder="relay", path="owner>relay>dst")]
        branch_progress([lane], paths)
        self.assertEqual((lane["next_part"], lane["first_node"], lane["outside_ms"]), (9, "relay", 1000))
        self.assertEqual((lane["via"], lane["next_data_ms"], lane["gap_ms"]), ("relay", 4000, 4500))
        branch_progress([lane], [dict(base, time_s=0.5, receiver="relay")] + paths[:2])
        self.assertEqual(lane["outside_ms"], 0)
        self.assertIsNone(lane["next_data_ms"])

    def test_capacity_changes_and_completion(self):
        rows = [dict(node=n, state="receiving", time_s=t, received_bytes=v)
                for n, t, v in (("fast", 1, 500), ("slow", 1, 300), ("fast", 2, 750), ("slow", 2, 600), ("fast", 3, 750))]
        nodes = {"fast": dict(down_Bps=1000, rx_100_s=1.5), "slow": dict(down_Bps=1000)}
        changes = {"slow": [(600000, 200), (1600000, 1000)]}
        samples = {"fast": [(100000, 10), (1100000, 960), (1600000, 1210)]}
        out, total = receiver_capacity(rows, nodes, changes, 100000, {"slow"}, samples)
        self.assertEqual([r["budget_bytes"] for r in out], [1000, 600, 500, 600])
        self.assertEqual([r["wire_pct"] for r in out], [95, None, 50, None])
        self.assertEqual([r["reduced"] for r in out], [0, 1, 0, 1])
        self.assertEqual((out[2]["start_s"], out[2]["stop_s"]), (1, 1.5))
        self.assertEqual(total, dict(healthy=1, excluded=["slow"], mean_pct=50, p10_pct=50))
        self.assertEqual(out[-1]["cumulative_pct"], 50)

    def test_ingress_interpolation_and_missing_samples(self):
        path = self.root / "ingress.csv"
        self.assertFalse(ingress_samples(path))
        path.write_text("t_us,node,rx_bytes\n100000,n02,500\n100000,n03,200\n200000,n02,900\n700000,n02,900\n")
        series = ingress_samples(path)["n02"]
        self.assertEqual([ingress_at(series, us) for us in (0, 150000, 200000, 500000, 700000, 700001)],
                         [None, 700, 900, None, 900, None])
        for bad in ("700000,n02,950", "800000,n02,10"):
            path.write_text("t_us,node,rx_bytes\n700000,n02,900\n" + bad)
            with self.assertRaisesRegex(ValueError, "n02"):
                ingress_samples(path)

    def test_ingress_separates_busy_and_unloaded_without_false_alarms(self):
        data = [(0, 0), (30, 20), (80, 29), (105, 30), (None, 5), (10, 0), (5, 0), (8, 0)]
        snapshots, capacity = [], []
        for i, (wire, useful) in enumerate(data, 1):
            duration = .1 if i == 8 else 1
            snapshots.append([str(i), "n02", 0, 1000, 0, 0, 0, "waiting", "", ""])
            capacity.append(dict(time_s=i, node="n02", active_s=duration, reduced=int(i == 6),
                                 wire_pct=wire, useful_pct=useful, budget_bytes=1000*duration, new_bytes=10*useful))
        write_csv(self.root / "capacity.csv", capacity)
        actions = {"n02": [(0, "start", False), (1, "boundary", True), (1.01, "next", False)]}
        waits = {(2, "n02"): ["CHECK n01 1.800 с"]}
        points = ingress_diagnostics(self.root, snapshots, [], {"n02": [[6.2, 6.5]]}, actions, waits)
        self.assertEqual([r[4] for r in points], ["critical", "low", "busy", "ok", "unknown", "reduced", "paused", "short"])
        with (self.root / "rx_intervals.csv").open() as source:
            rows = list(csv.DictReader(source))
        self.assertEqual([row["actions"] for row in rows[:2]], ["start | boundary", "next"])
        self.assertEqual([row["route_returns"] for row in rows[:2]], ["1", "0"])
        log = (self.root / "rx_low.log").read_text()
        self.assertIn("CHECK n01 1.800 с", log)
        self.assertEqual(log.count("eth0="), 3)
        self.assertIn("busy eth0=80.0%", log)
        self.assertIn("critical eth0=0.0%", log)

    def test_probe_path_requires_relay_rx_and_separates_retries(self):
        write_csv(self.root / "probe_routes.csv", [dict(id="q", receiver="n05")])
        hops = [("tx", "n04", "n03", 1), ("rx", "n03", "n04", 1), ("tx", "n03", "n08", 2),
                ("rx", "n08", "n03", 2), ("tx", "n08", "n03", 3), ("tx", "n04", "n08", 1),
                ("tx", "n08", "n04", 2), ("tx", "n04", "n05", 1)]
        write_csv(self.root / "route_events.csv", [dict(time_s=i, id="q", leg="reply", epoch="e", seq=1,
                  stage=stage, node=node, peer=peer, depth=depth) for i, (stage, node, peer, depth) in enumerate(hops)])
        actions = defaultdict(list)
        add_probe_paths(self.root, actions, 6)
        self.assertEqual([t for t, _, _ in actions["n05"]], [0, 2, 4, 5])
        self.assertEqual([t for t, _, loop in actions["n05"] if loop], [4])
        self.assertIn("n04 → n03 → n08 → n03", actions["n05"][2][1])

    def test_connections_stop_waiting_on_up_or_replacement(self):
        opened = dict(receiver="n02", time_s=.65, supplier="n01")
        write_csv(self.root / "cm_candidates.csv", [dict(opened, up_ms=1350, close_ms=3000),
                   dict(opened, supplier="n04", close_ms=310), dict(opened, supplier="n03", time_s=2)])
        waits = defaultdict(list)
        add_pending_connections(self.root, [1, 2, 2.5], waits)
        self.assertEqual(waits, {(1, "n02"): ["conn_mgr n01 0.350 с"], (2, "n02"): ["conn_mgr n03 0.000 с"],
                                 (2.5, "n02"): ["conn_mgr n03 0.500 с"]})

    def test_slot_notice_tracks_requests_and_unique_data(self):
        offer = dict(time_s=1, id="a", event="slot_offer", node="n02", peer="n03", mask=2, elapsed_ms=120, control_bytes=98)
        events = [dict(offer, event="slot_wait"), offer, dict(offer, event="slot_received", decision="cm_wait"),
                  dict(offer, time_s=1.1, event="slot_use", previous_id="a", id="b")]
        chunks = [dict(id="b", time_s=t, new_bytes=n) for t, n in [(1.2, 0), (1.3, 4096), (2.1, 4096)]]
        rows, total = slot_notices(events, chunks, 2)
        self.assertEqual((total["requests"], total["useful"], total["useful_bytes"]), (1, 1, 4096))
        self.assertEqual((rows[0]["request_ms"], rows[0]["first_ms"]), (100, 300))

    def test_search_load(self):
        a = dict(event="cm_open", receiver="n02", peer="n01", time_s="0.99")
        q = dict(a, event="catalog_request", id="a")
        rows = [a, a, dict(a, time_s="1.01", receiver="n03"), dict(a, time_s="1.99", receiver="n04"),
                q, dict(q, block="1"), dict(a, event="recommend", position="2"), dict(a, event="first", time_s="3")]
        loads, totals, waits = search_load(rows, "n01", 2)
        self.assertEqual(waits, [])
        self.assertEqual(len(loads), 3)
        self.assertNotIn("recommend", totals)
        self.assertEqual(totals["recommend_all"]["count"], 1)
        self.assertEqual(totals["catalog_request"]["count"], 1)
        self.assertEqual(totals["cm_open"]["author_count"], 4)
        self.assertEqual(totals["cm_open"]["author_peak_1s"], 2)
        self.assertEqual(totals["cm_open"]["peak_end_s"], 1.01)

    def test_recommendations_for_all_positions_count_different_receivers(self):
        a = dict(event="recommend", node="n02", receiver="n03", peer="n05", time_s="1", position="1")
        rows = [a, dict(a, peer="n06", position="2"), dict(a, node="n07", peer="n06", time_s="1.1"),
                dict(a, receiver="n04", time_s="1.2", peer="n06", position="2"),
                dict(a, receiver="n08", time_s="2.1", peer="n06", position="2"), dict(a, position="", count="0")]
        _, totals, _ = search_load(rows, "n01", 2)
        self.assertEqual(totals["recommend"]["count"], 2)
        self.assertEqual(totals["recommend"]["peak_1s"], 1)
        self.assertEqual(totals["recommend_all"]["count"], 4)
        self.assertEqual(totals["recommend_all"]["peak_1s"], 2)
        self.assertEqual(totals["recommend_all"]["supplier"], "n06")

    def test_repeat_offers_only_count_distinct_receivers_and_same_occupied_lane(self):
        a = dict(event="grant", node="n02", receiver="n03", peer="n03", time_s="1", file="f", block="0",
                 selected="3", used="3", mode="1", check="1")
        b = dict(a, time_s="1.1", receiver="n04", peer="n04", mode="2")
        rows = [a, a, dict(b, selected="4"), dict(b, file="g"), dict(b, block="1"), dict(b, mode="0"), dict(b, check="0"),
                b, dict(a, time_s="1.3"), dict(b, time_s="1.4", selected="0"), dict(b, time_s="2.1")]
        _, totals, _ = search_load(rows, "n01", 2)
        self.assertEqual(totals["offer"]["count"], 7)
        self.assertEqual(totals["repeat_offer"]["count"], 6)
        self.assertEqual(totals["overlap_offer"]["count"], 1)
        self.assertEqual(totals["overlap_offer"]["supplier"], "n02")
        _, totals, _ = search_load([dict(a, node="n01", check="2"), dict(b, node="n01", check="2", time_s="1.4")], "n01", 2)
        self.assertEqual(totals["overlap_offer"]["author_count"], 1)
        _, totals, _ = search_load([dict(a, used="0"), dict(b, used="0"), dict(a, time_s="1.15")], "n01", 2)
        self.assertEqual(totals["overlap_free"]["count"], 1)
        self.assertEqual(totals["repeat_offer"]["count"], 1)
        self.assertNotIn("overlap_offer", totals)

    def test_piece_spread(self):
        # Первый получатель вне зачёта. Повтор и часть после дедлайна не повышают охват.
        a = dict(block=0, receiver="slow", end=4096, new_bytes=4096, time_s=1)
        data = [a, dict(a, time_s=2, receiver="a", end=1024, new_bytes=1024),
                dict(a, time_s=3, receiver="a", new_bytes=3072), dict(a, time_s=4, receiver="a", new_bytes=0),
                dict(a, time_s=5, receiver="b"), dict(a, time_s=6, receiver="c"),
                dict(a, time_s=7, receiver="b", end=9*4096), dict(a, time_s=8, receiver="a", block=1, end=17, new_bytes=17),
                dict(a, time_s=11, receiver="c", end=10*4096)]
        rows, stats = piece_spread(data, [17*4096, 17], {"a", "b", "c"}, 10)
        self.assertEqual((stats["parts"], stats["issued"], stats["reached_50"], stats["reached_90"]), (18, 3, 1, 1))
        self.assertEqual((rows[0]["first"], rows[0]["received"], rows[0]["to_50_s"], rows[0]["to_90_s"]), ("slow", 3, 4, 5))
        self.assertEqual((rows[8]["first"], rows[8]["gap_s"], rows[16]["pending_s"]), ("b", 6, 3))
        self.assertEqual((rows[1]["pending_s"], rows[9]["pending_s"], rows[17]["first_s"]), (10, None, 8))
        self.assertEqual((stats["max_gap_s"], stats["max_pending_s"]), (8, 10))

    def test_lane_startup(self):
        a = dict(receiver="n02", new_bytes="4096", time_s="1", lane="0", block="0")
        rows = [a, dict(a, lane="1", time_s="2"), dict(a, block="1", time_s="3", new_bytes="0"),
                dict(a, block="1", time_s="4", new_bytes="1"), dict(a, receiver="n03", time_s="9")]
        starts, totals = lane_startup(rows, [8192, 1], {"n02", "n03"}, 5)
        self.assertEqual(starts[0]["all_s"], 4)
        self.assertEqual(starts[1]["started"], 0)
        self.assertEqual(totals["all_started"], 1)
        self.assertIsNone(totals["last_all_s"])

    def test_relay_startup(self):
        a = dict(receiver="n02", holder="n01", new_bytes="4096", time_s="1", id="a")
        b = dict(a, receiver="n03", holder="n02", time_s="4", id="b")
        chunks = [a, dict(b, new_bytes="0", time_s="2"), b, dict(b, time_s="5"),
                  dict(b, holder="n04", time_s="5"), dict(b, holder="n03", time_s="6")]
        s = dict(peer="n02", time_s="0", event="candidate")
        q = dict(s, event="request", kind="check", id="q")
        search = [s, q, dict(s, time_s="1", hint_mask="1"), dict(s, event="offer", time_s="1.1", ready="0"),
                  dict(s, event="offer", time_s="1.2", ready="1"), dict(s, time_s="2", event="cm_open"),
                  dict(s, event="cm_event", event_code="0", time_s="2.1"), dict(q, time_s="2.2", kind="extra", id="lost"),
                  dict(q, time_s="3", kind="extra", id="b"), dict(q, time_s="4.1"), dict(q, peer="n03", time_s="5"),
                  dict(q, peer="n03", time_s="6")]
        (active, idle, excluded), total = relay_startup(chunks, search, ["n02", "n03", "n04"], ["n04"], 5)
        self.assertEqual(total, dict(recipients=2, active=1, median_rx_to_tx_s=3))
        self.assertEqual((active["known_s"], active["hint_s"], active["offer_s"], active["open_s"], active["up_s"]), (0, 1, 1.2, 2, 2.1))
        self.assertEqual((active["request_s"], active["served_request_s"], active["first_tx_s"], active["first_receiver"]), (2.2, 3, 4, "n03"))
        self.assertEqual((active["checks"], active["offers"], active["opens"], active["requests"], active["delivered"]), (1, 1, 1, 2, 8192))
        self.assertEqual((idle["checks"], idle["delivered"], idle.get("first_tx_s")), (1, 0, None))
        self.assertEqual((excluded["scored"], excluded["first_tx_s"]), (0, 5))

    def test_relay_balance(self):
        frames = [["0.5", node, "4096", "8200", "4096", "8192", "", "receiving", "n01=4096", ""] for node in ("n02", "n03")]
        lanes = [["0.5", node, "0", i, n, 0, current, "", size, "n04"] for node, i, n, current, size in (
            ("n02", 0, 0, "n01", 4096), ("n02", 1, 0, "", 4096), ("n02", 2, 0, "", 8),
            ("n03", 0, 4096, "", 4096), ("n03", 1, 0, "", 4096), ("n03", 2, 8, "", 8))]
        rows, total = relay_balance(frames, lanes, ["n03"])
        self.assertEqual(total["with_peer_data_s"], 0.5)
        self.assertEqual(total["tx_twice_rx_s"], 0.5)
        self.assertEqual(rows[0]["free"], "0/1 0/2")
        self.assertEqual(rows[0]["peer_data"], "0/2")
        self.assertEqual(rows[0]["suppliers"], "n01")
        self.assertEqual(rows[0]["outside"], "0/2")
        self.assertEqual(rows[1]["scored"], 0)

    def test_assignment_backlog(self):
        # Один и тот же байт может быть виден сразу у двух ретрансляторов.
        # Вторая полоса ждёт продолжения у n03, хвост и целый блок ещё без запросов.
        frames = [["1", node, str(rx), "32777", "0", "0", "", state, "", ""] for node, rx, state in (
            ("n01", 32777, "author"), ("n02", 4096, "receiving"), ("n03", 8192, "receiving"), ("n04", 20489, "receiving"))]
        lanes = [["1", node, block, lane, n, 0, current, "", size, ""] for node, block, lane, n, current, size in (
            ("n02", "0", 0, 0, "n01", 8192), ("n03", "0", 0, 4096, "", 8192), ("n04", "0", 0, 4096, "", 8192),
            ("n02", "0", 1, 0, "n03", 8192), ("n03", "0", 1, 4096, "", 8192), ("n04", "0", 1, 8192, "", 8192),
            ("n02", "0", 2, 4096, "", 4105), ("n04", "0", 2, 4105, "", 4105), ("n04", "1", 0, 4096, "", 4096))]
        rows, _ = relay_balance(frames, lanes, ["n04"], True)
        self.assertEqual(rows[0]["circulating_bytes"], 20489)
        self.assertEqual(rows[0]["supplier_bytes"], 8192)
        self.assertEqual(rows[0]["upstream_bytes"], 4096)
        self.assertEqual(rows[0]["unassigned_bytes"], 4105)
        self.assertEqual(rows[-1]["unassigned_bytes"], 0)
        rows, _ = relay_balance(frames, lanes, [], False)
        self.assertNotIn("circulating_bytes", rows[0])

    def test_ncd_lifetime(self):
        begin = dict(t=10, node="n09", upload="before", handle="a", rate_Bps=32000)
        p = Uplink([begin, dict(begin, upload="after", t=1000)])
        link = dict(conn="100", id="1", link="1", peer="11", epoch="42", sock="2", dst="a", server="0")
        packet = dict(layer="udp", kind="init", peer="11", epoch="42", link="1", link_id="1", bytes=64)
        p.path("n09", dict(link, event="new", t=1))
        p.path("n09", dict(link, event="detach", t=5))
        p.add("n09", dict(packet, t=6))
        p.add("n09", dict(packet, t=11))
        p.path("n09", dict(link, event="attach", t=12))
        p.add("n09", dict(packet, t=13))
        p.path("n09", dict(link, event="open_failed", t=14))
        p.path("n09", dict(link, event="close", t=15))
        p.path("n09", dict(link, event="new", conn="200", epoch="43", t=16))
        for epoch in ("42", "43", "44"):
            p.add("n09", dict(packet, epoch=epoch, t=17))
        first, second = p.paths.values()
        self.assertEqual((first["reason"], first["detached_init"], first["after_close"], first["packets"]), ("open_failed", 1, 1, 3))
        self.assertEqual((second["packets"], second["detached_init"], p.totals["n09"]["ncd_unmatched_init"]), (1, 0, 1))
        self.assertEqual((first["first_init_us"], first["last_init_us"], first["repeat_init_bytes"]), (11, 17, 128))
        self.assertEqual((second["previous_conn"], second["previous_reason"], second["start_gap_ms"]), ("100", "open_failed", .015))

    def test_ncd_retry_scope(self):
        begin = dict(t=0, node="n02", upload="before", handle="a", rate_Bps=32000)
        p = Uplink([begin, dict(begin, upload="after", t=9000000)], local_ips={"n02": "10.1.1.2"})
        link = dict(conn="100", id="1", link="1", peer="11", epoch="42", sock="2", dst="10.1.1.2:90", server="0")
        p.path("n02", dict(link, event="new", t=1))
        p.add("n02", dict(t=2, layer="udp", kind="init", peer="11", epoch="42", link="1", link_id="1", bytes=64, dst=link["dst"]))
        p.path("n02", dict(link, event="stage_timeout", t=2000001))
        p.path("n02", dict(link, event="close", t=2000002))
        p.path("n02", dict(link, event="new", t=2000010, link="2", peer="12"))
        p.path("n02", dict(link, event="new", t=2000020, link="3", sock="3"))
        p.path("n02", dict(link, event="new", t=3000001, link="4"))
        first, other, replaced, retry = p.paths.values()
        self.assertEqual(first["local_init_bytes"], 64)
        self.assertNotIn("previous_conn", other)
        self.assertNotIn("previous_conn", replaced)
        self.assertEqual((retry["previous_link"], retry["previous_reason"], retry["start_gap_ms"]), ("1", "stage_timeout", 3000))

    def test_uplink_layers_and_intervals(self):
        before = dict(t=42, node="n05", upload="before", handle="a", rate_Bps=32000, packets=2, bytes=300, drops=0, qlen=1)
        after = dict(before, t=2000042, upload="after", packets=5, bytes=900, drops=1, qlen=0)
        profile = Uplink([before, after], {"a7": "n11"})
        for stamp in (41, 42, 1000041, 1000042, 2000042):
            profile.add("n05", dict(t=stamp, layer="udp", kind="retry", bytes="250", peer="a7", link="42"))
        profile.add("n05", dict(t=64, layer="service", kind="ack", id="3", svc="7", bytes="262"))
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            totals = profile.write(root, {"n05": {"eth0_tx": 600}})
            self.assertEqual(totals, dict(nodes=1, udp_bytes=750, service_bytes=262))
            with (root / "uplink.csv").open() as f:
                row = next(csv.DictReader(f))
            self.assertEqual([row[k] for k in ("sent_bytes", "retry_bytes", "offered_kbps", "drops", "packet_gap")],
                             ["600", "750", "3.0", "1", "0"])
            self.assertEqual(row["init_response_bytes"], "0")
            with (root / "uplink_seconds.csv").open() as f:
                seconds = list(csv.DictReader(f))
            self.assertEqual([(r["second"], r["packets"]) for r in seconds if r["layer"] == "udp"], [("0", "2"), ("1", "1")])
            self.assertEqual(next(r["svc"] for r in seconds if r["layer"] == "service"), "7")
            self.assertEqual({(r["peer"], r["link"]) for r in seconds if r["layer"] == "udp"}, {("n11", "42")})

    def test_media_and_connection_transit(self):
        begin = dict(t=42, node="n05", upload="before", handle="a", rate_Bps=32000, packets=0, bytes=0, drops=0, qlen=0)
        profile = Uplink([begin, dict(begin, upload="after", t=2000042)])
        profile.add("n05", dict(t=43, layer="udp", kind="first", bytes="250"))
        base = dict(t=44, layer="service", kind="data", id="3", svc="7", peer="a7")
        for depth, size in (("1", 4096), ("2", 8192), ("3", 128)):
            profile.add("n05", dict(base, depth=depth, bytes=str(size)))
        profile.add("n05", dict(base, depth="1", kind="handshake", svc="17", bytes="245"))
        profile.add("n05", dict(base, depth="2", kind="ack", svc="17", bytes="173"))
        profile.add("n05", dict(base, depth="0", kind="direct", id="1", svc="0", bytes="34"))
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            profile.write(root, {"n05": {}})
            with (root / "uplink.csv").open() as source:
                row = next(csv.DictReader(source))
            self.assertEqual((row["origin_media_bytes"], row["transit_media_bytes"]), ("4096", "8320"))
            self.assertEqual((row["origin_cm_bytes"], row["transit_cm_bytes"]), ("245", "173"))
            self.assertEqual((row["origin_route_bytes"], row["transit_route_bytes"], row["service_bytes"]), ("4341", "8493", "12868"))
            with (root / "uplink_seconds.csv").open() as source:
                self.assertEqual([r["depth"] for r in csv.DictReader(source) if r["svc"] == "7"], ["1", "2", "3"])

    def test_uplink_requires_observer_and_ignores_replaced_shaper(self):
        before = dict(t=1, node="n02", upload="before", handle="a", rate_Bps=32000)
        after = dict(before, t=2001, upload="after", handle="b")
        profile = Uplink([before, after])
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            with self.assertRaisesRegex(ValueError, "no MD_UPLINK"):
                profile.write(root, {"n02": {}})
            profile.add("n02", dict(t=2, layer="udp", kind="first", bytes=150))
            profile.write(root, {"n02": {}})
            with (root / "uplink.csv").open() as f:
                self.assertNotIn("drops", next(csv.DictReader(f)))

    def test_uplink_local_address_bypasses_eth0(self):
        begin = dict(t=0, node="n09", upload="before", handle="a", rate_Bps=64000, packets=0, bytes=0, drops=0, qlen=0)
        end = dict(begin, t=1000000, upload="after", packets=1, bytes=250)
        profile = Uplink([begin, end], local_ips={"n09": "10.64.1.2"})
        profile.conflict("n09")
        for dst in ("10.64.1.2:32011", "10.64.1.20:32011"):
            profile.add("n09", dict(t=5, layer="udp", kind="init", bytes=250, dst=dst))
        with tempfile.TemporaryDirectory() as folder:
            profile.write(Path(folder), {"n09": {}})
            with (Path(folder) / "uplink.csv").open() as f:
                row = next(csv.DictReader(f))
            self.assertEqual([row[k] for k in ("offered_kbps", "init_bytes", "local_packets", "packet_gap", "ncd_conflicts_run")],
                             ["2.0", "250", "1", "0", "1"])

    def test_uplink_shaper_replaced_and_restored(self):
        before = dict(t=1, node="n02", upload="before", handle="a", rate_Bps=32000)
        pause = dict(before, t=15, upload="pause", rate_Bps=100)
        after = dict(before, t=2001, upload="after")
        profile = Uplink([before, pause, after])
        profile.add("n02", dict(t=2, layer="udp", kind="first", bytes=150))
        with tempfile.TemporaryDirectory() as folder:
            profile.write(Path(folder), {"n02": {}})
            with (Path(folder) / "uplink.csv").open() as f:
                self.assertNotIn("drops", next(csv.DictReader(f)))

    def test_distribution(self):
        requests = {uid: dict(holder=s, receiver=v, file="f", block="0")
                    for uid, s, v in [("a", "n01", "n02"), ("b", "n02", "n03"), ("c", "n01", "n04"), ("d", "n01", "n03")]}
        chunks = [(2000, "b", 0, 4096), (1000, "a", 0, 4096), (2100, "c", 0, 4096), (2400, "d", 0, 4096),
                  (2500, "d", 32768, 32780), (2600, "unknown", 0, 8), (2700, "b", 4096, 8192), (2900, "a", 8192, 12288)]
        stats, paths, loads, edges = distribution(requests, chunks, ["n01", "n02", "n03", "n04"], "n01", 1000, 2700)
        self.assertEqual(len(paths), 5)
        self.assertEqual((paths[1]["path"], paths[1]["hop_ms"], paths[0]["children"]), ("n01>n02>n03", 1, 1))
        self.assertEqual((paths[-1]["path"], paths[-1]["depth"], stats["missing_path"]), ("", None, 1))
        self.assertEqual((stats["author"], stats["author_repeat"], stats["repeated_rx"], stats["unknown_rx"]), (8204, 4096, 4096, 8))
        self.assertEqual((stats["adjacent"], stats["switches"], stats["only_receivers"]), (1, 1, 2))
        self.assertEqual((loads[0]["distinct_bytes"], loads[1]["delivered"], loads[2]["received"]), (4108, 8192, 8204))
        self.assertEqual(sum(r["bytes"] for r in edges), stats["delivered"])
        self.assertAlmostEqual(stats["jain"], 0.5, places=4)
        stats, paths, loads, edges = distribution({}, [], ["n01", "n02"], "n01", 0, 0)
        self.assertEqual((stats["jain"], len(loads), paths, edges), (None, 2, [], []))

    def test_first_copy(self):
        requests = {"a": dict(block=0, holder="n01"), "b": dict(block=1, holder="n01"), "r": dict(block=0, holder="n02")}
        packets = [("tx", 1, "a", 0, 8192), ("tx", 2, "a", 4096, 8192), ("tx", 3, "r", 0, 4096),
                   ("tx", 4, "b", 0, 100), ("tx", 9, "a", 0, 8192)]
        chunks = [(2, "a", 0, 4096), (3, "r", 0, 4096), (5, "b", 0, 100), (6, "a", 4096, 8192)]
        events = [dict(node="n01", t="7", event="seeded"), dict(node="n01", t="4", event="seed_rate", early="1")]
        stats = first_copy(requests, packets, chunks, events, "n01", 8292, 1, 10)
        self.assertEqual(stats, dict(full_ms=.005, confirmed_ms=.006, early_ms=.003, unique_rx=8292,
                                     first_repeat_ms=.001, repeat_tx=12288, repeat_before_full=4096))
        stats = first_copy(requests, packets, chunks, events, "n01", 8292, 1, 5)
        self.assertEqual((stats["full_ms"], stats["confirmed_ms"], stats["unique_rx"], stats["repeat_tx"]), (None, None, 4196, 4096))

    def test_startup_times(self):
        requests = {"a": dict(holder="n01"), "r": dict(holder="n02")}
        packets = [("tx", 1800, "r"), ("late", 1100, "a"), ("tx", 1200, "a"), ("tx", 1050, "unknown")]
        samples = [dict(node="n02", t="1500", ack="4096"), dict(node="n01", t="1600", ack="0"),
                   dict(node="n01", t="1900", ack="4096")]
        chunks = [(900, "a", 0, 4096), (1700, "a", 0, 4096)]
        self.assertEqual(startup_times(requests, packets, chunks, samples, "n01", 1000, 2000),
                         dict(author_first_enqueue_ms=0.2, author_first_ack_sample_ms=0.9,
                              first_accepted_ms=0.7, relay_first_enqueue_ms=0.8))
        self.assertEqual(startup_times(requests, packets, chunks, samples, "n01", 1000, 1600),
                         dict(author_first_enqueue_ms=0.2, author_first_ack_sample_ms=None,
                              first_accepted_ms=None, relay_first_enqueue_ms=None))

    def test_source_coverage(self):
        requests = {"a": dict(block=0, holder="n01"), "b": dict(block=1, holder="n01"), "r": dict(block=0, holder="n02")}
        packets = [("tx", 1, "a", 0, 8192), ("tx", 2, "a", 4096, 8192), ("tx", 3, "r", 0, 4096),
                   ("tx", 4, "b", 0, 100), ("tx", 6, "a", 8192, 12288)]
        chunks = [(2, "a", 0, 4096), (3, "r", 0, 4096), (5, "b", 0, 100), (6, "a", 4096, 8192)]
        rows, lanes = source_coverage(requests, packets, chunks, "n01", 0, 5)
        self.assertEqual(rows, [dict(time_s=0.000005, author_enqueued_bytes=12388, author_unique_bytes=8292,
                                     recipients_unique_bytes=4196, from_author_bytes=4196, from_relays_bytes=4096)])
        self.assertEqual([x["author_enqueued_bytes"] for x in lanes[:2]], [4196, 8192])
        self.assertEqual([x["author_unique_bytes"] for x in lanes[:2]], [4196, 4096])
        self.assertEqual([x["recipients_unique_bytes"] for x in lanes[:2]], [4196, 0])
        rows, lanes = source_coverage(requests, packets, [(2000010, "a", 0, 4096)], "n01", 1, 2000010)
        self.assertEqual([r["time_s"] for r in rows], [1, 2, 2.000009])
        self.assertEqual([r["recipients_unique_bytes"] for r in rows], [0, 0, 4096])

    def test_lane_wrap(self):
        requests = {"a": dict(block=0, holder="n01")}
        packets = [("tx", 10, "a", 28672, 33000)]
        chunks = [(12, "a", 28672, 32768), (15, "a", 32768, 33000)]
        _, lanes = source_coverage(requests, packets, chunks, "n01", 0, 12)
        self.assertEqual((lanes[7]["author_unique_bytes"], lanes[0]["author_unique_bytes"]), (4096, 232))
        self.assertEqual((lanes[7]["recipients_unique_bytes"], lanes[0]["recipients_unique_bytes"]), (4096, 0))

    def test_disruption_lanes(self):
        base = dict(receiver="n02", block="0", file="f", end="65536", cursors="0,0,0,0,0,0,0,0")
        requests = [dict(base, id="a", request_us=1000, holder="n03", mask="15", moves=[(2000, 7)]),
                    dict(base, id="b", request_us=4000, holder="n04", mask="1", kind="check"),
                    dict(base, id="c", request_us=5000, holder="n05", mask="1"),
                    dict(base, id="d", request_us=6000, holder="n06", mask="1")]
        chunks = [(2200, "a", 40960, 45056), (3500, "a", 0, 4096), (7000, "d", 32768, 36864)]
        rows = disruption_lanes({"n03": [(3000, "freeze")]}, requests, chunks, {})
        self.assertEqual([r["lane"] for r in rows], [0, 1])
        self.assertEqual((rows[0]["next_holder"], rows[0]["next_request_ms"]), ("n05", 2))
        self.assertEqual((rows[0]["replacement"], rows[0]["recovery_ms"]), ("n06", 4))
        self.assertIsNone(rows[1]["recovery_ms"])

    def test_progress_distribution(self):
        # Один отставший за пределами P10–P90. Ещё один нулевой вне зачёта.
        data = {str(i): 100 for i in range(10)}
        data.update(slow=0, frozen=0)
        frame = progress_frame(2, 100, data, ["frozen"])
        self.assertEqual((frame["recipients"], frame["zero"], frame["complete"]), (11, 1, 10))
        self.assertEqual((frame["spread_pp"], frame["tail_pp"], frame["slowest"]), (0, 100, "slow"))
        self.assertEqual((frame["jain_rx"], frame["mean_pct"]), (0.90909, 90.909))
        frame = progress_frame(3, 100, dict(a=0, b=50, c=51, d=100), [])
        self.assertEqual((frame["median_bytes"], frame["mean_bytes"], frame["spread_pp"]), (50.5, 50.25, 100))
        self.assertIsNone(progress_frame(1, 100, dict(a=0), [])["jain_rx"])
        self.assertNotIn("median_bytes", progress_frame(1, 100, dict(a=50), ["a"]))
        with self.assertRaisesRegex(ValueError, "объём"):
            progress_frame(1, 100, dict(a=101), [])

    def test_progress_exclusion_and_replay(self):
        (self.root / "n03").mkdir()
        (self.root / "n03/utun.log").touch()
        events = [dict(identities=dict(author="n01", client="n02", relay="n03")), dict(stage="published", kib=1),
                  dict(node="n02", t=1000, download_requested_s=0), dict(node="n03", t=501000, scenario_state="freeze"),
                  dict(node="n03", t=5501000, scenario_state="resume"), dict(stage="download_timeout", t=6101000)]
        (self.root / "events.jsonl").write_text("".join(json.dumps(e) + "\n" for e in events))
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=1000 id=a event=request file=m peer=author block=0 start=0 end=1024 kind=primary\n"
            "MD_EVENT t=1501000 id=a event=rx begin=0 limit=1024\n")
        summary = report(self.root)
        with (self.root / "progress.csv").open() as source:
            rows = list(csv.DictReader(source))
        self.assertNotIn("n01_bytes", rows[0])
        self.assertEqual([r["zero"] for r in rows], ["1"] + ["0"]*6)
        self.assertEqual([r["author_bytes"] for r in rows], ["0"] + ["1024"]*6)
        self.assertEqual([rows[-1][k] for k in ("jain_tx", "tx_zero", "tx_active", "n03_tx_bytes")], ["", "1", "0", "0"])
        self.assertEqual([rows[-1][k] for k in ("time_s", "n02_bytes", "n03_bytes", "excluded", "mean_pct")],
                         ["6.1", "1024", "0", "n03", "100.0"])
        self.assertEqual(summary["progress"]["pauses"], {"n03": [[.5, 5.5]]})
        self.assertEqual((summary["progress"]["last"]["complete"], summary["score"]["verified"]), (1, 0))
        html = (self.root / "timeline.html").read_text()
        self.assertNotRegex(html, r"/\*[A-Z_]+\*/")
        search_log = self.root / "search.log"
        original_log = search_log.read_text()
        self.assertIn("receiver=n02", original_log)
        search_log.unlink()
        (self.root / "events.jsonl").unlink()
        write_progress(self.root, summary)
        self.assertEqual((self.root / "timeline.html").read_text(), html)
        self.assertEqual(search_log.read_text(), original_log)
        search_log.write_text("existing log\n")
        write_progress(self.root, summary)
        self.assertEqual(search_log.read_text(), "existing log\n")
        summary["score"]["excluded"] = {}
        with self.assertRaisesRegex(ValueError, "расходится с зачётом"):
            write_progress(self.root, summary)

    def test_grid_check_masks_and_short_block(self):
        with (self.root / "events.jsonl").open("a") as out:
            print(json.dumps(dict(node="n02", t=1, counters="before", tx=0, rx=0, down_kbps=1000,
                                  up_kbps=1000, rtt_ms=0, loss_pct=0)), file=out)
            print(json.dumps(dict(stage="published", kib=49)), file=out)
            print(json.dumps(dict(stage="download_timeout", t=2000010)), file=out)
        (self.root / "ingress.csv").write_text("t_us,node,rx_bytes\n10,n02,50\n1000010,n02,12550\n2000010,n02,125050\n")
        req = "event=request file=m peer=author start=0 cursors=0,0,0,0,0,0,0,0"
        (self.root / "n02/utun.log").write_text(
            f"MD_EVENT t=10 id=a {req} block=0 end=32768 kind=primary mask=1\n"
            f"MD_EVENT t=11 id=b {req} block=1 end=17408 kind=check mask=18\n"
            "MD_EVENT t=30 id=a event=rx begin=0 limit=4096\n"
            "MD_EVENT t=1200000 id=b event=result result=checked\n")
        summary = report(self.root)
        self.assertEqual(summary["progress"]["ingress"], dict(critical=1, busy=1))
        html = (self.root / "timeline.html").read_text()
        self.assertIn("CHECK n01 1.000", html)
        self.assertIn("critical eth0=10.0%", (self.root / "rx_low.log").read_text())
        write_progress(self.root, summary)
        self.assertEqual((self.root / "timeline.html").read_text(), html)
        blocks, stripes = timeline_stripes(self.root, 49*1024)
        self.assertEqual(blocks, [32768, 17408])
        tail = [r for r in stripes if r[2] == "1"]
        self.assertEqual([r[-2] for r in tail[:5]], [4096]*4 + [1024])
        self.assertEqual([r[-1] for r in tail], ["", "n01", "", "", "n01"] + [""]*5)
        self.assertEqual(stripes[0][4:], [4096, 4096, "", "n01", 4096, ""])
        self.assertTrue(sequential_stripes(self.root))
        with (self.root / "progress.csv").open() as source:
            row = next(csv.DictReader(source))
        self.assertEqual(int(row["circulating_bytes"]), 4096)
        self.assertEqual(sum(float(row["mean_"+key+"_bytes"]) for key in ("unassigned", "supplier", "upstream")), 0)
        with (self.root / "chunks.csv").open("a") as stream:
            stream.write("1.5,n01,n02,a,0,65536,69632,4096,0\n")
        self.assertFalse(sequential_stripes(self.root))

    def test_delivery_score(self):
        nodes = dict(author={}, a=dict(verified_s=9), b=dict(verified_s=3), c={}, d={})
        changes = dict(a=[(0, "offline"), (3000000, "freeze"), (4000000, "online"), (6000000, "resume")],
                       b=[(2000000, "kill"), (2500000, "started"), (5000000, "offline")],
                       d=[(4000000, "kill")])
        score = delivery_score(nodes, "author", changes, 1000000, 11000000)
        self.assertEqual(list(scenario_pauses(changes["a"], 1000000, 11000000)), [(1000000, 6000000)])
        self.assertEqual(list(scenario_pauses(changes["d"], 1000000, 11000000)), [(4000000, 11000000)])
        self.assertEqual(score["excluded"], dict(a=dict(pause_s=5, verified_s=9), d=dict(pause_s=7, verified_s=None)))
        self.assertEqual(score["pending"], ["c"])
        self.assertEqual(score["verified_median_s"], 3)
        self.assertIsNone(score["completion_s"])
        nodes["c"]["verified_s"] = 6
        self.assertEqual(delivery_score(nodes, "author", changes, 1000000, 11000000)["completion_s"], 6)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for node in ("n01", "n02"):
            (self.root / node).mkdir()
            (self.root / node / "utun.log").touch()
        events = [
            dict(identities={"author": "n01", "client": "n02"}),
            dict(node="n01", t=1000, counters="before", tx=50, rx=10, down_kbps=200, up_kbps=100, rtt_ms=30, loss_pct=1),
            dict(node="n01", t=1001000, counters="after", tx=250, rx=80),
        ]
        (self.root / "events.jsonl").write_text("".join(json.dumps(e) + "\n" for e in events))

    def test_clean_shapers(self):
        events = [dict(identities={"author": "n01", "client": "n02"}, clean=True)]
        for node in ("n01", "n02"):
            for key in ("upload", "ingress"):
                for t, phase in enumerate(("before", "after"), 1):
                    events.append(dict(node=node, t=t*1000, rate_Bps=125000, handle="1:", bytes=t, packets=t,
                                       drops=3+int(node == "n02" and key == "ingress" and phase == "after"),
                                       backlog=0, **{key: phase}))
        (self.root / "n02/utun.log").write_text(
            "DATA path stalled\n"
            "MD_EVENT t=1000 id=q event=request file=m peer=author block=0 start=0 end=16384 kind=check\n"
            "DATA path stalled\n")
        log = self.root / "events.jsonl"
        log.write_text("".join(json.dumps(e) + "\n" for e in events))
        self.assertEqual(report(self.root)["clean"]["shaper_drops"], 1)
        with (self.root / "nodes.csv").open() as f:
            counts = {r["node"]: int(r["etcp_stalls_before_first_md_event"]) for r in csv.DictReader(f)}
        self.assertEqual(counts, {"n01": 0, "n02": 1})
        events[0]["clean_kbps"] = 5000
        log.write_text("".join(json.dumps(e) + "\n" for e in events))
        with self.assertRaisesRegex(ValueError, "5000 kbit/s"):
            report(self.root)
        for event in events[1:]:
            event["rate_Bps"] = 625000
        log.write_text("".join(json.dumps(e) + "\n" for e in events))
        self.assertEqual(report(self.root)["clean"]["kbps"], 5000)
        events[0]["clean_up_kbps"] = 2000
        log.write_text("".join(json.dumps(e) + "\n" for e in events))
        with self.assertRaisesRegex(ValueError, "n01 up"):
            report(self.root)
        for event in events[1:]:
            if "upload" in event:
                event["rate_Bps"] = 250000
        log.write_text("".join(json.dumps(e) + "\n" for e in events))
        defaults = report(self.root)["clean"]
        self.assertEqual(defaults["up_kbps"], 2000)
        self.assertEqual(defaults["author_up_kbps"], 2000)
        # Отдельная скорость автора меняет только его выходной ограничитель.
        events[0]["author_up_kbps"] = 1000
        log.write_text("".join(json.dumps(e) + "\n" for e in events))
        with self.assertRaisesRegex(ValueError, "n01 up"):
            report(self.root)
        for event in events[1:]:
            if event["node"] == "n01" and "upload" in event:
                event["rate_Bps"] = 125000
        log.write_text("".join(json.dumps(e) + "\n" for e in events))
        clean = report(self.root)["clean"]
        self.assertEqual((clean["author_up_kbps"], clean["up_kbps"], clean["kbps"]), (1000, 2000, 5000))
        events[-1]["rate_Bps"] = 100000
        log.write_text("".join(json.dumps(e) + "\n" for e in events))
        with self.assertRaisesRegex(ValueError, "n02 down"):
            report(self.root)

    def test_request_after_timeout_and_upload(self):
        with (self.root / "events.jsonl").open("a") as f:
            for t, phase, drops in [(1000, "before", 2), (1001000, "stalled", 4)]:
                row = dict(t=t, node="n02", upload=phase, handle="1:", bytes=t, packets=8*drops, drops=drops)
                f.write(json.dumps(row)+"\n")
        request = "event=request file=m peer=author block=0 start=0 end=16384 kind="
        (self.root / "n02/utun.log").write_text(
            f"MD_EVENT t=1000 id=q {request}check\nMD_EVENT t=2000 id=q event=result result=stall\n"
            "MD_SEARCH t=2100 id=q file=m block=0 event=timeout peer=author retry_ms=4000\n"
            "MD_SEARCH t=2110 file=m block=0 event=queue peer=author decision=defer request_end=17 sent=15\n"
            "MD_SEARCH t=2180 file=m block=0 event=queue peer=author decision=resume request_end=17 sent=17\n"
            "MD_SEARCH t=2190 id=a file=m block=0 event=choose peer=author decision=proven_ready\n"
            f"MD_EVENT t=2200 id=a {request}extra\nMD_EVENT t=3000 id=a event=result result=gap\n"
            f"MD_EVENT t=3500 id=b {request}primary\n")
        totals = report(self.root)["transfers"]
        self.assertEqual((totals["after_timeout"], totals["after_timeout_no_rx"]), (1, 1))
        self.assertEqual((totals["deferred"], totals["resumed"], totals["ready_after_timeout"]), (1, 1, 1))
        self.assertEqual(totals["ready_without_fresh_map"], 1)
        with (self.root / "upload.csv").open() as f:
            _, sample = csv.DictReader(f)
        self.assertEqual((sample["sent_Bps"], sample["interval_drops"], sample["drop_pct"]), ("1000000", "2", "11.11"))

    def test_done_before_probe_timeout(self):
        request = "event=request file=m peer=author block=0 start=0 end=16384 kind="
        log = self.root / "n02/utun.log"
        for age in (926000, 1000001):
            log.write_text(
                f"MD_EVENT t=1000 id=a {request}extra\nMD_EVENT t=5000 id=q {request}check\n"
                f"MD_EVENT t={2000000-age} id=a event=result result=ok\n"
                "MD_EVENT t=1800000 id=q event=result result=stall\n"
                "MD_SEARCH t=1800100 id=q file=m block=0 event=timeout peer=author retry_ms=4000\n"
                "MD_SEARCH t=1999999 id=b file=m block=0 event=choose peer=author decision=proven_ready\n"
                f"MD_EVENT t=2000000 id=b {request}extra\n")
            totals = report(self.root)["transfers"]
            self.assertEqual(totals["ready_after_timeout"], 1)
            self.assertEqual(totals["ready_without_fresh_map"], int(age >= 1000000))

    def test_move_with_combined_data(self):
        request = "event=request file=m peer=author block=0 start=0 end=16384 kind=extra"
        (self.root / "n01/utun.log").write_text(
            "MD_EVENT t=1200 id=a event=tx begin=0 limit=8192 priority=0 tx_hops=2 next_hop=client tx_mask=7 choice=catchup "
            "repeat_bytes=4096 credit_wait_us=123 router_wait_us=10 source_us=20\n"
            "MD_EVENT t=1600 id=a event=tx begin=8192 limit=12288 priority=0\n"
            "MD_EVENT t=2000 id=a event=cancel_rx cancel_mask=2 pending=0\n"
            "MD_EVENT t=2400 id=b event=tx begin=4096 limit=8192 priority=0\n")
        (self.root / "n02/utun.log").write_text(
            f"MD_EVENT t=1000 id=a {request}\nMD_EVENT t=1400 id=b {request}\n"
            "MD_SEARCH t=1500 id=a file=m block=0 event=handoff next_id=b lane=1 offset=0 reason=parallel "
            "age_ms=0 idle_ms=0 window_idle_ms=0 old_rate=0 new_rate=0 received=0 old_mask=7\n"
            "MD_EVENT t=2200 id=a event=rx begin=0 limit=4096 lane=0\n"
            "MD_EVENT t=2250 id=a event=late begin=4096 limit=8192 reason=moved\n"
            "MD_EVENT t=2900 id=b event=rx begin=4096 limit=8192 lane=1\n")
        with (self.root / "events.jsonl").open("a") as out:
            out.write(json.dumps(dict(stage="download_timeout", t=2200)) + "\n")
        totals = report(self.root)["transfers"]
        self.assertEqual(totals["piece_bytes"], dict(accepted=8192, late=4096, unobserved=4096))
        with (self.root / "handoffs.csv").open() as f:
            move, = csv.DictReader(f)
        self.assertEqual((move["next_rx_bytes"], move["inflight_bytes"], move["next_first_ms"]), ("4096", "4096", "1.4"))
        with (self.root / "pieces.csv").open() as f:
            a, b, c, d = csv.DictReader(f)
        self.assertEqual([x["status_at_stop"] for x in (a, b, c, d)], ["accepted", "unobserved", "unobserved", "not_sent"])
        self.assertEqual((a["tx_mask"], b["choice"], b["repeat_bytes"]), ("7", "catchup", "4096"))
        for part in a, b:
            self.assertEqual((part["credit_wait_us"], part["router_wait_us"], part["source_us"]), ("123", "10", "20"))
        self.assertEqual(c["credit_wait_us"], "")
        self.assertEqual((a["next_hop"], b["tx_hops"], c["next_hop"]), ("n02", "2", ""))
        self.assertEqual(totals["next_hop_bytes"]["n02"], dict(transit=8192, accepted=4096, late=4096))
        self.assertEqual((a["cancel_delay_ms"], b["cancel_delay_ms"], c["cancel_delay_ms"]), ("", "0.5", ""))

    def test_repeated_range(self):
        request = "event=request file=m peer=author block=0 start=0 end=65536 kind=backup"
        (self.root / "n02/utun-before-restart-10.log").write_text(
            f"MD_EVENT t=1000 id=a {request}\nMD_EVENT t=4000 id=a event=result result=gap retry_ms=0\n"
            "MD_WRITE t=10000 file=m block=0 pos=0 bytes=128 queued=128 wait_us=1 io_us=200000 post_us=10\n"
            "MD_EVENT t=4100 id=a event=drop cancel=0 pos=0\n")
        (self.root / "n02/utun.log").write_text(
            f"MD_EVENT t=5000 id=b {request}\nMD_EVENT t=11000 id=b event=first offset=0\n"
            "MD_EVENT t=12000 id=b event=result result=ok pos=65536\n"
            f"MD_EVENT t=13000 id=c {request}\n")
        (self.root / "n01/utun.log").write_text(
            "MD_EVENT t=2000 id=a event=received active=3\nMD_EVENT t=2100 id=a event=reply reply=gap\n"
            "MD_EVENT t=6000 id=b event=received active=1\nMD_EVENT t=6500 id=b event=start relay=1\n"
            "MD_EVENT t=7000 id=b event=enqueued bytes=1024\n"
            "MD_EVENT t=8000 id=b event=release sent=65536 queue_us=100 source_us=200 credit_wait_us=80 router_wait_us=20\n")
        data = report(self.root)
        self.assertEqual(data["results"], {"gap": 1, "ok": 1, "unknown": 1})
        self.assertEqual(data["without_received"], 1)
        self.assertEqual(data["search"]["first_data_median_ms"], 10)
        self.assertEqual(data["search"]["first_data_p95_ms"], 10)
        self.assertEqual(data["repeats"][0]["min_interval_ms"], 4)
        with (self.root / "attempts.csv").open() as f:
            a, b, c = csv.DictReader(f)
        self.assertEqual(a["total_ms"], "3.0")
        self.assertEqual(b["first_data_ms"], "4.0")
        self.assertEqual(c["total_ms"], "")
        with (self.root / "nodes.csv").open() as f:
            author, client = csv.DictReader(f)
        self.assertEqual((author["eth0_tx"], author["sent_bytes"], author["queue_us"]), ("200", "65536", "100"))
        self.assertEqual((author["credit_wait_us"], author["router_wait_us"]), ("80", "20"))
        log = self.root / "n01/utun.log"
        log.write_text(log.read_text().replace("router_wait_us=20", "router_wait_us=21"))
        with self.assertRaisesRegex(ValueError, "id=b"):
            report(self.root)
        self.assertEqual(client["backup"], "3")
        self.assertEqual(client["slow_write_max_io_us"], "200000")

    def test_allocation(self):
        initial = dict(receiver="n02", file="m", block="0", kind="primary", result="redirect", active="1", slot_limit="3")
        requests = [initial, dict(initial, kind="check"), dict(initial, rate="50000", result="ok"),
                    dict(initial, block="1", active="3")]
        assigned = [dict(event="assigned", reuse="1", suppliers="2", inflight="3")]
        self.assertEqual(allocation_metrics(requests, assigned),
                         dict(initial=2, initial_redirects=2, redirected_with_room=1, repeated_primary_rates={"measured": 1},
                              reused=1, peak_suppliers_at_assignment=2))

    def test_handshake_outlives_check(self):
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=20 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=check hops=2\n"
            "MD_ROUTE t=21 stage=queued id=a leg=check epoch=1 seq=0 ready=0 queued=1 inflight=0 limit=4 no_route=0 busy=0 route=group\n"
            "MD_ROUTE t=22 stage=tx epoch=1 seq=0 peer=relay handshake=128 depth=1\n"
            "MD_EVENT t=40 id=a event=result result=stall\n"
            "MD_ROUTE t=45 stage=tx epoch=1 seq=0 peer=relay handshake=128 depth=1\n"
            "MD_ROUTE t=50 stage=session epoch=1\n"
            "MD_ROUTE t=55 stage=tx epoch=1 seq=0 peer=relay handshake=0 depth=1\n")
        (self.root / "n01/utun.log").write_text(
            "MD_ROUTE t=10 stage=tx epoch=3 seq=0 peer=client handshake=128 depth=2\n"
            "MD_ROUTE t=38 stage=tx epoch=3 seq=0 peer=client handshake=192 depth=2\n")
        data = report(self.root)["routes"]
        with (self.root / "nodes.csv").open() as f:
            counts = {r["node"]: (r["route_handshake_local"], r["route_handshake_transit"]) for r in csv.DictReader(f)}
        self.assertEqual(counts, {"n01": ("0", "1"), "n02": ("2", "0")})
        self.assertEqual(data["at_timeout"], {"check_session_wait": 1})
        self.assertEqual(data["routes"], {"group": 1})
        with (self.root / "route_sessions.csv").open() as f:
            row = next(csv.DictReader(f))
        self.assertEqual((row["starts"], row["starts_after_timeout"]), ("2", "1"))

    def test_coordination(self):
        alert = dict(event="path_alert", id="a", t=1000, node="n02", peer="super", mask="4",
                     offset="4096", idle_ms="2100", control_bytes="87")
        events = [alert, dict(alert, id="b"), dict(alert, event="path_query", t=2000, peer="relay", control_bytes="86"),
                  dict(alert, event="path_state", t=3000, parts="5", slots="0"),
                  dict(alert, event="path_guide", t=4000, lead_parts="4", control_bytes="103"),
                  dict(event="path_priority", t=5000, id="a", active="6", slot_limit="6"),
                  dict(event="path_result", id="b", t=5500, decision="stale")]
        chunks = [(6500, "a", 0, 4096), (8000, "b", 0, 4096)]
        rows, totals = coordination(events, chunks, {"super": "n01", "relay": "n03"}, 0, 7000)
        self.assertEqual(totals["outcomes"], {"received": 1, "stale": 1})
        self.assertEqual((totals["control_bytes"], totals["received_bytes"], totals["tx_over_limit"]), (450, 4096, 1))
        self.assertEqual((rows[0]["first_ms"], rows[0]["candidate"], rows[0]["coordinator"]), (5.5, "n03", "n01"))

    def test_piece_history(self):
        names = {"00"*32: "n01", "01"*32: "n02"}
        paths = [dict(block=0, part=0, lane=0, time_s=1, begin=0, receiver="n03", holder="n02", rx_us=1000, path="n04>n02>n03")]
        trail = "66687aad:123000:0:5:2:32:1:0:0,72cd6e84:124000:65535:0:1:4:54:27:255"
        data = piece_history(paths, {("n03", 1000, 0): dict(trail=trail, recv_ms="125000", synced="1")}, names)
        self.assertEqual((paths[0]["sender_match"], paths[0]["progress_hops"]), (1, 2))
        self.assertEqual((paths[0]["sender_ahead"], data[1]["received_parts"]), (3, 4))
        self.assertEqual(paths[0]["progress_path"], "n01>n02>n03")
        self.assertEqual((data[0]["received_ms"], data[0]["enqueued_ms"], data[0]["slots"]), (None, 123000, 5))
        self.assertEqual((data[1]["synced"], data[1]["held_ms"], data[1]["slots"]), (0, 65535, 0))
        self.assertIsNone(data[1]["enqueued_ms"])
        self.assertIsNone(data[0]["interval_ms"])
        self.assertEqual((data[1]["used"], data[1]["pressure"], data[1]["demand"]), (6, 1, 1))
        self.assertEqual((data[1]["interval_ms"], data[1]["tx_delay_ms"]), (260, 2540))

    def test_seed_continuation_counts_only_next_part_at_old_receiver(self):
        requests = {k: dict(receiver=dst, holder=src, block="0", file="file")
                    for k, src, dst in (("old", "A", "B"), ("new", "A", "C"), ("link", "C", "B"), ("alt", "D", "B"))}
        events = [dict(t=20, event="seed_pause", id="new", previous_id="old", frontier=4096),
                  dict(t=40, event="seed_commit", id="new", mask=64, previous_id="old"),
                  dict(t=39, event="seed_link", id="link", incoming_id="new"),
                  dict(t=45, event="seed_offer", id="link"), dict(t=70, event="seed_offer", id="link")]
        chunks = [(30, "new", 57344, 61440), (50, "old", 24576, 28672), (60, "alt", 61440, 65536),
                  (80, "link", 57344, 61440)]
        row, = seed_continuations(requests, chunks, events, 0, 75)
        self.assertEqual((row["outcome"], row["next_s"], row["gap_s"]), ("pending", None, None))
        self.assertEqual(row["pending_s"], 25/1e6)
        row, = seed_continuations(requests, chunks, events, 0, 90)
        self.assertEqual((row["outcome"], row["gap_s"], row["offer_s"]), ("direct", 30/1e6, 45/1e6))
        chunks[-1] = (80, "alt", 57344, 61440)
        row, = seed_continuations(requests, chunks, events, 0, 90)
        self.assertEqual((row["outcome"], row["via"]), ("other", "D"))
        row, = seed_continuations(requests, chunks, [events[0], dict(t=40, event="seed_continue", id="new", mask=64)], 0, 90)
        self.assertEqual((row["commit_s"], row["previous_closed_s"], row["gap_s"]), (None, 40/1e6, 30/1e6))
        events[0]["frontier"] = 8192
        chunks += [(85, "link", 90112, 94208)]
        row, = seed_continuations(requests, chunks, events, 0, 90)
        self.assertEqual((row["gap_s"], row["longest_gap_s"]), (5/1e6, 30/1e6))

    def test_seed_move(self):
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=20 id=q event=request file=m peer=author block=0 mask=1 start=0 end=65536 kind=check\n"
            "MD_SEARCH t=21 id=old event=seed_check file=m block=0 decision=data_limit mask=1\n"
            "MD_EVENT t=40 id=q event=result result=checked available=1\n"
            "MD_EVENT t=50 id=x event=request file=m peer=author block=0 mask=1 start=0 end=65536 kind=extra\n")
        (self.root / "n01/utun.log").write_text(
            "MD_SEARCH t=10 id=old event=seed_lag file=m block=0 mask=1 behind=24576\n"
            "MD_SEARCH t=25 id=q event=seed_choice file=m block=0 mask=1 decision=try from=4096 acked=8192\n"
            "MD_EVENT t=60 id=x event=seed_pause previous_id=old mask=1 frontier=12288 from=4096\n"
            "MD_EVENT t=80 id=x event=seed_commit previous_id=old mask=1 acked=16384 repeat_bytes=8192\n")
        m = report(self.root)["seed_moves"]
        self.assertEqual((m["lag"], m["paused"], m["committed"], m["rolled_back"], m["catchup_bytes"]), (1, 1, 1, 0, 8192))
        self.assertEqual(m["checks"], {"data_limit": 1})
        log = (self.root / "search.log").read_text()
        self.assertIn("seed_commit", log)
        self.assertIn("frontier=12288", log)
        self.assertIn("repeat_bytes=8192", log)

    def test_stalled_lane_search(self):
        (self.root / "n01/utun.log").write_text(
            "MD_SEARCH t=10 id=old event=seed_invite reason=cancel file=m block=0 mask=2\n")
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=20 id=q event=request file=m peer=author block=0 mask=1 start=0 end=65536 kind=check\n"
            "MD_SEARCH t=21 id=q event=probe file=m block=0 reason=stalled_lane\n"
            "MD_SEARCH t=30 id=q event=offer file=m block=0 decision=provider_busy\n"
            "MD_EVENT t=31 id=q event=result result=checked available=0\n"
            "MD_SEARCH t=32 id=r event=probe file=m block=0 reason=stalled_lane\n"
            "MD_SEARCH t=33 id=r event=offer file=m block=0 decision=stalled_lane\n"
            "MD_SEARCH t=34 id=s event=probe file=m block=0 reason=stalled_lane\n")
        summary = report(self.root)
        self.assertEqual(summary["seed_moves"]["cancel_invitations"], 1)
        self.assertEqual(summary["search"]["stalled_lane"], {"provider_busy": 1, "stalled_lane": 1, "no_reply": 1})

    def test_check_relay_and_full_limit(self):
        events = self.root / "events.jsonl"
        events.write_text(json.dumps(dict(identities={"author": "n01", "client": "n02", "relay": "n03"})) + "\n")
        (self.root / "n03").mkdir()
        (self.root / "n03/utun.log").write_text(
            "MD_ROUTE t=43 stage=rx epoch=1 seq=0 peer=client\n"
            "MD_ROUTE t=44 stage=tx epoch=1 seq=0 peer=author\n"
            "MD_ROUTE t=46 stage=rx epoch=1 seq=0 peer=client\n")
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=40 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=check hops=2\n"
            "MD_SEARCH t=40 file=m block=0 event=probe id=a full=1 replaceable=1 existing=0 initial=0\n"
            "MD_ROUTE t=41 stage=queued id=a leg=check epoch=1 seq=0 ready=1 queued=1 inflight=0 limit=32 no_route=0 busy=0\n"
            "MD_EVENT t=60 id=a event=result result=checked available=0\n")
        data = report(self.root)
        self.assertEqual(data["routes"]["check_relays"], {"n03": 1})
        self.assertEqual(data["routes"]["reply_relays"], {})
        self.assertEqual(data["search"]["external_after_start"], 1)
        self.assertEqual(data["search"]["without_replacement"], 0)

    def test_probe_timeout_route(self):
        # Одинаковые seq двух направлений и поздняя доставка после тайм-аута.
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=40 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=check hops=2\n"
            "MD_ROUTE t=41 stage=queued id=a leg=check epoch=1 seq=0 ready=0 queued=1 inflight=0 limit=32 no_route=0 busy=0\n"
            "MD_ROUTE t=43 stage=session epoch=1\n"
            "MD_ROUTE t=44 stage=tx epoch=1 seq=0 peer=author\n"
            "MD_EVENT t=100 id=a event=result result=stall\n"
            "MD_ROUTE t=150 stage=rx epoch=2 seq=0 peer=author\n"
            "MD_ROUTE t=160 stage=deliver epoch=2 seq=0\n")
        (self.root / "n01/utun.log").write_text(
            "MD_ROUTE t=50 stage=rx epoch=1 seq=0 peer=client\n"
            "MD_ROUTE t=55 stage=deliver epoch=1 seq=0\n"
            "MD_EVENT t=56 id=a event=received active=3\n"
            "MD_ROUTE t=57 stage=queued id=a leg=reply epoch=2 seq=0 ready=1 queued=1 inflight=0 limit=32 no_route=0 busy=0\n"
            "MD_ROUTE t=60 stage=tx epoch=2 seq=0 peer=client\n"
            "MD_ROUTE t=80 stage=tx epoch=2 seq=0 peer=client\n")
        self.assertEqual(report(self.root)["routes"]["at_timeout"], {"reply_first_link": 1})
        with (self.root / "probe_routes.csv").open() as f:
            row = next(csv.DictReader(f))
        self.assertEqual(row["check_session_ms"], "0.002")
        self.assertEqual(row["reply_sends"], "2")
        self.assertEqual(row["reply_deliver_ms"], "0.103")

    def test_search_chain(self):
        (self.root / "n02/utun-before-restart-10.log").write_text(
            "MD_SEARCH t=20 file=m block=0 event=candidate origin=catalog peer=author via=author id=q decision=added\n"
            "MD_EVENT t=40 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=check\n")
        (self.root / "n01/utun.log").write_text(
            "MD_EVENT t=50 id=a event=received active=3\n"
            "MD_SEARCH t=54 file=m block=0 event=grant id=a check=1 selected=0 ready=12 budget=10 "
            "suspended=0 streak=1 backlog=73728 pressure_mask=12\n"
            "MD_SEARCH t=55 file=m block=0 event=recommend id=a receiver=client peer=unknown position=1 count=1 options=4\n")
        (self.root / "n02/utun.log").write_text(
            "MD_SEARCH t=70 file=m block=0 event=offer id=a peer=author decision=provider_busy\n"
            "MD_EVENT t=75 id=a event=result result=checked ready=0 selected=0\n")
        self.assertEqual(report(self.root)["requests"], 1)
        with (self.root / "search.csv").open() as f:
            rows = list(csv.DictReader(f))
        self.assertEqual([x["event"] for x in rows], ["candidate", "request", "received", "grant", "recommend", "offer", "result"])
        self.assertEqual(rows[0]["via"], "n01")
        self.assertLess(float(rows[0]["time_s"]), 0)
        self.assertTrue(all(x["receiver"] == "n02" and x["file"] == "m" for x in rows))
        self.assertEqual(rows[3]["pressure_mask"], "12")
        self.assertEqual(rows[4]["peer"], "unknown")
        self.assertEqual(rows[5]["decision"], "provider_busy")
        self.assertEqual(rows[-1]["peer"], "n01")
        lines = (self.root / "search.log").read_text().splitlines()
        self.assertEqual(len(lines), len(rows))
        self.assertIn("receiver=n02 node=n01", lines[3])
        self.assertIn("backlog=73728", lines[3])
        self.assertIn("streak=1", lines[3])
        self.assertIn("pressure_mask=12", lines[3])
        self.assertIn("options=4", lines[4])
        self.assertIn("decision=provider_busy", lines[5])

    def test_empty_send_queue_samples(self):
        wait = dict(event="tx_wait", node="n02", peer="n03", receiver="n03", time_s="1.5", queue_ms="1000",
                    flight_ms="0", queued="4096", inflight="0", waiter="1", link_q="0", pair_blocked="0",
                    no_route="0", remote_busy="0")
        rows = [wait, dict(wait, time_s="2", queue_ms="1234"), dict(wait, time_s="2.01", queue_ms="4000"),
                dict(wait, inflight="4096", flight_ms="702", queue_ms="2000"), dict(wait, queue_ms="999"),
                dict(wait, link_q="1"), dict(wait, waiter="0"), dict(wait, queued="0"), dict(wait, peer="n04", link_q="-1")]
        rows.extend(dict(wait, **{k: "1"}) for k in ("pair_blocked", "no_route", "remote_busy"))
        loads, totals, waits = search_load(rows, "n01", 2)
        self.assertEqual((loads, totals), ([], {}))
        self.assertEqual(waits[0], dict(supplier="n02", receiver="n03", samples=10, max_queue_ms=2000,
                                        max_flight_ms=702, empty_samples=2, max_empty_queue_ms=1234))
        self.assertEqual((waits[1]["receiver"], waits[1]["empty_samples"]), ("n04", 0))

    def test_tx_wait(self):
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=40 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=primary\n")
        (self.root / "n01/utun.log").write_text(
            "MD_EVENT t=50 id=a event=received active=3\n"
            "MD_SEARCH t=999999 id=a file=m block=0 event=tx_wait peer=client ack=2 sent=2 enqueued=4 "
            "queue_ms=830 flight_ms=0 queued=16502 inflight=0 pair_used=0 pair_window=24753 pair_blocked=0 waiter=1 link_q=2\n")
        self.assertEqual(report(self.root)["requests"], 1)
        with (self.root / "search.csv").open() as f:
            row = list(csv.DictReader(f))[-1]
        self.assertEqual((row["event"], row["node"], row["receiver"], row["peer"]), ("tx_wait", "n01", "n02", "n02"))
        self.assertEqual((row["ack"], row["sent"], row["enqueued"]), ("2", "2", "4"))
        line = (self.root / "search.log").read_text().splitlines()[-1]
        self.assertIn("queue_ms=830 flight_ms=0", line)
        self.assertIn("queued=16502", line)
        self.assertIn("pair_used=0 pair_window=24753 pair_blocked=0", line)
        self.assertIn("waiter=1 link_q=2", line)

    def test_inbound_candidate(self):
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=40 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=check\n")
        (self.root / "n01/utun.log").write_text(
            "MD_EVENT t=50 id=a event=received active=3\n"
            "MD_SEARCH t=51 file=m block=0 event=candidate origin=request peer=client id=a decision=added\n"
            "MD_SEARCH t=52 file=m block=0 event=inbound peer=client id=a ahead=8 check=1\n")
        self.assertEqual(report(self.root)["requests"], 1)
        with (self.root / "search.csv").open() as f:
            rows = list(csv.DictReader(f))
        self.assertEqual([x["receiver"] for x in rows], ["n02", "n02", "n01", "n01"])
        self.assertEqual((rows[-1]["peer"], rows[-1]["ahead"]), ("n02", "8"))
        self.assertIn("ahead=8 check=1", (self.root / "search.log").read_text())

    def test_parallel_checks(self):
        requests = []
        for uid, start, end in (("a", 10, 100), ("b", 50, 150), ("c", 100, 200)):
            requests.append(f"MD_EVENT t={start} id={uid} event=request file=m peer=author block=0 start=0 end=65536 kind=check")
            requests.append(f"MD_EVENT t={end} id={uid} event=result result=checked available=0 added=1 depth=2")
        (self.root / "n02/utun.log").write_text("\n".join(requests))
        self.assertEqual(report(self.root)["search"],
                         dict(peak_per_file=2, replies=3, busy=3, new_candidates=3, data_bytes=0, max_depth=2))

    def test_cm_barrier(self):
        (self.root / "n02/utun.log").write_text(
            "MD_SEARCH t=1000 file=m block=0 event=cm_open peer=author rc=0\n"
            "MD_SEARCH t=5000 file=m block=-1 event=cm_event peer=author event_code=0\n"
            "MD_EVENT t=5100 id=a event=rx_cm rx_path=direct\n"
            "MD_EVENT t=5200 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=primary\n")
        log = self.root / "n01/utun.log"
        for ready, invalid in ((9000, 0), (11000, 1)):
            log.write_text("MD_EVENT t=6000 id=a event=received active=0\n"
                           "MD_EVENT t=7000 id=a event=tx_cm_open peer=client\n"
                           f"MD_EVENT t={ready} id=a event=tx_up tx_path=indirect\n"
                           "MD_EVENT t=10000 id=a event=enqueued bytes=4096 first_sent=0\n")
            cm = report(self.root)["connections"]
            self.assertEqual(cm["rx_connect_median_ms"], 4)
            self.assertEqual(cm["tx_connect_median_ms"], (ready-7000)/1000)
            self.assertEqual((cm["sent"], cm["missing_evidence"], cm["wrong_order"]), (1, 0, invalid))

    def test_reservation_barrier(self):
        rx = self.root / "n02/utun.log"
        tx = self.root / "n01/utun.log"
        rx.write_text("MD_EVENT t=1000 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=primary reserve=1\n"
                      "MD_SEARCH t=3000 file=m block=0 event=granted id=a peer=author mask=3\n"
                      "MD_SEARCH t=3100 file=m block=0 event=cm_open peer=author rc=0\n"
                      "MD_SEARCH t=4000 file=m block=-1 event=cm_event peer=author event_code=0\n"
                      "MD_EVENT t=4100 id=a event=rx_cm rx_path=direct\n"
                      "MD_EVENT t=4200 id=a event=confirm file=m peer=author mask=3\n")
        for ready, invalid in ((2500, 0), (6000, 0), (8500, 1)):
            tx.write_text("MD_SEARCH t=2000 file=m block=0 event=reserved id=a peer=client mask=3\n"
                          "MD_EVENT t=2100 id=a event=tx_cm_open peer=client\n"
                          f"MD_EVENT t={ready} id=a event=tx_up tx_path=reverse\n"
                          "MD_EVENT t=5000 id=a event=received active=0\n"
                          "MD_EVENT t=7000 id=a event=enqueued bytes=4096 first_sent=0\n")
            summary = report(self.root)
            self.assertEqual(summary["reservations"]["median_ms"], 2)
            cm = summary["connections"]
            self.assertEqual((cm["sent"], cm["missing_evidence"], cm["wrong_order"]), (1, 0, invalid))

    def test_replaced_connection_and_late_probe(self):
        (self.root / "n02/utun.log").write_text(
            "MD_SEARCH t=1000 file=m block=0 event=cm_open peer=author rc=0\n"
            "MD_SEARCH t=2000 file=m block=-1 event=cm_close peer=author reason=replaced connected=0 via=third\n"
            "MD_SEARCH t=3000 file=m block=0 event=cm_open peer=author rc=0\n"
            "MD_SEARCH t=6000 file=m block=-1 event=cm_event peer=author event_code=0\n"
            "MD_EVENT t=6100 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=check\n"
            "MD_EVENT t=6200 id=b event=request file=m peer=author block=0 start=0 end=65536 kind=primary\n"
            "MD_EVENT t=6300 id=c event=request file=m peer=author block=0 start=0 end=65536 kind=extra\n"
            "MD_SEARCH t=6500 file=m block=-1 event=cm_close peer=author reason=finish connected=1\n"
            "MD_EVENT t=6700 id=d event=request file=m peer=author block=0 start=0 end=65536 kind=extra\n")
        self.assertEqual(report(self.root)["cm_candidates"], dict(opened=2, ready=1, used=1, replaced_pending=1))
        with (self.root / "cm_candidates.csv").open() as source:
            first, second = csv.DictReader(source)
        self.assertEqual((first["supplier"], first["close_ms"], first["replacement"]), ("n01", "1.0", "third"))
        self.assertEqual((second["requests"], second["up_ms"], second["first_request_ms"]), ("2", "3.0", "3.2"))
        with (self.root / "attempts.csv").open() as source:
            self.assertEqual({r["id"] for r in csv.DictReader(source) if r["rx_up_us"]}, {"b", "c"})

    def test_cm_refresh_is_a_check_until_data_request(self):
        (self.root / "n02/utun.log").write_text(
            "MD_SEARCH t=1000 file=m block=0 event=cm_open peer=author rc=0\n"
            "MD_SEARCH t=1901000 file=m block=-1 event=cm_event peer=author event_code=0\n"
            "MD_EVENT t=1901100 id=a event=request file=m peer=author block=0 mask=8 start=0 end=65536 kind=check\n"
            "MD_SEARCH t=1901200 id=a file=m block=0 event=probe peer=author reason=cm_refresh mask=8 expired_ms=900\n"
            "MD_SEARCH t=1901500 id=a file=m block=0 event=offer peer=author decision=provider_busy\n"
            "MD_EVENT t=1901600 id=a event=result result=checked available=0\n"
            "MD_SEARCH t=1901700 file=m block=1 event=cm_refresh peer=author decision=obsolete requested=12 mask=0 pending_mask=12\n")
        summary = report(self.root)
        self.assertEqual(summary["search"]["cm_refresh"], {"provider_busy": 1})
        self.assertEqual(summary["search"]["cm_refresh_skipped"], {"obsolete": 1})
        self.assertEqual(summary["cm_candidates"]["used"], 0)
        with (self.root / "cm_candidates.csv").open() as source:
            row, = csv.DictReader(source)
        self.assertEqual((row["refresh_checks"], row["first_refresh_id"], row["refresh_after_up_ms"]), ("1", "a", "0.2"))
        self.assertIn("expired_ms=900", (self.root / "search.log").read_text())
        self.assertIn("pending_mask=12", (self.root / "search.log").read_text())

    def test_startup_delay(self):
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=10 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=primary hops=1\n"
            "MD_EVENT t=12 id=a event=result result=redirect\n"
            "MD_EVENT t=15 id=b event=request file=m peer=author block=0 start=0 end=65536 kind=check hops=2\n"
            "MD_EVENT t=60 id=b event=result result=stall\n"
            "MD_EVENT t=65 id=c event=request file=m peer=author block=0 start=0 end=65536 kind=primary hops=1\n"
            "MD_EVENT t=80 id=c event=first offset=0\n")
        data = report(self.root)
        self.assertEqual(data["checks_by_hops"]["2"], dict(requests=1, results={"stall": 1}, timeouts={"no_receive_log": 1}))
        with (self.root / "nodes.csv").open() as f:
            _, client = csv.DictReader(f)
        self.assertEqual(client["redirects_before_data"], "1")
        self.assertEqual(client["check_timeouts_before_data"], "1")
        self.assertEqual(client["search_to_first_ms"], "0.07")

    def test_relay_gap(self):
        (self.root / "n01/utun.log").write_text(
            "MD_EVENT t=20 id=a event=start mask=3\n"
            "MD_EVENT t=1050020 id=a event=gap mask=2 idle_ms=1050 threshold_ms=1000\n")
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=10 id=a event=request file=m peer=author block=0 start=0 end=65536 kind=primary mask=7\n")
        report(self.root)
        with (self.root / "attempts.csv").open() as f:
            a, = csv.DictReader(f)
        self.assertEqual((a["mask"], a["actual_mask"], a["gap_mask"]), ("7", "3", "2"))
        self.assertEqual((a["gap_idle_ms"], a["gap_threshold_ms"]), ("1050", "1000"))

    def test_completed_before_retry(self):
        requests, replies = [], []
        for uid, start, end in (("a", 10, 100), ("b", 50, 150), ("c", 110, 200), ("d", 210, 300)):
            actual = 65536 if uid == "d" else 0
            requests.append(f"MD_EVENT t={start} id={uid} event=request file=m peer=author block=0 start=0 end=65536 kind=backup")
            requests.append(f"MD_EVENT t={end} id={uid} event=result result=ok")
            replies.append(f"MD_EVENT t={start+1} id={uid} event=received active=1")
            replies.append(f"MD_EVENT t={start+2} id={uid} event=start actual_start={actual} actual_end={actual+65536}")
            replies.append(f"MD_EVENT t={end-1} id={uid} event=release sent=65536 queue_us=0 source_us=0")
        (self.root / "n01/utun.log").write_text("\n".join(replies))
        (self.root / "n02/utun.log").write_text("\n".join(requests))
        data = report(self.root)
        self.assertEqual(data["resent_after_ok"], 65536)
        with (self.root / "attempts.csv").open() as f:
            self.assertEqual([r["resent_after_ok"] for r in csv.DictReader(f)], ["0", "0", "65536", "0"])

    def test_snapshots(self):
        with (self.root / "events.jsonl").open("a") as out:
            for event in (dict(stage="published", kib=1), dict(stage="process_restart", t=1500000, node="n02"),
                          dict(t=2300000, node="n02", verified_s=2.3), dict(stage="all_verified", t=2501000)):
                print(json.dumps(event), file=out)
        request = "event=request file=m peer=author block=0 start=0 end=1024 kind=primary"
        (self.root / "n02/utun-before-restart-10.log").write_text(
            f"MD_EVENT t=1000 id=a {request}\n"
            "MD_EVENT t=1001000 id=a event=rx begin=0 limit=256\n")
        (self.root / "n02/utun.log").write_text(
            f"MD_EVENT t=1600000 id=b {request}\n"
            "MD_EVENT t=2100000 id=b event=rx begin=0 limit=512\n"
            "MD_EVENT t=2200000 id=b event=rx begin=512 limit=1024\n"
            "MD_EVENT t=2250000 id=b event=result result=ok\n")
        (self.root / "n01/utun.log").write_text(
            "MD_SLOT t=1650000 dt_us=500000 peer=client block=0 id=b refs=2 mask=5 slots=2 limit=3 "
            "ready=4096 queued=8200 queue_us=300000 inflight=512 ack=8192 paused=0 up=1\n"
            "MD_TX t=1650000 slots=2 limit=3 delay_us=300000 ack=32768 dt_us=500000 stable=1 reason=ok\n"
            "MD_PROBE t=2150000 id=b peer=client slots=2 base_us=500000 pause_us=510000 delay_us=300000 "
            "candidate=16384 others=16384 residual=1024 after=20400 gain_pct=22.07 reason=ok decision=resume\n")
        summary = report(self.root)
        self.assertEqual(summary["incomplete_rx"], [])
        self.assertEqual(summary["probes"], {"resume": 1})
        with (self.root / "nodes.csv").open() as f:
            client = next(r for r in csv.DictReader(f) if r["node"] == "n02")
        self.assertEqual([client[k] for k in ("rx_50_s", "rx_90_s", "rx_100_s", "missing_bytes")], ["2.099", "2.199", "2.199", "0"])
        with (self.root / "probes.csv").open() as f:
            probe, = csv.DictReader(f)
        self.assertEqual((probe["node"], probe["peer"], probe["candidate_Bps"], probe["after_Bps"]), ("n01", "n02", "32768", "40000"))
        with (self.root / "tx_samples.csv").open() as f:
            sample, = csv.DictReader(f)
        self.assertEqual((sample["time_s"], sample["delay_us"]), ("1.649", "300000"))
        with (self.root / "tx_slots.csv").open() as f:
            slot, = csv.DictReader(f)
        self.assertEqual((slot["time_s"], slot["node"], slot["peer"], slot["refs"]), ("1.649", "n01", "n02", "2"))
        self.assertEqual((slot["ready"], slot["queued"], slot["inflight"], slot["ack"]), ("4096", "8200", "512", "8192"))
        with (self.root / "snapshots.csv").open() as f:
            a, b, c, d, e, g = csv.DictReader(f)
        self.assertEqual((a["state"], a["delivered_Bps"], b["sources"]), ("author", "256.0", "n01=256.0"))
        self.assertEqual((d["waiting"], d["idle_s"], d["received_bytes"]), ("n01", "1.0", "256"))
        self.assertEqual((g["state"], g["rx_Bps"], g["received_bytes"]), ("verified", "1536.0", "1024"))
        with (self.root / "flows.csv").open() as f:
            rows = list(csv.DictReader(f))
        self.assertEqual([r["phase"] for r in rows], ["request", "restart", "request", "ok"])
        self.assertEqual([r["new_bytes"] for r in rows], ["256", "0", "0", "768"])
        with (self.root / "chunks.csv").open() as f:
            self.assertEqual([r["new_bytes"] for r in csv.DictReader(f)], ["256", "256", "512"])
        with (self.root / "progress.csv").open() as f:
            self.assertEqual([(r["time_s"],r["n02_bytes"],r["n01_tx_bytes"]) for r in csv.DictReader(f)],
                             [("1.0", "256", "256"), ("2.0", "256", "256"), ("2.5", "1024", "1024")])

    def test_simultaneous_sources(self):
        (self.root / "n03").mkdir()
        (self.root / "n03/utun.log").write_text("MD_EVENT t=20 id=b event=received active=1\n")
        events = [dict(identities={"author": "n01", "client": "n02", "relay": "n03"}),
                  dict(stage="published", kib=1), dict(stage="download_timeout", t=1000010)]
        (self.root / "events.jsonl").write_text("".join(json.dumps(e) + "\n" for e in events))
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=10 id=a event=request file=m peer=author block=0 start=0 end=512 kind=primary\n"
            "MD_EVENT t=15 id=b event=request file=m peer=relay block=0 start=512 end=1024 kind=extra\n"
            "MD_EVENT t=21 id=a event=rx begin=0 limit=256\n"
            "MD_EVENT t=22 id=b event=rx begin=512 limit=640\n")
        report(self.root)
        with (self.root / "snapshots.csv").open() as f:
            author, client, relay = csv.DictReader(f)
        self.assertEqual(client["sources"], "n01=256.0 n03=128.0")
        self.assertEqual(client["rx_Bps"], "384.0")
        with (self.root / "nodes.csv").open() as f:
            receiver = next(row for row in csv.DictReader(f) if row["node"] == "n02")
        self.assertAlmostEqual(float(receiver["mean_byte_s"]), (256*11 + 128*12 + 640*1000000) / 1024e6)
        self.assertEqual((author["delivered_Bps"], relay["delivered_Bps"]), ("256.0", "128.0"))
        with (self.root / "progress.csv").open() as f:
            row = next(csv.DictReader(f))
        self.assertEqual([row[k] for k in ("n01_tx_bytes", "n02_tx_bytes", "n03_tx_bytes")], ["256", "0", "128"])
        self.assertEqual([row[k] for k in ("author_bytes", "jain_tx", "tx_zero", "tx_active")], ["256", "0.5", "1", "1"])
        self.assertNotIn("/*SNAPSHOTS*/", (self.root / "timeline.html").read_text())

    def test_probe_recovery(self):
        (self.root / "n03").mkdir()
        (self.root / "n03/utun.log").touch()
        (self.root / "events.jsonl").write_text(json.dumps(dict(identities={"author": "n01", "client": "n02", "relay": "n03"})) + "\n")
        (self.root / "n01/utun.log").write_text("MD_PROBE t=500000 id=a peer=client slots=2 decision=drop\n")
        (self.root / "n02/utun.log").write_text(
            "MD_EVENT t=10 id=a event=request file=m peer=author block=0 start=0 end=512 kind=primary\n"
            "MD_EVENT t=15 id=b event=request file=m peer=relay block=0 start=512 end=1024 kind=extra\n"
            "MD_EVENT t=510000 id=b event=rx begin=512 limit=640\n"
            "MD_EVENT t=530000 id=c event=request file=m peer=relay block=0 start=256 end=512 kind=primary\n"
            "MD_EVENT t=650000 id=c event=rx begin=256 limit=512\n")
        with (self.root / "events.jsonl").open("a") as out:
            out.write(json.dumps(dict(node="n02", t=10, download_requested_s=0)) + "\n")
            out.write(json.dumps(dict(stage="download_timeout", t=700000)) + "\n")
        self.assertEqual(report(self.root)["score"]["pending"], ["n02", "n03"])
        with (self.root / "probes.csv").open() as f:
            probe, = csv.DictReader(f)
        self.assertEqual((probe["replacement"], probe["recovery_ms"]), ("n03", "150.0"))

    def test_stripes(self):
        with (self.root / "events.jsonl").open("a") as out:
            print(json.dumps(dict(stage="published", kib=96)), file=out)
            print(json.dumps(dict(stage="download_timeout", t=1000010)), file=out)
        log = self.root / "n02/utun.log"
        request = "event=request file=m peer=author block=0 start=0 end=98304 kind=primary mask=3 cursors=0,0,0,0,0,0,0,0"
        log.write_text(f"MD_EVENT t=10 id=a {request}\n"
                       "MD_EVENT t=11 id=a event=rx begin=0 limit=4096\n"
                       "MD_EVENT t=12 id=a event=move removed=2 remaining=1\n"
                       "MD_EVENT t=13 id=a event=rx begin=32768 limit=36864\n")
        self.assertEqual(report(self.root)["stripe_moves"], 1)
        with (self.root / "stripes.csv").open() as f:
            a, b, *rest = csv.DictReader(f)
        self.assertEqual(len(rest), 6)
        self.assertEqual((a["received_bytes"], a["current_holder"], b["current_holder"]), ("8192", "n01", ""))
        with log.open("a") as out:
            print("MD_EVENT t=14 id=a event=rx begin=4096 limit=8192", file=out)
        with self.assertRaisesRegex(ValueError, "RX вне полосы"):
            report(self.root)

    def test_interleaved_handoff(self):
        # Новый поставщик успел дать часть, следующую первым прислал прежний.
        (self.root / "events.jsonl").write_text(json.dumps(dict(identities=dict(author="n01", client="n02", relay="n03")))+"\n"+
                                               json.dumps(dict(stage="published", kib=96))+"\n"+
                                               json.dumps(dict(stage="download_timeout", t=1500000))+"\n")
        (self.root / "n03").mkdir()
        (self.root / "n03/utun.log").touch()
        req = "event=request file=m block=0 start=0 end=98304 kind=extra cursors=0,0,0,0,0,0,0,0"
        log = self.root / "n02/utun.log"
        data = (f"MD_EVENT t=100 id=a {req} mask=3 peer=author\n"
                f"MD_EVENT t=120 id=b {req} mask=1 peer=relay\n"
                "MD_SEARCH t=125 id=b file=m block=0 event=handoff_wait previous_id=a mask=1\n"
                "MD_EVENT t=200 id=b event=rx begin=0 limit=4096\n"
                "MD_EVENT t=300 id=a event=rx begin=32768 limit=36864\n"
                "MD_EVENT t=1100000 id=a event=move removed=1 remaining=2\n"
                "MD_EVENT t=1200000 id=b event=rx begin=65536 limit=69632\n")
        log.write_text(data)
        report(self.root)
        with (self.root / "stripes.csv").open() as f:
            samples = [(r["current_holder"], r["last_holder"], r["received_bytes"]) for r in csv.DictReader(f) if r["lane"] == "0"]
        self.assertEqual(samples, [("n01", "n01", "8192"), ("", "n03", "12288")])
        log.write_text(data.replace("begin=32768 limit=36864", "begin=65536 limit=69632"))
        with self.assertRaisesRegex(ValueError, "RX вне полосы"):
            report(self.root)

    def test_snapshot_during_handoff(self):
        events = self.root / "events.jsonl"
        events.write_text(json.dumps(dict(identities=dict(author="n01", client="n02", relay="n03")))+"\n"+
                          json.dumps(dict(stage="published", kib=96))+"\n"+
                          json.dumps(dict(stage="download_timeout", t=1500000))+"\n")
        (self.root / "n03").mkdir()
        (self.root / "n03/utun.log").touch()
        req = "event=request file=m block=0 start=0 end=98304 kind=extra cursors=0,0,0,0,0,0,0,0"
        log = self.root / "n02/utun.log"
        requests = f"MD_EVENT t=100 id=a {req} mask=3 peer=author\nMD_EVENT t=1000076 id=b {req} mask=1 peer=relay\n"
        change = ("MD_SEARCH t=1000102 id=a file=m block=0 event=handoff next_id=b lane=0 offset=0 reason=lag "
                  "age_ms=1000 idle_ms=900 window_idle_ms=900 old_rate=1 new_rate=2 received=0 old_mask=3\n")
        move = "MD_EVENT t=1000109 id=a event=move removed=1 remaining=2\n"
        assigned = "MD_SEARCH t=1000135 id=b file=m block=0 event=assigned mask=1 reuse=1 suppliers=2 inflight=2\n"
        log.write_text(requests + change + move + assigned)
        report(self.root)
        with (self.root / "stripes.csv").open() as f:
            rows = list(csv.DictReader(f))
        self.assertEqual([r["current_holder"] for r in rows if r["lane"] == "0"], ["n01", "n03"])
        for incomplete in (change + assigned, move + assigned, change + move):
            log.write_text(requests + incomplete)
            with self.assertRaisesRegex(ValueError, "Два поставщика"):
                report(self.root)

    def test_comparison(self):
        events = self.root / "events.jsonl"
        events.write_text(json.dumps(dict(identities=dict(author="n01", client="n02", relay="n03")))+"\n"+
                          json.dumps(dict(stage="published", kib=96))+"\n"+
                          json.dumps(dict(stage="download_timeout", t=1500000))+"\n")
        (self.root / "n03").mkdir()
        (self.root / "n03/utun.log").touch()
        req = "event=request file=m block=0 start=0 end=98304 mask=1 cursors=0,0,0,0,0,0,0,0"
        log = self.root / "n02/utun.log"
        log.write_text(f"MD_EVENT t=10 id=a {req} kind=primary peer=author\n"
                       f"MD_EVENT t=910000 id=b {req} kind=extra peer=relay\n"
                       "MD_SEARCH t=910010 id=b event=comparison previous_id=a file=m block=0 lane=0\n"
                       "MD_EVENT t=920000 id=a event=rx begin=0 limit=4096\n"
                       "MD_EVENT t=940000 id=b event=late begin=0 limit=4096 reason=duplicate\n"
                       "MD_SEARCH t=940000 id=b event=comparison_start old_rtt_tb=400 new_rtt_tb=100 duration_tb=1600 startup_tb=300\n"
                       "MD_EVENT t=980000 id=b event=rx begin=32768 limit=36864\n"
                       "MD_SEARCH t=1100000 id=b event=comparison_end decision=trial reason=timer old_bytes=0 new_bytes=4096 "
                       "old_cursor=4096 new_cursor=8192 elapsed_ms=160\n"
                       "MD_EVENT t=1100001 id=a event=drop cancel=1\n"
                       "MD_EVENT t=1200000 id=b event=rx begin=65536 limit=69632\n")
        totals = report(self.root)["transfers"]
        self.assertEqual(totals["comparison_duplicate_bytes"], 4096)
        self.assertEqual(totals["comparisons"], {"trial": 1})
        with (self.root / "comparisons.csv").open() as f:
            row, = csv.DictReader(f)
        self.assertEqual((row["old"], row["new"], row["duration_tb"]), ("n01", "n03", "1600"))
        self.assertEqual((row["old_bytes"], row["new_bytes"], row["old_cursor"], row["new_cursor"]), ("0", "4096", "4096", "8192"))
        self.assertIn("old_cursor=4096 new_cursor=8192", (self.root / "search.log").read_text())
        with (self.root / "stripes.csv").open() as f:
            stripes = list(csv.DictReader(f))
        self.assertEqual(stripes[-8]["received_bytes"], "12288")

    def test_snapshot_between_comparison_decision_and_move(self):
        (self.root / "events.jsonl").write_text(
            json.dumps(dict(identities=dict(author="n01", client="n02", relay="n03")))+"\n"+
            json.dumps(dict(stage="published", kib=96))+"\n"+
            json.dumps(dict(stage="download_timeout", t=1500000))+"\n")
        (self.root / "n03").mkdir()
        (self.root / "n03/utun.log").touch()
        log = self.root / "n02/utun.log"
        req = "event=request file=m block=0 start=0 end=98304 mask=32 cursors=0,0,0,0,0,0,0,0"
        for winner, loser, holder in (("current", "b", "n01"), ("trial", "a", "n03")):
            events = (f"MD_EVENT t=10 id=a {req} kind=primary peer=author\n"
                      f"MD_EVENT t=710000 id=b {req} kind=extra peer=relay\n"
                      "MD_SEARCH t=710010 id=b event=comparison previous_id=a file=m block=0 lane=5\n"
                      f"MD_SEARCH t=990000 id=b event=comparison_end lane=5 decision={winner} reason=timer\n")
            move = "MD_EVENT t=1027500 id={} event=move removed=32 remaining=0\n"
            log.write_text(events + move.format(loser))
            report(self.root)
            with (self.root / "stripes.csv").open() as f:
                self.assertEqual([r["current_holder"] for r in csv.DictReader(f) if r["lane"] == "5"], ["n01", holder])
            for wrong in ("", move.format("a" if loser == "b" else "b"), move.format(loser).replace("remaining=0", "remaining=32")):
                log.write_text(events + wrong)
                with self.assertRaisesRegex(ValueError, "Два поставщика"):
                    report(self.root)

    def test_missing_diagnostics(self):
        with self.assertRaisesRegex(ValueError, "MD_EVENT"):
            report(self.root)


if __name__ == "__main__":
    unittest.main()
