"""Фиксированные трассы наблюдателя восстановления. Время в микросекундах."""
import unittest

from recovery import Sender, check_traffic, episode_result, pause_ingress


def tx(sender, seq, serial, epoch=1, number=1, now=1):
    attempt = (seq << 16) | number
    sender.send(now, attempt, (epoch << 32) | serial)
    return attempt


class RecoveryTest(unittest.TestCase):
    def setUp(self):
        self.sender = Sender(0, 0)
        self.serial = (1 << 32) | 100

    def test_one_datagram_and_duplicates(self):
        s = self.sender
        a, b = tx(s, 1, 1), tx(s, 2, 2)
        # В одной группе пришли в обратном порядке. ACK_TILL перекрывает обе записи.
        entries = [(b, False), (a, False)]
        self.assertEqual(s.group(10, self.serial, 2, 2, entries, [2, 1], b), 2)
        self.assertEqual(s.group(10, self.serial, 2, 2, entries, [], 0), 0)
        self.assertFalse(s.opened)
        self.assertEqual(s.samples, 1)
        with self.assertRaisesRegex(ValueError, "точка скорости"):
            s.group(10, self.serial, 2, 2, entries, [], b)

    def test_first_overtake_does_not_move(self):
        s = self.sender
        a, b, c = [tx(s, i, i) for i in range(1, 4)]
        s.group(1000, self.serial, 0, 1, [(b, False)], [2], b)
        s.group(8000, self.serial, 0, 2, [(c, False)], [3], c)
        s.group(31000, self.serial, 3, 3, [(a, False)], [1], 0)
        self.assertEqual(s.closed, {1:30000})
        self.assertFalse(s.pending)

    def test_no_overtaking_across_links_or_generations(self):
        for epoch in (2, 257):
            s = Sender(0, 0)
            a, b = tx(s, 1, 1), tx(s, 2, 2, epoch)
            s.group(3, (epoch << 32) | 2, 0, 1, [(b, False)], [2], b)
            self.assertFalse(s.opened)
            s.group(4, (epoch << 32) | 2, 2, 2, [(a, False)], [1], 0)
            self.assertNotIn(a, s.acked)
            self.assertFalse(s.pending)

    def test_only_advance_deadline_of_first_missing_original(self):
        s = self.sender
        a, b, c = [tx(s, i, i) for i in range(1, 4)]
        first = s.tx[a][1]
        with self.assertRaisesRegex(ValueError, "Нет обгона"):
            s.shorten(1, first, 6000)
        s.group(1000, self.serial, 0, 1, [(c, False)], [3], c)
        for seq, serial in [(1, first+(1 << 32)), (2, s.tx[b][1])]:
            with self.assertRaisesRegex(ValueError, "чужой"):
                s.shorten(seq, serial, 6000)
        with self.assertRaisesRegex(ValueError, "раньше наблюдения"):
            s.shorten(1, first, 999)
        s.shorten(1, first, 6000)
        s.shorten(1, first, 5000)
        with self.assertRaisesRegex(ValueError, "Отложен"):
            s.shorten(1, first, 5001)
        tx(s, 1, 4, number=2, now=5000)
        with self.assertRaisesRegex(ValueError, "Нет обгона"):
            s.shorten(1, first, 5000)
        self.assertEqual(s.earlier, {1:5000})

    def test_repeat_then_till_and_late_original(self):
        s = self.sender
        a, b = tx(s, 1, 1), tx(s, 2, 2)
        s.rto[a] = 50
        # Освобождение через ACK_REPEAT без точного замера.
        s.group(60, self.serial, 0, 1, [], [2], 0)
        self.assertEqual(s.repeat_ack, 1)
        self.assertEqual(s.group(80, self.serial, 2, 2, [(a, False)], [1], 0), 1)
        self.assertEqual(s.group(100, self.serial, 2, 2, [(b, False)], [], 0), 0)
        self.assertEqual(s.samples, 0)
        self.assertFalse(s.opened)

    def test_rs_repair_and_retry_never_measure_bandwidth(self):
        for recovered in (False, True):
            s = Sender(0, 0)
            first = tx(s, 1, 1)
            attempt = first if recovered else tx(s, 1, 2, number=2)
            with self.assertRaisesRegex(ValueError, "точка скорости"):
                s.group(10, self.serial, 1, 1, [(attempt, recovered)], [1], attempt)

    def test_partial_reports_and_rescued_original(self):
        s = self.sender
        a, b = tx(s, 1, 128), tx(s, 2, 129)
        retry = tx(s, 2, 130, number=2)
        s.report(100, 1 << 32 | 128, "0"*128)
        self.assertEqual(s.history([a, b]), ("unknown", None, None, "no-report"))
        s.report(110, 1 << 32 | 256, "11"+"0"*126)
        self.assertEqual(s.history([a, b])[0], "unknown")
        s.group(150, self.serial+30, 2, 2, [(retry, False)], [2], 0)
        self.assertEqual(s.history([a, b]), ("retry", {b}, 150, ""))
        s.group(180, self.serial+30, 2, 2, [(b, False)], [], 0)
        self.assertEqual(s.history([a, b])[3], "ambiguous-attempt")

    def test_skipped_window_is_not_a_clean_path(self):
        s = self.sender
        first = tx(s, 1, 1)
        s.report(100, 1 << 32 | 256, "0"*128)
        self.assertEqual(s.history([first]), ("unknown", None, None, "skipped-window"))
        with self.assertRaisesRegex(ValueError, "Повтор окна"):
            s.report(101, 1 << 32 | 256, "0"*128)

    def test_timeout_not_a_loss(self):
        s = self.sender
        first = tx(s, 1, 1)
        s.rto[first] = 20
        s.group(30, self.serial, 1, 1, [(first, False)], [1], 0)
        s.report(100, 1 << 32 | 128, "01"+"0"*126)
        self.assertEqual(s.history([first]), ("intact", set(), 100, ""))

    def test_check_bytes_and_delayed_coalesced_replies(self):
        episode = dict(resume=100, checks=[(5, 0, 60), (15, 123, 1100), (35, 0, 65), (55, 0, 60), (100, 0, 60)],
                       replies=[(98, 1, 61), (101, 2, 77)])
        self.assertEqual(check_traffic(episode), dict(data_checks=1, requests=3, request_bytes=185, check_bytes=1285,
                                                     requests_after=1, check_bytes_after=60, requests_rx=3, replies=2,
                                                     replies_after=1, reply_bytes=138))

    def test_ingress_excludes_reverse_and_between_pauses(self):
        forward = dict(phase="changed", side="0", channel_received_bytes="80")
        rows = [forward, dict(forward, side="1"), forward, dict(forward, phase="restored"), forward]
        self.assertEqual(list(pause_ingress(rows)), [160, 80])

    def test_unmatched_logical_delivery_is_an_error(self):
        with self.assertRaisesRegex(ValueError, "Доставлено"):
            self.sender.group(100, self.serial, 1, 2, [], [], 0)

    def test_old_till_does_not_time_repair(self):
        first = tx(self.sender, 1, 1)
        tx(self.sender, 2, 2)
        copy = tx(self.sender, 2, 3, number=2, now=15000)
        episode = dict(fault="drop", start=1000, low=0, end=2, resume=10000, answer=11000,
                       progress=11000, clear=41000, checks=[], replies=[])
        result = episode_result(self.sender, episode, {first:500, copy:30000}, {1:first, 2:copy})
        self.assertEqual(result["progress_ms"], 1)
        self.assertEqual(result["first_repair_ms"], 20)


if __name__ == "__main__":
    unittest.main()
