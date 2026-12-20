"""Проверка детектора без прав на netns. Эталон не зависит от UDP и планировщика."""

from contextlib import ExitStack, redirect_stdout
import io
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock

from route_stress import Stress, check_routes, loop_keys, replay_transit
from route_transit import transit_rows


def state(name, peers, routes):
    return {"self": name, "links": dict.fromkeys(peers, 1), "routes": routes, "ns": 1,
            "loops": 0, "path_errors": 0, "recovery": 0, "errors": 0, "received": []}


def line():
    return {"a": state("a", "b", {"b": "bbb", "c": "bbbc"}),
            "b": state("b", "ac", {"a": "aaa", "c": "ccc"}),
            "c": state("c", "b", {"b": "bbb", "a": "bbba"})}


class RouteTest(unittest.TestCase):
    def test_transit_waits_distinguish_local_and_other_outputs(self):
        prefix = "router transit queue action="
        meta = " out=b group=g src=a dst=c svc=240 epoch=7 seq=1 flags=0c depth=1 payload=8 bytes=327 pairs=2 input=1 input_bytes=500"
        line = "router wire TX group=g src=a dst=c svc=240 hops=2 bytes=111"
        events = [
            prefix + "enqueue entry=1 t_us=1000" + meta,
            prefix + "busy entry=1 t_us=1100" + meta,
            line + " out=d t_us=1200",
            "router wire TX group=g src=d dst=b svc=59 hops=1 bytes=56 out=b t_us=2000 input=0",
            prefix + "enqueue entry=2 t_us=2500" + meta,
            prefix + "chosen entry=1 t_us=3000" + meta.replace("input=1", "input=0"),
            line + " out=b t_us=3100",
            line.replace("group=g", "group=h") + " out=b t_us=3200",
            prefix + "reroute entry=2 t_us=4500" + meta,
        ]
        one, two = transit_rows(events, {})
        self.assertEqual((one["busy_checks"], one["first_tx_ms"], one["wait_ms"]), (1, 1, 2))
        self.assertEqual((one["local_tx"], one["other_tx"], one["wire_bytes"]), (1, 1, 56))
        self.assertEqual((one["first_empty_ms"], two["first_empty_ms"]), (1, 0.5))
        self.assertEqual((two["same_pair_tx"], two["local_tx"], two["busy_checks"], two["action"]), (1, 0, 0, "reroute"))
        self.assertEqual(two["other_tx"], 2)
        start = prefix + "enqueue entry=3 t_us=4600" + meta
        end = prefix + "reroute entry=3 t_us=4700" + meta
        self.assertIsNone(next(transit_rows([start, end], {}))["first_empty_ms"])
        self.assertEqual(next(transit_rows([start.replace("input=1", "input=0"), end], {}))["first_empty_ms"], 0)

    def test_connect_does_not_wait_for_unrelated_pair(self):
        test = Stress.__new__(Stress)
        test.states = line()
        test.agents = {name: Mock(ed25519=name) for name in test.states}
        for node in test.states.values():
            node["denied"] = []
        test.states["b"]["denied"] = ["a"]
        del test.states["c"]["routes"]["a"]
        test.event, test.ms, test.changed = Mock(), Mock(return_value=100), 0

        def wait(label, poll, seconds):
            test.agents["b"].rpc.assert_called_once_with("route_connect", peer="c")
            test.agents["a"].rpc.assert_not_called()
            test.states["b"]["denied"].clear()
            self.assertFalse(poll())
            test.agents["a"].rpc.assert_called_once_with("route_connect", peer="b")
            test.states["c"]["routes"]["a"] = "bbba"
            return poll()

        test.wait = wait
        test.connect([("a", "b"), ("a", "c"), ("b", "c")])
        test.agents["b"].rpc.assert_called_once()
        self.assertEqual(test.agents["a"].rpc.call_count, 2)
        test.agents["a"].rpc.assert_called_with("route_connect", peer="c")

    def test_cut_traffic_count_independent_of_poll_interval(self):
        for times in (range(1500, 2050, 10), (1549, 1550, 1800, 2300), (2450,)):
            test = Stress.__new__(Stress)
            test.event, test.probes, test.changed = Mock(), Mock(), 100
            batch = 0
            for at in times:
                test.ms = Mock(return_value=100 + at)
                batch = test.cut_traffic(batch)
                self.assertEqual(batch, max(0, min(10, (at - 1550) // 50 + 1)))
            self.assertEqual(test.probes.call_count, 10)
            self.assertEqual(sum(len(call.args[0]) for call in test.probes.call_args_list), 50)

    def test_partition_and_down_are_different(self):
        states = line()
        self.assertEqual(check_routes(states, set())[1], [])
        graph, issues = check_routes(states, {("b", "c")})
        self.assertFalse(graph["c"])
        self.assertIn(("blocked", "c", ["a", "b", "c"]), issues)
        self.assertFalse(loop_keys(issues))
        states["c"]["links"]["b"] = 0
        self.assertIn(("not_ready", "c", ["a", "b", "c"]), check_routes(states, set())[1])
        states["c"]["routes"].clear()
        for src in "ab":
            del states[src]["routes"]["c"]
        self.assertEqual(check_routes(states, {("b", "c")})[1], [])

    def test_missing_and_longer_route(self):
        states = line()
        states["a"]["links"]["c"] = states["c"]["links"]["a"] = 1
        self.assertIn(("longer", "c", ["a", "b", "c"]), check_routes(states, set())[1])
        del states["b"]["routes"]["c"]
        self.assertIn(("missing", "c", ["a", "b"]), check_routes(states, set())[1])

    def test_follow_transit_choice_not_advertisement_or_local_choice(self):
        states = line()
        states["b"]["routes"]["c"] = "cac"
        _, issues = check_routes(states, set())
        self.assertIn(("loop", "c", ["a", "b", "a"]), issues)
        self.assertIn(("stale", "c", ["b", "c"]), issues)
        self.assertNotIn(("loop", "c", ["b", "a", "b"]), issues)

    def test_same_cycle_from_different_sources(self):
        issues = [("loop", "d", list(p)) for p in ("abcb", "bcb", "cbc")]
        self.assertEqual(loop_keys(issues), {("d", ("b", "c"))})

    def test_single_skewed_slice_repeated_cycle_and_real_drop(self):
        with ExitStack() as stack:
            directory = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            stack.enter_context(redirect_stdout(io.StringIO()))
            args = SimpleNamespace(seed=1, nodes=3, rounds=1, interval_ms=40)
            test = Stress(SimpleNamespace(nodes=[], directory=directory), args, stack)
            states = line()
            test.ips = {k: k for k in states}
            test.agents = {k: Mock(ed25519=k) for k in states}

            def sample():
                for k, s in states.items():
                    test.agents[k].receive.return_value = dict(s, links=list(s["links"].items()))
                test.sample()

            states["b"]["routes"]["c"] = "aaac"
            sample()
            self.assertFalse(test.report["failures"])
            sample()
            self.assertIn("repeated_loop", test.report)
            self.assertFalse(test.clean)
            test.start -= 1_100_000_000
            sample()
            self.assertTrue(test.report["failures"])
            self.assertEqual(test.report["longest_cycle"]["dst"], "c")
            self.assertEqual(test.report["longest_cycle"]["cycle"], ("a", "b"))
            states["b"]["routes"]["c"] = "ccc"
            states["a"]["loops"] = 1
            sample()
            sample()
            self.assertEqual(test.report["loops"], 1)
            self.assertEqual(test.report["loop_slices"], 3)
            self.assertEqual(test.report["first_router_loop"]["node"], "a")

    def test_reset_and_wire_guard_do_not_hide_losses(self):
        with ExitStack() as stack:
            directory = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            stack.enter_context(redirect_stdout(io.StringIO()))
            args = SimpleNamespace(seed=1, nodes=3, rounds=1, interval_ms=40)
            test = Stress(SimpleNamespace(nodes=[], directory=directory), args, stack)
            test.pending = {8: ("a", "c", 1, "withdraw")}
            test.closed["a", "c"] = 2
            test.report["unsafe_tx"] = 1
            self.assertTrue(test.reset(8))
            test.finish()
            self.assertFalse(test.report["pass"])
            self.assertEqual(len(test.report["failures"]), 2)

    def test_one_sided_standby_link_blocks_convergence(self):
        with ExitStack() as stack:
            directory = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            args = SimpleNamespace(seed=1, nodes=3, rounds=1, interval_ms=40)
            test = Stress(SimpleNamespace(nodes=[], directory=directory), args, stack)
            states = line()
            states["a"]["links"]["c"] = 1
            self.assertFalse(check_routes(states, set())[1])
            for name, s in states.items():
                test.ips[name] = name
                agent = test.agents[name] = Mock(ed25519=name)
                agent.receive.side_effect = lambda *a, s=s, **kw: dict(s, links=list(s["links"].items()))
            test.sample()
            self.assertFalse(test.clean)
            self.assertEqual(test.report["one_sided"]["edge"], ("a", "c"))
            del states["a"]["links"]["c"]
            test.sample()
            self.assertTrue(test.clean)

    def test_alternative_does_not_revisit_source(self):
        states = line()
        states["b"].update(routes={"c": "aac"}, alternatives={"c": ["a", "c"]})
        graph, _ = check_routes(states, set())
        self.assertEqual(replay_transit(states, graph, "a", "c"), ("detour", ["a", "b", "c"]))
        states["b"]["alternatives"].clear()
        self.assertEqual(replay_transit(states, graph, "a", "c"), ("prevented", ["a", "b"]))

    def test_only_sender_close_after_submission_allows_retry(self):
        test = Stress.__new__(Stress)
        test.pending = {42: ("a", "b", 100, "recovery")}
        test.closed = {("b", "a"): 101, ("a", "b"): 99}
        self.assertFalse(test.reset(42))
        test.closed["a", "b"] = 101
        self.assertTrue(test.reset(42))

    def test_receipt_requires_matching_peer_and_serial(self):
        with ExitStack() as stack:
            directory = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            stack.enter_context(redirect_stdout(io.StringIO()))
            args = SimpleNamespace(seed=1, nodes=3, rounds=1, interval_ms=40)
            test = Stress(SimpleNamespace(nodes=[], directory=directory), args, stack)
            test.pending = {8: ("a", "c", 1, "withdraw")}
            for k, s in line().items():
                test.ips[k] = k
                agent = test.agents[k] = Mock(ed25519=k)
                if k == "c":
                    s["received"] = [(8, 2, "b"), (8, 123000001, "a"), (8, 123000002, "a")]
                agent.receive.return_value = dict(s, links=list(s["links"].items()))
            test.sample()
            self.assertEqual(len(test.report["failures"]), 2)
            self.assertEqual(test.report["delivered"], 1)
            self.assertEqual(test.report["slowest_probe"]["elapsed_ms"], 123)

    def test_recovery_in_later_churn_does_not_count(self):
        with ExitStack() as stack:
            directory = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            stack.enter_context(redirect_stdout(io.StringIO()))
            args = SimpleNamespace(seed=1, nodes=3, rounds=1, interval_ms=40)
            test = Stress(SimpleNamespace(nodes=[], directory=directory), args, stack)
            test.agents["n02"] = Mock()
            test.recovery_begin, test.recovery_end = 12, 14
            (directory / "n02").mkdir()
            (directory / "n02" / "utun.log").write_text(
                "lab: RPC id=12 op=route_state\nrecovery attempt: peer=x\nlab: RPC id=14 op=route_state\n"
                "recovery route: restored=1\nrecovery complete: targets=1\n")
            test.finish()
            self.assertFalse(test.report["pass"])
            self.assertEqual(test.report["recovery_window_n02"], {"attempt": 1})


if __name__ == "__main__":
    unittest.main()
