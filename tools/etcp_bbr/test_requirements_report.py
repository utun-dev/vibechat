"""Проверки границ интервалов, метрик разгона и раздельного учёта путей."""
from pathlib import Path
import os
import tempfile
import unittest

from jitter import read_samples
from recovery import PROFILES, stages
from requirements import CASES, HOLD_ACK, HOLD_DATA, physical_cores, schedule
from requirements_report import (FIELDS, INDEX, WARMUP_US, adaptive_events, adaptive_rounds, ramp, summary,
                                 glitch_recovery, read_delivery, sustained, thaw_summary, tracking, video_recovery)


def point(end, dt=25000, app=0):
    row = [0]*len(FIELDS)
    for name, value in dict(us=end, dt=dt, app=app, capacity=8000, rtt2=None).items():
        row[INDEX[name]] = value
    return row


class ReportTest(unittest.TestCase):
    def test_glitch_schedule(self):
        case = CASES["11.1"]
        plan = schedule(case, 7321)
        self.assertEqual(plan, schedule(case, 7321))
        self.assertNotEqual(plan, schedule(case, 7322))
        self.assertEqual(plan[0], (1, 4000, case.link))
        self.assertEqual(plan[-1], (3, 8000, case.link))
        faults = []
        count = 0
        for phase, ms, link in plan[1:]:
            if phase == 2:
                faults.append(link)
                count += 1
            else:
                self.assertIn(count, (1, 2, 3))
                self.assertEqual((phase, ms, link), (3, 8000, case.link))
                count = 0
        self.assertEqual(len(faults), 10)
        self.assertEqual({f.outage for f in faults}, {0, 1, 2, HOLD_DATA, HOLD_ACK})
        for k in ("jitter", "loss", "revloss", "rtt", "rate", "reverse"):
            self.assertTrue(any(getattr(f, k) != getattr(case.link, k) for f in faults))

    def test_glitch_recovery_needs_sustained_delivery_and_model(self):
        # 8 Мбит/с на линии, 7 Мбит/с полезных. Последние две секунды должны пройти целиком.
        points = [point(t, 100000, 87500) for t in range(1100000, 5100000, 100000)]
        for p in points:
            p[INDEX["rtt"]] = 42
            p[INDEX["wire"]] = 100000
            p[INDEX["acked"]] = 87500
            p[INDEX["safe"]] = 8000
        self.assertEqual(glitch_recovery(points, 7000)["recovery_ms"], 0)
        points[9][INDEX["recovering"]] = 1
        self.assertEqual(glitch_recovery(points, 7000)["recovery_ms"], 1000)
        points[19][INDEX["stalled"]] = 1
        self.assertEqual(glitch_recovery(points, 7000)["recovery_ms"], 2000)
        for k, value in (("app", 0), ("wire", 0), ("acked", 0), ("safe", 6000), ("safe", 10000),
                         ("stalled", 1), ("recovering", 1), ("rtt", 90)):
            relapse = [p.copy() for p in points]
            for p in relapse[-6:]:
                p[INDEX[k]] = value
            self.assertIsNone(glitch_recovery(relapse, 7000)["recovery_ms"], k)

    def test_glitch_rtt_probe_and_standing_queue(self):
        points = [point(t, 25000, 21875) for t in range(25000, 3025000, 25000)]
        for p in points:
            p[INDEX["rtt"]] = 42
            p[INDEX["wire"]] = 25000
            p[INDEX["acked"]] = 21875
            p[INDEX["safe"]] = 8000
        points[-8][INDEX["rtt"]] = 62
        points[0][INDEX["rtt"]] = 67
        result = glitch_recovery(points, 7000)
        self.assertEqual(result["recovery_ms"], 0)
        self.assertEqual(result["recovered_rtt_peak_ms"], 67)
        points[-20][INDEX["rtt"]] = 62
        self.assertIsNone(glitch_recovery(points, 7000)["recovery_ms"])
        points[-20][INDEX["rtt"]] = 42
        points[-8][INDEX["rtt"]] = 81
        self.assertIsNone(glitch_recovery(points, 7000)["recovery_ms"])

    def test_channel_asymmetry(self):
        for full in (False, True):
            for key, case in CASES.items():
                for phase, _, link in schedule(case, 7, full):
                    forward, reverse = link.params()[1:3]
                    self.assertLessEqual(max(forward, reverse), 10*min(forward, reverse), (key, full, phase, link))
        for profile in PROFILES:
            for phase, _, link in stages(profile):
                forward, reverse = link.params()[1:3]
                self.assertLessEqual(max(forward, reverse), 10*min(forward, reverse), (profile, phase, link))
        self.assertEqual(CASES["6.16"].link.params()[:3], (100, 100000, 10000))
        self.assertEqual([link.params()[1:3] for _, _, link in schedule(CASES["8.1"], 7)], [(100, 100), (30000, 30000)])
        self.assertEqual([link.params()[1:3] for _, _, link in schedule(CASES["8.6"], 7)], [(200, 2000), (10000, 2000), (200, 2000)])

    def test_reverse_ack_bursts(self):
        for i, size in enumerate((2, 4, 8, 16), 12):
            case = CASES[f"6.{i}"]
            self.assertEqual((case.burst, case.link.params()[:6]), (size, (150, 10000, 1000, 2, 0, 0)))
            self.assertEqual(schedule(case, 7), [(0, 15000, case.link)])
        narrow = CASES["6.17"]
        self.assertEqual((narrow.burst, narrow.link), (16, CASES["6.15"].link))
        for full in (False, True):
            plan = [(phase, ms, link.params()[:3]) for phase, ms, link in schedule(narrow, 7, full)]
            self.assertEqual(plan, [(0, 2200, (150, 10000, 1000)), (0, 12800, (150, 2500, 1000))])
            dip = CASES["6.18"]
            self.assertEqual((dip.burst, dip.link), (narrow.burst, narrow.link))
            stages = [(phase, ms, link.params()[:3]) for phase, ms, link in schedule(dip, 7, full)]
            self.assertEqual(stages, [(1, 2200, (150, 10000, 1000)), (2, 1200, (150, 2500, 1000)), (3, 11600, (150, 10000, 1000))])
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"delivery.csv"
            path.write_text("kind,start_us,end_us\ndrop,12,12\nack_drop,23,23\nack_drop,24,24\n")
            self.assertEqual(read_delivery(path, 0, 25), ([], [], [(12, False), (23, True), (24, True)]))

    def test_reverse_ack_bursts_with_forward_loss(self):
        for key in ("6.15", "6.17", "6.18"):
            control, lossy = CASES[key], CASES[key+"L"]
            self.assertEqual(lossy.burst, 16)
            for full in (False, True):
                plan = [(phase, ms, link.params()) for phase, ms, link in schedule(lossy, 7, full)]
                expected = [(phase, ms, link.params()[:4]+(10, 0)+link.params()[6:]) for phase, ms, link in schedule(control, 7, full)]
                self.assertEqual(plan, expected)

    def test_video_recovery_requires_all_overdue_frames_before_next_fault(self):
        phases = [dict(phase="base", begin=0, end=2000000)]
        for t in (2000000, 4100000):
            phases.extend([dict(phase="changed", begin=t, end=t+100000), dict(phase="restored", begin=t+100000, end=t+2100000)])
        points = [point(t) for t in range(25000, 6200001, 25000)]
        for p in points:
            p[INDEX["wire"]] = 18750  # 6 Мбит/с на линии
            p[INDEX["pace"]] = 5500 if p[0] == 2050000 else 18000
        frames = [(t,t+30000) for t in (n*1000000//30 for n in range(1,187))]
        result = video_recovery(points, frames, phases, 0)
        self.assertEqual((result["catchup_ms"], result["below_feed_ms"]), (0,25))
        self.assertNotIn("shaper_ms", result)
        for p in points:
            p[INDEX["capacity"]] = 20000 if p[0] <= 4200000 else 8000
            p[INDEX["safe"]] = 19500 if p[0] < 4400000 else 8000
        result = video_recovery(points, frames, phases, 0)
        self.assertEqual((result["shaper_ms"], result["shaper_tail_kbps"], result["shaper_close"]), (200,8000,1))
        # На старой полосе был короткий провал опоры. Отсчёт начинается через 150 мс после возврата ACK.
        for p in points:
            if 4200000 < p[0] <= 4350000:
                p[INDEX["capacity"]] = 20000
            if p[0] == 4250000:
                p[INDEX["safe"]] = 7500
        result = video_recovery(points, frames, phases, 0)
        self.assertEqual((result["shaper_ms"], result["catchup_ms"]), (50,0))
        for p in points:
            p[INDEX["safe"]] = 19500
        result = video_recovery(points, frames, phases, 0)
        self.assertEqual((result["shaper_ms"], result["shaper_close"]), (None,0))
        # Реакция только после второй паузы не должна скрывать пропуск первой.
        for p in points:
            p[INDEX["capacity"]] = 20000 if p[0] <= 2250000 else 8000
            p[INDEX["safe"]] = 19500 if p[0] < 4400000 else 8000
        result = video_recovery(points, frames, phases, 0)
        self.assertEqual((result["shaper_ms"], result["shaper_close"]), (None,1))
        # Если канал расширился между паузами, в конце проверяем прежнюю полосу.
        for p in points:
            if p[0] > 3050000:
                p[INDEX["capacity"]] = 20000
            p[INDEX["safe"]] = 8000 if 2500000 <= p[0] <= 3100000 else 19500
        result = video_recovery(points, frames, phases, 0)
        self.assertEqual((result["shaper_ms"], result["shaper_target_kbps"], result["shaper_close"]), (250,20000,1))
        # Один кадр в полёте, затем кратко догнали, затем вторая остановка.
        for i in (59, 72):
            t,_ = frames[i]
            frames[i] = (t,t+190000)
            for j in range(i+1, i+5):
                frames[j] = (frames[j][0],t+190000)
        result = video_recovery(points, frames, phases, 0)
        self.assertEqual(result["peak_age_ms"],190)
        self.assertAlmostEqual(result["catchup_ms"],523.333)
        self.assertEqual((result["first_catchup_ms"], result["second_catchup_ms"]), (result["catchup_ms"],0))
        self.assertEqual(phases[4]["catchup_ms"],0)
        # Нет доставки до следующего сбоя либо кадры догнались уже на дренировании.
        for cutoff in (4100000, 6200000):
            late = [(t,max(u,cutoff+50000) if u > cutoff-100000 else u) for t,u in frames]
            result = video_recovery(points, late, phases, 0)
            self.assertIsNone(result["catchup_ms"])
            self.assertEqual(result["video_recovered"],0)
        self.assertIsNone(video_recovery(points, frames[:-5], phases, 0)["catchup_ms"])
        # Более поздние кадры не должны скрыть один отсутствующий до конца фазы.
        self.assertIsNone(video_recovery(points, frames[:80]+frames[81:], phases, 0)["catchup_ms"])

    def test_repeated_ack_pause_with_and_without_bandwidth_recovery(self):
        for key, final in (("10.17", 8000), ("10.18", 20000)):
            for seed in range(4):
                for full in (False, True):
                    plan = schedule(CASES[key], seed, full)
                    self.assertEqual(sum(ms for _,ms,_ in plan) % 100, 25)
                    self.assertGreaterEqual(plan[-1][1], 15000 if full else 8000)
                    self.assertEqual([phase for phase,_,_ in plan], [1,2,3,3,3,2,3])
                    self.assertEqual([ms for _,ms,_ in plan[1:-1]], [250,150,2000,1000,250])
                    self.assertEqual([link.rate for _,_,link in plan], [20000,20000,20000,8000,final,final,final])
                    for phase,_,link in plan:
                        self.assertEqual(link.params()[2], 20000)
                        self.assertEqual((link.rtt, link.jitter, link.outage), (150, 2, 9 if phase == 2 else 0))

    def test_video_glitches_keep_the_same_feed_and_only_change_selected_direction(self):
        for key in (f"10.{i}" for i in range(1, 17)):
            delayed = key in ("10.15", "10.16")
            for seed in range(4):
                for full in (False, True):
                    plan = schedule(CASES[key], seed, full)
                    self.assertEqual(sum(ms for _,ms,_ in plan) % 100, 25)
                    recovery = plan[-1][1]
                    if delayed:
                        self.assertEqual(plan[-2], (3, 150, CASES[key].link))
                        recovery += plan[-2][1]
                    self.assertGreaterEqual(recovery, 15000 if full else 8000)
            phases = [1]+[2,3]*(3 if key == "10.7" else 1)
            self.assertEqual([phase for phase, _, _ in plan], phases + ([3] if delayed else []))
            for i, (phase, ms, link) in enumerate(plan):
                self.assertEqual(ms % 25, 0)
                narrower = key in ("10.9", "10.10", "10.12", "10.14", "10.15", "10.16") and i == len(plan)-1
                self.assertEqual(link.params()[1:3], (8000 if narrower else 20000, 20000))
                self.assertFalse(link.loss or link.revloss)
                if key in ("10.3", "10.4") and phase == 2:
                    self.assertEqual(link.outage, 8 if key == "10.3" else 9)
                if key in ("10.11", "10.12", "10.13", "10.14", "10.15", "10.16"):
                    self.assertEqual(link.rtt, 150)
                    self.assertEqual(link.jitter, 10 if key in ("10.13", "10.14", "10.16") else 2)
                    self.assertEqual(link.outage, 9 if phase == 2 else 0)
                    if phase == 2:
                        self.assertEqual(ms, 250)


    def test_rounds_separate_paired_volume_forecast_and_limit(self):
        row = dict(time_us="200", side="0", phase="CRUISE_PROBE", tx_bytes="900", rx_bytes="900", paired_bytes="900",
                   tx_us="1000", fit="unknown", hypothesis_Bps="0", limit_before="0", limit_after="1", action="flat-bw",
                   base_Bps="100", prior_rx_Bps="110", rx_Bps="121", error_Bps="10")
        rows = [row, dict(row, side="1"), dict(row, phase="DRAIN"), dict(row, time_us="100"), dict(row, time_us="301"),
                dict(row, paired_bytes="0", rx_bytes="700", limit_before="1"),
                dict(row, fit="match", hypothesis_Bps="125", action="forecast-match", time_us="300")]
        self.assertEqual(adaptive_rounds(rows, 100, 300),
                         dict(probe_rounds=3, paired_rounds=2, new_limits=2, limits_after_gain=1,
                              late_windows=0, late_confirmed=0, window_drops=0))
        for invalid in [dict(row, rx_bytes="700"), dict(row, fit="free"), dict(row, fit="match", hypothesis_Bps="125", paired_bytes="0")]:
            with self.assertRaises(ValueError):
                adaptive_rounds([invalid], 100, 300)

    def test_window_drops_require_both_clocks_and_missing_bytes(self):
        # 6.17L, seed 49940. Приём не растянулся, но после GAP не совпал объём.
        row = dict(time_us="9471469", side="0", path="0", phase="CRUISE", action="forward-queue", tx_bytes="6158",
                   rx_bytes="4926", tx_us="76401", rx_us="76111", window_us="58531", trend="1", forward_us="-361",
                   base_Bps="309816", safe_Bps="64721")
        others = [dict(row, **change) for change in (dict(window_us="38200"), dict(rx_us="76402"), dict(rx_bytes="6158"),
                  dict(safe_Bps="206544"), dict(forward_us="1"), dict(trend="0"), dict(action="window-drain"))]
        stats = adaptive_rounds([*others, row, dict(row, time_us="9600000", path="1")], 3000000, 10000000)
        self.assertEqual((stats["window_drops"], stats["window_drop_ms"], stats["window_drop_path"]), (2,6471.469,0))
        self.assertEqual(stats["window_drop_tx"]-stats["window_drop_rx"], 1232)

    def test_late_feedback_is_counted_once_per_path(self):
        begin = dict(time_us="101", side="0", phase="CRUISE", path="1", tail_first="35", tail_through="50")
        end = dict(begin, time_us="150", tail_through="0", tail_confirmed="1", tail_paired_bytes="12000",
                   tail_tx_Bps="135000", tail_rx_Bps="125000")
        rows = [begin, dict(begin, path="2"), end, end, dict(end, path="2", tail_confirmed="0"), dict(end, path="3")]
        stats = adaptive_rounds(rows, 100, 200)
        self.assertEqual((stats["late_windows"], stats["late_confirmed"]), (2, 1))
        for invalid in [dict(end, tail_paired_bytes="0"), dict(end, tail_tx_Bps="125000")]:
            with self.assertRaises(ValueError):
                adaptive_rounds([begin, invalid], 100, 200)

    def test_ack_cost_is_weighted_by_packets_and_entries(self):
        samples = [point(25000), point(50000), point(75000)]
        for row, counts in zip(samples, [(1, 2, 160, 2000), (3, 10, 560, 34000)]):
            for name, value in zip(("ack_packets", "ack_entries", "ack", "ack_delay_us"), counts):
                row[INDEX[name]] = value
        result = summary(samples, [], [], 0, 0, 0, 75000)
        self.assertEqual((result["ack_group"], result["ack_bytes"], result["ack_hold_ms"]), (3, 60, 3))

    def test_repeat_is_part_of_ack_cost_not_an_extra_packet(self):
        points = [point(25000),point(50000),point(75000),point(100000)]
        for i, (field, amount) in enumerate((("ack",150),("ack_piggy",75),("ack_other",25))):
            points[i][INDEX[field]] = amount
            points[i][INDEX["ack_repeat"]] = 25
        points[1][INDEX["ack_repeat_piggy"]] = 25
        points[3][INDEX["ack_retired"]] = 2
        result = summary(points, [], [], 0, 0, 0, 100000)
        self.assertEqual((result["ack_total"], result["ack_repeat"], result["ack_repeat_piggy"], result["ack_retired"]), (20, 6, 2, 2))
        for p in points:
            p[INDEX["ack_piggy"]] = None
        self.assertNotIn("ack_total", summary(points, [], [], 0, 0, 0, 100000))

    def test_serialization_uses_cost_and_rate_at_tx(self):
        tx = dict(case="mix", trial="1", side="0", path="0", event="tx", attempt="42", tx_us="100",
                  bytes="164", line_bytes="200", safe_Bps="125000")
        ack = dict(tx, event="ack", safe_Bps="250000", ack_us="20100", rtt_us="20000", peer_rx_us="10000")
        groups = read_samples([tx, ack], False, 2000)
        key = ("mix","1","0","0")
        self.assertEqual(groups[key+("RTT",)], [(20100,20000)])
        self.assertEqual(groups[key+("RTT_safe",)], [(20100,18400)])
        self.assertEqual(groups[key+("RTT_line",)], [(20100,19200)])
        with self.assertRaisesRegex(ValueError, "размера DATA"):
            read_samples([tx,dict(ack,path="1")], True, 2000)

    def test_line_sizes_ignore_empty_slices_and_weight_each_attempt(self):
        rows = [point(25000), point(50000), point(75000)]
        for row, counts in zip(rows, [(1, 1, 300, 300), (4, 1, 400, 1250)]):
            for name, value in zip(("attempts", "short_data", "data_min_line", "data_max_line"), counts):
                row[INDEX[name]] = value
        result = summary(rows, [], [], 0, 0, 0, 75000)
        self.assertEqual((result["data_min_line"], result["data_max_line"], result["short_pct"]), (300, 1250, 40))
        self.assertIsNone(summary(rows[-1:], [], [], 0, 0, 50000, 75000)["short_pct"])

    def test_source_line_uses_totals_and_handles_zero_delivery(self):
        rows = [point(25000, app=1000), point(50000)]
        for row in rows:
            row[INDEX["wire"]] = 600
        self.assertEqual(summary(rows, [], [], 1500, 0, 0, 50000)["source_line"], 1800)
        self.assertIsNone(summary(rows[1:], [], [], 1500, 0, 25000, 50000)["source_line"])
        self.assertIsNone(summary(rows, [], [], 0, 0, 0, 50000)["source_line"])

    def test_adaptive_events(self):
        begin = dict(kind="bbr", side="0", path="0", time_us="100", reason="phase", safe_Bps="12000", step_Bps="13500")
        begin.update({"from":"CRUISE", "to":"CRUISE_PROBE"})
        timeout = {**begin, "from":"CRUISE_PROBE", "to":"CRUISE", "reason":"feedback-timeout", "time_us":"300"}
        reset = dict(begin, kind="path", reason="reset")
        self.assertEqual(adaptive_events([begin, reset, begin])["probes"], 2)
        window = dict(begin, reason="window-probe", step_Bps="12000", cwnd_after=4000, cwnd_before=3000)
        self.assertEqual(adaptive_events([window])["probes"], 1)
        with self.assertRaisesRegex(ValueError, "проба окна"):
            adaptive_events([dict(window, cwnd_after=3000)])
        rows = [begin, dict(begin, path="1"), timeout, dict(timeout, path="1", reason="probe-accepted")]
        self.assertEqual(adaptive_events(rows), dict(probes=2, accepted=1, expired=1, drains=0))
        with self.assertRaisesRegex(ValueError, "переход"):
            adaptive_events([begin, begin])
        with self.assertRaisesRegex(ValueError, "без прибавки"):
            adaptive_events([dict(begin, step_Bps="12000")])

    def test_adaptive_recovery(self):
        guard = dict(kind="recovery", side="0", path="0", time_us="100", reason="no-progress", cwnd_after="1084")
        first = dict(guard, time_us="200", reason="first-response", cwnd_before="1084", cwnd_after="4336")
        fresh = dict(first, time_us="300", reason="delivery-confirmed", fresh_feedback="1", acked_bytes="1084")
        probe = dict(kind="bbr", side="0", path="0", time_us="400", reason="phase", safe_Bps="12000", step_Bps="13500")
        probe.update({"from":"CRUISE", "to":"CRUISE_PROBE"})
        self.assertEqual(adaptive_events([guard, first, dict(probe, path="1"), fresh, probe])["probes"], 2)
        short = dict(first, reason="till-probe")
        rtt = dict(fresh, reason="rtt-confirmed", fresh_feedback="0", rtt_us="150000", value="3252", threshold="3252")
        self.assertEqual(adaptive_events([guard, short, rtt, probe])["probes"], 1)
        self.assertEqual(adaptive_events([dict(guard, cwnd_after="4336"), fresh, probe])["probes"], 1)
        with self.assertRaisesRegex(ValueError, "подтверждённого RTT"):
            adaptive_events([guard, first, rtt])
        with self.assertRaisesRegex(ValueError, "первом ответе"):
            adaptive_events([guard, short, short])
        with self.assertRaisesRegex(ValueError, "Рост до подтверждения"):
            adaptive_events([guard, short, probe])
        with self.assertRaisesRegex(ValueError, "первом ответе"):
            adaptive_events([guard, dict(short, cwnd_after="4337")])
        for bad in (dict(value="3251"), dict(acked_bytes="0"), dict(rtt_us="0"), dict(rtt_us="4294967295"), dict(threshold="1")):
            with self.assertRaisesRegex(ValueError, "подтверждённого RTT"):
                adaptive_events([guard, short, dict(rtt, **bad)])
        with self.assertRaisesRegex(ValueError, "первом ответе"):
            adaptive_events([guard, dict(first, cwnd_after="151760")])
        with self.assertRaisesRegex(ValueError, "без свежей доставки"):
            adaptive_events([guard, first, dict(fresh, fresh_feedback="0")])
        with self.assertRaisesRegex(ValueError, "Рост до подтверждения"):
            adaptive_events([guard, first, probe])

    def test_mobile_thaw(self):
        for full in (False, True):
            quick = schedule(CASES["8.5B"], 1, full)
            slow = schedule(CASES["8.5S"], 1, full)
            self.assertEqual(quick, slow[:2] + slow[3:])
            phase, ms, link = slow[2]
            self.assertEqual((phase, ms, link.rtt, link.rate, link.reverse, link.outage), (4, 5000, 30, 200, 2000, 0))
            self.assertEqual(quick[1][2].outage, 1)
            self.assertEqual(CASES["8.5B"].queue, CASES["8.5S"].queue)
        line = "Network thaw pending=40 originals=40 advances=26 first_us=3400 gap_us=46500 cleared_us=1120000 retries=2"
        result = thaw_summary(line)
        self.assertEqual((result["thaw_first_ms"], result["thaw_gap_ms"], result["thaw_clear_ms"]), (3.4, 46.5, 1120))
        self.assertEqual(result["thaw_retries"], 2)
        with self.assertRaisesRegex(ValueError, "ACK_TILL"):
            thaw_summary(line.replace("originals=40", "originals=41"))

    def test_short_profiles_change_only_message_size(self):
        for i in range(1,6):
            fixed = CASES[f"9.6{i}"]
            mixed = CASES[f"9.6{i}M"]
            self.assertTrue(fixed.cold and mixed.cold and mixed.mixed and not fixed.mixed)
            self.assertEqual((fixed.feed, mixed.feed), (1, 1))
            self.assertEqual(schedule(fixed, 1), schedule(mixed, 1))
            self.assertEqual(schedule(fixed, 1, True), schedule(mixed, 1, True))

    def test_glitch_is_brief_and_keeps_rate(self):
        plan = schedule(CASES["9.53"], 1)
        self.assertEqual([(ms, link.rtt, link.rate) for _,ms,link in plan],
                         [(160,50,30000),(25,56,30000),(14815,50,30000)])
        self.assertTrue(all(phase == 0 for phase,_,_ in plan))

    def test_growth_controls_use_a_cold_start_and_fixed_reverse_capacity(self):
        for i in range(1, 9):
            case = CASES[f"9.7{i}"]
            self.assertTrue(case.cold)
            self.assertEqual(schedule(case, 7), [(0, 15000 if i == 4 else 8000, case.link)])
            self.assertEqual(case.link.reverse, 30000)
            if i >= 5:
                self.assertEqual(case.link.rtt, 50)
                self.assertNotEqual(case.link.rate == 30000, case.link.jitter == 1)
        self.assertEqual(schedule(CASES["9.78"], 7), schedule(CASES["9.79"], 7))
        self.assertEqual((CASES["9.78"].queue, CASES["9.79"].queue), (512, 2048))

    def test_periodic_to_bulk_controls(self):
        for i, rate in enumerate((1000, 1500, 2000, 4000, 8000, 12000, 16000, 30000, 8000), 1):
            case = CASES[f"9.8{i}"]
            self.assertTrue(case.periodic and not case.cold)
            self.assertEqual((case.link.rtt, case.link.rate, case.link.jitter), (200, rate, 3 if i == 9 else 0))
            self.assertEqual(schedule(case, 7), [(0, 15000, case.link)])

    def test_distant_capacity_steps_preserve_reverse_path(self):
        for key, low, high in (("8.7D", 1000, 10000), ("8.8D", 2000, 10000), ("8.7S", 1000, 1100)):
            stages = schedule(CASES[key], 7)
            self.assertEqual([(i, link.rate) for i, _, link in stages], [(1, low), (2, high), (3, low)])
            self.assertTrue(all(link.rtt == 200 and link.reverse == 10000 for _, _, link in stages))

    def test_slow_phase_can_stand_alone(self):
        for full in (False, True):
            frozen = schedule(CASES["8.5S"], 1, full)
            self.assertEqual(schedule(CASES["8.5N"], 1, full), frozen[:1]+frozen[2:])
            held = schedule(CASES["8.5L"], 1, full)
            self.assertEqual(held[:-1], frozen[:2])
            self.assertEqual(held[-1], (4, frozen[2][1]+frozen[3][1], frozen[2][2]))

    def test_tracking_uses_elapsed_time_and_distinguishes_probes(self):
        rows = [point(10000, 10000), point(30000, 20000), point(40000, 10000), point(60000, 20000)]
        for p, safe in zip(rows, (8800, 9600, 8400, 8800)):
            p[INDEX["safe"]] = safe
            p[INDEX["pace"]] = 11000
        # Ровно +5% разделяет два эпизода. Пробы не увеличивают ошибку опоры.
        self.assertEqual(tracking(rows), dict(safe_kbps=9000, pace_kbps=11000, safe_error_pct=12.5,
                                              safe_over5_pct=83.333, pace_over5_pct=100, safe_longest_ms=30))
        rows[1][INDEX["capacity"]] = 0
        with self.assertRaisesRegex(ValueError, "30000"):
            tracking(rows)

    def test_tracking_profiles(self):
        linear, sine, control = [schedule(CASES[key], 1) for key in ("2.7", "2.8", "2.9")]
        for plan in (linear, sine, control):
            self.assertLessEqual(len(plan), 1024)
            self.assertTrue(all((link.rtt, link.reverse, link.jitter, link.loss) == (50, 10000, 0, 0) for _,_,link in plan))
        self.assertEqual([(ms, link.rate) for _,ms,link in linear if ms != 25],
                         [(2000, 10000), (2000, 14000), (2000, 10000), (2000, 6000)])
        self.assertEqual(len(linear), 364)
        for i, mean in enumerate((12000, 12000, 8000)):
            rates = [link.rate for _,ms,link in linear[121*i+1:121*i+121] if ms == 25]
            self.assertEqual(sum(rates), 120*mean)
            self.assertTrue(all(abs((b-a) - (1 if i == 0 else -1)*4000/120) < 1 for a,b in zip(rates,rates[1:])))
        wave = [link.rate for _,ms,link in sine if ms == 25]
        self.assertEqual(len(wave), 960)
        self.assertEqual(wave[:480], wave[480:])
        self.assertEqual((min(wave), max(wave), sum(wave)), (6000, 14000, 9600000))
        self.assertGreater(wave[1]-wave[0], wave[119]-wave[118])
        self.assertEqual([(ms, link.rate) for _,ms,link in control], [(17000, 10000)])

    def test_schedule(self):
        def intervals(key, full=False):
            stages = schedule(CASES[key], 1, full)
            return [sum(ms for phase, ms, _ in stages if phase == i) for i in (0,1,2,3)]

        for key in ("2.4","2.5","3.5","4.4","4.4L","6.6"):
            self.assertEqual(intervals(key), [0,10000,20000,20000])
            self.assertEqual(intervals(key, True), [0,15000,30000,30000])
        for key in ("5.2","5.3","5.5","7.1","8.4B","8.6","9.41","9.45B"):
            self.assertEqual(schedule(CASES[key], 1), schedule(CASES[key], 1, True))
        self.assertEqual(intervals("8.5B"), [0,15000,500,15000])
        routes = [link.params()[:3] for _, _, link in schedule(CASES["6.6"], 1)]
        self.assertEqual(routes, [(150,10000,10000), (150,10000,1000), (150,10000,10000)])
        for case in CASES.values():
            self.assertLessEqual(sum(ms for _,ms,_ in schedule(case, 1)), sum(ms for _,ms,_ in schedule(case, 1, True)))

    def test_physical_cores(self):
        cores = physical_cores()
        self.assertTrue(cores)
        self.assertTrue(set(cores) <= os.sched_getaffinity(0))
        siblings = [Path(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list") for cpu in cores]
        if all(path.exists() for path in siblings):
            self.assertEqual(len({path.read_text() for path in siblings}), len(cores))

    def test_rs_threshold(self):
        def outcomes(reports):
            return summary([point(3000000, 3000000)], [], reports, 0, 0, 0, 3000000)

        for count in (0, 1, 2, 5, 10):
            r = outcomes([(100,0,count)])
            self.assertEqual(r["failed_data"], count)
            self.assertEqual(r["exceed"], int(count > 1))
        self.assertFalse(outcomes([(100,0,1),(200,1,1)])["exceed"])
        self.assertFalse(outcomes([(100,0,1),(1000100,0,1)])["exceed"])
        self.assertTrue(outcomes([(100,0,1),(1000099,0,1)])["exceed"])
        self.assertFalse(outcomes([(100,0,2),(1000101,1,0)])["later"])
        self.assertTrue(outcomes([(100,0,2),(1000101,0,0)])["later"])

    def test_frame_boundaries(self):
        t = WARMUP_US
        # Фактический poll позже расписания. Кадр на границе принадлежит следующей фазе.
        frames = [(t,t+1000),(t+1000000,t+1001000)]
        a = summary([point(1000100,1000100)], frames, [], 1500, t+10, t, t+1000000)
        b = summary([point(2000100,1000000)], frames, [], 1500, t+10, t+1000000, t+2000000)
        for group in (a,b):
            self.assertEqual((group["frames"],group["finished"],group["missing"],group["p95"]), (30,1,29,1))

    def test_sustained_line(self):
        points = [point(i*25000) for i in range(1,82)]
        for row in points[1:]:
            row[INDEX["wire"]] = 24500
        self.assertEqual(sustained(points, 8000), (25,2025))
        self.assertEqual(sustained(points[:-1], 8000), (None,None))
        points[-1][INDEX["wire"]] -= 1
        self.assertEqual(sustained(points, 8000), (None,None))

    def test_pure_wait_and_drain(self):
        rows = [point(25000),point(50000)]
        for r, count, duration in zip(rows,[3,1],[3000,5000]):
            r[INDEX["starts"]], r[INDEX["wait_us"]] = count, duration
            r[INDEX["peak_ms"]] = duration/count/1000
        frames = [(0,2000),(33333,50001)]
        result = summary(rows, frames, [], 1500, 0, 0, 50000, 50000)
        self.assertEqual((result["line_wait_ms"],result["line_peak_ms"]), (2,5))
        self.assertEqual((result["finished_at_stop"],result["pending_frames"],result["finished_after"],result["missing"]), (1,1,1,0))

    def test_startup_peak_is_relative_to_phase_and_independent_of_t98(self):
        with tempfile.TemporaryDirectory() as directory:
            events = Path(directory)/"events.csv"
            events.write_text("time_us,side,reason,forward_rate_reason\n")
            rows = [point(5000000+i*25000) for i in range(1, 101)]
            self.assertIsNone(ramp(rows, events, 0)["early_peak_ms"])
            for i, peak in ((59, 12), (60, 33)):
                rows[i][INDEX["starts"]] = 1
                rows[i][INDEX["peak_ms"]] = peak
            result = ramp(rows, events, 0)
            self.assertFalse(result["stable"])
            self.assertEqual((result["early_peak_ms"], result["tail_peak_ms"]), (12, 33))
            for r in rows:
                r[INDEX["wire"]] = 25000
            result = ramp(rows, events, 0)
            self.assertTrue(result["stable"])
            self.assertEqual(result["early_peak_ms"], 12)

    def test_bulk_rate_uses_actual_slices_after_phase_change(self):
        with tempfile.TemporaryDirectory() as directory:
            events = Path(directory)/"events.csv"
            events.write_text("time_us,side,reason\n")
            rows = [point(3000000+i*25000, app=20000 if 20 < i <= 40 else 1000) for i in range(1,43)]
            self.assertIsNone(ramp(rows[:39], events, 0)["bulk_kbps"])
            self.assertEqual(ramp(rows, events, 0)["bulk_kbps"], 6400)
            rows[39][INDEX["dt"]] += 10000
            for row in rows[39:]:
                row[INDEX["us"]] += 10000
            self.assertAlmostEqual(ramp(rows, events, 0)["bulk_kbps"], 3200000/510, places=2)

    def test_ramp(self):
        with tempfile.TemporaryDirectory() as directory:
            events = Path(directory)/"events.csv"
            events.write_text("time_us,side,reason,forward_rate_reason\n500,0,no-forward-rate,no-rx-baseline\n")
            rows = [point(i*25000, app=21250) for i in range(1,11)]
            self.assertIsNone(ramp(rows[:-1], events, 0)["t85_ms"])
            result = ramp(rows, events, 0)
            self.assertEqual((result["t85_ms"], result["tail_kbps"], result["no_baseline"]), (250,6800,1))
            for row in rows:
                row[INDEX["wire"]] = 22000
                row[INDEX["ethernet"]] = 21600
                row[INDEX["wait_window"]] = 5000
            rows[0][INDEX["app"]] -= 1
            self.assertEqual(ramp(rows, events, 0)["line_t85_ms"], 250)
            metrics = summary(rows, [], [], 0, 0, 0, 250000)
            self.assertEqual((metrics["wire"], metrics["ethernet"], metrics["wait_window_pct"]), (7040, 6912, 20))
            self.assertFalse(ramp(rows, events, 0)["reached"])
            self.assertEqual(ramp(rows+[point(275000, app=21250)], events, 0)["t85_ms"],275)


if __name__ == "__main__":
    unittest.main()
