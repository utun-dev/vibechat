"""Непривилегированные проверки границы сетевых операций стенда."""

import hashlib
import re
import tempfile
import unittest
from ipaddress import ip_address
from pathlib import Path
from unittest.mock import Mock, patch

from media import Trial, first_relay, ingress_monitor, received_lanes, topology
from network import Network, nat_rules
from run import stable_snapshot
from topology import NATS


class IsolationTest(unittest.TestCase):
    def test_ingress_reads_keeper_namespace_and_flushes_on_timeout(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dev = root / "dev"
            dev.write_text(" lo: 900 0\n eth0: 123 0\n")
            net = Mock(directory=root, namespaces={"n02": (Mock(pid=1234), None)})
            with patch("media.Path", return_value=dev) as proc:
                with self.assertRaises(TimeoutError), ingress_monitor(net, ["n02"]):
                    raise TimeoutError
                net.prefix.assert_called_once_with("n02")
                proc.assert_called_once_with("/proc/1234/net/dev")
            rows = (root / "ingress.csv").read_text().splitlines()
            self.assertEqual(rows[0], "t_us,node,rx_bytes")
            self.assertGreaterEqual(len(rows), 3)
            self.assertTrue(all(r.endswith(",n02,123") for r in rows[1:]))
            net.prefix.side_effect = RuntimeError("namespace changed")
            with patch("media.Path") as proc:
                with self.assertRaisesRegex(RuntimeError, "namespace changed"), ingress_monitor(net, ["n02"]):
                    self.fail("unexpected monitor start")
                proc.assert_not_called()

    def test_slow_first_ignores_pending_connection_and_unstarted_lane(self):
        window = dict(received=0, mask=3, lane_bytes=[4096, 0, 4096, 0, 0, 0, 0, 0])
        self.assertEqual(received_lanes(window), 0)
        window["received"] = 4096
        self.assertEqual(received_lanes(window), 1)
        window["lane_bytes"][1] = 4096
        self.assertEqual(received_lanes(window), 3)

    def test_slow_first_needs_a_matching_downstream_lane(self):
        tree = {("b", 0, 3): "a", ("c", 1, 1): "b", ("d", 0, 4): "b"}
        self.assertIsNone(first_relay(tree, "a", {}))
        tree["e", 0, 2] = "b"
        self.assertEqual(first_relay(tree, "a", {}), "b")
        self.assertIsNone(first_relay(tree, "a", {"e"}))
        self.assertIsNone(first_relay(tree, "a", {"b"}))

    def test_last_status_before_timeout(self):
        # После обычного среза на 29 с узел успел записать и проиндексировать файл.
        clock, samples = [0.0], []
        node = Mock(resume=0)
        node.name = "n02"
        node.proc.poll.return_value = None
        lab = Mock(last=0, obj={}, progress={}, nodes={}, tree={})
        lab.args = Mock(timeout=30, kib=1, profile_media=False, faults=False, restart=False, slow_first_kbps=0)
        lab.tick = Trial.tick.__get__(lab)

        def advance(delay):
            clock[0] += delay
            self.assertLess(clock[0], 30)

        def multi(clients, method):
            if method == "attachment_download":
                return [(node, {})]
            self.assertEqual(method, "attachment_status")
            samples.append(clock[0])
            return [(node, dict(bytes=1024, size=1024, indexed=clock[0] >= 29.5, ranges=[]))]

        lab.multi = multi
        with tempfile.TemporaryDirectory() as path, patch("media.time.sleep", advance), patch("media.select.select", return_value=([], [], [])), \
                patch("media.time.monotonic", lambda: clock[0]), patch("media.available", return_value=0), patch("builtins.print"):
            node.path = Path(path)
            (node.path / "db").mkdir()
            payload = bytes(1024)
            (node.path / "db" / "data").write_bytes(payload)
            done = {}
            Trial.collect_downloads(lab, None, [node], hashlib.sha256(payload).digest(), 0, done, {})
        self.assertEqual(done, {"n02": 29.9})
        self.assertEqual(len(samples), 30)

    def test_media_topology_500(self):
        nodes = topology(500)
        self.assertEqual(len(nodes), 500)
        self.assertEqual(len({n.name for n in nodes}), 500)
        self.assertEqual(len({(n.nat, ip_address(n.ip)) for n in nodes}), 500)
        for gateway in NATS:
            self.assertNotIn(gateway.ip, {n.ip for n in nodes})
            if gateway.mode != "strict":
                continue
            rules = nat_rules(gateway, nodes=nodes)
            ports = [int(p) for p in re.findall(r"snat to [\d.]+:(\d+)", rules)]
            count = sum(n.nat == gateway.name for n in nodes) * (sum(not n.nat for n in nodes) + len(NATS))
            self.assertEqual(len(ports), count)
            self.assertEqual(len(set(ports)), count)
            self.assertLessEqual(max(ports), 65535)

    def test_refuse_main_namespace(self):
        with tempfile.TemporaryDirectory() as directory, patch("network.os.readlink", return_value="net:[1]"):
            with self.assertRaisesRegex(RuntimeError, "new network namespace"):
                Network(directory, 1, "net:[1]")

    def test_lost_namespace_never_executes_command(self):
        with tempfile.TemporaryDirectory() as directory, patch("network.os.readlink", return_value="net:[2]"):
            network = Network(directory, 1, "net:[1]")
            keeper = Mock(pid=42)
            keeper.poll.return_value = 0
            network.namespaces["n01"] = (keeper, "net:[3]")
            with patch("network.subprocess.run") as command:
                with self.assertRaisesRegex(RuntimeError, "no longer owned"):
                    network.command("n01", ["ip", "link", "add", "x", "type", "dummy"])
                command.assert_not_called()
            network.close()

    def test_controller_reentry_never_executes_command(self):
        with tempfile.TemporaryDirectory() as directory, patch("network.os.readlink", return_value="net:[2]"):
            network = Network(directory, 1, "net:[1]")
            with patch("network.os.readlink", return_value="net:[1]"), patch("network.subprocess.run") as command:
                with self.assertRaisesRegex(RuntimeError, "Controller changed"):
                    network.command(None, ["ip", "link", "add", "x", "type", "dummy"])
                command.assert_not_called()
            network.close()

    def test_namespace_inode_replacement_never_executes_command(self):
        with tempfile.TemporaryDirectory() as directory, patch("network.os.readlink", return_value="net:[2]"):
            network = Network(directory, 1, "net:[1]")
            keeper = Mock(pid=42)
            keeper.poll.return_value = None
            network.namespaces["n01"] = (keeper, "net:[3]")
            with patch("network.os.readlink", side_effect=["net:[2]", "net:[4]"]), patch("network.subprocess.run") as command:
                with self.assertRaisesRegex(RuntimeError, "no longer owned"):
                    network.command("n01", ["nft", "flush", "ruleset"])
                command.assert_not_called()
            network.close()

    def test_lifetime_ignored_but_route_change_detected(self):
        a = {"addr_info": [{"local": "192.0.2.1", "valid_life_time": 500}], "route": "192.0.2.0/24"}
        b = {"addr_info": [{"local": "192.0.2.1", "valid_life_time": 400}], "route": "192.0.2.0/24"}
        self.assertEqual(stable_snapshot(a), stable_snapshot(b))
        b["route"] = "0.0.0.0/0"
        self.assertNotEqual(stable_snapshot(a), stable_snapshot(b))


if __name__ == "__main__":
    unittest.main()
